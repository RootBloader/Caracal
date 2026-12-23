#include "virtual_display.h"

#include "src/config.h"
#include "src/logging.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <icm.h>
#include <limits>
#include <vector>

#ifndef CPST_EXTENDED_DISPLAY_COLOR_MODE
  // MinGW headers may not expose the extended display color mode constant.
  #define CPST_EXTENDED_DISPLAY_COLOR_MODE 8
#endif
#ifndef CPST_STANDARD_DISPLAY_COLOR_MODE
  // The SDR (and Advanced Color SDR) sibling of the extended slot above.
  #define CPST_STANDARD_DISPLAY_COLOR_MODE 7
#endif

namespace {
  struct advanced_color_target_t {
    LUID target_adapter_id {};
    // Carried because colour settings are target-indexed while DPI is
    // source-indexed, and both are addressed through this struct.
    UINT32 target_id {};
    LUID source_adapter_id {};
    UINT32 source_id {};
  };

  struct advanced_color_api_t {
    using add_fn_t = HRESULT(WINAPI *)(WCS_PROFILE_MANAGEMENT_SCOPE, PCWSTR, LUID, UINT32, BOOL, BOOL);
    using remove_fn_t = HRESULT(WINAPI *)(WCS_PROFILE_MANAGEMENT_SCOPE, PCWSTR, LUID, UINT32, BOOL);
    using set_default_fn_t = HRESULT(WINAPI *)(WCS_PROFILE_MANAGEMENT_SCOPE, PCWSTR, COLORPROFILETYPE, COLORPROFILESUBTYPE, LUID, UINT32);
    using get_default_fn_t = HRESULT(WINAPI *)(WCS_PROFILE_MANAGEMENT_SCOPE, LUID, UINT32, COLORPROFILETYPE, COLORPROFILESUBTYPE, LPWSTR *);
    using get_user_scope_fn_t = HRESULT(WINAPI *)(LUID, UINT32, WCS_PROFILE_MANAGEMENT_SCOPE *);

    add_fn_t add {};
    remove_fn_t remove {};
    set_default_fn_t set_default {};
    get_default_fn_t get_default {};
    /// Not part of available(): only Caracal Color's scope read needs it, and
    /// the association helpers work without it.
    get_user_scope_fn_t get_user_scope {};

    bool available() const {
      return add && remove && set_default && get_default;
    }
  };

  const advanced_color_api_t &advanced_color_api() {
    static const advanced_color_api_t api = []() {
      advanced_color_api_t result;
      const HMODULE module = LoadLibraryExW(L"Mscms.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!module) {
        return result;
      }
      result.add = reinterpret_cast<advanced_color_api_t::add_fn_t>(GetProcAddress(module, "ColorProfileAddDisplayAssociation"));
      result.remove = reinterpret_cast<advanced_color_api_t::remove_fn_t>(GetProcAddress(module, "ColorProfileRemoveDisplayAssociation"));
      result.set_default = reinterpret_cast<advanced_color_api_t::set_default_fn_t>(GetProcAddress(module, "ColorProfileSetDisplayDefaultAssociation"));
      result.get_default = reinterpret_cast<advanced_color_api_t::get_default_fn_t>(GetProcAddress(module, "ColorProfileGetDisplayDefault"));
      result.get_user_scope = reinterpret_cast<advanced_color_api_t::get_user_scope_fn_t>(GetProcAddress(module, "ColorProfileGetDisplayUserScope"));
      return result;
    }();
    return api;
  }

  std::optional<advanced_color_target_t> advanced_color_target_for_monitor(const std::wstring &monitor_device_path) {
    if (monitor_device_path.empty()) {
      return std::nullopt;
    }

    constexpr UINT32 flags = QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE;
    for (int attempt = 0; attempt < 3; ++attempt) {
      UINT32 path_count = 0;
      UINT32 mode_count = 0;
      const LONG size_status = GetDisplayConfigBufferSizes(flags, &path_count, &mode_count);
      if (size_status != ERROR_SUCCESS) {
        return std::nullopt;
      }

      std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
      std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
      const LONG query_status = QueryDisplayConfig(
        flags,
        &path_count,
        path_count ? paths.data() : nullptr,
        &mode_count,
        mode_count ? modes.data() : nullptr,
        nullptr
      );
      if (query_status == ERROR_INSUFFICIENT_BUFFER) {
        continue;
      }
      if (query_status != ERROR_SUCCESS) {
        return std::nullopt;
      }

      paths.resize(path_count);
      for (const auto &path : paths) {
        DISPLAYCONFIG_TARGET_DEVICE_NAME target_name {};
        target_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target_name.header.size = sizeof(target_name);
        target_name.header.adapterId = path.targetInfo.adapterId;
        target_name.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&target_name.header) != ERROR_SUCCESS ||
            target_name.monitorDevicePath[0] == L'\0') {
          continue;
        }
        if (_wcsicmp(target_name.monitorDevicePath, monitor_device_path.c_str()) == 0) {
          return advanced_color_target_t {
            path.targetInfo.adapterId,
            path.targetInfo.id,
            path.sourceInfo.adapterId,
            path.sourceInfo.id
          };
        }
      }
      if (attempt + 1 < 3) {
        Sleep(100);
      }
    }
    return std::nullopt;
  }

  WCS_PROFILE_MANAGEMENT_SCOPE profile_scope(const bool system_wide) {
    return system_wide ? WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE : WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER;
  }

  constexpr std::array<std::uint32_t, 12> kWindowsScalePercentages {
    100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500
  };

  struct sunshine_displayconfig_get_dpi_scale_t {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header {};
    std::int32_t min_scale_relative {};
    std::int32_t current_scale_relative {};
    std::int32_t max_scale_relative {};
  };

  struct sunshine_displayconfig_set_dpi_scale_t {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header {};
    std::int32_t scale_relative {};
  };

  constexpr auto kDisplayConfigGetDpiScale = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-3);
  constexpr auto kDisplayConfigSetDpiScale = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-4);

  // Windows' "SDR content brightness" slider, which sets the luminance SDR
  // white is composited at while the display is in HDR mode.
  //
  // GET is documented as DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL (11,
  // Win10 1803+); it is declared locally because MinGW's headers may not carry
  // it, the same reason DISPLAYCONFIG_SET_HDR_STATE_LOCAL is redeclared in
  // virtual_display_sunshine.cpp. SET is undocumented — the public enum stops
  // at the GET — and 0xFFFFFFEE is -18 as a signed enum value.
  //
  // Both layouts and the target indexing were checked on real hardware: the GET
  // returned 3000 for a slider reading 240 nits, and the SET moved a live
  // stream's desktop white in real time.
  struct sunshine_displayconfig_get_sdr_white_level_t {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header {};
    ULONG sdr_white_level {};  // raw units: 1000 == 80 nits
  };

  struct sunshine_displayconfig_set_sdr_white_level_t {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header {};
    ULONG sdr_white_level {};
    BYTE final_value {};
  };

  constexpr auto kDisplayConfigGetSdrWhiteLevel = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(11);
  constexpr auto kDisplayConfigSetSdrWhiteLevel = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-18);

  // scRGB defines 1.0 as 80 nits and the raw units are thousandths of that, so
  // a nit is 12.5 units. Never factor that out into a constant: as an integer
  // it truncates to 12 and every value comes out 4% low, which shipped once and
  // turned a requested 200 nits into 192.
  constexpr std::uint32_t kMinSdrWhiteNits = 80;
  constexpr std::uint32_t kMaxSdrWhiteNits = 480;

  void initialize_dpi_header(
    DISPLAYCONFIG_DEVICE_INFO_HEADER &header,
    const advanced_color_target_t &target,
    const DISPLAYCONFIG_DEVICE_INFO_TYPE type,
    const std::uint32_t size
  ) {
    header.type = type;
    header.size = size;
    header.adapterId = target.source_adapter_id;
    header.id = target.source_id;
  }

  /// Colour settings address the target, not the source. Both HDR state and
  /// advanced colour state are set this way in virtual_display_sunshine.cpp.
  void initialize_target_header(
    DISPLAYCONFIG_DEVICE_INFO_HEADER &header,
    const advanced_color_target_t &target,
    const DISPLAYCONFIG_DEVICE_INFO_TYPE type,
    const std::uint32_t size
  ) {
    header.type = type;
    header.size = size;
    header.adapterId = target.target_adapter_id;
    header.id = target.target_id;
  }

  std::uint32_t sdr_white_units_to_nits(const ULONG units) {
    return static_cast<std::uint32_t>((units * 80 + 500) / 1000);
  }

  /// The UI moves in steps of 4 nits, so a value off the grid reads back as a
  /// neighbour and the verification poll would never settle.
  ULONG sdr_white_nits_to_units(const std::uint32_t nits) {
    const auto clamped = std::clamp(nits, kMinSdrWhiteNits, kMaxSdrWhiteNits);
    const auto rounded = ((clamped + 2) / 4) * 4;
    return static_cast<ULONG>(rounded) * 1000 / 80;
  }

  std::optional<std::size_t> scale_index(const std::int32_t index) {
    if (index < 0 || static_cast<std::size_t>(index) >= kWindowsScalePercentages.size()) {
      return std::nullopt;
    }
    return static_cast<std::size_t>(index);
  }
}  // namespace

namespace VDISPLAY {
  HANDLE VIRTUAL_DISPLAY_DRIVER_HANDLE = INVALID_HANDLE_VALUE;

  std::optional<std::wstring> get_advanced_color_profile(
    const std::wstring &monitor_device_path,
    const bool system_wide
  ) {
    const auto target = advanced_color_target_for_monitor(monitor_device_path);
    const auto &api = advanced_color_api();
    if (!target || !api.available()) {
      return std::nullopt;
    }

    LPWSTR profile_name = nullptr;
    const HRESULT status = api.get_default(
      profile_scope(system_wide),
      target->target_adapter_id,
      target->source_id,
      CPT_ICC,
      static_cast<COLORPROFILESUBTYPE>(CPST_EXTENDED_DISPLAY_COLOR_MODE),
      &profile_name
    );
    if (FAILED(status) || !profile_name || profile_name[0] == L'\0') {
      if (profile_name) {
        LocalFree(profile_name);
      }
      return std::nullopt;
    }

    std::wstring result {profile_name};
    LocalFree(profile_name);
    return result;
  }

  advanced_color_profile_result_t set_advanced_color_profile(
    const std::wstring &monitor_device_path,
    const std::wstring &profile_name,
    const bool system_wide
  ) {
    advanced_color_profile_result_t result;
    const auto &api = advanced_color_api();
    result.api_available = api.available();
    const auto target = advanced_color_target_for_monitor(monitor_device_path);
    result.target_found = target.has_value();
    if (!target || profile_name.empty() || !result.api_available) {
      return result;
    }

    result.attempted = true;
    const auto scope = profile_scope(system_wide);
    result.association_status = api.add(
      scope,
      profile_name.c_str(),
      target->target_adapter_id,
      target->source_id,
      TRUE,
      TRUE
    );
    result.default_status = api.set_default(
      scope,
      profile_name.c_str(),
      CPT_ICC,
      static_cast<COLORPROFILESUBTYPE>(CPST_EXTENDED_DISPLAY_COLOR_MODE),
      target->target_adapter_id,
      target->source_id
    );
    result.success = SUCCEEDED(result.association_status) || SUCCEEDED(result.default_status);
    return result;
  }

  advanced_color_profile_result_t remove_advanced_color_profile(
    const std::wstring &monitor_device_path,
    const std::wstring &profile_name,
    const bool system_wide
  ) {
    advanced_color_profile_result_t result;
    const auto &api = advanced_color_api();
    result.api_available = api.available();
    const auto target = advanced_color_target_for_monitor(monitor_device_path);
    result.target_found = target.has_value();
    if (!target || profile_name.empty() || !result.api_available) {
      return result;
    }

    result.attempted = true;
    result.association_status = api.remove(
      profile_scope(system_wide),
      profile_name.c_str(),
      target->target_adapter_id,
      target->source_id,
      TRUE
    );
    result.success = SUCCEEDED(result.association_status);
    return result;
  }

  std::optional<std::wstring> get_display_default_color_profile(
    const std::wstring &monitor_device_path,
    const color_profile_slot_e slot,
    const bool system_wide
  ) {
    const auto target = advanced_color_target_for_monitor(monitor_device_path);
    const auto &api = advanced_color_api();
    if (!target || !api.available()) {
      return std::nullopt;
    }

    const auto subtype = static_cast<COLORPROFILESUBTYPE>(
      slot == color_profile_slot_e::extended ? CPST_EXTENDED_DISPLAY_COLOR_MODE : CPST_STANDARD_DISPLAY_COLOR_MODE
    );
    LPWSTR profile_name = nullptr;
    const HRESULT status = api.get_default(
      profile_scope(system_wide),
      target->target_adapter_id,
      target->source_id,
      CPT_ICC,
      subtype,
      &profile_name
    );
    if (FAILED(status) || !profile_name || profile_name[0] == L'\0') {
      if (profile_name) {
        LocalFree(profile_name);
      }
      return std::nullopt;
    }

    std::wstring result {profile_name};
    LocalFree(profile_name);
    return result;
  }

  advanced_color_profile_result_t set_display_default_color_profile(
    const std::wstring &monitor_device_path,
    const std::wstring &profile_name,
    const color_profile_slot_e slot,
    const bool system_wide
  ) {
    advanced_color_profile_result_t result;
    const auto &api = advanced_color_api();
    result.api_available = api.available();
    const auto target = advanced_color_target_for_monitor(monitor_device_path);
    result.target_found = target.has_value();
    if (!target || profile_name.empty() || !result.api_available) {
      return result;
    }

    const bool extended = slot == color_profile_slot_e::extended;
    const auto subtype = static_cast<COLORPROFILESUBTYPE>(
      extended ? CPST_EXTENDED_DISPLAY_COLOR_MODE : CPST_STANDARD_DISPLAY_COLOR_MODE
    );

    result.attempted = true;
    const auto scope = profile_scope(system_wide);
    result.association_status = api.add(
      scope,
      profile_name.c_str(),
      target->target_adapter_id,
      target->source_id,
      TRUE,
      extended ? TRUE : FALSE
    );
    result.default_status = api.set_default(
      scope,
      profile_name.c_str(),
      CPT_ICC,
      subtype,
      target->target_adapter_id,
      target->source_id
    );
    // Either call alone leaves the slot serving the profile; requiring both
    // would report failure for the add-says-already-associated case.
    result.success = SUCCEEDED(result.association_status) || SUCCEEDED(result.default_status);
    return result;
  }

  advanced_color_profile_result_t remove_display_color_profile(
    const std::wstring &monitor_device_path,
    const std::wstring &profile_name,
    const color_profile_slot_e slot,
    const bool system_wide
  ) {
    advanced_color_profile_result_t result;
    const auto &api = advanced_color_api();
    result.api_available = api.available();
    const auto target = advanced_color_target_for_monitor(monitor_device_path);
    result.target_found = target.has_value();
    if (!target || profile_name.empty() || !result.api_available) {
      return result;
    }

    result.attempted = true;
    result.association_status = api.remove(
      profile_scope(system_wide),
      profile_name.c_str(),
      target->target_adapter_id,
      target->source_id,
      slot == color_profile_slot_e::extended ? TRUE : FALSE
    );
    result.success = SUCCEEDED(result.association_status);
    return result;
  }

  std::optional<bool> display_reads_system_wide_profiles(const std::wstring &monitor_device_path) {
    const auto &api = advanced_color_api();
    if (!api.get_user_scope) {
      return std::nullopt;
    }
    const auto target = advanced_color_target_for_monitor(monitor_device_path);
    if (!target) {
      return std::nullopt;
    }

    WCS_PROFILE_MANAGEMENT_SCOPE scope = WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE;
    if (FAILED(api.get_user_scope(target->target_adapter_id, target->source_id, &scope))) {
      return std::nullopt;
    }
    return scope == WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE;
  }

  std::optional<std::string> get_display_color_mode(const std::wstring &monitor_device_path) {
    const auto target = advanced_color_target_for_monitor(monitor_device_path);
    if (!target) {
      return std::nullopt;
    }

    // GET_ADVANCED_COLOR_INFO_2 (24H2+). Declared locally like the SET types
    // above: the enum value sits after SET_RESERVED1 = 14 and both the value
    // and the layout were verified by round trip on Windows 11 25H2 (rc = 0,
    // mode flips SDR -> WCG -> HDR as the display does).
    struct get_advanced_color_info_2_t {
      DISPLAYCONFIG_DEVICE_INFO_HEADER header {};
      UINT32 value {};
      std::int32_t color_encoding {};
      UINT32 bits_per_color_channel {};
      UINT32 active_color_mode {};
    };
    constexpr auto kGetAdvancedColorInfo2 = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(15);

    get_advanced_color_info_2_t v2 {};
    initialize_target_header(v2.header, *target, kGetAdvancedColorInfo2, sizeof(v2));
    if (DisplayConfigGetDeviceInfo(&v2.header) == ERROR_SUCCESS) {
      switch (v2.active_color_mode) {
        case 0:
          return "SDR";
        case 1:
          return "WCG";
        case 2:
          return "HDR";
        default:
          return std::nullopt;
      }
    }

    // Pre-24H2 fallback: the documented v1 read. It reports one bit for
    // "advanced color enabled" and cannot tell WCG from HDR.
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO v1 {};
    initialize_target_header(v1.header, *target, DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof(v1));
    if (DisplayConfigGetDeviceInfo(&v1.header) != ERROR_SUCCESS) {
      return std::nullopt;
    }
    return v1.advancedColorEnabled ? "HDR" : "SDR";
  }

  display_scale_result_t set_display_scale_percent(
    const std::wstring &monitor_device_path,
    const std::uint32_t scale_percent
  ) {
    display_scale_result_t result;
    result.requested_percent = scale_percent;

    const auto desired = std::ranges::find(kWindowsScalePercentages, scale_percent);
    if (desired == kWindowsScalePercentages.end()) {
      result.status = ERROR_INVALID_PARAMETER;
      return result;
    }
    const auto desired_index = static_cast<std::int32_t>(std::distance(kWindowsScalePercentages.begin(), desired));

    const auto target = advanced_color_target_for_monitor(monitor_device_path);
    result.target_found = target.has_value();
    if (!target) {
      result.status = ERROR_NOT_FOUND;
      return result;
    }

    sunshine_displayconfig_get_dpi_scale_t get {};
    initialize_dpi_header(get.header, *target, kDisplayConfigGetDpiScale, sizeof(get));
    result.status = DisplayConfigGetDeviceInfo(&get.header);
    if (result.status != ERROR_SUCCESS) {
      return result;
    }
    result.queried = true;

    const auto recommended_index = -get.min_scale_relative;
    const auto current_index = recommended_index + get.current_scale_relative;
    const auto recommended = scale_index(recommended_index);
    const auto current = scale_index(current_index);
    if (!recommended || !current) {
      result.status = ERROR_INVALID_DATA;
      return result;
    }
    result.recommended_percent = kWindowsScalePercentages[*recommended];
    result.previous_percent = kWindowsScalePercentages[*current];
    result.current_percent = result.previous_percent;

    const auto desired_relative = desired_index - recommended_index;
    if (desired_relative < get.min_scale_relative || desired_relative > get.max_scale_relative) {
      result.status = ERROR_NOT_SUPPORTED;
      return result;
    }
    if (current_index == desired_index) {
      result.applied = true;
      result.status = ERROR_SUCCESS;
      return result;
    }

    sunshine_displayconfig_set_dpi_scale_t set {};
    initialize_dpi_header(set.header, *target, kDisplayConfigSetDpiScale, sizeof(set));
    set.scale_relative = desired_relative;
    result.status = DisplayConfigSetDeviceInfo(&set.header);
    if (result.status != ERROR_SUCCESS) {
      return result;
    }

    result.applied = true;
    result.current_percent = scale_percent;
    for (int attempt = 0; attempt < 3; ++attempt) {
      Sleep(50);
      get = {};
      initialize_dpi_header(get.header, *target, kDisplayConfigGetDpiScale, sizeof(get));
      if (DisplayConfigGetDeviceInfo(&get.header) != ERROR_SUCCESS) {
        continue;
      }
      const auto verified_index = scale_index(-get.min_scale_relative + get.current_scale_relative);
      if (verified_index) {
        result.current_percent = kWindowsScalePercentages[*verified_index];
      }
      if (result.current_percent == scale_percent) {
        break;
      }
    }
    return result;
  }

  std::uint32_t quantize_sdr_white_nits(const std::uint32_t nits) {
    return sdr_white_units_to_nits(sdr_white_nits_to_units(nits));
  }

  std::optional<std::uint32_t> get_sdr_white_level_nits(const std::wstring &monitor_device_path) {
    const auto target = advanced_color_target_for_monitor(monitor_device_path);
    if (!target) {
      return std::nullopt;
    }

    sunshine_displayconfig_get_sdr_white_level_t get {};
    initialize_target_header(get.header, *target, kDisplayConfigGetSdrWhiteLevel, sizeof(get));
    // Fails when the display is not in HDR mode, which is the same thing as
    // there being no SDR white level to read. Callers treat that as "nothing
    // to pin" rather than as an error worth reporting.
    if (DisplayConfigGetDeviceInfo(&get.header) != ERROR_SUCCESS || get.sdr_white_level == 0) {
      return std::nullopt;
    }
    return sdr_white_units_to_nits(get.sdr_white_level);
  }

  sdr_white_level_result_t set_sdr_white_level_nits(
    const std::wstring &monitor_device_path,
    const std::uint32_t nits
  ) {
    sdr_white_level_result_t result;
    result.requested_nits = nits;

    const auto target = advanced_color_target_for_monitor(monitor_device_path);
    result.target_found = target.has_value();
    if (!target) {
      result.status = ERROR_NOT_FOUND;
      return result;
    }

    sunshine_displayconfig_get_sdr_white_level_t get {};
    initialize_target_header(get.header, *target, kDisplayConfigGetSdrWhiteLevel, sizeof(get));
    result.status = DisplayConfigGetDeviceInfo(&get.header);
    if (result.status != ERROR_SUCCESS || get.sdr_white_level == 0) {
      // No slider exists unless advanced colour is on. Refusing here is what
      // keeps a pin from being recorded against a display that cannot hold it.
      if (result.status == ERROR_SUCCESS) {
        result.status = ERROR_NOT_SUPPORTED;
      }
      return result;
    }
    result.queried = true;
    result.previous_nits = sdr_white_units_to_nits(get.sdr_white_level);
    result.current_nits = result.previous_nits;

    const auto desired_units = sdr_white_nits_to_units(nits);
    if (get.sdr_white_level == desired_units) {
      result.applied = true;
      result.status = ERROR_SUCCESS;
      return result;
    }

    sunshine_displayconfig_set_sdr_white_level_t set {};
    initialize_target_header(set.header, *target, kDisplayConfigSetSdrWhiteLevel, sizeof(set));
    set.sdr_white_level = desired_units;
    set.final_value = 1;
    result.status = DisplayConfigSetDeviceInfo(&set.header);
    if (result.status != ERROR_SUCCESS) {
      return result;
    }

    result.applied = true;
    result.current_nits = sdr_white_units_to_nits(desired_units);
    // Read it back, the way the scale setter does: the write is asynchronous
    // enough that an immediate read can still report the old value.
    for (int attempt = 0; attempt < 3; ++attempt) {
      Sleep(50);
      get = {};
      initialize_target_header(get.header, *target, kDisplayConfigGetSdrWhiteLevel, sizeof(get));
      if (DisplayConfigGetDeviceInfo(&get.header) != ERROR_SUCCESS) {
        continue;
      }
      result.current_nits = sdr_white_units_to_nits(get.sdr_white_level);
      if (get.sdr_white_level == desired_units) {
        break;
      }
    }
    return result;
  }
}

namespace VDISPLAY_SUNSHINE {
  using VDISPLAY::DRIVER_STATUS;
  using VDISPLAY::VirtualDisplayCreationResult;
  using VDISPLAY::VirtualDisplayInfo;
  using VDISPLAY::VirtualDisplayRecoveryParams;
  using VDISPLAY::ensure_display_result;

  void closeVDisplayDevice();
  DRIVER_STATUS openVDisplayDevice();
  bool ensure_driver_is_ready();
  std::optional<std::wstring> resolveStreamedMonitorDevicePath(
    const std::optional<std::wstring> &display_name,
    const std::optional<std::string> &device_id,
    bool is_virtual_display
  );
  bool startPingThread(std::function<void()> failCb);
  void setWatchdogFeedingEnabled(bool enable);
  bool setRenderAdapterByName(const std::wstring &adapterName);
  bool setRenderAdapterWithMostDedicatedMemory();
  void ensureVirtualDisplayRegistryDefaults();
  std::optional<VirtualDisplayCreationResult> createVirtualDisplay(
    const char *s_client_uid,
    const char *s_client_name,
    const char *s_hdr_profile,
    uint32_t width,
    uint32_t height,
    uint32_t fps,
    const GUID &guid,
    uint32_t base_fps_millihz,
    bool framegen_refresh_active,
    int framegen_refresh_multiplier,
    bool hdr_requested,
    bool allow_pending_enumeration,
    bool replace_existing
  );
  void applyHdrProfileToOutput(const char *s_client_name, const char *s_hdr_profile, const char *s_device_id);
  void restorePhysicalHdrProfiles();
  bool removeVirtualDisplay(const GUID &guid);
  bool removeAllVirtualDisplays();
  void schedule_virtual_display_recovery_monitor(const VirtualDisplayRecoveryParams &params);
  void abortVirtualDisplayRecoveryMonitors();
  bool is_virtual_display_guid_tracked(const GUID &guid);
  std::optional<std::string> resolveVirtualDisplayDeviceId(const std::wstring &display_name);
  std::optional<std::string> resolveVirtualDisplayDeviceIdForClient(const std::string &client_name);
  std::optional<std::string> resolveActiveVirtualDisplayDeviceId(const std::string &preferred_output_identifier, const std::string &client_name, bool allow_any_fallback);
  std::optional<std::string> resolveActiveVirtualDisplayDeviceIdForStableId(const std::string &stable_id, const std::string &preferred_output_identifier, const std::string &client_name, bool allow_any_fallback);
  std::optional<std::string> resolveAnyVirtualDisplayDeviceId();
  bool is_virtual_display_output(const std::string &output_identifier);
  bool is_virtual_display_selection(const std::string &output_identifier);
  uint64_t client_uuid_to_virtual_display_id(const GUID &client_guid);
  uuid_util::uuid_t virtualDisplayUuidFromStableId(const std::string &stable_id);
  GUID sharedVirtualDisplayGuid();
  bool isVirtualDisplayDriverInstalled();
  std::vector<VirtualDisplayInfo> enumerateVirtualDisplays();
  uuid_util::uuid_t persistentVirtualDisplayUuid();
  bool has_active_physical_display();
  bool should_auto_enable_virtual_display();
  ensure_display_result ensure_display();
  void cleanup_ensure_display(const ensure_display_result &result, bool probe_succeeded, bool allow_temporary_teardown);
}  // namespace VDISPLAY_SUNSHINE

namespace VDISPLAY {
  void closeVDisplayDevice() {
    VDISPLAY_SUNSHINE::closeVDisplayDevice();
  }

  DRIVER_STATUS openVDisplayDevice() {
    return VDISPLAY_SUNSHINE::openVDisplayDevice();
  }

  bool ensure_driver_is_ready() {
    return VDISPLAY_SUNSHINE::ensure_driver_is_ready();
  }

  std::optional<std::wstring> resolveStreamedMonitorDevicePath(
    const std::optional<std::wstring> &display_name,
    const std::optional<std::string> &device_id,
    const bool is_virtual_display
  ) {
    return VDISPLAY_SUNSHINE::resolveStreamedMonitorDevicePath(display_name, device_id, is_virtual_display);
  }

  bool startPingThread(std::function<void()> failCb) {
    return VDISPLAY_SUNSHINE::startPingThread(std::move(failCb));
  }

  void setWatchdogFeedingEnabled(bool enable) {
    VDISPLAY_SUNSHINE::setWatchdogFeedingEnabled(enable);
  }

  bool setRenderAdapterByName(const std::wstring &adapterName) {
    return VDISPLAY_SUNSHINE::setRenderAdapterByName(adapterName);
  }

  bool setRenderAdapterWithMostDedicatedMemory() {
    return VDISPLAY_SUNSHINE::setRenderAdapterWithMostDedicatedMemory();
  }

  void ensureVirtualDisplayRegistryDefaults() {
    VDISPLAY_SUNSHINE::ensureVirtualDisplayRegistryDefaults();
  }

  DRIVER_STATUS vDisplayDriverStatus = DRIVER_STATUS::UNKNOWN;

  namespace {
    void onVDisplayWatchdogFailed() {
      vDisplayDriverStatus = DRIVER_STATUS::WATCHDOG_FAILED;
      closeVDisplayDevice();
    }
  }  // namespace

  void initVDisplayDriver() {
    ensureVirtualDisplayRegistryDefaults();
    if (!ensure_driver_is_ready()) {
      BOOST_LOG(warning) << "Caracal virtual display driver reported unavailable during initialization; attempting to continue.";
    }
    vDisplayDriverStatus = openVDisplayDevice();
    if (vDisplayDriverStatus == DRIVER_STATUS::OK) {
      if (!startPingThread(onVDisplayWatchdogFailed)) {
        onVDisplayWatchdogFailed();
      }
    }
  }

  std::optional<VirtualDisplayCreationResult> createVirtualDisplay(
    const char *s_client_uid,
    const char *s_client_name,
    const char *s_hdr_profile,
    uint32_t width,
    uint32_t height,
    uint32_t fps,
    const GUID &guid,
    uint32_t base_fps_millihz,
    bool framegen_refresh_active,
    int framegen_refresh_multiplier,
    bool hdr_requested,
    bool allow_pending_enumeration,
    bool replace_existing
  ) {
    return VDISPLAY_SUNSHINE::createVirtualDisplay(s_client_uid, s_client_name, s_hdr_profile, width, height, fps, guid, base_fps_millihz, framegen_refresh_active, framegen_refresh_multiplier, hdr_requested, allow_pending_enumeration, replace_existing);
  }

  void applyHdrProfileToOutput(const char *s_client_name, const char *s_hdr_profile, const char *s_device_id) {
    VDISPLAY_SUNSHINE::applyHdrProfileToOutput(s_client_name, s_hdr_profile, s_device_id);
  }

  void restorePhysicalHdrProfiles() {
    VDISPLAY_SUNSHINE::restorePhysicalHdrProfiles();
  }

  bool removeVirtualDisplay(const GUID &guid) {
    return VDISPLAY_SUNSHINE::removeVirtualDisplay(guid);
  }

  bool removeAllVirtualDisplays() {
    return VDISPLAY_SUNSHINE::removeAllVirtualDisplays();
  }

  void schedule_virtual_display_recovery_monitor(const VirtualDisplayRecoveryParams &params) {
    VDISPLAY_SUNSHINE::schedule_virtual_display_recovery_monitor(params);
  }

  void abortVirtualDisplayRecoveryMonitors() {
    VDISPLAY_SUNSHINE::abortVirtualDisplayRecoveryMonitors();
  }

  bool is_virtual_display_guid_tracked(const GUID &guid) {
    return VDISPLAY_SUNSHINE::is_virtual_display_guid_tracked(guid);
  }

  std::optional<std::string> resolveVirtualDisplayDeviceId(const std::wstring &display_name) {
    return VDISPLAY_SUNSHINE::resolveVirtualDisplayDeviceId(display_name);
  }

  std::optional<std::string> resolveVirtualDisplayDeviceIdForClient(const std::string &client_name) {
    return VDISPLAY_SUNSHINE::resolveVirtualDisplayDeviceIdForClient(client_name);
  }

  std::optional<std::string> resolveActiveVirtualDisplayDeviceId(const std::string &preferred_output_identifier, const std::string &client_name, bool allow_any_fallback) {
    return VDISPLAY_SUNSHINE::resolveActiveVirtualDisplayDeviceId(preferred_output_identifier, client_name, allow_any_fallback);
  }

  std::optional<std::string> resolveActiveVirtualDisplayDeviceIdForStableId(
    const std::string &stable_id,
    const std::string &preferred_output_identifier,
    const std::string &client_name,
    bool allow_any_fallback
  ) {
    return VDISPLAY_SUNSHINE::resolveActiveVirtualDisplayDeviceIdForStableId(stable_id, preferred_output_identifier, client_name, allow_any_fallback);
  }

  std::optional<std::string> resolveAnyVirtualDisplayDeviceId() {
    return VDISPLAY_SUNSHINE::resolveAnyVirtualDisplayDeviceId();
  }

  bool is_virtual_display_output(const std::string &output_identifier) {
    return VDISPLAY_SUNSHINE::is_virtual_display_output(output_identifier);
  }

  bool is_virtual_display_selection(const std::string &output_identifier) {
    return VDISPLAY_SUNSHINE::is_virtual_display_selection(output_identifier);
  }

  uint64_t client_uuid_to_virtual_display_id(const GUID &client_guid) {
    return VDISPLAY_SUNSHINE::client_uuid_to_virtual_display_id(client_guid);
  }

  uuid_util::uuid_t virtualDisplayUuidFromStableId(const std::string &stable_id) {
    return VDISPLAY_SUNSHINE::virtualDisplayUuidFromStableId(stable_id);
  }

  GUID sharedVirtualDisplayGuid() {
    return VDISPLAY_SUNSHINE::sharedVirtualDisplayGuid();
  }

  bool isVirtualDisplayDriverInstalled() {
    return VDISPLAY_SUNSHINE::isVirtualDisplayDriverInstalled();
  }

  std::vector<VirtualDisplayInfo> enumerateVirtualDisplays() {
    return VDISPLAY_SUNSHINE::enumerateVirtualDisplays();
  }

  uuid_util::uuid_t persistentVirtualDisplayUuid() {
    return VDISPLAY_SUNSHINE::persistentVirtualDisplayUuid();
  }

  bool has_active_physical_display() {
    return VDISPLAY_SUNSHINE::has_active_physical_display();
  }

  bool should_auto_enable_virtual_display() {
    return VDISPLAY_SUNSHINE::should_auto_enable_virtual_display();
  }

  ensure_display_result ensure_display() {
    return VDISPLAY_SUNSHINE::ensure_display();
  }

  void cleanup_ensure_display(const ensure_display_result &result, bool probe_succeeded, bool allow_temporary_teardown) {
    VDISPLAY_SUNSHINE::cleanup_ensure_display(result, probe_succeeded, allow_temporary_teardown);
  }
}  // namespace VDISPLAY
