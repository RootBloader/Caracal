/**
 * @file src/stream.h
 * @brief Declarations for the streaming protocols.
 */
#pragma once

// standard includes
#include <atomic>
#include <string_view>
#include <utility>

// lib includes
#include <boost/asio.hpp>

// local includes
#include "audio.h"
#include "caracal_protocol.h"
#include "crypto.h"
#include "video.h"

namespace stream {
  constexpr auto VIDEO_STREAM_PORT = caracal_protocol::VIDEO_PORT;  ///< Fixed video UDP port.
  constexpr auto CONTROL_PORT = caracal_protocol::CONTROL_PORT;  ///< Fixed ENet control and input UDP port.
  constexpr auto AUDIO_STREAM_PORT = caracal_protocol::AUDIO_PORT;  ///< Fixed audio UDP port.

  struct session_t;

  /**
   * @brief Stream configuration shared by capture and network senders.
   */
  struct config_t {
    audio::config_t audio;  ///< Audio capture configuration for the stream.
    video::config_t monitor;  ///< Video capture and encoder configuration for the selected monitor.

    int packetsize;  ///< Maximum payload size for network packets.
    int minRequiredFecPackets;  ///< Minimum recovery packets required before FEC is emitted.
    int mlFeatureFlags;  ///< Moonlight feature flags negotiated for this session.
    int controlProtocolType;  ///< GameStream control protocol variant selected by the client.
    int audioQosType;  ///< Audio QoS type.
    int videoQosType;  ///< Video QoS type.

    uint32_t encryptionFlagsEnabled;  ///< Bitmask of GameStream encryption features enabled for the session.

    std::optional<int> gcmap;  ///< Optional game-controller mapping override from the launch request.
    bool gen1_framegen_fix = false;  ///< Whether the gen1 frame-generation capture fix is active.
    bool gen2_framegen_fix = false;  ///< Whether the gen2 frame-generation capture fix is active.
    bool frame_generation_enabled = false;  ///< Whether frame generation is enabled for the session.
    bool lossless_scaling_framegen = false;  ///< Whether Lossless Scaling frame generation is selected.
    std::string frame_generation_provider;  ///< Frame-generation provider selected for the session.
    std::optional<int> lossless_scaling_target_fps;  ///< Target FPS requested for Lossless Scaling.
    std::optional<int> lossless_scaling_rtss_limit;  ///< RTSS frame limit requested for Lossless Scaling.
  };

  namespace session {
    extern std::atomic_uint running_sessions;  ///< Count of currently running stream sessions.

    /**
     * @brief Enumerates supported state options.
     */
    enum class state_e : int {
      STOPPED,  ///< The session is stopped
      STOPPING,  ///< The session is stopping
      STARTING,  ///< The session is starting
      RUNNING,  ///< The session is running
    };

    /**
     * @brief Why a streaming session stopped, for the log line written when it ends.
     */
    enum class stop_reason_e : int {
      unknown,  ///< The caller gave no reason.
      client_disconnected,  ///< The client closed the control connection.
      ping_timeout,  ///< The client stopped answering, or never sent its first ping.
      cancelled,  ///< A client asked the host to end the session (/cancel).
      decrypt_failure,  ///< A control packet failed to decrypt or was malformed.
      encoder_failure,  ///< Video capture or encoding stopped on its own.
      audio_failure,  ///< Audio capture stopped on its own.
      host_shutdown,  ///< The host is shutting down or tearing down the stream transport.
      trust_revoked,  ///< The client was unpaired or disabled.
    };

    /**
     * @brief Describe a stop reason in plain words.
     *
     * @param reason Reason to describe.
     * @return Short description for the log.
     */
    std::string_view to_string(stop_reason_e reason);

    /**
     * @brief Allocate and initialize platform input state for a stream.
     *
     * @param config Configuration values to apply.
     * @param launch_session Launch session.
     * @return Allocated object or identifier, or an error value on failure.
     */
    std::shared_ptr<session_t> alloc(config_t &config, rtsp_stream::launch_session_t &launch_session);
    /**
     * @brief Start a streaming session for the supplied peer address.
     *
     * @param session Active streaming or pairing session for the request.
     * @param addr_string Addr string.
     * @return Start status.
     */
    int start(session_t &session, const std::string &addr_string);
    /**
     * @brief Stop a streaming session and prevent more packets from being queued.
     *
     * Only the first call that stops a running session records its reason.
     *
     * @param session Active streaming or pairing session for the request.
     * @param reason Why the session is stopping.
     */
    void stop(session_t &session, stop_reason_e reason = stop_reason_e::unknown);
    /**
     * @brief Wait for worker threads owned by the session to exit.
     *
     * @param session Active streaming or pairing session for the request.
     */
    void join(session_t &session);
    /**
     * @brief Platform handle returned from stream setup.
     *
     * @param session Active streaming or pairing session for the request.
     * @return Current lifecycle state for the stream session.
     */
    state_e state(session_t &session);
    /**
     * @brief Return the paired client certificate for a stream session.
     *
     * @param session Active streaming or pairing session for the request.
     * @return PEM certificate associated with the session's client.
     */
    const std::string &client_cert(session_t &session);
  }  // namespace session
}  // namespace stream
