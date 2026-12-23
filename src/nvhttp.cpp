/**
 * @file src/nvhttp.cpp
 * @brief Definitions for the nvhttp (GameStream) server.
 */
// macros
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <format>
#include <future>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#ifdef _WIN32
  #include <io.h>
#else
  #include <unistd.h>
#endif

// lib includes
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/context_base.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <Simple-Web-Server/server_http.hpp>

// local includes
#include "caracal_bridge.h"
#include "clipboard.h"
#include "crate.h"
#include "config.h"
#include "config_schema.h"
#include "display_device.h"
#include "display_helper_integration.h"
#include "file_handler.h"
#include "framegen_policy.h"
#include "globals.h"
#include "host_config.h"
#include "httpcommon.h"
#include "jumpstart.h"
#include "legacy_pairing.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "stream_commands.h"
#include "rtsp.h"
#include "system_tray.h"
#include "utility.h"
#include "uuid.h"
#include "video.h"

#ifdef _WIN32
  #include "platform/windows/color_profile_mirror.h"
  #include "platform/windows/display_helper_request_helpers.h"
  #include "platform/windows/misc.h"
  #include "platform/windows/virtual_display.h"
#endif

using namespace std::literals;

namespace nvhttp {

  static constexpr std::string_view EMPTY_PROPERTY_TREE_ERROR_MSG = "Property tree is empty. Probably, control flow got interrupted by an unexpected C++ exception. This is a bug in Caracal. Moonlight-qt will report Malformed XML (missing root element)."sv;

  namespace fs = std::filesystem;
  namespace pt = boost::property_tree;

  /**
   * @brief Reports when the HTTPS event thread stops running.
   *
   * Every route, TLS handshake, timeout and response write shares one thread,
   * so anything that blocks it stops all of them. It has gone quiet for about
   * 36 seconds after a client's network went away: a launch sent over the
   * client's new route finished TCP in 7 ms and then waited 24 seconds for the
   * TLS handshake, and nothing in the log said what the thread was doing. A
   * join is ruled out: `stream::session::join` aborts the process after ten
   * seconds, and it did not.
   *
   * This posts a probe to the thread every half second. When one waits past
   * `threshold`, the log names the route the thread is inside, or says it is
   * inside none, which leaves asio's own completion work. A second line gives
   * the total once the thread runs again. `launch` and `resume` legitimately
   * hold the thread for two to four seconds while they prepare the display,
   * which is why the threshold sits above that.
   */
  class event_thread_watch_t {
  public:
    static constexpr auto threshold = std::chrono::seconds {5};

    void start(std::shared_ptr<boost::asio::io_context> io) {
      if (worker.joinable() || !io) {
        return;
      }
      worker = std::jthread([this, io = std::move(io)](std::stop_token stop) {
        platf::set_thread_name("nvhttp::watch");
        run(stop, *io);
      });
    }

    /// On the event thread, as a route handler begins.
    void enter(std::string label) {
      std::lock_guard lock {mutex};
      current = std::move(label);
      entered = std::chrono::steady_clock::now();
    }

    /// On the event thread, as the handler returns.
    void leave() {
      std::lock_guard lock {mutex};
      current.clear();
    }

  private:
    static long long ms(std::chrono::steady_clock::duration duration) {
      return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
    }

    bool sleep_for(std::stop_token &stop, std::chrono::milliseconds duration) {
      std::unique_lock lock {sleep_mutex};
      wake.wait_for(lock, stop, duration, [] { return false; });
      return !stop.stop_requested();
    }

    std::string describe() {
      std::lock_guard lock {mutex};
      if (current.empty()) {
        return "no route handler"s;
      }
      return current + " (entered "s + std::to_string(ms(std::chrono::steady_clock::now() - entered)) + " ms ago)"s;
    }

    void run(std::stop_token stop, boost::asio::io_context &io) {
      while (!stop.stop_requested() && !io.stopped()) {
        auto answered = std::make_shared<std::atomic_bool>(false);
        const auto posted = std::chrono::steady_clock::now();
        boost::asio::post(io, [answered] {
          answered->store(true, std::memory_order_release);
        });

        std::string reported;
        auto last_wake = posted;
        while (!answered->load(std::memory_order_acquire)) {
          if (!sleep_for(stop, 100ms) || io.stopped()) {
            return;
          }
          const auto now = std::chrono::steady_clock::now();
          const auto slept = now - last_wake;
          last_wake = now;
          // A 100 ms sleep that took a second or more means this thread was
          // not scheduled either: the process or the machine stalled, and the
          // event thread is not the one to blame for it.
          if (slept >= 1s) {
            BOOST_LOG(warning) << "Caracal was not scheduled for about "sv << ms(slept)
                               << " ms (the HTTPS watch overslept too); not an HTTPS thread stall"sv;
            break;
          }
          if (answered->load(std::memory_order_acquire)) {
            break;
          }
          const auto waited = now - posted;
          if (reported.empty() && waited >= threshold) {
            reported = describe();
            BOOST_LOG(warning) << "HTTPS event thread has not run for "sv << ms(waited) << " ms; it is inside "sv << reported;
          }
        }
        if (!reported.empty()) {
          BOOST_LOG(warning) << "HTTPS event thread ran again after "sv << ms(std::chrono::steady_clock::now() - posted)
                             << " ms; it had been inside "sv << reported;
        }

        if (!sleep_for(stop, 500ms)) {
          return;
        }
      }
    }

    std::mutex mutex;
    std::string current;
    std::chrono::steady_clock::time_point entered;
    std::mutex sleep_mutex;
    std::condition_variable_any wake;
    /// Last, so it is stopped and joined before the state it reads goes.
    std::jthread worker;
  };

  /**
   * @brief HTTPS server backend that records the optional client certificate
   * for each request. Pairing routes accept no certificate; paired routes
   * require one already present in Caracal's client store.
   */
  class SunshineHTTPSServer: public SimpleWeb::ServerBase<SunshineHTTPS> {
  public:
    using request_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Request>;

    /**
     * @brief Initialize the HTTPS server with Sunshine's certificate and key files.
     *
     * @param certification_file Path to the server certificate file.
     * @param private_key_file Path to the matching private key file.
     */
    SunshineHTTPSServer(const std::string &certification_file, const std::string &private_key_file):
        ServerBase<SunshineHTTPS>::ServerBase(443),
        context(boost::asio::ssl::context::tls_server) {
      // Disabling TLS 1.0 and 1.1 (see RFC 8996)
      context.set_options(boost::asio::ssl::context::no_tlsv1);
      context.set_options(boost::asio::ssl::context::no_tlsv1_1);
      context.use_certificate_chain_file(certification_file);
      context.use_private_key_file(private_key_file, boost::asio::ssl::context::pem);
    }

    std::function<std::string(SSL *)> identify_client;  ///< Returns an authorized client certificate, or an empty string.

    /**
     * @brief Return the authorized certificate recorded for this request.
     */
    std::string authenticated_client(const request_t &request) {
      std::lock_guard lock {request_identities_mutex};
      const auto found = request_identities.find(endpoint_key(request));
      if (found == request_identities.end()) {
        return {};
      }
      return found->second;
    }

    /**
     * @brief Wrap every registered route so the event-thread watch can name
     * the one holding the thread. Call once, after the last route is added.
     */
    void watch_routes() {
      auto wrap = [this](std::string label, auto &handler) {
        handler = [this, label = std::move(label), inner = std::move(handler)](auto response, auto request) {
          event_watch.enter(label + " from "s + request->remote_endpoint().address().to_string());
          auto left = util::fail_guard([this]() {
            event_watch.leave();
          });
          inner(std::move(response), std::move(request));
        };
      };
      for (auto &[path, methods] : resource) {
        for (auto &[method, handler] : methods) {
          wrap(method + " "s + path.str, handler);
        }
      }
      for (auto &[method, handler] : default_resource) {
        wrap(method + " (no route)"s, handler);
      }
    }

  protected:
    boost::asio::ssl::context context;  ///< TLS server context configured with Sunshine's certificate and protocol policy.
    event_thread_watch_t event_watch;  ///< Reports a stalled event thread; started once the server is bound.

    static constexpr std::size_t MAX_REMEMBERED_CONNECTIONS = 4096;
    std::mutex request_identities_mutex;
    std::unordered_map<std::string, std::string> request_identities;
    std::deque<std::string> request_identity_order;

    std::string endpoint_key(const request_t &request) const {
      const auto endpoint = request->remote_endpoint();
      return endpoint.address().to_string() + ":" + std::to_string(endpoint.port());
    }

    void remember_client(const request_t &request, std::string certificate) {
      std::lock_guard lock {request_identities_mutex};
      auto key = endpoint_key(request);
      if (!request_identities.contains(key)) {
        request_identity_order.emplace_back(key);
      }
      request_identities.insert_or_assign(std::move(key), std::move(certificate));
      while (request_identity_order.size() > MAX_REMEMBERED_CONNECTIONS) {
        request_identities.erase(request_identity_order.front());
        request_identity_order.pop_front();
      }
    }

    /**
     * @brief Enable client-certificate verification after the listening socket is bound.
     */
    void after_bind() override {
      // `start` has made the io_context by now and runs it right after this.
      event_watch.start(io_service);
      if (identify_client) {
        context.set_verify_mode(boost::asio::ssl::verify_peer | boost::asio::ssl::verify_client_once);
        context.set_verify_callback([](int verified, boost::asio::ssl::verify_context &ctx) {
          // Stored-certificate authorization is done after the handshake.
          // Accepting the self-signed certificate here lets pairing and paired
          // requests share one TLS listener.
          return 1;
        });
      }
    }

    // This is Server<HTTPS>::accept() with SSL validation support added
    /**
     * @brief Accept a pending connection and arm the server for the next client.
     */
    void accept() override {
      auto connection = create_connection(*io_service, context);

      acceptor->async_accept(connection->socket->lowest_layer(), [this, connection](const SimpleWeb::error_code &ec) {
        auto lock = connection->handler_runner->continue_lock();
        if (!lock) {
          return;
        }

        if (ec != SimpleWeb::error::operation_aborted) {
          this->accept();
        }

        auto session = std::make_shared<Session>(config.max_request_streambuf_size, connection);

        if (!ec) {
          boost::asio::ip::tcp::no_delay option(true);
          SimpleWeb::error_code ec;
          session->connection->socket->lowest_layer().set_option(option, ec);

          // Taken now: a timed-out handshake has closed the socket by the
          // time its handler runs.
          SimpleWeb::error_code endpoint_ec;
          const auto peer = session->connection->socket->lowest_layer().remote_endpoint(endpoint_ec);
          auto from = endpoint_ec ? "an unknown address"s : peer.address().to_string();

          session->connection->set_timeout(config.timeout_request);
          session->connection->socket->async_handshake(boost::asio::ssl::stream_base::server, [this, session, from = std::move(from)](const SimpleWeb::error_code &ec) {
            session->connection->cancel_timeout();
            auto lock = session->connection->handler_runner->continue_lock();
            if (!lock) {
              return;
            }
            if (!ec) {
              auto certificate = identify_client
                ? identify_client(session->connection->socket->native_handle())
                : std::string {};
              remember_client(session->request, std::move(certificate));
              this->read(session);
              return;
            }
            // The request timer cancels a handshake that runs too long, which
            // arrives here as operation_aborted.
            if (ec == SimpleWeb::error::operation_aborted) {
              BOOST_LOG(warning) << "TLS handshake from "sv << from << " timed out"sv;
            } else {
              BOOST_LOG(debug) << "TLS handshake from "sv << from << " failed: "sv << ec.message();
            }
            if (this->on_error) {
              this->on_error(session->request, ec);
            }
          });
        } else if (this->on_error) {
          this->on_error(session->request, ec);
        }
      });
    }
  };

  /**
   * @brief HTTPS server type used for GameStream endpoints requiring TLS.
   */
  using https_server_t = SunshineHTTPSServer;
  /**
   * @brief Internal HTTPS credential paths for the configuration server.
   */
  struct conf_intern_t {
    std::string servercert;  ///< Server certificate PEM string.
    std::string pkey;  ///< Private key PEM string or path.
  } conf_intern;  ///< TLS credential paths loaded from Sunshine's runtime configuration.

  /**
   * @brief Certificate entry associated with a client name and UUID.
   */
  struct named_cert_t {
    std::string name;  ///< Human-readable name for this item.
    std::string uuid;  ///< Persistent Moonlight client UUID associated with the certificate.
    std::string cert;  ///< Certificate PEM string or path.
    bool enabled = true;  ///< Whether this persisted client entry may connect.
    std::int64_t paired_at = 0;  ///< Unix seconds when the client was paired; 0 for entries persisted before this was tracked.
  };

  /**
   * @brief Persisted pairing data for one Moonlight client.
   */
  struct client_t {
    std::vector<named_cert_t> named_devices;  ///< Persisted Moonlight clients allowed to pair or reconnect.
  };

  // uniqueID, session
  std::unordered_map<std::string, pair_session_t> map_id_sess;  ///< Pairing sessions keyed by temporary unique ID.

  /**
   * @brief Guards map_id_sess and the parked pairing responses inside it.
   *
   * TLS handlers, the console PIN reader, and the in-process UI all access
   * pairing state. The UI reads it on a timer while somebody types, so every
   * access is serialized here.
   *
   * Lock order is pairing_mutex before trust_mutex, never the reverse: the
   * pairing handshake finishes by calling add_authorized_client, which takes
   * trust_mutex, while nothing that holds trust_mutex touches a pairing
   * session.
   */
  std::mutex pairing_mutex;

  /**
   * @brief How long a pairing session waits before it is given up on.
   *
   * Long enough to walk to the other machine and read a PIN off it, short
   * enough that an abandoned attempt does not sit in the map collecting
   * PINs meant for somebody else.
   */
  constexpr std::chrono::seconds PAIR_SESSION_TIMEOUT {120};

  /**
   * @brief The most hex digits a pairing request may carry for the client certificate.
   *
   * A certificate is a couple of kilobytes of PEM. `getservercert` needs neither a certificate nor
   * a PIN, so anybody who can reach the port can send it, and a parked session keeps its
   * certificate for PAIR_SESSION_TIMEOUT. Matches the cap the jumpstart routes use.
   */
  constexpr std::size_t MAX_PAIRING_CERT_HEX = 16384;

  // Caracal: the pairing PIN stays at Moonlight's four digits, so the
  // entropy floor is enforced by rate instead of length. Failed attempts are
  // counted in a sliding window; once the limit is hit, new pairing sessions
  // are refused until the oldest failure ages out. Both numbers are config
  // keys, pair_attempt_limit and pair_lockout_minutes.
  std::mutex pair_failure_mutex;  ///< Guards pair_failure_times.
  std::deque<std::chrono::steady_clock::time_point> pair_failure_times;  ///< Timestamps of recent failed pairing attempts.
  std::atomic<bool> console_pin_active {false};  ///< Whether the console PIN reader thread is running.

  /**
   * @brief How many wrong PINs are tolerated inside the window.
   * @return The configured limit, never below one.
   */
  std::size_t pair_attempt_limit() {
    return static_cast<std::size_t>(std::max(1, config::nvhttp.pair_attempt_limit));
  }

  /**
   * @brief How long failures are remembered for.
   * @return The configured window, never below a minute.
   */
  std::chrono::minutes pair_failure_window() {
    return std::chrono::minutes {std::max(1, config::nvhttp.pair_lockout_minutes)};
  }

  /**
   * @brief Drop failures that have aged out of the window.
   *
   * @param now Reference time to age against.
   * @note Caller must hold pair_failure_mutex.
   */
  void prune_pair_failures(std::chrono::steady_clock::time_point now) {
    const auto cutoff = now - pair_failure_window();
    while (!pair_failure_times.empty() && pair_failure_times.front() < cutoff) {
      pair_failure_times.pop_front();
    }
  }

  /**
   * @brief Record a failed pairing attempt for rate limiting.
   */
  void note_pair_failure() {
    std::lock_guard lg {pair_failure_mutex};
    const auto now = std::chrono::steady_clock::now();
    prune_pair_failures(now);
    pair_failure_times.push_back(now);
    while (pair_failure_times.size() > pair_attempt_limit()) {
      pair_failure_times.pop_front();
    }
  }

  /**
   * @brief Forget recorded pairing failures after a successful pairing.
   */
  void clear_pair_failures() {
    std::lock_guard lg {pair_failure_mutex};
    pair_failure_times.clear();
  }

  /**
   * @brief Check whether new pairing attempts are locked out by recent failures.
   * @return `true` when new pairing attempts must be refused.
   */
  bool pair_locked_out() {
    std::lock_guard lg {pair_failure_mutex};
    prune_pair_failures(std::chrono::steady_clock::now());
    return pair_failure_times.size() >= pair_attempt_limit();
  }

  /**
   * @brief How long until the rate limit lets pairing through again.
   * @return Seconds to wait, or zero when pairing is not locked out.
   */
  int pair_retry_after_seconds() {
    std::lock_guard lg {pair_failure_mutex};
    const auto now = std::chrono::steady_clock::now();
    prune_pair_failures(now);
    if (pair_failure_times.size() < pair_attempt_limit()) {
      return 0;
    }
    const auto clears_at = pair_failure_times.front() + pair_failure_window();
    const auto remaining = std::chrono::duration_cast<std::chrono::seconds>(clears_at - now).count();
    return remaining > 0 ? static_cast<int>(remaining) : 1;
  }

  /**
   * @brief How many failures are currently counted against the limit.
   * @return Size of the pruned failure window.
   */
  std::size_t pair_failure_count() {
    std::lock_guard lg {pair_failure_mutex};
    prune_pair_failures(std::chrono::steady_clock::now());
    return pair_failure_times.size();
  }

  /**
   * @brief Events queued while pairing_mutex is held, raised once it is not.
   *
   * No host lock is held across a call into the UI's event sink. Thread-local
   * because every producer queues and flushes on its own thread.
   */
  thread_local std::vector<std::string> deferred_ui_events;

  /**
   * @brief Queue an event for the UI, to be raised after the lock is dropped.
   * @param event Event object to send.
   */
  void queue_ui_event(nlohmann::json event) {
    try {
      deferred_ui_events.push_back(event.dump());
    } catch (...) {
    }
  }

  /**
   * @brief Raise everything queue_ui_event collected on this thread.
   */
  void flush_ui_events() {
    if (deferred_ui_events.empty()) {
      return;
    }
    auto pending = std::move(deferred_ui_events);
    deferred_ui_events.clear();
    for (const auto &event : pending) {
      caracal_bridge::raise_event(event);
    }
  }
  client_t client_root;  ///< In-memory representation of the paired-client database.

  /**
   * @brief Guards the paired-client database.
   *
   * TLS authentication, pairing, jumpstart, and the in-process UI all read or
   * write this state. Held by the public entry points only. save_state, load_state and
   * is_client_enabled assume the caller already holds it.
   */
  std::mutex trust_mutex;

  std::atomic<uint32_t> session_id_counter;  ///< Monotonic counter used to allocate GameStream session IDs.

  /**
   * @brief Case-insensitive map used for HTTP headers and query parameters.
   */
  using args_t = SimpleWeb::CaseInsensitiveMultimap;
  /**
   * @brief Shared HTTPS response object passed to GameStream handlers.
   */
  using resp_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Response>;
  /**
   * @brief Shared HTTPS request object received by GameStream handlers.
   */
  using req_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Request>;
  /**
   * @brief Refuse a paired-only route without a stored client certificate.
   */
  void unauthorized(resp_https_t response, req_https_t request) {
    BOOST_LOG(warning) << "Refused "sv << request->path << " from "sv << request->remote_endpoint().address().to_string()
                       << ": the client is not paired or is disabled (401)"sv;
    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 401);
    tree.put("root.<xmlattr>.query", request->path);
    tree.put("root.<xmlattr>.status_message", "The client is not paired or is disabled.");

    std::ostringstream data;
    pt::write_xml(data, tree);
    response->write(data.str());
    response->close_connection_after_response = true;
  }

  bool is_client_enabled(const std::string_view cert_pem);

  /**
   * @brief Whether a certificate that passed the TLS handshake is still paired and enabled.
   *
   * @param certificate PEM certificate the handshake matched to this connection.
   * @return `true` while the device is on the paired list and turned on.
   */
  bool client_still_trusted(const std::string &certificate) {
    std::lock_guard lock {trust_mutex};
    return is_client_enabled(certificate);
  }

  /**
   * @brief Wrap a route with exact stored-certificate authorization.
   */
  template<class Handler>
  auto require_paired_client(https_server_t &server, Handler handler) {
    return [&server, handler = std::move(handler)](resp_https_t response, req_https_t request) mutable {
      auto certificate = server.authenticated_client(request);
      // The handshake matched this certificate once, when the connection opened. A connection that
      // stays open (Crate keeps its range connections up) would go on being served after the device
      // was unpaired or turned off, so the list is consulted again for every request.
      if (!certificate.empty() && !client_still_trusted(certificate)) {
        certificate.clear();
      }
      if (certificate.empty()) {
        unauthorized(response, request);
        return;
      }
      handler(response, request, certificate);
    };
  }

  /**
   * @brief Certificate operations supported by the pairing API.
   */
  enum class op_e {
    ADD,  ///< Add certificate
    REMOVE  ///< Remove certificate
  };

  /**
   * @brief Read a named query argument from the HTTP request map.
   *
   * @param args Parsed query-string argument map.
   * @param name Query parameter name to read.
   * @param default_value Value returned when the parameter is absent.
   * @return Query parameter value, default value, or an empty string.
   */
  std::string get_arg(const args_t &args, const char *name, const char *default_value = nullptr) {
    auto it = args.find(name);
    if (it == std::end(args)) {
      if (default_value != nullptr) {
        return std::string(default_value);
      }

      throw std::out_of_range(name);
    }
    return it->second;
  }

  /**
   * @brief Persist the current state to its backing store.
   */
  void save_state() {
    pt::ptree root;

    if (fs::exists(config::nvhttp.file_state)) {
      try {
        pt::read_json(config::nvhttp.file_state, root);
      } catch (std::exception &e) {
        BOOST_LOG(error) << "Couldn't read "sv << config::nvhttp.file_state << ": "sv << e.what();
        return;
      }
    }

    root.erase("root"s);

    root.put("root.uniqueid", http::unique_id);
    client_t &client = client_root;
    pt::ptree node;

    pt::ptree named_cert_nodes;
    for (auto &named_cert : client.named_devices) {
      pt::ptree named_cert_node;
      named_cert_node.put("name"s, named_cert.name);
      named_cert_node.put("cert"s, named_cert.cert);
      named_cert_node.put("uuid"s, named_cert.uuid);
      named_cert_node.put("enabled"s, named_cert.enabled);
      named_cert_node.put("paired_at"s, named_cert.paired_at);
      named_cert_nodes.push_back(std::make_pair(""s, named_cert_node));
    }
    root.add_child("root.named_devices"s, named_cert_nodes);

    try {
      pt::write_json(config::nvhttp.file_state, root);
    } catch (std::exception &e) {
      BOOST_LOG(error) << "Couldn't write "sv << config::nvhttp.file_state << ": "sv << e.what();
      return;
    }
  }

  /**
   * @brief Load state from its backing store.
   */
  void load_state() {
    if (!fs::exists(config::nvhttp.file_state)) {
      BOOST_LOG(info) << "File "sv << config::nvhttp.file_state << " doesn't exist"sv;
      http::unique_id = uuid_util::uuid_t::generate().string();
      return;
    }

    pt::ptree tree;
    try {
      pt::read_json(config::nvhttp.file_state, tree);
    } catch (std::exception &e) {
      BOOST_LOG(error) << "Couldn't read "sv << config::nvhttp.file_state << ": "sv << e.what();

      return;
    }

    auto unique_id_p = tree.get_optional<std::string>("root.uniqueid");
    if (!unique_id_p) {
      // This file doesn't contain moonlight credentials
      http::unique_id = uuid_util::uuid_t::generate().string();
      return;
    }
    http::unique_id = std::move(*unique_id_p);

    auto root = tree.get_child("root");
    client_t client;

    // Import from old format
    if (root.get_child_optional("devices")) {
      auto device_nodes = root.get_child("devices");
      for (auto &[_, device_node] : device_nodes) {
        auto uniqID = device_node.get<std::string>("uniqueid");

        if (device_node.count("certs")) {
          for (auto &[_, el] : device_node.get_child("certs")) {
            named_cert_t named_cert;
            named_cert.name = ""s;
            named_cert.cert = el.get_value<std::string>();
            named_cert.uuid = uuid_util::uuid_t::generate().string();
            client.named_devices.emplace_back(named_cert);
          }
        }
      }
    }

    if (root.count("named_devices")) {
      for (auto &[_, el] : root.get_child("named_devices")) {
        named_cert_t named_cert;
        named_cert.name = el.get_child("name").get_value<std::string>();
        named_cert.cert = el.get_child("cert").get_value<std::string>();
        named_cert.uuid = el.get_child("uuid").get_value<std::string>();
        named_cert.enabled = el.get<bool>("enabled", true);
        named_cert.paired_at = el.get<std::int64_t>("paired_at", 0);
        client.named_devices.emplace_back(named_cert);
      }
    }

    client_root = client;
  }

  /**
   * @brief Drop the pairing rows the Caracal app used to create for itself.
   *
   * Until the app moved in-process it configured this host by pairing with it
   * as if it were a remote Moonlight client, so every launch that found its
   * credential missing appended another fully trusted device. Those rows are
   * not devices: the private keys behind them are gone, nothing will ever
   * present them again, and each one is a certificate that would pass
   * /launch if it were not.
   *
   * legacy_pairing::is_self_pairing holds the match, and it is deliberately
   * narrow: see that file for why name alone is not enough. Every removal is
   * logged with its uuid and fingerprint.
   *
   * Caller must hold trust_mutex. A no-op on a fresh install.
   *
   * @return Number of rows removed.
   */
  std::size_t remove_legacy_self_pairings() {
    auto &devices = client_root.named_devices;
    std::size_t removed = 0;
    for (auto it = devices.begin(); it != devices.end();) {
      if (!legacy_pairing::is_self_pairing(it->name, it->cert)) {
        ++it;
        continue;
      }
      BOOST_LOG(info) << "Removing a pairing the Caracal app made with itself: "sv << it->name
                      << " ("sv << it->uuid << ", fingerprint "sv << jumpstart::cert_fingerprint(it->cert) << ')';
      it = devices.erase(it);
      ++removed;
    }

    if (removed > 0) {
      save_state();
      load_state();
      BOOST_LOG(info) << "Removed "sv << removed << " leftover pairing(s) from the old Caracal app. "sv
                      << "The app configures this host directly now and is no longer a paired client."sv;
    }
    return removed;
  }

  /**
   * @brief Add authorized client data.
   *
   * @param name Human-readable name to assign.
   * @param cert Certificate data or object used by the operation.
   */
  void add_authorized_client(const std::string &name, std::string &&cert) {
    std::lock_guard lg {trust_mutex};
    client_t &client = client_root;
    named_cert_t named_cert;
    named_cert.name = name;
    named_cert.cert = std::move(cert);
    named_cert.uuid = uuid_util::uuid_t::generate().string();
    named_cert.paired_at = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    client.named_devices.emplace_back(named_cert);

    if (!config::sunshine.flags[config::flag::FRESH_STATE]) {
      save_state();
    }
  }

  // Windows' SDR-content-brightness slider runs 80 to 480 nits. 80 is also
  // scRGB reference white, below which nothing is representable, and the slider
  // moves in steps of 4.
  constexpr int MIN_SDR_WHITE_NITS = 80;
  constexpr int MAX_SDR_WHITE_NITS = 480;

  /**
   * @brief Read the client's SDR reference white from the launch query.
   *
   * Only HDR streams carry this value. A missing, invalid or out-of-range
   * value returns zero so the host can use its default.
   *
   * The digits are checked before parsing because `util::from_view` does not
   * validate. Fed a non-numeric string it does character arithmetic and returns
   * a confident, meaningless number rather than failing, and this value ends up
   * changing a user-visible Windows setting.
   *
   * @param args The launch query arguments.
   * @param enable_hdr Whether this session requested HDR.
   * @return The requested level in nits, or 0 when there is nothing to honour.
   */
  int parse_sdr_white_nits(const args_t &args, bool enable_hdr) {
    if (!enable_hdr) {
      return 0;
    }
    if (!config::video.caracal_color) {
      // The host half of Caracal Color is off: the white pin and the profile
      // mirror are one feature, and zero is the value every consumer reads as
      // "leave Windows alone".
      return 0;
    }

    const std::string raw = get_arg(args, "caracalSdrWhiteNits", "0");
    if (raw.empty() || raw.find_first_not_of("0123456789") != std::string::npos) {
      if (!raw.empty() && raw != "0") {
        BOOST_LOG(warning) << "Ignoring non-numeric caracalSdrWhiteNits: "sv << raw;
      }
      return 0;
    }

    const auto parsed = util::from_view(raw);
    if (parsed <= 0) {
      return 0;
    }

    const int nits = static_cast<int>(std::min<std::int64_t>(parsed, MAX_SDR_WHITE_NITS));
    return std::max(nits, MIN_SDR_WHITE_NITS);
  }

  /**
   * @brief Create launch session.
   *
   * @param host_audio Host audio.
   * @param args Arguments forwarded to the callable or parser.
   * @return Constructed launch session object.
   */
  std::shared_ptr<rtsp_stream::launch_session_t> make_launch_session(
    bool host_audio, const args_t &args, const std::string &client_certificate) {
    auto launch_session = std::make_shared<rtsp_stream::launch_session_t>();

    launch_session->id = ++session_id_counter;

    auto rikey = util::from_hex_vec(get_arg(args, "rikey"), true);
    std::copy(rikey.cbegin(), rikey.cend(), std::back_inserter(launch_session->gcm_key));

    launch_session->host_audio = host_audio;
    std::stringstream mode = std::stringstream(get_arg(args, "mode", "0x0x0"));
    // Split mode by the char "x", to populate width/height/fps
    int x = 0;
    std::string segment;
    while (std::getline(mode, segment, 'x')) {
      if (x == 0) {
        launch_session->width = atoi(segment.c_str());
      }
      if (x == 1) {
        launch_session->height = atoi(segment.c_str());
      }
      if (x == 2) {
        launch_session->fps = atoi(segment.c_str());
      }
      x++;
    }
    launch_session->unique_id = (get_arg(args, "uniqueid", "unknown"));
    launch_session->enable_sops = util::from_view(get_arg(args, "sops", "0"));
    launch_session->surround_info = (int) util::from_view(get_arg(args, "surroundAudioInfo", "196610"));
    launch_session->surround_params = (get_arg(args, "surroundParams", ""));
    launch_session->continuous_audio = util::from_view(get_arg(args, "continuousAudio", "0"));
    launch_session->gcmap = (int) util::from_view(get_arg(args, "gcmap", "0"));
    launch_session->enable_hdr = util::from_view(get_arg(args, "hdrMode", "0"));
    launch_session->sdr_white_nits = parse_sdr_white_nits(args, launch_session->enable_hdr);

    // Encrypted RTSP is enabled with client reported corever >= 1
    auto corever = util::from_view(get_arg(args, "corever", "0"));
    if (corever >= 1) {
      launch_session->rtsp_cipher = crypto::cipher::gcm_t {
        launch_session->gcm_key,
        false
      };
      launch_session->rtsp_iv_counter = 0;
    }
    launch_session->rtsp_url_scheme = launch_session->rtsp_cipher ? "rtspenc://"s : "rtsp://"s;
    launch_session->client_cert = client_certificate;

    // Generate the unique identifiers for this connection that we will send later during RTSP handshake
    unsigned char raw_payload[8];
    RAND_bytes(raw_payload, sizeof(raw_payload));
    launch_session->av_ping_payload = util::hex_vec(raw_payload);
    RAND_bytes((unsigned char *) &launch_session->control_connect_data, sizeof(launch_session->control_connect_data));

    launch_session->iv.resize(16);
    uint32_t prepend_iv = util::endian::big<uint32_t>((int) util::from_view(get_arg(args, "rikeyid")));
    auto prepend_iv_p = (uint8_t *) &prepend_iv;
    std::copy(prepend_iv_p, prepend_iv_p + sizeof(prepend_iv), std::begin(launch_session->iv));
    return launch_session;
  }

  /**
   * @brief Whether a launch or resume carries a key and a mode no real client gets wrong.
   *
   * The key is handed straight to AES-128, which reads sixteen bytes from it whatever its length,
   * and the mode sizes the display, the virtual display driver and the encoder.
   *
   * @param launch_session The session built from the request.
   * @param why Set to the reason when the request is refused.
   * @return `true` when the request can go on.
   */
  bool launch_parameters_valid(const rtsp_stream::launch_session_t &launch_session, std::string &why) {
    if (launch_session.gcm_key.size() != 16) {
      why = "rikey must be 16 bytes (32 hex digits)";
      return false;
    }

    constexpr int MAX_DIMENSION = 16384;
    constexpr int MAX_FPS = 1000;
    if (launch_session.width < 0 || launch_session.width > MAX_DIMENSION ||
        launch_session.height < 0 || launch_session.height > MAX_DIMENSION ||
        launch_session.fps < 0 || launch_session.fps > MAX_FPS) {
      why = "mode is out of range";
      return false;
    }

    return true;
  }

  /**
   * @brief Compute and store the stream-start frame-generation refresh policy for a session.
   *
   * Mirrors Vibeshine's apply_framegen_refresh_policy in make_launch_session.
   * The legacy capture mode requests a fixed 2x refresh from stream start;
   * the dynamic mode starts at the client rate and is promoted by game
   * activity while streaming; sessions on physical displays keep an empty
   * policy. Must run before the display is configured so the virtual
   * display request sees the result.
   *
   * @param launch_session Session whose framegen refresh fields are filled.
   * @param uses_virtual_display Whether this session will stream from a virtual display.
   */
  void apply_framegen_refresh_policy(rtsp_stream::launch_session_t &launch_session, bool uses_virtual_display) {
    const auto framegen_policy = framegen::make_stream_start_policy({
      .fps = launch_session.fps,
      .frame_generation_enabled = launch_session.frame_generation_enabled,
      .gen1_framegen_fix = launch_session.gen1_framegen_fix,
      .gen2_framegen_fix = launch_session.gen2_framegen_fix,
      .lossless_scaling_framegen = launch_session.lossless_scaling_framegen,
      .lossless_rtss_limit = launch_session.lossless_scaling_rtss_limit,
      .frame_generation_provider = launch_session.frame_generation_provider,
      .uses_virtual_display = uses_virtual_display,
      .capture_mode = config::video.capture,
      // Caracal has no WGC-default heuristic (Vibeshine's
      // platf::dxgi::should_use_wgc_default); the field only feeds effective_wgc_capture,
      // which nothing here consumes.
      .auto_capture_uses_wgc = false,
      .auto_virtual_framegen_limiter = config::frame_limiter.virtual_display_limiter_enabled(),
      .virtual_display_refresh_multiplier = config::frame_limiter.fixed_virtual_display_refresh_multiplier(),
    });
    launch_session.framegen_refresh_rate = framegen_policy.framegen_refresh_rate;
    launch_session.framegen_refresh_multiplier = framegen_policy.refresh_multiplier;
  }

  /**
   * @brief Compute the framegen refresh policy from the session's own virtual display request.
   *
   * @param launch_session Session whose framegen refresh fields are filled.
   */
  void apply_framegen_refresh_policy(rtsp_stream::launch_session_t &launch_session) {
    const auto config_mode = config::video.virtual_display_mode;
    const bool config_selects_virtual =
      config_mode == config::video_t::virtual_display_mode_e::per_client ||
      config_mode == config::video_t::virtual_display_mode_e::shared;
    apply_framegen_refresh_policy(
      launch_session,
      launch_session.virtual_display || config_selects_virtual
    );
  }

#ifdef _WIN32
  /**
   * @brief Whether there is a session the display helper could actually run in.
   *
   * Only used to decide whether a failed apply is worth complaining about. As
   * SYSTEM the helper is always launchable; as an ordinary user it needs a
   * token for the interactive session, and on a machine sitting at the logon
   * screen there is none. That is an expected state, not a fault, so it should
   * not produce a warning every launch.
   */
  bool display_helper_session_available() {
    if (platf::is_running_as_system()) {
      return true;
    }
    HANDLE user_token = platf::retrieve_users_token(false);
    const bool available = (user_token != nullptr);
    if (user_token) {
      CloseHandle(user_token);
    }
    return available;
  }

  /**
   * @brief Give this session its virtual display, reusing the one the client already has.
   *
   * Creating a display moves the display topology, which flips
   * `IDXGIFactory1::IsCurrent()` to false; `platf::needs_encoder_reenumeration()`
   * reads that and forces a full encoder re-probe. In one measurement, the
   * create cost 2.31s waiting for Windows to enumerate the new display and the
   * re-probe it triggered cost a further 1.26s, out of a 5.0s stream start. All
   * of that is avoidable, because the display a client needs on its second
   * stream is the one it was given on its first.
   *
   * So the display is keyed to an id that is identical on every launch from the
   * same client. The driver-backed creation path uses that identity to reclaim
   * a retained display and adopt its lease without moving the topology. It is
   * only worth anything if the display survives between sessions, which is why
   * stream.cpp's session teardown leaves virtual displays alone unless
   * `dd_config_revert_on_disconnect` is set.
   *
   * Both callers already established that no other session is running, which is
   * why there is no "join the capture target another session owns" branch here;
   * rearranging displays under a running stream is worse than the wrong
   * resolution, and neither caller can reach this with a stream up.
   *
   * @param launch_session Session to fill with the resolved virtual display.
   */
  void prepare_virtual_display_for_session(rtsp_stream::launch_session_t &launch_session) {
    const auto clear_virtual_display_state = [&launch_session]() {
      launch_session.virtual_display = false;
      launch_session.virtual_display_failed = false;
      launch_session.virtual_display_guid_bytes.fill(0);
      launch_session.virtual_display_device_id.clear();
      launch_session.virtual_display_ready_since.reset();
    };

    const auto requested_virtual_display_mode =
      launch_session.virtual_display_mode_override.value_or(config::video.virtual_display_mode);
    const bool shared_virtual_display_mode =
      requested_virtual_display_mode == config::video_t::virtual_display_mode_e::shared;
    const bool config_requests_virtual =
      requested_virtual_display_mode != config::video_t::virtual_display_mode_e::disabled;
    bool request_virtual_display =
      launch_session.virtual_display || config_requests_virtual;

    // Vibeshine keys the display off the paired client's UUID and falls back to
    // the Moonlight uniqueid when it has none. Caracal has no TLS
    // client-identity lookup, so client_uuid is always empty and this is always
    // the uniqueid -- which is what the reuse lookup needs, since it is the
    // same string on every launch from a given client. Shared mode keys every
    // client to the host's persistent virtual display UUID, the same one
    // VDISPLAY::sharedVirtualDisplayGuid() is derived from.
    const std::string virtual_display_stable_id =
      shared_virtual_display_mode ?
        VDISPLAY::persistentVirtualDisplayUuid().string() :
        (!launch_session.client_uuid.empty() ? launch_session.client_uuid : launch_session.unique_id);
    // resolve_virtual_device_id in display_helper_request_helpers.cpp recomputes
    // the stable id from the session later on, so the session has to carry the
    // id the display was actually created under.
    launch_session.unique_id = virtual_display_stable_id;

    BOOST_LOG(debug) << "Display helper: session prep client='"sv << launch_session.client_name
                     << "' request_virtual_display="sv << request_virtual_display
                     << " stable_id='"sv << virtual_display_stable_id
                     << "' previous_virtual_device_id='"sv << launch_session.virtual_display_device_id
                     << "'."sv;

    if (!request_virtual_display && VDISPLAY::should_auto_enable_virtual_display()) {
      BOOST_LOG(info) << "No physical monitors detected. Automatically enabling virtual display."sv;
      request_virtual_display = true;
    }

    apply_framegen_refresh_policy(launch_session, request_virtual_display);

    if (!request_virtual_display) {
      clear_virtual_display_state();
      return;
    }

    // Snapshot the display state before anything enumerates displays.
    // queryDisplayConfig(QueryType::All) can activate external dummy plugs, and
    // a snapshot taken after that has the dummy plug in it, which is then what
    // the session restores to.
    if (!display_helper_integration::snapshot_current_display_state()) {
      BOOST_LOG(warning) << "Display helper snapshot before session start was not accepted."sv;
    }

    if (VDISPLAY::vDisplayDriverStatus != VDISPLAY::DRIVER_STATUS::OK) {
      VDISPLAY::initVDisplayDriver();
      if (VDISPLAY::vDisplayDriverStatus != VDISPLAY::DRIVER_STATUS::OK) {
        BOOST_LOG(warning) << "Virtual display driver unavailable (status="sv
                           << static_cast<int>(VDISPLAY::vDisplayDriverStatus)
                           << "). Continuing with best-effort virtual display creation."sv;
      }
    }

    if (!config::video.adapter_name.empty()) {
      (void) VDISPLAY::setRenderAdapterByName(platf::from_utf8(config::video.adapter_name));
    } else {
      (void) VDISPLAY::setRenderAdapterWithMostDedicatedMemory();
    }

    // Both the GUID handed to the driver and the EDID identity its secure-reuse
    // path searches for come out of the same stable id, so the next launch can
    // reclaim what this one creates.
    const auto virtual_display_uuid = VDISPLAY::virtualDisplayUuidFromStableId(virtual_display_stable_id);
    GUID virtual_display_guid {};
    std::memcpy(&virtual_display_guid, virtual_display_uuid.b8, sizeof(virtual_display_guid));
    std::copy_n(
      std::cbegin(virtual_display_uuid.b8),
      sizeof(virtual_display_uuid.b8),
      launch_session.virtual_display_guid_bytes.begin()
    );

    uint32_t vd_width = launch_session.width > 0 ? static_cast<uint32_t>(launch_session.width) : 1920u;
    uint32_t vd_height = launch_session.height > 0 ? static_cast<uint32_t>(launch_session.height) : 1080u;
    // Virtual-display creation may eagerly enable HDR. Default to no state
    // change so "Do not change HDR" preserves the retained Windows setting.
    bool virtual_display_hdr_requested = false;
    display_helper_integration::helpers::SessionDisplayConfigurationHelper initial_display_helper(config::video, launch_session, true);
    if (auto initial_configuration = initial_display_helper.initial_virtual_display_configuration()) {
      if (initial_configuration->m_resolution &&
          initial_configuration->m_resolution->m_width > 0 &&
          initial_configuration->m_resolution->m_height > 0) {
        vd_width = initial_configuration->m_resolution->m_width;
        vd_height = initial_configuration->m_resolution->m_height;
        BOOST_LOG(info) << "Virtual display initial resolution resolved from display configuration: "sv
                        << vd_width << 'x' << vd_height;
      }
      if (initial_configuration->m_hdr_state) {
        const bool source_hdr_requested = *initial_configuration->m_hdr_state == display_device::HdrState::Enabled;
        if (source_hdr_requested != virtual_display_hdr_requested) {
          BOOST_LOG(info) << "Virtual display creation HDR state aligned with source-display policy: "sv
                          << (source_hdr_requested ? "enabled"sv : "disabled"sv) << '.';
        }
        virtual_display_hdr_requested = source_hdr_requested;
      }
    }

    // The driver takes millihertz. Clients report whole frames per second, so
    // anything under 1000 is the latter and has to be scaled.
    uint32_t base_vd_fps = launch_session.fps > 0 ? static_cast<uint32_t>(launch_session.fps) : 0u;
    uint32_t base_vd_fps_millihz = base_vd_fps;
    if (base_vd_fps_millihz > 0 && base_vd_fps_millihz < 1000u) {
      base_vd_fps_millihz *= 1000u;
    }
    uint32_t vd_fps = 0;
    if (launch_session.framegen_refresh_rate && *launch_session.framegen_refresh_rate > 0) {
      vd_fps = static_cast<uint32_t>(*launch_session.framegen_refresh_rate);
    } else if (base_vd_fps > 0) {
      vd_fps = base_vd_fps;
    } else {
      vd_fps = 60000u;
    }
    if (vd_fps < 1000u) {
      vd_fps *= 1000u;
    }
    const bool framegen_refresh_active =
      launch_session.framegen_refresh_rate && *launch_session.framegen_refresh_rate > 0;
    const int refresh_multiplier =
      framegen_refresh_active ? rtsp_stream::framegen_refresh_multiplier(launch_session) : 1;
    if (base_vd_fps_millihz > 0 && refresh_multiplier > 1) {
      const uint64_t minimum = static_cast<uint64_t>(base_vd_fps_millihz) * static_cast<uint64_t>(refresh_multiplier);
      vd_fps = std::max(vd_fps, static_cast<uint32_t>(std::min<uint64_t>(minimum, std::numeric_limits<uint32_t>::max())));
    }

    std::string client_label;
    if (shared_virtual_display_mode) {
      client_label = config::nvhttp.sunshine_name.empty() ? "Caracal Shared Display"s : config::nvhttp.sunshine_name + " Shared";
    } else {
      client_label = launch_session.client_name.empty() ? config::nvhttp.sunshine_name : launch_session.client_name;
      if (client_label.empty()) {
        client_label = "Caracal"s;
      }
    }

    const auto desired_layout =
      launch_session.virtual_display_layout_override.value_or(config::video.virtual_display_layout);
    if (desired_layout != config::video_t::virtual_display_layout_e::exclusive) {
      launch_session.virtual_display_topology_snapshot = display_helper_integration::capture_current_topology();

      // Capture the physical monitors' refresh rates before creating the
      // display: a virtual display placed at (0,0) can make Windows reset the
      // refresh rate of everything else, and this is what puts them back.
      if (auto pre_vd_devices = display_helper_integration::enumerate_devices()) {
        std::map<std::string, std::pair<unsigned int, unsigned int>> rates;
        for (const auto &device : *pre_vd_devices) {
          if (device.m_device_id.empty() || !device.m_info) {
            continue;
          }
          if (const auto *rational = std::get_if<display_device::Rational>(&device.m_info->m_refresh_rate)) {
            rates[device.m_device_id] = {rational->m_numerator, rational->m_denominator};
          } else if (const auto *floating = std::get_if<double>(&device.m_info->m_refresh_rate)) {
            rates[device.m_device_id] = {static_cast<unsigned int>(std::round(*floating * 1000)), 1000u};
          }
        }
        if (!rates.empty()) {
          launch_session.pre_virtual_display_refresh_rates = std::move(rates);
        }
      }
    } else {
      launch_session.virtual_display_topology_snapshot.reset();
      launch_session.pre_virtual_display_refresh_rates.reset();
    }

    VDISPLAY::setWatchdogFeedingEnabled(true);
    // Always let the driver-backed creation path resolve an existing display.
    // Its secure-reclaim branch adopts the retained lease into this process and
    // returns the existing display without moving the topology. An EDID-only
    // lookup here used to return before that adoption and before the recovery
    // monitor below was armed, so a display retained across a Caracal restart
    // could expire or re-enumerate in the middle of the next stream.
    auto display_info = VDISPLAY::createVirtualDisplay(
      virtual_display_stable_id.c_str(),
      client_label.c_str(),
      nullptr,
      vd_width,
      vd_height,
      vd_fps,
      virtual_display_guid,
      base_vd_fps_millihz,
      framegen_refresh_active,
      refresh_multiplier,
      virtual_display_hdr_requested,
      false,
      false
    );

    if (!display_info) {
      clear_virtual_display_state();
      launch_session.virtual_display_failed = true;
      launch_session.framegen_refresh_rate.reset();
      launch_session.framegen_refresh_multiplier = 1;
      BOOST_LOG(warning) << "Virtual display creation failed."sv;
      return;
    }

    launch_session.virtual_display = true;
    launch_session.virtual_display_failed = false;
    if (display_info->device_id && !display_info->device_id->empty()) {
      launch_session.virtual_display_device_id = *display_info->device_id;
    } else if (auto resolved_device = VDISPLAY::resolveActiveVirtualDisplayDeviceIdForStableId(
                 virtual_display_stable_id,
                 launch_session.virtual_display_device_id,
                 client_label,
                 false
               )) {
      launch_session.virtual_display_device_id = *resolved_device;
    } else {
      launch_session.virtual_display_device_id.clear();
    }
    if (!launch_session.virtual_display_device_id.empty()) {
      config::set_runtime_output_name_override(launch_session.virtual_display_device_id);
    }
    launch_session.virtual_display_ready_since = display_info->ready_since;
    if (display_info->reused_existing) {
      BOOST_LOG(debug) << "Reused this client's existing virtual display with its driver lease adopted."sv;
    } else if (display_info->display_name && !display_info->display_name->empty()) {
      BOOST_LOG(info) << "Virtual display created at "sv << platf::to_utf8(*display_info->display_name);
    } else {
      BOOST_LOG(info) << "Virtual display created (device name pending enumeration)."sv;
    }

    // Windows can drop the display again a moment after creating it. The
    // monitor recreates it and re-applies the topology; without it the stream
    // captures a display that is no longer there.
    VDISPLAY::VirtualDisplayRecoveryParams recovery_params;
    recovery_params.guid = virtual_display_guid;
    recovery_params.width = vd_width;
    recovery_params.height = vd_height;
    recovery_params.fps = vd_fps;
    recovery_params.base_fps_millihz = base_vd_fps_millihz;
    recovery_params.framegen_refresh_active = framegen_refresh_active;
    recovery_params.framegen_refresh_multiplier = refresh_multiplier;
    recovery_params.hdr_requested = virtual_display_hdr_requested;
    recovery_params.client_uid = virtual_display_stable_id;
    recovery_params.client_name = client_label;
    recovery_params.display_name = display_info->display_name;
    recovery_params.monitor_device_path = display_info->monitor_device_path;
    recovery_params.confirmed_active_at_schedule = display_info->confirmed_active;
    if (display_info->device_id && !display_info->device_id->empty()) {
      recovery_params.device_id = *display_info->device_id;
    } else if (!launch_session.virtual_display_device_id.empty()) {
      recovery_params.device_id = launch_session.virtual_display_device_id;
    }
    recovery_params.max_attempts = 3;

    const GUID recovery_guid = virtual_display_guid;
    recovery_params.should_abort = [recovery_guid]() {
      return !VDISPLAY::is_virtual_display_guid_tracked(recovery_guid);
    };

    auto recovery_session = std::make_shared<rtsp_stream::launch_session_t>(
      display_helper_integration::helpers::make_display_request_session_snapshot(launch_session)
    );
    recovery_params.on_recovery_success = [recovery_session](const VDISPLAY::VirtualDisplayCreationResult &result) {
      if (result.device_id && !result.device_id->empty()) {
        recovery_session->virtual_display_device_id = *result.device_id;
        config::set_runtime_output_name_override(recovery_session->virtual_display_device_id);
      }
      recovery_session->virtual_display_ready_since = result.ready_since;
      if (!recovery_session->virtual_display) {
        return;
      }

      constexpr int kMaxApplyAttempts = 5;
      bool applied = false;
      for (int attempt = 1; attempt <= kMaxApplyAttempts; ++attempt) {
        (void) display_helper_integration::disarm_pending_restore();

        auto request = display_helper_integration::helpers::build_request_from_session(config::video, *recovery_session);
        if (!request) {
          BOOST_LOG(warning) << "Virtual display recovery: failed to rebuild display helper request after recreation (attempt "sv
                             << attempt << '/' << kMaxApplyAttempts << ")."sv;
          std::this_thread::sleep_for(std::chrono::milliseconds(250 + (attempt - 1) * 250));
          continue;
        }

        if (display_helper_integration::apply(*request)) {
          BOOST_LOG(info) << "Virtual display recovery: re-applied session display configuration after recreation."sv;
          applied = true;
          break;
        }

        BOOST_LOG(warning) << "Virtual display recovery: display helper apply failed after recreation (attempt "sv
                           << attempt << '/' << kMaxApplyAttempts << ")."sv;
        std::this_thread::sleep_for(std::chrono::milliseconds(250 + (attempt - 1) * 250));
      }

      if (mail::man) {
        mail::man->event<int>(mail::switch_display)->raise(-1);
      }
      BOOST_LOG(info) << "Virtual display recovery: requested capture reinit to pick up the recreated display"sv
                      << (applied ? "."sv : " (apply did not succeed)."sv);
    };

    VDISPLAY::schedule_virtual_display_recovery_monitor(recovery_params);
  }

  /**
   * @brief Hand this session's display configuration to the display helper.
   *
   * This arranges displays; it does not create them. Run
   * prepare_virtual_display_for_session first, or on a host with nothing
   * attached the helper is handed a topology of zero devices and refuses to
   * apply it ("Device id set is empty"). `configure_display` in
   * display_device.cpp cannot stand in for the helper here: it only rearranges
   * displays that already exist, so on the same host it fails with
   * DevicePrepFailed and the stream captures whatever the desktop happens to be.
   *
   * The legacy helper acknowledges APPLY synchronously. Capture's existing
   * topology-settle window handles the short period after that acknowledgement.
   */
  void configure_display_via_helper(rtsp_stream::launch_session_t &launch_session) {
    const bool helper_session_available = display_helper_session_available();

    (void) display_helper_integration::disarm_pending_restore();

    auto request = display_helper_integration::helpers::build_request_from_session(config::video, launch_session);
    if (!request) {
      BOOST_LOG(warning) << "Display helper: failed to build display configuration request; continuing with existing display."sv;
      return;
    }

    if (!display_helper_integration::apply(*request)) {
      if (helper_session_available) {
        BOOST_LOG(warning) << "Display helper: failed to apply display configuration; continuing with existing display."sv;
      }
      return;
    }

  }
#endif

  void remove_session(const pair_session_t &sess) {
    map_id_sess.erase(sess.client.uniqueID);
  }

  /**
   * @brief Answer a client's parked pairing request and forget it.
   *
   * The `getservercert` phase deliberately leaves the client's HTTP request
   * unanswered until a PIN arrives. When the session is being thrown away
   * instead, this closes that request rather than leaving the client holding a
   * socket open until its own timeout. The XML is the same shape a wrong PIN
   * produces, so no client needs to learn anything new to read it.
   *
   * @param sess Session whose parked response should be released.
   * @param status_code Status to report.
   * @param status_message Reason to report.
   * @note Caller must hold pairing_mutex.
   */
  void release_parked_response(pair_session_t &sess, int status_code, const std::string &status_message) {
    auto &parked = sess.async_insert_pin.response;
    if (!parked.has_left() && !parked.has_right()) {
      return;
    }

    pt::ptree tree;
    tree.put("root.paired", 0);
    tree.put("root.<xmlattr>.status_code", status_code);
    tree.put("root.<xmlattr>.status_message", status_message);

    std::ostringstream data;
    pt::write_xml(data, tree);

    try {
      if (parked.has_left() && parked.left()) {
        parked.left()->write(data.str());
      } else if (parked.has_right() && parked.right()) {
        parked.right()->write(data.str());
      }
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "Could not answer an abandoned pairing request: "sv << e.what();
    }
    parked = std::decay_t<decltype(parked.left())>();
  }

  /**
   * @brief Throw away pairing sessions nobody came back for.
   *
   * Two different things end up here, and they are not the same event. A
   * session still at phase NONE is one where no PIN was ever typed: the person
   * changed their mind, and nothing failed. A session past that phase had a
   * PIN handed to it and then stopped answering, which is what a wrong PIN
   * looks like from this side: Moonlight checks the server's challenge
   * response itself and gives up without telling the host. That one counts
   * against the rate limit, because otherwise the limit would never see the
   * failure it exists to count.
   *
   * @note Caller must hold pairing_mutex. Events are queued, not raised.
   */
  void expire_pairing_sessions() {
    const auto now = std::chrono::steady_clock::now();
    for (auto it = std::begin(map_id_sess); it != std::end(map_id_sess);) {
      if (now - it->second.started < PAIR_SESSION_TIMEOUT) {
        ++it;
        continue;
      }

      const bool pin_was_given = it->second.last_phase != PAIR_PHASE::NONE;
      release_parked_response(it->second, 408, "Pairing timed out");

      if (pin_was_given) {
        BOOST_LOG(warning) << "Pairing attempt from "sv << it->second.peer << " stopped answering after the PIN; counting it as a failure"sv;
        note_pair_failure();
        queue_ui_event(nlohmann::json {{"event", "pairing_failed"}, {"reason", "abandoned"}});
      } else {
        BOOST_LOG(info) << "Pairing request from "sv << it->second.peer << " expired before a PIN was entered"sv;
        queue_ui_event(nlohmann::json {{"event", "pairing_timeout"}});
      }

      it = map_id_sess.erase(it);
    }
  }

  /**
   * @brief The pairing session a PIN typed right now should go to.
   *
   * Upstream took `std::begin(map_id_sess)`, an arbitrary entry of an
   * unordered map. With one client that is the same thing; with two it sends
   * the PIN to whichever the hash table happened to put first, which is not
   * something a person can predict or correct. The newest request is the one
   * whoever is standing at the keyboard just made, and it is the one the UI
   * names on screen.
   *
   * @return The most recent session, or nullptr when none is waiting.
   * @note Caller must hold pairing_mutex.
   */
  pair_session_t *newest_pairing_session() {
    pair_session_t *newest = nullptr;
    for (auto &[id, sess] : map_id_sess) {
      if (!newest || sess.started > newest->started) {
        newest = &sess;
      }
    }
    return newest;
  }

  /**
   * @brief Return the GameStream pairing failure response.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param status_msg Status msg.
   */
  void fail_pair(pair_session_t &sess, pt::ptree &tree, const std::string status_msg) {
    BOOST_LOG(warning) << "Pairing failed: "sv << status_msg;
    tree.put("root.paired", 0);
    tree.put("root.<xmlattr>.status_code", 400);
    tree.put("root.<xmlattr>.status_message", status_msg);
    remove_session(sess);  // Security measure, delete the session when something went wrong and force a re-pair
  }

  /**
   * @brief Return the server certificate text for pairing responses.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param pin PIN supplied by the client during pairing.
   */
  void getservercert(pair_session_t &sess, pt::ptree &tree, const std::string &pin) {
    if (sess.last_phase != PAIR_PHASE::NONE) {
      fail_pair(sess, tree, "Out of order call to getservercert");
      return;
    }
    sess.last_phase = PAIR_PHASE::GETSERVERCERT;

    if (sess.async_insert_pin.salt.size() < 32) {
      fail_pair(sess, tree, "Salt too short");
      return;
    }

    std::string_view salt_view {sess.async_insert_pin.salt.data(), 32};

    auto salt = util::from_hex<std::array<uint8_t, 16>>(salt_view, true);

    auto key = crypto::gen_aes_key(salt, pin);
    sess.cipher_key = std::make_unique<crypto::aes_t>(key);

    tree.put("root.paired", 1);
    tree.put("root.plaincert", util::hex_vec(conf_intern.servercert, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Handle the client-challenge phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param challenge Client challenge bytes from the pairing request.
   */
  void clientchallenge(pair_session_t &sess, pt::ptree &tree, const std::string &challenge) {
    if (sess.last_phase != PAIR_PHASE::GETSERVERCERT) {
      fail_pair(sess, tree, "Out of order call to clientchallenge");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTCHALLENGE;

    if (!sess.cipher_key) {
      fail_pair(sess, tree, "Cipher key not set");
      return;
    }
    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    std::vector<uint8_t> decrypted;
    cipher.decrypt(challenge, decrypted);

    auto x509 = crypto::x509(conf_intern.servercert);
    auto sign = crypto::signature(x509);
    auto serversecret = crypto::rand(16);

    decrypted.insert(std::end(decrypted), std::begin(sign), std::end(sign));
    decrypted.insert(std::end(decrypted), std::begin(serversecret), std::end(serversecret));

    auto hash = crypto::hash({(char *) decrypted.data(), decrypted.size()});
    auto serverchallenge = crypto::rand(16);

    std::string plaintext;
    plaintext.reserve(hash.size() + serverchallenge.size());

    plaintext.insert(std::end(plaintext), std::begin(hash), std::end(hash));
    plaintext.insert(std::end(plaintext), std::begin(serverchallenge), std::end(serverchallenge));

    std::vector<uint8_t> encrypted;
    cipher.encrypt(plaintext, encrypted);

    sess.serversecret = std::move(serversecret);
    sess.serverchallenge = std::move(serverchallenge);

    tree.put("root.paired", 1);
    tree.put("root.challengeresponse", util::hex_vec(encrypted, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Handle the server-challenge response phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param encrypted_response Encrypted response.
   */
  void serverchallengeresp(pair_session_t &sess, pt::ptree &tree, const std::string &encrypted_response) {
    if (sess.last_phase != PAIR_PHASE::CLIENTCHALLENGE) {
      fail_pair(sess, tree, "Out of order call to serverchallengeresp");
      return;
    }
    sess.last_phase = PAIR_PHASE::SERVERCHALLENGERESP;

    if (!sess.cipher_key || sess.serversecret.empty()) {
      fail_pair(sess, tree, "Cipher key or serversecret not set");
      return;
    }

    std::vector<uint8_t> decrypted;
    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    cipher.decrypt(encrypted_response, decrypted);

    sess.clienthash = std::move(decrypted);

    auto serversecret = sess.serversecret;
    auto sign = crypto::sign256(crypto::pkey(conf_intern.pkey), serversecret);

    serversecret.insert(std::end(serversecret), std::begin(sign), std::end(sign));

    tree.put("root.pairingsecret", util::hex_vec(serversecret, true));
    tree.put("root.paired", 1);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Handle the client pairing-secret phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param client_pairing_secret Client pairing secret.
   */
  void clientpairingsecret(pair_session_t &sess, pt::ptree &tree, const std::string &client_pairing_secret) {
    if (sess.last_phase != PAIR_PHASE::SERVERCHALLENGERESP) {
      fail_pair(sess, tree, "Out of order call to clientpairingsecret");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTPAIRINGSECRET;

    auto &client = sess.client;

    if (client_pairing_secret.size() <= 16) {
      fail_pair(sess, tree, "Client pairing secret too short");
      return;
    }

    std::string_view secret {client_pairing_secret.data(), 16};
    std::string_view sign {client_pairing_secret.data() + secret.size(), client_pairing_secret.size() - secret.size()};

    auto x509 = crypto::x509(client.cert);
    if (!x509) {
      fail_pair(sess, tree, "Invalid client certificate");
      return;
    }
    auto x509_sign = crypto::signature(x509);

    std::string data;
    data.reserve(sess.serverchallenge.size() + x509_sign.size() + secret.size());

    data.insert(std::end(data), std::begin(sess.serverchallenge), std::end(sess.serverchallenge));
    data.insert(std::end(data), std::begin(x509_sign), std::end(x509_sign));
    data.insert(std::end(data), std::begin(secret), std::end(secret));

    auto hash = crypto::hash(data);

    // if hash not correct, probably MITM
    bool same_hash = hash.size() == sess.clienthash.size() && std::equal(hash.begin(), hash.end(), sess.clienthash.begin());
    auto verify = crypto::verify256(crypto::x509(client.cert), secret, sign);
    if (same_hash && verify) {
      // Caracal: a completed pairing clears the failure window.
      clear_pair_failures();
      tree.put("root.paired", 1);
      // The client is now successfully paired and will be authorized to connect
      const auto paired_name = client.name;
      // Stored the way the TLS handshake will present it: identify_client compares crypto::pem of the
      // peer certificate with the stored text, so a client that sent its PEM with other line endings
      // or trailing bytes would pair successfully and then be refused every request.
      add_authorized_client(client.name, crypto::pem(x509));
      BOOST_LOG(info) << "Paired "sv << (paired_name.empty() ? "a device"s : paired_name) << " with a PIN"sv;
      queue_ui_event(nlohmann::json {{"event", "pairing_done"}, {"name", paired_name}});
    } else {
      // Caracal: a hash or signature mismatch means a wrong PIN or a
      // MITM; either way it counts against the pairing rate limit.
      note_pair_failure();
      BOOST_LOG(warning) << "Pairing attempt failed PIN verification"sv;
      tree.put("root.paired", 0);
      queue_ui_event(nlohmann::json {{"event", "pairing_failed"}, {"reason", "wrong_pin"}});
    }

    remove_session(sess);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  template<class T>
  struct tunnel;

  /**
   * @brief HTTPS tunnel session used for encrypted client requests.
   */
  template<>
  struct tunnel<SunshineHTTPS> {
    static auto constexpr to_string = "HTTPS"sv;  ///< To string.
  };

  /**
   * @brief Plain HTTP server wrapper used for non-TLS endpoints.
   */
  template<>
  struct tunnel<SimpleWeb::HTTP> {
    static auto constexpr to_string = "NONE"sv;  ///< To string.
  };

  /**
   * @brief Write req details to the log.
   *
   * @param request HTTP request data from the client.
   */
  template<class T>
  void print_req(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    BOOST_LOG(debug) << "TUNNEL :: "sv << tunnel<T>::to_string;

    BOOST_LOG(debug) << "METHOD :: "sv << request->method;
    BOOST_LOG(debug) << "DESTINATION :: "sv << request->path;

    for (auto &[name, val] : request->header) {
      BOOST_LOG(debug) << name << " -- " << val;
    }

    BOOST_LOG(debug) << " [--] "sv;

    for (auto &[name, val] : request->parse_query_string()) {
      BOOST_LOG(debug) << name << " -- " << val;
    }

    BOOST_LOG(debug) << " [--] "sv;
  }

  /**
   * @brief Return a GameStream HTTP not-found response.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void not_found(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 404);

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());

    *response
      << "HTTP/1.1 404 NOT FOUND\r\n"
      << data.str();

    response->close_connection_after_response = true;
  }

  /**
   * @brief Dispatch the top-level GameStream pairing request by phase.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void pair(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response,
            std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request,
            bool client_authenticated = false) {
    print_req<T>(request);

    pt::ptree tree;

    auto fg = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    // Destruction runs in reverse: the lock drops first, then this raises what
    // the handshake queued, then fg writes the response. Nothing here holds a
    // host lock across a call into the UI.
    auto ev = util::fail_guard([]() {
      flush_ui_events();
    });

    std::lock_guard pairing_lg {pairing_mutex};
    expire_pairing_sessions();

    auto args = request->parse_query_string();
    if (args.find("uniqueid"s) == std::end(args)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing uniqueid parameter");

      return;
    }

    auto uniqID {get_arg(args, "uniqueid")};

    args_t::const_iterator it;
    if (it = args.find("phrase"); it != std::end(args)) {
      if (it->second == "getservercert"sv) {
        // Caracal: refuse new pairing sessions while the failure rate
        // limit is tripped. Normal pairing never sees this branch.
        if (pair_locked_out()) {
          BOOST_LOG(warning) << "Pairing refused: "sv << pair_attempt_limit() << " failed attempts inside "sv << pair_failure_window().count() << " minutes"sv;
          tree.put("root.paired", 0);
          tree.put("root.<xmlattr>.status_code", 429);
          tree.put("root.<xmlattr>.status_message", "Too many failed pairing attempts, try again later");
          queue_ui_event(nlohmann::json {{"event", "pairing_failed"}, {"reason", "rate_limited"}});
          return;
        }

        // Checked here rather than when the PIN arrives. A salt this short can
        // never produce a key, so the session is doomed from the moment it is
        // created; parking it would hold the one "a device is waiting" slot the
        // window shows, against a device that was never going to pair.
        auto salt = get_arg(args, "salt");
        if (salt.size() < 32) {
          BOOST_LOG(warning) << "Pairing refused: "sv << net::addr_to_normalized_string(request->remote_endpoint().address())
                             << " sent a salt of "sv << salt.size() << " characters"sv;
          tree.put("root.paired", 0);
          tree.put("root.<xmlattr>.status_code", 400);
          tree.put("root.<xmlattr>.status_message", "Salt too short");
          return;
        }

        const auto client_cert_hex = get_arg(args, "clientcert");
        if (client_cert_hex.size() > MAX_PAIRING_CERT_HEX) {
          BOOST_LOG(warning) << "Pairing refused: "sv << net::addr_to_normalized_string(request->remote_endpoint().address())
                             << " sent a client certificate of "sv << client_cert_hex.size() << " hex digits"sv;
          tree.put("root.paired", 0);
          tree.put("root.<xmlattr>.status_code", 400);
          tree.put("root.<xmlattr>.status_message", "Client certificate too large");
          return;
        }

        pair_session_t sess;

        sess.client.uniqueID = std::move(uniqID);
        sess.client.cert = util::from_hex_vec(client_cert_hex, true);
        sess.peer = net::addr_to_normalized_string(request->remote_endpoint().address());

        BOOST_LOG(debug) << sess.client.cert;

        // A getservercert is the start of a handshake, so it replaces whatever
        // this client was doing before. Every Moonlight client sends a constant
        // uniqueid, so without the erase, emplace keeps the old session and
        // throws the new certificate away: after a wrong PIN, the next attempt
        // would inherit a session already past phase NONE, and both the window
        // and POST /pairing/pin would report the next PIN accepted while
        // silently discarding it. Answer the abandoned request rather than
        // leaving that client holding a socket open.
        if (auto stale = map_id_sess.find(sess.client.uniqueID); stale != std::end(map_id_sess)) {
          BOOST_LOG(info) << "Pairing restarted by "sv << sess.peer << "; dropping its previous attempt"sv;
          release_parked_response(stale->second, 400, "Pairing restarted");
          map_id_sess.erase(stale);
        }

        auto ptr = map_id_sess.emplace(sess.client.uniqueID, std::move(sess)).first;

        ptr->second.async_insert_pin.salt = std::move(salt);
        if (config::sunshine.flags[config::flag::PIN_STDIN]) {
          std::string pin;

          std::cout << "Please insert pin: "sv;
          std::getline(std::cin, pin);

          getservercert(ptr->second, tree, pin);
          return;
        } else {
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
          system_tray::update_tray_require_pin();
#endif
          // Caracal: with the web UI gone, the PIN arrives through the
          // Caracal window's Pair a Device sheet, the console prompt, or
          // `Caracal --pair`.
          const auto &peer = ptr->second.peer;
          BOOST_LOG(info) << "Pairing requested by "sv << peer << ". Enter the client's 4-digit PIN in the Caracal window, at this console, or run: Caracal --pair <PIN>"sv;
          if (console_pin_active) {
            std::cout << "Pairing request from "sv << peer << ". Type the 4-digit PIN shown by the client and press Enter."sv << std::endl;
          }
          ptr->second.async_insert_pin.response = std::move(response);
          queue_ui_event(nlohmann::json {{"event", "pairing_waiting"}, {"peer", peer}});

          fg.disable();
          return;
        }
      } else if (it->second == "pairchallenge"sv) {
        if (!client_authenticated) {
          tree.put("root.paired", 0);
          tree.put("root.<xmlattr>.status_code", 401);
          tree.put("root.<xmlattr>.status_message", "The client certificate is not paired or is disabled");
          return;
        }
        tree.put("root.paired", 1);
        tree.put("root.<xmlattr>.status_code", 200);
        return;
      }
    }

    auto sess_it = map_id_sess.find(uniqID);
    if (sess_it == std::end(map_id_sess)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Invalid uniqueid");

      return;
    }

    if (it = args.find("clientchallenge"); it != std::end(args)) {
      auto challenge = util::from_hex_vec(it->second, true);
      clientchallenge(sess_it->second, tree, challenge);
    } else if (it = args.find("serverchallengeresp"); it != std::end(args)) {
      auto encrypted_response = util::from_hex_vec(it->second, true);
      serverchallengeresp(sess_it->second, tree, encrypted_response);
    } else if (it = args.find("clientpairingsecret"); it != std::end(args)) {
      auto pairingsecret = util::from_hex_vec(it->second, true);
      clientpairingsecret(sess_it->second, tree, pairingsecret);
    } else {
      tree.put("root.<xmlattr>.status_code", 404);
      tree.put("root.<xmlattr>.status_message", "Invalid pairing request");
    }
  }

  /**
   * @brief Hand a PIN to the waiting pairing session.
   *
   * The GameStream half of accepting a PIN, unchanged from upstream apart from
   * which session it picks. A `true` return means the PIN was four digits and
   * the client's parked request has been answered; whether the PIN was right
   * is the client's to work out, two round trips later.
   *
   * @param pin The user supplied pin.
   * @param name The user supplied name.
   * @return `true` when the handshake was carried forward.
   * @note Caller must hold pairing_mutex.
   */
  bool pin_locked(const std::string &pin, const std::string &name) {
    pt::ptree tree;
    auto *sess_ptr = newest_pairing_session();
    if (!sess_ptr) {
      return false;
    }

    // A session that already has its PIN is mid-handshake with the device, and
    // handing it a second one throws it away: getservercert refuses the
    // out-of-order call and fail_pair deletes the session under us. So the
    // second click on Pair used to kill the pairing the first click started.
    // Refuse instead, and leave the device alone.
    if (sess_ptr->last_phase != PAIR_PHASE::NONE) {
      BOOST_LOG(info) << "Ignoring a second PIN for "sv << sess_ptr->peer << "; that device already has one"sv;
      return false;
    }

    // ensure pin is 4 digits
    if (pin.size() != 4) {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put(
        "root.<xmlattr>.status_message",
        std::format("Pin must be 4 digits, {} provided", pin.size())
      );
      return false;
    }

    // ensure all pin characters are numeric
    if (!std::all_of(pin.begin(), pin.end(), ::isdigit)) {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Pin must be numeric");
      return false;
    }

    // getservercert can delete this session: fail_pair erases it from
    // map_id_sess, which destroys the object sess_ptr points at. So take
    // everything that has to outlive that call out first, and look the session
    // up again afterwards rather than reusing the pointer.
    const std::string unique_id = sess_ptr->client.uniqueID;
    auto parked = std::move(sess_ptr->async_insert_pin.response);
    sess_ptr->async_insert_pin.response = std::decay_t<decltype(parked.left())>();

    getservercert(*sess_ptr, tree, pin);
    sess_ptr = nullptr;  // may now dangle

    auto sess_it = map_id_sess.find(unique_id);
    const bool alive = sess_it != std::end(map_id_sess);
    if (alive) {
      sess_it->second.client.name = name;
    }

    // The device gets an answer either way. Holding the parked response outside
    // the session is what makes that true when the session is gone: without it
    // the client sits on an open socket until its own timeout runs out.
    std::ostringstream data;
    pt::write_xml(data, tree);

    bool answered = false;
    if (parked.has_left() && parked.left()) {
      parked.left()->write(data.str());
      answered = true;
    } else if (parked.has_right() && parked.right()) {
      parked.right()->write(data.str());
      answered = true;
    }
    if (!answered || !alive) {
      return false;
    }

    // The clock restarts here. Up to this point it was measuring how long
    // somebody took to walk over and read a PIN off another screen; from here
    // it measures three round trips the client makes on its own. Leaving it
    // running would give a client that waited 110 seconds for its PIN ten
    // seconds to finish, and count the shortfall against the rate limit.
    sess_it->second.started = std::chrono::steady_clock::now();

    // response to the current request
    return true;
  }

  bool pin(std::string pin, std::string name) {
    bool accepted;
    {
      std::lock_guard lg {pairing_mutex};
      expire_pairing_sessions();
      accepted = pin_locked(pin, name);
    }
    flush_ui_events();
    return accepted;
  }

  pin_result_t accept_pin(const std::string &pin, const std::string &name) {
    pin_result_t result {};
    {
      std::lock_guard lg {pairing_mutex};
      expire_pairing_sessions();

      // Rate limit exactly as the /pair getservercert phase does: while the
      // failure window is tripped, refuse before touching the pairing state.
      if (pair_locked_out()) {
        result.status = 429;
        result.body = nlohmann::json {
          {"status", false},
          {"state", "rate_limited"},
          {"retry_after_seconds", pair_retry_after_seconds()},
          {"error", "Too many wrong PINs. Pairing is off until the wait is over."}
        };
      } else if (map_id_sess.empty()) {
        // Nothing to accept unless a client is mid-pair. Not a failed attempt,
        // so this does not count against the rate limiter.
        result.status = 409;
        result.body = nlohmann::json {
          {"status", false},
          {"state", "no_request"},
          {"error", "No device is waiting to pair. Start pairing on the device first."}
        };
      } else if (const auto *waiting = newest_pairing_session(); waiting && waiting->last_phase != PAIR_PHASE::NONE) {
        // The device already has a PIN and is working through the handshake.
        // Reporting that, rather than a failure, is both what happened and
        // what keeps a second click off the wrong-PIN budget.
        result.status = 200;
        result.body = nlohmann::json {{"status", true}, {"state", "submitted"}};
      } else if (pin_locked(pin, name)) {
        BOOST_LOG(info) << "Accepted a pairing PIN for '"sv << name << "'"sv;
        result.status = 200;
        result.body = nlohmann::json {{"status", true}, {"state", "submitted"}};
      } else {
        // A session existed but the PIN did not carry it forward: a real
        // failed attempt.
        note_pair_failure();
        result.status = 400;
        result.body = nlohmann::json {
          {"status", false},
          {"state", "rejected"},
          {"error", "That is not a 4-digit PIN for the device that is waiting."}
        };
        queue_ui_event(nlohmann::json {{"event", "pairing_failed"}, {"reason", "bad_pin"}});
      }
    }
    flush_ui_events();
    return result;
  }

  nlohmann::json pairing_state() {
    nlohmann::json state;
    {
      std::lock_guard lg {pairing_mutex};
      expire_pairing_sessions();

      const auto *sess = newest_pairing_session();
      state["waiting"] = sess != nullptr;
      if (sess) {
        const auto waited = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::steady_clock::now() - sess->started
        )
                              .count();
        state["peer"] = sess->peer;
        state["waiting_seconds"] = static_cast<int>(waited);
        state["expires_in_seconds"] = static_cast<int>(std::max<std::int64_t>(0, PAIR_SESSION_TIMEOUT.count() - waited));
        state["pin_submitted"] = sess->last_phase != PAIR_PHASE::NONE;
      }
    }
    flush_ui_events();

    const auto failures = pair_failure_count();
    const auto limit = pair_attempt_limit();
    state["failures"] = static_cast<int>(failures);
    state["attempt_limit"] = static_cast<int>(limit);
    state["attempts_left"] = static_cast<int>(limit > failures ? limit - failures : 0);
    state["lockout_minutes"] = static_cast<int>(pair_failure_window().count());
    state["locked_out"] = failures >= limit;
    state["retry_after_seconds"] = pair_retry_after_seconds();
    return state;
  }

  nlohmann::json reset_pairing_failures() {
    clear_pair_failures();
    BOOST_LOG(info) << "Pairing wrong-PIN memory reset from the local Caracal UI"sv;
    return pairing_state();
  }

  /**
   * @brief Accept a pairing PIN from a loopback client (`Caracal --pair`).
   *
   * The web UI that carried upstream's /api/pin is gone, so the TLS API accepts
   * the PIN from the host itself. Loopback only, and a custom request header is
   * required so a browser on the host cannot be driven into submitting a PIN
   * cross-site.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void pin_request(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto fg = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    if (!net::normalize_address(request->remote_endpoint().address()).is_loopback()) {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "PIN entry is loopback only");
      return;
    }

    if (request->header.find("x-caracal-pin") == std::end(request->header)) {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Missing X-Caracal-Pin header");
      return;
    }

    auto args = request->parse_query_string();
    if (args.find("pin"s) == std::end(args)) {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing pin parameter");
      return;
    }

    auto pin_arg = get_arg(args, "pin");
    auto client_name = get_arg(args, "name", "caracalctl");

    if (pin(pin_arg, client_name)) {
      tree.put("root.paired", 1);
      tree.put("root.<xmlattr>.status_code", 200);
    } else {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "No pairing in progress, or PIN is not 4 digits");
    }
  }

  /**
   * @brief Issue a jumpstart nonce for the requesting client certificate.
   *
   * The client asks for a nonce here over TLS, then signs it into jumpstart.txt
   * on a removable drive. Nothing in this exchange is a secret and nothing here
   * pairs anybody: pairing needs the signed file plus physical possession of
   * the host's USB port. The nonce is stored per requesting certificate so a
   * second request cannot clobber the nonce someone is already carrying. The
   * response also carries the server certificate, which the client pins the way
   * PIN pairing's getservercert response lets it.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void jumpstart_request(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto fg = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto args = request->parse_query_string();
    auto it = args.find("clientcert"s);
    if (it == std::end(args) || it->second.empty() || it->second.size() > 16384) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing or oversized clientcert parameter");
      return;
    }

    auto cert_pem = util::from_hex_vec(it->second, true);
    if (jumpstart::cert_fingerprint(cert_pem).empty()) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "clientcert is not a valid certificate");
      return;
    }

    auto nonce = jumpstart::issue_nonce(cert_pem);
    if (nonce.empty()) {
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", "Too many pending jumpstart requests, try again later");
      return;
    }

    tree.put("root.nonce", jumpstart::hex_lower(nonce));
    tree.put("root.plaincert", util::hex_vec(conf_intern.servercert, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Stable token naming why a jumpstart file was refused.
   *
   * A slug rather than a sentence: the client writes the wording its own user
   * reads, so the host does not ship English that a client then has to
   * translate or restate. New reasons add tokens; existing ones never change
   * spelling, since older clients match on them.
   *
   * @param result Outcome recorded for the certificate.
   * @return Token for the reply's `reason` element.
   */
  const char *jumpstart_reason_slug(jumpstart::verify_e result) {
    switch (result) {
      case jumpstart::verify_e::bad_signature:
        return "bad-signature";
      case jumpstart::verify_e::wrong_nonce:
        return "stale-nonce";
      case jumpstart::verify_e::unknown_fingerprint:
        return "no-live-nonce";
      default:
        // paired never reaches here, and malformed/unreadable carry no
        // fingerprint so they are never recorded against a certificate.
        return "refused";
    }
  }

  /**
   * @brief Report what became of one client's jumpstart attempt.
   *
   * The drive is carried to a machine the user is not watching, so a client
   * that polls only for a successful pairing cannot tell a refused file from
   * one still in a pocket. This says which on the same pre-pair TLS endpoint
   * `/jumpstart` uses. Nothing here is a secret. The reply names an outcome for
   * a certificate anybody could already read off the wire, and it neither
   * issues nor consumes a nonce.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void jumpstart_status(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto fg = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto args = request->parse_query_string();
    auto it = args.find("clientcert"s);
    if (it == std::end(args) || it->second.empty() || it->second.size() > 16384) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing or oversized clientcert parameter");
      return;
    }

    auto cert_pem = util::from_hex_vec(it->second, true);
    auto fingerprint = jumpstart::cert_fingerprint(cert_pem);
    if (fingerprint.empty()) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "clientcert is not a valid certificate");
      return;
    }

    auto status = jumpstart::attempt_status(fingerprint);
    switch (status.state) {
      case jumpstart::attempt_status_t::state_e::waiting:
        tree.put("root.state", "waiting");
        break;
      case jumpstart::attempt_status_t::state_e::paired:
        tree.put("root.state", "paired");
        break;
      case jumpstart::attempt_status_t::state_e::rejected:
        tree.put("root.state", "rejected");
        tree.put("root.reason", jumpstart_reason_slug(status.result));
        break;
      case jumpstart::attempt_status_t::state_e::none:
        tree.put("root.state", "none");
        break;
    }
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Check whether stdin is an interactive terminal.
   * @return `true` when the host was started from a console someone can type into.
   */
  bool stdin_is_tty() {
#ifdef _WIN32
    return _isatty(_fileno(stdin)) != 0;
#else
    return isatty(STDIN_FILENO) != 0;
#endif
  }

  /**
   * @brief Read pairing PINs typed at the host console.
   *
   * Someone at the PC types the PIN into the console the host was started from.
   * Runs detached; exits when stdin closes.
   */
  void console_pin_thread() {
    platf::set_thread_name("console_pin");

    std::string line;
    while (std::getline(std::cin, line)) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
      }
      while (!line.empty() && line.front() == ' ') {
        line.erase(line.begin());
      }
      if (line.empty()) {
        continue;
      }

      if (pin(line, "Console")) {
        std::cout << "PIN accepted, pairing continues on the client."sv << std::endl;
      } else {
        std::cout << "PIN rejected: no pairing in progress, or PIN is not 4 digits."sv << std::endl;
      }
    }
    console_pin_active = false;
  }

  /**
   * @brief Get codec mode flags.
   *
   * @return Moonlight codec capability bitmask for the currently probed encoders.
   */
  uint32_t get_codec_mode_flags() {
    uint32_t codec_mode_flags = SCM_H264;
    if (video::last_encoder_probe_supported_yuv444_for_codec[0]) {
      codec_mode_flags |= SCM_H264_HIGH8_444;
    }
    if (video::active_hevc_mode >= 2) {
      codec_mode_flags |= SCM_HEVC;
      if (video::last_encoder_probe_supported_yuv444_for_codec[1]) {
        codec_mode_flags |= SCM_HEVC_REXT8_444;
      }
    }
    if (video::active_hevc_mode == 3 || video::active_hevc_mode == 5) {
      codec_mode_flags |= SCM_HEVC_MAIN10;
    }
    if ((video::active_hevc_mode == 4 || video::active_hevc_mode == 5) && video::last_encoder_probe_supported_yuv444_for_codec[1]) {
      codec_mode_flags |= SCM_HEVC_REXT10_444;
    }

    if (video::active_av1_mode >= 2) {
      codec_mode_flags |= SCM_AV1_MAIN8;
      if (video::last_encoder_probe_supported_yuv444_for_codec[2]) {
        codec_mode_flags |= SCM_AV1_HIGH8_444;
      }
    }
    if (video::active_av1_mode == 3 || video::active_av1_mode == 5) {
      codec_mode_flags |= SCM_AV1_MAIN10;
    }
    if ((video::active_av1_mode == 4 || video::active_av1_mode == 5) && video::last_encoder_probe_supported_yuv444_for_codec[2]) {
      codec_mode_flags |= SCM_AV1_HIGH10_444;
    }
    return codec_mode_flags;
  }

  /**
   * @brief The MAC address for a local endpoint, remembered for a short while.
   *
   * platf::get_mac_address walks every adapter and every unicast address on each
   * call, and /serverinfo is polled by every paired client for as long as it is
   * running, so this ran continuously for the whole session.
   *
   * The answer cannot change without the machine's addressing changing, so
   * caching both hits and misses avoids re-enumerating adapters on every poll.
   *
   * The lock is held across the lookup deliberately: concurrent /serverinfo
   * requests should wait for one enumeration rather than each start their own.
   */
  std::string cached_mac_address(const std::string &address) {
    constexpr auto MAC_CACHE_TTL = std::chrono::minutes(5);
    static std::mutex mac_mutex;
    static std::unordered_map<std::string, std::pair<std::chrono::steady_clock::time_point, std::string>> mac_cache;

    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lg {mac_mutex};

    if (auto it = mac_cache.find(address); it != mac_cache.end() && now - it->second.first < MAC_CACHE_TTL) {
      return it->second.second;
    }

    auto mac = platf::get_mac_address(address);
    mac_cache[address] = {now, mac};
    return mac;
  }

  /**
   * @brief Build the GameStream server-info response.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void serverinfo(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response,
                  std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request,
                  bool client_authenticated = false) {
    print_req<T>(request);

    const int pair_status = client_authenticated ? 1 : 0;

    auto local_endpoint = request->local_endpoint();

    pt::ptree tree;

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.hostname", config::nvhttp.sunshine_name);

    tree.put("root.appversion", VERSION);
    tree.put("root.GfeVersion", GFE_VERSION);
    tree.put("root.uniqueid", http::unique_id);
    tree.put("root.CaracalProtocol", caracal_protocol::VERSION);
    tree.put("root.HttpsPort", API_PORT);
    tree.put("root.ExternalPort", API_PORT);
    tree.put("root.MaxLumaPixelsHEVC", video::active_hevc_mode > 1 ? "1869449984" : "0");

    // Only include the MAC address for requests from paired clients.
    if (client_authenticated) {
      tree.put("root.mac", cached_mac_address(net::addr_to_normalized_string(local_endpoint.address())));
    } else {
      tree.put("root.mac", "00:00:00:00:00:00");
    }

    // Moonlight clients track LAN IPv6 addresses separately from LocalIP which is expected to
    // always be an IPv4 address. If we return that same IPv6 address here, it will clobber the
    // stored LAN IPv4 address. To avoid this, we need to return an IPv4 address in this field
    // when we get a request over IPv6.
    //
    // HACK: We should return the IPv4 address of local interface here, but we don't currently
    // have that implemented. For now, we will emulate the behavior of GFE+GS-IPv6-Forwarder,
    // which returns 127.0.0.1 as LocalIP for IPv6 connections. Moonlight clients with IPv6
    // support know to ignore this bogus address.
    if (local_endpoint.address().is_v6() && !local_endpoint.address().to_v6().is_v4_mapped()) {
      tree.put("root.LocalIP", "127.0.0.1");
    } else {
      tree.put("root.LocalIP", net::addr_to_normalized_string(local_endpoint.address()));
    }

    const uint32_t codec_mode_flags = get_codec_mode_flags();
    tree.put("root.ServerCodecModeSupport", codec_mode_flags);

    if (!config::nvhttp.external_ip.empty()) {
      tree.put("root.ExternalIP", config::nvhttp.external_ip);
    }

    const bool session_active = stream_commands::active();
    tree.put("root.PairStatus", pair_status);
    tree.put("root.SessionActive", session_active ? 1 : 0);
    tree.put("root.state", session_active ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE");

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());
    response->close_connection_after_response = true;
  }

  nlohmann::json get_all_clients() {
    std::lock_guard lg {trust_mutex};
    nlohmann::json named_cert_nodes = nlohmann::json::array();
    client_t &client = client_root;
    for (auto &named_cert : client.named_devices) {
      nlohmann::json named_cert_node;
      named_cert_node["name"] = named_cert.name;
      named_cert_node["uuid"] = named_cert.uuid;
      named_cert_node["enabled"] = named_cert.enabled;
      named_cert_nodes.push_back(named_cert_node);
    }

    return named_cert_nodes;
  }

  /**
   * @brief Launch a desktop GameStream session.
   *
   * @param host_audio Host audio.
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void launch(bool &host_audio, resp_https_t response, req_https_t request,
              const std::string &client_certificate) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    bool revert_display_configuration {false};
    // For the one line every launch gets, whichever way it ends.
    std::string who = request->remote_endpoint().address().to_string();
    std::string mode;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;

      const auto status = tree.get<int>("root.<xmlattr>.status_code", 0);
      if (status == 200) {
        BOOST_LOG(info) << "Launch from "sv << who << " for "sv << mode << ": desktop session started"sv;
      } else {
        BOOST_LOG(warning) << "Launch from "sv << who << " for "sv << mode << " refused ("sv << status << "): "sv
                           << tree.get<std::string>("root.<xmlattr>.status_message", "");
      }

      if (revert_display_configuration) {
#ifdef _WIN32
        // Symmetry with configure_display_via_helper: whatever applied the
        // configuration has to be what reverts it. Reverting through
        // libdisplaydevice a configuration the helper made leaves the virtual
        // display behind, which is how orphaned SDD monitors accumulate.
        display_helper_integration::revert();
#endif
      }
    });

    auto args = request->parse_query_string();
    mode = get_arg(args, "mode", "an unspecified mode");
    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args) ||
      args.find("localAudioPlayMode"s) == std::end(args)
    ) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required launch parameter");

      return;
    }

    if (stream_commands::active()) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "A desktop session is already active on this host");

      return;
    }

    host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    auto launch_session = make_launch_session(host_audio, args, client_certificate);
    if (!launch_session->client_name.empty()) {
      who = launch_session->client_name + " ("s + who + ")"s;
    }

    if (std::string why; !launch_parameters_valid(*launch_session, why)) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", why);

      return;
    }

    if (rtsp_stream::session_count() == 0) {
      config::set_runtime_output_name_override(std::nullopt);
      // The display should be restored in case something fails as there are no other sessions.
      revert_display_configuration = true;

      // Caracal: pick up config changes for this session. No other session is
      // active here, so re-applying is safe; it must happen before the display
      // is configured, encoders are probed, and preparation commands run, so
      // those reads see the new values. Keys the schema classes
      // as restart keep their startup values. A change to a key the encoder
      // probe bakes into its cached choice forces a fresh probe.
      if (config::reapply().encoder_probe_inputs_changed) {
        video::invalidate_probed_encoder();
      }

      stream_commands::refresh();

      // We want to prepare display only if there are no active sessions at
      // the moment. This should be done before probing encoders as it could
      // change the active displays.
#ifdef _WIN32
      // Resolve the session's virtual display first: it is the display the
      // helper then arranges, and on a repeat launch from the same client it
      // already exists and nothing moves.
      prepare_virtual_display_for_session(*launch_session);

      // Windows routes this through the display helper instead, because that
      // is the only path that can create a virtual display rather than merely
      // rearrange the ones already present.
      configure_display_via_helper(*launch_session);
#endif

#ifdef _WIN32
      // A session that owns a virtual display already has a probe target, and
      // substituting a generic 1080p temporary display for it would tear that
      // display down and capture the temporary one at the wrong resolution.
      // Creation failure clears virtual_display, so a genuinely headless host
      // still gets a display here.
      VDISPLAY::ensure_display_result ensure_result {};
      if (!launch_session->virtual_display) {
        ensure_result = VDISPLAY::ensure_display();
      }
#endif

      // Probe encoders again before streaming to ensure our chosen
      // encoder matches the active GPU (which could have changed
      // due to hotplugging, driver crash, primary monitor change,
      // or any number of other factors).
      const bool encoder_probe_failed = video::probe_encoders();

#ifdef _WIN32
      // Teardown stays disabled: whatever ensure_display() made has to outlive
      // this call for the stream to capture it. This only settles the retry
      // bookkeeping.
      VDISPLAY::cleanup_ensure_display(ensure_result, !encoder_probe_failed, false);
#endif

      if (encoder_probe_failed) {
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", "Failed to initialize video capture/encoding. Is a display connected and turned on?");
        tree.put("root.gamesession", 0);

        return;
      }
    }

    auto encryption_mode = net::encryption_mode_for_address(request->remote_endpoint().address());
    if (!launch_session->rtsp_cipher && encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Encryption is mandatory for this host but unsupported by the client");
      tree.put("root.gamesession", 0);

      return;
    }

    if (const auto error = stream_commands::start(launch_session)) {
      tree.put("root.<xmlattr>.status_code", error);
      tree.put("root.<xmlattr>.status_message", "A stream start command failed");
      tree.put("root.gamesession", 0);
      return;
    }

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put(
      "root.sessionUrl0",
      std::format(
        "{}{}:{}",
        launch_session->rtsp_url_scheme,
        net::addr_to_url_escaped_string(request->local_endpoint().address()),
        static_cast<int>(rtsp_stream::RTSP_SETUP_PORT)
      )
    );
    tree.put("root.gamesession", 1);

    rtsp_stream::launch_session_raise(launch_session);

    // Stream was started successfully. Session teardown reverts the display and commands.
    revert_display_configuration = false;
  }

  /**
   * @brief Resume an existing GameStream session.
   *
   * The desktop is the only thing Caracal streams, so a resume that finds the
   * desktop session stopped starts it again instead of refusing. The session
   * can stop between the client reading `serverinfo` and this handler, or while
   * this handler prepares the display: a half-open session's ping timeout can
   * stop the desktop after the resume has passed its check, and the control
   * stream then ends the resumed session with 0x80030023 the moment the client
   * connects. So the check is made after the preparation, where it can act.
   *
   * @param host_audio Host audio.
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void resume(bool &host_audio, resp_https_t response, req_https_t request,
              const std::string &client_certificate) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    bool revert_display_configuration {false};
    // For the one line every resume gets, whichever way it ends.
    std::string who = request->remote_endpoint().address().to_string();
    std::string mode;
    std::string outcome = "joined the running desktop session";
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;

      const auto status = tree.get<int>("root.<xmlattr>.status_code", 0);
      if (status == 200) {
        BOOST_LOG(info) << "Resume from "sv << who << " for "sv << mode << ": "sv << outcome;
      } else {
        BOOST_LOG(warning) << "Resume from "sv << who << " for "sv << mode << " refused ("sv << status << "): "sv
                           << tree.get<std::string>("root.<xmlattr>.status_message", "");
      }

      if (revert_display_configuration) {
#ifdef _WIN32
        // The same reason launch reverts through the helper: it is what
        // applied the configuration.
        display_helper_integration::revert();
#endif
      }
    });

    auto args = request->parse_query_string();
    mode = get_arg(args, "mode", "an unspecified mode");
    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args)
    ) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required resume parameter");

      return;
    }

    // Newer Moonlight clients send localAudioPlayMode on /resume too,
    // so we should use it if it's present in the args and there are
    // no active sessions we could be interfering with.
    const bool no_active_sessions {rtsp_stream::session_count() == 0};
    if (no_active_sessions && args.find("localAudioPlayMode"s) != std::end(args)) {
      host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    }
    const auto launch_session = make_launch_session(host_audio, args, client_certificate);
    if (!launch_session->client_name.empty()) {
      who = launch_session->client_name + " ("s + who + ")"s;
    }

    if (std::string why; !launch_parameters_valid(*launch_session, why)) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", why);

      return;
    }

    if (no_active_sessions) {
      config::set_runtime_output_name_override(std::nullopt);
      // Nothing else is using the display, so a failure below leaves it as
      // it was found.
      revert_display_configuration = true;
      // Pick up next-stream settings. Active start/undo commands stay paired
      // until cancel or disconnect; changed commands apply to the next launch.
      if (config::reapply().encoder_probe_inputs_changed) {
        video::invalidate_probed_encoder();
      }

      // We want to prepare display only if there are no active sessions at
      // the moment. This should be done before probing encoders as it could
      // change the active displays.
#ifdef _WIN32
      // Resolve the session's virtual display first: it is the display the
      // helper then arranges, and on a repeat launch from the same client it
      // already exists and nothing moves.
      prepare_virtual_display_for_session(*launch_session);

      // Windows routes this through the display helper instead, because that
      // is the only path that can create a virtual display rather than merely
      // rearrange the ones already present.
      configure_display_via_helper(*launch_session);
#endif

#ifdef _WIN32
      VDISPLAY::ensure_display_result ensure_result {};
      if (!launch_session->virtual_display) {
        ensure_result = VDISPLAY::ensure_display();
      }
#endif

      // Probe encoders again before streaming to ensure our chosen
      // encoder matches the active GPU (which could have changed
      // due to hotplugging, driver crash, primary monitor change,
      // or any number of other factors).
      const bool encoder_probe_failed = video::probe_encoders();

#ifdef _WIN32
      VDISPLAY::cleanup_ensure_display(ensure_result, !encoder_probe_failed, false);
#endif

      if (encoder_probe_failed) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", "Failed to initialize video capture/encoding. Is a display connected and turned on?");

        return;
      }
    }

    auto encryption_mode = net::encryption_mode_for_address(request->remote_endpoint().address());
    if (!launch_session->rtsp_cipher && encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Encryption is mandatory for this host but unsupported by the client");
      tree.put("root.gamesession", 0);

      return;
    }

    // Checked here rather than on the way in, which is where the stop in the
    // doc comment slipped past it: `session_count()` above joins any session
    // that is still stopping, so its teardown, stream commands included, has
    // finished by now. 409 means another start won the race, which is also a
    // running desktop.
    if (!stream_commands::active()) {
      outcome = "the desktop session had stopped, so it was started again";
      if (const auto error = stream_commands::start(launch_session); error && error != 409) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", error);
        tree.put("root.<xmlattr>.status_message", "A stream start command failed");
        return;
      }
    }

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put(
      "root.sessionUrl0",
      std::format(
        "{}{}:{}",
        launch_session->rtsp_url_scheme,
        net::addr_to_url_escaped_string(request->local_endpoint().address()),
        static_cast<int>(rtsp_stream::RTSP_SETUP_PORT)
      )
    );
    tree.put("root.resume", 1);

    rtsp_stream::launch_session_raise(launch_session);

    // The session's own teardown reverts the display from here on.
    revert_display_configuration = false;
  }

  /**
   * @brief Check whether cel.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void cancel(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    tree.put("root.cancel", 1);
    tree.put("root.<xmlattr>.status_code", 200);

    BOOST_LOG(info) << "Cancel from "sv << request->remote_endpoint().address().to_string() << ": ending "sv
                    << rtsp_stream::session_count() << " streaming session(s) and the desktop session"sv;
    rtsp_stream::terminate_sessions();

    stream_commands::stop();

    // The display configuration is independent of the stream commands.
#ifdef _WIN32
    display_helper_integration::revert();
#endif
  }

  /**
   * @brief Write a JSON response on the paired HTTPS channel.
   *
   * @param response HTTP response object to populate.
   * @param status_code HTTP status code for the response.
   * @param body JSON document to serialize as the response body.
   */
  void send_json(resp_https_t response, SimpleWeb::StatusCode status_code, const nlohmann::json &body) {
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "application/json");
    response->write(status_code, body.dump(), headers);
    response->close_connection_after_response = true;
  }

  /**
   * @brief How long one clipboard long poll stays open before answering empty.
   *
   * Short enough that no NAT or router idle timer gets to reap the connection
   * first, long enough that the client's re-poll rate is a couple of requests a
   * minute rather than a polling loop. The client's own request timeout is
   * comfortably longer than this.
   */
  constexpr auto CLIPBOARD_POLL_WINDOW = std::chrono::seconds {25};

  /**
   * @brief Universal Clipboard: the client-to-host upload.
   *
   * `POST /clipboard/text` with `{"kind":"text","byteCount":N,"text":"..."}`.
   * Answers `{"sequence":N,"id":"...","applied":true}` once the Windows
   * clipboard thread has actually taken the text, which is what makes this
   * response the client's apply acknowledgement rather than a receipt for
   * having sent something.
   *
   * The handler returns immediately. The response object is captured and
   * completed from the clipboard window's thread, because the HTTPS server has
   * one event thread and waiting on Windows here would stall pairing, launch,
   * and every other request with it.
   */
  void clipboard_upload(resp_https_t response, req_https_t request) {
    // Every refusal says why in the log as well as in the body. The client
    // only ever saw "invalidPayload", and nothing on this side recorded which
    // of the checks below had failed.
    const auto refuse = [&response](std::string_view reason) {
      BOOST_LOG(warning) << "Clipboard upload refused: "sv << reason;
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", std::string {reason}}});
    };
    nlohmann::json body;
    try {
      body = nlohmann::json::parse(request->content.string());
    } catch (const std::exception &) {
      refuse("malformed_body");
      return;
    }

    // Every field is checked for shape before it is read. nlohmann's `value()`
    // and `operator[]` throw on a type mismatch, and a `[]` or a bare number is
    // valid JSON, so the unguarded form turns a hostile body into an exception
    // escaping the route. Simple-Web-Server catches that and drops the
    // connection, which is a worse answer than the 400 meant for it.
    if (!body.is_object()) {
      refuse("malformed_body");
      return;
    }

    const auto kind = body.find("kind");
    if (kind == body.end() || !kind->is_string()) {
      refuse("unsupported_kind");
      return;
    }
    const auto kind_name = kind->get<std::string>();

    // A file payload carries no bytes here, and at this point none exist: the
    // client has declared the file to Crate and sent nothing. What goes on the
    // Windows clipboard is a promise for that transfer, and the bytes are asked
    // for over Crate's own routes the first time somebody reads it. So this
    // route stays small whatever the file's size, and costs nothing at all for
    // a copy nobody pastes.
    if (kind_name == clipboard::KIND_FILE) {
      const auto transfer = body.find("transferID");
      const auto name = body.find("name");
      if (transfer == body.end() || !transfer->is_string() || name == body.end() || !name->is_string()) {
        refuse("malformed_body");
        return;
      }
      std::uint64_t size = 0;
      const auto declared = body.find("byteCount");
      if (declared != body.end() && declared->is_number_unsigned()) {
        size = declared->get<std::uint64_t>();
      }
      clipboard::upload_file(transfer->get<std::string>(), name->get<std::string>(), size, [response](clipboard::upload_answer_t answer) {
        if (!answer.accepted) {
          send_json(response, SimpleWeb::StatusCode::client_error_conflict, nlohmann::json {{"error", "no_active_session"}});
          return;
        }
        send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"sequence", answer.sequence}, {"id", answer.id}, {"applied", answer.applied}});
      });
      return;
    }

    // A rich copy names blobs the client has already uploaded with
    // `PUT /clipboard/blob`, one per representation. Every one must be in the
    // store with the size declared here, and together they must fit the cap.
    if (kind_name == clipboard::KIND_RICH) {
      const auto listed = body.find("representations");
      if (listed == body.end() || !listed->is_array() || listed->empty()) {
        refuse("malformed_body");
        return;
      }
      std::vector<clipboard::representation_t> representations;
      std::uint64_t total = 0;
      for (const auto &item : *listed) {
        if (!item.is_object()) {
          refuse("malformed_body");
          return;
        }
        const auto uti = item.find("uti");
        const auto id = item.find("id");
        const auto size = item.find("size");
        if (uti == item.end() || !uti->is_string() || id == item.end() || !id->is_string() ||
            size == item.end() || !size->is_number_unsigned()) {
          refuse("malformed_body");
          return;
        }
        clipboard::representation_t one;
        one.uti = uti->get<std::string>();
        one.blob = id->get<std::string>();
        one.size = size->get<std::uint64_t>();
        std::string path;
        std::uint64_t stored = 0;
        if (!clipboard::is_valid_uti(one.uti) || !clipboard::blob_file(one.blob, path, stored) || stored != one.size) {
          refuse("unknown_blob");
          return;
        }
        total += one.size;
        if (total > clipboard::MAX_RICH_BYTES) {
          refuse("too_large");
          return;
        }
        representations.push_back(std::move(one));
      }
      clipboard::upload_rich(std::move(representations), [response](clipboard::upload_answer_t answer) {
        if (!answer.accepted) {
          send_json(response, SimpleWeb::StatusCode::client_error_conflict, nlohmann::json {{"error", "no_active_session"}});
          return;
        }
        send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"sequence", answer.sequence}, {"id", answer.id}, {"applied", answer.applied}});
      });
      return;
    }

    if (kind_name != clipboard::KIND_TEXT) {
      refuse("unsupported_kind");
      return;
    }
    const auto payload = body.find("text");
    if (payload == body.end() || !payload->is_string()) {
      refuse("missing_text");
      return;
    }

    auto text = payload->get<std::string>();
    // The declared count is the check, not decoration: a body that arrived
    // short or was re-encoded on the way is refused rather than pasted.
    const auto declared = body.find("byteCount");
    if (declared != body.end()) {
      if (!declared->is_number_unsigned() || declared->get<std::uint64_t>() != text.size()) {
        refuse("byte_count_mismatch");
        return;
      }
    }
    if (!clipboard::is_valid_utf8(text)) {
      refuse("invalid_utf8");
      return;
    }

    clipboard::upload_text(std::move(text), [response](clipboard::upload_answer_t answer) {
      if (!answer.accepted) {
        send_json(response, SimpleWeb::StatusCode::client_error_conflict, nlohmann::json {{"error", "no_active_session"}});
        return;
      }
      send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"sequence", answer.sequence}, {"id", answer.id}, {"applied", answer.applied}});
    });
  }

  /**
   * @brief Universal Clipboard: the host-to-client long poll.
   *
   * `GET /clipboard/events?after=<sequence>` stays open until the broker
   * publishes something newer, the poll window closes, or the stream ends. The
   * handler registers a waiter and returns, so the single HTTPS event thread is
   * never the one waiting.
   *
   * Three shapes come back, all 200:
   * - a host item, which the client applies to its own clipboard;
   * - `{"sequence":N,"origin":"client"}`, meaning the newest item is the
   *   client's own upload and the cursor should move past it;
   * - `{"sequence":N,"origin":"none"}` when the window closed with nothing new.
   */
  void clipboard_events(resp_https_t response, req_https_t request) {
    std::uint64_t after = 0;
    try {
      const auto args = request->parse_query_string();
      after = std::stoull(get_arg(args, "after", "0"));
    } catch (const std::exception &) {
      after = 0;
    }

    clipboard::wait_for_item(after, CLIPBOARD_POLL_WINDOW, [response](clipboard::poll_answer_t answer) {
      switch (answer.result) {
        case clipboard::poll_result_e::item:
          if (answer.item.kind == clipboard::KIND_FILE) {
            nlohmann::json body {{"sequence", answer.item.sequence}, {"origin", "host"}, {"id", answer.item.id}, {"kind", answer.item.kind}, {"byteCount", answer.item.size}, {"crateId", answer.item.crate_id}, {"name", answer.item.name}, {"skipped", answer.item.skipped}, {"text", ""}};
            // A folder carries its manifest, parents before children, so the
            // client builds the tree in one pass and fetches only what somebody
            // opens. Absent for a single file, which keeps that shape unchanged.
            if (!answer.item.entries.empty()) {
              nlohmann::json listed = nlohmann::json::array();
              for (const auto &entry : answer.item.entries) {
                nlohmann::json one {{"path", entry.path}};
                if (entry.directory) {
                  one["directory"] = true;
                } else {
                  one["id"] = entry.transfer_id;
                  one["size"] = entry.size;
                }
                listed.push_back(std::move(one));
              }
              body["entries"] = std::move(listed);
            }
            send_json(response, SimpleWeb::StatusCode::success_ok, body);
            return;
          }
          if (answer.item.kind == clipboard::KIND_RICH) {
            nlohmann::json listed = nlohmann::json::array();
            for (const auto &one : answer.item.representations) {
              listed.push_back(nlohmann::json {{"uti", one.uti}, {"id", one.blob}, {"size", one.size}});
            }
            send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"sequence", answer.item.sequence}, {"origin", "host"}, {"id", answer.item.id}, {"kind", answer.item.kind}, {"byteCount", answer.item.size}, {"text", ""}, {"representations", std::move(listed)}});
            return;
          }
          send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"sequence", answer.item.sequence}, {"origin", "host"}, {"id", answer.item.id}, {"kind", answer.item.kind}, {"byteCount", answer.item.text.size()}, {"text", answer.item.text}});
          return;
        case clipboard::poll_result_e::cursor:
          send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"sequence", answer.sequence}, {"origin", "client"}});
          return;
        case clipboard::poll_result_e::idle:
          send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"sequence", answer.sequence}, {"origin", "none"}});
          return;
        case clipboard::poll_result_e::ended:
          send_json(response, SimpleWeb::StatusCode::client_error_conflict, nlohmann::json {{"error", "no_active_session"}});
          return;
      }
    });
  }

  /**
   * @brief Universal Clipboard: take one representation of a rich copy.
   *
   * `PUT /clipboard/blob?uti=public.png` with the bytes as the body answers
   * `{"id":"b-1","size":N}`. The clipboard's own route, not Crate's: images and
   * styled text travel whether or not file transfer is on. The body is taken on
   * the event thread, which already has it, and written on a thread of its own.
   */
  void clipboard_blob_put(resp_https_t response, req_https_t request) {
    const auto args = request->parse_query_string();
    const auto uti = get_arg(args, "uti", "");
    if (!clipboard::is_valid_uti(uti)) {
      BOOST_LOG(warning) << "Clipboard blob refused: malformed_type"sv;
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "malformed_type"}});
      return;
    }
    auto bytes = request->content.string();
    if (bytes.size() > clipboard::MAX_RICH_BYTES) {
      BOOST_LOG(warning) << "Clipboard blob refused: too_large, "sv << bytes.size() << " bytes"sv;
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "too_large"}});
      return;
    }
    std::thread([response, uti = std::string {uti}, bytes = std::move(bytes)]() {
      std::string id;
      if (!clipboard::store_blob(uti, bytes, id)) {
        if (!clipboard::session_active()) {
          send_json(response, SimpleWeb::StatusCode::client_error_conflict, nlohmann::json {{"error", "no_active_session"}});
          return;
        }
        BOOST_LOG(warning) << "Clipboard blob refused: store_failed"sv;
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "store_failed"}});
        return;
      }
      send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"id", id}, {"size", bytes.size()}});
    }).detach();
  }

  /**
   * @brief Universal Clipboard: one representation of a rich copy made here.
   *
   * `GET /clipboard/blob?id=b-1` answers the bytes whole. A representation is
   * bounded by `clipboard::MAX_RICH_BYTES`, so there are no ranges: one request
   * per representation, read on a thread of its own.
   */
  void clipboard_blob_get(resp_https_t response, req_https_t request) {
    const auto args = request->parse_query_string();
    const auto id = std::string {get_arg(args, "id", "")};
    std::thread([response, id]() {
      std::string path;
      std::uint64_t size = 0;
      if (!clipboard::blob_file(id, path, size)) {
        BOOST_LOG(warning) << "Clipboard blob "sv << id << " refused: unknown_blob"sv;
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "unknown_blob"}});
        return;
      }
      std::ifstream file {clipboard::path_from_utf8(path), std::ios::binary};
      std::string bytes(static_cast<std::size_t>(size), '\0');
      if (!file || !file.read(bytes.data(), static_cast<std::streamsize>(size))) {
        BOOST_LOG(warning) << "Clipboard blob "sv << id << " could not be read"sv;
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "unreadable_blob"}});
        return;
      }
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/octet-stream");
      response->write(SimpleWeb::StatusCode::success_ok, bytes, headers);
    }).detach();
  }

  /**
   * @brief Refuses a Crate request and says why in the log.
   *
   * The client maps these to a handful of errors, and the host used to log
   * none of them, so a refused range or offer left nothing on this side that
   * named which check had failed.
   */
  void refuse_crate(const resp_https_t &response, SimpleWeb::StatusCode status, std::string_view route, std::string_view reason) {
    BOOST_LOG(warning) << "Crate "sv << route << " refused: "sv << reason;
    send_json(response, status, nlohmann::json {{"error", std::string {reason}}});
  }

  /**
   * @brief Caracal Crate: register what the client is about to be able to send.
   *
   * Two shapes. One file is `{"name":"x.txt","size":123}` answering
   * `{"id":"c-1"}` — unchanged, byte for byte, from before folders existed.
   *
   * A folder is `{"name":"project","entries":[{"path":"a/b.txt","size":9},
   * {"path":"a","directory":true}]}`, answering
   * `{"id":"s-1","entries":[{"path":"a/b.txt","id":"c-2"},{"path":"a"}]}` — one
   * transfer id per file, none for a directory, in the order they were declared.
   *
   * Destinations are created at full length here, so a disk that cannot hold the
   * set fails now rather than at ninety percent — and a set is created whole or
   * not at all, because a folder missing files nobody can name is worse than one
   * that never arrived.
   */
  void crate_offer(resp_https_t response, req_https_t request) {
    nlohmann::json body;
    try {
      body = nlohmann::json::parse(request->content.string());
    } catch (const std::exception &) {
      refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "offer", "malformed_body");
      return;
    }
    if (!body.is_object()) {
      refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "offer", "malformed_body");
      return;
    }
    const auto name = body.find("name");
    if (name == body.end() || !name->is_string()) {
      refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "offer", "malformed_body");
      return;
    }

    // A manifest means a folder. Checked before `size`, because a set has no
    // single size and sending one would be a lie the client had to invent.
    const auto entries = body.find("entries");
    if (entries != body.end() && entries->is_array()) {
      std::vector<crate::entry_t> wanted;
      wanted.reserve(entries->size());
      for (const auto &item : *entries) {
        if (!item.is_object()) {
          refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "offer", "malformed_body");
          return;
        }
        crate::entry_t entry;
        const auto path = item.find("path");
        if (path == item.end() || !path->is_string()) {
          refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "offer", "malformed_body");
          return;
        }
        entry.path = path->get<std::string>();
        const auto directory = item.find("directory");
        entry.directory = directory != item.end() && directory->is_boolean() && directory->get<bool>();
        const auto entry_size = item.find("size");
        if (!entry.directory && entry_size != item.end() && entry_size->is_number_unsigned()) {
          entry.size = entry_size->get<std::uint64_t>();
        }
        wanted.push_back(std::move(entry));
      }

      std::string set_id;
      std::vector<crate::entry_t> granted;
      if (!crate::offer_set_from_client(wanted, name->get<std::string>(), set_id, granted)) {
        refuse_crate(response, SimpleWeb::StatusCode::client_error_conflict, "offer", "offer_refused");
        return;
      }
      nlohmann::json answer_entries = nlohmann::json::array();
      for (const auto &entry : granted) {
        nlohmann::json one {{"path", entry.path}};
        if (entry.directory) {
          one["directory"] = true;
        } else {
          one["id"] = entry.transfer_id;
          one["size"] = entry.size;
        }
        answer_entries.push_back(std::move(one));
      }
      send_json(response, SimpleWeb::StatusCode::success_ok,
                nlohmann::json {{"id", set_id}, {"name", name->get<std::string>()}, {"entries", answer_entries}});
      return;
    }

    const auto size = body.find("size");
    if (size == body.end() || !size->is_number_unsigned()) {
      refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "offer", "malformed_body");
      return;
    }

    auto id = crate::offer_from_client(name->get<std::string>(), size->get<std::uint64_t>());
    if (id.empty()) {
      refuse_crate(response, SimpleWeb::StatusCode::client_error_conflict, "offer", "offer_refused");
      return;
    }
    crate::transfer_t transfer;
    crate::find(id, transfer);
    BOOST_LOG(info) << "Crate client to host: "sv << transfer.size << " bytes, id "sv << id;
    send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"id", id}, {"name", transfer.name}});
  }

  /**
   * @brief Caracal Crate: one byte range, either way.
   *
   * `GET /crate/blob?id=&offset=&length=` reads from a host file;
   * `PUT /crate/blob?id=&offset=` writes into one the client is sending. Ranges
   * may arrive in any order and on any connection, which is what lets several
   * be in flight at once.
   *
   * Both touch a disk, so both are dispatched to a worker rather than run on
   * the single HTTPS event thread. Sending a file through that thread would
   * stall `/serverinfo`, the clipboard, and every other request behind it.
   */
  void crate_blob_get(resp_https_t response, req_https_t request) {
    const auto args = request->parse_query_string();
    const auto id = get_arg(args, "id", "");
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    try {
      offset = std::stoull(get_arg(args, "offset", "0"));
      length = std::stoull(get_arg(args, "length", "0"));
    } catch (const std::exception &) {
      refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "GET blob", "malformed_range");
      return;
    }

    crate_pool.push([response, id = std::string {id}, offset, length]() {
      std::string bytes;
      if (!crate::read_range(id, offset, length, bytes)) {
        refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "GET blob", "bad_range");
        return;
      }
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/octet-stream");
      response->write(SimpleWeb::StatusCode::success_ok, bytes, headers);
      // The connection is deliberately *not* closed.
      //
      // Closing it after every range made each one pay for a fresh TLS
      // handshake, and a transfer is a hundred ranges or more: measured at
      // 8.5 MB/s downloading the same file that uploads at 66 MB/s, an eight
      // to one gap explained entirely by handshakes. The upload path never
      // closed and never had the problem.
      //
      // A reused connection can still be dropped by the far end, which is a
      // real thing that happens - but the client retries a range rather than
      // failing the transfer, and a range is idempotent, so a drop now costs
      // one request instead of the whole file.
    });
  }

  void crate_blob_put(resp_https_t response, req_https_t request) {
    const auto args = request->parse_query_string();
    const auto id = get_arg(args, "id", "");
    std::uint64_t offset = 0;
    try {
      offset = std::stoull(get_arg(args, "offset", "0"));
    } catch (const std::exception &) {
      refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "PUT blob", "malformed_range");
      return;
    }

    // Read the body on the event thread, which has it already, and do the write
    // on a worker.
    auto bytes = request->content.string();
    crate_pool.push([response, id = std::string {id}, offset, bytes = std::move(bytes)]() {
      if (!crate::write_range(id, offset, bytes)) {
        refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "PUT blob", "bad_range");
        return;
      }
      send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"received", bytes.size()}});
    });
  }

  /**
   * @brief Caracal Crate: finish and verify a client-to-host transfer.
   *
   * `POST /crate/commit` with `{"id":"c-1","sha256":"..."}` answers
   * `{"path":"C:\\..."}`. The whole file is hashed on a worker and compared
   * with what the client declared; a mismatch deletes it rather than landing
   * something subtly wrong where somebody will open it later.
   */
  void crate_commit(resp_https_t response, req_https_t request) {
    nlohmann::json body;
    try {
      body = nlohmann::json::parse(request->content.string());
    } catch (const std::exception &) {
      refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "commit", "malformed_body");
      return;
    }
    if (!body.is_object()) {
      refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "commit", "malformed_body");
      return;
    }
    const auto id = body.find("id");
    if (id == body.end() || !id->is_string()) {
      refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "commit", "malformed_body");
      return;
    }
    const auto digest = body.find("sha256");
    std::string expected = digest != body.end() && digest->is_string() ? digest->get<std::string>() : std::string {};

    crate_pool.push([response, id = id->get<std::string>(), expected = std::move(expected)]() {
      std::string path;
      if (!crate::commit_from_client(id, expected, path)) {
        refuse_crate(response, SimpleWeb::StatusCode::client_error_bad_request, "commit", "commit_failed");
        return;
      }
      BOOST_LOG(debug) << "Crate client to host: complete and verified, id "sv << id;
      send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"path", path}});
    });
  }

  /**
   * @brief Caracal Crate: which transfer the client should start sending.
   *
   * `GET /crate/pull` holds open until a lazily-declared Mac-to-Windows file is
   * actually read on this side, then answers `{"id":"c-1"}`. On timeout it
   * answers 204 and the client asks again.
   *
   * This route exists because of an asymmetry that has no way around it: the
   * host is an HTTP server and cannot ask the client for anything. A copy on
   * the Mac declares a file and sends nothing; when Explorer finally reads it,
   * the read has to *become* something the client can see. This is that.
   *
   * Held on a worker, never the event thread — it blocks for up to
   * `CRATE_PULL_POLL` and would otherwise stall `/serverinfo`, the clipboard,
   * and every other request behind it. Same reason the clipboard's own long
   * poll does this.
   */
  /// How long a pull poll waits before answering "nothing yet".
  ///
  /// Shorter than the clipboard's forty seconds on purpose: a paste is a person
  /// waiting, and an idle reconnect costs one request every twenty seconds.
  constexpr auto CRATE_PULL_POLL = 20s;

  void crate_pull(resp_https_t response, req_https_t request) {
    // `crate_pool`, never `task_pool`. That pool has one thread and the input
    // message pump is a task on it, so parking it here for twenty seconds does
    // not delay input - it stops it. The client holds this poll open for the
    // whole session, because that is how it is told somebody pasted, so the
    // parking would be permanent. Measured: about one input message every
    // twenty seconds, in three streams running.
    crate_pool.push([response]() {
      std::string id;
      if (!crate::await_pull_request(id, CRATE_PULL_POLL)) {
        // Nothing yet, or the session ended while waiting. Either way the
        // client's answer is to ask again if it is still streaming.
        send_json(response, SimpleWeb::StatusCode::success_no_content, nlohmann::json::object());
        return;
      }
      BOOST_LOG(debug) << "Crate asked the client to send "sv << id;
      send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"id", id}});
    });
  }

#ifdef _WIN32
  /**
   * @brief Strict base64 for the color-profile body. Rejects anything that is
   * not canonical: wrong length, characters outside the alphabet, or data
   * after the padding. The decoded bytes go on to be parsed as an ICC file,
   * so the decoder refusing garbage early keeps the parser's job small.
   */
  std::optional<std::vector<std::uint8_t>> decode_base64_strict(const std::string &text) {
    static constexpr auto value_of = [](const char c) -> int {
      if (c >= 'A' && c <= 'Z') {
        return c - 'A';
      }
      if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
      }
      if (c >= '0' && c <= '9') {
        return c - '0' + 52;
      }
      if (c == '+') {
        return 62;
      }
      if (c == '/') {
        return 63;
      }
      return -1;
    };

    if (text.empty() || text.size() % 4 != 0) {
      return std::nullopt;
    }
    std::size_t padding = 0;
    if (text.back() == '=') {
      padding = text[text.size() - 2] == '=' ? 2 : 1;
    }

    std::vector<std::uint8_t> out;
    out.reserve(text.size() / 4 * 3);
    for (std::size_t i = 0; i < text.size(); i += 4) {
      int values[4];
      for (std::size_t j = 0; j < 4; ++j) {
        const char c = text[i + j];
        if (c == '=') {
          // '=' is only valid inside the final group's padding positions.
          if (i + 4 != text.size() || j < 4 - padding) {
            return std::nullopt;
          }
          values[j] = 0;
          continue;
        }
        values[j] = value_of(c);
        if (values[j] < 0) {
          return std::nullopt;
        }
      }
      const std::uint32_t chunk = (values[0] << 18) | (values[1] << 12) | (values[2] << 6) | values[3];
      out.push_back(static_cast<std::uint8_t>(chunk >> 16));
      if (i + 4 != text.size() || padding < 2) {
        out.push_back(static_cast<std::uint8_t>(chunk >> 8));
      }
      if (i + 4 != text.size() || padding < 1) {
        out.push_back(static_cast<std::uint8_t>(chunk));
      }
    }
    return out;
  }

  /// A Mac display profile is a few hundred bytes to a few hundred KB; a
  /// pathological cLUT profile tops out around 2 MB. Anything bigger is not a
  /// display profile.
  constexpr std::size_t COLOR_PROFILE_MAX_ICC_BYTES = 4 * 1024 * 1024;

  /**
   * @brief Caracal Color: apply the client display's color identity.
   *
   * `POST /color-profile/apply` with the negotiated mode, the raw ICC bytes
   * of the client's display profile, and a parametric summary for the
   * LUT-profile fallback. Fires after the stream is running, off the connect
   * path, and re-fires idempotently on every reconnect. The reply tells the
   * client which mechanism the host actually achieved so the client's own
   * tagging switch never runs ahead of reality.
   */
  void color_profile_apply(resp_https_t response, req_https_t request) {
    nlohmann::json body;
    try {
      body = nlohmann::json::parse(request->content.string());
    } catch (const std::exception &) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "malformed_body"}});
      return;
    }
    if (!body.is_object()) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "malformed_body"}});
      return;
    }

    const auto mode = body.find("mode");
    if (mode == body.end() || !mode->is_string()) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "invalid_mode"}});
      return;
    }
    const auto mode_name = mode->get<std::string>();
    if (mode_name != "sdr" && mode_name != "hdr") {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "invalid_mode"}});
      return;
    }

    platf::color_mirror::apply_request_t apply;
    apply.hdr_mode = mode_name == "hdr";

    const auto matrix_shaper = body.find("profileIsMatrixShaper");
    if (matrix_shaper != body.end()) {
      if (!matrix_shaper->is_boolean()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "malformed_body"}});
        return;
      }
      apply.icc_is_matrix_shaper = matrix_shaper->get<bool>();
    }

    const auto icc = body.find("iccBase64");
    if (icc != body.end()) {
      if (!icc->is_string()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "invalid_icc"}});
        return;
      }
      const auto &encoded = icc->get_ref<const std::string &>();
      if (encoded.size() > (COLOR_PROFILE_MAX_ICC_BYTES / 3) * 4 + 4) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "icc_too_large"}});
        return;
      }
      auto decoded = decode_base64_strict(encoded);
      if (!decoded || decoded->size() > COLOR_PROFILE_MAX_ICC_BYTES) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "invalid_icc"}});
        return;
      }
      apply.icc = std::move(*decoded);
    }

    const auto name = body.find("profileName");
    if (name != body.end()) {
      if (!name->is_string()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "malformed_body"}});
        return;
      }
      apply.profile_name = name->get<std::string>().substr(0, 128);
    }

    const auto parametric = body.find("parametric");
    if (parametric != body.end() && parametric->is_object()) {
      auto read_xy = [&](const char *key, double (&out)[2]) {
        const auto found = parametric->find(key);
        if (found == parametric->end() || !found->is_array() || found->size() != 2) {
          return false;
        }
        for (std::size_t i = 0; i < 2; ++i) {
          const auto &v = (*found)[i];
          if (!v.is_number()) {
            return false;
          }
          out[i] = v.get<double>();
          if (!(out[i] >= 0.0 && out[i] <= 1.0)) {
            return false;
          }
        }
        return true;
      };

      auto read_number = [&](const char *key, double &out, const double low, const double high) {
        const auto found = parametric->find(key);
        if (found == parametric->end()) {
          return true;  // optional
        }
        if (!found->is_number()) {
          return false;
        }
        out = std::clamp(found->get<double>(), low, high);
        return true;
      };

      auto &p = apply.parametric;
      bool ok = read_xy("redXY", p.red_xy) && read_xy("greenXY", p.green_xy) &&
                read_xy("blueXY", p.blue_xy) && read_xy("whiteXY", p.white_xy);
      if (ok) {
        const auto transfer = parametric->find("transfer");
        if (transfer != parametric->end() && transfer->is_string()) {
          p.transfer = transfer->get<std::string>();
        } else {
          p.transfer = "srgb";
        }
        // The transfer vocabulary is closed on the host on purpose: an
        // unknown curve name must not silently become some other curve.
        if (p.transfer != "srgb" && p.transfer != "gamma" && p.transfer != "bt709") {
          ok = false;
        }
      }
      double sdr_white = 0.0;
      ok = ok && read_number("gamma", p.gamma, 0.5, 5.0) &&
           read_number("maxLuminanceNits", p.max_luminance_nits, 0.0, 10000.0) &&
           read_number("minLuminanceNits", p.min_luminance_nits, 0.0, 10.0) &&
           read_number("sdrWhiteNits", sdr_white, 0.0, 10000.0);
      if (ok) {
        p.sdr_white_nits = static_cast<int>(sdr_white);
        p.valid = true;
      } else {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "invalid_parametric"}});
        return;
      }
    }

    if ((!apply.icc_is_matrix_shaper || apply.icc.empty()) && !apply.parametric.valid) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"error", "no_usable_source"}});
      return;
    }

    platf::color_mirror::apply_async(std::move(apply), [response](const platf::color_mirror::apply_reply_t &reply) {
      nlohmann::json out {
        {"applied", reply.applied},
        {"mechanism", reply.mechanism},
        {"slot", reply.slot},
        {"source", reply.source},
        {"hostDisplayMode", reply.host_display_mode},
        {"profile", reply.profile},
      };
      if (reply.applied) {
        send_json(response, SimpleWeb::StatusCode::success_ok, out);
        return;
      }
      out["error"] = reply.error;
      auto status = SimpleWeb::StatusCode::server_error_internal_server_error;
      if (reply.error == "mode_conflict" || reply.error == "undo_outstanding" || reply.error == "no_active_session") {
        status = SimpleWeb::StatusCode::client_error_conflict;
      } else if (reply.error == "profile_unusable") {
        status = SimpleWeb::StatusCode::client_error_bad_request;
      }
      send_json(response, status, out);
    });
  }

  /**
   * @brief Answer 403 to a paired client that isn't the one streaming, and log it.
   */
  void refuse_not_stream_owner(resp_https_t response, req_https_t request) {
    BOOST_LOG(warning) << "Refused "sv << request->path << " from "sv << request->remote_endpoint().address().to_string()
                       << ": a different client owns the running stream (403)"sv;
    send_json(response, SimpleWeb::StatusCode::client_error_forbidden, nlohmann::json {{"error", "not_stream_owner"}});
  }

  /**
   * @brief Wrap the color-profile route with stream-owner authorization.
   *
   * Same shape as require_stream_owner/require_crate_owner below, keyed on
   * Caracal Color's own session so that turning clipboard or Crate off does
   * not take the color mirror with it, and vice versa. The session starts
   * only when the host's caracal_color toggle is on, which is what makes an
   * off switch read as 409 here rather than a distinct error.
   */
  template<class Handler>
  auto require_color_owner(https_server_t &server, Handler handler) {
    return require_paired_client(server, [handler = std::move(handler)](resp_https_t response, req_https_t request, const std::string &client_certificate) mutable {
      if (!platf::color_mirror::session_active()) {
        send_json(response, SimpleWeb::StatusCode::client_error_conflict, nlohmann::json {{"error", "no_active_session"}});
        return;
      }
      if (!platf::color_mirror::owns_session(client_certificate)) {
        refuse_not_stream_owner(response, request);
        return;
      }
      handler(response, request);
    });
  }
#endif

  /**
   * @brief Wrap a Crate route with stream-owner authorization.
   *
   * Identical in shape and reasoning to require_stream_owner below, but keyed
   * on Crate's own session so that turning Caracal Clipboard off does not also
   * take file transfer with it.
   */
  template<class Handler>
  auto require_crate_owner(https_server_t &server, Handler handler) {
    return require_paired_client(server, [handler = std::move(handler)](resp_https_t response, req_https_t request, const std::string &client_certificate) mutable {
      if (!crate::session_active()) {
        send_json(response, SimpleWeb::StatusCode::client_error_conflict, nlohmann::json {{"error", "no_active_session"}});
        return;
      }
      if (!crate::owns_session(client_certificate)) {
        refuse_not_stream_owner(response, request);
        return;
      }
      handler(response, request);
    });
  }

  /**
   * @brief Wrap a clipboard route with stream-owner authorization.
   *
   * Paired is not enough for these two. The desktop's clipboard belongs to
   * whoever is streaming it, so a second paired client is refused with 403 and
   * any request outside a running stream is refused with 409. Both checks are
   * on top of the stored-certificate check `require_paired_client` performs.
   */
  template<class Handler>
  auto require_stream_owner(https_server_t &server, Handler handler) {
    return require_paired_client(server, [handler = std::move(handler)](resp_https_t response, req_https_t request, const std::string &client_certificate) mutable {
      if (!clipboard::session_active()) {
        send_json(response, SimpleWeb::StatusCode::client_error_conflict, nlohmann::json {{"error", "no_active_session"}});
        return;
      }
      if (!clipboard::owns_session(client_certificate)) {
        refuse_not_stream_owner(response, request);
        return;
      }
      handler(response, request);
    });
  }

  /**
   * @brief Serve the configuration schema, current values, and version token.
   *
   * Reachable only by a paired, enabled client: the HTTPS server verifies the
   * client certificate before any resource handler runs. The document itself
   * is built by host_config, which the in-process UI calls directly, so both
   * render the same schema and neither can drift from the other.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void get_config(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);
    send_json(response, SimpleWeb::StatusCode::success_ok, host_config::get());
  }

  /**
   * @brief Ask Caracal to restart after acknowledging the paired client.
   *
   * Caracal owns the restart mechanism because the correct path depends on
   * whether this process is service-hosted or standalone. The short delayed
   * task gives the HTTP server time to flush its acknowledgement before the
   * process tears down its listeners.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void post_restart(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);
    send_json(response, SimpleWeb::StatusCode::success_ok,
              nlohmann::json {{"status", true}});
    task_pool.pushDelayed([]() {
      BOOST_LOG(info) << "Restart requested over the paired host API"sv;
      platf::restart();
    }, 250ms);
  }

  /**
   * @brief Validate and persist configuration changes from a paired client.
   *
   * Body: { "config_version": "<token from GET>", "settings": { key: value or null } }.
   * Everything past the body parse is host_config::apply, shared with the local
   * UI: schema validation, the all-or-nothing rejection, the stale-token 409,
   * the atomic merge-and-write, and the three effect buckets.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void post_config(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    std::stringstream ss;
    ss << request->content.rdbuf();

    nlohmann::json body;
    try {
      body = nlohmann::json::parse(ss.str());
    } catch (const std::exception &e) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"status", false}, {"error", std::string {"Malformed JSON body: "} + e.what()}});
      return;
    }

    if (!body.is_object() || !body.contains("config_version") || !body.at("config_version").is_string() || !body.contains("settings") || !body.at("settings").is_object()) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"status", false}, {"error", "Body must be an object with a string 'config_version' and an object 'settings'"}});
      return;
    }

    const auto result = host_config::apply(body.at("config_version").get<std::string>(), body.at("settings"));
    auto code = SimpleWeb::StatusCode::client_error_bad_request;
    switch (result.status) {
      case 200:
        code = SimpleWeb::StatusCode::success_ok;
        break;
      case 409:
        code = SimpleWeb::StatusCode::client_error_conflict;
        break;
      case 500:
        code = SimpleWeb::StatusCode::server_error_internal_server_error;
        break;
      default:
        break;
    }
    send_json(response, code, result.body);
  }

  /**
   * @brief Build the paired-client list for the pairing-management endpoint.
   *
   * Richer than get_all_clients: every entry also carries the certificate
   * fingerprint (SHA-256 over the DER, the form jumpstart prints) and the
   * pairing time, so the native app can show and manage devices without the
   * web UI.
   *
   * @return JSON array of {name, uuid, fingerprint, paired_at, enabled}.
   */
  nlohmann::json pairing_clients_json() {  // NOLINT(misc-use-internal-linkage): declared in nvhttp.h for the in-process UI
    std::lock_guard lg {trust_mutex};
    nlohmann::json clients = nlohmann::json::array();
    for (const auto &named_cert : client_root.named_devices) {
      nlohmann::json entry;
      entry["name"] = named_cert.name;
      entry["uuid"] = named_cert.uuid;
      entry["enabled"] = named_cert.enabled;
      entry["fingerprint"] = jumpstart::cert_fingerprint(named_cert.cert);
      entry["paired_at"] = named_cert.paired_at > 0 ? nlohmann::json(named_cert.paired_at) : nlohmann::json(nullptr);
      clients.push_back(std::move(entry));
    }
    return clients;
  }

  /**
   * @brief List paired clients over the paired channel.
   *
   * Reachable only by a paired, enabled client: the HTTPS server verifies the
   * client certificate before any resource handler runs. Also reports whether
   * a PIN pairing is currently waiting for its PIN, so the native app can raise
   * its accept-PIN prompt.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void get_clients(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);
    const auto state = pairing_state();
    send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {
      {"clients", pairing_clients_json()},
      {"pairing_in_progress", state.value("waiting", false)},
    });
  }

  /**
   * @brief Remove a paired client by UUID over the paired channel.
   *
   * Body: { "uuid": "<uuid from GET /pairing/clients>" }. unpair_client drops
   * the entry and rebuilds the TLS trust chain, so the removed certificate can
   * no longer connect.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void post_unpair(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    std::stringstream ss;
    ss << request->content.rdbuf();

    nlohmann::json body;
    try {
      body = nlohmann::json::parse(ss.str());
    } catch (const std::exception &e) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"status", false}, {"error", std::string {"Malformed JSON body: "} + e.what()}});
      return;
    }

    if (!body.is_object() || !body.contains("uuid") || !body.at("uuid").is_string() || body.at("uuid").get_ref<const std::string &>().empty()) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"status", false}, {"error", "Body must be an object with a non-empty string 'uuid'"}});
      return;
    }

    const auto uuid = body.at("uuid").get<std::string>();
    if (!unpair_client(uuid)) {
      send_json(response, SimpleWeb::StatusCode::client_error_not_found, nlohmann::json {{"status", false}, {"error", "No paired client with that uuid"}});
      return;
    }

    send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"status", true}, {"uuid", uuid}});
  }

  /**
   * @brief Rename a paired client by UUID over the paired channel.
   *
   * Body: { "uuid": "<uuid from GET /pairing/clients>", "name": "..." }. The
   * same rule as the host's own window: clean_client_name trims the name and
   * says why when it refuses one.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void post_rename(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    std::stringstream ss;
    ss << request->content.rdbuf();

    nlohmann::json body;
    try {
      body = nlohmann::json::parse(ss.str());
    } catch (const std::exception &e) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"status", false}, {"error", std::string {"Malformed JSON body: "} + e.what()}});
      return;
    }

    if (!body.is_object() || !body.contains("uuid") || !body.at("uuid").is_string() || body.at("uuid").get_ref<const std::string &>().empty() || !body.contains("name") || !body.at("name").is_string()) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"status", false}, {"error", "Body must be an object with a non-empty string 'uuid' and a string 'name'"}});
      return;
    }

    std::string why;
    const auto name = clean_client_name(body.at("name").get<std::string>(), why);
    if (name.empty()) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"status", false}, {"error", why}});
      return;
    }

    const auto uuid = body.at("uuid").get<std::string>();
    if (!rename_client(uuid, name)) {
      send_json(response, SimpleWeb::StatusCode::client_error_not_found, nlohmann::json {{"status", false}, {"error", "No paired client with that uuid"}});
      return;
    }

    BOOST_LOG(info) << "Renamed client "sv << uuid << " to \""sv << name << "\" over the paired channel"sv;
    send_json(response, SimpleWeb::StatusCode::success_ok, nlohmann::json {{"status", true}, {"uuid", uuid}, {"name", name}});
  }

  /**
   * @brief Accept a 4-digit pairing PIN over the paired channel.
   *
   * Body: { "pin": "1234", "name": "<device name>" }. A wrapper over
   * nvhttp::accept_pin, which the host's own window calls directly, so a
   * remote client and the person standing at the machine get the same
   * validation, the same rate limiting and the same answers.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void post_pairing_pin(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    std::stringstream ss;
    ss << request->content.rdbuf();

    nlohmann::json body;
    try {
      body = nlohmann::json::parse(ss.str());
    } catch (const std::exception &e) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"status", false}, {"error", std::string {"Malformed JSON body: "} + e.what()}});
      return;
    }

    if (!body.is_object() || !body.contains("pin") || !body.at("pin").is_string()) {
      send_json(response, SimpleWeb::StatusCode::client_error_bad_request, nlohmann::json {{"status", false}, {"error", "Body must be an object with a string 'pin'"}});
      return;
    }

    const auto pin_value = body.at("pin").get<std::string>();
    const auto name = body.value("name", "Paired client");
    const auto result = accept_pin(pin_value, name);
    auto code = SimpleWeb::StatusCode::client_error_bad_request;
    switch (result.status) {
      case 200:
        code = SimpleWeb::StatusCode::success_ok;
        break;
      case 409:
        code = SimpleWeb::StatusCode::client_error_conflict;
        break;
      case 429:
        code = SimpleWeb::StatusCode::client_error_too_many_requests;
        break;
      default:
        break;
    }
    send_json(response, code, result.body);
  }

  /**
   * @brief Best-effort cleanup for an interrupted pre-pair handshake.
   */
  void unpair_request(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto done = util::fail_guard([&]() {
      std::ostringstream data;
      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    const auto args = request->parse_query_string();
    const auto unique_id = get_arg(args, "uniqueid");
    {
      std::lock_guard lock {pairing_mutex};
      if (const auto found = map_id_sess.find(unique_id); found != map_id_sess.end()) {
        release_parked_response(found->second, 400, "Pairing cancelled");
        map_id_sess.erase(found);
      }
    }
    tree.put("root.<xmlattr>.status_code", 200);
  }

  void setup(const std::string &pkey, const std::string &cert) {
    conf_intern.pkey = pkey;
    conf_intern.servercert = cert;
  }

  /**
   * @brief Check whether a paired client certificate is allowed to connect.
   *
   * @param cert_pem PEM-encoded client certificate to look up.
   * @return True when the client certificate belongs to an enabled device.
   */
  bool is_client_enabled(const std::string_view cert_pem);

  void start() {
    platf::set_thread_name("nvhttp");
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    auto port_https = API_PORT;
    auto address_family = net::af_from_enum_string(config::sunshine.address_family);

    bool clean_slate = config::sunshine.flags[config::flag::FRESH_STATE];

    if (!clean_slate) {
      std::lock_guard lg {trust_mutex};
      load_state();
      remove_legacy_self_pairings();
    }

    auto pkey = file_handler::read_file(config::nvhttp.pkey.c_str());
    auto cert = file_handler::read_file(config::nvhttp.cert.c_str());
    setup(pkey, cert);

    // resume doesn't always get the parameter "localAudioPlayMode"
    // launch will store it in host_audio
    bool host_audio {};

    https_server_t https_server {config::nvhttp.cert, config::nvhttp.pkey};

    https_server.identify_client = [](SSL *ssl) -> std::string {
      crypto::x509_t x509 {
#if OPENSSL_VERSION_MAJOR >= 3
        SSL_get1_peer_certificate(ssl)
#else
        SSL_get_peer_certificate(ssl)
#endif
      };
      if (!x509) {
        return {};
      }
      auto pem = crypto::pem(x509);
      {
        std::lock_guard lock {trust_mutex};
        if (!is_client_enabled(pem)) {
          return {};
        }
      }

      char subject_name[256] {};
      X509_NAME_oneline(X509_get_subject_name(x509.get()), subject_name, sizeof(subject_name));
      BOOST_LOG(debug) << subject_name << " -- authorized"sv;
      return pem;
    };

    https_server.default_resource["GET"] = not_found<SunshineHTTPS>;
    // Simple-Web-Server answers only the methods that have a default resource. A POST or PUT to a path
    // with no route got no reply and no close, and the connection sat idle until the client let go.
    for (const char *method : {"POST", "PUT", "DELETE", "HEAD", "OPTIONS", "PATCH"}) {
      https_server.default_resource[method] = not_found<SunshineHTTPS>;
    }
    https_server.resource["^/serverinfo$"]["GET"] = [&https_server](auto response, auto request) {
      auto certificate = https_server.authenticated_client(request);
      serverinfo<SunshineHTTPS>(response, request, !certificate.empty());
    };
    https_server.resource["^/pair$"]["GET"] = [&https_server](auto response, auto request) {
      pair<SunshineHTTPS>(
        response,
        request,
        !https_server.authenticated_client(request).empty()
      );
    };
    https_server.resource["^/unpair$"]["GET"] = unpair_request;
    https_server.resource["^/pin$"]["POST"] = pin_request;
    https_server.resource["^/jumpstart$"]["GET"] = jumpstart_request;
    https_server.resource["^/jumpstart/status$"]["GET"] = jumpstart_status;

    https_server.resource["^/launch$"]["GET"] = require_paired_client(https_server, [&host_audio](auto response, auto request, const auto &client_certificate) {
      launch(host_audio, response, request, client_certificate);
    });
    https_server.resource["^/resume$"]["GET"] = require_paired_client(https_server, [&host_audio](auto response, auto request, const auto &client_certificate) {
      resume(host_audio, response, request, client_certificate);
    });
    https_server.resource["^/cancel$"]["GET"] = require_paired_client(https_server, [](auto response, auto request, const auto &) {
      cancel(response, request);
    });
    https_server.resource["^/config$"]["GET"] = require_paired_client(https_server, [](auto response, auto request, const auto &) {
      get_config(response, request);
    });
    https_server.resource["^/config$"]["POST"] = require_paired_client(https_server, [](auto response, auto request, const auto &) {
      post_config(response, request);
    });
    https_server.resource["^/restart$"]["POST"] = require_paired_client(https_server, [](auto response, auto request, const auto &) {
      post_restart(response, request);
    });
    https_server.resource["^/pairing/clients$"]["GET"] = require_paired_client(https_server, [](auto response, auto request, const auto &) {
      get_clients(response, request);
    });
    https_server.resource["^/pairing/unpair$"]["POST"] = require_paired_client(https_server, [](auto response, auto request, const auto &) {
      post_unpair(response, request);
    });
    https_server.resource["^/pairing/rename$"]["POST"] = require_paired_client(https_server, [](auto response, auto request, const auto &) {
      post_rename(response, request);
    });
    https_server.resource["^/pairing/pin$"]["POST"] = require_paired_client(https_server, [](auto response, auto request, const auto &) {
      post_pairing_pin(response, request);
    });

    // Universal Clipboard. Same listener, same port, same mutually
    // authenticated TLS: no port was added for this and none is needed.
    // The clipboard's own bytes, for images and styled text. Behind the same
    // owner check as the rest of the clipboard, and not behind Crate's: rich
    // copies work with file transfer switched off.
    https_server.resource["^/clipboard/blob$"]["PUT"] = require_stream_owner(https_server, [](auto response, auto request) {
      clipboard_blob_put(response, request);
    });
    https_server.resource["^/clipboard/blob$"]["GET"] = require_stream_owner(https_server, [](auto response, auto request) {
      clipboard_blob_get(response, request);
    });
    https_server.resource["^/clipboard/text$"]["POST"] = require_stream_owner(https_server, [](auto response, auto request) {
      clipboard_upload(response, request);
    });
    https_server.resource["^/crate/offer$"]["POST"] = require_crate_owner(https_server, [](auto response, auto request) {
      crate_offer(response, request);
    });
    https_server.resource["^/crate/blob$"]["GET"] = require_crate_owner(https_server, [](auto response, auto request) {
      crate_blob_get(response, request);
    });
    https_server.resource["^/crate/blob$"]["PUT"] = require_crate_owner(https_server, [](auto response, auto request) {
      crate_blob_put(response, request);
    });
    https_server.resource["^/crate/pull$"]["GET"] = require_crate_owner(https_server, [](auto response, auto request) {
      crate_pull(response, request);
    });
    https_server.resource["^/crate/commit$"]["POST"] = require_crate_owner(https_server, [](auto response, auto request) {
      crate_commit(response, request);
    });
    https_server.resource["^/clipboard/events$"]["GET"] = require_stream_owner(https_server, [](auto response, auto request) {
      clipboard_events(response, request);
    });
#ifdef _WIN32
    https_server.resource["^/color-profile/apply$"]["POST"] = require_color_owner(https_server, [](auto response, auto request) {
      color_profile_apply(response, request);
    });
#endif
    https_server.watch_routes();

    https_server.config.reuse_address = true;
    https_server.config.address = net::af_to_any_address_string(address_family);
    https_server.config.port = port_https;
    // The largest thing anybody sends is one representation of a rich copy.
    // Without a cap the server buffered whatever body arrived, however large,
    // before any route could look at it.
    https_server.config.max_request_streambuf_size = static_cast<std::size_t>(clipboard::MAX_RICH_BYTES) + 1024 * 1024;

    auto accept_and_run = [&](auto *server) {
      try {
        std::string name = "nvhttp::" + std::to_string(server->config.port);
        platf::set_thread_name(name);
        server->start();
      } catch (boost::system::system_error &err) {
        // It's possible the exception gets thrown after calling http_server->stop() from a different thread
        if (shutdown_event->peek()) {
          return;
        }

        BOOST_LOG(fatal) << "Couldn't start TLS API server on port ["sv << port_https << "]: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
    };
    std::jthread ssl {accept_and_run, &https_server};

    // Caracal: console PIN entry. Skipped when upstream's -0 flag owns
    // stdin, and when there is no terminal to read from (service, redirected
    // stdin), so the host degrades to `sunshine --pair` alone. Detached
    // because a blocked getline cannot be joined at shutdown.
    if (!config::sunshine.flags[config::flag::PIN_STDIN] && stdin_is_tty()) {
      console_pin_active = true;
      std::thread {console_pin_thread}.detach();
    }

    // Caracal: watch for jumpstart.txt on arriving removable volumes.
    // A verified file pairs the certificate stored at nonce-request time,
    // through the same stored-certificate step clientpairingsecret uses.
    jumpstart::start_watcher([](std::string cert_pem, const std::string &fingerprint_hex) {
      std::string name = "Jumpstart "s + fingerprint_hex.substr(0, 8);
      add_authorized_client(name, std::move(cert_pem));
      BOOST_LOG(info) << "Paired "sv << name << " from a Jumpstart file"sv;
    });

    // Wait for any event
    shutdown_event->view();

    jumpstart::stop_watcher();

    https_server.stop();

    ssl.join();
  }

  /**
   * @brief End any stream the device is running once its trust is gone.
   *
   * Called after `trust_mutex` is released: ending a session joins its
   * threads under the RTSP session lock.
   */
  void end_streams_of_untrusted(const std::string &name, const std::string &cert, std::string_view what) {
    BOOST_LOG(info) << what << ' ' << (name.empty() ? "a device"s : name) << "; ending any stream it has running"sv;
    rtsp_stream::terminate_sessions_by_cert(cert);
  }

  bool unpair_client(const std::string_view uuid) {
    bool removed = false;
    std::string name;
    std::string cert;
    {
      std::lock_guard lg {trust_mutex};
      client_t &client = client_root;
      for (auto it = client.named_devices.begin(); it != client.named_devices.end();) {
        if ((*it).uuid == uuid) {
          name = it->name;
          cert = it->cert;
          it = client.named_devices.erase(it);
          removed = true;
        } else {
          ++it;
        }
      }

      // No load_state() afterwards. The list in memory is already what the file should hold, and
      // when the write fails (disk full, file locked) a reload read the old file back and
      // put the device that was just unpaired back on the trusted list.
      save_state();
    }
    if (removed) {
      end_streams_of_untrusted(name, cert, "Unpaired"sv);
    }
    return removed;
  }

  bool set_client_enabled(const std::string_view uuid, bool enabled) {
    std::string name;
    std::string cert;
    {
      std::lock_guard lg {trust_mutex};
      client_t &client = client_root;
      auto found = std::find_if(client.named_devices.begin(), client.named_devices.end(), [&](const auto &named_cert) {
        return named_cert.uuid == uuid;
      });
      if (found == client.named_devices.end()) {
        return false;
      }
      found->enabled = enabled;
      save_state();
      name = found->name;
      cert = found->cert;
    }
    if (enabled) {
      BOOST_LOG(info) << "Turned on "sv << (name.empty() ? "a device"s : name);
    } else {
      end_streams_of_untrusted(name, cert, "Turned off"sv);
    }
    return true;
  }

  std::string clean_client_name(const std::string_view raw, std::string &why) {
    constexpr std::string_view space = " \t\r\n";
    constexpr std::size_t max_characters = 64;
    const auto first = raw.find_first_not_of(space);
    if (first == std::string_view::npos) {
      why = "A device needs a name";
      return {};
    }
    const auto last = raw.find_last_not_of(space);
    std::string name {raw.substr(first, last - first + 1)};
    std::size_t characters = 0;
    for (const unsigned char c : name) {
      if (c < 0x20 || c == 0x7F) {
        why = "A device name can't contain control characters";
        return {};
      }
      // Counts every byte that starts a UTF-8 sequence, so a character is one
      // however many bytes it takes.
      if ((c & 0xC0) != 0x80) {
        ++characters;
      }
    }
    if (characters > max_characters) {
      why = "A device name can be at most 64 characters";
      return {};
    }
    return name;
  }

  bool rename_client(const std::string_view uuid, const std::string_view name) {
    std::lock_guard lg {trust_mutex};
    for (auto &named_cert : client_root.named_devices) {
      if (named_cert.uuid == uuid) {
        named_cert.name = std::string {name};
        save_state();
        return true;
      }
    }
    return false;
  }

  /**
   * @brief Get cert by UUID.
   */
  std::string get_cert_by_uuid(const std::string_view uuid) {
    std::lock_guard lg {trust_mutex};
    for (const auto &named_cert : client_root.named_devices) {
      if (named_cert.uuid == uuid) {
        return named_cert.cert;
      }
    }
    return {};
  }

  /**
   * @brief Check whether a paired client certificate is allowed to connect.
   *
   * Called only while the caller holds trust_mutex.
   * It does not take the lock itself, and it must not: doing so would deadlock
   * that caller.
   */
  bool is_client_enabled(const std::string_view cert_pem) {
    const client_t &client = client_root;
    for (const auto &named_cert : client.named_devices) {
      if (named_cert.cert == cert_pem) {
        return named_cert.enabled;
      }
    }
    return false;
  }
}  // namespace nvhttp
