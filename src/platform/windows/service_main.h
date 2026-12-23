/**
 * @file src/platform/windows/service_main.h
 * @brief Service-control and termination-helper entry points for Caracal.exe.
 *
 * Caracal ships one executable. The same binary is the streaming host, the
 * Windows service that launches the host into the console session, and the
 * helper that sends the host a Ctrl-C on shutdown. Which one it is comes from
 * argv, dispatched in main() before any configuration is read.
 */
#pragma once

// standard includes
#include <string>

namespace service_main {
  /**
   * @brief Run as the Windows service, `Caracal.exe --service`.
   *
   * Sets the working directory to the install root, then hands control to the
   * service control dispatcher. Blocks until the service stops. Returns 1063
   * when run outside the service control manager.
   *
   * @return Process exit code.
   */
  int run_service();

  /**
   * @brief Run as the termination helper, `Caracal.exe --terminate <pid>`.
   *
   * Attaches to the host's console and sends it a Ctrl-C event, which the
   * host's console control handler turns into a clean shutdown.
   *
   * @param pid Process id of the host to stop.
   * @return 0 on success, a Windows error code otherwise.
   */
  int run_terminate(unsigned long pid);

  /**
   * @brief Strip the file name off a module path to get the install root.
   *
   * Caracal.exe lives in the install root, so exactly one component comes off.
   * The old service wrapper lived in `tools\` and stripped two; stripping the
   * wrong number sets the service's working directory to the wrong place and
   * the host is never found.
   *
   * @param module_path Full path to the running executable.
   * @return The directory holding it. A path with no separator is returned as is.
   */
  std::wstring install_root_from_module_path(const std::wstring &module_path);
}  // namespace service_main
