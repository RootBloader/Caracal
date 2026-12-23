/**
 * @file src/platform/windows/misc.h
 * @brief Miscellaneous declarations for Windows.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// platform includes
#include <Windows.h>
#include <winnt.h>

// local includes
#include "utf_utils.h"

namespace platf {
  /**
   * @brief Convert a UTF-8 string into a UTF-16 wide string.
   * @param string The UTF-8 string.
   * @return The converted UTF-16 wide string.
   */
  inline std::wstring from_utf8(const std::string &string) {
    return utf_utils::from_utf8(string);
  }

  /**
   * @brief Convert a UTF-16 wide string into a UTF-8 string.
   * @param string The UTF-16 wide string.
   * @return The converted UTF-8 string.
   */
  inline std::string to_utf8(const std::wstring &string) {
    return utf_utils::to_utf8(string);
  }

  /**
   * @brief Check if the current process is running under the SYSTEM account.
   */
  bool is_running_as_system();

  /**
   * @brief Check whether this process holds an elevated token.
   *
   * Distinct from is_running_as_system(). A host started from a console by an
   * administrator is elevated but not SYSTEM, and the paths that install
   * drivers work in both cases; a host started by that same administrator
   * without elevation is neither, and they do not.
   *
   * @return `true` when the process token is elevated.
   */
  bool is_process_elevated();

  /**
   * @brief Obtain the current sessions user's primary token with elevated privileges if available.
   * @param elevated Request an elevated token if the user has one.
   * @return User token handle or nullptr on failure (caller must CloseHandle on success).
   */
  HANDLE retrieve_users_token(bool elevated);

  /**
   * @brief Impersonate the current user while running the callback.
   *
   * @param user_token Primary token of the user to impersonate.
   * @param callback Function executed while impersonating.
   * @return Error code reported by the impersonation attempt.
   */
  std::error_code impersonate_current_user(HANDLE user_token, std::function<void()> callback);

  /**
   * @brief Check whether an interactive console session is active.
   *
   * @return `true` when a console session is attached, `false` otherwise.
   */
  bool has_active_console_session();

  /**
   * @brief Check whether the lock or login screen owns the input desktop.
   *
   * @return `true` when the Winlogon desktop is active, `false` otherwise.
   */
  bool is_lock_screen_active();

  /**
   * @brief Basic identity of a hardware display adapter.
   */
  struct gpu_info_t {
    std::string description;  ///< Adapter description string reported by DXGI.
    std::uint32_t vendor_id = 0;  ///< PCI vendor ID.
    std::uint32_t device_id = 0;  ///< PCI device ID.
    std::uint64_t dedicated_video_memory = 0;  ///< Dedicated video memory in bytes.
  };

  /**
   * @brief Enumerate hardware display adapters, skipping software devices.
   *
   * @return Adapter identities reported by DXGI.
   */
  std::vector<gpu_info_t> enumerate_gpus();

  /**
   * @brief Check whether an NVIDIA display adapter is present.
   *
   * @return `true` when an NVIDIA adapter is found, `false` otherwise.
   */
  bool has_nvidia_gpu();

  /**
   * @brief Windows version details read from the registry and ntdll.
   */
  struct windows_version_info_t {
    std::string display_version;  ///< Marketing version string, e.g. 23H2.
    std::string release_id;  ///< Legacy release ID string.
    std::string product_name;  ///< Product name from the registry.
    std::string current_build;  ///< Build number as a string.
    std::optional<std::uint32_t> build_number;  ///< Parsed build number.
    std::optional<std::uint32_t> major_version;  ///< OS major version.
    std::optional<std::uint32_t> minor_version;  ///< OS minor version.
  };

  /**
   * @brief Query the Windows version, preferring the registry over shimmed APIs.
   *
   * @return Version details; fields are empty or unset when unavailable.
   */
  windows_version_info_t query_windows_version();

  /**
   * @brief Write status details to the log.
   *
   * @param prefix Text prefix used when formatting the message.
   * @param status Native status code returned by the platform API.
   */
  void print_status(const std::string_view &prefix, HRESULT status);
  /**
   * @brief Synchronize thread desktop.
   *
   * @return true when the thread desktop was synchronized successfully.
   */
  HDESK syncThreadDesktop();

  /**
   * @brief Read the current Windows high-resolution performance counter.
   *
   * @return Raw QPC tick value from `QueryPerformanceCounter`.
   */
  int64_t qpc_counter();

  /**
   * @brief Convert the difference between two QPC readings to nanoseconds.
   *
   * @param performance_counter1 Newer performance-counter reading.
   * @param performance_counter2 Older performance-counter reading.
   * @return Duration represented by the difference between two QPC values.
   */
  std::chrono::nanoseconds qpc_time_difference(int64_t performance_counter1, int64_t performance_counter2);

  /**
   * @brief Get file version information from a Windows executable or driver file.
   * @param file_path Path to the file to query.
   * @param version_str Output parameter for version string in format "major.minor.build.revision".
   * @return true if version info was successfully extracted, false otherwise.
   */
  bool getFileVersionInfo(const std::filesystem::path &file_path, std::string &version_str);
}  // namespace platf
