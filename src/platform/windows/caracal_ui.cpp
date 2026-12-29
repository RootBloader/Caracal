/**
 * @file src/platform/windows/caracal_ui.cpp
 * @brief Loading the CLR in-process and running the Caracal UI on a host thread.
 */
// standard includes
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>

// platform includes
// clang-format off
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <accctrl.h>
#include <aclapi.h>
#include <objbase.h>
#include <sddl.h>
// clang-format on

// local includes
#include "caracal_ui.h"
#include "src/caracal_bridge.h"
#include "src/entry_handler.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"

using namespace std::literals;

namespace caracal_ui {

  namespace {
    // ---- the hostfxr ABI, declared by hand ----
    //
    // Deliberately not the SDK headers from the dotnet install: they pin an SDK
    // version that is not a build input, and they invite nethost.lib, which this
    // mingw build cannot consume. x64 Windows has one calling convention, so
    // mingw and the CLR agree on all of this without an argument.

    using char_t = wchar_t;
    using hostfxr_handle = void *;

    struct hostfxr_initialize_parameters {
      size_t size;
      const char_t *host_path;
      const char_t *dotnet_root;
    };

    constexpr int hdt_load_assembly_and_get_function_pointer = 5;

#define UNMANAGEDCALLERSONLY_METHOD ((const char_t *) -1)

    using hostfxr_error_writer_fn = void(__cdecl *)(const char_t *message);
    using hostfxr_set_error_writer_fn = hostfxr_error_writer_fn(__cdecl *)(hostfxr_error_writer_fn);
    using hostfxr_initialize_for_dotnet_command_line_fn = int32_t(__cdecl *)(int, const char_t **, const hostfxr_initialize_parameters *, hostfxr_handle *);
    using hostfxr_get_runtime_delegate_fn = int32_t(__cdecl *)(hostfxr_handle, int, void **);
    using hostfxr_close_fn = int32_t(__cdecl *)(hostfxr_handle);

    using load_assembly_and_get_function_pointer_fn = int32_t(__cdecl *)(
      const char_t *assembly_path,
      const char_t *type_name,
      const char_t *method_name,
      const char_t *delegate_type_name,
      void *reserved,
      void **delegate
    );

    /// The one managed function the host ever resolves. Everything else the UI
    /// needs travels through the table this receives.
    using managed_run_fn = int32_t(__cdecl *)(void *api);

    // ---- state ----

    hostfxr_close_fn g_hostfxr_close = nullptr;
    hostfxr_handle g_ctx = nullptr;
    managed_run_fn g_managed_run = nullptr;

    /**
     * @brief The table handed to managed code, when it is not the host's own.
     *
     * Null in the streaming host, which passes the in-process bridge. Set in a
     * `--ui` satellite, where the same managed entry point drives a table whose
     * functions are round trips to the host over a named pipe. The managed side
     * cannot tell the two apart, which is the point.
     */
    const caracal_host_api_t *g_api = nullptr;

    /// How long the managed UI gets to report ready once it has a desktop to
    /// draw on. Measured at 106 ms on a warm machine; this is not a performance
    /// budget, it is the point past which "still starting" stops being a
    /// credible explanation for a host with no icon and no window.
    constexpr DWORD UI_READY_TIMEOUT_MS = 60000;

    std::atomic<bool> g_running {false};
    HANDLE g_shutdown_handle = nullptr;  ///< Manual reset. Wakes the shell wait and the show-UI wait.
    HANDLE g_thread_exited = nullptr;  ///< Manual reset. Set when the managed entry point returns.
    HANDLE g_shell_ready = nullptr;  ///< Manual reset. Set once there is a desktop to draw on.
    HANDLE g_ui_ready = nullptr;  ///< Manual reset. Set when the managed UI reports itself up.
    HANDLE g_show_ui_event = nullptr;
    void (*g_show_handler)() = nullptr;  ///< Set once before start(); see set_show_handler.
    std::thread g_ui_thread;
    std::thread g_show_ui_thread;
    std::thread g_watchdog_thread;

    /**
     * @brief Record that the settings window failed to appear.
     *
     * This used to start the C++ tray as a second notification-area icon so a
     * host whose window would not open could still be quit. It was the wrong
     * trade. The two icons carried two Quit commands and two Restart commands
     * for one product, the second icon outlived the condition that justified it
     * whenever the window merely arrived late, and removing it again needed a
     * lock, a liveness re-check and a twenty-iteration retry loop because
     * end_tray() is a no-op until the tray thread has reached tray_init().
     *
     * There is exactly one icon now, and it belongs to the settings window.
     * Quit and Restart live there and act on the pair: Quit exits the host with
     * ERROR_SHUTDOWN_IN_PROGRESS, which is the one code that stops the service
     * rather than having it respawn the host, and the host announces
     * host_exiting on the way down so the window closes with it. Restart goes
     * through platf::restart() and the window reattaches on its own.
     *
     * If the window genuinely cannot open, the host keeps streaming and says so
     * here. It is reachable through the Start Menu shortcut, and it can be
     * stopped with `sc stop CaracalService`. That is a worse failure mode than a
     * fallback icon on the rare occasion it fires, and a better product every
     * other time.
     */
    void report_ui_failure(const char *why) {
      BOOST_LOG(error) << "Caracal UI: "sv << why
                       << ". The host is still running and streaming; use the Start Menu shortcut to reopen the window, or `sc stop CaracalService` to stop it."sv;
    }

    std::string narrow(const wchar_t *w) {
      if (!w) {
        return {};
      }
      int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
      if (need <= 1) {
        return {};
      }
      std::string out(static_cast<size_t>(need - 1), '\0');
      WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), need, nullptr, nullptr);
      return out;
    }

    /**
     * @brief hostfxr's own diagnostics. Installing this first is what turns a
     *        bare hresult into a sentence, which is the difference between
     *        "the UI did not start" and knowing why.
     */
    void __cdecl hostfxr_error(const char_t *message) {
      BOOST_LOG(error) << "hostfxr: "sv << narrow(message);
    }

    /**
     * @brief Grants SYNCHRONIZE to Everyone on this thread's handle.
     *
     * Lifted from the C++ tray, which needed it for the same reason: when the
     * host runs as SYSTEM, Explorer cannot open the thread handle to watch for
     * the thread dying, and a stale tray icon is left behind forever if the
     * process goes down unexpectedly.
     */
    void grant_thread_synchronize() {
      PACL old_dacl = nullptr;
      PSECURITY_DESCRIPTOR sd = nullptr;
      auto error = GetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old_dacl, nullptr, &sd);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "Caracal UI: GetSecurityInfo() failed: "sv << error;
        return;
      }
      auto free_sd = util::fail_guard([sd]() {
        LocalFree(sd);
      });

      SID_IDENTIFIER_AUTHORITY sid_authority = SECURITY_WORLD_SID_AUTHORITY;
      PSID world_sid = nullptr;
      if (!AllocateAndInitializeSid(&sid_authority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &world_sid)) {
        BOOST_LOG(warning) << "Caracal UI: AllocateAndInitializeSid() failed: "sv << GetLastError();
        return;
      }
      auto free_sid = util::fail_guard([world_sid]() {
        FreeSid(world_sid);
      });

      EXPLICIT_ACCESS ea {};
      ea.grfAccessPermissions = SYNCHRONIZE;
      ea.grfAccessMode = GRANT_ACCESS;
      ea.grfInheritance = NO_INHERITANCE;
      ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
      ea.Trustee.ptstrName = (LPSTR) world_sid;

      PACL new_dacl = nullptr;
      error = SetEntriesInAcl(1, &ea, old_dacl, &new_dacl);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "Caracal UI: SetEntriesInAcl() failed: "sv << error;
        return;
      }
      auto free_new_dacl = util::fail_guard([new_dacl]() {
        LocalFree(new_dacl);
      });

      error = SetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, new_dacl, nullptr);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "Caracal UI: SetSecurityInfo() failed: "sv << error;
      }
    }

    /**
     * @brief Blocks until Explorer is up, or until shutdown.
     *
     * At boot the service spawns the host into a console session sitting at the
     * logon screen. There is no shell, no taskbar, and nothing for a tray icon
     * to register against. The host streams fine in that state; it just has
     * nowhere to draw. So this waits, interruptibly, instead of failing.
     *
     * @return true if a shell appeared, false if shutdown came first.
     */
    bool wait_for_shell() {
      bool logged = false;
      while (GetShellWindow() == nullptr) {
        if (!logged) {
          BOOST_LOG(info) << "Caracal UI: no interactive shell yet, waiting. The host streams without it."sv;
          logged = true;
        }
        if (WaitForSingleObject(g_shutdown_handle, 1000) == WAIT_OBJECT_0) {
          return false;
        }
      }
      return true;
    }

    /// Hands a show-window request to whoever owns the window in this process.
    void deliver_show_request() {
      if (g_show_handler) {
        g_show_handler();
        return;
      }
      caracal_bridge::request_show_ui();
    }

    /**
     * @brief Shows the window once on a fresh install, so a product that just
     *        installed itself does not appear to have done nothing.
     *
     * A marker file rather than a registry or config key: it is per install and
     * deleting it is the whole of the undo.
     */
    void show_on_first_run() {
      std::error_code ec;
      auto marker = platf::appdata() / "first-run.done";
      if (std::filesystem::exists(marker, ec)) {
        return;
      }
      std::filesystem::create_directories(platf::appdata(), ec);
      std::ofstream {marker.string()} << "Caracal has shown its window once. Delete this to see it again on next start.\n";
      BOOST_LOG(info) << "Caracal UI: first run on this install, showing the window once"sv;
      deliver_show_request();
    }
    void ui_thread_body() {
      platf::set_thread_name("caracal_ui");

      if (!wait_for_shell()) {
        BOOST_LOG(info) << "Caracal UI: shutdown before a shell appeared; no window was created"sv;
        SetEvent(g_thread_exited);
        return;
      }

      // OleInitialize, not CoInitializeEx: it does what [STAThread] does and
      // adds the OLE initialisation WPF wants for clipboard and drag and drop.
      HRESULT hr = OleInitialize(nullptr);
      if (FAILED(hr)) {
        BOOST_LOG(error) << std::format("Caracal UI: OleInitialize failed: {:#010x}"sv, static_cast<uint32_t>(hr));
        SetEvent(g_thread_exited);
        report_ui_failure("the UI thread could not enter a single-threaded apartment");
        return;
      }

      grant_thread_synchronize();

      DWORD session = 0;
      ProcessIdToSessionId(GetCurrentProcessId(), &session);
      BOOST_LOG(info) << "Caracal UI: STA thread ready in session "sv << session
                      << ", shell present, handing control to the managed entry point"sv;

      // From here the watchdog starts counting. Not before: a host sitting at a
      // logon screen has no desktop, and the C++ tray could not register on one
      // either, so there is nothing there to fall back to.
      SetEvent(g_shell_ready);

      // After the shell gate, not before: a host that starts at the logon screen
      // and never sees a desktop would otherwise burn its one first-run showing
      // on a window nobody could have seen.
      show_on_first_run();

      int32_t rc = 0;
      try {
        rc = g_managed_run(const_cast<caracal_host_api_t *>(g_api ? g_api : caracal_bridge::api()));
      } catch (...) {
        // Nothing should reach here: the managed entry point catches its own
        // exceptions. If something does, the host still has a stream to run.
        BOOST_LOG(error) << "Caracal UI: the managed entry point threw across the boundary"sv;
        rc = -1;
      }

      if (rc == 0) {
        BOOST_LOG(info) << "Caracal UI: the window closed. The host is still running."sv;
      } else {
        BOOST_LOG(error) << "Caracal UI: the managed entry point returned "sv << rc
                         << ". The host is still running, without a settings window."sv;
      }

      OleUninitialize();
      g_running.store(false, std::memory_order_release);
      SetEvent(g_thread_exited);

      // Only when the UI failed, and only when it is not the host that asked it
      // to close. rc 3 is an ABI mismatch, rc 4 is anything thrown out of
      // App.Run, and either way the icon and the window this host was going to
      // have are not coming.
      if (rc != 0 && WaitForSingleObject(g_shutdown_handle, 0) != WAIT_OBJECT_0) {
        report_ui_failure("the settings window stopped with an error");
      }
    }

    /**
     * @brief Notices a UI that started and never arrived.
     *
     * start() can only report what happened before the thread existed: hostfxr
     * loaded, the delegate resolved. Everything afterwards is managed code on
     * another thread, and the way that fails is by never returning at all,
     * which no return value can express. This is the thing that watches for it.
     */
    void watchdog_body() {
      platf::set_thread_name("caracal_uiwd");

      // g_thread_exited is in the gate so this thread cannot outlive a UI thread
      // that gave up before it ever reached a desktop. Those paths report
      // themselves; there is nothing for the watchdog to add.
      HANDLE gate[] = {g_shutdown_handle, g_shell_ready, g_thread_exited};
      if (WaitForMultipleObjects(3, gate, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
        return;
      }

      // g_ui_ready is checked before g_thread_exited: a UI that came up and was
      // then closed signals both, and the first one is the one that matters.
      HANDLE ready[] = {g_shutdown_handle, g_ui_ready, g_thread_exited};
      switch (WaitForMultipleObjects(3, ready, FALSE, UI_READY_TIMEOUT_MS)) {
        case WAIT_OBJECT_0:  // shutdown
        case WAIT_OBJECT_0 + 1:  // the UI is up and owns the tray
          return;
        case WAIT_OBJECT_0 + 2:
          // ui_thread_body has already dealt with this; nothing to add.
          return;
        default:
          // A minute is a judgement about when to stop expecting the window,
          // not a deadline it is obliged to meet, so this reports and stops
          // watching. Nothing has to be undone if the window turns up
          // afterwards: it brings the only icon there is with it.
          report_ui_failure("the settings window did not open within a minute of the desktop being ready");
          return;
      }
    }

    /**
     * @brief Creates the named event a Start Menu click signals, and waits on it.
     *
     * A window message would be simpler and wrong. The shortcut process is not
     * the process holding the window, and it has no HWND to send to; when the
     * window did live in the SYSTEM host, a medium-integrity PostMessage at it
     * was dropped by UIPI with no error anyone sees. A named event with a
     * deliberate DACL fails legibly instead.
     */
    void show_ui_thread_body() {
      platf::set_thread_name("caracal_showui");
      while (true) {
        HANDLE handles[] = {g_shutdown_handle, g_show_ui_event};
        DWORD w = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (w != WAIT_OBJECT_0 + 1) {
          return;
        }
        BOOST_LOG(info) << "Caracal UI: show requested"sv;
        deliver_show_request();
      }
    }

    void create_show_ui_event() {
      // SYSTEM and Administrators get everything; the interactive user gets
      // EVENT_MODIFY_STATE plus SYNCHRONIZE, which is all a shortcut needs. The
      // explicit DACL is required because a SYSTEM-created object's default DACL
      // shuts a normal user out.
      constexpr auto SDDL = L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x100002;;;IU)";

      PSECURITY_DESCRIPTOR sd = nullptr;
      SECURITY_ATTRIBUTES sa {};
      SECURITY_ATTRIBUTES *psa = nullptr;
      if (ConvertStringSecurityDescriptorToSecurityDescriptorW(SDDL, SDDL_REVISION_1, &sd, nullptr)) {
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        psa = &sa;
      }

      // Global needs SeCreateGlobalPrivilege, which the logged-on user running
      // the satellite does not have, so in practice this now lands on Local.
      // That is the right scope anyway: the window is per session, and the
      // shortcut that signals it runs in the same session. Global is still tried
      // first for a host that hosts its own window, and the log says which name
      // won so a failure to show the window is one grep away from an explanation.
      g_show_ui_event = CreateEventW(psa, FALSE, FALSE, L"Global\\CaracalShowUi");
      const char *scope = "Global";
      if (!g_show_ui_event) {
        g_show_ui_event = CreateEventW(psa, FALSE, FALSE, L"Local\\CaracalShowUi");
        scope = "Local";
      }
      if (sd) {
        LocalFree(sd);
      }

      if (!g_show_ui_event) {
        BOOST_LOG(warning) << "Caracal UI: could not create the show-window event: "sv << GetLastError();
        return;
      }
      BOOST_LOG(info) << "Caracal UI: listening for show requests on "sv << scope << "\\CaracalShowUi"sv;
      g_show_ui_thread = std::thread(show_ui_thread_body);
    }

  }  // namespace

  bool running() {
    return g_running.load(std::memory_order_acquire);
  }

  void set_show_handler(void (*handler)()) {
    g_show_handler = handler;
  }

  bool start(const caracal_host_api_t *api) {
    if (g_running.load(std::memory_order_acquire)) {
      return true;
    }

    g_api = api;

    wchar_t exe_path[MAX_PATH] {};
    if (!GetModuleFileNameW(nullptr, exe_path, MAX_PATH)) {
      BOOST_LOG(error) << "Caracal UI: GetModuleFileNameW failed: "sv << GetLastError();
      return false;
    }
    std::wstring host_path(exe_path);
    std::wstring dir(exe_path);
    if (auto p = dir.find_last_of(L'\\'); p != std::wstring::npos) {
      dir.resize(p);
    }

    // The settings app's publish sits in app\ beside Caracal.exe: Caracal.dll,
    // the self-contained .NET runtime and WPF's native libraries.
    const std::wstring app_dir = dir + L"\\app";

    // main() limits the default DLL search to the application directory, the
    // directories added with AddDllDirectory and System32. A library in the
    // app\ folder that loads a sibling by bare name goes through that default
    // search, and the application directory is no longer where its siblings
    // are. Adding app\ before the runtime starts gives those loads the
    // directory they had when the publish sat beside Caracal.exe.
    if (!AddDllDirectory(app_dir.c_str())) {
      const auto err = GetLastError();
      BOOST_LOG(warning) << "Caracal UI: could not add "sv << narrow(app_dir.c_str())
                         << " to the DLL search path (error "sv << err << "); loading the runtime anyway"sv;
    }

    // A bare "hostfxr.dll" would not be found here. The absolute path plus
    // DLL_LOAD_DIR is what lets hostfxr find hostpolicy.dll and coreclr.dll
    // sitting beside it.
    const std::wstring fxr_path = app_dir + L"\\hostfxr.dll";
    HMODULE fxr = LoadLibraryExW(fxr_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (!fxr) {
      // Captured before anything else runs: narrow() calls into Win32 and would
      // reset the error, which is how this line first reported a failure as "0".
      const auto err = GetLastError();
      BOOST_LOG(error) << "Caracal UI: cannot load "sv << narrow(fxr_path.c_str())
                       << " (error "sv << err << "). The .NET runtime that ships with Caracal is missing or damaged; "
                                               "reinstall Caracal. The host will keep streaming without a settings window."sv;
      return false;
    }

    auto set_error_writer = (hostfxr_set_error_writer_fn) (void *) GetProcAddress(fxr, "hostfxr_set_error_writer");
    auto init_cmdline = (hostfxr_initialize_for_dotnet_command_line_fn) (void *) GetProcAddress(fxr, "hostfxr_initialize_for_dotnet_command_line");
    auto get_delegate = (hostfxr_get_runtime_delegate_fn) (void *) GetProcAddress(fxr, "hostfxr_get_runtime_delegate");
    g_hostfxr_close = (hostfxr_close_fn) (void *) GetProcAddress(fxr, "hostfxr_close");
    if (!init_cmdline || !get_delegate || !g_hostfxr_close) {
      BOOST_LOG(error) << "Caracal UI: hostfxr.dll is missing an expected export; the runtime in app\\ is not the one it shipped with"sv;
      return false;
    }
    if (set_error_writer) {
      set_error_writer(hostfxr_error);
    }

    const std::wstring asm_path = app_dir + L"\\Caracal.dll";
    const char_t *args[] = {asm_path.c_str()};

    hostfxr_initialize_parameters params {};
    params.size = sizeof(params);
    params.host_path = host_path.c_str();
    params.dotnet_root = app_dir.c_str();

    // The command-line entry point, not initialize_for_runtime_config. The
    // publish is self-contained, and the component API refuses a runtimeconfig
    // carrying includedFrameworks with 0x80008093.
    int32_t rc = init_cmdline(1, args, &params, &g_ctx);
    // 0 Success, 1 Success_HostAlreadyInitialized, 2 Success_DifferentRuntimeProperties.
    if (rc > 2 || g_ctx == nullptr) {
      BOOST_LOG(error) << std::format(
        "Caracal UI: the .NET runtime would not start ({:#010x}). The host will keep streaming without a settings window."sv,
        static_cast<uint32_t>(rc)
      );
      return false;
    }

    void *lafp = nullptr;
    rc = get_delegate(g_ctx, hdt_load_assembly_and_get_function_pointer, &lafp);
    if (rc != 0 || !lafp) {
      BOOST_LOG(error) << std::format("Caracal UI: could not obtain the assembly loader from the runtime ({:#010x})"sv, static_cast<uint32_t>(rc));
      g_hostfxr_close(g_ctx);
      g_ctx = nullptr;
      return false;
    }

    auto load = (load_assembly_and_get_function_pointer_fn) lafp;
    rc = load(asm_path.c_str(), L"Caracal.App.HostEntry, Caracal", L"Run", UNMANAGEDCALLERSONLY_METHOD, nullptr, (void **) &g_managed_run);
    if (rc != 0 || !g_managed_run) {
      BOOST_LOG(error) << std::format(
        "Caracal UI: Caracal.dll has no usable entry point ({:#010x}). The host will keep streaming without a settings window."sv,
        static_cast<uint32_t>(rc)
      );
      g_hostfxr_close(g_ctx);
      g_ctx = nullptr;
      return false;
    }

    g_shutdown_handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread_exited = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_shell_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_ui_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_shutdown_handle || !g_thread_exited || !g_shell_ready || !g_ui_ready) {
      BOOST_LOG(error) << "Caracal UI: CreateEvent failed: "sv << GetLastError();
      return false;
    }

    g_running.store(true, std::memory_order_release);
    try {
      // A raw thread plus an event, not std::jthread: jthread's destructor joins
      // with no timeout, so a wedged dispatcher would hang process exit inside a
      // destructor with nothing logged.
      g_ui_thread = std::thread(ui_thread_body);
    } catch (const std::exception &e) {
      BOOST_LOG(error) << "Caracal UI: could not create the UI thread: "sv << e.what();
      g_running.store(false, std::memory_order_release);
      return false;
    }

    // Started separately, and its failure is not the UI's failure. Returning
    // false here would have the caller start the C++ tray beside a managed one
    // that is coming up perfectly well, which is the one thing this whole
    // arrangement is supposed to make impossible.
    try {
      g_watchdog_thread = std::thread(watchdog_body);
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "Caracal UI: could not create the watchdog thread: "sv << e.what()
                         << ". A settings window that never opens will not be noticed."sv;
    }

    create_show_ui_event();
    return true;
  }

  void notify_ui_ready() {
    if (g_ui_ready) {
      SetEvent(g_ui_ready);
    }
  }

  void stop() {
    if (!g_shutdown_handle) {
      return;
    }

    SetEvent(g_shutdown_handle);
    if (g_show_ui_thread.joinable()) {
      g_show_ui_thread.join();
    }
    if (g_watchdog_thread.joinable()) {
      g_watchdog_thread.join();
    }

    if (g_running.load(std::memory_order_acquire)) {
      BOOST_LOG(info) << "Caracal UI: asking the window to close"sv;
      caracal_bridge::raise_event(R"({"event":"shutdown"})");

      // Three seconds, then leave it. Not time-boxing this costs a stall on
      // every shutdown, logoff, reboot and fast user switch, and the service
      // kills the process at twenty seconds anyway, which would also lose the
      // NVIDIA profile restore that runs after this.
      if (WaitForSingleObject(g_thread_exited, 3000) != WAIT_OBJECT_0) {
        BOOST_LOG(warning) << "Caracal UI did not stop in time; exiting anyway"sv;
      }
    }

    if (g_ui_thread.joinable()) {
      g_ui_thread.detach();
    }

    // Detaching a UI thread is only safe if it can no longer reach into the
    // host. It is not just the dispatcher: every settings read runs on a .NET
    // thread pool thread, and those outlive App.Run. Shut the bridge and wait
    // for whatever is inside to come back out, because after this function
    // returns main unwinds and the C runtime starts destroying the globals
    // those calls read.
    //
    // Three seconds, matching the window above and leaving the shutdown well
    // inside the ten the interrupt handler allows before it forces the issue.
    if (!caracal_bridge::close(3000)) {
      // Returning now would hand a live caller to static destruction, which is
      // an access violation in the streaming host and a crash dialog on the
      // user's desktop. Ending the process here loses the NVIDIA profile
      // restore that runs after this; a crash loses it too, and adds the
      // dialog. The exit code is preserved, so a service-hosted host still
      // stops rather than respawning.
      BOOST_LOG(fatal) << "Caracal UI: a settings request is wedged inside the host; ending the process now"sv;
      logging::log_flush();
      TerminateProcess(GetCurrentProcess(), static_cast<UINT>(lifetime::desired_exit_code.load()));
    }

    // The hostfxr context is deliberately not closed. The UI thread may still be
    // inside managed code, and a clean CLR teardown at process exit buys nothing.
    if (g_show_ui_event) {
      CloseHandle(g_show_ui_event);
      g_show_ui_event = nullptr;
    }
  }

}  // namespace caracal_ui
