/**
 * @file src/config.h
 * @brief Declarations for the configuration of Sunshine.
 */
#pragma once

// standard includes
#include <array>
#include <bitset>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// local includes
#include "nvenc/nvenc_config.h"

namespace config {
  // Valid range for the packetsize limit
  constexpr int PACKETSIZE_MIN = 200;  ///< Lowest accepted configured packet size in bytes.
  constexpr int PACKETSIZE_MAX = 65535;  ///< Highest accepted configured packet size in bytes.
  constexpr int PACKETSIZE_SMALL = 500;  ///< Conservative packet size used for low-MTU links.
  constexpr int PACKETSIZE_LARGE = 1456;  ///< Default large packet size that avoids common MTU fragmentation.

  constexpr int SUNSHINE_VIRTUAL_DISPLAY_MAX_PERMANENT_COUNT = 4;  ///< Highest allowed count of always-present virtual displays.

  // track modified config options
  inline std::unordered_map<std::string, std::string> modified_config_settings;  ///< Configuration keys changed during the current parse or UI update.

  /**
   * @brief Configuration keys whose values must be hidden in logs.
   *
   * Empty, and the mechanism is kept anyway. Its only entry was the web
   * interface's CSRF origin list; nothing the host reads now is a secret. A key
   * that is one belongs here, and finding the check already in place is cheaper
   * than noticing later that it was removed along with its last user.
   */
  inline constexpr std::array<std::string_view, 0> redacted_config {};

  /**
   * @brief Log configuration entries and optionally mark them for persistence.
   *
   * @param vars Parsed configuration entries to log.
   * @param save Whether modified configuration values should be written back to disk.
   */
  void log_config_settings(const std::unordered_map<std::string, std::string> &vars, bool save);

  /**
   * @brief Video encoder, capture, and color settings loaded from configuration.
   */
  struct video_t {
    /**
     * @brief Selects how streams pick between physical and virtual displays.
     */
    enum class virtual_display_mode_e {
      disabled,  ///< Use physical display (output_name)
      per_client,  ///< Create unique virtual display per client
      shared  ///< Use single shared virtual display for all clients
    };

    /**
     * @brief Selects how a virtual display coexists with physical displays.
     */
    enum class virtual_display_layout_e {
      exclusive,  ///< Deactivate all other displays (only the virtual display stays visible)
      extended,  ///< Keep other displays active and extend the desktop with the virtual display
      extended_primary,  ///< Extend the desktop and force the virtual display to be primary
      extended_isolated,  ///< Extend the desktop and move the virtual display far away from other monitors
      extended_primary_isolated  ///< Extend the desktop, force the virtual display to be primary, and isolate it
    };

    // ffmpeg params
    /**
     * @brief Quantization parameter used by encoders where higher values trade quality for compression.
     */
    int qp;  // higher == more compression and less quality

    int hevc_mode;  ///< HEVC support mode advertised to clients.
    int av1_mode;  ///< AV1 support mode advertised to clients.

    int min_threads;  ///< Minimum number of threads or slices for CPU encoding.

    struct {
      std::string sw_preset;
      std::string sw_tune;
      std::optional<int> svtav1_preset;
    } sw;  ///< Software encoder options.

    nvenc::nvenc_config nv;  ///< NVIDIA NVENC encoder settings.
    bool nv_realtime_hags;  ///< Enable the NVIDIA realtime HAGS workaround.
    bool nv_opengl_vulkan_on_dxgi;  ///< Prefer NVIDIA OpenGL/Vulkan-on-DXGI interop.
    bool nv_sunshine_high_power_mode;  ///< Request NVIDIA high-power mode for Sunshine.

    struct {
      int preset;
      int multipass;
      int h264_coder;
      int aq;
      int vbv_percentage_increase;
    } nv_legacy;  ///< Legacy NVIDIA encoder options kept for config compatibility.

    struct {
      std::optional<int> qsv_preset;
      std::optional<int> qsv_cavlc;
      bool qsv_slow_hevc;
    } qsv;  ///< Intel Quick Sync encoder options.

    struct {
      std::optional<int> amd_usage_h264;
      std::optional<int> amd_usage_hevc;
      std::optional<int> amd_usage_av1;
      std::optional<int> amd_rc_h264;
      std::optional<int> amd_rc_hevc;
      std::optional<int> amd_rc_av1;
      std::optional<int> amd_enforce_hrd;
      std::optional<int> amd_quality_h264;
      std::optional<int> amd_quality_hevc;
      std::optional<int> amd_quality_av1;
      std::optional<int> amd_preanalysis;
      std::optional<int> amd_vbaq;
      int amd_coder;
    } amd;  ///< AMD AMF encoder options.

    struct {
      int vt_allow_sw;
      int vt_require_sw;
      int vt_realtime;
      int vt_coder;
    } vt;  ///< VideoToolbox encoder options.

    struct {
      std::optional<int> blbrc;
      std::optional<int> vaapi_quality;
      std::optional<int> vaapi_rc;
      std::string vaapi_rc_str;
      bool strict_rc_buffer;
    } vaapi;  ///< VA-API encoder options.

    struct {
      int tune;  // 0=default, 1=hq, 2=ll, 3=ull, 4=lossless
      int rc_mode;  // 0=driver, 1=cqp, 2=cbr, 4=vbr
    } vk;  ///< Vulkan encoder options.

    std::string capture;  ///< Capture backend name selected by configuration.
    std::string encoder;  ///< Encoder backend name selected by configuration.
    std::string adapter_name;  ///< Display adapter name selected in configuration.
    std::string output_name;  ///< Display output name selected in configuration.

    virtual_display_mode_e virtual_display_mode;  ///< How streams pick between physical and virtual displays.
    virtual_display_layout_e virtual_display_layout;  ///< How a virtual display coexists with physical displays.

    /**
     * @brief Display-device integration settings.
     */
    struct dd_t {
      /**
       * @brief Compatibility workarounds for display-device control.
       */
      struct workarounds_t {
        std::chrono::milliseconds hdr_toggle_delay;  ///< Specify whether to apply HDR high-contrast color workaround and what delay to use.
        bool dummy_plug_hdr10;  ///< Force 30 Hz and HDR for physical dummy plugs (requires VSYNC override).
      };

      /**
       * @brief Selects how Sunshine prepares the active display before streaming.
       */
      enum class config_option_e {
        disabled,  ///< Disable the configuration for the device.
        verify_only,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_active,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_primary,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_only_display  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
      };

      /**
       * @brief Selects how Sunshine chooses the stream display resolution.
       */
      enum class resolution_option_e {
        disabled,  ///< Do not change resolution.
        automatic,  ///< Change resolution and use the one received from Moonlight.
        manual  ///< Change resolution and use the manually provided one.
      };

      /**
       * @brief Selects how Sunshine chooses the stream display refresh rate.
       */
      enum class refresh_rate_option_e {
        disabled,  ///< Do not change refresh rate.
        automatic,  ///< Change refresh rate and use the one received from Moonlight.
        manual  ///< Change refresh rate and use the manually provided one.
      };

      /**
       * @brief Selects how Sunshine handles HDR state for the stream display.
       */
      enum class hdr_option_e {
        disabled,  ///< Do not change HDR settings.
        automatic  ///< Change HDR settings and use the state requested by Moonlight.
      };

      /**
       * @brief Single display mode remapping rule from configuration.
       */
      struct mode_remapping_entry_t {
        std::string requested_resolution;  ///< Resolution string requested by the client.
        std::string requested_fps;  ///< Refresh-rate string requested by the client.
        std::string final_resolution;  ///< Resolution string to apply after remapping.
        std::string final_refresh_rate;  ///< Refresh-rate string to apply after remapping.
      };

      /**
       * @brief Collection of display mode remapping rules.
       */
      struct mode_remapping_t {
        std::vector<mode_remapping_entry_t> mixed;  ///< To be used when `resolution_option` and `refresh_rate_option` is set to `automatic`.
        std::vector<mode_remapping_entry_t> resolution_only;  ///< To be use when only `resolution_option` is set to `automatic`.
        std::vector<mode_remapping_entry_t> refresh_rate_only;  ///< To be use when only `refresh_rate_option` is set to `automatic`.
      };

      config_option_e configuration_option;  ///< Display-preparation mode selected by configuration.
      resolution_option_e resolution_option;  ///< Resolution-selection mode selected by configuration.
      std::string manual_resolution;  ///< Manual resolution in case `resolution_option == resolution_option_e::manual`.
      refresh_rate_option_e refresh_rate_option;  ///< Refresh-rate selection mode selected by configuration.
      std::string manual_refresh_rate;  ///< Manual refresh rate in case `refresh_rate_option == refresh_rate_option_e::manual`.
      hdr_option_e hdr_option;  ///< HDR-selection mode selected by configuration.
      std::chrono::milliseconds config_revert_delay;  ///< Time to wait before reverting settings after a stream ends.
      bool config_revert_on_disconnect;  ///< Specify whether to revert display configuration on client disconnect.

      bool always_restore_from_golden;  ///< When true, prefer golden snapshot over session snapshots during restore (reduces stuck virtual screens).
      int virtual_display_scale_percent;  ///< Windows scale for virtual displays (0 preserves Windows' existing choice).
      int virtual_display_permanent_count;  ///< Number of always-present virtual displays to request when explicitly configured.
      bool virtual_display_permanent_count_configured;  ///< False preserves installs that predate this setting.
      std::vector<std::string> snapshot_exclude_devices;  ///< Device IDs to skip when saving display snapshots.
      mode_remapping_t mode_remapping;  ///< Display mode remapping rules grouped by automatic selection mode.
      workarounds_t wa;  ///< Display-device compatibility workarounds.
    } dd;  ///< Display-device integration settings.

    int max_bitrate;  ///< Maximum bitrate ceiling in kbps for bitrate requested from the client.
    double minimum_fps_target;  ///< Lowest framerate that will be used when streaming. Range 0-1000, 0 = half of client's requested framerate.
    bool wgc_pacing_smoothing;  ///< Smooth WGC delivered frame cadence under low-latency (Reflex) source caps by snapping the pacing-group re-anchor back onto the prior grid instead of the jittery arrival phase. Disable for byte-for-byte legacy pacing.
    /// Hold the client's frame cadence on the WGC path by forwarding the cached frame when no
    /// new one has landed, and by clamping the snapshot grace to fit inside one client frame
    /// interval. Without it the flat 6 ms grace exceeds the interval above ~166 fps, every slot
    /// busts the pacing group, and capture collapses to the compositor's publish rate.
    ///
    /// This is the behaviour `capture = wgcc` selects, split out so it can default on without
    /// `capture` having to name a backend. Naming one would make `wgc_requested` true in
    /// platf::display(), which both skips the Windows 23H2 gate and turns a failed WGC helper
    /// into no capture at all instead of a fall back to Desktop Duplication.
    ///
    /// Read only from display_wgc.cpp, so a session that fell back to DXGI never consults it.
    bool wgc_constant_pacing;
    bool caracal_color;  ///< Caracal Color master switch: honour the client's SDR reference white pin and its display color profile mirror. Off refuses both.
  };

  /**
   * @brief Audio capture and encoder settings loaded from configuration.
   */
  struct audio_t {
    std::string sink;  ///< Audio output device/sink to use for audio capture
    std::string virtual_sink;  ///< Virtual audio sink for audio routing
    bool stream;  ///< Enable audio streaming to clients
    bool mic_passthrough;  ///< Play the client's microphone into the Steam Streaming Microphone
  };

  /**
   * @brief Encryption policy that always sends unencrypted video.
   */
  constexpr int ENCRYPTION_MODE_NEVER = 0;  // Never use video encryption, even if the client supports it
  /**
   * @brief Encryption policy that uses encrypted video only when the client supports it.
   */
  constexpr int ENCRYPTION_MODE_OPPORTUNISTIC = 1;  // Use video encryption if available, but stream without it if not supported
  /**
   * @brief Encryption policy that rejects clients without video encryption support.
   */
  constexpr int ENCRYPTION_MODE_MANDATORY = 2;  // Always use video encryption and refuse clients that can't encrypt

  /**
   * @brief Network stream settings shared by audio, video, and control channels.
   */
  struct stream_t {
    std::chrono::milliseconds ping_timeout;  ///< Timeout used when waiting for client ping responses.

    int fec_percentage;  ///< Percentage of forward-error-correction packets to add to the stream.

    // Video encryption settings for LAN and WAN streams
    int lan_encryption_mode;  ///< Video encryption policy for LAN clients.
    int wan_encryption_mode;  ///< Video encryption policy for WAN clients.

    // Limit the packetsize to avoid fragmentation on a low MTU link
    int packetsize;  ///< Maximum payload size for network packets.
  };

  /**
   * @brief HTTP and HTTPS settings used by the GameStream pairing server.
   */
  struct nvhttp_t {
    // Could be any of the following values:
    // pc|lan|wan

    std::string pkey;  ///< Private key PEM string or path.
    std::string cert;  ///< Certificate PEM string or path.

    std::string sunshine_name;  ///< Host name advertised to Moonlight clients.

    std::string file_state;  ///< Path to the persisted Sunshine state file.
    std::string caracal_file_state;  ///< Path to the persisted display-lift state file.

    std::string external_ip;  ///< External address advertised to clients when configured.

    int pair_attempt_limit;  ///< Wrong pairing PINs tolerated inside pair_lockout_minutes before pairing is refused.
    int pair_lockout_minutes;  ///< Sliding window, in minutes, over which wrong pairing PINs are counted.
  };

  /**
   * @brief Input emulation settings loaded from configuration.
   */
  struct input_t {
    std::unordered_map<int, int> keybindings;  ///< Client keycode to platform keycode bindings.

    std::chrono::milliseconds back_button_timeout;  ///< Hold duration that turns a controller Back button into a special action.
    std::chrono::milliseconds key_repeat_delay;  ///< Delay before repeating a held keyboard key.
    std::chrono::duration<double> key_repeat_period;  ///< Interval between repeated keyboard key events.

    std::string gamepad;  ///< Virtual controller backend selected by configuration.
    bool ds4_back_as_touchpad_click;  ///< Map the DS4 Back button to a touchpad click.
    bool motion_as_ds4;  ///< Expose motion controls through the DS4 protocol.
    bool touchpad_as_ds4;  ///< Expose touchpad input through the DS4 protocol.
    bool ds5_inputtino_randomize_mac;  ///< Randomize the inputtino DualSense MAC address.

    bool keyboard;  ///< Enable keyboard input from clients.
    bool mouse;  ///< Enable mouse input from clients.
    bool cursor_sync;  ///< Allow clients to exchange native cursor ownership and position.
    bool clipboard_sync;  ///< Share one clipboard with the streaming client (Caracal Clipboard).
    bool crate;  ///< Transfer files with the streaming client (Caracal Crate). Needs `clipboard_sync`.
    bool controller;  ///< Enable controller input from clients.

    bool always_send_scancodes;  ///< Always send keyboard scancodes when available.

    bool high_resolution_scrolling;  ///< Enable high-resolution mouse-wheel events.
    bool native_pen_touch;  ///< Enable native pen and touch injection.

    /**
     * @brief Ceiling for Caracal Crate while a stream is running, in Mbps.
     *
     * A thousand by default, which leaves the real limit to the client: Serval
     * paces every range it asks for or sends against its own setting, 150 Mbps
     * unless the person changed it, and that is the number people see and set.
     * This one is the host's backstop, for a client with no limit of its own.
     * Zero removes it.
     */
    int crate_rate_mbps;
  };

  /**
   * @brief Virtual-display capture policy settings.
   *
   * Vibeshine's stream frame limiter proper -- an enable switch, a provider selector,
   * an FPS cap and a VSync override, all driven by frame_limiter.cpp against the NVIDIA
   * control panel -- is not part of this fork. Only the virtual-display capture policy
   * came across, and it is the only thing this struct still carries.
   */
  struct frame_limiter_t {
    /**
     * @brief Virtual-display capture policy selected by configuration.
     */
    enum class virtual_display_capture_mode_e {
      enabled,  ///< Dynamically switch between 1x desktop and 4x game refresh with a matching limiter.
      disabled,  ///< Leave automatic refresh adjustment and the virtual-display limiter off.
      legacy,  ///< Use a fixed 2x refresh.
    };

    virtual_display_capture_mode_e virtual_display_capture_mode {
      virtual_display_capture_mode_e::legacy
    };  ///< Virtual-display capture policy. Caracal defaults this to the fixed 2x refresh, because
        ///< game-aware switching drives the virtual display to 4x the stream rate the moment a
        ///< fullscreen window comes forward, which is 960 Hz on a 240 fps stream.

    /**
     * @return Whether the virtual-display limiter is enabled.
     */
    [[nodiscard]] bool virtual_display_limiter_enabled() const {
      return virtual_display_capture_mode != virtual_display_capture_mode_e::disabled;
    }

    /**
     * @return Whether game-aware virtual-display refresh switching is enabled.
     */
    [[nodiscard]] bool game_aware_virtual_display_refresh_enabled() const {
      return virtual_display_capture_mode == virtual_display_capture_mode_e::enabled;
    }

    /**
     * @return Fixed refresh multiplier applied to virtual displays.
     */
    [[nodiscard]] int fixed_virtual_display_refresh_multiplier() const {
      return virtual_display_capture_mode == virtual_display_capture_mode_e::legacy ? 2 : 1;
    }
  };

  namespace flag {
    /**
     * @brief Enumerates supported flag options.
     */
    enum flag_e : std::size_t {
      PIN_STDIN = 0,  ///< Read PIN from stdin instead of http
      FRESH_STATE,  ///< Do not load or save state
      FORCE_VIDEO_HEADER_REPLACE,  ///< force replacing headers inside video data
      UPNP,  ///< Try Universal Plug 'n Play
      CONST_PIN,  ///< Use "universal" pin
      FLAG_SIZE  ///< Number of flags
    };
  }  // namespace flag

  /**
   * @brief External preparation command plus its privilege requirement.
   */
  struct prep_cmd_t {
    /**
     * @brief Build a preparation command entry from parsed configuration data.
     *
     * @param do_cmd Command to run before a Desktop stream starts.
     * @param undo_cmd Command to run after the Desktop stream ends.
     * @param elevated Whether the command should run with elevated privileges.
     */
    prep_cmd_t(std::string &&do_cmd, std::string &&undo_cmd, bool &&elevated):
        do_cmd(std::move(do_cmd)),
        undo_cmd(std::move(undo_cmd)),
        elevated(std::move(elevated)) {
    }

    /**
     * @brief Build a preparation command entry from parsed configuration data.
     *
     * @param do_cmd Command to run before a Desktop stream starts.
     * @param elevated Whether the command should run with elevated privileges.
     */
    explicit prep_cmd_t(std::string &&do_cmd, bool &&elevated):
        do_cmd(std::move(do_cmd)),
        elevated(std::move(elevated)) {
    }

    std::string do_cmd;  ///< Command to run before a Desktop stream starts.
    std::string undo_cmd;  ///< Command to run after the Desktop stream ends.
    bool elevated;  ///< Whether the process should be launched elevated.
  };

  /**
   * @brief Top-level Sunshine configuration and credential state.
   */
  struct sunshine_t {
    std::string locale;  ///< Locale selected for Sunshine UI and log messages.
    int min_log_level;  ///< Minimum severity level written to the configured log sink.
    std::bitset<flag::FLAG_SIZE> flags;  ///< Runtime flags parsed from command-line options.


    std::string config_file;  ///< Path to the active Sunshine configuration file.

    /**
     * @brief Command-line options parsed before configuration loading.
     */
    struct cmd_t {
      std::string name;  ///< Executable name from the command line.
      int argc;  ///< Number of command-line arguments.
      char **argv;  ///< Command-line argument vector.
    } cmd;  ///< Command line used to launch the Caracal process.

    std::string address_family;  ///< Address family requested for listening sockets.

    std::string log_file;  ///< Path to the configured log file.
    bool notify_pre_releases;  ///< Notify users about pre-release updates.
    std::vector<prep_cmd_t> prep_cmds;  ///< Preparation commands executed around a desktop stream.

    // List of allowed origins for CSRF protection (e.g., "https://example.com,https://app.example.com")
    // Comma-separated list of additional origins.
  };

  extern video_t video;
  extern audio_t audio;
  extern stream_t stream;
  extern nvhttp_t nvhttp;
  extern input_t input;
  extern frame_limiter_t frame_limiter;
  extern sunshine_t sunshine;

  /**
   * @brief Set or clear the runtime, non-persisted display output override.
   *
   * @param output_name Output name to use for capture; std::nullopt clears the override.
   */
  void set_runtime_output_name_override(std::optional<std::string> output_name);
  /**
   * @brief Get the runtime, non-persisted display output override.
   *
   * @return Overridden output name, or std::nullopt when no override is active.
   */
  std::optional<std::string> runtime_output_name_override();

  /**
   * @brief Parse serialized text into the corresponding runtime representation.
   *
   * @param argc Number of command-line arguments.
   * @param argv Command-line argument vector.
   * @return 0 on success; nonzero when command-line or configuration parsing fails.
   */
  int parse(int argc, char *argv[]);

  /**
   * @brief Result of config::reapply().
   */
  struct reapply_result_t {
    bool applied;  ///< True when the file was parsed and applied without error.
    bool encoder_probe_inputs_changed;  ///< True when a key the encoder probe bakes into its cached choice changed.
  };

  /**
   * @brief Re-read the configuration file and apply it to the running process.
   *
   * Caracal: called at session setup, while no stream session is active, so
   * keys the schema classes as live or next-stream take effect without a host
   * restart. Keys classed as restart keep the values bound at startup. The
   * apply starts from the defaults captured before the first parse, so a key
   * removed from the file reverts to its default instead of sticking at the
   * last applied value. Never throws; a parse or apply failure is logged and
   * reported through the result.
   */
  reapply_result_t reapply();
  /**
   * @brief Parse Sunshine configuration text into key-value entries.
   *
   * @param file_content Raw configuration file contents to parse.
   * @return Parsed configuration key-value entries.
   */
  std::unordered_map<std::string, std::string> parse_config(const std::string_view &file_content);
}  // namespace config
