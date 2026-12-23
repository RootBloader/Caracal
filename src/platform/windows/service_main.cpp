/**
 * @file src/platform/windows/service_main.cpp
 * @brief Launches Caracal.exe into the console session as SYSTEM.
 *
 * This was tools/sunshinesvc.cpp, a separate executable. It is now part of
 * Caracal.exe and reached through `--service`, so the product installs one
 * binary and registers one service that points at it.
 */
#define WIN32_LEAN_AND_MEAN
#include <format>
#include <string>
#include <Windows.h>
#include <WtsApi32.h>

#include "src/platform/windows/service_main.h"

// PROC_THREAD_ATTRIBUTE_JOB_LIST is currently missing from MinGW headers
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
  #define PROC_THREAD_ATTRIBUTE_JOB_LIST ProcThreadAttributeValue(13, FALSE, TRUE, FALSE)
#endif

namespace {

  SERVICE_STATUS_HANDLE service_status_handle;
  SERVICE_STATUS service_status;
  HANDLE stop_event;
  HANDLE session_change_event;

  constexpr auto SERVICE_NAME = "CaracalService";

  DWORD WINAPI HandlerEx(DWORD dwControl, DWORD dwEventType, LPVOID lpEventData, LPVOID lpContext) {
    switch (dwControl) {
      case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;

      case SERVICE_CONTROL_SESSIONCHANGE:
        // If a new session connects to the console, restart the host
        // to allow it to spawn inside the new console session.
        if (dwEventType == WTS_CONSOLE_CONNECT) {
          SetEvent(session_change_event);
        }
        return NO_ERROR;

      case SERVICE_CONTROL_PRESHUTDOWN:
        // The system is shutting down
      case SERVICE_CONTROL_STOP:
        // Let SCM know we're stopping in up to 30 seconds
        service_status.dwCurrentState = SERVICE_STOP_PENDING;
        service_status.dwControlsAccepted = 0;
        service_status.dwWaitHint = 30 * 1000;
        SetServiceStatus(service_status_handle, &service_status);

        // Trigger ServiceMain() to start cleanup
        SetEvent(stop_event);
        return NO_ERROR;

      default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
  }

  HANDLE CreateJobObjectForChildProcess() {
    HANDLE job_handle = CreateJobObjectW(nullptr, nullptr);
    if (!job_handle) {
      return nullptr;
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limit_info = {};

    // Kill the host when the final job object handle is closed (which will happen if we terminate unexpectedly).
    // This ensures we don't leave an orphaned host running with an inherited handle to our log file.
    job_limit_info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;

    // Allow the host to use CREATE_BREAKAWAY_FROM_JOB when spawning processes to ensure they can live beyond
    // the lifetime of the service. This avoids unexpected user data loss if we crash or are killed.
    job_limit_info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_BREAKAWAY_OK;

    if (!SetInformationJobObject(job_handle, JobObjectExtendedLimitInformation, &job_limit_info, sizeof(job_limit_info))) {
      CloseHandle(job_handle);
      return nullptr;
    }

    return job_handle;
  }

  LPPROC_THREAD_ATTRIBUTE_LIST AllocateProcThreadAttributeList(DWORD attribute_count) {
    SIZE_T size;
    InitializeProcThreadAttributeList(nullptr, attribute_count, 0, &size);

    auto list = (LPPROC_THREAD_ATTRIBUTE_LIST) HeapAlloc(GetProcessHeap(), 0, size);
    if (list == nullptr) {
      return nullptr;
    }

    if (!InitializeProcThreadAttributeList(list, attribute_count, 0, &size)) {
      HeapFree(GetProcessHeap(), 0, list);
      return nullptr;
    }

    return list;
  }

  HANDLE DuplicateTokenForSession(DWORD console_session_id) {
    HANDLE current_token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE, &current_token)) {
      return nullptr;
    }

    // Duplicate our own LocalSystem token
    HANDLE new_token;
    if (!DuplicateTokenEx(current_token, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation, TokenPrimary, &new_token)) {
      CloseHandle(current_token);
      return nullptr;
    }

    CloseHandle(current_token);

    // Change the duplicated token to the console session ID
    if (!SetTokenInformation(new_token, TokenSessionId, &console_session_id, sizeof(console_session_id))) {
      CloseHandle(new_token);
      return nullptr;
    }

    return new_token;
  }

  HANDLE OpenLogFileHandle() {
    WCHAR log_file_name[MAX_PATH];

    // Create caracal.log in the Temp folder (usually %SYSTEMROOT%\Temp)
    GetTempPathW(_countof(log_file_name), log_file_name);
    wcscat_s(log_file_name, L"caracal.log");

    // The file handle must be inheritable for our child process to use it
    SECURITY_ATTRIBUTES security_attributes = {sizeof(security_attributes), nullptr, TRUE};

    // Overwrite the old caracal.log
    return CreateFileW(log_file_name, GENERIC_WRITE, FILE_SHARE_READ, &security_attributes, CREATE_ALWAYS, 0, nullptr);
  }

  bool RunTerminationHelper(HANDLE console_token, DWORD pid) {
    WCHAR module_path[MAX_PATH];
    GetModuleFileNameW(nullptr, module_path, _countof(module_path));
    std::wstring command;

    command += L'"';
    command += module_path;
    command += L'"';
    command += std::format(L" --terminate {}", pid);

    STARTUPINFOW startup_info = {};
    startup_info.cb = sizeof(startup_info);
    startup_info.lpDesktop = (LPWSTR) L"winsta0\\default";

    // Execute ourselves as a detached process in the user session with the --terminate argument.
    // This will allow us to attach to the host's console and send it a Ctrl-C event.
    PROCESS_INFORMATION process_info;
    // data(), not c_str(): the wide CreateProcess family may write into the
    // command line it is given.
    if (!CreateProcessAsUserW(console_token, module_path, command.data(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT | DETACHED_PROCESS, nullptr, nullptr, &startup_info, &process_info)) {
      return false;
    }

    // Wait for the termination helper to complete. Bounded: the helper only
    // attaches to a console and sends one event, and a wait with no end here
    // would hold the service in STOP_PENDING until the control manager gave up
    // on it, taking the 20 second grace the caller allows the host with it.
    if (WaitForSingleObject(process_info.hProcess, 5000) != WAIT_OBJECT_0) {
      TerminateProcess(process_info.hProcess, ERROR_TIMEOUT);
      WaitForSingleObject(process_info.hProcess, 1000);
      CloseHandle(process_info.hProcess);
      CloseHandle(process_info.hThread);
      return false;
    }

    // Check the exit status of the helper process
    DWORD exit_code = ERROR_INVALID_FUNCTION;
    GetExitCodeProcess(process_info.hProcess, &exit_code);

    // Cleanup handles
    CloseHandle(process_info.hProcess);
    CloseHandle(process_info.hThread);

    // If the helper process returned 0, it succeeded
    return exit_code == 0;
  }

  VOID WINAPI ServiceMain(DWORD dwArgc, LPTSTR *lpszArgv) {
    service_status_handle = RegisterServiceCtrlHandlerEx(SERVICE_NAME, HandlerEx, nullptr);
    if (service_status_handle == nullptr) {
      // Nothing we can really do here but terminate ourselves
      ExitProcess(GetLastError());
      return;
    }

    // Tell SCM we're starting
    service_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    service_status.dwServiceSpecificExitCode = 0;
    service_status.dwWin32ExitCode = NO_ERROR;
    service_status.dwWaitHint = 0;
    service_status.dwControlsAccepted = 0;
    service_status.dwCheckPoint = 0;
    service_status.dwCurrentState = SERVICE_START_PENDING;
    SetServiceStatus(service_status_handle, &service_status);

    // The host we spawn is this same executable, found by its own module path.
    // Never a bare "Caracal.exe": a relative name resolves against the working
    // directory, and getting that wrong makes CreateProcessAsUserW fail every
    // three seconds with nothing written anywhere.
    WCHAR host_path[MAX_PATH];
    if (GetModuleFileNameW(nullptr, host_path, _countof(host_path)) == 0) {
      service_status.dwWin32ExitCode = GetLastError();
      service_status.dwCurrentState = SERVICE_STOPPED;
      SetServiceStatus(service_status_handle, &service_status);
      return;
    }

    // Create a manual-reset stop event
    stop_event = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (stop_event == nullptr) {
      // Tell SCM we failed to start
      service_status.dwWin32ExitCode = GetLastError();
      service_status.dwCurrentState = SERVICE_STOPPED;
      SetServiceStatus(service_status_handle, &service_status);
      return;
    }

    // Create an auto-reset session change event
    session_change_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (session_change_event == nullptr) {
      // Tell SCM we failed to start
      service_status.dwWin32ExitCode = GetLastError();
      service_status.dwCurrentState = SERVICE_STOPPED;
      SetServiceStatus(service_status_handle, &service_status);
      return;
    }

    auto log_file_handle = OpenLogFileHandle();
    if (log_file_handle == INVALID_HANDLE_VALUE) {
      // Tell SCM we failed to start
      service_status.dwWin32ExitCode = GetLastError();
      service_status.dwCurrentState = SERVICE_STOPPED;
      SetServiceStatus(service_status_handle, &service_status);
      return;
    }

    // We can use a single STARTUPINFOEXW for all the processes that we launch
    STARTUPINFOEXW startup_info = {};
    startup_info.StartupInfo.cb = sizeof(startup_info);
    startup_info.StartupInfo.lpDesktop = (LPWSTR) L"winsta0\\default";
    startup_info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup_info.StartupInfo.hStdInput = nullptr;
    startup_info.StartupInfo.hStdOutput = log_file_handle;
    startup_info.StartupInfo.hStdError = log_file_handle;

    // Allocate an attribute list with space for 2 entries
    startup_info.lpAttributeList = AllocateProcThreadAttributeList(2);
    if (startup_info.lpAttributeList == nullptr) {
      // Tell SCM we failed to start
      service_status.dwWin32ExitCode = GetLastError();
      service_status.dwCurrentState = SERVICE_STOPPED;
      SetServiceStatus(service_status_handle, &service_status);
      return;
    }

    // Only allow the host to inherit the log file handle, not all inheritable handles
    UpdateProcThreadAttribute(startup_info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &log_file_handle, sizeof(log_file_handle), nullptr, nullptr);

    // Tell SCM we're running (and stoppable now)
    service_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_PRESHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE;
    service_status.dwCurrentState = SERVICE_RUNNING;
    SetServiceStatus(service_status_handle, &service_status);

    // Loop every 3 seconds until the stop event is set or the host is running
    while (WaitForSingleObject(stop_event, 3000) != WAIT_OBJECT_0) {
      auto console_session_id = WTSGetActiveConsoleSessionId();
      if (console_session_id == 0xFFFFFFFF) {
        // No console session yet
        continue;
      }

      auto console_token = DuplicateTokenForSession(console_session_id);
      if (console_token == nullptr) {
        continue;
      }

      // Job objects cannot span sessions, so we must create one for each process
      auto job_handle = CreateJobObjectForChildProcess();
      if (job_handle == nullptr) {
        CloseHandle(console_token);
        continue;
      }

      // Start the host inside our job object
      UpdateProcThreadAttribute(startup_info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job_handle, sizeof(job_handle), nullptr, nullptr);

      // lpCommandLine is null, so the child sees argc == 1 and runs as the host
      // rather than re-entering the service branch.
      PROCESS_INFORMATION process_info;
      if (!CreateProcessAsUserW(console_token, host_path, nullptr, nullptr, nullptr, TRUE, CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, (LPSTARTUPINFOW) &startup_info, &process_info)) {
        CloseHandle(console_token);
        CloseHandle(job_handle);
        continue;
      }

      bool still_running;
      do {
        // Wait for the stop event to be set, the host to terminate, or the console session to change
        const HANDLE wait_objects[] = {stop_event, process_info.hProcess, session_change_event};
        switch (WaitForMultipleObjects(_countof(wait_objects), wait_objects, FALSE, INFINITE)) {
          case WAIT_OBJECT_0 + 2:
            if (WTSGetActiveConsoleSessionId() == console_session_id) {
              // The active console session didn't actually change. Let the host keep running.
              still_running = true;
              continue;
            }
            // Fall-through to terminate the host and start it again.
          case WAIT_OBJECT_0:
            // The service is shutting down, so try to gracefully terminate the host.
            // If it doesn't terminate in 20 seconds, we will forcefully terminate it.
            if (!RunTerminationHelper(console_token, process_info.dwProcessId) ||
                WaitForSingleObject(process_info.hProcess, 20000) != WAIT_OBJECT_0) {
              // If it won't terminate gracefully, kill it now
              TerminateProcess(process_info.hProcess, ERROR_PROCESS_ABORTED);
            }
            still_running = false;
            break;

          case WAIT_OBJECT_0 + 1:
            {
              // The host terminated itself.

              DWORD exit_code;
              if (GetExitCodeProcess(process_info.hProcess, &exit_code) && exit_code == ERROR_SHUTDOWN_IN_PROGRESS) {
                // The host is asking for us to shut down, so gracefully stop ourselves.
                SetEvent(stop_event);
              }
              still_running = false;
              break;
            }

          default:
            // WAIT_FAILED: one of the handles went bad, so there is nothing left
            // to wait on. Looping would spin on a wait that fails at once, and
            // walking away would leave the host running with nobody watching it.
            TerminateProcess(process_info.hProcess, ERROR_PROCESS_ABORTED);
            still_running = false;
            break;
        }
      } while (still_running);

      CloseHandle(process_info.hThread);
      CloseHandle(process_info.hProcess);
      CloseHandle(console_token);
      CloseHandle(job_handle);
    }

    // Let SCM know we've stopped
    service_status.dwCurrentState = SERVICE_STOPPED;
    SetServiceStatus(service_status_handle, &service_status);
  }

}  // namespace

namespace service_main {

  std::wstring install_root_from_module_path(const std::wstring &module_path) {
    auto last_sep = module_path.find_last_of(L"\\/");
    if (last_sep == std::wstring::npos) {
      return module_path;
    }
    return module_path.substr(0, last_sep);
  }

  // This will run in a child process in the user session
  int run_terminate(unsigned long pid) {
    // A process can only be attached to one console, and AttachConsole fails
    // with ERROR_ACCESS_DENIED while we hold our own. The service spawns this
    // detached so it never had one, but anyone running it from a shell does,
    // and without this the command fails for a reason that looks like a
    // permissions problem and is not. Nothing has been printed yet, so there is
    // nothing to lose by letting the console go.
    FreeConsole();

    // Attach to the host's console
    if (!AttachConsole(pid)) {
      return GetLastError();
    }

    // Disable our own Ctrl-C handling
    SetConsoleCtrlHandler(nullptr, TRUE);

    // Send a Ctrl-C event to the host
    if (!GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0)) {
      return GetLastError();
    }

    return 0;
  }

  int run_service() {
    static const SERVICE_TABLE_ENTRY service_table[] = {
      {(LPSTR) SERVICE_NAME, ServiceMain},
      {nullptr, nullptr}
    };

    // By default, services have their current directory set to %SYSTEMROOT%\System32.
    // Caracal.exe sits in the install root, so one path component comes off: the
    // file name. The old wrapper lived in tools\ and stripped two.
    WCHAR module_path[MAX_PATH];
    GetModuleFileNameW(nullptr, module_path, _countof(module_path));
    SetCurrentDirectoryW(install_root_from_module_path(module_path).c_str());

    // Trigger our ServiceMain()
    if (!StartServiceCtrlDispatcher(service_table)) {
      // Run from a console rather than by the service control manager, this is
      // 1063, ERROR_FAILED_SERVICE_CONTROLLER_CONNECT. Returning the error
      // rather than the API's BOOL is what makes that visible in %ERRORLEVEL%.
      return GetLastError();
    }
    return 0;
  }

}  // namespace service_main
