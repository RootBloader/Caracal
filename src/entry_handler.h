/**
 * @file entry_handler.h
 * @brief Declarations for entry handling functions.
 */
#pragma once

// standard includes
#include <atomic>
#include <string_view>

// local includes
#include "thread_pool.h"
#include "thread_safe.h"


/**
 * @brief Functions for handling command line arguments.
 */
namespace args {
  /**
   * @brief Submit a pairing PIN to the running host over loopback.
   *
   * Replaces the web UI's PIN form. POSTs the PIN to the loopback-only /pin
   * endpoint on Caracal's fixed TLS API port.
   *
   * @param name The name of the program.
   * @param argc The number of arguments.
   * @param argv The arguments: the 4-digit PIN, then an optional client name.
   * @examples
   * pair("sunshine", 2, {"1234", "Living room TV"});
   * @examples_end
   *
   * @return Process exit code: 0 when the PIN was accepted, 1 when it was
   *         rejected, 2 when no host answered on loopback.
   */
  int pair(const char *name, int argc, char *argv[]);

  /**
   * @brief Query or install the host's optional components from the command line.
   *
   * The local entry point for the native app and an elevated shell. `status`
   * prints the extension inventory as JSON on stdout; `install <id>` runs one
   * extension's installer. Runs in-process against the same system state the
   * host sees; no running host is required.
   *
   * @param name The name of the program.
   * @param argc The number of arguments.
   * @param argv The arguments: `status`, or `install` and an extension id.
   * @examples
   * extensions("sunshine", 1, {"status"});
   * extensions("sunshine", 2, {"install", "vigembus"});
   * @examples_end
   *
   * @return Process exit code: 0 on success, 1 when an install ran and
   *         failed, 2 when the request was refused or malformed.
   */
  int extensions(const char *name, int argc, char *argv[]);

  /**
   * @brief Print help to stdout, then exit.
   * @param name The name of the program.
   * @examples
   * help("sunshine");
   * @examples_end
   *
   * @return Process exit code after printing command usage.
   */
  int help(const char *name);

  /**
   * @brief Print the version to stdout, then exit.
   * @examples
   * version();
   * @examples_end
   *
   * @return Process exit code after printing the Sunshine version.
   */
  int version();

#ifdef _WIN32
  /**
   * @brief Restore global NVIDIA control panel settings.
   * If Sunshine was improperly terminated, this function restores
   * the global NVIDIA control panel settings to the undo file left
   * by Sunshine. This function is typically called by the uninstaller.
   * @examples
   * restore_nvprefs_undo();
   * @examples_end
   *
   * @return Process exit code from restoring NVIDIA profile preferences.
   */
  int restore_nvprefs_undo();
#endif
}  // namespace args

/**
 * @brief Functions for handling the lifetime of Sunshine.
 */
namespace lifetime {
  extern char **argv;
  extern std::atomic_int desired_exit_code;

  /**
   * @brief Terminates Sunshine gracefully with the provided exit code.
   * @param exit_code The exit code to return from main().
   * @param async Specifies whether our termination will be non-blocking.
   */
  void exit_sunshine(int exit_code, bool async);

  /**
   * @brief Breaks into the debugger or terminates Sunshine if no debugger is attached.
   */
  void debug_trap();

  /**
   * @brief Get the argv array passed to main().
   *
   * @return Original argument vector captured from main().
   */
  char **get_argv();
}  // namespace lifetime

/**
 * @brief Log the package publisher and the project page.
 */
void log_publisher_data();

#ifdef _WIN32
/**
 * @brief Namespace for controlling the Sunshine service model on Windows.
 */
namespace service_ctrl {
  /**
   * @brief Check if the service is running.
   * @examples
   * is_service_running();
   * @examples_end
   *
   * @return True when the requested service or UI readiness condition is satisfied.
   */
  bool is_service_running();

  /**
   * @brief Start the service and wait for startup to complete.
   * @examples
   * start_service();
   * @examples_end
   *
   * @return True when the requested service or UI readiness condition is satisfied.
   */
  bool start_service();

  /**
   * @brief Ask the running host to bring its settings window to the front.
   *
   * The host owns a named event for this. A window message would be simpler and
   * wrong: the host's window belongs to SYSTEM at high integrity, so a
   * medium-integrity PostMessage from a shortcut click is dropped by UIPI with
   * nothing reported anywhere.
   *
   * @return true if the event was signalled.
   */
  bool signal_show_ui();
}  // namespace service_ctrl
#endif
