#pragma once

#include "src/utility.h"
#include "src/uuid.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <winsock2.h>
#include <windows.h>

namespace VDISPLAY {
  inline constexpr const char *VIRTUAL_DISPLAY_SELECTION = "sunshine:virtual_display";

  struct advanced_color_profile_result_t {
    bool api_available = false;
    bool target_found = false;
    bool attempted = false;
    bool success = false;
    HRESULT association_status = E_NOTIMPL;
    HRESULT default_status = E_NOTIMPL;
  };

  // Windows HDR calibration profiles are Advanced Color associations. These helpers use
  // the display's CCD adapter/source identity so Windows consumes the profile's MHC2
  // luminance metadata and refreshes the effective HDR capabilities.
  std::optional<std::wstring> get_advanced_color_profile(
    const std::wstring &monitor_device_path,
    bool system_wide
  );
  advanced_color_profile_result_t set_advanced_color_profile(
    const std::wstring &monitor_device_path,
    const std::wstring &profile_name,
    bool system_wide
  );
  advanced_color_profile_result_t remove_advanced_color_profile(
    const std::wstring &monitor_device_path,
    const std::wstring &profile_name,
    bool system_wide
  );

  // Windows 11 keeps two default-profile lists per display: the standard list
  // serves SDR (including Advanced Color SDR), the extended list serves HDR.
  // Caracal Color writes the one matching the negotiated stream mode and must
  // never touch the other, so the slot is explicit everywhere.
  enum class color_profile_slot_e {
    standard,  ///< CPST_STANDARD_DISPLAY_COLOR_MODE, associateAsAdvancedColor = FALSE
    extended  ///< CPST_EXTENDED_DISPLAY_COLOR_MODE, associateAsAdvancedColor = TRUE
  };

  /// Read a slot's default profile file name. Empty result means the slot has
  /// no default, which is the ordinary state of a display nobody calibrated.
  std::optional<std::wstring> get_display_default_color_profile(
    const std::wstring &monitor_device_path,
    color_profile_slot_e slot,
    bool system_wide
  );

  /// Associate an installed profile with one slot and make it that slot's
  /// default. The profile must already be in the system color store.
  advanced_color_profile_result_t set_display_default_color_profile(
    const std::wstring &monitor_device_path,
    const std::wstring &profile_name,
    color_profile_slot_e slot,
    bool system_wide
  );

  /// Remove one slot's association for a profile name. Removing the sole
  /// association also clears the slot's default (verified by round trip).
  advanced_color_profile_result_t remove_display_color_profile(
    const std::wstring &monitor_device_path,
    const std::wstring &profile_name,
    color_profile_slot_e slot,
    bool system_wide
  );

  /// Which association list Windows composes this display from for the
  /// calling thread's user: `true` for the system-wide list, `false` when that
  /// user has "Use my settings for this device" on and Windows reads their own
  /// list instead. The answer lives in the user's registry hive, so a SYSTEM
  /// caller asks while impersonating them. Empty when the display isn't
  /// active or the API is missing.
  std::optional<bool> display_reads_system_wide_profiles(const std::wstring &monitor_device_path);

  /// The display's active color mode as GET_ADVANCED_COLOR_INFO_2 reports it.
  /// "SDR", "WCG", or "HDR"; falls back to the documented v1 read on builds
  /// without the v2 query, which cannot tell WCG from HDR and reports "HDR"
  /// for both when advanced color is enabled.
  std::optional<std::string> get_display_color_mode(const std::wstring &monitor_device_path);

  struct display_scale_result_t {
    bool target_found = false;
    bool queried = false;
    bool applied = false;
    std::uint32_t requested_percent = 0;
    std::uint32_t recommended_percent = 0;
    std::uint32_t previous_percent = 0;
    std::uint32_t current_percent = 0;
    LONG status = ERROR_NOT_SUPPORTED;
  };

  // Set the exact Windows scale for an active monitor. The monitor EDID's physical size is
  // also chosen to make this value Windows' recommended scale for new virtual displays.
  display_scale_result_t set_display_scale_percent(
    const std::wstring &monitor_device_path,
    std::uint32_t scale_percent
  );

  // Resolve the device path of the display a session streams from, waiting for
  // it to become enumerable. A virtual display does not exist when a session
  // begins and is not addressable the moment it is created, so the wait is what
  // makes anything addressing it work on the first stream after a cold start.
  std::optional<std::wstring> resolveStreamedMonitorDevicePath(
    const std::optional<std::wstring> &display_name,
    const std::optional<std::string> &device_id,
    bool is_virtual_display
  );

  struct sdr_white_level_result_t {
    bool target_found = false;
    bool queried = false;
    bool applied = false;
    std::uint32_t requested_nits = 0;
    std::uint32_t previous_nits = 0;
    std::uint32_t current_nits = 0;
    LONG status = ERROR_NOT_SUPPORTED;
  };

  // The level Windows holds after set_sdr_white_level_nits(nits): clamped to the
  // slider's 80-480 and snapped to its 4-nit steps (203 becomes 204). What a
  // caller records as "what I set" has to be this, not the request.
  std::uint32_t quantize_sdr_white_nits(std::uint32_t nits);

  // Read the Windows "SDR content brightness" of an active monitor, in nits.
  // Empty when the display is not in HDR mode, where no such level exists.
  std::optional<std::uint32_t> get_sdr_white_level_nits(const std::wstring &monitor_device_path);

  // Pin it, so a streaming client and this host agree what white is. Clamped to
  // the 80-480 the slider allows and rounded to its 4-nit steps. Only
  // meaningful while advanced color is active on that display; the call refuses
  // rather than recording a pin it could not make.
  sdr_white_level_result_t set_sdr_white_level_nits(
    const std::wstring &monitor_device_path,
    std::uint32_t nits
  );

  enum class DRIVER_STATUS {
    UNKNOWN = 1,
    OK = 0,
    FAILED = -1,
    VERSION_INCOMPATIBLE = -2,
    WATCHDOG_FAILED = -3
  };

  extern HANDLE VIRTUAL_DISPLAY_DRIVER_HANDLE;

  void closeVDisplayDevice();
  DRIVER_STATUS openVDisplayDevice();
  bool ensure_driver_is_ready();
  bool startPingThread(std::function<void()> failCb);
  void setWatchdogFeedingEnabled(bool enable);
  bool setRenderAdapterByName(const std::wstring &adapterName);
  bool setRenderAdapterWithMostDedicatedMemory();
  void ensureVirtualDisplayRegistryDefaults();

  // The driver status and its initializer live with the virtual display module.
  extern DRIVER_STATUS vDisplayDriverStatus;
  void initVDisplayDriver();

  struct VirtualDisplayCreationResult {
    std::optional<std::wstring> display_name;
    std::optional<std::string> device_id;
    std::optional<std::string> client_name;
    std::optional<std::wstring> monitor_device_path;
    bool reused_existing;
    bool confirmed_active = false;
    std::chrono::steady_clock::time_point ready_since;
  };

  struct VirtualDisplayRecoveryParams {
    GUID guid;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t base_fps_millihz = 0;
    bool framegen_refresh_active = false;
    int framegen_refresh_multiplier = 1;
    bool hdr_requested = false;
    std::string client_uid;
    std::string client_name;
    std::optional<std::string> hdr_profile;
    std::optional<std::wstring> display_name;
    std::optional<std::string> device_id;
    std::optional<std::wstring> monitor_device_path;
    bool confirmed_active_at_schedule = false;
    unsigned int max_attempts = 3;
    std::function<void(const VirtualDisplayCreationResult &)> on_recovery_success;
    std::function<bool()> should_abort;
  };

  std::optional<VirtualDisplayCreationResult> createVirtualDisplay(
    const char *s_client_uid,
    const char *s_client_name,
    const char *s_hdr_profile,
    uint32_t width,
    uint32_t height,
    uint32_t fps,
    const GUID &guid,
    uint32_t base_fps_millihz = 0,
    bool framegen_refresh_active = false,
    int framegen_refresh_multiplier = 1,
    bool hdr_requested = false,
    bool allow_pending_enumeration = false,
    bool replace_existing = true
  );

  // Apply an HDR color profile to a physical output (best-effort).
  // If s_hdr_profile is null/empty, we fall back to matching by client name.
  void applyHdrProfileToOutput(
    const char *s_client_name,
    const char *s_hdr_profile,
    const char *s_device_id
  );

  // Restore any physical display color profiles that Sunshine overrode for streaming.
  // Virtual display associations are not restored.
  void restorePhysicalHdrProfiles();
  bool removeVirtualDisplay(const GUID &guid);
  bool removeAllVirtualDisplays();
  void schedule_virtual_display_recovery_monitor(const VirtualDisplayRecoveryParams &params);

  // Stop every recovery monitor. A monitor re-creates its display and re-applies the
  // display configuration of the session that armed it, and it keeps running for as
  // long as the display exists. When the display is kept for the next launch, the
  // session ending is the moment to stop it: afterwards it acts for a stream that is gone.
  void abortVirtualDisplayRecoveryMonitors();
  bool is_virtual_display_guid_tracked(const GUID &guid);

  std::optional<std::string> resolveVirtualDisplayDeviceId(const std::wstring &display_name);
  std::optional<std::string> resolveVirtualDisplayDeviceIdForClient(const std::string &client_name);
  std::optional<std::string> resolveActiveVirtualDisplayDeviceId(
    const std::string &preferred_output_identifier,
    const std::string &client_name,
    bool allow_any_fallback = true
  );
  std::optional<std::string> resolveActiveVirtualDisplayDeviceIdForStableId(
    const std::string &stable_id,
    const std::string &preferred_output_identifier,
    const std::string &client_name,
    bool allow_any_fallback = true
  );
  std::optional<std::string> resolveAnyVirtualDisplayDeviceId();
  bool is_virtual_display_output(const std::string &output_identifier);
  bool is_virtual_display_selection(const std::string &output_identifier);

  uint64_t client_uuid_to_virtual_display_id(const GUID &client_guid);
  uuid_util::uuid_t virtualDisplayUuidFromStableId(const std::string &stable_id);
  GUID sharedVirtualDisplayGuid();

  struct VirtualDisplayInfo {
    std::wstring device_name;
    std::wstring friendly_name;
    bool is_active;
    int width;
    int height;
  };

  bool isVirtualDisplayDriverInstalled();
  std::vector<VirtualDisplayInfo> enumerateVirtualDisplays();

  uuid_util::uuid_t persistentVirtualDisplayUuid();
  bool has_active_physical_display();
  bool should_auto_enable_virtual_display();

  struct ensure_display_result {
    bool success;
    bool created_temporary;
    bool tracks_temporary_for_probe;
    GUID temporary_guid;
  };

  /**
   * @brief Ensures a display is available for capture/encoding.
   * If no active physical displays exist, automatically creates a temporary virtual display.
   * @return Result indicating success and whether a temporary display was created.
   */
  ensure_display_result ensure_display();

  /**
   * @brief Cleans up temporary display created by ensure_display().
   * @param result The result from ensure_display() call.
   * @param probe_succeeded True when probe finished successfully.
   * @param allow_temporary_teardown False keeps the temporary display retained.
   */
  void cleanup_ensure_display(const ensure_display_result &result, bool probe_succeeded, bool allow_temporary_teardown = true);
}  // namespace VDISPLAY
