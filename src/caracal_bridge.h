/**
 * @file src/caracal_bridge.h
 * @brief The C ABI the in-process Caracal UI calls the host through.
 *
 * The UI runs inside this process, on a thread the host owns, so it does not
 * need a socket to reach the host it lives in. It gets this table of function
 * pointers instead.
 *
 * Rules, both directions:
 *
 * - Every string crossing the boundary is NUL-terminated UTF-8. Structured
 *   payloads are JSON text, which is what lets the managed parsers written for
 *   the paired HTTP channel keep working with the transport swapped out.
 * - Native allocates every string it returns and native frees it, through
 *   string_free. The managed side never calls a CRT free, so the static-mingw
 *   heap and the UCRT heap never meet.
 * - Strings passed in from managed code are valid for the duration of the call
 *   only. Native copies anything it keeps.
 * - Every function here catches its own exceptions. A C++ exception unwinding
 *   into a managed frame is undefined behaviour, and the config path throws
 *   for real (path_f calls fs::create_directories).
 * - Fields are only ever appended, never reordered, and abi_version moves when
 *   the meaning of an existing field changes. size lets a newer host talk to an
 *   older UI assembly without reading off the end of the struct.
 */
#pragma once

// standard includes
#include <cstdint>

extern "C" {

/**
 * @brief Receives host events. Raised from whichever host thread produced the
 *        event, so the managed implementation must marshal before touching UI.
 * @param json_utf8 NUL-terminated UTF-8 JSON, valid for the duration of the call only.
 * @param ctx The opaque pointer registered alongside the sink.
 */
typedef void (*caracal_event_sink_fn)(const char *json_utf8, void *ctx);

/**
 * @brief The host functions the UI is allowed to call.
 *
 * Nothing here returns a struct by value or takes one by value. Function
 * pointers and pointer-sized scalars are the only shapes mingw's ABI and the
 * CLR's are guaranteed to agree on without an argument.
 */
typedef struct caracal_host_api_t {
  uint32_t size;  ///< sizeof(caracal_host_api_t), so a newer UI can refuse an older host.
  uint32_t abi_version;  ///< Currently 1. Bumped when an existing field changes meaning.

  /// Frees a string this table returned. Passing null is a no-op.
  void (*string_free)(const char *s);

  /// Writes a line to the host log. level is a boost::log severity ordinal (0 verbose .. 5 fatal).
  void (*log_write)(int32_t level, const char *utf8);

  /// JSON describing the host: version, config_path, session, uptime, and stream state.
  const char *(*host_status)(void);

  /// Quits the whole product, with the exit code that stops the service respawning the host.
  void (*request_exit)(void);

  /// Restarts the host, through the same path the tray's Restart used.
  void (*request_restart)(void);

  /// Called once the UI has a window and a live event sink. Drains any pending show request.
  void (*ui_ready)(void);

  /// Registers the event sink. Passing null unregisters. Safe to call from any thread.
  void (*set_event_sink)(caracal_event_sink_fn sink, void *ctx);

  /**
   * The config document: schema, current values, live enums, version token.
   * Byte-identical to what GET /config serves a paired client, because it is
   * the same function. That is what keeps this UI and the Mac client rendering
   * one schema rather than two that drift apart.
   */
  const char *(*config_get)(void);

  /**
   * Validates and writes settings. Takes the body POST /config takes,
   * { "config_version": "...", "settings": { key: value or null } }, and
   * answers { "status_code": <int>, "body": { ... } } where body is what that
   * endpoint would have sent.
   */
  const char *(*config_post)(const char *json_utf8);

  /// JSON array of extensions: what is installed, and what can be.
  const char *(*extensions_list)(void);

  /**
   * Starts installing one extension on the host's task pool and returns at
   * once. An install runs a driver installer; blocking the UI thread on that
   * is a frozen window. The answer arrives as an extension_install event
   * carrying the id and the same result object the subcommand prints.
   */
  void (*extensions_install)(const char *id_utf8);

  /**
   * Where the UI may keep its own small state file. Under the service the host
   * is SYSTEM, so %LOCALAPPDATA% is the service account's and anything written
   * there is invisible to the person using the machine. This is the host's own
   * config directory, which is the same directory either way.
   */
  const char *(*ui_state_dir)(void);

  /**
   * Whether a device is waiting to pair, how long it will keep waiting, and
   * how much of the wrong-PIN budget is left. Sweeps abandoned pairing
   * sessions as a side effect, so a UI polling this while its Pair sheet is
   * open keeps the host's session map tidy without a thread for it.
   */
  const char *(*pairing_state)(void);

  /**
   * Hands a PIN to the device that is waiting, given
   * `{ "pin": "1234", "name": "..." }`. Answers
   * `{ "status_code": <int>, "body": { ... } }`, the same numbers and the same
   * body the paired channel's POST /pairing/pin sends, because it is the same
   * function underneath.
   *
   * A 200 means the PIN was handed over, not that it was right. Correctness is
   * settled two round trips later and arrives as a pairing_done or
   * pairing_failed event.
   */
  const char *(*pairing_submit_pin)(const char *json_utf8);

  /// JSON array of paired devices: name, uuid, fingerprint, paired_at, enabled.
  const char *(*clients_list)(void);

  /// Removes one paired device by uuid and rebuilds the TLS trust chain.
  const char *(*client_unpair)(const char *uuid_utf8);

  /// Turns one paired device off or on, given `{ "uuid": "...", "enabled": bool }`.
  const char *(*client_set_enabled)(const char *json_utf8);

  /// Clears the host's recent wrong-PIN timestamps and returns fresh pairing state.
  const char *(*pairing_reset_failures)(void);

  /**
   * @brief One clipboard copy, or one write result, from the satellite.
   *
   * The clipboard is owned by `Caracal.exe --ui` because that process runs as
   * the logged-in user; this host runs as SYSTEM and cannot see a copied file
   * at all. See src/platform/windows/clipboard_host.h.
   */
  const char *(*clipboard_publish)(const char *json_utf8);

  /**
   * Renames one paired device, given `{ "uuid": "...", "name": "..." }`. The
   * name is trimmed, and refused when it is empty, carries a control
   * character, or runs past 64 characters. Answers `{ "status": bool }`, with
   * `error` when it is false.
   */
  const char *(*client_rename)(const char *json_utf8);

  /* Later stages append fields below this line. Never reorder. */
} caracal_host_api_t;

}  // extern "C"

#ifdef __cplusplus

  // standard includes
  #include <string>

/**
 * @brief The host half of the bridge: the table itself, and the ways host code
 *        pushes state at the UI.
 */
namespace caracal_bridge {
  /**
   * @brief The filled-in function table handed to the managed entry point.
   *        Its address is stable for the life of the process.
   */
  const caracal_host_api_t *api();

  /**
   * @brief Records when the host started, for host_status's uptime field.
   *        Called once from main, before anything slow runs.
   */
  void mark_start();

  /**
   * @brief Raises an event at the UI, if one is listening. Drops it otherwise.
   *        Never blocks on the UI and never holds a host lock across the call.
   */
  void raise_event(const std::string &json_utf8);

  /**
   * @brief Records that a stream started or stopped, and raises stream_state.
   *
   * Called from the two places rtsp sessions actually transition, so the UI
   * never has to ask. Deliberately not derived from rtsp_stream::session_count,
   * which stops and joins sessions as a side effect of being read.
   */
  void notify_stream_state(bool active);

  /**
   * @brief Queues a request for the UI to show its window, or delivers it now
   *        if the UI is already up. Safe before the UI exists.
   */
  void request_show_ui();

  /**
   * @brief Shuts the bridge: refuses every later call, then waits for the calls
   *        already running to finish.
   *
   * The UI outlives its welcome by design. stop() gives the dispatcher a few
   * seconds to close its window and then walks away rather than hanging process
   * exit on a wedged UI, which leaves managed threads free to keep calling in
   * while main returns and the C runtime destroys the host's globals underneath
   * them. Reading config::sunshine.config_file or locking DD_DATA.mutex after
   * that is an access violation, and one landed: a config_get on a .NET
   * threadpool thread, faulting inside a bulk copy, which killed the streaming
   * host and left a Windows crash dialog on the desktop.
   *
   * So the barrier is here rather than in the UI: once this returns true, no
   * bridge function is running and none can start, and host state is safe to
   * tear down.
   *
   * @param drain_timeout_ms How long to wait for in-flight calls to return.
   * @return true when the bridge is quiet, false when a call is still inside
   *         the host and the caller must not proceed to teardown.
   */
  bool close(unsigned drain_timeout_ms);
}  // namespace caracal_bridge

#endif  // __cplusplus
