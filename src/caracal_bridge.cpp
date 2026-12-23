/**
 * @file src/caracal_bridge.cpp
 * @brief The host side of the in-process UI bridge.
 */
// standard includes
#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <string>
#include <thread>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "caracal_bridge.h"
#ifdef _WIN32
  #include "platform/windows/clipboard_host.h"
#endif
#include "config.h"
#include "entry_handler.h"
#include "extensions.h"
#include "globals.h"
#include "host_config.h"
#include "logging.h"
#include "nvhttp.h"
#include "platform/common.h"

#ifdef _WIN32
  // platform includes
  // clang-format off
  #include <windows.h>
  // clang-format on

  // local includes
  #include "platform/windows/caracal_ui.h"
#endif

using namespace std::literals;

namespace caracal_bridge {

  namespace {
    std::atomic<caracal_event_sink_fn> g_sink {nullptr};
    std::atomic<void *> g_sink_ctx {nullptr};
    std::atomic<bool> g_stream_active {false};
    std::atomic<bool> g_show_ui_pending {false};
    std::atomic<int64_t> g_start_epoch {0};
    std::atomic<bool> g_install_running {false};

    /// Set by close(). Past this point every entry point below refuses, so a UI
    /// thread the host gave up waiting for cannot reach host state that main is
    /// about to destroy.
    std::atomic<bool> g_closed {false};
    /// How many bridge functions are inside the host right now. close() waits
    /// for this to reach zero before letting teardown proceed.
    std::atomic<int> g_in_flight {0};

    /**
     * @brief Holds the door open for one bridge call, or reports it shut.
     *
     * Count first, then re-read the latch. close() writes the latch and then
     * reads the count, so between the two of them one is guaranteed to see the
     * other: either this call backs out, or close() sees it and waits. Both
     * sides are sequentially consistent for exactly that reason; this runs at
     * most a few times a second and the ordering is worth more than the cycles.
     */
    class call_guard {
    public:
      call_guard() noexcept {
        if (g_closed.load()) {
          return;
        }
        g_in_flight.fetch_add(1);
        if (g_closed.load()) {
          g_in_flight.fetch_sub(1);
          return;
        }
        m_entered = true;
      }

      ~call_guard() noexcept {
        if (m_entered) {
          g_in_flight.fetch_sub(1);
        }
      }

      call_guard(const call_guard &) = delete;
      call_guard &operator=(const call_guard &) = delete;

      /// @return true when the call may run.
      explicit operator bool() const noexcept {
        return m_entered;
      }

    private:
      bool m_entered {false};
    };

    /**
     * @brief Run something on a thread of the host's own, and return at once.
     *
     * Everything the UI asks for arrives on the WPF dispatcher thread, and two
     * of those requests must not run there. Quit and Restart both end in the
     * SIGINT handler, which std::raise runs on whichever thread called it: that
     * handler reverts the display topology, which is an IPC round trip to the
     * display helper, and it is the last thing the dispatcher should be doing
     * when the host is about to ask it to close its window. Installing an
     * extension runs a driver installer, which blocks for tens of seconds.
     *
     * Detached rather than joined. Nothing waits for these, which is the point:
     * a shutdown that waits on the thread performing the shutdown is a deadlock,
     * and a shutdown that waits on a driver installer is a twenty-second stall
     * ending in TerminateProcess.
     */
    template<typename Fn>
    bool run_detached(const char *what, Fn &&fn) noexcept {
      try {
        std::thread(std::forward<Fn>(fn)).detach();
        return true;
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Could not start "sv << what << ": "sv << e.what();
      } catch (...) {
        BOOST_LOG(error) << "Could not start "sv << what;
      }
      return false;
    }

    /**
     * @brief Copies a std::string onto the heap for the managed side to read
     *        and hand back to string_free. Never returns null for a successful
     *        allocation; returns null only when the allocation itself failed,
     *        which the managed wrapper reads as an empty string.
     */
    const char *dup_utf8(const std::string &s) noexcept {
      auto *buf = new (std::nothrow) char[s.size() + 1];
      if (!buf) {
        return nullptr;
      }
      std::memcpy(buf, s.c_str(), s.size() + 1);
      return buf;
    }

    /**
     * @brief The answer a bridge function gives when its body threw. The UI
     *        renders the message rather than the process dying on an exception
     *        crossing into a managed frame, and the log says which call it was.
     */
    const char *err_json(const char *call, const char *what) noexcept {
      try {
        BOOST_LOG(warning) << "Caracal UI call "sv << call << " failed: "sv << (what ? what : "unknown");
        nlohmann::json j;
        j["error"] = what ? what : "unknown";
        return dup_utf8(j.dump());
      } catch (...) {
        return nullptr;
      }
    }

    /**
     * @brief The answer every function gives once the bridge is shut. The UI
     *        renders it like any other host-side failure, which is what it is:
     *        the host is on its way out and stopped answering.
     */
    const char *closed_json() noexcept {
      return dup_utf8(R"({"error":"Caracal is shutting down."})");
    }

    /// Never guarded. The managed side must be able to hand back memory this
    /// table allocated at any point, and delete[] touches nothing but the heap.
    void api_string_free(const char *s) noexcept {
      delete[] s;
    }

    void api_log_write(int32_t level, const char *utf8) noexcept {
      const call_guard guard;
      if (!guard || !utf8) {
        return;
      }
      try {
        // Mirrors boost::log's severity ordinals; anything out of range is info.
        switch (level) {
          case 0:
            BOOST_LOG(verbose) << "UI: "sv << utf8;
            break;
          case 1:
            BOOST_LOG(debug) << "UI: "sv << utf8;
            break;
          case 3:
            BOOST_LOG(warning) << "UI: "sv << utf8;
            break;
          case 4:
            BOOST_LOG(error) << "UI: "sv << utf8;
            break;
          case 5:
            BOOST_LOG(fatal) << "UI: "sv << utf8;
            break;
          default:
            BOOST_LOG(info) << "UI: "sv << utf8;
            break;
        }
      } catch (...) {
      }
    }

#ifdef _WIN32
    /**
     * @brief Whether this process holds the LocalSystem token, which is what a
     *        service-hosted host runs as. The UI uses it to decide where its own
     *        state file belongs, since SYSTEM's %LOCALAPPDATA% is not the user's.
     */
    bool running_as_system() noexcept {
      HANDLE token = nullptr;
      if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
      }
      DWORD needed = 0;
      GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
      bool result = false;
      if (needed) {
        auto *buf = new (std::nothrow) unsigned char[needed];
        if (buf) {
          if (GetTokenInformation(token, TokenUser, buf, needed, &needed)) {
            SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
            PSID system_sid = nullptr;
            if (AllocateAndInitializeSid(&nt, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0, &system_sid)) {
              result = EqualSid(reinterpret_cast<TOKEN_USER *>(buf)->User.Sid, system_sid);
              FreeSid(system_sid);
            }
          }
          delete[] buf;
        }
      }
      CloseHandle(token);
      return result;
    }
#endif

    const char *api_host_status() noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        nlohmann::json j;
        j["version"] = PROJECT_VERSION;
        j["config_path"] = config::sunshine.config_file;
        j["stream_active"] = g_stream_active.load(std::memory_order_relaxed);

        const auto started = g_start_epoch.load(std::memory_order_relaxed);
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch()
        )
                           .count();
        j["uptime_seconds"] = started ? (now - started) : 0;

#ifdef _WIN32
        DWORD session = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        j["session_id"] = static_cast<int>(session);
        j["running_as_system"] = running_as_system();
        // The console-versus-service test the whole shutdown contract turns on.
        j["has_console"] = GetConsoleWindow() != nullptr;
#else
        j["session_id"] = 0;
        j["running_as_system"] = false;
        j["has_console"] = true;
#endif
        return dup_utf8(j.dump());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    void api_request_exit() noexcept {
      const call_guard guard;
      if (!guard) {
        return;
      }
      BOOST_LOG(info) << "Quit requested from the Caracal UI"sv;

      int code = 0;
#ifdef _WIN32
      // Without a console we are service-hosted, and only this exit code tells
      // the service to stop rather than respawn the host. It is the single
      // thing that makes Quit mean quit.
      if (GetConsoleWindow() == nullptr) {
        code = ERROR_SHUTDOWN_IN_PROGRESS;
      }
#endif
      run_detached("the shutdown", [code]() {
        lifetime::exit_sunshine(code, true);
      });
    }

    void api_request_restart() noexcept {
      const call_guard guard;
      if (!guard) {
        return;
      }
      BOOST_LOG(info) << "Restart requested from the Caracal UI"sv;
      run_detached("the restart", []() {
        platf::restart();
      });
    }

    void api_ui_ready() noexcept {
      const call_guard guard;
      if (!guard) {
        return;
      }
      try {
        BOOST_LOG(info) << "Caracal UI reported ready"sv;
#ifdef _WIN32
        // Stops the watchdog handing this host's tray to the C++ fallback.
        caracal_ui::notify_ui_ready();
#endif
        // A shortcut click can land before the UI has a sink. The request is
        // latched rather than dropped, and drained here.
        if (g_show_ui_pending.exchange(false, std::memory_order_acq_rel)) {
          raise_event(R"({"event":"show_ui"})");
        }
      } catch (...) {
      }
    }

    /// Never guarded either: two atomic stores, no host state, and the managed
    /// side unregisters through it while everything else is already refusing.
    void api_set_event_sink(caracal_event_sink_fn sink, void *ctx) noexcept {
      if (sink && g_closed.load()) {
        return;  // Nothing will be raised at it; do not hand the host a dead pointer.
      }
      g_sink_ctx.store(ctx, std::memory_order_release);
      g_sink.store(sink, std::memory_order_release);
    }

    const char *api_config_get() noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        return dup_utf8(host_config::get().dump());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    const char *api_config_post(const char *json_utf8) noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        const auto body = nlohmann::json::parse(json_utf8 ? json_utf8 : "");
        if (!body.is_object() || !body.contains("config_version") || !body.at("config_version").is_string() || !body.contains("settings") || !body.at("settings").is_object()) {
          nlohmann::json reply;
          reply["status_code"] = 400;
          reply["body"] = nlohmann::json {{"status", false}, {"error", "Body must be an object with a string 'config_version' and an object 'settings'"}};
          return dup_utf8(reply.dump());
        }

        const auto result = host_config::apply(
          body.at("config_version").get<std::string>(),
          body.at("settings"),
          true);
        nlohmann::json reply;
        reply["status_code"] = result.status;
        reply["body"] = result.body;
        return dup_utf8(reply.dump());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    const char *api_extensions_list() noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        return dup_utf8(extensions::list_json().dump());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    void api_extensions_install(const char *id_utf8) noexcept {
      const call_guard guard;
      if (!guard) {
        return;
      }
      std::string id;
      try {
        // Copied out now: the caller's buffer is only valid for this call.
        id = id_utf8 ? id_utf8 : "";
      } catch (...) {
        return;
      }

      // One at a time. These run driver installers, and two of them at once is
      // not something the user asked for by clicking twice.
      bool idle = false;
      if (!g_install_running.compare_exchange_strong(idle, true, std::memory_order_acq_rel)) {
        try {
          raise_event(nlohmann::json {
            {"event", "extension_install"},
            {"id", id},
            {"result", nlohmann::json {{"status", false}, {"outcome", "failed"}, {"error", "Another install is already running. Wait for it to finish."}}}
          }
                        .dump());
        } catch (...) {
        }
        return;
      }

      // Not task_pool. That pool has one worker, and it also carries controller
      // feedback while a stream is running and the input reset when one ends;
      // parking it behind a driver installer for tens of seconds kills rumble
      // mid-game and can leave a key held down after a disconnect. It is also
      // joined during shutdown, so an install in flight would hold the process
      // past the service's twenty-second kill and lose the NVIDIA profile
      // restore that runs after it.
      // The work outlives this function, so the door has to be held for the
      // thread's life rather than this call's. Without it close() reads zero in
      // flight while the installer is still inside extensions::install, reports
      // the host quiet, and main unwinds into static destruction underneath a
      // live caller. Counting it means a Quit mid-install waits, then ends the
      // process deliberately with the right exit code instead of faulting.
      auto thread_guard = std::make_shared<call_guard>();
      if (!*thread_guard) {
        g_install_running.store(false, std::memory_order_release);
        return;
      }

      // Nothing may escape this lambda. It runs on a detached thread with no
      // handler above it, so an exception leaving here is std::terminate, and
      // the flag above would never be cleared either.
      const bool started = run_detached("an extension install", [id, thread_guard]() noexcept {
        try {
          nlohmann::json event;
          event["event"] = "extension_install";
          event["id"] = id;
          try {
            event["result"] = extensions::to_json(extensions::install(id));
          } catch (const std::exception &e) {
            BOOST_LOG(warning) << "Installing extension "sv << id << " failed: "sv << e.what();
            event["result"] = nlohmann::json {{"status", false}, {"outcome", "failed"}, {"error", e.what()}};
          } catch (...) {
            BOOST_LOG(warning) << "Installing extension "sv << id << " failed with an unknown exception"sv;
            event["result"] = nlohmann::json {{"status", false}, {"outcome", "failed"}, {"error", "unknown"}};
          }
          g_install_running.store(false, std::memory_order_release);
          raise_event(event.dump());
        } catch (...) {
          g_install_running.store(false, std::memory_order_release);
        }
      });

      if (!started) {
        // Nothing will clear the flag, so clear it here or the button stays
        // dead for the life of the process.
        g_install_running.store(false, std::memory_order_release);
        try {
          raise_event(nlohmann::json {
            {"event", "extension_install"},
            {"id", id},
            {"result", nlohmann::json {{"status", false}, {"outcome", "failed"}, {"error", "Caracal could not start the installer. Restart Caracal and try again."}}}
          }
                        .dump());
        } catch (...) {
        }
      }
    }

    const char *api_ui_state_dir() noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        return dup_utf8(platf::appdata().string());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    const char *api_pairing_state() noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        return dup_utf8(nvhttp::pairing_state().dump());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    const char *api_pairing_submit_pin(const char *json_utf8) noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        const auto body = nlohmann::json::parse(json_utf8 ? json_utf8 : "");
        if (!body.is_object() || !body.contains("pin") || !body.at("pin").is_string()) {
          nlohmann::json reply;
          reply["status_code"] = 400;
          reply["body"] = nlohmann::json {{"status", false}, {"state", "rejected"}, {"error", "Body must carry a string 'pin'"}};
          return dup_utf8(reply.dump());
        }

        auto name = body.value("name", std::string {});
        if (name.empty()) {
          name = "Moonlight client";
        }

        const auto result = nvhttp::accept_pin(body.at("pin").get<std::string>(), name);
        nlohmann::json reply;
        reply["status_code"] = result.status;
        reply["body"] = result.body;
        return dup_utf8(reply.dump());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    /**
     * @brief One message up from the satellite: a copy, a write result, or a
     *        promised file's stream asking how far it may read.
     *
     * Most of these answer nothing, and that is the point: a copy has no reply
     * worth waiting for, and making the satellite wait for one would put a pipe
     * round trip inside the window's own clipboard handler.
     *
     * A `crate_fetch` is the exception and does answer, because the whole
     * message *is* a question — how much of a transfer is readable, and where.
     * Its reply is handed back through this table like any other string, so the
     * satellite frees it through the same `string_free`.
     */
    const char *api_clipboard_publish(const char *json_utf8) noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
  #ifdef _WIN32
        const auto reply = platf::clipboard_host::handle_from_satellite(json_utf8 ? json_utf8 : "");
        return reply.empty() ? nullptr : dup_utf8(reply);
  #else
        (void) json_utf8;
        return nullptr;
  #endif
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    const char *api_pairing_reset_failures() noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        return dup_utf8(nvhttp::reset_pairing_failures().dump());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    const char *api_clients_list() noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        return dup_utf8(nvhttp::pairing_clients_json().dump());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    const char *api_client_unpair(const char *uuid_utf8) noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        const std::string uuid = uuid_utf8 ? uuid_utf8 : "";
        nlohmann::json reply;
        if (uuid.empty()) {
          reply["status"] = false;
          reply["error"] = "No device was named";
          return dup_utf8(reply.dump());
        }
        const bool removed = nvhttp::unpair_client(uuid);
        reply["status"] = removed;
        if (!removed) {
          reply["error"] = "That device is not in the list any more";
        }
        return dup_utf8(reply.dump());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    const char *api_client_set_enabled(const char *json_utf8) noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        const auto body = nlohmann::json::parse(json_utf8 ? json_utf8 : "");
        nlohmann::json reply;
        if (!body.is_object() || !body.contains("uuid") || !body.at("uuid").is_string() || !body.contains("enabled") || !body.at("enabled").is_boolean()) {
          reply["status"] = false;
          reply["error"] = "Body must carry a string 'uuid' and a boolean 'enabled'";
          return dup_utf8(reply.dump());
        }
        const bool changed = nvhttp::set_client_enabled(body.at("uuid").get<std::string>(), body.at("enabled").get<bool>());
        reply["status"] = changed;
        if (!changed) {
          reply["error"] = "That device is not in the list any more";
        }
        return dup_utf8(reply.dump());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    const char *api_client_rename(const char *json_utf8) noexcept {
      const call_guard guard;
      if (!guard) {
        return closed_json();
      }
      try {
        const auto body = nlohmann::json::parse(json_utf8 ? json_utf8 : "");
        nlohmann::json reply;
        if (!body.is_object() || !body.contains("uuid") || !body.at("uuid").is_string() || !body.contains("name") || !body.at("name").is_string()) {
          reply["status"] = false;
          reply["error"] = "Body must carry a string 'uuid' and a string 'name'";
          return dup_utf8(reply.dump());
        }
        std::string why;
        const auto name = nvhttp::clean_client_name(body.at("name").get<std::string>(), why);
        if (name.empty()) {
          reply["status"] = false;
          reply["error"] = why;
          return dup_utf8(reply.dump());
        }
        const auto uuid = body.at("uuid").get<std::string>();
        const bool renamed = nvhttp::rename_client(uuid, name);
        reply["status"] = renamed;
        if (!renamed) {
          reply["error"] = "That device is not in the list any more";
        } else {
          BOOST_LOG(info) << "Renamed paired device "sv << uuid << " to \""sv << name << "\" from the Caracal UI"sv;
        }
        return dup_utf8(reply.dump());
      } catch (const std::exception &e) {
        return err_json(__func__, e.what());
      } catch (...) {
        return err_json(__func__, "unknown");
      }
    }

    const caracal_host_api_t g_api {
      sizeof(caracal_host_api_t),
      1,
      api_string_free,
      api_log_write,
      api_host_status,
      api_request_exit,
      api_request_restart,
      api_ui_ready,
      api_set_event_sink,
      api_config_get,
      api_config_post,
      api_extensions_list,
      api_extensions_install,
      api_ui_state_dir,
      api_pairing_state,
      api_pairing_submit_pin,
      api_clients_list,
      api_client_unpair,
      api_client_set_enabled,
      api_pairing_reset_failures,
      api_clipboard_publish,
      api_client_rename,
    };
  }  // namespace

  const caracal_host_api_t *api() {
    return &g_api;
  }

  void mark_start() {
    g_start_epoch.store(
      std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()
      )
        .count(),
      std::memory_order_relaxed
    );
  }

  void raise_event(const std::string &json_utf8) {
    // Loaded without any host lock held. The managed sink marshals onto its own
    // dispatcher, so this returns immediately even when the UI is busy drawing.
    auto sink = g_sink.load(std::memory_order_acquire);
    if (!sink) {
      return;
    }
    auto *ctx = g_sink_ctx.load(std::memory_order_acquire);
    try {
      sink(json_utf8.c_str(), ctx);
    } catch (...) {
    }
  }

  void notify_stream_state(bool active) {
    g_stream_active.store(active, std::memory_order_relaxed);
    try {
      nlohmann::json j;
      j["event"] = "stream_state";
      j["active"] = active;
      raise_event(j.dump());
    } catch (...) {
    }
  }

  void request_show_ui() {
    if (g_sink.load(std::memory_order_acquire)) {
      raise_event(R"({"event":"show_ui"})");
      return;
    }
    g_show_ui_pending.store(true, std::memory_order_release);
  }

  bool close(unsigned drain_timeout_ms) {
    // Order matters. The latch goes down first, so every call that has not yet
    // taken its guard is refused; only then is it worth waiting, because the
    // set of callers can no longer grow.
    if (g_closed.exchange(true)) {
      return g_in_flight.load() == 0;
    }

    // The sink goes with it: nothing raised from here on has anywhere useful to
    // land, and holding a managed function pointer past the UI's own teardown
    // is the other half of the same hazard.
    g_sink.store(nullptr, std::memory_order_release);
    g_sink_ctx.store(nullptr, std::memory_order_release);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds {drain_timeout_ms};
    while (g_in_flight.load() != 0) {
      if (std::chrono::steady_clock::now() >= deadline) {
        BOOST_LOG(warning) << "Caracal UI: "sv << g_in_flight.load()
                           << " request(s) from the settings window are still inside the host"sv;
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds {5});
    }
    return true;
  }

}  // namespace caracal_bridge
