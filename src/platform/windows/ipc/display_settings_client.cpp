/**
 * @file src/platform/windows/ipc/display_settings_client.cpp
 */

// standard
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// local
#include "display_settings_client.h"
#include "src/globals.h"
#include "src/logging.h"
#include "src/platform/windows/ipc/pipes.h"

namespace platf::display_helper_client {

  namespace {
    constexpr int kConnectTimeoutMs = 2000;
    constexpr int kSendTimeoutMs = 5000;
    constexpr int kShutdownIpcTimeoutMs = 500;
    constexpr int kFirstApplyResultTimeoutMs = 15000;
    constexpr int kApplyResultTimeoutMs = 5000;
    // The helper pings back the moment its command worker dequeues an APPLY, before it
    // starts any display work. A healthy round trip is ~500ms end to end, so nothing at
    // all inside this window means the worker is wedged rather than slow.
    constexpr int kApplyAckTimeoutMs = 2000;
    constexpr int kRefreshRateResultTimeoutMs = 5000;

    bool shutdown_requested() {
      if (!mail::man) {
        return false;
      }
      try {
        auto shutdown_event = mail::man->event<bool>(mail::shutdown);
        return shutdown_event && shutdown_event->peek();
      } catch (...) {
        return false;
      }
    }

    int effective_connect_timeout() {
      return shutdown_requested() ? kShutdownIpcTimeoutMs : kConnectTimeoutMs;
    }

    int effective_send_timeout() {
      return shutdown_requested() ? kShutdownIpcTimeoutMs : kSendTimeoutMs;
    }

  }  // namespace

  /**
   * @brief IPC message types used by the display settings helper protocol.
   */
  enum class MsgType : uint8_t {
    Apply = 1,  ///< Apply display settings from JSON payload.
    Revert = 2,  ///< Revert display settings to the previous state.
    Reset = 3,  ///< Reset helper persistence/state (if supported).
    ApplyResult = 6,  ///< Helper acknowledgement for APPLY (payload: [u8 success][optional message...]).
    Disarm = 7,  ///< Cancel any pending restore/watchdog actions on the helper.
    SnapshotCurrent = 8,  ///< Save current session snapshot (rotate current->previous) without applying config.
    RefreshRate = 10,  ///< Change only one display's refresh rate.
    RefreshRateResult = 11,  ///< Helper acknowledgement for RefreshRate (payload: [u8 success]).
    Ping = 0xFE  ///< Health check message; expects a response.
  };

  namespace {
    using PipePtr = std::shared_ptr<platf::dxgi::INamedPipe>;

    // One connection to the helper. A retired connection may still have a reader
    // finishing a short receive slice, but it can never change the state of the
    // connection that replaced it.
    struct ConnectionSession {
      ConnectionSession(PipePtr pipe_in, std::uint64_t generation_in)
        : pipe(std::move(pipe_in)), generation(generation_in) {}

      PipePtr pipe;
      const std::uint64_t generation;
      // Set once the helper has answered an APPLY on this connection.
      std::atomic<bool> apply_answered {false};
      // Replies carry no request id. Until the first APPLY is answered, a command
      // that supersedes one still waiting for its reply retires this connection,
      // so the late reply can't be taken for the successor's.
      std::atomic<bool> reply_pending {false};
      std::timed_mutex response_mutex;
    };

    using SessionPtr = std::shared_ptr<ConnectionSession>;

    // Wait for the helper's [type][u8 success][optional message] reply. The caller
    // holds the session's response_mutex.
    std::optional<bool> wait_for_result_locked(
      const SessionPtr &session,
      MsgType type,
      const char *name,
      int timeout_ms,
      int ack_timeout_ms,
      const std::function<bool()> &cancelled
    ) {
      using namespace std::chrono;

      const auto start = steady_clock::now();
      const auto deadline = start + milliseconds(timeout_ms);
      const auto ack_deadline = start + milliseconds(ack_timeout_ms);
      bool helper_responded = false;
      std::array<uint8_t, 2048> buffer {};

      while (steady_clock::now() < deadline) {
        if (!helper_responded && steady_clock::now() >= ack_deadline) {
          BOOST_LOG(error) << "Display helper IPC: no " << name << " acknowledgement within " << ack_timeout_ms
                           << "ms; treating the helper as wedged.";
          return std::nullopt;
        }
        if (cancelled()) {
          BOOST_LOG(debug) << "Display helper IPC: " << name << " result wait cancelled.";
          return std::nullopt;
        }

        const auto remaining = duration_cast<milliseconds>(deadline - steady_clock::now());
        size_t bytes_read = 0;
        const auto result = session->pipe->receive(
          buffer,
          bytes_read,
          static_cast<int>(std::clamp<long long>(remaining.count(), 1LL, 100LL))
        );
        if (result == platf::dxgi::PipeResult::Timeout) {
          continue;
        }
        if (cancelled()) {
          return std::nullopt;
        }
        if (result != platf::dxgi::PipeResult::Success || bytes_read == 0) {
          BOOST_LOG(error) << "Display helper IPC: connection lost while waiting for the " << name << " result";
          return std::nullopt;
        }

        // Any frame at all, including the helper's dequeue ping, proves the command
        // worker is alive and draining, so from here on only the result timeout applies.
        helper_responded = true;

        if (buffer[0] == static_cast<uint8_t>(type) && bytes_read >= 2) {
          const bool success = buffer[1] != 0;
          if (!success && bytes_read > 2) {
            BOOST_LOG(error) << "Display helper reported " << name << " failure: "
                             << std::string(buffer.begin() + 2, buffer.begin() + bytes_read);
          }
          return success;
        }
        if (buffer[0] != static_cast<uint8_t>(MsgType::Ping)) {
          BOOST_LOG(debug) << "Display helper IPC: ignoring unexpected message type=" << static_cast<int>(buffer[0])
                           << " while awaiting the " << name << " result";
        }
      }

      BOOST_LOG(error) << "Display helper IPC: timed out waiting for the " << name << " result";
      return std::nullopt;
    }

    void append_u32_le(std::vector<uint8_t> &payload, std::uint32_t value) {
      payload.push_back(static_cast<uint8_t>(value & 0xffu));
      payload.push_back(static_cast<uint8_t>((value >> 8u) & 0xffu));
      payload.push_back(static_cast<uint8_t>((value >> 16u) & 0xffu));
      payload.push_back(static_cast<uint8_t>((value >> 24u) & 0xffu));
    }
  }  // namespace

  static bool send_message(
    platf::dxgi::INamedPipe &pipe,
    MsgType type,
    const std::vector<uint8_t> &payload,
    std::optional<int> send_timeout_override_ms = std::nullopt
  ) {
    const bool is_ping = (type == MsgType::Ping);
    std::vector<uint8_t> out;
    out.reserve(1 + payload.size());
    out.push_back(static_cast<uint8_t>(type));
    out.insert(out.end(), payload.begin(), payload.end());
    const int timeout_ms = send_timeout_override_ms.value_or(effective_send_timeout());
    const bool ok = pipe.send(out, timeout_ms);
    if (!is_ping) {
      BOOST_LOG(debug) << "Display helper IPC: sent frame type=" << static_cast<int>(type)
                       << ", payload_len=" << payload.size() << ", result=" << (ok ? "true" : "false");
    }
    return ok;
  }

  // Persistent connection across a stream session. Helper stays alive until
  // successful revert; we reuse the data pipe for APPLY/REVERT. The session
  // owns all response-routing state so an old reader cannot affect a newer
  // connection during reconnect/retirement.
  static SessionPtr &session_singleton() {
    static SessionPtr session;
    return session;
  }

  // The active session's unique generation; zero denotes no active session. A
  // separate allocator prevents ABA when a transport is retired and recreated
  // rapidly.
  static std::atomic<std::uint64_t> &connection_generation() {
    static std::atomic<std::uint64_t> generation {0};
    return generation;
  }

  static std::atomic<std::uint64_t> &next_connection_generation() {
    static std::atomic<std::uint64_t> generation {1};
    return generation;
  }

  static std::uint64_t allocate_connection_generation() {
    return next_connection_generation().fetch_add(1, std::memory_order_acq_rel);
  }

  static bool session_is_current(const SessionPtr &session) {
    return session &&
           connection_generation().load(std::memory_order_acquire) == session->generation;
  }

  static SessionPtr retire_session_locked() {
    auto retired = std::move(session_singleton());
    if (retired) {
      connection_generation().store(0, std::memory_order_release);
    }
    return retired;
  }

  // Called under write_mutex then connection_mutex. A control operation that
  // supersedes a command whose reply is still due must use a new pipe; otherwise
  // that reply can be mistaken for the successor's, or keep the response lane
  // blocked until the old operation times out.
  static SessionPtr retire_session_with_reply_pending_locked() {
    const auto &session = session_singleton();
    if (!session || !session->reply_pending.exchange(false, std::memory_order_acq_rel)) {
      return {};
    }
    BOOST_LOG(debug) << "Display helper IPC: retiring connection before superseding a pending reply.";
    return retire_session_locked();
  }

  // Incrementing this token releases an older APPLY waiter before it can
  // consume a reply for the command that superseded or disarmed it.
  static std::atomic<std::uint64_t> &apply_wait_generation() {
    static std::atomic<std::uint64_t> generation {0};
    return generation;
  }

  // Connection ownership, byte-pipe writes, and response reads have different
  // lifetimes. In particular, an APPLY can wait up to the staged operation
  // envelope while heartbeat/control writes retain a short write lease.
  static std::timed_mutex &connection_mutex() {
    static std::timed_mutex m;
    return m;
  }

  static std::timed_mutex &write_mutex() {
    static std::timed_mutex m;
    return m;
  }

  static int remaining_timeout_ms(const std::chrono::steady_clock::time_point &deadline);

  // A cancellation/control generation is ordered with the short command
  // write lease. A connection with a reply still due is retired in the same
  // critical section, so that reply cannot cross this control boundary.
  static std::uint64_t cancel_or_begin_apply_wait() {
    SessionPtr retired;
    std::uint64_t generation = 0;
    {
      std::lock_guard<std::timed_mutex> write_lock(write_mutex());
      std::lock_guard<std::timed_mutex> connection_lock(connection_mutex());
      retired = retire_session_with_reply_pending_locked();
      generation = apply_wait_generation().fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    return generation;
  }

  // Ensure connected while holding connection_mutex(). Returns true on success.
  static bool ensure_connected_locked() {
    if (shutdown_requested()) {
      return false;
    }
    auto &session = session_singleton();
    if (session && session->pipe && session->pipe->is_connected()) {
      return true;
    }
    if (session) {
      (void) retire_session_locked();
    }

    BOOST_LOG(debug) << "Display helper IPC: connecting to server pipe 'caracal_display_helper'";
    const int connect_timeout_ms = effective_connect_timeout();
    const auto connect_start = std::chrono::steady_clock::now();
    auto remaining_ms = [&]() -> int {
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - connect_start
      );
      const long long remaining = static_cast<long long>(connect_timeout_ms) - elapsed.count();
      return static_cast<int>(std::max<long long>(0LL, remaining));
    };

    auto create_session = [&](auto creator) -> bool {
      auto pipe = std::make_shared<platf::dxgi::SelfHealingPipe>(std::move(creator));
      if (!pipe) {
        return false;
      }
      pipe->wait_for_client_connection(remaining_ms());
      if (!pipe->is_connected()) {
        return false;
      }
      const auto generation = allocate_connection_generation();
      session = std::make_shared<ConnectionSession>(std::move(pipe), generation);
      connection_generation().store(generation, std::memory_order_release);
      return true;
    };

    // Create fresh pipe - try anonymous first, then named fallback. The
    // normal connection path is allowed to negotiate the anonymous transport;
    // fast paths below intentionally never call this function.
    if (remaining_ms() > 0 && create_session([]() -> std::unique_ptr<platf::dxgi::INamedPipe> {
          platf::dxgi::FramedPipeFactory ff(std::make_unique<platf::dxgi::AnonymousPipeFactory>());
          return ff.create_client("caracal_display_helper");
        })) {
      return true;
    }
    if (remaining_ms() > 0) {
      BOOST_LOG(debug) << "Display helper IPC: anonymous connect failed; trying named fallback";
      if (create_session([]() -> std::unique_ptr<platf::dxgi::INamedPipe> {
            platf::dxgi::FramedPipeFactory ff(std::make_unique<platf::dxgi::NamedPipeFactory>());
            return ff.create_client("caracal_display_helper");
          })) {
        return true;
      }
    }
    BOOST_LOG(warning) << "Display helper IPC: connection failed";
    return false;
  }

  static SessionPtr connected_session() {
    std::unique_lock<std::timed_mutex> lock(connection_mutex());
    if (!ensure_connected_locked()) {
      return {};
    }
    return session_singleton();
  }

  // Fast recovery probes are deliberately cache-only. Anonymous-pipe creation
  // can take seconds for handshake/fallback, so it cannot participate in a
  // 100-150ms disarm/ping budget.
  static SessionPtr cached_connected_session_within(const std::chrono::steady_clock::time_point &deadline) {
    const int lock_timeout_ms = remaining_timeout_ms(deadline);
    if (lock_timeout_ms <= 0) {
      return {};
    }
    std::unique_lock<std::timed_mutex> lock(connection_mutex(), std::defer_lock);
    if (!lock.try_lock_for(std::chrono::milliseconds(lock_timeout_ms))) {
      return {};
    }
    const auto session = session_singleton();
    if (!session || !session->pipe || !session->pipe->is_connected()) {
      return {};
    }
    return session;
  }

  static int remaining_timeout_ms(const std::chrono::steady_clock::time_point &deadline) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    return static_cast<int>(std::clamp<long long>(remaining, 0LL, static_cast<long long>(std::numeric_limits<int>::max())));
  }

  static bool lock_response_reader_until(
    const SessionPtr &session,
    std::unique_lock<std::timed_mutex> &lock,
    const std::chrono::steady_clock::time_point &deadline) {
    if (!session) {
      return false;
    }
    lock = std::unique_lock<std::timed_mutex>(session->response_mutex, std::defer_lock);
    while (true) {
      if (!session_is_current(session)) {
        return false;
      }
      const int remaining = remaining_timeout_ms(deadline);
      if (remaining <= 0) {
        return false;
      }
      if (lock.try_lock_for(std::chrono::milliseconds(std::min(remaining, 100)))) {
        if (!session_is_current(session)) {
          lock.unlock();
          return false;
        }
        return true;
      }
    }
  }

  static std::optional<std::uint64_t> cancel_or_begin_apply_wait_within(
    const std::chrono::steady_clock::time_point &deadline) {
    int lock_timeout_ms = remaining_timeout_ms(deadline);
    if (lock_timeout_ms <= 0) {
      return std::nullopt;
    }
    std::unique_lock<std::timed_mutex> write_lock(write_mutex(), std::defer_lock);
    if (!write_lock.try_lock_for(std::chrono::milliseconds(lock_timeout_ms))) {
      return std::nullopt;
    }

    SessionPtr retired;
    lock_timeout_ms = remaining_timeout_ms(deadline);
    if (lock_timeout_ms <= 0) {
      return std::nullopt;
    }
    // session_singleton() is owned by connection_mutex(). Acquire the normal
    // write -> connection order even when no retirement is needed; otherwise
    // a fast DISARM can race reconnect/reset while inspecting the shared_ptr.
    std::unique_lock<std::timed_mutex> connection_lock(connection_mutex(), std::defer_lock);
    if (!connection_lock.try_lock_for(std::chrono::milliseconds(lock_timeout_ms))) {
      return std::nullopt;
    }
    retired = retire_session_with_reply_pending_locked();
    const auto generation = apply_wait_generation().fetch_add(1, std::memory_order_acq_rel) + 1;
    return generation;
  }

  static bool send_serialized(
    const SessionPtr &session,
    MsgType type,
    const std::vector<uint8_t> &payload,
    std::optional<std::uint64_t> expected_apply_generation = std::nullopt,
    bool expects_reply = false
  ) {
    if (!session || !session->pipe) {
      return false;
    }
    std::lock_guard<std::timed_mutex> write_lock(write_mutex());
    // Serialize command ownership with connection retirement. Hold the
    // connection lease through send_message too: an expected-generation check
    // must not be invalidated between the check and the frame write.
    std::lock_guard<std::timed_mutex> connection_lock(connection_mutex());
    if (session_singleton() != session ||
        !session_is_current(session) ||
        (expected_apply_generation &&
         apply_wait_generation().load(std::memory_order_acquire) != *expected_apply_generation)) {
      return false;
    }

    const bool mark_pending = expects_reply && !session->apply_answered.load(std::memory_order_acquire);
    if (mark_pending) {
      // Set this before the write while the control/send ordering lease is
      // held; a successor cannot slip between the frame and this marker.
      session->reply_pending.store(true, std::memory_order_release);
    }
    const bool sent = send_message(*session->pipe, type, payload);
    if (!sent && mark_pending) {
      session->reply_pending.store(false, std::memory_order_release);
    }
    return sent;
  }

  static bool send_serialized_within(
    const SessionPtr &session,
    MsgType type,
    const std::vector<uint8_t> &payload,
    const std::chrono::steady_clock::time_point &deadline,
    std::optional<std::uint64_t> expected_apply_generation = std::nullopt
  ) {
    if (!session || !session->pipe) {
      return false;
    }

    int lock_timeout_ms = remaining_timeout_ms(deadline);
    if (lock_timeout_ms <= 0) {
      return false;
    }
    std::unique_lock<std::timed_mutex> write_lock(write_mutex(), std::defer_lock);
    if (!write_lock.try_lock_for(std::chrono::milliseconds(lock_timeout_ms))) {
      return false;
    }

    lock_timeout_ms = remaining_timeout_ms(deadline);
    if (lock_timeout_ms <= 0) {
      return false;
    }
    std::unique_lock<std::timed_mutex> connection_lock(connection_mutex(), std::defer_lock);
    if (!connection_lock.try_lock_for(std::chrono::milliseconds(lock_timeout_ms))) {
      return false;
    }
    if (session_singleton() != session ||
        !session_is_current(session) ||
        (expected_apply_generation &&
         apply_wait_generation().load(std::memory_order_acquire) != *expected_apply_generation)) {
      return false;
    }

    const int send_timeout_ms = remaining_timeout_ms(deadline);
    return send_timeout_ms > 0 && send_message(*session->pipe, type, payload, send_timeout_ms);
  }

  static void drop_connection_if_current(const SessionPtr &session, const char *reason) {
    SessionPtr retired;
    {
      std::lock_guard<std::timed_mutex> write_lock(write_mutex());
      std::lock_guard<std::timed_mutex> connection_lock(connection_mutex());
      if (session_singleton() == session) {
        // Do not call disconnect while another thread can be inside FramedPipe's
        // receive buffer. Old readers own their session and observe retirement
        // via the generation before their next receive slice.
        BOOST_LOG(warning) << "Display helper IPC: dropping cached connection after " << reason;
        retired = retire_session_locked();
      }
    }
  }

  void reset_connection() {
    SessionPtr retired;
    {
      // The wait-generation change and retirement are one ordered control
      // decision. A fresh APPLY therefore either wins before this reset starts
      // or sees a new/no session; it cannot write to a pipe about to retire.
      std::lock_guard<std::timed_mutex> write_lock(write_mutex());
      std::lock_guard<std::timed_mutex> connection_lock(connection_mutex());
      (void) apply_wait_generation().fetch_add(1, std::memory_order_acq_rel);
      if (session_singleton()) {
        BOOST_LOG(debug) << "Display helper IPC: resetting cached connection";
        retired = retire_session_locked();
      }
    }
  }

  bool send_apply_json(const std::string &json) {
    BOOST_LOG(debug) << "Display helper IPC: APPLY request queued (json_len=" << json.size() << ")";
    const auto wait_generation = cancel_or_begin_apply_wait();
    const auto session = connected_session();
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: APPLY aborted - no connection";
      return false;
    }

    // Once the helper has answered an APPLY here, later waits run to completion
    // and the next command queues behind them. Before that, a newer control
    // command cancels the wait.
    const bool answered_before = session->apply_answered.load(std::memory_order_acquire);
    const int timeout_ms = answered_before ? kApplyResultTimeoutMs : kFirstApplyResultTimeoutMs;
    const auto superseded = [wait_generation, answered_before] {
      return !answered_before && apply_wait_generation().load(std::memory_order_acquire) != wait_generation;
    };

    // Hold this session's response reader before sending APPLY.
    std::unique_lock<std::timed_mutex> response_lock;
    if (!lock_response_reader_until(session, response_lock, std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms))) {
      return false;
    }
    const std::vector<uint8_t> payload(json.begin(), json.end());
    if (!send_serialized(session, MsgType::Apply, payload, wait_generation, true)) {
      return false;
    }

    const auto result = wait_for_result_locked(session, MsgType::ApplyResult, "APPLY", timeout_ms, kApplyAckTimeoutMs, [&] {
      return !session_is_current(session) || superseded();
    });
    if (result) {
      session->apply_answered.store(true, std::memory_order_release);
      session->reply_pending.store(false, std::memory_order_release);
      return *result;
    }

    if (superseded()) {
      BOOST_LOG(debug) << "Display helper IPC: APPLY result wait superseded by a newer control command.";
      return false;
    }
    drop_connection_if_current(session, "missing APPLY result");
    return false;
  }

  bool send_refresh_rate(const std::string &device_id, std::uint32_t numerator, std::uint32_t denominator) {
    if (device_id.empty() || numerator == 0 || denominator == 0) {
      return false;
    }

    const auto wait_generation = apply_wait_generation().load(std::memory_order_acquire);
    const auto session = connected_session();
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: refresh-rate request aborted - no connection";
      return false;
    }
    std::unique_lock<std::timed_mutex> response_lock;
    if (!lock_response_reader_until(session, response_lock, std::chrono::steady_clock::now() + std::chrono::milliseconds(kRefreshRateResultTimeoutMs))) {
      return false;
    }

    std::vector<uint8_t> payload;
    payload.reserve(8 + device_id.size());
    append_u32_le(payload, numerator);
    append_u32_le(payload, denominator);
    payload.insert(payload.end(), device_id.begin(), device_id.end());
    if (!send_serialized(session, MsgType::RefreshRate, payload, wait_generation, true)) {
      return false;
    }

    const auto result = wait_for_result_locked(
      session,
      MsgType::RefreshRateResult,
      "refresh-rate",
      kRefreshRateResultTimeoutMs,
      kRefreshRateResultTimeoutMs,
      [&] { return !session_is_current(session); }
    );
    if (result) {
      session->reply_pending.store(false, std::memory_order_release);
      return *result;
    }

    drop_connection_if_current(session, "missing refresh-rate result");
    return false;
  }

  bool send_revert() {
    BOOST_LOG(debug) << "Display helper IPC: REVERT request queued";
    const auto wait_generation = cancel_or_begin_apply_wait();
    const auto session = connected_session();
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: REVERT aborted - no connection";
      return false;
    }
    std::vector<uint8_t> payload;
    return send_serialized(session, MsgType::Revert, payload, wait_generation);
  }

  bool send_reset() {
    BOOST_LOG(debug) << "Display helper IPC: RESET request queued";
    const auto wait_generation = cancel_or_begin_apply_wait();
    const auto session = connected_session();
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: RESET aborted - no connection";
      return false;
    }
    std::vector<uint8_t> payload;
    return send_serialized(session, MsgType::Reset, payload, wait_generation);
  }

  bool send_disarm_restore_fast(int timeout_ms) {
    BOOST_LOG(debug) << "Display helper IPC: DISARM (fast) request queued (timeout_ms=" << timeout_ms << ")";
    if (timeout_ms <= 0) {
      return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const auto wait_generation = cancel_or_begin_apply_wait_within(deadline);
    if (!wait_generation) {
      return false;
    }
    const auto session = cached_connected_session_within(deadline);
    std::vector<uint8_t> payload;
    return send_serialized_within(session, MsgType::Disarm, payload, deadline, *wait_generation);
  }

  bool send_snapshot_current(const std::string &json_payload) {
    BOOST_LOG(debug) << "Display helper IPC: SNAPSHOT_CURRENT request queued";
    const auto wait_generation = apply_wait_generation().load(std::memory_order_acquire);
    const auto session = connected_session();
    if (!session) {
      BOOST_LOG(warning) << "Display helper IPC: SNAPSHOT_CURRENT aborted - no connection";
      return false;
    }
    std::vector<uint8_t> payload(json_payload.begin(), json_payload.end());
    return send_serialized(session, MsgType::SnapshotCurrent, payload, wait_generation);
  }

  bool send_ping() {
    // No logging for ping path to reduce log spam
    const auto session = connected_session();
    std::vector<uint8_t> payload;
    return send_serialized(session, MsgType::Ping, payload);
  }

  bool send_ping_fast(int timeout_ms) {
    if (timeout_ms <= 0) {
      return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const auto session = cached_connected_session_within(deadline);
    std::vector<uint8_t> payload;
    return send_serialized_within(session, MsgType::Ping, payload, deadline);
  }
}  // namespace platf::display_helper_client
