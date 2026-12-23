/**
 * @file src/rtsp.h
 * @brief Declarations for RTSP streaming.
 */
#pragma once

// standard includes
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// local includes
#include "caracal_protocol.h"
#include "config.h"
#include "crypto.h"
#include "thread_safe.h"

namespace rtsp_stream {
  constexpr auto RTSP_SETUP_PORT = caracal_protocol::RTSP_PORT;  ///< Fixed RTSP setup listener port.

  /**
   * @brief RTSP launch session state shared with stream setup.
   */
  struct launch_session_t {
    uint32_t id;  ///< RTSP launch-session identifier assigned before stream startup.

    crypto::aes_t gcm_key;  ///< AES-GCM key negotiated for encrypted RTSP messages.
    crypto::aes_t iv;  ///< Initial RTSP AES-GCM IV supplied by the client.

    std::string av_ping_payload;  ///< AV ping payload.
    uint32_t control_connect_data;  ///< Client-provided token used when connecting the control channel.

    bool host_audio;  ///< Whether host audio should be played locally.
    std::string unique_id;  ///< Moonlight client unique identifier for this launch request.
    std::string client_uuid;  ///< Paired client UUID for this launch request.
    std::string client_name;  ///< Human-readable name of the paired client.
    int width;  ///< Frame or display width in pixels.
    int height;  ///< Frame or display height in pixels.
    int fps;  ///< Requested video frame rate.
    int gcmap;  ///< Game controller mapping requested by the client.
    int surround_info;  ///< Encoded GameStream surround-sound capability flags.
    std::string surround_params;  ///< Client-provided surround-sound layout parameters.
    bool continuous_audio;  ///< Whether audio packets continue during silence.
    bool enable_hdr;  ///< Whether HDR streaming is requested.
    // The client's SDR reference white, in nits, for HDR streams. Windows bakes
    // its SDR-content-brightness slider into the composited desktop before
    // capture and sends nothing about it, while the client divides by its own
    // reference white, so the two ends have to agree on one number or streamed
    // desktop white lands anywhere from 0.4x to 4.8x off. Zero means the client
    // sent none and every consumer keeps its own default.
    int sdr_white_nits = 0;  ///< Client SDR white level in nits; 0 when not supplied.
    // The brightest level the client's display can show. The virtual display
    // reports it, so HDR apps fit their highlights under it.
    int hdr_peak_nits = 0;  ///< Client display peak in nits; 0 when not supplied.
    // Resolved global/per-client preference for Main10 SDR when the client requests SDR.
    bool prefer_sdr_10bit = false;  ///< Whether Main10 encoding is preferred for SDR streams.
    // Explicit HDR-off override. Unlike prefer_sdr_10bit, this does not request Main10.
    bool force_sdr = false;  ///< Whether HDR is forced off for this session.
    bool enable_sops;  ///< Whether sequence output protection is requested.
    bool client_display_mode_override = false;  ///< Whether the client supplied a display-mode override.
    bool virtual_display = false;  ///< Whether this session streams from a virtual display.
    bool virtual_display_failed = false;  ///< Whether virtual display creation failed for this session.
    std::optional<config::video_t::virtual_display_mode_e> virtual_display_mode_override;  ///< Per-session override of the virtual display mode.
    std::optional<config::video_t::virtual_display_layout_e> virtual_display_layout_override;  ///< Per-session override of the virtual display layout.
    std::optional<config::video_t::dd_t::config_option_e> dd_config_option_override;  ///< Per-session override of the display-preparation mode.
    std::optional<std::string> output_name_override;  ///< Per-session override of the capture output name.
    std::array<std::uint8_t, 16> virtual_display_guid_bytes {};  ///< GUID assigned to the session's virtual display.
    std::string virtual_display_device_id;  ///< Device ID of the session's virtual display.
    std::optional<std::chrono::steady_clock::time_point> virtual_display_ready_since;  ///< When the session's virtual display became ready.
    std::optional<std::vector<std::vector<std::string>>> virtual_display_topology_snapshot;  ///< Display topology captured before virtual display creation.

    /// @brief Pre-virtual-display device refresh rates captured before VD creation.
    /// Maps device_id to {numerator, denominator} of the original refresh rate.
    std::optional<std::map<std::string, std::pair<unsigned int, unsigned int>>> pre_virtual_display_refresh_rates;
    bool gen1_framegen_fix = false;  ///< Whether the gen1 frame-generation capture fix is active.
    bool gen2_framegen_fix = false;  ///< Whether the gen2 frame-generation capture fix is active.
    bool frame_generation_enabled = false;  ///< Whether frame generation is enabled for the session.
    bool lossless_scaling_framegen = false;  ///< Whether Lossless Scaling frame generation is selected.
    std::optional<int> framegen_refresh_rate;  ///< Refresh rate requested for frame-generation capture.
    int framegen_refresh_multiplier = 1;  ///< Refresh multiplier applied for frame-generation capture.
    std::string frame_generation_provider;  ///< Frame-generation provider selected for the session.
    std::optional<int> lossless_scaling_target_fps;  ///< Target FPS requested for Lossless Scaling.
    std::optional<int> lossless_scaling_rtss_limit;  ///< RTSS frame limit requested for Lossless Scaling.

    std::optional<crypto::cipher::gcm_t> rtsp_cipher;  ///< AES-GCM cipher used once encrypted RTSP is negotiated.
    std::string rtsp_url_scheme;  ///< URL scheme selected by the RTSP SETUP flow.
    uint32_t rtsp_iv_counter;  ///< Counter value mixed into encrypted RTSP IVs.
    std::string client_cert;  ///< PEM certificate for the paired Moonlight client.

  };

  /**
   * @brief Resolve whether HDR should be active for a stream.
   *
   * @param client_hdr_requested Whether the client requested HDR.
   * @param force_sdr Whether HDR is forced off for the session.
   * @return True when HDR should be active.
   */
  inline bool effective_hdr_requested(const bool client_hdr_requested, const bool force_sdr) {
    return client_hdr_requested && !force_sdr;
  }

  /**
   * @brief Resolve whether HDR should be active for a stream.
   *
   * @param session Launch session holding the client request and overrides.
   * @return True when HDR should be active.
   */
  inline bool effective_hdr_requested(const launch_session_t &session) {
    return effective_hdr_requested(session.enable_hdr, session.force_sdr);
  }

  /**
   * @brief Resolve whether Main10 SDR encoding should be used for a stream.
   *
   * @param prefer_sdr_10bit Whether Main10 SDR encoding is preferred.
   * @param client_hdr_requested Whether the client requested HDR.
   * @param force_sdr Whether HDR is forced off for the session.
   * @return True when Main10 SDR encoding should be used.
   */
  inline bool effective_10bit_sdr_requested(
    const bool prefer_sdr_10bit,
    const bool client_hdr_requested,
    const bool force_sdr
  ) {
    return prefer_sdr_10bit && !effective_hdr_requested(client_hdr_requested, force_sdr);
  }

  /**
   * @brief Resolve whether Main10 SDR encoding should be used for a stream.
   *
   * @param session Launch session holding the client request and overrides.
   * @return True when Main10 SDR encoding should be used.
   */
  inline bool effective_10bit_sdr_requested(const launch_session_t &session) {
    return effective_10bit_sdr_requested(session.prefer_sdr_10bit, session.enable_hdr, session.force_sdr);
  }

  /**
   * @brief Return whether a frame-generation capture fix is active for a session.
   *
   * @param session Launch session holding the frame-generation flags.
   * @return True when either capture fix generation is active.
   */
  inline bool framegen_capture_fix_enabled(const launch_session_t &session) {
    return session.gen1_framegen_fix || session.gen2_framegen_fix;
  }

  /**
   * @brief Return the effective frame-generation refresh multiplier for a session.
   *
   * @param session Launch session holding the frame-generation settings.
   * @return Refresh multiplier of at least 1.
   */
  inline int framegen_refresh_multiplier(const launch_session_t &session) {
    if (!session.framegen_refresh_rate || *session.framegen_refresh_rate <= 0) {
      return 1;
    }
    return session.framegen_refresh_multiplier > 1 ? session.framegen_refresh_multiplier : 1;
  }

  /**
   * @brief Multiply an FPS value by a refresh multiplier, saturating instead of overflowing.
   *
   * @param fps Base FPS value.
   * @param multiplier Refresh multiplier to apply.
   * @return Multiplied FPS, saturated at the maximum int value.
   */
  inline int saturating_refresh_fps(int fps, int multiplier) {
    if (fps <= 0 || multiplier <= 1) {
      return fps;
    }
    if (fps > std::numeric_limits<int>::max() / multiplier) {
      return std::numeric_limits<int>::max();
    }
    return fps * multiplier;
  }

  /**
   * @brief Queue a launch session until the RTSP client connects.
   *
   * @param launch_session Session state prepared by the GameStream launch handler.
   */
  void launch_session_raise(std::shared_ptr<launch_session_t> launch_session);

  /**
   * @brief Clear state for the specified launch session.
   * @param launch_session_id The ID of the session to clear.
   */
  void launch_session_clear(uint32_t launch_session_id);

  /**
   * @brief Get the number of active sessions.
   * @return Count of active sessions.
   */
  int session_count();

  /**
   * @brief Terminates all running streaming sessions.
   *
   * Their end is logged as cancelled by the client, since /cancel is the caller.
   */
  void terminate_sessions();
  /**
   * @brief Terminate active sessions associated with a client certificate.
   *
   * @param cert Certificate data or object used by the operation.
   */
  void terminate_sessions_by_cert(std::string_view cert);

  /**
   * @brief Runs the RTSP server loop.
   */
  void start();
}  // namespace rtsp_stream
