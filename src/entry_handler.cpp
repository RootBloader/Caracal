/**
 * @file entry_handler.cpp
 * @brief Definitions for entry handling functions.
 */
// standard includes
#include <csignal>
#include <format>
#include <iostream>
#include <sstream>
#include <thread>

// lib includes
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>

// local includes
#include "config.h"
#ifndef _WIN32
#endif
#include "entry_handler.h"
#include "extensions.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "utility.h"

extern "C" {
#ifdef _WIN32
  #include <iphlpapi.h>
#endif
}

using namespace std::literals;

/**
 * @brief libcurl write callback that appends the response body to a string.
 *
 * @param ptr Received bytes.
 * @param size Size of one element.
 * @param nmemb Number of elements.
 * @param userdata Pointer to the destination std::string.
 * @return Number of bytes consumed.
 */
static size_t append_response_body(char *ptr, size_t size, size_t nmemb, void *userdata) {
  auto &body = *static_cast<std::string *>(userdata);
  body.append(ptr, size * nmemb);
  return size * nmemb;
}

namespace args {
  int pair(const char *name, int argc, char *argv[]) {
    if (argc < 1 || argv[0] == "help"sv) {
      help(name);
      return 1;
    }

    const std::string pin = argv[0];
    const std::string client_name = argc >= 2 ? argv[1] : "caracalctl";
    const auto port = static_cast<int>(nvhttp::API_PORT);

    curl_global_init(CURL_GLOBAL_DEFAULT);
    auto curl_cleanup = util::fail_guard(curl_global_cleanup);

    // The host may be bound v4, v6 or dual-stack; try both loopbacks.
    std::string body;
    bool sent = false;
    for (const auto host : {"127.0.0.1"sv, "[::1]"sv}) {
      body.clear();

      CURL *curl = curl_easy_init();
      if (!curl) {
        continue;
      }

      auto url = std::format("https://{}:{}/pin?pin={}&name={}", host, port, http::url_escape(pin), http::url_escape(client_name));
      curl_slist *headers = curl_slist_append(nullptr, "X-Caracal-Pin: 1");
      curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
      curl_easy_setopt(curl, CURLOPT_POST, 1L);
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "");
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
      curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 2L);
      curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
      curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
      curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append_response_body);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);

      auto result = curl_easy_perform(curl);
      curl_slist_free_all(headers);
      curl_easy_cleanup(curl);

      if (result == CURLE_OK) {
        sent = true;
        break;
      }
    }

    if (!sent) {
      std::cout << "No host answered on 127.0.0.1:"sv << port << " or [::1]:"sv << port << ". Is it running, and with the same config file?"sv << std::endl;
      return 2;
    }

    // The endpoint answers in GameStream XML; the outcome is in the body.
    try {
      std::istringstream stream {body};
      boost::property_tree::ptree tree;
      boost::property_tree::read_xml(stream, tree);

      if (tree.get("root.paired", 0) == 1) {
        std::cout << "PIN accepted, pairing continues on the client."sv << std::endl;
        return 0;
      }

      std::cout << "PIN rejected: "sv << tree.get("root.<xmlattr>.status_message", "no reason given"s) << std::endl;
    } catch (const std::exception &e) {
      std::cout << "Unexpected response from the host: "sv << e.what() << std::endl;
    }
    return 1;
  }

  int extensions(const char *name, int argc, char *argv[]) {
    // Arguments are hostile input: exact verbs, exact arity, nothing echoed.
    if (argc >= 1 && argv[0] == "status"sv && argc == 1) {
      std::cout << ::extensions::list_json().dump(2) << std::endl;
      return 0;
    }

    if (argc >= 1 && argv[0] == "install"sv && argc == 2) {
      auto result = ::extensions::install(argv[1]);
      std::cout << ::extensions::to_json(result).dump(2) << std::endl;
      switch (result.outcome) {
        case ::extensions::install_outcome_e::ok:
          return 0;
        case ::extensions::install_outcome_e::failed:
          return 1;
        case ::extensions::install_outcome_e::refused:
          return 2;
      }
      return 1;
    }

    help(name);
    return 2;
  }

  int help(const char *name) {
    logging::print_help(name);
    return 0;
  }

  int version() {
    // version was already logged at startup
    return 0;
  }

#ifdef _WIN32
  int restore_nvprefs_undo() {
    if (nvprefs_instance.load()) {
      nvprefs_instance.restore_from_and_delete_undo_file_if_exists();
      nvprefs_instance.unload();
    }
    return 0;
  }
#endif
}  // namespace args

namespace lifetime {
  char **argv;  ///< Command-line argument vector.
  std::atomic_int desired_exit_code;  ///< Desired exit code.

  void exit_sunshine(int exit_code, bool async) {
    // Store the exit code of the first exit_sunshine() call
    int zero = 0;
    desired_exit_code.compare_exchange_strong(zero, exit_code);

    // Raise SIGINT to start termination
    std::raise(SIGINT);

    // Termination will happen asynchronously, but the caller may
    // have wanted synchronous behavior.
    while (!async) {
      std::this_thread::sleep_for(1s);
    }
  }

  void debug_trap() {
#ifdef _WIN32
    DebugBreak();
#else
    std::raise(SIGTRAP);
#endif
  }

  char **get_argv() {
    return argv;
  }
}  // namespace lifetime

void log_publisher_data() {
  BOOST_LOG(info) << "Package Publisher: "sv << SUNSHINE_PUBLISHER_NAME;
  BOOST_LOG(info) << "Project and support: https://github.com/RootBloader/Caracal"sv;
}

#ifdef _WIN32
namespace service_ctrl {
  /**
   * @brief Owns Windows service-manager handles for the Sunshine service.
   */
  class service_controller {
  public:
    /**
     * @brief Open the Windows service manager and Sunshine service handle.
     *
     * @param service_desired_access SERVICE_* desired access flags.
     */
    service_controller(DWORD service_desired_access) {
      scm_handle = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
      if (!scm_handle) {
        auto winerr = GetLastError();
        BOOST_LOG(error) << "OpenSCManager() failed: "sv << winerr;
        return;
      }

      service_handle = OpenServiceA(scm_handle, "CaracalService", service_desired_access);
      if (!service_handle) {
        auto winerr = GetLastError();
        BOOST_LOG(error) << "OpenService() failed: "sv << winerr;
        return;
      }
    }

    ~service_controller() {
      if (service_handle) {
        CloseServiceHandle(service_handle);
      }

      if (scm_handle) {
        CloseServiceHandle(scm_handle);
      }
    }

    /**
     * @brief Asynchronously starts the Sunshine service.
     *
     * @return True when the Windows service API call succeeds.
     */
    bool start_service() {
      if (!service_handle) {
        return false;
      }

      if (!StartServiceA(service_handle, 0, nullptr)) {
        auto winerr = GetLastError();
        if (winerr != ERROR_SERVICE_ALREADY_RUNNING) {
          BOOST_LOG(error) << "StartService() failed: "sv << winerr;
          return false;
        }
      }

      return true;
    }

    /**
     * @brief Query the service status.
     * @param status The SERVICE_STATUS struct to populate.
     *
     * @return True when the Windows service API call succeeds.
     */
    bool query_service_status(SERVICE_STATUS &status) {
      if (!service_handle) {
        return false;
      }

      if (!QueryServiceStatus(service_handle, &status)) {
        auto winerr = GetLastError();
        BOOST_LOG(error) << "QueryServiceStatus() failed: "sv << winerr;
        return false;
      }

      return true;
    }

  private:
    SC_HANDLE scm_handle = nullptr;
    SC_HANDLE service_handle = nullptr;
  };

  bool is_service_running() {
    service_controller sc {SERVICE_QUERY_STATUS};

    SERVICE_STATUS status;
    if (!sc.query_service_status(status)) {
      return false;
    }

    return status.dwCurrentState == SERVICE_RUNNING;
  }

  bool start_service() {
    service_controller sc {SERVICE_QUERY_STATUS | SERVICE_START};

    std::cout << "Starting Caracal..."sv;

    // This operation is asynchronous, so we must wait for it to complete
    if (!sc.start_service()) {
      return false;
    }

    // Zeroed: when the first query fails nothing writes it, and the check below
    // reads it.
    SERVICE_STATUS status {};
    do {
      Sleep(1000);
      std::cout << '.';
    } while (sc.query_service_status(status) && status.dwCurrentState == SERVICE_START_PENDING);

    if (status.dwCurrentState != SERVICE_RUNNING) {
      BOOST_LOG(error) << std::format("CaracalService failed to start: {}"sv, status.dwWin32ExitCode);
      return false;
    }

    std::cout << std::endl;
    return true;
  }

  bool signal_show_ui() {
    // The host creates this Global when it has the privilege for it, which a
    // service-hosted host does, and Local otherwise, which is a build run from
    // a console. Try both, in that order.
    for (const auto *name : {L"Global\\CaracalShowUi", L"Local\\CaracalShowUi"}) {
      HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
      if (!ev) {
        continue;
      }
      // The shortcut process was launched by Explorer from a user click, so it
      // holds foreground rights. Donating them is what makes the host's window
      // actually come forward instead of flashing a taskbar button.
      AllowSetForegroundWindow(ASFW_ANY);
      bool ok = SetEvent(ev);
      CloseHandle(ev);
      if (ok) {
        return true;
      }
    }
    return false;
  }
}  // namespace service_ctrl
#endif
