#pragma once

/**
 * @file tools/display_helper_paths.h
 * @brief Path and singleton helpers for the display helper.
 *
 * Snapshot file locations, state-file search order, and the single-instance
 * mutex live here instead of being privately reimplemented by the entry point.
 */

#ifdef _WIN32

  #include <algorithm>
  #include <cwchar>
  #include <filesystem>
  #include <string>
  #include <vector>

  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <winsock2.h>
  #include <windows.h>
  #include <shlobj.h>

  #include "src/platform/windows/ipc/misc_utils.h"

namespace display_helper_paths {
  inline HANDLE make_named_mutex(const wchar_t *name) {
    SECURITY_ATTRIBUTES sa {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    return CreateMutexW(&sa, FALSE, name);
  }

  inline bool ensure_single_instance(HANDLE &out_handle) {
    out_handle = make_named_mutex(L"Global\\CaracalDisplayHelper");
    if (!out_handle && GetLastError() == ERROR_ACCESS_DENIED) {
      out_handle = make_named_mutex(L"Local\\CaracalDisplayHelper");
    }
    if (!out_handle) {
      return true;  // continue; best-effort singleton failed
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
      return false;  // another instance running
    }
    return true;
  }

  inline void hide_console_window() {
    if (HWND console = GetConsoleWindow()) {
      ShowWindow(console, SW_HIDE);
    }
  }

  // Whether this process can actually create a file in a directory.
  //
  // Existence is not permission. The install directory is under Program Files,
  // which an ordinary user can read and list but not write, so every check that
  // stops at is_directory() will happily hand back a path that silently
  // discards everything written to it. Probing with a real file is the only
  // honest test, and it is cheap because it happens once at startup.
  // Whether the helper's own log in this directory can be appended to.
  //
  // Creating a new file and appending to an existing one are different rights,
  // and this is where that distinction bites: the log is created by whichever
  // instance runs first, and a helper started as SYSTEM leaves behind a file an
  // ordinary user cannot write. The user-run helper that follows passes the
  // directory probe, fails to open the log, and logs nothing at all for the
  // rest of its life. Probing the actual file is the only way to catch that.
  inline bool log_is_appendable(const std::filesystem::path &dir) {
    const auto log = dir / L"caracal_display_helper.log";
    std::error_code ec;
    if (!std::filesystem::exists(log, ec)) {
      return true;  // nothing in the way; the directory probe governs.
    }
    HANDLE h = CreateFileW(
      log.c_str(),
      FILE_APPEND_DATA,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr,
      OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL,
      nullptr
    );
    if (h == INVALID_HANDLE_VALUE) {
      return false;
    }
    CloseHandle(h);
    return true;
  }

  inline bool directory_is_writable(const std::filesystem::path &dir) {
    const auto probe = dir / L"caracal_write_probe.tmp";
    HANDLE h = CreateFileW(
      probe.c_str(),
      GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr,
      CREATE_ALWAYS,
      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
      nullptr
    );
    if (h == INVALID_HANDLE_VALUE) {
      return false;
    }
    CloseHandle(h);
    return true;
  }

  // Caracal consolidation: the single data directory lives next to the install,
  // matching the main app's platf::appdata() (= <exe-dir>/config). The helper
  // exe ships in <install>/tools, so the shared dir is <install>/config.
  //
  // This used to assume the helper always runs as SYSTEM and so could write
  // under Program Files. It does not: the host spawns it into the console
  // session as the logged-in user, and that user cannot write there. The
  // directory still exists and is still a directory, so the old check passed
  // and the helper spent its life logging into a file it was not allowed to
  // create -- which is exactly the state that made an APPLY failure impossible
  // to diagnose. Returns empty when it is not writable, so callers fall back to
  // a location that is.
  inline std::filesystem::path compute_install_data_dir() {
    wchar_t exe_path[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exe_path, MAX_PATH)) {
      return {};
    }
    const std::filesystem::path module_dir = std::filesystem::path(exe_path).parent_path();
    if (module_dir.empty()) {
      return {};
    }
    const std::filesystem::path candidate =
      (_wcsicmp(module_dir.filename().c_str(), L"tools") == 0) ?
        module_dir.parent_path() / L"config" :
        module_dir / L"config";
    std::error_code ec;
    std::filesystem::create_directories(candidate, ec);
    if (std::filesystem::is_directory(candidate, ec) && directory_is_writable(candidate) && log_is_appendable(candidate)) {
      return candidate;
    }
    return {};
  }

  inline std::filesystem::path compute_log_dir() {
    // Caracal: the consolidated install-relative dir wins.
    if (auto consolidated = compute_install_data_dir(); !consolidated.empty()) {
      return consolidated;
    }

    // Fallbacks only, and all under a single Caracal folder so nothing is left
    // in a Sunshine/Vibeshine directory: %PROGRAMDATA%\Caracal, then
    // %APPDATA%\Caracal, then temp, then cwd. Each is probed rather than
    // assumed: %PROGRAMDATA%\Caracal in particular may already exist having
    // been created by a SYSTEM-run helper, in which case an ordinary user
    // cannot write to it and the chain has to keep going. %APPDATA% is
    // per-user and is the one that always works for a helper running as the
    // logged-in user.
    std::wstring programDataW;
    programDataW.resize(MAX_PATH);
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, SHGFP_TYPE_CURRENT, programDataW.data()))) {
      programDataW.resize(wcslen(programDataW.c_str()));
      auto path = std::filesystem::path(programDataW) / L"Caracal";
      std::error_code ec;
      std::filesystem::create_directories(path, ec);
      if (directory_is_writable(path) && log_is_appendable(path)) {
        return path;
      }
    }

    // Next, %APPDATA%
    std::wstring envAppData;
    DWORD needed = GetEnvironmentVariableW(L"APPDATA", nullptr, 0);
    if (needed > 0) {
      envAppData.resize(needed);
      DWORD written = GetEnvironmentVariableW(L"APPDATA", envAppData.data(), needed);
      if (written > 0) {
        envAppData.resize(written);
        auto path = std::filesystem::path(envAppData) / L"Caracal";
        std::error_code ec;
        std::filesystem::create_directories(path, ec);
        if (directory_is_writable(path)) {
          return path;
        }
      }
    }

    // Fallback: temp directory or current dir
    std::wstring tempW;
    tempW.resize(MAX_PATH);
    DWORD tlen = GetTempPathW(MAX_PATH, tempW.data());
    if (tlen > 0 && tlen < MAX_PATH) {
      tempW.resize(tlen);
      auto path = std::filesystem::path(tempW) / L"Caracal";
      std::error_code ec;
      std::filesystem::create_directories(path, ec);
      if (directory_is_writable(path) && log_is_appendable(path)) {
        return path;
      }
    }
    auto path = std::filesystem::path(L".") / L"Caracal";
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return path;
  }

  inline std::filesystem::path compute_snapshot_dir() {
    // Caracal: snapshots live in the same consolidated dir as everything else.
    if (auto consolidated = compute_install_data_dir(); !consolidated.empty()) {
      return consolidated;
    }

    // When running as SYSTEM, prefer a shared ProgramData location for snapshots.
    if (platf::dxgi::is_running_as_system()) {
      std::wstring programDataW;
      programDataW.resize(MAX_PATH);
      if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, SHGFP_TYPE_CURRENT, programDataW.data()))) {
        programDataW.resize(wcslen(programDataW.c_str()));
        auto path = std::filesystem::path(programDataW) / L"Caracal";
        std::error_code ec;
        std::filesystem::create_directories(path, ec);
        return path;
      }
    }

    // Default to the fallback locations inside compute_log_dir.
    return compute_log_dir();
  }

  struct SnapshotPaths {
    std::filesystem::path golden;
    std::filesystem::path golden_status;
    std::filesystem::path session_current;
    std::filesystem::path session_previous;
    std::filesystem::path caracal_state;
  };

  inline SnapshotPaths make_snapshot_paths(const std::filesystem::path &root) {
    return SnapshotPaths {
      .golden = root / L"display_golden_restore.json",
      .golden_status = root / L"display_golden_restore_status.json",
      .session_current = root / L"display_session_current.json",
      .session_previous = root / L"display_session_previous.json",
      .caracal_state = root / L"caracal_state.json",
    };
  }

  inline std::vector<std::filesystem::path> executable_config_search_roots() {
    std::vector<std::filesystem::path> roots;
    wchar_t exe_path[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exe_path, MAX_PATH)) {
      return roots;
    }

    const auto module_path = std::filesystem::path(exe_path);
    const auto module_dir = module_path.parent_path();
    if (module_dir.empty()) {
      return roots;
    }

    roots.push_back(module_dir / L"config");
    roots.push_back(module_dir.parent_path() / L"config");
    roots.push_back(module_dir.parent_path());
    return roots;
  }

  inline std::vector<std::filesystem::path> snapshot_search_roots() {
    std::vector<std::filesystem::path> roots;
    const auto user_root = compute_log_dir();
    if (!user_root.empty()) {
      roots.push_back(user_root);
    }
    {
      std::wstring programDataW;
      programDataW.resize(MAX_PATH);
      if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, SHGFP_TYPE_CURRENT, programDataW.data()))) {
        programDataW.resize(wcslen(programDataW.c_str()));
        roots.push_back(std::filesystem::path(programDataW) / L"Caracal");
      }
    }
    for (const auto &root : executable_config_search_roots()) {
      if (!root.empty()) {
        roots.push_back(root);
      }
    }
    // De-duplicate while preserving order.
    std::vector<std::filesystem::path> uniq;
    for (const auto &root : roots) {
      if (root.empty()) {
        continue;
      }
      if (std::find(uniq.begin(), uniq.end(), root) == uniq.end()) {
        uniq.push_back(root);
      }
    }
    return uniq;
  }
}  // namespace display_helper_paths

#endif  // _WIN32
