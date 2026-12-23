/**
 * @file src/main.cpp
 * @brief Definitions for the main entry point for Sunshine.
 */
// standard includes
#include <codecvt>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

// lib includes
#include <boost/log/core.hpp>

#ifdef __APPLE__
  #include <mach-o/dyld.h>
#endif

// lib includes
#include <rs.h>

// local includes
#include "caracal_bridge.h"
#ifndef _WIN32
#endif
#include "clipboard.h"
#include "crate.h"
#include "display_device.h"
#include "entry_handler.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "main.h"
#include "nvhttp.h"
#include "stream_commands.h"
#ifdef _WIN32
  #include "platform/windows/application_identity.h"
  #include "platform/windows/caracal_ui.h"
  #include "platform/windows/caracal_ui_ipc.h"
  #include "platform/windows/clipboard_host.h"
  #include "platform/windows/color_profile_mirror.h"
  #include "platform/windows/display_helper_integration.h"
  #include "platform/windows/sdr_white_level.h"
  #include "platform/windows/service_main.h"
  #include "platform/windows/virtual_display.h"
#endif
#include "system_tray.h"
#include "upnp.h"
#include "video.h"

using namespace std::literals;

std::map<int, std::function<void()>> signal_handlers;  ///< Signal handlers.

/**
 * @brief Forward a POSIX signal to the registered Sunshine handler.
 *
 * @param sig Native signal number being handled.
 */
void on_signal_forwarder(int sig) {
  signal_handlers.at(sig)();
}

/**
 * @brief Register the handler invoked for a POSIX signal.
 *
 * @param sig Native signal number being handled.
 * @param fn Signal handler function to install.
 */
template<class FN>
void on_signal(int sig, FN &&fn) {
  signal_handlers.emplace(sig, std::forward<FN>(fn));

  std::signal(sig, on_signal_forwarder);
}

/**
 * @brief Cmd to func.
 */
std::map<std::string_view, std::function<int(const char *name, int argc, char **argv)>> cmd_to_func {
  {"help"sv, [](const char *name, int argc, char **argv) {
     return args::help(name);
   }},
  {"version"sv, [](const char *name, int argc, char **argv) {
     return args::version();
   }},
#ifdef _WIN32
  {"restore-nvprefs-undo"sv, [](const char *name, int argc, char **argv) {
     return args::restore_nvprefs_undo();
   }},
#endif
};

#ifdef _WIN32
/**
 * @brief Handle Windows session-change messages for the monitor window.
 *
 * @param hwnd Window handle receiving the Windows control event.
 * @param uMsg U msg.
 * @param wParam W param.
 * @param lParam L param.
 * @return Process or platform callback exit code.
 */
LRESULT CALLBACK SessionMonitorWindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
  switch (uMsg) {
    case WM_CLOSE:
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
    case WM_ENDSESSION:
      {
        // Terminate ourselves with a blocking exit call
        std::cout << "Received WM_ENDSESSION"sv << std::endl;
        lifetime::exit_sunshine(0, false);
        return 0;
      }
    default:
      return DefWindowProc(hwnd, uMsg, wParam, lParam);
  }
}

/**
 * @brief Handle Windows console control events for shutdown.
 *
 * @param type Protocol, message, or resource type selector.
 * @return Process or platform callback exit code.
 */
WINAPI BOOL ConsoleCtrlHandler(DWORD type) {
  if (type == CTRL_CLOSE_EVENT) {
    BOOST_LOG(info) << "Console closed handler called";
    lifetime::exit_sunshine(0, false);
  }
  return FALSE;
}
#endif

#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
constexpr bool tray_is_enabled = true;  ///< Compile-time flag indicating tray support is enabled.
#else
constexpr bool tray_is_enabled = false;
#endif

/**
 * @brief Run the main event loop until Sunshine is asked to exit.
 *
 * @param shutdown_event Shutdown event.
 */
void mainThreadLoop(const std::shared_ptr<safe::event_t<bool>> &shutdown_event) {
  bool run_loop = false;

  // Conditions that would require the main thread event loop
#ifndef _WIN32
  run_loop = tray_is_enabled;  // On Windows, tray runs in a separate thread.
#endif

  if (!run_loop) {
    BOOST_LOG(info) << "No main thread features enabled, skipping event loop"sv;
    // Wait for shutdown
    shutdown_event->view();
    return;
  }

  // Main thread event loop
  BOOST_LOG(info) << "Starting main loop"sv;
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
  while (system_tray::process_tray_events() == 0);
#endif
  BOOST_LOG(info) << "Main loop has exited"sv;
}

/**
 * @brief Run the main application or worker loop.
 *
 * @param argc The number of arguments.
 * @param argv The arguments.
 * @return Process or platform callback exit code.
 */
/**
 * @brief Clear Crate's staging directory now, and again in twelve hours.
 *
 * Reschedules itself rather than running on a fixed timer, so a host left up
 * for a month does not accumulate gigabytes of files that no session can name.
 * `crate::sweep_staging_if_idle` refuses while a stream is running, so this
 * cannot delete a transfer somebody is waiting on; the next pass gets it.
 */
static void sweep_crate_staging() {
  crate_pool.push([]() {
    crate::sweep_staging_if_idle();
  });
  // The reschedule is a timer and blocks nothing, but it belongs with the work
  // it schedules.
  crate_pool.pushDelayed([]() {
    sweep_crate_staging();
  }, 12h);
}

int main(int argc, char *argv[]) {
#ifdef __APPLE__
  // Bundle assets are referenced relative to the executable
  // (e.g. ../Resources/assets), so anchor cwd to Contents/MacOS.
  {
    char executable[2048];
    uint32_t size = sizeof(executable);
    if (_NSGetExecutablePath(executable, &size) == 0) {
      std::error_code ec;
      auto exec_dir = std::filesystem::weakly_canonical(std::filesystem::path {executable}, ec).parent_path();
      if (!ec) {
        std::filesystem::current_path(exec_dir, ec);
      }
      if (ec) {
        std::cerr << "Failed to set working directory to executable path: " << ec.message() << '\n';
      }
    }
  }
#endif

  lifetime::argv = argv;

  task_pool_util::TaskPool::task_id_t force_shutdown = nullptr;

#ifdef _WIN32
  // One product crosses three Windows sessions and process modes. Declare its
  // shared identity before those modes dispatch so Windows can group them as
  // one application instead of applying a separate heuristic to each process.
  application_identity::establish();

  // Avoid searching the PATH in case a user has configured their system insecurely
  // by placing a user-writable directory in the system-wide PATH variable.
  SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);

  setlocale(LC_ALL, "C");

  // Caracal ships one executable, so the service wrapper is an argument mode of
  // this binary rather than a second exe. Both modes dispatch here, before
  // config::parse, for two reasons: the service control manager gives us 30
  // seconds to reach StartServiceCtrlDispatcher, and config::parse does
  // unbounded work including creating directories.
  if (argc == 2 && argv[1] == "--service"sv) {
    return service_main::run_service();
  }
  if (argc == 3 && argv[1] == "--terminate"sv) {
    return service_main::run_terminate(std::strtoul(argv[2], nullptr, 10));
  }

  // The settings window, in the session the person is actually looking at.
  // Dispatched here with the other argument modes because a satellite starts no
  // host: it parses no config, opens no ports and owns no state, it just
  // attaches to the running host over a pipe and draws.
  //
  // It draws whether or not it finds one. Launching Caracal.exe is how a user
  // opens this product, so the satellite attaches to a running host if there is
  // one and shows a window explaining itself if there is not, rather than
  // exiting with a code nobody sees. It still starts no host of its own: that
  // is the service's job, in the console session, as SYSTEM, and none of those
  // three things are true here. See run_satellite in caracal_ui_ipc.cpp.
  if (argc == 2 && argv[1] == "--ui"sv) {
    // Caracal.exe is a console-subsystem binary, because the service stops the
    // host with GenerateConsoleCtrlEvent and tells console from service by
    // asking whether it has a console at all. The service launches it with
    // CREATE_NO_WINDOW so nobody ever sees that console. The logon entry that
    // starts the settings window cannot pass creation flags, so Windows
    // allocates one, and the user gets a terminal sitting behind their
    // settings window. Hide it and let it go: a UI process has no use for a
    // console, and the log is a file.
    if (HWND console = GetConsoleWindow()) {
      ShowWindow(console, SW_HIDE);
    }
    FreeConsole();
    return caracal_ui_ipc::run_satellite();
  }
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
  // Use UTF-8 conversion for the default C++ locale (used by boost::log)
  std::locale::global(std::locale(std::locale(), new std::codecvt_utf8<wchar_t>));
#pragma GCC diagnostic pop

  mail::man = std::make_shared<safe::mail_raw_t>();

  // Caracal: `--extensions` prints JSON on stdout, and Boost.Log's
  // unconfigured default sink prints there too, so config::parse's logging
  // would corrupt the output. Silence logging before parse for this one
  // subcommand; the JSON carries every outcome the log would have.
  for (auto x = 1; x < argc; ++x) {
    if (argv[x] == "--extensions"sv) {
      boost::log::core::get()->set_logging_enabled(false);
      break;
    }
  }

  // parse config file
  if (config::parse(argc, argv)) {
    return 0;
  }

  // Caracal: `--pair` talks to an already-running host, so it must run
  // before logging::init truncates the log file that host owns.
  if (config::sunshine.cmd.name == "pair"sv) {
    return args::pair(argv[0], config::sunshine.cmd.argc, config::sunshine.cmd.argv);
  }

  // Caracal: `--extensions` runs beside an already-running host for the
  // same reason, and prints JSON on stdout with logging silenced above.
  if (config::sunshine.cmd.name == "extensions"sv) {
    return args::extensions(argv[0], config::sunshine.cmd.argc, config::sunshine.cmd.argv);
  }

  auto log_deinit_guard = logging::init(config::sunshine.min_log_level, config::sunshine.log_file);
  if (!log_deinit_guard) {
    BOOST_LOG(error) << "Logging failed to initialize"sv;
  }

  // logging can begin at this point
  // if anything is logged prior to this point, it will appear in stdout, but not in the log viewer in the UI
  // the version should be printed to the log before anything else
  constexpr std::string_view version_commit {PROJECT_VERSION_COMMIT};
  BOOST_LOG(info) << PROJECT_NAME << " version: " << PROJECT_VERSION << (version_commit.empty() ? "" : " commit: ") << version_commit;

  // Log publisher metadata
  log_publisher_data();

  // Log modified_config_settings
  config::log_config_settings(config::modified_config_settings, false);
  config::modified_config_settings.clear();

  if (!config::sunshine.cmd.name.empty()) {
    auto fn = cmd_to_func.find(config::sunshine.cmd.name);
    if (fn == std::end(cmd_to_func)) {
      BOOST_LOG(fatal) << "Unknown command: "sv << config::sunshine.cmd.name;

      BOOST_LOG(info) << "Possible commands:"sv;
      for (auto &[key, _] : cmd_to_func) {
        BOOST_LOG(info) << '\t' << key;
      }

      return 7;
    }

    return fn->second(argv[0], config::sunshine.cmd.argc, config::sunshine.cmd.argv);
  }

  // Upstream started an in-process libdisplaydevice session here, which recovered
  // display state after a crash and reverted it on shutdown. The display helper owns
  // that now, including the crash recovery: it runs out of process, survives this one
  // dying, and restores from its own snapshot on the next start. Two owners of the
  // same displays is what left virtual displays behind.

#ifdef _WIN32
  // Modify relevant NVIDIA control panel settings if the system has corresponding gpu
  if (nvprefs_instance.load()) {
    // Restore global settings to the undo file left by improper termination of Caracal.exe
    nvprefs_instance.restore_from_and_delete_undo_file_if_exists();
    // Modify application settings for Caracal.exe
    nvprefs_instance.modify_application_profile();
    // Modify global settings, undo file is produced in the process to restore after improper termination
    nvprefs_instance.modify_global_profile();
    // Unload dynamic library to survive driver re-installation
    nvprefs_instance.unload();
  }

  // A pin that outlived its process: kill -9, a debug trap, a bugcheck, a
  // power cut. Same reasoning as the nvprefs undo file directly above, and
  // deliberately before any display work so the user's own slider position is
  // what a fresh session reads as "previous".
  platf::sdr_white::restore_from_and_delete_undo_if_exists();

  // Same contract for a color-profile association that outlived its process.
  // When the display is not addressable yet (a virtual display before its
  // first session), the record is kept and the next apply adopts it instead
  // of capturing our own leftover as "previous".
  platf::color_mirror::restore_from_and_delete_undo_if_exists();

  // Wait as long as possible to terminate Caracal.exe during logoff/shutdown
  SetProcessShutdownParameters(0x100, SHUTDOWN_NORETRY);

  // We must create a hidden window to receive shutdown notifications since we load gdi32.dll
  std::promise<HWND> session_monitor_hwnd_promise;
  auto session_monitor_hwnd_future = session_monitor_hwnd_promise.get_future();
  std::promise<void> session_monitor_join_thread_promise;
  auto session_monitor_join_thread_future = session_monitor_join_thread_promise.get_future();

  std::jthread session_monitor_thread([&]() {
    platf::set_thread_name("session_monitor");
    session_monitor_join_thread_promise.set_value_at_thread_exit();

    WNDCLASSA wnd_class {};
    wnd_class.lpszClassName = "CaracalSessionMonitorClass";
    wnd_class.lpfnWndProc = SessionMonitorWindowProc;
    if (!RegisterClassA(&wnd_class)) {
      session_monitor_hwnd_promise.set_value(nullptr);
      BOOST_LOG(error) << "Failed to register session monitor window class"sv << std::endl;
      return;
    }

    auto wnd = CreateWindowExA(
      0,
      wnd_class.lpszClassName,
      "Caracal Session Monitor Window",
      0,
      CW_USEDEFAULT,
      CW_USEDEFAULT,
      CW_USEDEFAULT,
      CW_USEDEFAULT,
      nullptr,
      nullptr,
      nullptr,
      nullptr
    );

    session_monitor_hwnd_promise.set_value(wnd);

    if (!wnd) {
      BOOST_LOG(error) << "Failed to create session monitor window"sv << std::endl;
      return;
    }

    ShowWindow(wnd, SW_HIDE);

    // Universal Clipboard runs on this pump. Attaching also installs the
    // broker's platform handlers, so a stream starting anywhere in the process
    // begins clipboard observation here.
    // The clipboard is no longer owned here. This process runs as SYSTEM and
    // cannot marshal Explorer's OLE data object, so a copied file is invisible
    // to it; the `--ui` satellite owns the clipboard as the logged-in user.
    // See src/platform/windows/clipboard.h.

    // Run the message loop for our window
    MSG msg {};
    while (GetMessage(&msg, nullptr, 0, 0) > 0) {
      TranslateMessage(&msg);
      DispatchMessage(&msg);
    }


  });

  auto session_monitor_join_thread_guard = util::fail_guard([&]() {
    if (session_monitor_hwnd_future.wait_for(1s) == std::future_status::ready) {
      if (HWND session_monitor_hwnd = session_monitor_hwnd_future.get()) {
        PostMessage(session_monitor_hwnd, WM_CLOSE, 0, 0);
      }

      if (session_monitor_join_thread_future.wait_for(1s) == std::future_status::ready) {
        session_monitor_thread.join();
        return;
      } else {
        BOOST_LOG(warning) << "session_monitor_join_thread_future reached timeout";
      }
    } else {
      BOOST_LOG(warning) << "session_monitor_hwnd_future reached timeout";
    }

    session_monitor_thread.detach();
  });

#endif

  // Stamped before anything slow runs, so the UI's uptime readout is the
  // host's uptime and not the UI's.
  caracal_bridge::mark_start();

  task_pool.start(1);
  // Crate's own, because the pool above has one thread and the input message
  // pump is a task on it. See globals.h: a twenty-second pull poll there froze
  // input outright.
  crate_pool.start(6);

  // Create signal handler after logging has been initialized
  auto shutdown_event = mail::man->event<bool>(mail::shutdown);
  on_signal(SIGINT, [&force_shutdown, shutdown_event]() {
    BOOST_LOG(info) << "Interrupt handler called"sv;

    auto task = []() {
      BOOST_LOG(fatal) << "10 seconds passed, yet Caracal is still running: Forcing shutdown"sv;
      logging::log_flush();
      lifetime::debug_trap();
    };
    force_shutdown = task_pool.pushDelayed(task, 10s).task_id;

    // Break out of the main loop
    shutdown_event->raise(true);

    if (tray_is_enabled) {
      system_tray::end_tray();
    }
  });

  on_signal(SIGTERM, [&force_shutdown, shutdown_event]() {
    BOOST_LOG(info) << "Terminate handler called"sv;

    auto task = []() {
      BOOST_LOG(fatal) << "10 seconds passed, yet Caracal is still running: Forcing shutdown"sv;
      logging::log_flush();
      lifetime::debug_trap();
    };
    force_shutdown = task_pool.pushDelayed(task, 10s).task_id;

    // Break out of the main loop
    shutdown_event->raise(true);

    if (tray_is_enabled) {
      system_tray::end_tray();
    }
  });

#ifdef _WIN32
  // Terminate gracefully on Windows when console window is closed
  SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

  // Windows opens HKEY_CURRENT_USER once per process, as whichever account
  // touches it first, and keeps that handle. Running as SYSTEM, that's
  // SYSTEM's hive, so a thread impersonating the signed-in user still read
  // and wrote SYSTEM's per-user settings through it: mscms's per-user display
  // color lists among them. With the cache off, each use follows the calling
  // thread's token, and threads that don't impersonate see what they saw.
  RegDisablePredefinedCache();
#endif

  stream_commands::refresh();

  // If any of the following fail, we log an error and continue event though sunshine will not function correctly.
  // This allows access to the UI to fix configuration problems or view the logs.

  auto platf_deinit_guard = platf::init();
  if (!platf_deinit_guard) {
    BOOST_LOG(error) << "Platform failed to initialize"sv;
  }

  auto stream_commands_deinit_guard = stream_commands::init();
  if (!stream_commands_deinit_guard) {
    BOOST_LOG(error) << "Stream commands failed to initialize"sv;
  }

#ifdef _WIN32
  // Open the virtual display driver before anything asks for a display.
  //
  // This connects to the installed driver, primes its registry defaults and
  // starts the watchdog ping thread. Without it the driver sits installed and
  // started but with nothing attached to it, so every later attempt to create a
  // display has no device to create one on, display enumeration comes back
  // empty, and the helper's SDC_VALIDATE fails against a topology of zero
  // devices. Vibeshine gates this on there being no physical monitor and
  // re-initializes lazily on the launch path if the status is not OK; Caracal
  // has no lazy retry, so it opens the driver once here instead.
  VDISPLAY::initVDisplayDriver();
  if (VDISPLAY::vDisplayDriverStatus != VDISPLAY::DRIVER_STATUS::OK) {
    BOOST_LOG(warning) << "Virtual display driver did not initialize (status="sv
                       << static_cast<int>(VDISPLAY::vDisplayDriverStatus)
                       << "). Virtual displays will be unavailable."sv;
  }

  // The display helper restores the pre-stream displays 150 s after the host
  // stops pinging it, so the pings run for the host's whole life.
  display_helper_integration::start_heartbeat();
#endif

  reed_solomon_init();
  auto input_deinit_guard = input::init();

  if (input::probe_gamepads()) {
    BOOST_LOG(warning) << "No gamepad input is available"sv;
  }

  // Caracal's visible presence on this machine is always available when this
  // build includes tray support.
  //
  // On Windows that presence is the settings window loaded from Caracal.dll,
  // and it does NOT run on a thread this process owns. It cannot: a service
  // spawns this host into the console session because that is the only desktop
  // capture can read, and Windows session isolation means a window created here
  // is invisible to anyone connected over RDP, which is where the person
  // configuring the host usually is.
  //
  // So the host serves its bridge over a named pipe and starts `--ui` in
  // whichever sessions have a user in them. Same binary, same managed
  // assembly, same function table; only the transport differs. The C++ tray
  // stays as the fallback for a host that cannot serve the pipe at all,
  // because the alternative is no icon, no window and no way to quit but Task
  // Manager.
  //
  // This runs before the encoder probe, and that ordering is the whole point.
  // The probe takes seconds -- it builds and tears down an encoder for every
  // codec and colour depth the GPU offers. The satellite is already up and
  // polling for the pipe during all of it, so serving the bridge afterwards
  // meant the settings window spent its first five seconds truthfully
  // reporting that no host was listening. Nothing here depends on the probe,
  // on http::init, or on mDNS, so the bridge can open as soon as config and
  // state are loaded and the window can attach immediately.
  if (tray_is_enabled) {
#ifdef _WIN32
    // One icon, and it belongs to the settings window. There is no C++ tray to
    // fall back to any more: two icons meant two Quit commands and two Restart
    // commands for one product, and the second one outlived whatever justified
    // it. If the bridge cannot be served the host still streams and still logs
    // why; it does not grow a second face in the notification area.
    if (!caracal_ui_ipc::start_server()) {
      BOOST_LOG(error) << "Caracal UI IPC: could not serve the bridge. The host is streaming without a settings window; stop it with `sc stop CaracalService`."sv;
    }

    // The clipboard is owned by the satellite, which runs as the logged-in
    // user. This installs the broker's handlers so a stream asks that process
    // to observe, and a client's paste asks it to write.
    platf::clipboard_host::install();

    // Where Crate stages, established now rather than when the first stream
    // starts.
    //
    // This used to be set in stream.cpp as a session began, which made the
    // startup sweep below a no-op that *looked* implemented: with no root set,
    // `staging_root()` falls back to `%TEMP%\\caracal-crate`, so the sweep
    // cleared a directory nothing had ever written to while the real
    // `config\\crate` sat untouched. Crash leftovers survived until the next
    // stream rather than the next service start, and the only reason the disk
    // looked clean was that a stream had run since.
    //
    // The root is derived from the executable's own location and depends on
    // nothing that is parsed later, so there is no reason for it to wait.
    crate::set_staging_root(platf::appdata().string());
    // Rich copies' bytes, beside Crate's but not part of it: images and styled
    // text travel whether or not Crate is on. Cleared here for the same reason
    // Crate's staging is, and at every session start and stop.
    clipboard::set_blob_root(clipboard::utf8_from_path(platf::appdata()));

    // Staged transfer files are cleared when a session ends, which covers
    // every orderly exit and none of the others. Whatever a crash, a kill or a
    // power cut left behind is dead weight - a transfer id only means anything
    // inside the session that issued it - so it goes now, and again on a timer
    // for a host that is left running for weeks.
    sweep_crate_staging();
#else
    BOOST_LOG(info) << "Starting system tray"sv;
    system_tray::init_tray();
#endif
  }

  if (video::probe_encoders()) {
    BOOST_LOG(error) << "Video failed to find working encoder"sv;
  }

  if (http::init()) {
    BOOST_LOG(fatal) << "HTTP interface failed to initialize"sv;

#ifdef _WIN32
    BOOST_LOG(fatal) << "To relaunch Caracal successfully, use the shortcut in the Start Menu. Do not run Caracal.exe manually."sv;
    std::this_thread::sleep_for(10s);
#endif

    return -1;
  }

  std::unique_ptr<platf::deinit_t> mDNS;
  auto sync_mDNS = std::async(std::launch::async, [&mDNS]() {
    mDNS = platf::publish::start();
  });

  std::unique_ptr<platf::deinit_t> upnp_unmap;
  auto sync_upnp = std::async(std::launch::async, [&upnp_unmap]() {
    upnp_unmap = upnp::start();
  });

  // FIXME: Temporary workaround: Simple-Web_server needs to be updated or replaced
  if (shutdown_event->peek()) {
    return lifetime::desired_exit_code;
  }

  std::jthread httpThread {nvhttp::start};
  std::jthread rtspThread {rtsp_stream::start};

  mainThreadLoop(shutdown_event);

#ifdef _WIN32
  // Before the http and rtsp threads are joined. This unregisters the bridge's
  // event sink before anything it might touch is torn down.
  caracal_ui_ipc::stop_server();
  caracal_ui::stop();
  display_helper_integration::stop_heartbeat();
#endif

  httpThread.join();
#ifndef _WIN32
  configThread.join();
#endif
  rtspThread.join();

  task_pool.stop();
  task_pool.join();

  // Crate's pool after the rtsp thread, so any session teardown has already
  // called `crate::stop_session` — that is what releases a pull poll waiting on
  // its condition variable. Joining before it would mean waiting out the poll's
  // own twenty-second ceiling on the way to the desktop.
  crate::stop_session();
  crate_pool.stop();
  crate_pool.join();

#ifdef _WIN32
  // Restore global NVIDIA control panel settings
  if (nvprefs_instance.owning_undo_file() && nvprefs_instance.load()) {
    nvprefs_instance.restore_global_profile();
    nvprefs_instance.unload();
  }

  // Belt to session::join's braces: an exit that never joined a session, or
  // joined it after the restore path had already been passed.
  if (platf::sdr_white::owning_undo()) {
    platf::sdr_white::restore_and_clear_undo();
  }
  if (platf::color_mirror::owning_undo()) {
    platf::color_mirror::restore_and_clear_undo();
  }
#endif

  return lifetime::desired_exit_code;
}
