/**
 * @file src/platform/windows/caracal_ui_ipc.h
 * @brief Serving the bridge to a settings UI that lives in another session.
 *
 * Caracal still ships one executable, and the UI is still the same managed
 * assembly driven through the same function table. What changes here is where
 * that table comes from.
 *
 * A Windows service runs in session 0 and spawns the streaming host into the
 * console session, because that is the only session whose desktop can be
 * captured. Anyone connected over RDP is in a different session, and Windows
 * session isolation means a process in one session cannot draw a window or a
 * tray icon into another. So a UI thread inside the host process is visible
 * only to somebody sitting at the physical machine, which is not where the
 * person configuring the host usually is.
 *
 * The fix keeps the single binary and moves the window: the host serves its
 * bridge over a named pipe, and `Caracal.exe --ui` runs in whichever session
 * the user is actually in, builds a caracal_host_api_t whose functions are
 * round trips over that pipe, and hands it to the same managed entry point.
 * The WPF side never learns the difference.
 *
 * The transport is the framed named-pipe layer the display helper already
 * uses. Every payload is the same NUL-terminated UTF-8 JSON the in-process
 * table passes, so nothing about the managed contract moves.
 */
#pragma once

#ifdef _WIN32

  // local includes
  #include "src/caracal_bridge.h"

namespace caracal_ui_ipc {
  /**
   * @brief The pipe the host serves and the UI connects to.
   *
   * Not per-session on purpose. One host serves whichever UI is currently up;
   * a second session's UI connects when the first disconnects.
   */
  const char *pipe_name();

  /**
   * @brief Starts serving the bridge to satellite UI processes.
   *
   * Registers an event sink with the bridge and forwards everything it raises
   * down the pipe, so an out-of-process UI sees the same event stream an
   * in-process one would.
   *
   * The pipe's security descriptor is explicit, because the default for a
   * pipe created by a SYSTEM process is SYSTEM only, which is exactly the
   * account the UI is not running as. SYSTEM and Administrators get full
   * access; INTERACTIVE gets read and write. Nothing grants network access,
   * and named pipes are reachable remotely by default, so this is the control
   * that keeps the bridge on the machine.
   *
   * @return true when the server is listening. false never means the host
   *         should stop; it means no out-of-process UI can attach.
   */
  bool start_server();

  /**
   * @brief Sends one message to the attached satellite.
   *
   * Used by the clipboard, which the satellite owns because it runs as the
   * logged-in user. Returns false when no satellite is attached, which is an
   * ordinary state on a headless host and not a failure.
   */
  bool send_to_satellite(const std::string &json_utf8);

  /**
   * @brief Stops serving and unregisters the event sink.
   *
   * Called before the bridge's own barrier closes, so no forwarding callback
   * is inside host state when teardown starts.
   */
  void stop_server();

  /**
   * @brief Connects to a running host and returns a proxy function table.
   *
   * Every string the returned table hands back was allocated by this process
   * and must be released through that same table's string_free, which keeps
   * the allocation and the free on one side of the pipe and one heap.
   *
   * @param timeout_ms How long to wait for the host's pipe to exist. A UI
   *        launched at logon can easily beat the host to it.
   * @return The table, or nullptr when no host answered. The caller shows an
   *         error rather than a window; there is nothing to configure without
   *         a host.
   */
  const caracal_host_api_t *connect(unsigned timeout_ms);

  /**
   * @brief Drops the connection and fails any call still waiting on it.
   */
  void disconnect();

  /**
   * @brief The whole of `Caracal.exe --ui`: attach to the host, show the
   *        window, and live until the user closes it.
   *
   * Deliberately does no host startup and no config parsing. A satellite owns
   * no state; everything it shows comes from the host over the pipe, which is
   * what stops two processes disagreeing about the same settings.
   *
   * @return A process exit code. Non-zero means no window was shown.
   */
  int run_satellite();

  /**
   * @brief Whether a settings window is already open in the calling session.
   */
  bool satellite_present();

  /**
   * @brief Starts `Caracal.exe --ui` in the calling session.
   *
   * For the Start Menu shortcut, which already runs as the person who clicked
   * it, in the session whose desktop they are looking at, so it needs none of
   * the token work a cross-session launch would.
   */
  bool launch_satellite_here();

}  // namespace caracal_ui_ipc

#endif  // _WIN32
