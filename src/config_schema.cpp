/**
 * @file src/config_schema.cpp
 * @brief Definitions for the paired-channel configuration schema.
 *
 * Caracal: this table mirrors config::apply_config in src/config.cpp. Types and
 * ranges come from the int_between_f/double_between_f/string_restricted_f calls
 * there, enum value sets from the *_from_view parsers, and defaults from the
 * static initializers of the config globals. When apply_config learns or drops
 * a key, this table moves in the same commit.
 */
// standard includes
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>

// local includes
#include "config.h"
#include "config_schema.h"
#include "nvhttp.h"
#include "rtsp.h"

using namespace std::literals;

namespace config_schema {

  namespace {

    /**
     * @brief Parse a JSON number or decimal/hexadecimal string into an integer.
     *
     * @param value JSON value proposed by the client.
     * @param out Receives the parsed integer on success.
     * @return True when the whole value parsed as an integer.
     */
    bool parse_integer(const nlohmann::json &value, long long &out) {
      if (value.is_number_integer()) {
        out = value.get<long long>();
        return true;
      }
      if (value.is_string()) {
        const auto &text = value.get_ref<const std::string &>();
        std::string_view view = text;
        bool negative = false;
        if (!view.empty() && (view.front() == '+' || view.front() == '-')) {
          negative = view.front() == '-';
          view.remove_prefix(1);
        }
        int base = 10;
        if (view.size() > 2 && view.substr(0, 2) == "0x"sv) {
          base = 16;
          view.remove_prefix(2);
        }
        if (view.empty()) {
          return false;
        }
        unsigned long long magnitude = 0;
        auto [ptr, ec] = std::from_chars(view.data(), view.data() + view.size(), magnitude, base);
        if (ec != std::errc() || ptr != view.data() + view.size()) {
          return false;
        }
        out = negative ? -(long long) magnitude : (long long) magnitude;
        return true;
      }
      return false;
    }

    /**
     * @brief Parse a JSON number or numeric string into a double.
     *
     * @param value JSON value proposed by the client.
     * @param out Receives the parsed double on success.
     * @return True when the whole value parsed as a number.
     */
    bool parse_double(const nlohmann::json &value, double &out) {
      if (value.is_number()) {
        out = value.get<double>();
        return true;
      }
      if (value.is_string()) {
        const auto &text = value.get_ref<const std::string &>();
        if (text.empty()) {
          return false;
        }
        char *end = nullptr;
        out = std::strtod(text.c_str(), &end);
        return end == text.c_str() + text.size();
      }
      return false;
    }

    /**
     * @brief Whether a string is safe to write as a single config-file line.
     *
     * A line break in a value would let one key smuggle a second key = value
     * line into the file, so plain-text values must be single lines.
     *
     * @param text Proposed value text.
     * @return True when the text contains no line breaks.
     */
    bool single_line(const std::string &text) {
      return text.find('\n') == std::string::npos && text.find('\r') == std::string::npos;
    }

    /**
     * @brief Why a value cannot be written to the config file as plain text.
     *
     * The file has no quoting: the reader treats everything from a `#` to the end
     * of the line as a comment, even inside a value. A name like `Den #2` was
     * accepted, written, and read back as `Den `, and a JSON value holding a `#`
     * was cut off mid-document and failed to parse at the next start.
     *
     * @param text Proposed value text.
     * @return An error message, or std::nullopt when the text survives the file.
     */
    std::optional<std::string> plain_text_error(const std::string &text) {
      if (!single_line(text)) {
        return "value must not contain line breaks";
      }
      if (text.find('#') != std::string::npos) {
        return "value must not contain '#', which starts a comment in the config file";
      }
      return std::nullopt;
    }

    /**
     * @brief Range check an integer against the schema bounds.
     *
     * @param key Schema entry supplying the bounds.
     * @param parsed Parsed value.
     * @return An error message, or std::nullopt when in range.
     */
    std::optional<std::string> check_int_range(const key_schema_t &key, long long parsed) {
      // The parser reads every int key into an int. A bound the table leaves out
      // (`min_threads` has no maximum) used to let 3000000000 through, and the
      // host then read it back as a negative number.
      if (parsed < std::numeric_limits<int>::min() || parsed > std::numeric_limits<int>::max()) {
        return "value is outside the range of a 32-bit integer";
      }
      if (key.min && parsed < (long long) *key.min) {
        return "value must be at least " + std::to_string((long long) *key.min);
      }
      if (key.max && parsed > (long long) *key.max) {
        return "value must be at most " + std::to_string((long long) *key.max);
      }
      return std::nullopt;
    }

  }  // namespace

  const std::vector<key_schema_t> &keys() {
    using enum effect_e;
    // clang-format off
    static const std::vector<key_schema_t> table {
      // advanced actions: commands, not values, and first in serve order so a
      // client rendering groups in the order it receives them puts them at the
      // top of Advanced
      {.name = "reset_display_device_config", .type = "action", .group = "advanced", .effect = live},

      // encoder core
      {.name = "qp", .type = "int", .group = "encoder", .effect = next_stream, .min = 1, .max = 51, .default_value = 28},
      {.name = "hevc_mode", .type = "int", .group = "encoder", .effect = next_stream, .min = 0, .max = 3, .default_value = 0},
      {.name = "av1_mode", .type = "int", .group = "encoder", .effect = next_stream, .min = 0, .max = 3, .default_value = 0},
      {.name = "min_threads", .type = "int", .group = "encoder", .effect = next_stream, .min = 1, .default_value = 2},
      {.name = "sw_preset", .type = "enum", .group = "encoder", .effect = next_stream, .values = {"veryslow", "slower", "slow", "medium", "fast", "faster", "veryfast", "superfast", "ultrafast"}, .default_value = "superfast"},
      {.name = "sw_tune", .type = "string", .group = "encoder", .effect = next_stream, .default_value = "zerolatency"},

      // nvenc
      {.name = "nvenc_preset", .type = "int", .group = "encoder_nvenc", .effect = next_stream, .min = 1, .max = 7, .default_value = 1},
      {.name = "nvenc_vbv_increase", .type = "int", .group = "encoder_nvenc", .effect = next_stream, .min = 0, .max = 400, .default_value = 0},
      {.name = "nvenc_spatial_aq", .type = "bool", .group = "encoder_nvenc", .effect = next_stream, .default_value = false},
      {.name = "nvenc_twopass", .type = "enum", .group = "encoder_nvenc", .effect = next_stream, .values = {"disabled", "quarter_res", "full_res"}, .default_value = "disabled"},
      {.name = "nvenc_h264_cavlc", .type = "bool", .group = "encoder_nvenc", .effect = next_stream, .default_value = false},
      {.name = "nvenc_split_encode", .type = "enum", .group = "encoder_nvenc", .effect = next_stream, .values = {"disabled", "driver_decides", "enabled"}, .default_value = "driver_decides"},
      {.name = "nvenc_realtime_hags", .type = "bool", .group = "encoder_nvenc", .effect = next_stream, .default_value = true},
      {.name = "nvenc_opengl_vulkan_on_dxgi", .type = "bool", .group = "encoder_nvenc", .effect = next_stream, .default_value = true},
      {.name = "nvenc_latency_over_power", .type = "bool", .group = "encoder_nvenc", .effect = next_stream, .default_value = true},

      // quicksync
      {.name = "qsv_preset", .type = "enum", .group = "encoder_qsv", .effect = next_stream, .values = {"veryslow", "slower", "slow", "medium", "fast", "faster", "veryfast"}, .default_value = "medium"},
      {.name = "qsv_coder", .type = "enum", .group = "encoder_qsv", .effect = next_stream, .values = {"auto", "cabac", "cavlc"}, .default_value = "auto"},
      {.name = "qsv_slow_hevc", .type = "bool", .group = "encoder_qsv", .effect = next_stream, .default_value = false},

      // amd
      {.name = "amd_quality", .type = "enum", .group = "encoder_amd", .effect = next_stream, .values = {"balanced", "quality", "speed"}, .default_value = "balanced"},
      {.name = "amd_rc", .type = "enum", .group = "encoder_amd", .effect = next_stream, .values = {"cbr", "cqp", "vbr_latency", "vbr_peak"}, .default_value = "vbr_latency"},
      {.name = "amd_coder", .type = "enum", .group = "encoder_amd", .effect = next_stream, .values = {"auto", "cabac", "cavlc"}, .default_value = "auto"},
      {.name = "amd_usage", .type = "enum", .group = "encoder_amd", .effect = next_stream, .values = {"lowlatency", "lowlatency_high_quality", "transcoding", "ultralowlatency", "webcam"}, .default_value = "ultralowlatency"},
      {.name = "amd_preanalysis", .type = "bool", .group = "encoder_amd", .effect = next_stream, .default_value = false},
      {.name = "amd_vbaq", .type = "bool", .group = "encoder_amd", .effect = next_stream, .default_value = true},
      {.name = "amd_enforce_hrd", .type = "bool", .group = "encoder_amd", .effect = next_stream, .default_value = false},

      // VideoToolbox, VA-API and Vulkan are deliberately absent. video.cpp builds
      // encoder_t videotoolbox under __APPLE__ and encoder_t vaapi and encoder_t
      // vulkan under the linux block, so on the only platform Caracal ships for
      // there is no encoder behind those keys. Serving them offered a client ten
      // controls that could never change a stream.

      // capture/output
      // No .default_value, the same shape as encoder below: an absent default is
      // what makes a client render the empty value as an "Automatic" row rather
      // than a blank option, and empty really is auto-pick (WGC on 23H2+, Desktop
      // Duplication otherwise). The accepted set is exactly these three plus
      // empty; display() tests capture == "ddx" and capture.starts_with("wgc"),
      // and is_wgc_constant_mode() tests capture == "wgcc".
      {.name = "capture", .type = "enum", .group = "capture", .effect = next_stream, .values = {"ddx", "wgc", "wgcc"}},
      {.name = "encoder", .type = "enum", .group = "capture", .effect = next_stream, .values = {"nvenc", "quicksync", "amdvce", "software"}},
      {.name = "adapter_name", .type = "string", .group = "capture", .effect = next_stream, .default_value = ""},
      {.name = "output_name", .type = "enum_dynamic", .group = "capture", .effect = next_stream, .enum_source = "displays", .default_value = ""},
      {.name = "frame_limiter_auto_virtual_framegen", .type = "enum", .group = "capture", .effect = next_stream, .values = {"disabled", "enabled", "legacy"}, .default_value = "legacy"},

      // display device
      // Caracal: the two virtual-display keys the Headless toggle writes.
      // Serving them here is what lets a paired client write them. Values and
      // defaults mirror virtual_display_mode_from_view /
      // virtual_display_layout_from_view and the video_t initializer in
      // config.cpp.
      {.name = "virtual_display_mode", .type = "enum", .group = "display_device", .effect = next_stream, .values = {"disabled", "per_client", "shared"}, .default_value = "per_client"},
      {.name = "virtual_display_layout", .type = "enum", .group = "display_device", .effect = next_stream, .values = {"exclusive", "extended", "extended_primary", "extended_isolated", "extended_primary_isolated"}, .default_value = "exclusive"},
      {.name = "dd_configuration_option", .type = "enum", .group = "display_device", .effect = next_stream, .values = {"disabled", "verify_only", "ensure_active", "ensure_primary", "ensure_only_display"}, .default_value = "ensure_only_display"},
      {.name = "dd_resolution_option", .type = "enum", .group = "display_device", .effect = next_stream, .values = {"disabled", "auto", "manual"}, .default_value = "auto"},
      {.name = "dd_manual_resolution", .type = "string", .group = "display_device", .effect = next_stream, .default_value = ""},
      {.name = "dd_refresh_rate_option", .type = "enum", .group = "display_device", .effect = next_stream, .values = {"disabled", "auto", "manual"}, .default_value = "auto"},
      {.name = "dd_manual_refresh_rate", .type = "string", .group = "display_device", .effect = next_stream, .default_value = ""},
      {.name = "dd_hdr_option", .type = "enum", .group = "display_device", .effect = next_stream, .values = {"disabled", "auto"}, .default_value = "auto"},
      {.name = "dd_config_revert_delay", .type = "int", .group = "display_device", .effect = next_stream, .min = 0, .default_value = 60000},
      {.name = "dd_config_revert_on_disconnect", .type = "bool", .group = "display_device", .effect = next_stream, .default_value = true},
      // Caracal Color's host half. Gates both the SDR reference-white pin and
      // the POST /color-profile/apply endpoint; the client has its own toggle
      // and both must be on, the same shape as clipboard_sync.
      {.name = "caracal_color", .type = "bool", .group = "display_device", .effect = next_stream, .default_value = true},
      {.name = "dd_mode_remapping", .type = "json", .group = "display_device", .effect = next_stream, .default_value = nlohmann::json {{"mixed", nlohmann::json::array()}, {"resolution_only", nlohmann::json::array()}, {"refresh_rate_only", nlohmann::json::array()}}},
      {.name = "dd_wa_hdr_toggle_delay", .type = "int", .group = "display_device", .effect = next_stream, .min = 0, .max = 3000, .default_value = 0},
      {.name = "dd_wa_dummy_plug_hdr10", .type = "bool", .group = "display_device", .effect = next_stream, .default_value = false},
      {.name = "dd_always_restore_from_golden", .type = "bool", .group = "display_device", .effect = next_stream, .default_value = false},
      // Modelled as an enum rather than an int because apply_config accepts only this
      // ladder and logs-and-ignores anything else. An int range would let a client write
      // 137 and see it silently discarded.
      {.name = "dd_virtual_display_scale", .type = "enum", .group = "display_device", .effect = next_stream, .values = {"0", "100", "125", "150", "175", "200", "225", "250", "300", "350", "400", "450", "500"}, .default_value = "125"},
      {.name = "dd_virtual_display_permanent_count", .type = "int", .group = "display_device", .effect = next_stream, .min = 0, .max = config::SUNSHINE_VIRTUAL_DISPLAY_MAX_PERMANENT_COUNT, .default_value = 0},
      // Pre-rename spelling of dd_virtual_display_permanent_count. apply_config still
      // reads it as a fallback, so it stays writable for existing config files.
      {.name = "dd_vdd_static_monitor_count", .type = "int", .group = "display_device", .effect = next_stream, .min = 0, .max = config::SUNSHINE_VIRTUAL_DISPLAY_MAX_PERMANENT_COUNT, .default_value = 0, .deprecated = true},
      {.name = "dd_snapshot_exclude_devices", .type = "string_list", .group = "display_device", .effect = next_stream, .default_value = ""},

      // video limits
      {.name = "max_bitrate", .type = "int", .group = "video", .effect = next_stream, .min = 0, .default_value = 0},
      {.name = "minimum_fps_target", .type = "double", .group = "video", .effect = next_stream, .min = 0, .max = 1000, .default_value = 0},
      {.name = "wgc_pacing_smoothing", .type = "bool", .group = "capture", .effect = next_stream, .default_value = true},
      {.name = "wgc_constant_pacing", .type = "bool", .group = "capture", .effect = next_stream, .default_value = true},


      // paths and server identity
      {.name = "pkey", .type = "path", .group = "server", .effect = restart, .lockout = true},
      {.name = "cert", .type = "path", .group = "server", .effect = restart, .lockout = true},
      {.name = "sunshine_name", .type = "string", .group = "server", .effect = restart},
      {.name = "log_path", .type = "path", .group = "server", .effect = restart},
      {.name = "file_state", .type = "path", .group = "server", .effect = restart, .default_value = "sunshine_state.json"},
      // Display-lift state: virtual display ownership, snapshot exclusions, and the
      // persisted helper engine choice. Separate from file_state because the display
      // helper reads it as a second process; see statefile::caracal_state_path().
      {.name = "caracal_file_state", .type = "path", .group = "server", .effect = restart, .default_value = "caracal_state.json"},
      // Left blank, UPnP discovers this from the gateway and keeps it current,
      // so the row usually shows an address nobody typed. Setting it by hand
      // takes ownership back and stops the discovery from touching it.
      //
      // Restart, and a lockout key. Both are about the same hazard: this is the
      // address paired clients are told to come back to, so a wrong value is not
      // visible here, it is visible as a client that cannot reach the host from
      // outside the LAN. Restart makes the client confirm and land the change
      // through a restart rather than midway through a session, and lockout
      // makes it retype the value and keeps a Revert standing.
      {.name = "external_ip", .type = "string", .group = "server", .effect = restart, .default_value = "", .lockout = true},
      {.name = "pair_attempt_limit", .type = "int", .group = "server", .effect = live, .min = 1, .max = 100, .default_value = 5},
      {.name = "pair_lockout_minutes", .type = "int", .group = "server", .effect = live, .min = 1, .max = 1440, .default_value = 10},
      {.name = "global_prep_cmd", .type = "json", .group = "server", .effect = next_stream, .default_value = nlohmann::json::array(), .executes_command = true},

      // audio
      {.name = "audio_sink", .type = "string", .group = "audio", .effect = next_stream, .default_value = ""},
      {.name = "virtual_sink", .type = "string", .group = "audio", .effect = next_stream, .default_value = ""},
      {.name = "stream_audio", .type = "bool", .group = "audio", .effect = next_stream, .default_value = true},
    {.name = "mic_passthrough", .type = "bool", .group = "audio", .effect = next_stream, .default_value = true},

      // web ui legacy

      // stream
      {.name = "ping_timeout", .type = "int", .group = "stream", .effect = next_stream, .min = -1, .default_value = 10000},
      {.name = "lan_encryption_mode", .type = "int", .group = "stream", .effect = next_stream, .min = 0, .max = 2, .default_value = 0, .lockout = true},
      {.name = "wan_encryption_mode", .type = "int", .group = "stream", .effect = next_stream, .min = 0, .max = 2, .default_value = 1, .lockout = true},
      {.name = "packetsize", .type = "int", .group = "stream", .effect = next_stream, .min = 0, .max = 65535, .default_value = 0},
      {.name = "fec_percentage", .type = "int", .group = "stream", .effect = next_stream, .min = 1, .max = 255, .default_value = 20},

      // input
      {.name = "keybindings", .type = "int_map", .group = "input", .effect = next_stream, .default_value = nlohmann::json::array({0x10, 0xA0, 0x11, 0xA2, 0x12, 0xA4})},
      {.name = "back_button_timeout", .type = "int", .group = "input", .effect = next_stream, .min = -1, .default_value = -1},
      {.name = "key_repeat_frequency", .type = "double", .group = "input", .effect = next_stream, .min = 0, .default_value = 24.9},
      {.name = "key_repeat_delay", .type = "int", .group = "input", .effect = next_stream, .min = 0, .default_value = 500},
      {.name = "gamepad", .type = "enum_dynamic", .group = "input", .effect = next_stream, .enum_source = "gamepads"},
      {.name = "ds4_back_as_touchpad_click", .type = "bool", .group = "input", .effect = next_stream, .default_value = true},
      {.name = "motion_as_ds4", .type = "bool", .group = "input", .effect = next_stream, .default_value = true},
      {.name = "touchpad_as_ds4", .type = "bool", .group = "input", .effect = next_stream, .default_value = true},
      // ds5_inputtino_randomize_mac is deliberately absent: inputtino is the Linux
      // gamepad backend. Windows emulates pads through ViGEm, which never reads it.
      {.name = "mouse", .type = "bool", .group = "input", .effect = live, .default_value = true},
      {.name = "cursor_sync", .type = "bool", .group = "input", .effect = next_stream, .default_value = true},
      // Caracal Clipboard. next_stream, not live: sharing begins by taking a
      // baseline on both machines, and there is no honest baseline to take
      // halfway through a stream whose two clipboards have already diverged.
      {.name = "clipboard_sync", .type = "bool", .group = "input", .effect = next_stream, .default_value = true},
      {.name = "crate", .type = "bool", .group = "input", .effect = next_stream, .default_value = true},
      // A backstop, not the working limit: the client sets its own, lower one
      // (Serval defaults to 150 Mbps) so the encoder's bursts win. This only
      // bounds a client that sets none.
      {.name = "crate_rate_mbps", .type = "int", .group = "input", .effect = next_stream, .min = 0, .max = 10000, .default_value = 1000},
      {.name = "keyboard", .type = "bool", .group = "input", .effect = live, .default_value = true},
      {.name = "controller", .type = "bool", .group = "input", .effect = live, .default_value = true},
      {.name = "always_send_scancodes", .type = "bool", .group = "input", .effect = next_stream, .default_value = true},
      {.name = "high_resolution_scrolling", .type = "bool", .group = "input", .effect = next_stream, .default_value = true},
      {.name = "native_pen_touch", .type = "bool", .group = "input", .effect = next_stream, .default_value = true},

      // misc server
      {.name = "notify_pre_releases", .type = "bool", .group = "server", .effect = live, .default_value = false},
      {.name = "address_family", .type = "enum", .group = "server", .effect = restart, .values = {"ipv4", "both"}, .default_value = "both", .lockout = true},
      {.name = "upnp", .type = "bool", .group = "server", .effect = restart, .default_value = false},
      {.name = "locale", .type = "enum", .group = "server", .effect = restart, .values = {"bg", "cs", "de", "en", "en_GB", "en_US", "es", "fr", "hu", "it", "ja", "ko", "pl", "pt", "pt_BR", "ru", "sv", "tr", "uk", "vi", "zh", "zh_TW"}, .default_value = "en"},
      {.name = "min_log_level", .type = "enum", .group = "server", .effect = restart, .values = {"verbose", "debug", "info", "warning", "error", "fatal", "none"}, .default_value = "info"},
    };
    // clang-format on
    return table;
  }

  const key_schema_t *find_key(std::string_view name) {
    for (const auto &key : keys()) {
      if (key.name == name) {
        return &key;
      }
    }
    return nullptr;
  }

  std::optional<std::string> validate(const key_schema_t &key, const nlohmann::json &value, nlohmann::json &normalized) {
    // Actions are checked before the removal case below, because there is no
    // stored value for a null to remove: the key is a command, and the only
    // thing a caller can say about it is whether to run it.
    if (key.type == "action") {
      if (!value.is_boolean()) {
        return "expected a boolean";
      }
      normalized = value;
      return std::nullopt;
    }

    // null and the empty string both mean "remove the key, fall back to the default",
    // matching merge_config's removal semantics.
    if (value.is_null() || (value.is_string() && value.get_ref<const std::string &>().empty())) {
      normalized = nullptr;
      return std::nullopt;
    }

    const auto &type = key.type;

    if (type == "int") {
      long long parsed;
      if (!parse_integer(value, parsed)) {
        return "expected an integer";
      }
      if (auto err = check_int_range(key, parsed)) {
        return err;
      }
      normalized = parsed;
      return std::nullopt;
    }

    if (type == "double") {
      double parsed;
      if (!parse_double(value, parsed) || !std::isfinite(parsed)) {
        // `nan` and `inf` parse as numbers and slip past both range checks,
        // because every comparison with NaN is false.
        return "expected a number";
      }
      if (key.min && parsed < *key.min) {
        return "value must be at least " + std::to_string(*key.min);
      }
      if (key.max && parsed > *key.max) {
        return "value must be at most " + std::to_string(*key.max);
      }
      normalized = parsed;
      return std::nullopt;
    }

    if (type == "bool") {
      if (!value.is_boolean()) {
        return "expected a boolean";
      }
      normalized = value;
      return std::nullopt;
    }

    if (type == "string" || type == "path" || type == "enum_dynamic") {
      if (!value.is_string()) {
        return "expected a string";
      }
      if (auto err = plain_text_error(value.get_ref<const std::string &>())) {
        return err;
      }
      normalized = value;
      return std::nullopt;
    }

    if (type == "enum") {
      if (!value.is_string()) {
        return "expected a string";
      }
      const auto &text = value.get_ref<const std::string &>();
      for (const auto &allowed : key.values) {
        if (text == allowed) {
          normalized = value;
          return std::nullopt;
        }
      }
      std::string err = "value must be one of:";
      for (const auto &allowed : key.values) {
        err += ' ';
        err += allowed;
      }
      return err;
    }

    if (type == "int_map") {
      if (!value.is_array() || value.size() % 2 != 0) {
        return "expected an array of integers with an even number of elements";
      }
      nlohmann::json flat = nlohmann::json::array();
      for (const auto &element : value) {
        long long parsed;
        if (!parse_integer(element, parsed)) {
          return "expected an array of integers with an even number of elements";
        }
        if (parsed < std::numeric_limits<int>::min() || parsed > std::numeric_limits<int>::max()) {
          return "values must fit a 32-bit integer";
        }
        flat.push_back(parsed);
      }
      normalized = flat;
      return std::nullopt;
    }

    if (type == "string_list") {
      if (value.is_string()) {
        if (auto err = plain_text_error(value.get_ref<const std::string &>())) {
          return err;
        }
        normalized = value;
        return std::nullopt;
      }
      if (!value.is_array()) {
        return "expected an array of strings or a comma-separated string";
      }
      std::string joined;
      for (const auto &element : value) {
        if (!element.is_string()) {
          return "expected an array of strings or a comma-separated string";
        }
        const auto &item = element.get_ref<const std::string &>();
        if (!single_line(item) || item.find(',') != std::string::npos) {
          return "list entries must not contain line breaks or commas";
        }
        if (item.find('#') != std::string::npos) {
          return "list entries must not contain '#', which starts a comment in the config file";
        }
        if (!joined.empty()) {
          joined += ',';
        }
        joined += item;
      }
      normalized = joined;
      return std::nullopt;
    }

    if (type == "json") {
      // The value is written on one line with a `#` still in it if it has one,
      // and the reader cuts a line at its first `#`: the document that comes
      // back is truncated and no longer parses.
      if (value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace).find('#') != std::string::npos) {
        return "value must not contain '#', which starts a comment in the config file";
      }
      // Validate the shapes the two consumers require, since a malformed value
      // in the file would make the boost::property_tree parse throw at startup.
      if (key.name == "global_prep_cmd") {
        if (!value.is_array()) {
          return "expected an array of {do, undo, elevated} objects";
        }
        for (const auto &element : value) {
          if (!element.is_object()) {
            return "expected an array of {do, undo, elevated} objects";
          }
          if (element.contains("do") && !element.at("do").is_string()) {
            return "'do' must be a string";
          }
          if (element.contains("undo") && !element.at("undo").is_string()) {
            return "'undo' must be a string";
          }
          if (element.contains("elevated") && !element.at("elevated").is_boolean()) {
            return "'elevated' must be a boolean";
          }
        }
        normalized = value;
        return std::nullopt;
      }
      if (key.name == "dd_mode_remapping") {
        static constexpr std::array required_lists {"mixed", "resolution_only", "refresh_rate_only"};
        static constexpr std::array entry_fields {"requested_resolution", "requested_fps", "final_resolution", "final_refresh_rate"};
        if (!value.is_object()) {
          return "expected an object with mixed, resolution_only and refresh_rate_only arrays";
        }
        for (const auto &list_name : required_lists) {
          const auto it = value.find(list_name);
          if (it == value.end() || !it->is_array()) {
            return "expected an object with mixed, resolution_only and refresh_rate_only arrays";
          }
          for (const auto &entry : *it) {
            if (!entry.is_object()) {
              return "remapping entries must be objects";
            }
            for (const auto &field : entry_fields) {
              const auto field_it = entry.find(field);
              if (field_it != entry.end() && !field_it->is_string()) {
                return "remapping entry fields must be strings";
              }
            }
          }
        }
        normalized = value;
        return std::nullopt;
      }
      if (!value.is_object() && !value.is_array()) {
        return "expected a JSON object or array";
      }
      normalized = value;
      return std::nullopt;
    }

    return "unhandled schema type";
  }

  nlohmann::json schema_json() {
    nlohmann::json out = nlohmann::json::array();
    for (const auto &key : keys()) {
      nlohmann::json entry;
      entry["name"] = std::string {key.name};
      entry["type"] = std::string {key.type};
      entry["group"] = std::string {key.group};
      entry["effect"] = std::string {effect_name(key.effect)};
      if (key.min || key.max) {
        auto bound = [&key](const std::optional<double> &value) -> nlohmann::json {
          if (!value) {
            return nullptr;
          }
          if (key.type == "double") {
            return *value;
          }
          return (long long) *value;
        };
        entry["range"] = nlohmann::json::array({bound(key.min), bound(key.max)});
      }
      if (!key.values.empty()) {
        nlohmann::json values = nlohmann::json::array();
        for (const auto &value : key.values) {
          values.push_back(std::string {value});
        }
        entry["values"] = values;
      }
      if (!key.enum_source.empty()) {
        entry["enum_source"] = std::string {key.enum_source};
      }
      if (!key.default_value.is_null()) {
        entry["default"] = key.default_value;
      }
      if (key.deprecated) {
        entry["deprecated"] = true;
      }
      if (key.lockout) {
        entry["lockout"] = true;
      }
      if (key.executes_command) {
        // The host runs this key's value as a shell command, so it is read-only
        // over the paired channel: POST /config refuses it. The client greys it
        // out on "writable": false and can explain why with "executes_command".
        entry["executes_command"] = true;
        entry["writable"] = false;
      }
      out.push_back(entry);
    }
    return out;
  }

  bool apply_live(const key_schema_t &key, const nlohmann::json &normalized) {
    // An action ran during the merge, which is the only place that sees the
    // write commit. Nothing is left to store, and saying so keeps it out of the
    // "declared live but had no live apply path" warning below the caller.
    if (key.type == "action") {
      return true;
    }

    if (key.type == "int") {
      // Both live int keys are the pairing rate limit. nvhttp reads them while
      // it holds its own failure-list mutex, so a torn read is not possible on
      // any target this builds for; the store is the same shape as the four
      // bools below and carries the same caveat.
      const int value = normalized.is_number_integer() ? normalized.get<int>() : key.default_value.get<int>();
      if (key.name == "pair_attempt_limit") {
        config::nvhttp.pair_attempt_limit = value;
        return true;
      }
      if (key.name == "pair_lockout_minutes") {
        config::nvhttp.pair_lockout_minutes = value;
        return true;
      }
      return false;
    }

    if (key.type != "bool") {
      return false;
    }
    const bool value = normalized.is_boolean() ? normalized.get<bool>() : key.default_value.get<bool>();
    if (key.name == "mouse") {
      config::input.mouse = value;
      return true;
    }
    if (key.name == "keyboard") {
      config::input.keyboard = value;
      return true;
    }
    if (key.name == "controller") {
      config::input.controller = value;
      return true;
    }
    if (key.name == "notify_pre_releases") {
      config::sunshine.notify_pre_releases = value;
      return true;
    }
    return false;
  }

  std::string_view effect_name(effect_e effect) {
    switch (effect) {
      case effect_e::live:
        return "live"sv;
      case effect_e::next_stream:
        return "next-stream"sv;
      case effect_e::restart:
        return "restart"sv;
    }
    return "restart"sv;
  }

}  // namespace config_schema
