/**
 * @file src/platform/windows/caracal_ui_ipc.cpp
 * @brief The bridge, served over a named pipe to a UI in another session.
 */
#ifdef _WIN32

  // standard includes
  #include <algorithm>
  #include <atomic>
  #include <chrono>
  #include <condition_variable>
  #include <cstdint>
  #include <cstdlib>
  #include <cstring>
  #include <filesystem>
  #include <memory>
  #include <mutex>
  #include <optional>
  #include <span>
  #include <string>
  #include <string_view>
  #include <thread>
  #include <unordered_map>
  #include <unordered_set>
  #include <vector>

  #include <nlohmann/json.hpp>

  // local includes
  #include "src/caracal_bridge.h"
  #include "src/logging.h"
  #include "src/platform/windows/caracal_ui.h"
  #include "src/platform/windows/caracal_ui_ipc.h"
  #include "src/platform/windows/clipboard.h"
  #include "src/platform/windows/clipboard_host.h"
  #include "src/platform/windows/clipboard_promise.h"
  #include "src/platform/windows/utf_utils.h"
  #include "src/platform/windows/ipc/pipes.h"
  #include "src/platform/windows/misc.h"

  // platform includes
  // clang-format off
  #include <windows.h>
  #include <userenv.h>
  #include <wtsapi32.h>
  // clang-format on

using namespace std::literals;

namespace caracal_ui_ipc {
  namespace {
    constexpr const char *PIPE_NAME = "CaracalUiBridge";

    /**
     * @brief How long a UI waits for one host answer.
     *
     * Generous, because config_post writes a file and pairing_submit_pin runs
     * a handshake step, but bounded: a wedged host must surface as an error in
     * the window rather than as a frozen window.
     */
    constexpr int CALL_TIMEOUT_MS = 15000;

    /**
     * @brief Backstop for the satellite's supervision loop wait.
     *
     * Everything that loop reacts to now signals g_satellite_wake except
     * caracal_ui::running(), which is a plain flag the UI thread clears on its way
     * out. This bounds how long a closed window goes unnoticed, and is the only
     * reason the loop wakes at all when nothing is happening.
     */
    constexpr DWORD SATELLITE_IDLE_WAIT_MS = 1000;

    /// Receive buffer. The config document with its schema is the big one.
    constexpr size_t RX_CAP = 4u * 1024u * 1024u;

    /// The largest frame the pipe layer will carry (`FramedPipe` drops anything
    /// over it), so the largest reply worth trying to send.
    constexpr size_t MAX_FRAME_BYTES = 2u * 1024u * 1024u;

    // ---------------------------------------------------------------- security

    /**
     * @brief Builds the pipe's security descriptor.
     *
     * The default for a pipe created by a SYSTEM process grants SYSTEM only,
     * and the UI runs as the logged-in user, so it would be refused. Grant
     * SYSTEM and Administrators everything, and INTERACTIVE enough to talk.
     *
     * INTERACTIVE is the deliberate choice over Everyone or Authenticated
     * Users: it covers anyone logged on at the console or over RDP, and it
     * excludes network logons, which matters because named pipes are reachable
     * over SMB by default.
     */
    bool build_security_descriptor(SECURITY_DESCRIPTOR &desc, PACL *out_pacl) {
      *out_pacl = nullptr;

      if (!InitializeSecurityDescriptor(&desc, SECURITY_DESCRIPTOR_REVISION)) {
        return false;
      }

      SID_IDENTIFIER_AUTHORITY nt_authority = SECURITY_NT_AUTHORITY;
      PSID system_sid = nullptr;
      PSID admin_sid = nullptr;
      PSID interactive_sid = nullptr;

      auto cleanup = [&]() {
        if (system_sid) {
          FreeSid(system_sid);
        }
        if (admin_sid) {
          FreeSid(admin_sid);
        }
        if (interactive_sid) {
          FreeSid(interactive_sid);
        }
      };

      if (!AllocateAndInitializeSid(&nt_authority, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0, &system_sid) ||
          !AllocateAndInitializeSid(&nt_authority, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admin_sid) ||
          !AllocateAndInitializeSid(&nt_authority, 1, SECURITY_INTERACTIVE_RID, 0, 0, 0, 0, 0, 0, 0, &interactive_sid)) {
        cleanup();
        return false;
      }

      const DWORD acl_size =
        sizeof(ACL) +
        3 * (sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD)) +
        GetLengthSid(system_sid) + GetLengthSid(admin_sid) + GetLengthSid(interactive_sid);

      auto *acl = (PACL) LocalAlloc(LPTR, acl_size);
      if (!acl || !InitializeAcl(acl, acl_size, ACL_REVISION)) {
        if (acl) {
          LocalFree(acl);
        }
        cleanup();
        return false;
      }

      // FILE_ALL_ACCESS carries FILE_CREATE_PIPE_INSTANCE, which only the host
      // needs. The interactive user gets read, write and synchronise, which is
      // everything a client does and nothing more.
      const DWORD client_access = FILE_GENERIC_READ | FILE_GENERIC_WRITE | SYNCHRONIZE;

      if (!AddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, system_sid) ||
          !AddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, admin_sid) ||
          !AddAccessAllowedAce(acl, ACL_REVISION, client_access, interactive_sid) ||
          !SetSecurityDescriptorDacl(&desc, TRUE, acl, FALSE)) {
        LocalFree(acl);
        cleanup();
        return false;
      }

      cleanup();
      *out_pacl = acl;
      return true;
    }

    std::unique_ptr<platf::dxgi::INamedPipe> make_server_pipe() {
      auto named = std::make_unique<platf::dxgi::NamedPipeFactory>();
      named->set_security_descriptor_builder(build_security_descriptor);
      platf::dxgi::FramedPipeFactory framed(std::move(named));
      return framed.create_server(PIPE_NAME);
    }

    std::unique_ptr<platf::dxgi::INamedPipe> make_client_pipe() {
      platf::dxgi::FramedPipeFactory framed(std::make_unique<platf::dxgi::NamedPipeFactory>());
      return framed.create_client(PIPE_NAME);
    }

    /**
     * @brief Writes one message to the pipe.
     *
     * @return Whether the whole frame went out. A false means nothing reliable
     *         can be said about what the other end received: the send timed out,
     *         the pipe broke, or the message is over the frame limit. Callers
     *         used to ignore this, so a message that never left was reported as
     *         sent and its caller waited out a full timeout for an answer.
     */
    bool send_json(platf::dxgi::INamedPipe &pipe, const nlohmann::json &j) {
      // Invalid UTF-8 anywhere in a document makes a strict dump() throw, and
      // the server loop answers an exception from a send by dropping the
      // connection. Replaced instead: text that reached this far was validated
      // where it came from, and the only strings that can still be bad are
      // log-style ones nobody parses.
      const std::string text = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
      return pipe.send(std::span<const uint8_t> {(const uint8_t *) text.data(), text.size()}, 2000);
    }

    // ------------------------------------------------------------------ server

    struct server_state_t {
      std::thread thread;
      std::atomic<bool> stop {false};
      std::mutex pipe_mutex;  ///< Guards live, because events come from host threads.
      platf::dxgi::INamedPipe *live = nullptr;
      /// Counts attachments, so an answer computed off the receive loop is only
      /// sent to the connection that asked for it. Guarded by pipe_mutex.
      std::uint64_t attachment = 0;
    };

    server_state_t g_server;

    /**
     * @brief Runs one bridge call and returns the response object.
     *
     * Every call is dispatched by name against the same table the in-process
     * UI would have called directly, so there is exactly one implementation of
     * each operation and no chance of the two paths drifting.
     */
    nlohmann::json dispatch(const nlohmann::json &req) {
      const auto *api = caracal_bridge::api();
      nlohmann::json res;
      res["id"] = req.value("id", 0);

      if (!api) {
        res["error"] = "bridge unavailable";
        return res;
      }

      const std::string call = req.value("call", std::string {});
      const bool has_arg = req.contains("arg") && req["arg"].is_string();
      const std::string arg = has_arg ? req["arg"].get<std::string>() : std::string {};

      // Returns an owned string the host allocated; copy it out and hand it
      // straight back to string_free so nothing leaks across the pipe.
      auto owned = [&](const char *s) {
        if (!s) {
          res["result"] = nullptr;
          return;
        }
        res["result"] = std::string {s};
        api->string_free(s);
      };

      if (call == "host_status") {
        owned(api->host_status());
      } else if (call == "config_get") {
        owned(api->config_get());
      } else if (call == "config_post") {
        owned(api->config_post(arg.c_str()));
      } else if (call == "extensions_list") {
        owned(api->extensions_list());
      } else if (call == "extensions_install") {
        api->extensions_install(arg.c_str());
        res["result"] = nullptr;
      } else if (call == "ui_state_dir") {
        owned(api->ui_state_dir());
      } else if (call == "pairing_state") {
        owned(api->pairing_state());
      } else if (call == "pairing_submit_pin") {
        owned(api->pairing_submit_pin(arg.c_str()));
      } else if (call == "pairing_reset_failures") {
        owned(api->pairing_reset_failures());
      } else if (call == "clipboard_publish") {
        owned(api->clipboard_publish(arg.c_str()));
      } else if (call == "clients_list") {
        owned(api->clients_list());
      } else if (call == "client_unpair") {
        owned(api->client_unpair(arg.c_str()));
      } else if (call == "client_set_enabled") {
        owned(api->client_set_enabled(arg.c_str()));
      } else if (call == "client_rename") {
        owned(api->client_rename(arg.c_str()));
      } else if (call == "log_write") {
        api->log_write(req.value("level", 2), arg.c_str());
        res["result"] = nullptr;
      } else if (call == "ui_ready") {
        api->ui_ready();
        res["result"] = nullptr;
      } else if (call == "request_exit") {
        api->request_exit();
        res["result"] = nullptr;
      } else if (call == "request_restart") {
        api->request_restart();
        res["result"] = nullptr;
      } else {
        res["error"] = "unknown call: " + call;
      }

      return res;
    }

    /**
     * @brief Forwards a host event to the connected UI.
     *
     * Registered as the bridge's event sink. Raised from whichever host thread
     * produced the event, so it takes the pipe lock and never touches host
     * state of its own.
     */
    void forward_event(const char *json_utf8, void *) {
      if (!json_utf8) {
        return;
      }
      std::lock_guard lg {g_server.pipe_mutex};
      if (!g_server.live) {
        return;
      }
      try {
        send_json(*g_server.live, nlohmann::json {{"ev", std::string {json_utf8}}});
      } catch (...) {
        // A UI that went away mid-event is normal. The receive loop notices.
      }
    }

    void server_body() {
      std::vector<uint8_t> rx(RX_CAP);

      // One pipe instance per settings window, not one per second.
      //
      // The connect wait below times out on every pass while nothing is attached,
      // which is the normal state of a headless host. Rebuilding the security
      // descriptor - three AllocateAndInitializeSid calls, an ACL, a LocalAlloc -
      // and creating and destroying a kernel pipe object each time it did was pure
      // overhead. Cancelling a pending ConnectNamedPipe leaves the pipe in the
      // listening state, so the same instance can simply be re-armed.
      //
      // It also stops dropping a client that connects in the window between the
      // cancel and the next arm: that connection used to die with the pipe, and now
      // the next ConnectNamedPipe picks it up as ERROR_PIPE_CONNECTED.
      std::unique_ptr<platf::dxgi::INamedPipe> pipe;

      while (!g_server.stop.load(std::memory_order_acquire)) {
        if (!pipe) {
          pipe = make_server_pipe();
          if (!pipe) {
            BOOST_LOG(warning) << "Caracal UI IPC: could not create the server pipe"sv;
            std::this_thread::sleep_for(std::chrono::seconds(2));
            continue;
          }
        }

        pipe->wait_for_client_connection(1000);
        if (!pipe->is_connected()) {
          continue;
        }

        BOOST_LOG(info) << "Caracal UI IPC: a settings window attached"sv;
        std::uint64_t attachment = 0;
        {
          std::lock_guard lg {g_server.pipe_mutex};
          g_server.live = pipe.get();
          attachment = ++g_server.attachment;
        }
        // After `live` is set, so the message has somewhere to go.
        platf::clipboard_host::satellite_attached();

        while (!g_server.stop.load(std::memory_order_acquire)) {
          size_t got = 0;
          const auto r = pipe->receive(std::span<uint8_t> {rx}, got, 500);
          if (r == platf::dxgi::PipeResult::Timeout) {
            continue;
          }
          if (r != platf::dxgi::PipeResult::Success) {
            break;
          }

          nlohmann::json req;
          try {
            req = nlohmann::json::parse(std::string_view {(const char *) rx.data(), got});
          } catch (const std::exception &e) {
            std::lock_guard lg {g_server.pipe_mutex};
            try {
              send_json(*pipe, nlohmann::json {{"id", 0}, {"error", std::string {"bad request: "} + e.what()}});
            } catch (...) {
              break;
            }
            continue;
          }

          // Clipboard calls are answered off this loop. A paste into Explorer
          // reads through `crate_fetch`, which waits up to 200 ms for bytes, and
          // Explorer reads on several threads at once: answered here, one at a
          // time, every read queued behind every other read's wait, and behind
          // any folder walk a Windows copy had started. The satellite matches
          // answers to requests by id, so they may arrive in any order, and its
          // clipboard thread waits for each answer before sending the next, so
          // publishes cannot overtake one another.
          if (req.is_object() && req.value("call", std::string {}) == "clipboard_publish") {
            std::thread([request = std::move(req), attachment] {
              nlohmann::json answer;
              try {
                answer = dispatch(request);
              } catch (const std::exception &e) {
                answer = nlohmann::json {{"id", request.value("id", 0ull)}, {"error", e.what()}};
              }
              std::lock_guard lg {g_server.pipe_mutex};
              if (!g_server.live || g_server.attachment != attachment) {
                return;
              }
              try {
                send_json(*g_server.live, answer);
              } catch (...) {
                // The receive loop notices a dead pipe on its own.
              }
            }).detach();
            continue;
          }

          nlohmann::json res;
          try {
            res = dispatch(req);
          } catch (const std::exception &e) {
            res = nlohmann::json {{"id", 0}, {"error", std::string {"bad request: "} + e.what()}};
          }

          // A reply over the frame limit would be dropped whole by the window's
          // reader, and its caller would wait out a timeout. It is answered with
          // an error instead, which is a refusal of that one call and not a
          // reason to drop the connection.
          try {
            if (res.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace).size() > MAX_FRAME_BYTES) {
              BOOST_LOG(error) << "Caracal UI IPC: a reply to '"sv << req.value("call", std::string {})
                               << "' is over the "sv << MAX_FRAME_BYTES << " byte frame limit"sv;
              res = nlohmann::json {{"id", res.value("id", 0)}, {"error", "reply too large"}};
            }
          } catch (const std::exception &) {
            res = nlohmann::json {{"id", 0}, {"error", "reply could not be encoded"}};
          }

          std::lock_guard lg {g_server.pipe_mutex};
          bool sent = false;
          try {
            sent = send_json(*pipe, res);
          } catch (...) {
          }
          if (!sent) {
            // A frame that did not go out whole leaves the byte stream cut
            // part way through a message, so nothing sent after it can be
            // trusted. The window reattaches to a clean pipe.
            break;
          }
        }

        {
          std::lock_guard lg {g_server.pipe_mutex};
          g_server.live = nullptr;
        }
        // Writes the window was still holding were answered on a pipe that is
        // gone now.
        platf::clipboard_host::satellite_detached();
        // disconnect() closes the underlying handle, so this instance is spent.
        // Drop it and let the next pass build a fresh one for the next window.
        pipe->disconnect();
        pipe.reset();
        BOOST_LOG(info) << "Caracal UI IPC: the settings window detached"sv;
      }
    }

    // ------------------------------------------------------------------ client

    struct client_state_t {
      std::unique_ptr<platf::dxgi::INamedPipe> pipe;
      std::thread reader;
      std::atomic<bool> stop {false};
      std::atomic<bool> dead {false};

      /**
       * @brief Whether the host said it was going away before the pipe died.
       *
       * A dropped pipe on its own is ambiguous: it is either the host quitting
       * on purpose or the host falling over, and the satellite has to react to
       * those in opposite ways - close the window, or hold the window and keep
       * reattaching. host_exiting is what disambiguates them, so it is latched
       * here as the reader sees it and read by the satellite's own loop.
       */
      std::atomic<bool> host_exiting {false};

      std::mutex send_mutex;

      std::mutex wait_mutex;
      std::condition_variable wait_cv;
      std::unordered_map<uint64_t, nlohmann::json> answers;
      /// Requests still waiting for their answer. An answer for anything else
      /// arrived after its caller gave up, and is dropped rather than kept: it
      /// used to stay in `answers` for the life of the process.
      std::unordered_set<uint64_t> waiting;
      std::atomic<uint64_t> next_id {1};

      caracal_event_sink_fn sink = nullptr;
      void *sink_ctx = nullptr;
      std::mutex sink_mutex;
    };

    client_state_t g_client;
    caracal_host_api_t g_proxy {};

    /**
     * @brief Wakes the satellite's supervision loop out of its wait.
     *
     * That loop watches things other threads change - a show request that landed
     * before the window had a sink, and the bridge dying - and none of them were
     * signalled, so it re-read them four times a second for as long as the window
     * was open. This is the signal; the wait below keeps a bounded timeout only
     * for caracal_ui::running(), which has nothing to raise it.
     *
     * Manual reset: the loop clears it itself and then re-reads every condition,
     * so a signal that races the clear is picked up by the state check anyway.
     */
    HANDLE g_satellite_wake = nullptr;

    void signal_satellite_wake() {
      if (g_satellite_wake) {
        SetEvent(g_satellite_wake);
      }
    }

    /**
     * @brief One request, one answer.
     * @return The response object, or an empty optional on timeout or a dead pipe.
     */
    std::optional<nlohmann::json> call_host(nlohmann::json req) {
      if (g_client.dead.load(std::memory_order_acquire) || !g_client.pipe) {
        return std::nullopt;
      }

      const uint64_t id = g_client.next_id.fetch_add(1, std::memory_order_relaxed);
      req["id"] = id;
      {
        std::lock_guard lg {g_client.wait_mutex};
        g_client.waiting.insert(id);
      }

      {
        std::lock_guard lg {g_client.send_mutex};
        // Looked at again under the lock disconnect() takes before it drops the
        // pipe. The check at the top of this function can be stale by now: a
        // paste's reads call in here continuously, and the host going away
        // while one of them was between that check and this send used it after
        // free.
        bool sent = false;
        if (!g_client.dead.load(std::memory_order_acquire) && g_client.pipe) {
          try {
            sent = send_json(*g_client.pipe, req);
          } catch (...) {
          }
        }
        if (!sent) {
          std::lock_guard wait {g_client.wait_mutex};
          g_client.waiting.erase(id);
          return std::nullopt;
        }
      }

      std::unique_lock lk {g_client.wait_mutex};
      const bool ok = g_client.wait_cv.wait_for(lk, std::chrono::milliseconds(CALL_TIMEOUT_MS), [&] {
        return g_client.answers.count(id) > 0 || g_client.dead.load(std::memory_order_acquire);
      });
      g_client.waiting.erase(id);

      auto it = g_client.answers.find(id);
      if (!ok || it == g_client.answers.end()) {
        g_client.answers.erase(id);
        return std::nullopt;
      }

      auto res = std::move(it->second);
      g_client.answers.erase(it);
      return res;
    }

    /// Copies a response's result into a buffer this process owns.
    const char *result_string(const std::optional<nlohmann::json> &res) {
      if (!res || !res->contains("result") || !(*res)["result"].is_string()) {
        return nullptr;
      }
      const auto s = (*res)["result"].get<std::string>();
      auto *out = (char *) std::malloc(s.size() + 1);
      if (!out) {
        return nullptr;
      }
      std::memcpy(out, s.data(), s.size());
      out[s.size()] = '\0';
      return out;
    }

    const char *call_str(const char *name) {
      return result_string(call_host(nlohmann::json {{"call", name}}));
    }

    const char *call_str_arg(const char *name, const char *arg) {
      return result_string(call_host(nlohmann::json {{"call", name}, {"arg", arg ? arg : ""}}));
    }

    void call_void(const char *name) {
      (void) call_host(nlohmann::json {{"call", name}});
    }

    // Proxy table entries. Signatures match caracal_host_api_t exactly.
    void p_string_free(const char *s) {
      std::free((void *) s);
    }

    void p_log_write(int32_t level, const char *utf8) {
      (void) call_host(nlohmann::json {{"call", "log_write"}, {"level", level}, {"arg", utf8 ? utf8 : ""}});
    }

    const char *p_host_status(void) {
      return call_str("host_status");
    }

    void p_request_exit(void) {
      call_void("request_exit");
    }

    void p_request_restart(void) {
      call_void("request_restart");
    }

    void p_ui_ready(void) {
      // The watchdog runs in this process, and the host's own notify_ui_ready
      // reaches only the host's copy of it.
      caracal_ui::notify_ui_ready();
      call_void("ui_ready");
    }

    void p_set_event_sink(caracal_event_sink_fn sink, void *ctx) {
      std::lock_guard lg {g_client.sink_mutex};
      g_client.sink = sink;
      g_client.sink_ctx = ctx;
    }

    const char *p_config_get(void) {
      return call_str("config_get");
    }

    const char *p_config_post(const char *j) {
      return call_str_arg("config_post", j);
    }

    const char *p_clipboard_publish(const char *j) {
      return call_str_arg("clipboard_publish", j);
    }

    const char *p_extensions_list(void) {
      return call_str("extensions_list");
    }

    void p_extensions_install(const char *id) {
      (void) call_host(nlohmann::json {{"call", "extensions_install"}, {"arg", id ? id : ""}});
    }

    const char *p_ui_state_dir(void) {
      return call_str("ui_state_dir");
    }

    const char *p_pairing_state(void) {
      return call_str("pairing_state");
    }

    const char *p_pairing_submit_pin(const char *j) {
      return call_str_arg("pairing_submit_pin", j);
    }

    const char *p_pairing_reset_failures(void) {
      return call_str("pairing_reset_failures");
    }

    const char *p_clients_list(void) {
      return call_str("clients_list");
    }

    const char *p_client_unpair(const char *uuid) {
      return call_str_arg("client_unpair", uuid);
    }

    const char *p_client_set_enabled(const char *j) {
      return call_str_arg("client_set_enabled", j);
    }

    const char *p_client_rename(const char *j) {
      return call_str_arg("client_rename", j);
    }

    /**
     * @brief Hands one event to this process's managed UI.
     *
     * Used both for events that arrived from the host and for the ones the
     * satellite raises about the pipe itself. The second kind cannot come over
     * the pipe for the obvious reason: the pipe is the thing being reported on.
     */
    void raise_local_event(const std::string &json_utf8) {
      caracal_event_sink_fn sink = nullptr;
      void *ctx = nullptr;
      {
        std::lock_guard lg {g_client.sink_mutex};
        sink = g_client.sink;
        ctx = g_client.sink_ctx;
      }
      if (!sink) {
        return;
      }
      try {
        sink(json_utf8.c_str(), ctx);
      } catch (...) {
        // The managed sink is not allowed to throw across the boundary, and a
        // window that mishandled one event is no reason to drop the next.
      }
    }

    /// Whether the managed UI has registered a sink yet.
    bool sink_registered() {
      std::lock_guard lg {g_client.sink_mutex};
      return g_client.sink != nullptr;
    }

    /// Whether an event the host raised is it announcing its own shutdown.
    bool is_host_exiting_event(const std::string &json_utf8) {
      try {
        const auto j = nlohmann::json::parse(json_utf8);
        return j.value("kind", std::string {}) == "host_exiting";
      } catch (...) {
        return false;
      }
    }

    /**
     * @brief Fills in the proxy table.
     *
     * Separate from connect() because the table has to exist before there is a
     * connection: a satellite that starts while no host is running still shows
     * a window, and that window is driven through this same table. Every entry
     * answers null or does nothing while the pipe is down, which is the same
     * thing they do when a live pipe drops, so there is one behaviour to
     * handle rather than two.
     *
     * The address of g_proxy never changes, which is what lets a reconnect be
     * invisible to managed code: it keeps the table it was handed at startup,
     * and the sink it registered through that table, across every drop.
     */
    void fill_proxy_table() {
      g_proxy.size = sizeof(caracal_host_api_t);
      g_proxy.abi_version = 1;
      g_proxy.string_free = p_string_free;
      g_proxy.log_write = p_log_write;
      g_proxy.host_status = p_host_status;
      g_proxy.request_exit = p_request_exit;
      g_proxy.request_restart = p_request_restart;
      g_proxy.ui_ready = p_ui_ready;
      g_proxy.set_event_sink = p_set_event_sink;
      g_proxy.config_get = p_config_get;
      g_proxy.config_post = p_config_post;
      g_proxy.extensions_list = p_extensions_list;
      g_proxy.extensions_install = p_extensions_install;
      g_proxy.ui_state_dir = p_ui_state_dir;
      g_proxy.pairing_state = p_pairing_state;
      g_proxy.pairing_submit_pin = p_pairing_submit_pin;
      g_proxy.clients_list = p_clients_list;
      g_proxy.client_unpair = p_client_unpair;
      g_proxy.client_set_enabled = p_client_set_enabled;
      g_proxy.pairing_reset_failures = p_pairing_reset_failures;
      g_proxy.clipboard_publish = p_clipboard_publish;
      g_proxy.client_rename = p_client_rename;
    }

    /// Defined with the rest of the clipboard owner, far below; the reader
    /// needs it here.
    bool consume_clipboard_command(const std::string &text);

    void client_reader_body() {
      std::vector<uint8_t> rx(RX_CAP);

      while (!g_client.stop.load(std::memory_order_acquire)) {
        size_t got = 0;
        const auto r = g_client.pipe->receive(std::span<uint8_t> {rx}, got, 500);
        if (r == platf::dxgi::PipeResult::Timeout) {
          continue;
        }
        if (r != platf::dxgi::PipeResult::Success) {
          break;
        }

        try {
          const auto msg = nlohmann::json::parse(std::string_view {(const char *) rx.data(), got});

          if (msg.contains("ev") && msg["ev"].is_string()) {
            const auto text = msg["ev"].get<std::string>();

            // Latched before the event is forwarded, so that by the time the
            // managed UI has reacted to host_exiting the satellite's own loop
            // already knows the pipe is about to die on purpose.
            if (is_host_exiting_event(text)) {
              g_client.host_exiting.store(true, std::memory_order_release);
              BOOST_LOG(info) << "Caracal UI: the host says it is shutting down"sv;
            }

            // Clipboard commands are this process's own work and never reach
            // managed code, which has no idea a clipboard is involved.
            if (consume_clipboard_command(text)) {
              continue;
            }

            raise_local_event(text);
            continue;
          }

          const uint64_t id = msg.value("id", 0ull);
          if (id) {
            std::lock_guard lg {g_client.wait_mutex};
            if (g_client.waiting.count(id) > 0) {
              g_client.answers[id] = msg;
              g_client.wait_cv.notify_all();
            }
          }
        } catch (...) {
          // A malformed frame is not worth tearing the window down over.
        }
      }

      // Wake everyone still waiting; their host is gone.
      g_client.dead.store(true, std::memory_order_release);
      signal_satellite_wake();
      std::lock_guard lg {g_client.wait_mutex};
      g_client.wait_cv.notify_all();
    }
  }  // namespace

  const char *pipe_name() {
    return PIPE_NAME;
  }

  namespace {
    // Ownership of the settings window, which previously had no owner at all.
    //
    // The service owns the host: if the host dies it is restarted within three
    // seconds, and only an exit code of ERROR_SHUTDOWN_IN_PROGRESS stops that.
    // Nothing owned the window. It was started by whichever shortcut the user
    // clicked, and if it died it stayed dead while the host carried on with no
    // tray icon, no window and no way to quit short of Task Manager. That is the
    // half-open state this closes: the host owns the window the same way the
    // service owns the host, so the pair is either both up or both down.
    struct satellite_state_t {
      std::thread thread;
      HANDLE stop_event {nullptr};
    };

    satellite_state_t g_satellite;

    /// A show request that arrived before managed code had a sink to hear it on.
    std::atomic<bool> g_show_pending {false};

    /**
     * @brief Puts the window up, from inside the satellite that owns it.
     *
     * Registered with caracal_ui before the window starts, and the only route
     * that works here: the bridge in this process serves nothing, so the
     * request has to go at the sink managed code registered through the proxy
     * table, which is the same one host events arrive on.
     *
     * A shortcut click can beat the sink's registration - the presence event
     * this process races for is created seconds before the window exists - so a
     * request with nowhere to go is latched rather than dropped, and the
     * satellite's own loop drains it.
     */
    void deliver_show_to_window() {
      if (!sink_registered()) {
        g_show_pending.store(true, std::memory_order_release);
        signal_satellite_wake();
        return;
      }
      raise_local_event(R"({"event":"show_ui"})");
    }

    // Start the window in the session whose desktop the user is looking at, as
    // that user. The host runs as SYSTEM, so a plain CreateProcess would put a
    // SYSTEM-owned window on their desktop writing to SYSTEM's profile; the
    // token is what makes the window theirs. Returns null when nobody is logged
    // on, which is an ordinary state on a headless host, not a failure.
    // The session token the UI window has to be started with.
    //
    // Deliberately not `platf::retrieve_users_token`. That one asks
    // `WTSGetActiveConsoleSessionId`, and it is shared with the display code,
    // which wants the console session on purpose: capture and mode-setting
    // belong to the physical desktop. Nine of its thirteen callers are display
    // paths, so widening it to suit this window would move screen capture into
    // whatever session happened to be interactive.
    //
    // This window has the opposite requirement. It has to appear on the desktop
    // the user is looking at, and over RDP that is not the console session.
    // Measured over RDP: `qwinsta` reported `console` as session 2 with nobody
    // logged on and `rdp-tcp#0` as session 1 carrying the user, so
    // `WTSQueryUserToken(2)` failed, this spawn returned null, no `--ui`
    // process existed, and there was no tray icon.
    //
    // Prefer a session that is genuinely WTSActive and hands over a token, then
    // fall back to the console session so a machine at its own keyboard behaves
    // exactly as it did before.
    HANDLE interactive_user_token() {
      PWTS_SESSION_INFOW sessions = nullptr;
      DWORD count = 0;
      if (WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) {
        HANDLE found = nullptr;
        for (DWORD i = 0; i < count; ++i) {
          if (sessions[i].State != WTSActive) {
            continue;
          }
          HANDLE token = nullptr;
          if (WTSQueryUserToken(sessions[i].SessionId, &token)) {
            BOOST_LOG(info) << "UI window: using active session " << sessions[i].SessionId;
            found = token;
            break;
          }
        }
        WTSFreeMemory(sessions);
        if (found) {
          return found;
        }
      }

      // No active session with a user on it. The console may still have one.
      const DWORD console_session = WTSGetActiveConsoleSessionId();
      HANDLE token = nullptr;
      if (console_session != 0xFFFFFFFF && WTSQueryUserToken(console_session, &token)) {
        BOOST_LOG(info) << "UI window: using console session " << console_session;
        return token;
      }

      // Nobody logged on anywhere. Ordinary on a headless host, not a failure.
      return nullptr;
    }

    HANDLE spawn_satellite_as_user() {
      HANDLE user_token = interactive_user_token();
      if (!user_token) {
        return nullptr;
      }

      wchar_t exe[MAX_PATH] {};
      if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
        CloseHandle(user_token);
        return nullptr;
      }
      std::wstring cmd = std::wstring {L"\""} + exe + L"\" --ui";

      void *env = nullptr;
      CreateEnvironmentBlock(&env, user_token, FALSE);

      STARTUPINFOW si {};
      si.cb = sizeof(si);
      // The window belongs on the interactive desktop; without this it is
      // created somewhere nobody can see, which is the same as not at all.
      std::wstring desktop = L"winsta0\\default";
      si.lpDesktop = desktop.data();

      PROCESS_INFORMATION pi {};
      const BOOL ok = CreateProcessAsUserW(
        user_token,
        exe,
        cmd.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW | DETACHED_PROCESS | CREATE_UNICODE_ENVIRONMENT,
        env,
        nullptr,
        &si,
        &pi
      );

      if (env) {
        DestroyEnvironmentBlock(env);
      }
      CloseHandle(user_token);

      if (!ok) {
        return nullptr;
      }
      CloseHandle(pi.hThread);
      return pi.hProcess;
    }

    void satellite_supervisor_body() {
      using namespace std::chrono_literals;

      // A window that exits immediately did not crash: it found the
      // per-session singleton already held and stood down, which is the
      // correct behaviour when the user started one from the shortcut. Respawn
      // backoff has to tell that apart from a genuine crash loop, or the host
      // spends its life starting processes that instantly exit.
      constexpr auto stood_down_within = 2s;
      auto backoff = 1s;
      constexpr auto max_backoff = 30s;

      while (WaitForSingleObject(g_satellite.stop_event, 0) != WAIT_OBJECT_0) {
        HANDLE proc = spawn_satellite_as_user();
        if (!proc) {
          // Nobody logged on, or the window could not be started. Either way
          // there is nothing to supervise yet; look again shortly.
          if (WaitForSingleObject(g_satellite.stop_event, 5000) == WAIT_OBJECT_0) {
            return;
          }
          continue;
        }

        const auto started = std::chrono::steady_clock::now();
        const HANDLE waits[] = {g_satellite.stop_event, proc};
        const DWORD which = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        const auto lived = std::chrono::steady_clock::now() - started;
        CloseHandle(proc);

        if (which == WAIT_OBJECT_0) {
          // The host is going down and took the window with it.
          return;
        }

        if (lived < stood_down_within) {
          backoff = std::min(backoff * 2, max_backoff);
        } else {
          BOOST_LOG(info) << "Caracal UI: the settings window exited; starting it again"sv;
          backoff = 1s;
        }

        if (WaitForSingleObject(g_satellite.stop_event, static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(backoff).count())) == WAIT_OBJECT_0) {
          return;
        }
      }
    }

    void start_satellite_supervisor() {
      if (g_satellite.thread.joinable()) {
        return;
      }
      g_satellite.stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (!g_satellite.stop_event) {
        BOOST_LOG(warning) << "Caracal UI: could not create the supervisor stop event; the settings window will not be restarted if it exits"sv;
        return;
      }
      try {
        g_satellite.thread = std::thread(satellite_supervisor_body);
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "Caracal UI: could not start the window supervisor: "sv << e.what();
        CloseHandle(g_satellite.stop_event);
        g_satellite.stop_event = nullptr;
      }
    }

    void stop_satellite_supervisor() {
      if (g_satellite.stop_event) {
        SetEvent(g_satellite.stop_event);
      }
      if (g_satellite.thread.joinable()) {
        g_satellite.thread.join();
      }
      if (g_satellite.stop_event) {
        CloseHandle(g_satellite.stop_event);
        g_satellite.stop_event = nullptr;
      }
    }
  }  // namespace

  bool send_to_satellite(const std::string &json_utf8) {
    std::lock_guard lg {g_server.pipe_mutex};
    if (!g_server.live) {
      return false;
    }
    try {
      // The same envelope the event sink uses, so the satellite's reader needs
      // no second shape to understand. False when the frame did not go out, so
      // a clipboard write is failed on the spot instead of held open for an
      // answer that cannot come.
      return send_json(*g_server.live, nlohmann::json {{"ev", json_utf8}});
    } catch (...) {
      return false;
    }
  }

  bool start_server() {
    if (g_server.thread.joinable()) {
      return true;
    }
    g_server.stop.store(false, std::memory_order_release);

    try {
      g_server.thread = std::thread(server_body);
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "Caracal UI IPC: could not start the server thread: "sv << e.what();
      return false;
    }

    // The bridge already has exactly one event sink, and out-of-process is now
    // the only place the UI lives, so the server simply is that sink rather
    // than the bridge growing a second notification path to keep in step.
    if (const auto *api = caracal_bridge::api()) {
      api->set_event_sink(forward_event, nullptr);
    }

    BOOST_LOG(info) << "Caracal UI IPC: serving the bridge on \\\\.\\pipe\\"sv << PIPE_NAME;

    // Only once the bridge is actually being served: a window started before
    // there is anything to attach to spends its first seconds truthfully
    // reporting that no host is listening.
    start_satellite_supervisor();
    return true;
  }

  void stop_server() {
    // Stop supervising before announcing the shutdown, so the window closing in
    // response to host_exiting is not mistaken for a crash and started again.
    stop_satellite_supervisor();

    // The window is told first, and only then is the sink taken away.
    //
    // Unregistering first is what used to happen, and it made the host mute
    // exactly when it had something to say: the user clicked Quit, the host
    // went down, and the satellite in the user's session survived it with no
    // idea why every later call was failing. Since the sink is the only route
    // to an out-of-process UI, announcing the shutdown has to happen while the
    // sink is still registered.
    auto attached = [] {
      std::lock_guard lg {g_server.pipe_mutex};
      return g_server.live != nullptr;
    };

    if (attached()) {
      BOOST_LOG(info) << "Caracal UI IPC: telling the settings window the host is going down"sv;
      try {
        caracal_bridge::raise_event(R"({"kind":"host_exiting"})");
      } catch (...) {
        // Shutdown does not get to fail over a courtesy message.
      }

      // Give the frame a moment to actually land. Tearing the pipe down
      // discards whatever the client has not read yet, so writing the event
      // and immediately disconnecting would deliver nothing on a machine that
      // scheduled the satellite a millisecond too late.
      //
      // It ends early when the satellite lets go of the pipe, and otherwise
      // when the deadline runs out, which is the usual case: the satellite
      // spends the next couple of seconds closing its window before it
      // disconnects. Four hundred milliseconds is far more than the reader
      // needs - it is parked in receive() and wakes on the frame - and little
      // enough that a wedged window cannot hold up a shutdown, a logoff or a
      // reboot. The service's own kill timer is not far behind us.
      const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
      while (attached() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }

    if (const auto *api = caracal_bridge::api()) {
      api->set_event_sink(nullptr, nullptr);
    }
    g_server.stop.store(true, std::memory_order_release);
    if (g_server.thread.joinable()) {
      g_server.thread.join();
    }
  }

  const caracal_host_api_t *connect(unsigned timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    do {
      g_client.pipe = make_client_pipe();
      if (g_client.pipe && g_client.pipe->is_connected()) {
        break;
      }
      g_client.pipe.reset();
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    } while (std::chrono::steady_clock::now() < deadline);

    if (!g_client.pipe) {
      BOOST_LOG(error) << "Caracal UI IPC: no host is listening on \\\\.\\pipe\\"sv << PIPE_NAME;
      return nullptr;
    }

    g_client.stop.store(false, std::memory_order_release);
    g_client.dead.store(false, std::memory_order_release);

    // A reconnect inherits whatever the last connection left behind. Answers
    // keyed by an id nobody is waiting for any more would sit in the map for
    // the life of the process, and the ids themselves keep counting up, so the
    // only thing to clear is the map.
    {
      std::lock_guard lg {g_client.wait_mutex};
      g_client.answers.clear();
    }

    try {
      g_client.reader = std::thread(client_reader_body);
    } catch (const std::exception &e) {
      BOOST_LOG(error) << "Caracal UI IPC: could not start the reader thread: "sv << e.what();
      g_client.pipe.reset();
      return nullptr;
    }

    fill_proxy_table();

    BOOST_LOG(info) << "Caracal UI IPC: attached to the host"sv;
    return &g_proxy;
  }

  void disconnect() {
    g_client.stop.store(true, std::memory_order_release);
    if (g_client.reader.joinable()) {
      g_client.reader.join();
    }
    // Under the send lock, so a call that is part way through writing finishes
    // with the pipe before it is destroyed. See call_host.
    std::lock_guard lg {g_client.send_mutex};
    if (g_client.pipe) {
      g_client.pipe->disconnect();
      g_client.pipe.reset();
    }
  }

  bool satellite_present() {
    // "Local\" is per-session on Windows, which is exactly the scope wanted:
    // one window per session, and two people logged on at once get one each.
    HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, L"Local\\CaracalUiPresent");
    if (!h) {
      return false;
    }
    CloseHandle(h);
    return true;
  }

  bool launch_satellite_here() {
    wchar_t exe[MAX_PATH] {};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
      return false;
    }
    std::wstring cmd = std::wstring {L"\""} + exe + L"\" --ui";

    STARTUPINFOW si {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi {};

    // No token juggling: the shortcut already runs as the person who clicked
    // it, in the session whose desktop they are looking at.
    if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
      return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
  }

  namespace {

    std::thread g_clipboard_thread;
    std::atomic<HWND> g_clipboard_window {nullptr};
    std::atomic<DWORD> g_clipboard_tid {0};
    /// Set as the thread's body returns, by any path, so a stop that finds no
    /// queue to post to can tell "not built yet" from "already gone".
    std::atomic<bool> g_clipboard_exited {false};

    LRESULT CALLBACK clipboard_window_proc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
      LRESULT handled = 0;
      if (platf::clipboard::handle_message(hwnd, msg, w, l, handled)) {
        return handled;
      }
      return DefWindowProcW(hwnd, msg, w, l);
    }

    /**
     * @brief A message-only window and its pump, for the clipboard.
     *
     * The clipboard belongs to a window and must be touched from that window's
     * thread. The settings window has a pump of its own, but it is managed code
     * and comes and goes with the user opening and closing it; the clipboard
     * has to outlive that. So this is a thread of its own with a window nobody
     * ever sees.
     */
    void clipboard_thread_body() {
      struct exit_flag_t {
        ~exit_flag_t() {
          g_clipboard_tid.store(0);
          g_clipboard_exited.store(true);
        }
      } exit_flag;

      WNDCLASSEXW cls {};
      cls.cbSize = sizeof(cls);
      cls.lpfnWndProc = clipboard_window_proc;
      cls.hInstance = GetModuleHandleW(nullptr);
      cls.lpszClassName = L"CaracalUiClipboard";
      RegisterClassExW(&cls);

      HWND window = CreateWindowExW(0, L"CaracalUiClipboard", L"", 0, 0, 0, 0, 0,
                                    HWND_MESSAGE, nullptr, cls.hInstance, nullptr);
      if (!window) {
        BOOST_LOG(error) << "Caracal UI: could not create the clipboard window"sv;
        return;
      }
      g_clipboard_window.store(window);
      g_clipboard_tid.store(GetCurrentThreadId());
      platf::clipboard::attach_window(window);

      // Anything noticed here goes up the pipe. The host owns the broker, the
      // sequence, and Crate; this process owns only the clipboard.
      platf::clipboard::set_publisher([](const std::string &json) {
        const auto *api = &g_proxy;
        if (api->clipboard_publish) {
          const char *reply = api->clipboard_publish(json.c_str());
          if (reply && api->string_free) {
            api->string_free(reply);
          }
        }
      });

      // And the other direction: a promise on the clipboard asking how far it
      // may read. Same pipe, same round trip, but from whichever thread is
      // serving a paste rather than from this one — `call_host` is safe to call
      // from several at once, and the answer is small however big the file is.
      // The bytes themselves never come through here: the host names the staged
      // file and this process, which runs as the logged-in user, reads it
      // directly. Base64 through a JSON pipe would have cost a third again in
      // size and every byte a parse.
      platf::clipboard::set_fetcher([](const std::string &transfer, std::uint64_t need) {
        platf::clipboard::fetch_answer_t answer;
        const auto *api = &g_proxy;
        if (!api->clipboard_publish) {
          return answer;
        }
        const nlohmann::json request {
          {"kind", "crate_fetch"},
          {"transfer", transfer},
          {"need", need}
        };
        const char *reply = api->clipboard_publish(request.dump().c_str());
        if (!reply) {
          return answer;
        }
        try {
          const auto parsed = nlohmann::json::parse(reply);
          if (parsed.is_object() && parsed.value("ok", false)) {
            answer.ok = true;
            answer.path = parsed.value("path", std::string {});
            answer.size = parsed.value("size", 0ull);
            answer.available = parsed.value("available", 0ull);
            answer.complete = parsed.value("complete", false);
          }
        } catch (...) {
          // A malformed answer is a dead host as far as a paste is concerned.
        }
        if (api->string_free) {
          api->string_free(reply);
        }
        return answer;
      });

      {
        DWORD session = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        wchar_t user[256] = L"?";
        DWORD user_length = 256;
        GetUserNameW(user, &user_length);
        // `user=` is the whole point of moving this process. SYSTEM cannot
        // marshal Explorer's OLE data object; the logged-in user can.
        BOOST_LOG(info) << "Caracal UI clipboard: session="sv << session
                        << " user="sv << utf_utils::to_utf8(user);
      }

      MSG msg;
      while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }

      platf::clipboard::attach_window(nullptr);
      platf::clipboard::set_publisher(nullptr);
      platf::clipboard::retire_promises();
      platf::clipboard::set_fetcher(nullptr);
      DestroyWindow(window);
      g_clipboard_window.store(nullptr);
    }

    void start_clipboard_owner() {
      if (g_clipboard_thread.joinable()) {
        return;
      }
      g_clipboard_exited.store(false);
      g_clipboard_thread = std::thread(clipboard_thread_body);
    }

    void stop_clipboard_owner() {
      if (!g_clipboard_thread.joinable()) {
        return;
      }
      // The thread has no message queue until it has made its window, and a quit
      // posted before that is lost, which left the join below waiting for a
      // loop that never heard it. So the post is retried until it lands or the
      // thread has gone (a failed window creation ends it without a loop).
      for (int attempt = 0; attempt < 500 && !g_clipboard_exited.load(); ++attempt) {
        const DWORD tid = g_clipboard_tid.load();
        if (tid && PostThreadMessageW(tid, WM_QUIT, 0, 0)) {
          break;
        }
        Sleep(10);
      }
      g_clipboard_thread.join();
    }

    /**
     * @brief Claims the clipboard commands the host sends.
     *
     * @return true when the message was one of ours and must not reach the
     *         managed UI, which has no idea the clipboard exists.
     */
    bool consume_clipboard_command(const std::string &text) {
      nlohmann::json msg;
      try {
        msg = nlohmann::json::parse(text);
      } catch (...) {
        return false;
      }
      if (!msg.is_object()) {
        return false;
      }
      const auto event = msg.value("event", std::string {});

      if (event == "clipboard_observe") {
        platf::clipboard::set_observing(msg.value("on", false));
        return true;
      }

      if (event == "clipboard_write") {
        const auto id = msg.value("id", 0ull);
        const auto kind = msg.value("kind", std::string {});
        auto payload = msg.value("payload", std::string {});
        auto answer = [id](bool ok) {
          const auto *api = &g_proxy;
          if (!api->clipboard_publish) {
            return;
          }
          nlohmann::json reply {{"kind", "write_result"}, {"id", id}, {"ok", ok}};
          const char *r = api->clipboard_publish(reply.dump().c_str());
          if (r && api->string_free) {
            api->string_free(r);
          }
        };
        BOOST_LOG(debug) << "Caracal UI: clipboard write "sv << id << " kind "sv << kind;
        if (kind == "promise") {
          // Handed over **whole and unparsed**. This used to pick three scalars
          // out of the payload and pass those, which stopped being enough the
          // moment a promise could describe a folder — the entries were simply
          // dropped here, and the clipboard code, which by then expected the
          // object, was handed a bare transfer id to parse as JSON. It failed,
          // and every promise reported "not applied" with nothing saying why.
          //
          // One string, parsed once, where it is used. This file is a transport
          // and has no business knowing what a promise is made of.
          platf::clipboard::write_promise(std::move(payload), answer);
        } else if (kind == "rich") {
          platf::clipboard::write_rich(std::move(payload), answer);
        } else {
          platf::clipboard::write_text(std::move(payload), answer);
        }
        return true;
      }

      return false;
    }

  }  // namespace

  int run_satellite() {
    // A log of its own, and not optional.
    //
    // This process has no console: it is a console-subsystem binary that frees
    // its console at startup so the logon entry does not leave a terminal on
    // the user's desktop. Boost.Log's default sink writes to that console, so
    // without a file every warning this process produces goes nowhere, and a
    // tray icon that does not respond becomes unexplainable from the outside.
    //
    // It goes under the user's own LOCALAPPDATA rather than beside the host's
    // log, because the host's log lives in Program Files, which the person
    // running the UI cannot write to.
    // **Claimed before the log is opened.** `logging::init` truncates, and this
    // process exits immediately when another satellite already owns the session
    // — so opening the log first would let a second satellite wipe the running
    // one's log on its way out.
    //
    // "Local\" is per-session, which is the scope wanted: one window per
    // session, and two people logged on at once get one each.
    HANDLE presence = CreateEventW(nullptr, TRUE, FALSE, L"Local\\CaracalUiPresent");
    if (presence && GetLastError() == ERROR_ALREADY_EXISTS) {
      CloseHandle(presence);
      return 0;
    }

    std::unique_ptr<logging::deinit_t> log_guard;
    try {
      std::filesystem::path log_path;
      // The wide variable, not getenv: the narrow one comes back in the ANSI
      // code page, which turns a profile folder with an accented letter in its
      // name into a path that does not exist.
      wchar_t local[MAX_PATH] = L"";
      const DWORD local_length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
      if (local_length > 0 && local_length < MAX_PATH) {
        log_path = std::filesystem::path {local} / L"Caracal";
        std::error_code ec;
        std::filesystem::create_directories(log_path, ec);
        log_path /= L"caracal-ui.log";
      } else {
        log_path = L"caracal-ui.log";
      }
      log_guard = logging::init(1, log_path);
    } catch (...) {
      // A UI that cannot open a log file still shows a window.
    }

    BOOST_LOG(info) << "Caracal UI: satellite starting"sv;

    // Before connect() spawns the reader thread and before the show handler is
    // registered, because both of those signal it.
    g_satellite_wake = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_satellite_wake) {
      BOOST_LOG(warning) << "Caracal UI: could not create the supervision wakeup event; "sv
                         << "the satellite will poll instead"sv;
    }

    // A satellite started at logon regularly beats the service's host to the
    // pipe, so waiting here is the normal path rather than an error path. The
    // wait is short because it no longer decides anything: whether the host
    // turns up in fifteen seconds or fifteen minutes, the window goes up and
    // says which of those is happening. Waiting a full minute with nothing on
    // screen is the one behaviour that helps nobody.
    const auto *api = connect(15000);
    bool attached = api != nullptr;

    if (!attached) {
      // Launching Caracal.exe has to feel like launching one application, so a
      // satellite that finds no host shows its window anyway and reports the
      // condition through the UI. Exiting with only a log line and an exit code
      // would look, from the outside, like a Start Menu entry that does nothing
      // at all.
      //
      // What it deliberately does not do is start a host itself. The host runs
      // as SYSTEM in the console session, spawned there by the service,
      // because that is the only session whose desktop capture can read. This
      // process is the logged-on user, unelevated, in whichever session they
      // happen to be in; anything it started would be the wrong account in the
      // wrong session, would capture nothing, and would collide with the real
      // host the moment the service brought one up. The fix for a missing host
      // is starting or repairing the service, which needs elevation and is the
      // user's call to make, so the honest thing is to say so and keep
      // reattaching until one appears.
      BOOST_LOG(warning) << "Caracal UI: no host is running yet. Is the Caracal service started?"sv;
      fill_proxy_table();
      g_client.dead.store(true, std::memory_order_release);
      api = &g_proxy;
    }

    // Before start(), because start() is what creates the named event a Start
    // Menu click signals and spawns the thread that waits on it.
    caracal_ui::set_show_handler(deliver_show_to_window);

    // Before the window: the clipboard has to survive the user closing the
    // settings window, and it is the reason this process matters to a stream.
    start_clipboard_owner();

    if (!caracal_ui::start(api)) {
      BOOST_LOG(error) << "Caracal UI: the settings window would not start"sv;
      // The clipboard thread is already running, and a joinable std::thread
      // destroyed at exit is std::terminate: the process would end with an
      // abort instead of this function's exit code.
      stop_clipboard_owner();
      disconnect();
      if (presence) {
        CloseHandle(presence);
      }
      return 1;
    }

    // Watching the window alone is not enough. The window stays open when the
    // host underneath it dies, and every call through the proxy then fails
    // quietly, which the user experiences as a window that has stopped
    // working for no stated reason. So the pipe is watched too, and the two
    // ways it can end are kept apart: the host saying it is going down, which
    // means close, and the pipe simply vanishing, which means hold the window
    // and keep trying.
    // Whether the UI has been told about a detached bridge. True to begin with
    // when the bridge is up, because there is nothing to tell it.
    bool announced = attached;
    auto backoff = std::chrono::milliseconds(1000);
    auto next_attempt = std::chrono::steady_clock::now();

    while (caracal_ui::running()) {
      if (g_satellite_wake) {
        WaitForSingleObject(g_satellite_wake, SATELLITE_IDLE_WAIT_MS);
        // Cleared before the conditions are read, so a signal that arrives during
        // this pass is kept and wakes the next one rather than being swallowed.
        ResetEvent(g_satellite_wake);
      } else {
        Sleep(SATELLITE_IDLE_WAIT_MS);
      }

      // A click that landed before the window had a sink. Drained here rather
      // than in the show-UI thread, which has already returned to its wait.
      if (g_show_pending.load(std::memory_order_acquire) && sink_registered()
          && g_show_pending.exchange(false, std::memory_order_acq_rel)) {
        raise_local_event(R"({"event":"show_ui"})");
      }

      if (attached && g_client.dead.load(std::memory_order_acquire)) {
        attached = false;

        if (g_client.host_exiting.load(std::memory_order_acquire)) {
          // The host asked for this on its way out. Nothing to reattach to and
          // nothing to report: the product is quitting, and the window goes
          // with it.
          BOOST_LOG(info) << "Caracal UI: the host has shut down; closing the settings window"sv;
          break;
        }

        BOOST_LOG(warning) << "Caracal UI: the bridge dropped; holding the window and trying to reattach"sv;
        disconnect();
        announced = false;
        backoff = std::chrono::milliseconds(1000);
        next_attempt = std::chrono::steady_clock::now();
      }

      if (attached) {
        continue;
      }

      // Deferred until there is somewhere to send it. A satellite that started
      // with no host reaches here before managed code has registered its sink,
      // and an event raised at a null sink is an event nobody ever hears.
      if (!announced && sink_registered()) {
        raise_local_event(R"({"kind":"bridge_detached"})");
        announced = true;
      }

      if (std::chrono::steady_clock::now() < next_attempt) {
        continue;
      }

      if (connect(0)) {
        // g_proxy has not moved, and neither has the sink managed code
        // registered through it, so there is nothing to hand back to the UI.
        // It is told the bridge is up and refreshes itself.
        attached = true;
        announced = true;
        backoff = std::chrono::milliseconds(1000);
        raise_local_event(R"({"kind":"bridge_attached"})");
      } else {
        // Backing off rather than hammering, because a host that is not coming
        // back for an hour would otherwise cost a connect attempt and a log
        // line every quarter of a second for that hour.
        next_attempt = std::chrono::steady_clock::now() + backoff;
        backoff *= 2;
        if (backoff > std::chrono::milliseconds(15000)) {
          backoff = std::chrono::milliseconds(15000);
        }
      }
    }

    stop_clipboard_owner();
    caracal_ui::stop();
    disconnect();
    if (g_satellite_wake) {
      CloseHandle(g_satellite_wake);
      g_satellite_wake = nullptr;
    }
    if (presence) {
      CloseHandle(presence);
    }
    return 0;
  }

}  // namespace caracal_ui_ipc

#endif  // _WIN32
