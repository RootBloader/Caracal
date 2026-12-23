/**
 * @file src/jumpstart.cpp
 * @brief Definitions for jumpstart pairing.
 */
// standard includes
#include <atomic>
#include <charconv>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

// lib includes
#include <openssl/crypto.h>

// local includes
#include "crypto.h"
#include "jumpstart.h"
#include "logging.h"

#ifdef _WIN32
  // platform includes
  // clang-format off
  #include <windows.h>
  #include <dbt.h>
  // clang-format on
#endif

using namespace std::literals;

namespace jumpstart {

  namespace {
    /**
     * @brief One live nonce, held against the certificate that requested it.
     */
    struct pending_nonce_t {
      std::string nonce;  ///< NONCE_BYTES of random data.
      std::string cert_pem;  ///< Certificate presented at nonce-request time; the one a valid file pairs.
      std::chrono::steady_clock::time_point issued;  ///< Issue time on the host's steady clock; the real expiry bound.
    };

    /**
     * @brief One recorded verification result, kept so a client can be told.
     */
    struct recorded_outcome_t {
      verify_e result;  ///< What happened to the file that named this certificate.
      std::chrono::steady_clock::time_point when;  ///< Recording time, for the same lazy expiry pending uses.
    };

    std::mutex pending_mutex;  ///< Guards pending and outcomes. Issue runs on the HTTP thread, verification on the watcher thread.
    std::unordered_map<std::string, pending_nonce_t> pending;  ///< Live nonces keyed by certificate fingerprint.

    /// Verification results keyed by certificate fingerprint, so a client
    /// polling from another room learns that its drive was refused instead of
    /// waiting out the full nonce lifetime against a host that already said
    /// no. Held for NONCE_LIFETIME on the same steady clock, then purged.
    std::unordered_map<std::string, recorded_outcome_t> outcomes;

    /**
     * @brief Drop entries older than NONCE_LIFETIME. Caller holds pending_mutex.
     *
     * Lazy expiry on the host's steady clock: no timer wakes an idle host,
     * and a wrong wall clock cannot shorten or stretch the window.
     */
    void purge_expired_locked() {
      auto cutoff = std::chrono::steady_clock::now() - NONCE_LIFETIME;
      std::erase_if(pending, [&](const auto &kv) {
        return kv.second.issued < cutoff;
      });
      std::erase_if(outcomes, [&](const auto &kv) {
        return kv.second.when < cutoff;
      });
    }

    /**
     * @brief Record what happened to a file naming this certificate.
     *
     * @param fingerprint_hex Fingerprint the file named.
     * @param result Outcome to retain.
     */
    void record_outcome(const std::string &fingerprint_hex, verify_e result) {
      std::lock_guard lg {pending_mutex};
      purge_expired_locked();
      outcomes[fingerprint_hex] = recorded_outcome_t {result, std::chrono::steady_clock::now()};
    }

    /**
     * @brief Check for a lowercase hex character.
     *
     * @param ch Character to test.
     * @return `true` for [0-9a-f].
     */
    bool is_hex_lower(char ch) {
      return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    }

    /**
     * @brief Check for a decimal digit.
     *
     * @param ch Character to test.
     * @return `true` for [0-9].
     */
    bool is_decimal(char ch) {
      return ch >= '0' && ch <= '9';
    }

    /**
     * @brief Decode lowercase hex, refusing anything else.
     *
     * Deliberately not util::from_hex_vec, which skips characters it cannot
     * convert. This parser is eating hostile input and fails closed instead.
     *
     * @param hex Hex text, even length, lowercase only.
     * @param out Filled with the decoded bytes on success.
     * @return `true` when every character decoded.
     */
    bool from_hex_strict(std::string_view hex, std::string &out) {
      if (hex.size() % 2 != 0) {
        return false;
      }
      out.clear();
      out.reserve(hex.size() / 2);
      for (std::size_t i = 0; i < hex.size(); i += 2) {
        if (!is_hex_lower(hex[i]) || !is_hex_lower(hex[i + 1])) {
          return false;
        }
        auto nibble = [](char ch) -> std::uint8_t {
          return ch <= '9' ? ch - '0' : ch - 'a' + 10;
        };
        out.push_back((char) ((nibble(hex[i]) << 4) | nibble(hex[i + 1])));
      }
      return true;
    }

    /**
     * @brief Validate one `key=value` line of the file.
     *
     * @param line Line with any trailing carriage return already stripped.
     * @param prefix Required `key=` prefix.
     * @param len_min Minimum value length.
     * @param len_max Maximum value length.
     * @param allowed Per-character predicate for the value.
     * @param out Filled with the value on success.
     * @return `true` when the line matches exactly.
     */
    bool take_field(std::string_view line, std::string_view prefix, std::size_t len_min, std::size_t len_max, bool (*allowed)(char), std::string &out) {
      if (line.size() < prefix.size() || line.substr(0, prefix.size()) != prefix) {
        return false;
      }
      auto value = line.substr(prefix.size());
      if (value.size() < len_min || value.size() > len_max) {
        return false;
      }
      for (char ch : value) {
        if (!allowed(ch)) {
          return false;
        }
      }
      out.assign(value);
      return true;
    }

    /**
     * @brief Build the exact byte string the signature covers.
     *
     * @param fields Parsed file fields.
     * @return The first four lines of the file, each terminated by a single newline.
     */
    std::string signed_payload(const file_fields_t &fields) {
      // The first four lines of the file verbatim, `key=` prefixes included.
      // This used to append the bare values, which contradicted the comment
      // above it and disagreed with the client: Serval signs the serialized
      // lines (JumpstartFile.swift, signedPayload), so every real file was
      // rejected with "signature did not verify" while both sides' unit tests
      // passed, each having pinned its own construction.
      std::string payload;
      payload.reserve(FORMAT_MAGIC.size() + fields.nonce_hex.size() + fields.fingerprint_hex.size() + fields.timestamp_text.size() + 48);
      payload.append(FORMAT_MAGIC);
      payload.push_back('\n');
      payload.append("nonce=");
      payload.append(fields.nonce_hex);
      payload.push_back('\n');
      payload.append("fingerprint=");
      payload.append(fields.fingerprint_hex);
      payload.push_back('\n');
      payload.append("timestamp=");
      payload.append(fields.timestamp_text);
      payload.push_back('\n');
      return payload;
    }
  }  // namespace

  std::string hex_lower(std::string_view bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(bytes.size() * 2);
    for (char byte : bytes) {
      hex.push_back(digits[((std::uint8_t) byte) >> 4]);
      hex.push_back(digits[((std::uint8_t) byte) & 0x0F]);
    }
    return hex;
  }

  std::string cert_fingerprint(const std::string_view &cert_pem) {
    auto x509 = crypto::x509(cert_pem);
    if (!x509) {
      return {};
    }
    unsigned char *der = nullptr;
    int der_len = i2d_X509(x509.get(), &der);
    if (der_len <= 0) {
      return {};
    }
    auto digest = crypto::hash({(const char *) der, (std::size_t) der_len});
    OPENSSL_free(der);
    return hex_lower({(const char *) digest.data(), digest.size()});
  }

  std::string issue_nonce(const std::string &client_cert_pem) {
    auto fingerprint = cert_fingerprint(client_cert_pem);
    if (fingerprint.empty()) {
      return {};
    }

    std::lock_guard lg {pending_mutex};
    purge_expired_locked();

    // Refuse rather than evict when the store is full: eviction would let
    // anything on the LAN clobber the nonce someone is already carrying,
    // which is the denial of service the per-certificate design exists to
    // prevent. A repeat request from the same certificate replaces only its
    // own entry.
    if (!pending.contains(fingerprint) && pending.size() >= PENDING_NONCE_LIMIT) {
      BOOST_LOG(warning) << "Jumpstart: nonce refused, "sv << pending.size() << " requests already pending"sv;
      return {};
    }

    auto nonce = crypto::rand(NONCE_BYTES);
    pending[fingerprint] = pending_nonce_t {nonce, client_cert_pem, std::chrono::steady_clock::now()};
    // This request supersedes whatever the last one ended as, so the retained
    // outcome goes. Leaving it would have attempt_status report the old
    // refusal against the attempt now in flight.
    outcomes.erase(fingerprint);
    BOOST_LOG(info) << "Jumpstart: nonce issued for certificate "sv << fingerprint;
    return nonce;
  }

  std::optional<file_fields_t> parse_file(std::string_view contents) {
    if (contents.size() > FILE_SIZE_CEILING) {
      return std::nullopt;
    }

    // Split on newlines. A single trailing newline is allowed; an empty
    // segment anywhere else becomes a line that fails the field checks.
    std::vector<std::string_view> lines;
    std::string_view rest = contents;
    while (!rest.empty()) {
      auto nl = rest.find('\n');
      if (nl == std::string_view::npos) {
        lines.push_back(rest);
        rest = {};
      } else {
        lines.push_back(rest.substr(0, nl));
        rest = rest.substr(nl + 1);
      }
    }
    if (lines.size() != 5) {
      return std::nullopt;
    }

    // Tolerate CRLF by stripping exactly one trailing carriage return per
    // line. A carriage return anywhere else fails the field checks.
    for (auto &line : lines) {
      if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
      }
    }

    if (lines[0] != FORMAT_MAGIC) {
      return std::nullopt;
    }

    file_fields_t fields;
    if (!take_field(lines[1], "nonce="sv, NONCE_BYTES * 2, NONCE_BYTES * 2, is_hex_lower, fields.nonce_hex)) {
      return std::nullopt;
    }
    if (!take_field(lines[2], "fingerprint="sv, 64, 64, is_hex_lower, fields.fingerprint_hex)) {
      return std::nullopt;
    }
    if (!take_field(lines[3], "timestamp="sv, 1, 20, is_decimal, fields.timestamp_text)) {
      return std::nullopt;
    }
    if (!take_field(lines[4], "signature="sv, SIGNATURE_HEX_CHARS, SIGNATURE_HEX_CHARS, is_hex_lower, fields.signature_hex)) {
      return std::nullopt;
    }

    // The timestamp must fit an unsigned 64-bit value; twenty digits can
    // overflow one, and overflow is a deviation, so it fails closed.
    auto [ptr, ec] = std::from_chars(fields.timestamp_text.data(), fields.timestamp_text.data() + fields.timestamp_text.size(), fields.timestamp);
    if (ec != std::errc {} || ptr != fields.timestamp_text.data() + fields.timestamp_text.size()) {
      return std::nullopt;
    }

    return fields;
  }

  verify_e verify_and_consume(std::string_view contents, paired_client_t &out) {
    auto fields = parse_file(contents);
    if (!fields) {
      BOOST_LOG(warning) << "Jumpstart: file failed the strict parse, refused"sv;
      return verify_e::malformed;
    }

    std::string file_nonce;
    std::string signature;
    if (!from_hex_strict(fields->nonce_hex, file_nonce) || !from_hex_strict(fields->signature_hex, signature)) {
      // Unreachable after parse_file, kept so a parser change cannot
      // silently weaken this path.
      return verify_e::malformed;
    }

    pending_nonce_t entry;
    {
      std::lock_guard lg {pending_mutex};
      purge_expired_locked();

      auto it = pending.find(fields->fingerprint_hex);
      if (it == pending.end()) {
        BOOST_LOG(warning) << "Jumpstart: no live nonce for certificate "sv << fields->fingerprint_hex << ", refused"sv;
        // Recorded under the lock already held rather than through
        // record_outcome, which takes it.
        outcomes[fields->fingerprint_hex] = recorded_outcome_t {verify_e::unknown_fingerprint, std::chrono::steady_clock::now()};
        return verify_e::unknown_fingerprint;
      }

      if (it->second.nonce.size() != file_nonce.size() || CRYPTO_memcmp(it->second.nonce.data(), file_nonce.data(), file_nonce.size()) != 0) {
        // The held nonce survives: a file carrying the wrong nonce must not
        // be able to clobber the one someone is carrying.
        BOOST_LOG(warning) << "Jumpstart: file carries a stale nonce for certificate "sv << fields->fingerprint_hex << ", refused"sv;
        outcomes[fields->fingerprint_hex] = recorded_outcome_t {verify_e::wrong_nonce, std::chrono::steady_clock::now()};
        return verify_e::wrong_nonce;
      }

      // The file names the live nonce, so the nonce is spent from here on,
      // whether or not the signature verifies: a bad signature over the
      // current nonce is an active attempt and must not stay retryable.
      entry = std::move(it->second);
      pending.erase(it);
    }

    if (!crypto::verify256(crypto::x509(entry.cert_pem), signed_payload(*fields), signature)) {
      BOOST_LOG(warning) << "Jumpstart: signature did not verify for certificate "sv << fields->fingerprint_hex << ", nonce destroyed"sv;
      record_outcome(fields->fingerprint_hex, verify_e::bad_signature);
      return verify_e::bad_signature;
    }

    // The timestamp is a courtesy expiry, never the gate. The gate already
    // passed: the nonce was live on the host's own steady clock. Enforcing
    // wall-clock time here would only re-create the clock-skew hazard the
    // nonce design removes, so staleness is logged and pairing proceeds.
    auto now_seconds = (std::uint64_t) std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    auto lifetime_seconds = (std::uint64_t) std::chrono::duration_cast<std::chrono::seconds>(NONCE_LIFETIME).count();
    if (fields->timestamp + lifetime_seconds < now_seconds) {
      BOOST_LOG(info) << "Jumpstart: file is past its stated expiry; the nonce is current, continuing"sv;
    } else if (fields->timestamp > now_seconds + lifetime_seconds) {
      BOOST_LOG(info) << "Jumpstart: file timestamp is in the future; a clock is off somewhere, continuing"sv;
    }

    out.cert_pem = std::move(entry.cert_pem);
    out.fingerprint_hex = fields->fingerprint_hex;
    record_outcome(fields->fingerprint_hex, verify_e::paired);
    return verify_e::paired;
  }

  /**
   * @brief Delete a jumpstart file that has just paired. Best effort.
   *
   * Only ever called on verify_e::paired, and deliberately not on the other
   * outcomes. A drive can be carried to the wrong host first: that host holds
   * no nonce for the certificate, answers unknown_fingerprint, and must leave
   * the file alone or it destroys a jumpstart still on its way somewhere else.
   * The same goes for wrong_nonce. bad_signature is left too, so a refused
   * attempt is still on the drive to look at; its nonce is already gone, so the
   * file is inert either way.
   *
   * A failure here does not fail the pairing. The client is paired the moment
   * the callback returns, and a write-protected stick is not a reason to undo
   * that; the file left behind is spent and cannot pair anything again.
   */
  static void remove_spent_file(const std::filesystem::path &path) {
    std::error_code ec;
    if (std::filesystem::remove(path, ec)) {
      BOOST_LOG(info) << "Jumpstart: deleted "sv << path.string() << " from the drive"sv;
      return;
    }
    BOOST_LOG(warning) << "Jumpstart: could not delete "sv << path.string()
                       << (ec ? ": " + ec.message() : "; the file is spent and safe to leave"s);
  }

  verify_e process_file(const std::filesystem::path &path, const pair_cb_t &cb) {
    // Size ceiling before the file is opened. The later bounded read keeps
    // the promise even if the file grows between the two calls.
    std::error_code ec;
    auto size = std::filesystem::file_size(path, ec);
    if (ec) {
      BOOST_LOG(warning) << "Jumpstart: could not stat "sv << path.string() << ": "sv << ec.message();
      return verify_e::unreadable;
    }
    if (size > FILE_SIZE_CEILING) {
      BOOST_LOG(warning) << "Jumpstart: "sv << path.string() << " is "sv << size << " bytes, over the "sv << FILE_SIZE_CEILING << " byte ceiling, refused unopened"sv;
      return verify_e::unreadable;
    }

    std::ifstream in {path, std::ios::binary};
    if (!in) {
      BOOST_LOG(warning) << "Jumpstart: could not open "sv << path.string();
      return verify_e::unreadable;
    }

    std::string contents(FILE_SIZE_CEILING + 1, '\0');
    in.read(contents.data(), (std::streamsize) contents.size());
    auto bytes_read = (std::size_t) in.gcount();
    if (bytes_read > FILE_SIZE_CEILING) {
      BOOST_LOG(warning) << "Jumpstart: "sv << path.string() << " grew past the size ceiling mid-read, refused"sv;
      return verify_e::unreadable;
    }
    contents.resize(bytes_read);
    // Closed here rather than at scope exit: Windows refuses to delete a file
    // that is still open, and the delete below is the next thing that happens.
    in.close();

    paired_client_t client;
    auto result = verify_and_consume(contents, client);
    if (result == verify_e::paired) {
      BOOST_LOG(info) << "Jumpstart: pairing certificate "sv << client.fingerprint_hex << " from "sv << path.string();
      if (cb) {
        cb(std::move(client.cert_pem), client.fingerprint_hex);
      }
      remove_spent_file(path);
    }
    return result;
  }

  attempt_status_t attempt_status(const std::string &fingerprint_hex) {
    std::lock_guard lg {pending_mutex};
    purge_expired_locked();

    // A recorded outcome is always the most recent word: issue_nonce clears
    // any previous one, so an outcome held here happened after the last nonce
    // this certificate asked for. Without that clearing, a client retrying
    // after a refusal would poll its own stale rejection forever.
    if (auto it = outcomes.find(fingerprint_hex); it != outcomes.end()) {
      return attempt_status_t {
        it->second.result == verify_e::paired ? attempt_status_t::state_e::paired : attempt_status_t::state_e::rejected,
        it->second.result
      };
    }

    if (pending.contains(fingerprint_hex)) {
      return attempt_status_t {attempt_status_t::state_e::waiting, verify_e::unreadable};
    }

    return attempt_status_t {};
  }

  std::size_t pending_count() {
    std::lock_guard lg {pending_mutex};
    return pending.size();
  }

  void clear_pending() {
    std::lock_guard lg {pending_mutex};
    pending.clear();
    outcomes.clear();
  }

  void age_pending_for_tests(std::chrono::steady_clock::duration by) {
    std::lock_guard lg {pending_mutex};
    for (auto &[_, entry] : pending) {
      entry.issued -= by;
    }
    for (auto &[_, entry] : outcomes) {
      entry.when -= by;
    }
  }

#ifdef _WIN32

  namespace {
    std::thread watcher_thread;  ///< Watcher thread; owns the hidden window and its message loop.
    std::atomic<HWND> watcher_hwnd {nullptr};  ///< Window handle used to post WM_CLOSE at shutdown.
    std::atomic<bool> watcher_stop {false};  ///< Set before the window exists so an early stop is not missed.
    std::mutex watcher_cb_mutex;  ///< Guards watcher_cb.
    pair_cb_t watcher_cb;  ///< Pairing callback supplied by nvhttp.

    // GUID_DEVINTERFACE_VOLUME, defined locally so no translation unit here
    // depends on initguid.h include ordering.
    constexpr GUID volume_interface_guid = {0x53f5630d, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};

    /**
     * @brief Check one drive letter for jumpstart.txt and process it.
     *
     * The path is built from the drive letter and the fixed file name,
     * never from anything read out of a file.
     *
     * @param letter Drive letter to check.
     */
    void scan_drive_letter(wchar_t letter) {
      wchar_t root[] = {letter, L':', L'\\', L'\0'};
      if (GetDriveTypeW(root) != DRIVE_REMOVABLE) {
        return;
      }

      auto path = std::filesystem::path {root} / FILE_NAME;
      std::error_code ec;
      if (!std::filesystem::exists(path, ec) || ec) {
        return;
      }

      BOOST_LOG(info) << "Jumpstart: removable volume "sv << (char) letter << ": arrived carrying "sv << FILE_NAME;
      pair_cb_t cb;
      {
        std::lock_guard lg {watcher_cb_mutex};
        cb = watcher_cb;
      }
      process_file(path, cb);
    }

    /**
     * @brief Scan the drive letters named by a DBT_DEVTYP_VOLUME unit mask.
     *
     * @param unitmask Bit 0 is A:, bit 1 is B:, and so on.
     */
    void scan_unitmask(DWORD unitmask) {
      for (int i = 0; i < 26; ++i) {
        if (unitmask & (1u << i)) {
          scan_drive_letter((wchar_t) (L'A' + i));
        }
      }
    }

    /**
     * @brief Scan every currently present removable drive.
     *
     * Used for device-interface arrivals, which name a device path rather
     * than a drive letter. Runs only on arrival notification.
     */
    void scan_all_removable() {
      scan_unitmask(GetLogicalDrives());
    }

    /**
     * @brief Window procedure for the hidden watcher window.
     */
    LRESULT CALLBACK watcher_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
      switch (msg) {
        case WM_DEVICECHANGE:
          if (wparam == DBT_DEVICEARRIVAL && lparam) {
            auto *header = reinterpret_cast<DEV_BROADCAST_HDR *>(lparam);
            if (header->dbch_devicetype == DBT_DEVTYP_VOLUME) {
              scan_unitmask(reinterpret_cast<DEV_BROADCAST_VOLUME *>(header)->dbcv_unitmask);
            } else if (header->dbch_devicetype == DBT_DEVTYP_DEVICEINTERFACE) {
              scan_all_removable();
            }
          }
          return TRUE;
        case WM_CLOSE:
          DestroyWindow(hwnd);
          return 0;
        case WM_DESTROY:
          PostQuitMessage(0);
          return 0;
        default:
          return DefWindowProcW(hwnd, msg, wparam, lparam);
      }
    }

    /**
     * @brief Watcher thread body: hidden window, device notification, message loop.
     *
     * The window is a hidden top-level window rather than a message-only
     * window, because message-only windows do not receive WM_DEVICECHANGE
     * broadcasts. The device-interface registration covers hosts without
     * an interactive window station, where volume broadcasts may not
     * arrive.
     */
    void watcher_main() {
      SetThreadDescription(GetCurrentThread(), L"caracal_jumpstart");

      auto instance = GetModuleHandleW(nullptr);
      WNDCLASSW wc = {};
      wc.lpfnWndProc = watcher_wnd_proc;
      wc.hInstance = instance;
      wc.lpszClassName = L"CaracalJumpstartWatcher";
      if (!RegisterClassW(&wc)) {
        BOOST_LOG(error) << "Jumpstart: could not register the watcher window class, jumpstart disabled"sv;
        return;
      }

      auto hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, nullptr, nullptr, instance, nullptr);
      if (!hwnd) {
        BOOST_LOG(error) << "Jumpstart: could not create the watcher window, jumpstart disabled"sv;
        UnregisterClassW(wc.lpszClassName, instance);
        return;
      }

      DEV_BROADCAST_DEVICEINTERFACE_W filter = {};
      filter.dbcc_size = sizeof(filter);
      filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
      filter.dbcc_classguid = volume_interface_guid;
      auto notification = RegisterDeviceNotificationW(hwnd, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);
      if (!notification) {
        BOOST_LOG(warning) << "Jumpstart: device-interface registration failed; relying on volume broadcasts alone"sv;
      }

      watcher_hwnd = hwnd;
      BOOST_LOG(info) << "Jumpstart: watching for "sv << FILE_NAME << " on arriving removable volumes"sv;

      if (!watcher_stop) {
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
          TranslateMessage(&msg);
          DispatchMessageW(&msg);
        }
      } else {
        DestroyWindow(hwnd);
      }

      if (notification) {
        UnregisterDeviceNotification(notification);
      }
      UnregisterClassW(wc.lpszClassName, instance);
      watcher_hwnd = nullptr;
    }
  }  // namespace

  void start_watcher(pair_cb_t cb) {
    {
      std::lock_guard lg {watcher_cb_mutex};
      watcher_cb = std::move(cb);
    }
    if (watcher_thread.joinable()) {
      return;
    }
    watcher_stop = false;
    watcher_thread = std::thread {watcher_main};
  }

  void stop_watcher() {
    watcher_stop = true;
    auto hwnd = watcher_hwnd.load();
    if (hwnd) {
      PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    if (watcher_thread.joinable()) {
      watcher_thread.join();
    }
    std::lock_guard lg {watcher_cb_mutex};
    watcher_cb = nullptr;
  }

#else  // !_WIN32

  void start_watcher(pair_cb_t cb) {
    (void) cb;
    BOOST_LOG(info) << "Jumpstart: the removable-volume watcher is Windows only"sv;
  }

  void stop_watcher() {
  }

#endif

}  // namespace jumpstart
