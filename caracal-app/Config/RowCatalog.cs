namespace Caracal.App.Config;

/// <summary>
/// The content spec for rendering config rows: section titles and order, the
/// simple set, and the plain-English title and description for every key. Rows
/// render from the schema the host serves; this catalog only decorates them.
///
/// Serval also renders the paired-host editor from this schema. Keep the shared
/// labels and descriptions aligned between both apps; command-bearing keys are
/// editable only in Caracal's local UI.
///
/// Titles name the thing the setting controls. Descriptions say what the host
/// does with the value, with a concrete example of the effect where one fits,
/// and they do not tell the reader when they should want it.
/// </summary>
public static class RowCatalog
{
    /// <summary>Group id -> section title, in fixed render order.</summary>
    public static readonly IReadOnlyList<(string Group, string Title)> Sections =
    [
        ("advanced", "Commands"),
        ("capture", "Capture"),
        ("display_device", "Display"),
        ("video", "Video Limits"),
        ("encoder", "Encoder"),
        ("encoder_nvenc", "NVIDIA Encoder"),
        ("encoder_qsv", "Intel Encoder"),
        ("encoder_amd", "AMD Encoder"),
        ("audio", "Audio"),
        ("input", "Input"),
        ("stream", "Streaming"),
        ("server", "Server"),
    ];

    /// <summary>
    /// The always-visible simple page, by key, in order. Everything else sits
    /// behind the Advanced toggle.
    ///
    /// This was nine rows. HDR, the encoder choice, the bitrate ceiling, the
    /// emulated controller type and the audio switch moved to Advanced: each
    /// one is a correct default that a working setup never touches, and the
    /// ones left decide what a stream even shows. Crate joined them because
    /// it is a feature somebody turns on or off, not a tuning value; its rate
    /// ceiling, which is one, stays under Advanced.
    ///
    /// Serval's `HostConfigPresentation.simpleKeys` is the same list, and the
    /// two are kept identical.
    /// </summary>
    public static readonly IReadOnlyList<string> SimpleSet =
    [
        "virtual_display_mode",
        "output_name",
        "cursor_sync",
        "crate",
        "sunshine_name",
        "upnp",
    ];

    public const string HeadlessOnCopy =
        "Streams a virtual display built at the client's resolution, so the PC needs no monitor attached. Real monitors switch off while a stream runs.";

    public const string HeadlessOffCopy =
        "Streams one of the PC's real monitors. Pick which one below.";

    public const string OutputNameDisabledCopy = "Not used while Headless Streaming is on.";

    /// <summary>
    /// The plain-English title for every key. A key with no entry renders under
    /// its config-file name, which is honest about what this build knows.
    /// </summary>
    public static readonly IReadOnlyDictionary<string, string> Labels = new Dictionary<string, string>
    {
        // Commands
        ["reset_display_device_config"] = "Reset Saved Display Layout",

        // Capture
        ["capture"] = "Screen Capture Method",
        ["encoder"] = "Video Encoder",
        ["adapter_name"] = "Encoding Graphics Card",
        ["output_name"] = "Monitor to Stream",
        ["frame_limiter_auto_virtual_framegen"] = "Frame Generation Limiter",
        ["wgc_pacing_smoothing"] = "Frame Pacing Smoothing",
        ["wgc_constant_pacing"] = "Hold Requested Frame Rate",

        // Display
        ["virtual_display_mode"] = "Headless Streaming",
        ["virtual_display_layout"] = "Virtual Display Layout",
        ["dd_configuration_option"] = "Display Setup at Stream Start",
        ["dd_resolution_option"] = "Resolution Change",
        ["dd_manual_resolution"] = "Manual Resolution",
        ["dd_refresh_rate_option"] = "Refresh Rate Change",
        ["dd_manual_refresh_rate"] = "Manual Refresh Rate",
        ["dd_hdr_option"] = "HDR Support",
        ["dd_config_revert_delay"] = "Display Restore Delay",
        ["dd_config_revert_on_disconnect"] = "Restore Display on Disconnect",
        ["caracal_color"] = "Caracal Color",
        ["dd_mode_remapping"] = "Display Mode Rules",
        ["dd_wa_hdr_toggle_delay"] = "HDR Black Screen Workaround",
        ["dd_wa_dummy_plug_hdr10"] = "Dummy Plug HDR Workaround",
        ["dd_always_restore_from_golden"] = "Restore From Original Layout",
        ["dd_virtual_display_scale"] = "Virtual Display Scaling",
        ["dd_virtual_display_permanent_count"] = "Always-On Virtual Displays",
        ["dd_vdd_static_monitor_count"] = "Always-On Virtual Displays (Old Name)",
        ["dd_snapshot_exclude_devices"] = "Displays Left Out of the Saved Layout",

        // Video Limits
        ["max_bitrate"] = "Bitrate Ceiling",
        ["minimum_fps_target"] = "Minimum Frame Rate Target",

        // Encoder
        ["qp"] = "Fixed Quality Level",
        ["hevc_mode"] = "HEVC Support",
        ["av1_mode"] = "AV1 Support",
        ["min_threads"] = "CPU Encoder Threads",
        ["sw_preset"] = "CPU Encoder Speed",
        ["sw_tune"] = "CPU Encoder Tuning",

        // NVIDIA Encoder
        ["nvenc_preset"] = "NVIDIA Encoder Speed",
        ["nvenc_vbv_increase"] = "NVIDIA Frame Size Headroom",
        ["nvenc_spatial_aq"] = "NVIDIA Detail Boost",
        ["nvenc_twopass"] = "NVIDIA Two-Pass Encoding",
        ["nvenc_h264_cavlc"] = "NVIDIA H.264 CAVLC Coding",
        ["nvenc_split_encode"] = "NVIDIA Split Encoding",
        ["nvenc_realtime_hags"] = "NVIDIA Realtime Priority",
        ["nvenc_opengl_vulkan_on_dxgi"] = "NVIDIA OpenGL and Vulkan Capture",
        ["nvenc_latency_over_power"] = "NVIDIA Clock Boost",

        // Intel Encoder
        ["qsv_preset"] = "Intel Encoder Speed",
        ["qsv_coder"] = "Intel H.264 Entropy Coder",
        ["qsv_slow_hevc"] = "Intel Slower HEVC",

        // AMD Encoder
        ["amd_quality"] = "AMD Encoder Speed",
        ["amd_rc"] = "AMD Rate Control",
        ["amd_coder"] = "AMD H.264 Entropy Coder",
        ["amd_usage"] = "AMD Usage Profile",
        ["amd_preanalysis"] = "AMD Preanalysis",
        ["amd_vbaq"] = "AMD Detail Boost",
        ["amd_enforce_hrd"] = "AMD Strict Bitrate Limit",

        // Audio
        ["audio_sink"] = "Audio Device to Capture",
        ["virtual_sink"] = "Audio Device While Streaming",
        ["stream_audio"] = "Send Audio",
        ["mic_passthrough"] = "Caracal Chat",
        ["install_steam_audio_drivers"] = "Steam Audio Driver",

        // Input
        ["keybindings"] = "Key Remapping",
        ["back_button_timeout"] = "Guide Button Hold",
        ["key_repeat_frequency"] = "Key Repeat Rate",
        ["key_repeat_delay"] = "Key Repeat Delay",
        ["gamepad"] = "Emulated Controller Type",
        ["ds4_back_as_touchpad_click"] = "Back as Touchpad Click",
        ["motion_as_ds4"] = "DualShock 4 for Motion Controllers",
        ["touchpad_as_ds4"] = "DualShock 4 for Touchpad Controllers",
        ["mouse"] = "Mouse Input",
        ["keyboard"] = "Keyboard Input",
        ["controller"] = "Controller Input",
        ["always_send_scancodes"] = "Hardware Key Codes",
        ["high_resolution_scrolling"] = "High-Resolution Scrolling",
        ["native_pen_touch"] = "Pen and Touch Input",
        ["cursor_sync"] = "Allow Clients to Sync Mouse Input",
        ["crate"] = "Crate (Beta - Not Secure)",

        // Streaming
        ["ping_timeout"] = "Client Timeout",
        ["lan_encryption_mode"] = "Local Network Encryption",
        ["wan_encryption_mode"] = "Internet Encryption",
        ["packetsize"] = "Video Packet Size",
        ["fec_percentage"] = "Error Correction Overhead",

        // Server
        ["sunshine_name"] = "PC Name",
        ["address_family"] = "IP Versions",
        ["upnp"] = "Automatic Router Forwarding (UPnP)",
        ["external_ip"] = "Reported Internet Address",
        ["pair_attempt_limit"] = "Wrong PIN Limit",
        ["pair_lockout_minutes"] = "Wrong PIN Memory",
        ["global_prep_cmd"] = "Stream Start Commands",
        ["pkey"] = "TLS Private Key Path",
        ["cert"] = "TLS Certificate Path",
        ["file_state"] = "State File Path",
        ["caracal_file_state"] = "Display State File Path",
        ["log_path"] = "Log File Path",
        ["locale"] = "Language",
        ["min_log_level"] = "Log Detail",
        ["notify_pre_releases"] = "Pre-Release Update Notices",
    };

    /// <summary>Plain-English row description per key.</summary>
    public static readonly IReadOnlyDictionary<string, string> Copy = new Dictionary<string, string>
    {
        // Commands
        ["reset_display_device_config"] = "Throws away the display layout the host saved to put back after a stream, so the next restore starts from the monitors attached now.",

        // Capture
        ["capture"] = "Picks the Windows API that grabs the screen. Automatic uses Windows.Graphics.Capture on Windows 23H2 and newer, and drops to desktop duplication if the capture helper will not start. ddx forces desktop duplication. wgc is the same API as Automatic, without that fallback. wgcc is wgc with Hold Requested Frame Rate forced on. UAC and the lock screen switch to desktop duplication on their own in every mode.",
        ["encoder"] = "Picks which chip turns frames into video: nvenc is NVIDIA, quicksync is Intel, amdvce is AMD, software is the CPU. Empty tries each until one works.",
        ["adapter_name"] = "Names the graphics card that encodes, such as NVIDIA GeForce RTX 4080. Empty uses the card driving the streamed display.",
        ["output_name"] = "Picks which attached monitor gets captured. The list is what the host can see right now.",
        ["frame_limiter_auto_virtual_framegen"] = "Sets the virtual display's refresh rate so frame generation's output has somewhere to land. legacy holds a fixed 2x, so a 240 fps stream gets a 480 Hz display. enabled instead switches live, 1x on the desktop and 4x whenever a fullscreen window comes forward, which is 960 Hz on that same stream. disabled leaves the refresh rate alone.",
        ["wgc_pacing_smoothing"] = "Snaps Windows.Graphics.Capture's frame timing back onto a steady grid when a game's own limiter, such as Reflex, makes frames arrive with jitter.",
        ["wgc_constant_pacing"] = "Keeps Windows.Graphics.Capture on the frame rate the client asked for by re-sending the last frame when a new one has not landed yet. Off, the host waits a flat 6 ms for each frame, which is longer than one frame takes above about 166 fps, so a 240 fps stream settles near 165 instead. Below 125 fps it changes nothing. Only applies while WGC is capturing, so a session that fell back to desktop duplication ignores it.",

        // Display
        ["virtual_display_mode"] = "Streams a virtual display instead of a real monitor. per_client builds one per client, shared reuses a single one, disabled streams the monitor named above.",
        ["virtual_display_layout"] = "Decides what happens to real monitors while a virtual display streams. exclusive switches them off; the extended modes keep the desktop spread across both.",
        ["dd_configuration_option"] = "Changes the Windows display arrangement when a stream starts, from doing nothing, through activating the streamed display or making it primary, up to switching every other display off.",
        ["dd_resolution_option"] = "Switches the streamed display's resolution when a stream starts. auto takes the client's request; manual takes the resolution below.",
        ["dd_manual_resolution"] = "The resolution used when the setting above is manual, written like 2560x1440.",
        ["dd_refresh_rate_option"] = "Switches the streamed display's refresh rate when a stream starts. auto takes the client's requested fps; manual takes the rate below.",
        ["dd_manual_refresh_rate"] = "The refresh rate used when the setting above is manual, written like 120 or 59.95.",
        ["dd_hdr_option"] = "Allows Windows to toggle HDR on the virtual or physical display when a client asks for an HDR stream, and back off when it ends.",
        ["dd_config_revert_delay"] = "Milliseconds the host waits after the last client leaves before putting the display arrangement back. The 60000 default waits 60 seconds for a reconnect.",
        ["dd_config_revert_on_disconnect"] = "Puts the display arrangement back the moment a client drops, instead of waiting out the delay above.",
        ["caracal_color"] = "Lets a streaming client set the streamed display's SDR brightness and color profile to match its own screen for the session. Everything is put back when the stream ends.",
        ["dd_mode_remapping"] = "Rewrites specific client resolution and fps requests into different final display modes, as from-to rules.",
        ["dd_wa_hdr_toggle_delay"] = "Waits this many milliseconds after an HDR switch, then toggles HDR off and on again, for displays that come up black. 0 skips it.",
        ["dd_wa_dummy_plug_hdr10"] = "Forces 30 Hz and HDR10 on a physical dummy plug, which advertises modes it cannot really drive.",
        ["dd_always_restore_from_golden"] = "Restores the display arrangement recorded before any streaming rather than the one saved at the last session, which clears virtual screens a crash left behind.",
        ["dd_virtual_display_scale"] = "The Windows display scale a virtual display is built at, as a percent, so 250 gives 250% text. 0 keeps whatever scale Windows already chose.",
        ["dd_virtual_display_permanent_count"] = "Keeps this many virtual displays present even when nothing is streaming. 0 builds them only for a session.",
        ["dd_vdd_static_monitor_count"] = "The earlier spelling of the setting above, still read so config files written before the rename keep working.",
        ["dd_snapshot_exclude_devices"] = "Display device IDs left out of the saved arrangement, so the host does not put them back when a stream ends.",

        // Video Limits
        ["max_bitrate"] = "Caps video bitrate in kilobits per second over whatever the client asks for, so a client requesting 150 Mbps against a 50000 cap gets 50 Mbps. 0 means no cap.",
        ["minimum_fps_target"] = "The frame rate the encoder budgets bitrate against when a game runs slower than the client asked for. 0 uses half the client's requested fps.",

        // Encoder
        ["qp"] = "The fixed quality level encoders fall back to when bitrate control is unavailable. Lower numbers look better and send more data.",
        ["hevc_mode"] = "Decides what H.265 support the host advertises to clients: 0 detects it, 1 turns it off, 2 offers SDR, 3 offers SDR and HDR.",
        ["av1_mode"] = "The same scale as HEVC Support, for AV1.",
        ["min_threads"] = "The fewest CPU threads the software encoder splits a frame across.",
        ["sw_preset"] = "Trades CPU encoding time against picture quality, from veryslow to ultrafast.",
        ["sw_tune"] = "Passes a tuning profile to the CPU encoder. zerolatency turns off lookahead, so a frame is sent as soon as it is encoded.",

        // NVIDIA Encoder
        ["nvenc_preset"] = "Trades NVENC encoding time against picture quality, from 1 for the fastest to 7 for the best-looking.",
        ["nvenc_vbv_increase"] = "Lets a single frame run this percent over its bitrate budget, so a sudden explosion keeps its detail.",
        ["nvenc_spatial_aq"] = "Moves bits toward the busiest areas of each frame, such as foliage or crowds.",
        ["nvenc_twopass"] = "Analyzes each frame before encoding it so bits land where they show. quarter_res analyzes a shrunk copy; full_res analyzes the whole frame.",
        ["nvenc_h264_cavlc"] = "Encodes H.264 with the older CAVLC entropy coder instead of CABAC, which compresses worse and decodes on older hardware.",
        ["nvenc_split_encode"] = "Spreads one frame across several NVENC engines on cards that have more than one. driver_decides leaves it to NVIDIA, which only splits HEVC frames at least 2112 pixels tall.",
        ["nvenc_realtime_hags"] = "Runs the encoder at realtime GPU priority while Windows hardware-accelerated GPU scheduling is on, so a maxed-out GPU still encodes on time.",
        ["nvenc_opengl_vulkan_on_dxgi"] = "Routes OpenGL and Vulkan games through DXGI so they capture the way DirectX games do.",
        ["nvenc_latency_over_power"] = "Holds GPU clocks up between frames rather than dropping them to save power.",

        // Intel Encoder
        ["qsv_preset"] = "Trades Quick Sync encoding time against picture quality, from veryslow to veryfast.",
        ["qsv_coder"] = "Picks the H.264 entropy coder Quick Sync uses. cabac compresses better; cavlc decodes on older hardware.",
        ["qsv_slow_hevc"] = "Lets Quick Sync spend longer on H.265 for a better picture.",

        // AMD Encoder
        ["amd_quality"] = "Trades AMF encoding time against picture quality, applied to H.264, HEVC and AV1 alike.",
        ["amd_rc"] = "Decides how AMF spends its bitrate. cbr holds it flat; vbr_latency varies it while protecting latency.",
        ["amd_coder"] = "Picks the H.264 entropy coder AMF uses. cabac compresses better; cavlc decodes on older hardware.",
        ["amd_usage"] = "Tells AMF what the encode is for. ultralowlatency sets it up for streaming rather than transcoding.",
        ["amd_preanalysis"] = "Looks at a frame before encoding it so bits land where they show, at the cost of one frame of latency.",
        ["amd_vbaq"] = "Moves bits toward the busiest areas of each frame.",
        ["amd_enforce_hrd"] = "Holds AMF to the reference decoder's buffer model so bitrate never overshoots, which can soften busy scenes.",

        // Audio
        ["audio_sink"] = "Names the Windows playback device the stream records from. Empty follows the default output.",
        ["virtual_sink"] = "Names the device Windows switches to while streaming, usually Steam Streaming Speakers, so game sound goes to the stream instead of the PC's own speakers.",
        ["stream_audio"] = "Sends the host's sound to the client. Off streams picture only.",
        ["mic_passthrough"] = "Lets the Mac you stream from be a microphone on this PC. It arrives as the Steam Streaming Microphone, so Discord, a game, or anything else records it as an ordinary input. On by default; the Mac decides whether to actually send anything.",
        ["install_steam_audio_drivers"] = "Installs Steam's virtual audio driver when Steam is on the PC, which is what gives the stream a device of its own to record.",

        // Input
        ["keybindings"] = "Rewrites client keys into different host keys, as pairs of Windows virtual-key codes. The default folds generic Shift, Ctrl and Alt onto their left-side keys.",
        ["back_button_timeout"] = "Holding a controller's Back button this many milliseconds sends the guide button instead. -1 turns it off.",
        ["key_repeat_frequency"] = "How many times a second a held key repeats.",
        ["key_repeat_delay"] = "Milliseconds a key is held before it starts repeating. 500 matches the usual Windows setting.",
        ["gamepad"] = "Picks the controller Windows sees: x360 is an Xbox 360 pad, ds4 is a DualShock 4 and carries motion and touchpad. auto follows what the client reports.",
        ["ds4_back_as_touchpad_click"] = "Sends a touchpad click when a DualShock 4 is emulated and the client presses Back.",
        ["motion_as_ds4"] = "Emulates a DualShock 4 when the client's controller reports a gyro, so motion aiming reaches the game.",
        ["touchpad_as_ds4"] = "Emulates a DualShock 4 when the client's controller reports a touchpad.",
        ["mouse"] = "Lets clients move the mouse and click. Takes effect immediately, even mid-stream.",
        ["keyboard"] = "Lets clients type. Takes effect immediately, even mid-stream.",
        ["controller"] = "Lets clients use gamepads. Takes effect immediately, even mid-stream.",
        ["always_send_scancodes"] = "Sends keyboard scancodes rather than character codes, which is what games read.",
        ["high_resolution_scrolling"] = "Passes the fine scroll steps a trackpad or free-spinning wheel sends through, instead of rounding them to whole notches.",
        ["native_pen_touch"] = "Delivers pen and touch as real pen and touch events rather than as mouse movement.",
        ["cursor_sync"] = "Lets a streaming client hand the native pointer between Windows and its own desktop at the edge of the captured display.",
        ["crate"] = "Moves files copied on either machine to the other while a stream runs. Needs clipboard_sync, under Advanced, Input, which is on by default.",

        // Streaming
        ["ping_timeout"] = "Milliseconds the host keeps a stream alive without hearing from the client before it ends the session. -1 never times out.",
        ["lan_encryption_mode"] = "Encrypts video on the local network: 0 never, 1 whenever the client supports it, 2 always, which refuses clients that cannot encrypt.",
        ["wan_encryption_mode"] = "The same scale as above, for clients connecting from outside the local network.",
        ["packetsize"] = "The largest video packet the host sends, in bytes. 0 keeps the default; smaller values survive a network that fragments large packets.",
        ["fec_percentage"] = "Extra parity data sent alongside the video, as a percent of it, so lost packets rebuild without a resend.",

        // Server
        ["sunshine_name"] = "The name this PC shows in client host lists. Empty uses the Windows computer name.",
        ["address_family"] = "Listens on IPv4 alone, or on IPv4 and IPv6. both is what lets an IPv6 client in.",
        ["upnp"] = "Asks the router to forward the streaming ports, so this PC is reachable from outside the local network.",
        ["external_ip"] = "The address the host hands to clients connecting over the internet. Empty detects it.",
        ["pair_attempt_limit"] = "How many wrong pairing PINs are accepted before pairing switches off. A PIN is four digits, so this is what stops somebody working through all ten thousand.",
        ["pair_lockout_minutes"] = "How long a wrong PIN keeps counting toward the limit above. Once the oldest one is this old it stops counting and pairing works again.",
        ["global_prep_cmd"] = "Commands the host runs when a stream starts and undoes when it ends, as SYSTEM on a service install. Only this PC's Caracal UI may edit them.",
        ["pkey"] = "Path to the TLS private key that is this host's identity. Point it at the wrong file and paired clients stop trusting the host.",
        ["cert"] = "Path to the TLS certificate paired clients pin. Change it and every device has to pair again.",
        ["file_state"] = "Where the host keeps its runtime state, including which devices are paired. Moving the setting without moving the file unpairs everyone.",
        ["caracal_file_state"] = "Where the host keeps its display state: virtual display ownership and the displays left out of the saved layout.",
        ["log_path"] = "Where the host writes its log.",
        ["locale"] = "The language the host writes its own messages in.",
        ["min_log_level"] = "How much the host writes to its log. debug and verbose record every step and grow the file fast.",
        ["notify_pre_releases"] = "Counts pre-release builds when checking for updates.",
    };

    /// <summary>Confirmation copy for the lockout keys.</summary>
    public static string? HazardConfirmation(string key)
    {
        return key switch
        {
            "address_family" =>
                "This moves the address every paired device connects to.",
            "pkey" => "Point this at the wrong file and paired clients stop trusting the host.",
            "cert" => "Change this and every device has to pair again.",
            "lan_encryption_mode" or "wan_encryption_mode" =>
                "Mode 2 refuses clients that can't encrypt. A client without encryption support stops connecting on the next stream.",
            _ => null,
        };
    }

    /// <summary>True for the lockout keys whose new value must be retyped to confirm.</summary>
    public static bool RequiresRetype(string key)
    {
        return key is "address_family" or "pkey" or "cert";
    }

    /// <summary>Endpoint movers get the standing revert action; identity paths a shorter-lived one.</summary>
    public static bool IsEndpointMover(string key)
    {
        return key is "address_family";
    }

    public static bool IsIdentityPath(string key)
    {
        return key is "pkey" or "cert";
    }

    /// <summary>The title a row shows, falling back to the key's own name.</summary>
    public static string RowLabel(string key)
    {
        return Labels.GetValueOrDefault(key, key);
    }

    /// <summary>
    /// The word on an action key's button.
    /// </summary>
    /// <remarks>
    /// The row label already says which thing the action acts on, so the button
    /// only has to say what pressing it does. Kept as a lookup rather than
    /// hardcoded at the control, because the second action to arrive will not
    /// be a reset and should not inherit the first one's verb.
    /// </remarks>
    private static readonly IReadOnlyDictionary<string, string> ActionVerbs = new Dictionary<string, string>
    {
        ["reset_display_device_config"] = "Reset",
    };

    public static string ActionVerb(string key)
    {
        return ActionVerbs.GetValueOrDefault(key, "Run");
    }

    public static string SectionTitle(string group)
    {
        foreach (var (g, title) in Sections)
        {
            if (g == group)
            {
                return title;
            }
        }
        return group;  // a group this build does not know appends in serve order
    }

    public static string? EffectBadge(string effect)
    {
        return effect switch
        {
            "next-stream" => "next stream",
            "restart" => "after restart",
            _ => null,  // live keys apply immediately and carry no badge
        };
    }
}
