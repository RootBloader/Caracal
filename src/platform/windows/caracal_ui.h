/**
 * @file src/platform/windows/caracal_ui.h
 * @brief Hosting the Caracal settings UI inside the host process.
 *
 * Caracal ships one executable. The WPF UI is a managed assembly next to the
 * host binary, loaded through hostfxr on a thread the host creates and owns.
 * There is no second process, no second tray icon, and nothing for a user to
 * launch by hand.
 *
 * The UI is optional at runtime in the strongest sense: if the runtime is
 * missing, if the managed entry point throws, or if the machine has no
 * interactive desktop to draw on, the host keeps streaming and says so in the
 * log. Nothing in here is allowed to take the host down.
 */
#pragma once

// local includes
#include "src/caracal_bridge.h"

namespace caracal_ui {
  /**
   * @brief Starts the runtime and the UI thread.
   *
   * The hostfxr work happens on the caller's thread so a broken publish is
   * reported synchronously and the caller can fall back to the basic tray. The
   * UI thread then waits for a shell, applies the tray DACL fix, and hands
   * control to managed code for the life of the UI.
   *
   * @param api The function table handed to managed code. Null means the
   *        host's own in-process bridge, which is what the streaming host
   *        passes. A `--ui` satellite passes a table whose functions are round
   *        trips to the host over a named pipe, so the same managed entry
   *        point drives a host running in another session.
   *
   * @return true when the UI thread was started. false means the host should
   *         fall back to the C++ tray; it never means the host should stop.
   *
   * @note A true return only means the runtime loaded and the thread exists.
   *       Everything that can still go wrong happens after that, on the UI
   *       thread, so the fallback tray for those failures is started from in
   *       here rather than by the caller.
   */
  bool start(const caracal_host_api_t *api = nullptr);

  /**
   * @brief Where a request to show the window is delivered.
   *
   * Two things ask for the window: the named event a Start Menu click signals,
   * and the once-per-install first run. Both used to go straight to
   * caracal_bridge::request_show_ui(), which is correct only when the window is
   * in the same process as the bridge driving it.
   *
   * It no longer ever is. The host serves the bridge over a pipe and the window
   * belongs to a `--ui` satellite, and the bridge compiled into that satellite
   * has no sink and never gets one: its managed code registered against the
   * proxy table instead. So both requests were being latched in a bridge nobody
   * drains, which is why the shortcut opened the program and no window.
   *
   * Set this before start() to name the route that reaches the window this
   * process actually owns. Null keeps the bridge.
   */
  void set_show_handler(void (*handler)());

  /**
   * @brief The managed UI reporting that it is up and has a tray icon.
   *
   * Called from the bridge's ui_ready. Until this arrives the host has no
   * visible presence, so it is also what stops the watchdog handing the tray
   * to the C++ fallback.
   */
  void notify_ui_ready();

  /**
   * @brief Asks the UI to close and waits a short time for it.
   *
   * Time-boxed on purpose. A wedged dispatcher must not stall shutdown, logoff
   * or reboot behind the service's own kill timer, and losing a clean CLR
   * teardown at process exit costs nothing.
   */
  void stop();

  /**
   * @brief Whether start() brought the UI up. Used to decide whether the
   *        fallback tray is needed and whether stop() has work to do.
   */
  bool running();
}  // namespace caracal_ui
