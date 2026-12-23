/**
 * @file src/crate.cpp
 * @brief Caracal Crate: the transfer registry, the byte ranges, and the rate
 *        ceiling. See `src/crate.h` for the contract and the reasoning.
 */
// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <vector>
#include <thread>
#include <unordered_map>
#include <unordered_set>

// lib includes
#include <openssl/evp.h>

// local includes
#include "crate.h"
#include "logging.h"

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  // clang-format off
  #include <winsock2.h>
  #include <windows.h>
  // clang-format on
#endif

using namespace std::literals;

namespace crate {

  namespace {

    std::mutex g_lock;
    // One condition for both waits below. A range landing and a session ending
    // are the only two things either waiter cares about, and both happen under
    // `g_lock`, so one notify_all covers them.
    std::condition_variable g_wake;
    // Transfers the client has been asked to start sending, oldest first.
    std::vector<std::string> g_pull_queue;
    bool g_active = false;
    std::string g_owner;
    std::uint64_t g_counter = 0;
    std::unordered_map<std::string, transfer_t> g_transfers;
    /**
     * @brief Ranges that landed ahead of the contiguous prefix, per transfer.
     *
     * Offset to length, ordered, so absorbing one is a walk from the front.
     * Bounded by the number of ranges in flight, which the protocol caps at
     * four: this is never more than a handful of entries, and it is empty
     * whenever the transfer is keeping up.
     *
     * Kept beside the registry rather than inside `transfer_t` because that
     * struct is copied out of `find` on every range, and a map would make each
     * of those copies allocate.
     */
    std::unordered_map<std::string, std::map<std::uint64_t, std::uint64_t>> g_ahead;

    /**
     * @brief The entries of a multi-file transfer, in the order declared.
     *
     * A **set**, not a transfer. Each file entry is a transfer of its own with
     * its own id, its own watermark, its own retries and its own hash — so every
     * route below is untouched by folders, and every invariant they already
     * enforce holds per file for free.
     *
     * That works because the set has no completion gate and should not pretend
     * to one: Explorer asks for the entries it wants, in its own order, and can
     * stop after any of them. Per-entry commit is the whole of the integrity
     * story, which is what makes this a list rather than a state machine.
     *
     * A directory entry has no transfer id. It carries no bytes — Explorer
     * creates it from the descriptor's directory flag alone — and it exists here
     * so that an empty folder still crosses.
     */
    std::unordered_map<std::string, std::vector<entry_t>> g_manifests;
    /**
     * @brief What the client has offered this session, oldest first.
     *
     * A set id, or a lone transfer id. Kept so that an offer superseded long ago
     * can have its staged bytes reclaimed without waiting for the session to end
     * — measured at **25,860** transfers still registered when one did, which is
     * every copy anybody made while streaming.
     */
    std::vector<std::string> g_client_offers;
    std::filesystem::path g_staging;

    // The rate ceiling is one clock shared by every worker. Each range books
    // the time its bytes are worth at the ceiling and waits for its slot, so
    // four ranges moving at once queue behind each other instead of each
    // pacing itself as though it were alone. `g_rate_next` is when the booked
    // time runs out.
    std::mutex g_rate_lock;
    std::chrono::steady_clock::time_point g_rate_next;
    int g_rate_mbps = 1000;
    std::string g_staging_root;

    /**
     * @brief Where partially received files live.
     *
     * Not the user's Downloads: a half-written file must not be somewhere a
     * person might open it, and everything here is deleted when the session
     * ends.
     */
    std::filesystem::path staging_root() {
      if (!g_staging_root.empty()) {
        return std::filesystem::path {g_staging_root} / "crate";
      }
      return std::filesystem::temp_directory_path() / "caracal-crate";
    }

    /**
     * @brief The staging root in a form that is not bound by MAX_PATH.
     *
     * `\\?\` tells Windows to skip path parsing entirely: no 260-character
     * limit, no `.`/`..` resolution, no forward slashes. That last part is why
     * this is a separate function rather than a change to `staging_root` — the
     * prefix only works on a fully-qualified backslash path, so it is applied
     * once, here, to something already absolute.
     *
     * Raising the limit was the alternative and it does not survive contact with
     * a real tree: a `node_modules`-shaped path passes two hundred characters
     * without being unusual, so any number picked would be a number to hit later.
     */
    std::filesystem::path staging_root_long() {
      auto root = staging_root();
  #ifdef _WIN32
      auto native = root.make_preferred().string();
      if (native.rfind("\\\\?\\", 0) != 0 && native.size() > 2 && native[1] == ':') {
        return std::filesystem::path {"\\\\?\\" + native};
      }
  #endif
      return root;
    }

#ifdef _WIN32
    /// Whether a Win32 error means the thing was already gone.
    bool already_gone(DWORD error) {
      return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }

    /**
     * @brief Deletes one staged file, whatever the length of its path.
     *
     * Not `std::filesystem::remove`. Staged paths are `\\?\` paths and can pass
     * MAX_PATH, and libstdc++ checks every path with `symlink_status`, which
     * spins forever inside the CRT's `_wfullpath` once one does. Measured with
     * a 387-character tree: `remove_all` never returned, through a `\\?\` root
     * and through a plain one alike. In the host that call is stream teardown.
     */
    void remove_staged_file(const std::filesystem::path &path, std::error_code &code) {
      const auto &native = path.native();
      if (!DeleteFileW(native.c_str())) {
        const auto error = GetLastError();
        if (error == ERROR_ACCESS_DENIED) {
          // Read-only is the one attribute that stops a delete, and nothing
          // staged needs to keep it.
          SetFileAttributesW(native.c_str(), FILE_ATTRIBUTE_NORMAL);
          if (DeleteFileW(native.c_str())) {
            return;
          }
        }
        if (!already_gone(error)) {
          code.assign(static_cast<int>(GetLastError()), std::system_category());
        }
      }
    }

    /**
     * @brief Deletes a directory tree with Win32 calls, for the reason
     * `remove_staged_file` gives.
     *
     * A reparse point is removed as itself and never followed: a junction in
     * staging must not take what it points at with it.
     */
    std::uintmax_t remove_staged_tree(const std::wstring &path, std::error_code &code) {
      std::uintmax_t removed = 0;
      WIN32_FIND_DATAW found {};
      const auto pattern = path + L"\\*";
      HANDLE search = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &found, FindExSearchNameMatch,
                                       nullptr, FIND_FIRST_EX_LARGE_FETCH);
      if (search != INVALID_HANDLE_VALUE) {
        do {
          const std::wstring name = found.cFileName;
          if (name == L"." || name == L"..") {
            continue;
          }
          const auto child = path + L"\\" + name;
          const auto attributes = found.dwFileAttributes;
          if ((attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            removed += remove_staged_tree(child, code);
          } else if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (RemoveDirectoryW(child.c_str())) {
              removed++;
            } else if (!code) {
              code.assign(static_cast<int>(GetLastError()), std::system_category());
            }
          } else {
            std::error_code one;
            remove_staged_file(std::filesystem::path {child}, one);
            if (one && !code) {
              code = one;
            } else if (!one) {
              removed++;
            }
          }
        } while (FindNextFileW(search, &found));
        FindClose(search);
      }
      if (RemoveDirectoryW(path.c_str())) {
        removed++;
      } else if (const auto error = GetLastError(); !already_gone(error) && !code) {
        code.assign(static_cast<int>(error), std::system_category());
      }
      return removed;
    }
#endif

    /// Deletes a staged file or folder and everything under it.
    std::uintmax_t remove_staged(const std::filesystem::path &path, std::error_code &code) {
#ifdef _WIN32
      const auto attributes = GetFileAttributesW(path.native().c_str());
      if (attributes == INVALID_FILE_ATTRIBUTES) {
        return 0;
      }
      if ((attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return remove_staged_tree(path.native(), code);
      }
      if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
        if (RemoveDirectoryW(path.native().c_str())) {
          return 1;
        }
        code.assign(static_cast<int>(GetLastError()), std::system_category());
        return 0;
      }
      remove_staged_file(path, code);
      return code ? 0 : 1;
#else
      return std::filesystem::remove_all(path, code);
#endif
    }

    /** @brief Delete the staging directory and everything under it. */
    void clear_staging(const std::filesystem::path &root) {
      if (root.empty()) {
        return;
      }
      std::error_code code;
      const auto removed = remove_staged(root, code);
      if (code) {
        BOOST_LOG(warning) << "Crate could not clear its staging directory: "sv << code.message();
      } else if (removed > 0) {
        BOOST_LOG(debug) << "Crate cleared "sv << removed << " staged item(s)"sv;
      }
    }

    std::string next_id(direction_e direction) {
      const char prefix = direction == direction_e::to_host ? 'c' : 'h';
      return std::string {prefix} + '-' + std::to_string(++g_counter);
    }

    /** @brief Whether a stem is one of the Windows reserved device names. */
    bool is_reserved_device(std::string_view stem) {
      static constexpr std::string_view reserved[] = {
        "con"sv, "prn"sv, "aux"sv, "nul"sv,
        "com1"sv, "com2"sv, "com3"sv, "com4"sv, "com5"sv,
        "com6"sv, "com7"sv, "com8"sv, "com9"sv,
        "lpt1"sv, "lpt2"sv, "lpt3"sv, "lpt4"sv, "lpt5"sv,
        "lpt6"sv, "lpt7"sv, "lpt8"sv, "lpt9"sv
      };
      std::string lowered;
      lowered.reserve(stem.size());
      for (const char character : stem) {
        lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
      }
      return std::find(std::begin(reserved), std::end(reserved), lowered) != std::end(reserved);
    }

    /**
     * @brief Register a to_host transfer staged at an exact path.
     *
     * **Registers only. The file appears on first write.**
     *
     * It used to be created at full length here, so that a disk which cannot
     * hold the transfer failed at declare time rather than at ninety percent.
     * That is right for one file and ruinous for a folder: nineteen thousand
     * entries meant nineteen thousand creates and preallocations before the copy
     * was even acknowledged, measured at **94 seconds** on a real tree — paid on
     * Command-C, for a folder nobody may ever paste.
     *
     * The early-failure guarantee moves rather than disappearing:
     * ``offer_set_from_client`` checks the whole set against the free space once,
     * which is the same question asked in constant time.
     */
    std::string stage_one(std::filesystem::path &destination, std::uint64_t size,
                          std::string_view display_name, bool name_after_id = false) {
      std::string id;
      {
        std::lock_guard guard {g_lock};
        if (!g_active) {
          return {};
        }
        if (name_after_id) {
          // A lone file is staged as `c-<id>-<name>`, and the id it is about to
          // get is read here, under the lock that hands it out. Read any earlier
          // and two offers that arrive together both see the same counter, so
          // two files of one name would be staged at one path and write into
          // each other.
          destination = g_staging / ("c-" + std::to_string(g_counter + 1) + "-" + std::string {display_name});
        }
        id = next_id(direction_e::to_host);
        transfer_t transfer;
        transfer.id = id;
        transfer.direction = direction_e::to_host;
        // The name to *show*, not the name on disk. A single file stages as
        // `c-2-notes.txt` so two copies of one name in a session cannot collide —
        // and reporting that filename is how `c-2-` used to end up on the other
        // machine. The two are separate on purpose.
        transfer.name = std::string {display_name};
        transfer.size = size;
        transfer.path = destination.string();
        g_transfers.emplace(id, std::move(transfer));
      }

      return id;
    }

    /**
     * @brief Create a staged file at full length, the first time one is needed.
     *
     * Where the disk check went. A range arriving for a file that is not there
     * yet creates it, preallocated, so the failure still happens before ninety
     * percent of the bytes have crossed — just not before any of them have been
     * asked for.
     */
    bool ensure_staged(const std::filesystem::path &destination, std::uint64_t size) {
      // One creation at a time. Four ranges arrive at once, and two first
      // writes to a folder entry could both find it missing and both open it
      // with truncate: the second wiped the first's range after it had already
      // been counted, and the commit hash failed. A lock of its own, so the
      // registry's is never held across disk work.
      static std::mutex creating;
      std::lock_guard guard {creating};
      std::error_code code;
      if (std::filesystem::exists(destination, code) && !code) {
        return true;
      }
      std::filesystem::create_directories(destination.parent_path(), code);
      std::ofstream file {destination, std::ios::binary | std::ios::trunc};
      if (!file) {
        BOOST_LOG(warning) << "Crate could not create a staged file"sv;
        return false;
      }
      if (size > 0) {
        file.seekp(static_cast<std::streamoff>(size) - 1);
        file.put('\0');
        if (!file) {
          file.close();
          remove_staged(destination, code);
          BOOST_LOG(warning) << "Crate could not reserve space for a staged file"sv;
          return false;
        }
      }
      return true;
    }

    /**
     * @brief Undo a partly created set.
     *
     * A set is refused whole or accepted whole, so a failure half way through
     * has to leave nothing: no staged files, no registered transfers, and no
     * manifest for something that will never be sendable.
     */
    void discard_set(const std::string &set_id, const std::filesystem::path &root) {
      std::vector<std::string> ids;
      {
        std::lock_guard guard {g_lock};
        const auto found = g_manifests.find(set_id);
        if (found != g_manifests.end()) {
          for (const auto &entry : found->second) {
            if (!entry.transfer_id.empty()) {
              ids.push_back(entry.transfer_id);
            }
          }
          g_manifests.erase(found);
        }
        // Anything staged before the failure is registered but not yet in a
        // manifest, so the ids are collected by prefix as well. The prefix ends
        // in a separator: without one, `s-1` also matches `s-10` and `s-11`, and
        // a set failing half way would take another set's transfers with it.
        const auto prefix = (root / "").string();
        for (auto it = g_transfers.begin(); it != g_transfers.end();) {
          if (it->second.path.rfind(prefix, 0) == 0) {
            g_ahead.erase(it->first);
            it = g_transfers.erase(it);
          } else {
            ++it;
          }
        }
        for (const auto &id : ids) {
          g_transfers.erase(id);
          g_ahead.erase(id);
        }
      }
      std::error_code code;
      remove_staged(root, code);
    }

    /// How many client offers stay reclaimable. Two, not one: the clipboard has
    /// moved on from anything older, but a paste of the *previous* item can still
    /// be in flight, and pulling its bytes out from under it would fail a
    /// transfer somebody is watching.
    constexpr std::size_t KEEP_CLIENT_OFFERS = 2;

    /// Forgets one client offer and deletes whatever it staged.
    void discard_client_offer(const std::string &id) {
      std::vector<std::string> transfers;
      std::filesystem::path root;
      {
        std::lock_guard guard {g_lock};
        const auto manifest = g_manifests.find(id);
        if (manifest != g_manifests.end()) {
          for (const auto &entry : manifest->second) {
            if (!entry.transfer_id.empty()) {
              transfers.push_back(entry.transfer_id);
            }
          }
          g_manifests.erase(manifest);
          root = g_staging / id;
        } else {
          transfers.push_back(id);
        }
        for (const auto &one : transfers) {
          const auto found = g_transfers.find(one);
          if (found != g_transfers.end()) {
            if (root.empty()) {
              root = found->second.path;
            }
            g_transfers.erase(found);
          }
          g_ahead.erase(one);
        }
      }
      std::error_code code;
      if (!root.empty()) {
        remove_staged(root, code);
      }
    }

    /// Records a new offer and reclaims anything older than the window.
    void remember_client_offer(std::string id) {
      std::vector<std::string> stale;
      {
        std::lock_guard guard {g_lock};
        g_client_offers.push_back(std::move(id));
        while (g_client_offers.size() > KEEP_CLIENT_OFFERS) {
          stale.push_back(g_client_offers.front());
          g_client_offers.erase(g_client_offers.begin());
        }
      }
      for (const auto &one : stale) {
        discard_client_offer(one);
      }
    }

  }  // namespace

  void set_staging_root(std::string path) {
    std::lock_guard guard {g_lock};
    g_staging_root = std::move(path);
  }

  void set_rate_ceiling_mbps(int mbps) {
    std::lock_guard guard {g_rate_lock};
    g_rate_mbps = mbps;
  }

  std::string sanitise_name(std::string_view name) {
    // Take the last component only. A client that sends "..\\..\\windows\\x"
    // is asking for a path traversal, and the answer is to keep "x".
    const auto last_slash = name.find_last_of("/\\");
    if (last_slash != std::string_view::npos) {
      name.remove_prefix(last_slash + 1);
    }

    std::string cleaned;
    cleaned.reserve(name.size());
    for (const char character : name) {
      const auto value = static_cast<unsigned char>(character);
      // Control characters, the characters Windows forbids in a filename, and
      // anything that could reintroduce a path.
      if (value < 0x20 || character == '<' || character == '>' || character == ':' ||
          character == '"' || character == '/' || character == '\\' || character == '|' ||
          character == '?' || character == '*') {
        continue;
      }
      cleaned.push_back(character);
    }

    // A trailing dot or space cannot be created on Windows and is silently
    // stripped by the filesystem, which would make the name on disk differ from
    // the name that was agreed.
    while (!cleaned.empty() && (cleaned.back() == '.' || cleaned.back() == ' ')) {
      cleaned.pop_back();
    }
    while (!cleaned.empty() && cleaned.front() == ' ') {
      cleaned.erase(cleaned.begin());
    }

    if (cleaned.empty() || cleaned == "."sv || cleaned == ".."sv) {
      return "file";
    }

    // Windows reads the device name off everything before the *first* dot, so
    // `con.tar.gz` is CON as surely as `con.txt` is. Looking at the text before
    // the last dot let that one through, and Explorer cannot create it.
    const auto dot = cleaned.find('.');
    const auto stem = dot == std::string::npos ? std::string_view {cleaned} : std::string_view {cleaned}.substr(0, dot);
    if (!stem.empty() && is_reserved_device(stem)) {
      // "CON.txt" cannot exist either: the check is on the stem, so the whole
      // name needs disambiguating rather than just the extension.
      cleaned.insert(0, "_");
    }

    // Long enough for anything real, short enough to leave room for the staging
    // directory inside MAX_PATH. Cut on a character boundary: half a UTF-8
    // sequence is not text, and JSON refuses it and Explorer cannot show it.
    if (cleaned.size() > 180) {
      std::size_t cut = 180;
      while (cut > 0 && (static_cast<unsigned char>(cleaned[cut]) & 0xC0) == 0x80) {
        --cut;
      }
      cleaned.resize(cut);
      // The cut can land right after a dot or a space, which Windows would
      // strip, so the name on disk would stop matching the one agreed.
      while (!cleaned.empty() && (cleaned.back() == '.' || cleaned.back() == ' ')) {
        cleaned.pop_back();
      }
      // A name that was nothing but dots and spaces out to the cut has nothing
      // left, and an empty name is not one the callers can stage.
      if (cleaned.empty()) {
        return "file";
      }
    }
    return cleaned;
  }

  bool sweep_staging_if_idle() {
    std::filesystem::path root;
    {
      std::lock_guard guard {g_lock};
      if (g_active) {
        return false;
      }
      root = staging_root();
    }
    std::error_code code;
    if (!std::filesystem::exists(root, code)) {
      // Named, because a sweep that silently found nothing is exactly how a
      // sweep pointed at the wrong directory hid for as long as it did. If this
      // is not the directory transfers are staged in, the log now says so.
      BOOST_LOG(debug) << "Crate had nothing to sweep at "sv << root.string();
      return false;
    }
    BOOST_LOG(debug) << "Crate sweeping "sv << root.string();
    clear_staging(root);
    return true;
  }

  void request_pull(std::string_view id) {
    {
      std::lock_guard guard {g_lock};
      const std::string wanted {id};
      const auto found = g_transfers.find(wanted);
      if (!g_active || found == g_transfers.end()) {
        return;
      }
      // Explorer reads in small pieces and every one of them lands here. Only
      // the first is a request; the rest are already being answered.
      //
      // The flag, not the queue, is what decides that. The queue empties as soon
      // as the client's long poll picks the request up, so a second read
      // arriving mid-transfer found the queue clear and asked again — and the
      // client sent the entire file a second time, whose commit then failed and
      // reported a paste failure after a paste that had worked.
      if (found->second.pull_requested) {
        if (found->second.committed) {
          return;
        }
        if (std::find(g_pull_queue.begin(), g_pull_queue.end(), wanted) != g_pull_queue.end()) {
          return;
        }
        // Asked for, and nothing has moved since: the answer to the request, or
        // the send itself, was lost. Asked again rather than leaving Explorer
        // to give up on a paste that could still work.
        const auto last = std::max(found->second.pull_given, found->second.last_progress);
        if (std::chrono::steady_clock::now() - last < PULL_STALL) {
          return;
        }
        g_pull_queue.push_back(wanted);
        BOOST_LOG(warning) << "Crate asking the client to send "sv << wanted
                           << " again: nothing has arrived for "sv << PULL_STALL.count() << " s"sv;
      } else {
        found->second.pull_requested = true;
        g_pull_queue.push_back(wanted);
        BOOST_LOG(debug) << "Crate asking the client to send "sv << wanted;
      }
    }
    g_wake.notify_all();
  }

  bool await_pull_request(std::string &id, std::chrono::milliseconds timeout) {
    std::unique_lock guard {g_lock};
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const bool ready = g_wake.wait_until(guard, deadline, [] {
      return !g_active || !g_pull_queue.empty();
    });
    if (!ready || !g_active || g_pull_queue.empty()) {
      return false;
    }
    id = g_pull_queue.front();
    g_pull_queue.erase(g_pull_queue.begin());
    if (const auto found = g_transfers.find(id); found != g_transfers.end()) {
      found->second.pull_given = std::chrono::steady_clock::now();
    }
    return true;
  }

  bool await_bytes(std::string_view id, std::uint64_t bytes,
                   std::chrono::milliseconds timeout) {
    const std::string wanted {id};
    std::unique_lock guard {g_lock};
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    return g_wake.wait_until(guard, deadline, [&] {
      if (!g_active) {
        return true;
      }
      const auto found = g_transfers.find(wanted);
      if (found == g_transfers.end()) {
        return true;
      }
      return found->second.contiguous >= bytes || found->second.committed;
    }) && g_active && [&] {
      const auto found = g_transfers.find(wanted);
      return found != g_transfers.end() &&
             (found->second.contiguous >= bytes || found->second.committed);
    }();
  }

  std::uint64_t received_bytes(std::string_view id) {
    std::lock_guard guard {g_lock};
    const auto found = g_transfers.find(std::string {id});
    return found == g_transfers.end() ? 0 : found->second.received;
  }

  std::uint64_t contiguous_bytes(std::string_view id) {
    std::lock_guard guard {g_lock};
    const auto found = g_transfers.find(std::string {id});
    if (found == g_transfers.end()) {
      return 0;
    }
    // A committed transfer is whole by definition: the hash agreed. Saying so
    // spares a reader from waiting on a watermark that will never move again
    // because there is nothing left to send.
    return found->second.committed ? found->second.size : found->second.contiguous;
  }

  void start_session(std::string owner_certificate) {
    std::filesystem::path stale;
    std::filesystem::path fresh;
    {
      std::lock_guard guard {g_lock};
      stale = g_staging;
      // Resolved once, under the lock that guards the root it reads, and then
      // used for both the create and the record. Calling staging_root() again
      // outside would be reading g_staging_root unlocked.
      fresh = staging_root_long();
      g_active = true;
      g_owner = std::move(owner_certificate);
      g_counter = 0;
      g_transfers.clear();
      g_ahead.clear();
      g_manifests.clear();
      g_client_offers.clear();
      g_pull_queue.clear();
      g_staging = fresh;
    }
    // Outside the lock: touching a filesystem is slow and nothing here needs
    // the registry held while it happens.
    //
    // Both paths, and `fresh` is the one that matters. On a fresh process
    // `stale` is empty, so clearing only that left everything a crashed or
    // killed session had staged - the next session recreated the same path,
    // found it already there, and added to it. Measured at over a gigabyte of
    // files no transfer id could ever name again.
    clear_staging(stale);
    if (fresh != stale) {
      clear_staging(fresh);
    }
    std::error_code code;
    std::filesystem::create_directories(fresh, code);
    if (code) {
      BOOST_LOG(warning) << "Crate could not create its staging directory: "sv << code.message();
    }
    {
      std::lock_guard guard {g_rate_lock};
      g_rate_next = std::chrono::steady_clock::now();
    }
    BOOST_LOG(info) << "Crate opened for the streaming client"sv;
  }

  void stop_session() {
    std::filesystem::path staging;
    std::size_t discarded = 0;
    {
      std::lock_guard guard {g_lock};
      if (!g_active) {
        return;
      }
      g_active = false;
      g_owner.clear();
      discarded = g_transfers.size();
      g_transfers.clear();
      g_ahead.clear();
      g_manifests.clear();
      g_client_offers.clear();
      staging = g_staging;
      g_staging.clear();
      g_pull_queue.clear();
    }
    // Release anything waiting. A read blocked on bytes that can no longer
    // arrive should fail now rather than sit until its ceiling.
    g_wake.notify_all();
    // Every partially received file goes with the session. A reconnect must not
    // be able to resume work from a session that no longer exists.
    clear_staging(staging);
    BOOST_LOG(info) << "Crate closed; "sv << discarded << " transfer(s) discarded"sv;
  }

  bool session_active() {
    std::lock_guard guard {g_lock};
    return g_active;
  }

  bool owns_session(std::string_view certificate) {
    std::lock_guard guard {g_lock};
    return g_active && !g_owner.empty() && g_owner == certificate;
  }

  std::size_t relative_path_budget() {
    std::string root;
    {
      std::lock_guard guard {g_lock};
      root = g_staging.string();
    }
    // The ceiling that applies to an extended-length path, not the one that
    // applies to a parsed one: staging goes through `\\?\`, so 260 is not the
    // number. What is left is still worth computing rather than assuming, because
    // the root is configurable and a deep enough tree can reach any limit.
    constexpr std::size_t EXTENDED_PATH_LIMIT = 32000;
    const std::size_t spent = root.size() + 16;
    return spent >= EXTENDED_PATH_LIMIT ? 256 : EXTENDED_PATH_LIMIT - spent;
  }

  path_verdict_e sanitise_relative_path(std::string_view path, std::string &out) {
    if (path.empty()) {
      return path_verdict_e::refuse;
    }
    // An absolute path, a drive letter, or a UNC prefix is not a relative path
    // and is not going to be made into one. Refused, not repaired: a client that
    // sends `C:\\Windows\\x` is asking for something, and the answer is no.
    if (path.front() == '/' || path.front() == '\\') {
      return path_verdict_e::refuse;
    }
    if (path.size() >= 2 && path[1] == ':') {
      return path_verdict_e::refuse;
    }

    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= path.size()) {
      const auto next = path.find_first_of("/\\", start);
      const auto piece = path.substr(start, next == std::string_view::npos
                                              ? std::string_view::npos
                                              : next - start);
      // Empty pieces come from `a//b` and from a trailing separator; both are
      // just noise. A single dot is a no-op component.
      if (!piece.empty() && piece != "."sv) {
        // The one thing that fails the whole *set* rather than one entry.
        // Stripping it would silently turn `../../secrets` into `secrets`, which
        // is a file the client never asked for landing where it never asked.
        if (piece == ".."sv) {
          return path_verdict_e::refuse;
        }
        parts.push_back(sanitise_name(piece));
      }
      if (next == std::string_view::npos) {
        break;
      }
      start = next + 1;
    }

    if (parts.empty()) {
      return path_verdict_e::refuse;
    }
    // Past here the path is well-formed and merely does not fit. That is the
    // destination's limitation and not the client's fault, so it costs one entry
    // rather than the folder.
    if (parts.size() > MAX_DEPTH) {
      return path_verdict_e::skip;
    }

    std::string joined;
    for (std::size_t i = 0; i < parts.size(); i++) {
      if (i > 0) {
        joined.push_back('/');
      }
      joined += parts[i];
    }
    if (joined.size() > relative_path_budget()) {
      return path_verdict_e::skip;
    }
    out = std::move(joined);
    return path_verdict_e::ok;
  }

  namespace {
    /**
     * @brief Registers a file on this PC for the client to read.
     *
     * Nothing is checked here: the caller has already found the file and its
     * size, and a folder walk must not ask the filesystem a second time about
     * a path it may not be able to name. `path` is UTF-8 and is what
     * `read_range` opens.
     */
    std::string register_to_client(std::string path, std::string_view name, std::uint64_t size) {
      std::lock_guard guard {g_lock};
      if (!g_active) {
        return {};
      }
      auto id = next_id(direction_e::to_client);
      transfer_t transfer;
      transfer.id = id;
      transfer.direction = direction_e::to_client;
      transfer.name = sanitise_name(name);
      transfer.size = size;
      transfer.path = std::move(path);
      transfer.committed = true;
      g_transfers.emplace(id, std::move(transfer));
      return id;
    }
  }  // namespace

  std::string offer_to_client(std::string_view path) {
    std::error_code code;
    const std::filesystem::path source {std::string {path}};
    if (!std::filesystem::is_regular_file(source, code) || code) {
      return {};
    }
    const auto size = std::filesystem::file_size(source, code);
    if (code || size > MAX_FILE_BYTES) {
      return {};
    }
    return register_to_client(source.string(), source.filename().string(), size);
  }

  std::string offer_from_client(std::string_view name, std::uint64_t size) {
    if (size > MAX_FILE_BYTES) {
      return {};
    }
    const auto clean = sanitise_name(name);
    // The id is part of the staged filename, so two transfers of the same name
    // in one session cannot collide. It is deliberately *not* the reported
    // name: see `stage_one`, which also builds the path, under the lock that
    // hands the id out.
    std::filesystem::path destination;
    auto id = stage_one(destination, size, clean, true);
    if (id.empty()) {
      return {};
    }
    // One file, so creating it now costs nothing and keeps the guarantee exactly
    // where it was: a disk that cannot hold this says so before any of it moves.
    if (!ensure_staged(destination, size)) {
      std::lock_guard guard {g_lock};
      g_transfers.erase(id);
      g_ahead.erase(id);
      return {};
    }
    remember_client_offer(id);
    return id;
  }

  bool is_set(std::string_view id) {
    return id.size() > 2 && id[0] == 's' && id[1] == '-';
  }

  bool find_set(std::string_view set_id, std::vector<entry_t> &out) {
    std::lock_guard guard {g_lock};
    const auto found = g_manifests.find(std::string {set_id});
    if (found == g_manifests.end()) {
      return false;
    }
    out = found->second;
    return true;
  }

  namespace {
    /**
     * @brief How many UTF-16 code units a UTF-8 path becomes on Windows.
     *
     * Counted from the lead bytes, so it needs no platform call: a four-byte
     * sequence is a surrogate pair, two units, and every other lead byte is
     * one.
     */
    std::size_t utf16_units(std::string_view utf8) {
      std::size_t units = 0;
      for (const auto byte : utf8) {
        const auto lead = static_cast<unsigned char>(byte);
        if ((lead & 0xC0) == 0x80) {
          continue;
        }
        units += lead >= 0xF0 ? 2 : 1;
      }
      return units;
    }

    /**
     * @brief The longest relative path Explorer can be handed for a paste.
     *
     * A paste into Explorer describes each entry in a `FILEGROUPDESCRIPTORW`,
     * whose `cFileName` is a fixed `WCHAR[260]` holding the whole relative
     * path. A longer one used to be cut to fit, which gave the file the wrong
     * name, or two files the same one.
     */
    constexpr std::size_t MAX_DESCRIPTOR_PATH = 259;

  }  // namespace

  bool offer_set_from_client(const std::vector<entry_t> &wanted,
                             std::string_view root_name,
                             std::string &set_id, std::vector<entry_t> &granted) {
    if (wanted.empty() || wanted.size() > MAX_ENTRIES_FROM_CLIENT) {
      BOOST_LOG(warning) << "Crate refused a set of "sv << wanted.size()
                         << " entries; this pipe carries "sv << MAX_ENTRIES_FROM_CLIENT << " at once"sv;
      return false;
    }

    // Sanitise and check for collisions before creating anything, so a refused
    // set leaves no staged files and no half-registered transfers behind.
    std::vector<entry_t> cleaned;
    cleaned.reserve(wanted.size());
    std::unordered_set<std::string> seen;
    std::uint64_t total = 0;
    std::size_t skipped = 0;
    for (const auto &entry : wanted) {
      entry_t sane;
      const auto verdict = sanitise_relative_path(entry.path, sane.path);
      if (verdict == path_verdict_e::refuse) {
        BOOST_LOG(warning) << "Crate refused a set: an entry path is not relative"sv;
        return false;
      }
      // Left out, not cut short: a path Explorer cannot be told about in full
      // is skipped and counted, exactly as a path Windows cannot represent is.
      // The client sees it as an entry that was not granted. A skipped folder
      // takes its contents with it, because every one of their paths is longer.
      if (verdict == path_verdict_e::skip || utf16_units(sane.path) > MAX_DESCRIPTOR_PATH) {
        skipped++;
        continue;
      }
      // Two different paths can sanitise to one. Without this the second would
      // silently overwrite the first, and nothing afterwards could tell that a
      // file had been lost. Compared without regard to case, because NTFS does:
      // `Readme` and `readme` from a case-sensitive Mac volume are one file once
      // staged, and the two transfers would write into each other.
      std::string folded = sane.path;
      for (auto &character : folded) {
        if (character >= 'A' && character <= 'Z') {
          character = static_cast<char>(character - 'A' + 'a');
        }
      }
      if (!seen.insert(std::move(folded)).second) {
        BOOST_LOG(warning) << "Crate refused a set: two entries became the same path"sv;
        return false;
      }
      sane.directory = entry.directory;
      sane.size = entry.directory ? 0 : entry.size;
      if (!sane.directory) {
        if (sane.size > MAX_FILE_BYTES || total > MAX_FILE_BYTES - sane.size) {
          BOOST_LOG(warning) << "Crate refused a set larger than it will accept"sv;
          return false;
        }
        total += sane.size;
      }
      cleaned.push_back(std::move(sane));
    }

    std::filesystem::path root;
    {
      std::lock_guard guard {g_lock};
      if (!g_active) {
        return false;
      }
      // The early-failure guarantee that `stage_one` used to give per file,
      // asked once for the set instead of once per entry.
      std::error_code code;
      const auto room = std::filesystem::space(g_staging, code);
      if (!code && room.available < total) {
        BOOST_LOG(warning) << "Crate refused a set of "sv << total
                           << " bytes: only "sv << room.available << " available"sv;
        return false;
      }
      set_id = "s-" + std::to_string(++g_counter);
      // The id alone. The folder's name used to be appended here, and
      // `sanitise_name` allows 180 characters — so of Windows' 260 a nested entry
      // could be left with barely thirty, and a real tree was refused for being
      // "not usable". The name is already in the manifest and in the clipboard
      // item; the directory it stages in does not need to repeat it.
      root = g_staging / set_id;
    }

    std::error_code code;
    std::filesystem::create_directories(root, code);
    if (code) {
      BOOST_LOG(warning) << "Crate could not create a staging root: "sv << code.message();
      return false;
    }

    // Directories first for their own sake, then files, because a file's staged
    // path needs its parent to exist. The declared order is parents-before-
    // children, so one pass in order is enough.
    for (auto &entry : cleaned) {
      auto full = root / std::filesystem::path {entry.path}.make_preferred();
      if (entry.directory) {
        std::filesystem::create_directories(full, code);
        if (code) {
          BOOST_LOG(warning) << "Crate could not create a staged directory: "sv << code.message();
          discard_set(set_id, root);
          return false;
        }
        continue;
      }
      std::filesystem::create_directories(full.parent_path(), code);
      if (code) {
        discard_set(set_id, root);
        return false;
      }
      auto id = stage_one(full, entry.size, full.filename().string());
      if (id.empty()) {
        discard_set(set_id, root);
        return false;
      }
      entry.transfer_id = std::move(id);
    }

    {
      std::lock_guard guard {g_lock};
      g_manifests.emplace(set_id, cleaned);
    }
    remember_client_offer(set_id);
    granted = std::move(cleaned);
    BOOST_LOG(info) << "Crate set "sv << set_id << ": "sv << granted.size()
                    << " entr(ies), "sv << total << " bytes"sv;
    if (skipped > 0) {
      BOOST_LOG(warning) << "Crate set "sv << set_id << " left out "sv << skipped
                         << " entr(ies) too long or too deep for Windows"sv;
    }
    return true;
  }

  namespace {
    /// One thing a copied selection holds, as the walk found it.
    struct walked_t {
      std::string absolute;  ///< UTF-8. What `read_range` opens; `\\?\` on Windows.
      std::string relative;  ///< UTF-8, `/`-separated, under the root's own name.
      std::string name;  ///< UTF-8, the last component.
      bool directory = false;
      std::uint64_t size = 0;
    };

    /// What a walk left out without the copy failing.
    struct walk_counts_t {
      std::size_t links = 0;  ///< Symlinks and junctions, never followed.
      std::size_t unreadable = 0;  ///< Names or folders the walk could not read.
    };

    /// Called once per entry, parents before children. False stops the walk.
    using walk_visit_fn = std::function<bool(walked_t &&)>;

#ifdef _WIN32
    /// UTF-8 from UTF-16, or nothing for a name that is not valid UTF-16. NTFS
    /// allows half a surrogate pair in a name, and no UTF-8 can say one.
    std::optional<std::string> utf8_of(const std::wstring &wide) {
      if (wide.empty()) {
        return std::string {};
      }
      const auto length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
                                              nullptr, 0, nullptr, nullptr);
      if (length <= 0) {
        return std::nullopt;
      }
      std::string out(static_cast<std::size_t>(length), '\0');
      WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
                          out.data(), length, nullptr, nullptr);
      return out;
    }

    /// A path in the `\\?\` form, which every Win32 call accepts at any length.
    std::wstring extended(std::wstring path) {
      std::replace(path.begin(), path.end(), L'/', L'\\');
      if (path.rfind(LR"(\\?\)", 0) == 0) {
        return path;
      }
      if (path.rfind(LR"(\\)", 0) == 0) {
        return LR"(\\?\UNC\)" + path.substr(2);
      }
      if (path.size() > 2 && path[1] == L':') {
        return LR"(\\?\)" + path;
      }
      return path;
    }

    /// Whether a reparse point is a link to leave out rather than a file to
    /// read. Symlinks and junctions are. A OneDrive placeholder or a
    /// deduplicated file is a reparse point too, and an ordinary file to
    /// whoever copied it.
    bool is_link(DWORD attributes, DWORD tag) {
      return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
             (tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT);
    }

    /**
     * @brief Walks a copied folder with Win32 calls on `\\?\` paths.
     *
     * Not `std::filesystem::recursive_directory_iterator`, for two reasons
     * measured in a process with the host's manifest. Past MAX_PATH its
     * per-entry checks fail, and those failures were counted as symlinks: a
     * folder whose deepest file sat at 290 characters gave "304 symlink(s)" and
     * arrived two entries short, with the client told nothing was missing. And
     * a name that is not valid UTF-16 threw out of the walk, so one such file
     * stopped the whole copy from travelling.
     *
     * Iterative, because a `\\?\` tree can nest far deeper than a thread's
     * stack would survive recursing into.
     */
    bool walk_folder(const std::wstring &root, const std::string &root_utf8, const std::string &base,
                     const walk_visit_fn &visit, walk_counts_t &counts) {
      struct pending_t {
        std::wstring folder;
        std::string folder_utf8;
        std::string relative;
      };

      std::vector<pending_t> pending {{root, root_utf8, base}};
      while (!pending.empty()) {
        auto at = std::move(pending.back());
        pending.pop_back();
        WIN32_FIND_DATAW found {};
        HANDLE search = FindFirstFileExW((at.folder + L"\\*").c_str(), FindExInfoBasic, &found,
                                         FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (search == INVALID_HANDLE_VALUE) {
          // A folder the person cannot open is left out quietly, as the walk
          // always has. Anything else is a folder that should have been
          // readable, and saying the copy is short beats a silent gap.
          if (GetLastError() != ERROR_ACCESS_DENIED) {
            counts.unreadable++;
          }
          continue;
        }
        do {
          const std::wstring name = found.cFileName;
          if (name == L"." || name == L"..") {
            continue;
          }
          if (is_link(found.dwFileAttributes, found.dwReserved0)) {
            counts.links++;
            continue;
          }
          // A folder whose name cannot be said takes its contents with it.
          const auto name_utf8 = utf8_of(name);
          if (!name_utf8) {
            counts.unreadable++;
            continue;
          }
          walked_t entry;
          entry.absolute = at.folder_utf8 + "\\" + *name_utf8;
          entry.relative = at.relative + "/" + *name_utf8;
          entry.name = *name_utf8;
          entry.directory = (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
          entry.size = entry.directory ? 0 : (static_cast<std::uint64_t>(found.nFileSizeHigh) << 32) | found.nFileSizeLow;
          if (entry.directory) {
            pending.push_back({at.folder + L"\\" + name, entry.absolute, entry.relative});
          }
          if (!visit(std::move(entry))) {
            FindClose(search);
            return false;
          }
        } while (FindNextFileW(search, &found));
        FindClose(search);
      }
      return true;
    }

    /**
     * @brief One selected item, as the walk would see it: its `\\?\` path,
     * its name, and whether it is a folder.
     */
    bool describe_root(const std::string &utf8, walked_t &out, std::wstring &wide) {
      std::wstring given;
      try {
        given = std::filesystem::path {utf8}.native();
      } catch (const std::exception &) {
        return false;
      }
      wide = extended(given);
      WIN32_FILE_ATTRIBUTE_DATA info {};
      if (!GetFileAttributesExW(wide.c_str(), GetFileExInfoStandard, &info)) {
        return false;
      }
      auto name = given;
      while (!name.empty() && name.back() == L'\\') {
        name.pop_back();
      }
      const auto slash = name.find_last_of(L"\\/");
      const auto base = utf8_of(slash == std::wstring::npos ? name : name.substr(slash + 1));
      const auto absolute = utf8_of(wide);
      if (!base || base->empty() || !absolute) {
        return false;
      }
      out.absolute = *absolute;
      out.relative = *base;
      out.name = *base;
      out.directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
      out.size = out.directory ? 0 : (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
      return true;
    }
#else
    bool describe_root(const std::string &utf8, walked_t &out, std::filesystem::path &root) {
      std::error_code code;
      root = std::filesystem::path {utf8};
      out.absolute = root.string();
      out.relative = root.filename().string();
      out.name = out.relative;
      out.directory = std::filesystem::is_directory(root, code) && !code;
      if (!out.directory) {
        if (!std::filesystem::is_regular_file(root, code) || code) {
          return false;
        }
        out.size = std::filesystem::file_size(root, code);
        if (code) {
          return false;
        }
      }
      return true;
    }

    /// Everywhere else, the standard walk, without following symlinks.
    bool walk_folder(const std::filesystem::path &root, const std::string &, const std::string &base,
                     const walk_visit_fn &visit, walk_counts_t &counts) {
      std::error_code code;
      std::filesystem::recursive_directory_iterator walk {
        root, std::filesystem::directory_options::skip_permission_denied, code
      };
      if (code) {
        return true;
      }
      for (const auto &item : walk) {
        if (item.is_symlink(code) || code) {
          counts.links++;
          continue;
        }
        const auto relative = std::filesystem::relative(item.path(), root, code);
        if (code) {
          counts.unreadable++;
          continue;
        }
        walked_t entry;
        entry.absolute = item.path().string();
        entry.relative = base + "/" + relative.generic_string();
        entry.name = item.path().filename().string();
        entry.directory = item.is_directory(code) && !code;
        if (!entry.directory) {
          entry.size = std::filesystem::file_size(item.path(), code);
          if (code) {
            counts.unreadable++;
            continue;
          }
        }
        if (!visit(std::move(entry))) {
          return false;
        }
      }
      return true;
    }
#endif
  }  // namespace

  std::string offer_set_to_client(const std::vector<std::string> &paths,
                                  std::vector<entry_t> &out,
                                  std::string *refusal,
                                  std::size_t *skipped) {
    // Written through once, at the site that knows what went wrong. A caller
    // that passed nothing gets the old behaviour exactly.
    const auto decline = [refusal](std::string why) {
      if (refusal != nullptr) {
        *refusal = std::move(why);
      }
    };
    if (paths.empty()) {
      return {};
    }

    std::vector<entry_t> found;
    std::uint64_t total = 0;
    std::size_t skipped_links = 0;
    std::size_t skipped_paths = 0;
    std::unordered_set<std::string> claimed;

    // Anything registered before a refusal has to be unregistered, or a refused
    // selection leaves its transfers behind for the rest of the session.
    auto abandon = [&found]() {
      std::lock_guard guard {g_lock};
      for (const auto &entry : found) {
        if (!entry.transfer_id.empty()) {
          g_transfers.erase(entry.transfer_id);
          g_ahead.erase(entry.transfer_id);
        }
      }
    };

    // Records one entry, registering a transfer unless it is a directory.
    // False means the whole selection has to be given up.
    auto record = [&](walked_t &&walked) -> bool {
      std::string sane;
      const auto verdict = sanitise_relative_path(walked.relative, sane);
      // The two verdicts mean opposite things and were being collapsed into one
      // branch, which silently downgraded every `refuse` to a `skip`: a
      // traversal, an absolute path, a drive letter or a UNC prefix - the shapes
      // the enum calls "not negotiating" - was dropped as quietly as a path that
      // was merely too long, and the copy carried on without it.
      if (verdict == path_verdict_e::refuse) {
        BOOST_LOG(warning) << "Crate refused a selection: an entry path is not relative"sv;
        return false;
      }
      if (verdict != path_verdict_e::ok) {
        skipped_paths++;
        return true;
      }
      // Two selected roots can hold the same name, and the second would land on
      // the first. Refused rather than dropped silently: a selection quietly
      // losing half of itself is the failure nobody can see.
      if (!claimed.insert(sane).second) {
        BOOST_LOG(warning) << "Crate refused a selection: two items share the same relative path"sv;
        return false;
      }
      entry_t entry;
      entry.path = std::move(sane);
      entry.directory = walked.directory;
      if (!walked.directory) {
        // The size the walk already found. Asking again would put the path
        // back through the calls the walk exists to avoid.
        entry.size = walked.size;
        if (entry.size > MAX_FILE_BYTES || total > MAX_FILE_BYTES - entry.size) {
          BOOST_LOG(warning) << "Crate refused a selection larger than it will accept"sv;
          return false;
        }
        total += entry.size;
        entry.transfer_id = register_to_client(std::move(walked.absolute), walked.name, entry.size);
        if (entry.transfer_id.empty()) {
          skipped_paths++;
          return true;
        }
      }
      found.push_back(std::move(entry));
      return true;
    };

    bool too_many = false;
    auto visit = [&](walked_t &&walked) -> bool {
      if (found.size() >= MAX_ENTRIES_TO_CLIENT) {
        too_many = true;
        return false;
      }
      return record(std::move(walked));
    };

    walk_counts_t counts;
    for (const auto &one : paths) {
      walked_t root;
#ifdef _WIN32
      std::wstring start;
#else
      std::filesystem::path start;
#endif
      if (!describe_root(one, root, start)) {
        continue;
      }
      // A plain file is one entry, named as it will be pasted. A folder is
      // itself first, so it exists before anything lands inside it.
      const auto absolute = root.absolute;
      const auto base = root.relative;
      const bool folder = root.directory;
      if (!visit(std::move(root))) {
        if (too_many) {
          break;
        }
        abandon();
        return {};
      }
      // Walked without following symlinks. Windows needs a privilege to create
      // one and a bundle's internal links are the common case, so an omitted
      // link with a line in the log beats sending something uncreatable.
      if (folder && !walk_folder(start, absolute, base, visit, counts)) {
        if (too_many) {
          break;
        }
        abandon();
        return {};
      }
    }

    if (too_many) {
      BOOST_LOG(warning) << "Crate refused a copy of "sv << paths.size()
                         << " item(s): more than "sv << MAX_ENTRIES_TO_CLIENT << " entries"sv;
      // Names the cap and not the total, because the walk stops at the cap
      // and never learns the total. Counting the rest would mean walking a
      // tree this host has just decided it will not carry.
      decline("That copy holds more than "
              + std::to_string(MAX_ENTRIES_TO_CLIENT)
              + " files and folders, which is more than this PC will send in one go. "
                "Copy a smaller part of it.");
      abandon();
      return {};
    }
    skipped_links = counts.links;
    if (counts.unreadable > 0) {
      BOOST_LOG(warning) << "Crate could not read "sv << counts.unreadable
                         << " entr(ies) of the copied selection; the copy is short by at least that many"sv;
      skipped_paths += counts.unreadable;
    }

    if (found.empty()) {
      return {};
    }
    if (skipped_links > 0) {
      BOOST_LOG(info) << "Crate skipped "sv << skipped_links << " symlink(s) in the copied selection"sv;
    }
    if (skipped_paths > 0) {
      BOOST_LOG(warning) << "Crate left out "sv << skipped_paths
                         << " entr(ies) of the copied selection whose paths it could not represent"sv;
    }

    std::string set_id;
    {
      std::lock_guard guard {g_lock};
      if (!g_active) {
        for (const auto &entry : found) {
          if (!entry.transfer_id.empty()) {
            g_transfers.erase(entry.transfer_id);
            g_ahead.erase(entry.transfer_id);
          }
        }
        return {};
      }
      set_id = "s-" + std::to_string(++g_counter);
      g_manifests.emplace(set_id, found);
    }
    out = std::move(found);
    // Carried out rather than only logged. A folder that arrives missing eight
    // thousand files with nothing said about it is the failure nobody can see,
    // which is the same reason the collision case refuses out loud.
    if (skipped != nullptr) {
      *skipped = skipped_paths;
    }
    BOOST_LOG(info) << "Crate offering "sv << paths.size() << " copied item(s) as "sv
                    << set_id << ": "sv << out.size() << " entr(ies), "sv << total << " bytes"sv;
    return set_id;
  }

  bool find(std::string_view id, transfer_t &out) {
    std::lock_guard guard {g_lock};
    const auto found = g_transfers.find(std::string {id});
    if (found == g_transfers.end()) {
      return false;
    }
    out = found->second;
    return true;
  }

  bool read_range(std::string_view id, std::uint64_t offset, std::uint64_t length, std::string &out) {
    if (length == 0 || length > MAX_RANGE_BYTES) {
      return false;
    }
    transfer_t transfer;
    if (!find(id, transfer) || transfer.direction != direction_e::to_client) {
      return false;
    }
    // Checked against the size recorded when the file was offered, so a range
    // cannot be used to read past the end of it.
    if (offset > transfer.size || length > transfer.size - offset) {
      return false;
    }

    std::ifstream file {std::filesystem::path {transfer.path}, std::ios::binary};
    if (!file) {
      return false;
    }
    file.seekg(static_cast<std::streamoff>(offset));
    if (!file) {
      return false;
    }
    out.resize(static_cast<std::size_t>(length));
    file.read(out.data(), static_cast<std::streamsize>(length));
    if (static_cast<std::uint64_t>(file.gcount()) != length) {
      out.clear();
      return false;
    }
    throttle(length);
    return true;
  }

  bool write_range(std::string_view id, std::uint64_t offset, std::string_view bytes) {
    if (bytes.empty() || bytes.size() > MAX_RANGE_BYTES) {
      return false;
    }
    transfer_t transfer;
    if (!find(id, transfer) || transfer.direction != direction_e::to_host) {
      return false;
    }
    if (transfer.committed) {
      return false;
    }
    if (offset > transfer.size || bytes.size() > transfer.size - offset) {
      return false;
    }

    // Created here rather than at declare time: see `stage_one`. A folder's
    // entries are only ever written if somebody actually pastes them.
    if (!ensure_staged(transfer.path, transfer.size)) {
      return false;
    }
    std::fstream file {std::filesystem::path {transfer.path}, std::ios::binary | std::ios::in | std::ios::out};
    if (!file) {
      return false;
    }
    file.seekp(static_cast<std::streamoff>(offset));
    if (!file) {
      return false;
    }
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!file) {
      return false;
    }
    file.flush();
    if (!file) {
      return false;
    }

    {
      std::lock_guard guard {g_lock};
      const auto found = g_transfers.find(std::string {id});
      if (found == g_transfers.end()) {
        return false;
      }
      // Ranges may arrive in any order and on any connection, so this counts
      // bytes rather than tracking a high-water mark. The hash at commit is
      // what actually proves the file is whole; this only catches the obvious.
      found->second.received += bytes.size();
      found->second.last_progress = std::chrono::steady_clock::now();

      // The readable prefix is a separate question, and the one a stream
      // serving Explorer needs answered. A range that starts exactly where the
      // prefix ends extends it, and may let ranges that arrived early be
      // absorbed in turn; anything else is parked until its turn comes.
      auto &ahead = g_ahead[std::string {id}];
      if (offset == found->second.contiguous) {
        found->second.contiguous += bytes.size();
        for (auto next = ahead.begin(); next != ahead.end() && next->first <= found->second.contiguous;) {
          // `<=` rather than `==`: a range that overlaps what is already there
          // still extends the prefix if it reaches further, and a duplicate
          // range - which a retry can produce - extends it by nothing.
          found->second.contiguous = std::max(found->second.contiguous, next->first + next->second);
          next = ahead.erase(next);
        }
      } else if (offset > found->second.contiguous) {
        auto &recorded = ahead[offset];
        recorded = std::max(recorded, static_cast<std::uint64_t>(bytes.size()));
      }
    }
    // A stream serving Explorer may be waiting on exactly these bytes.
    g_wake.notify_all();
    throttle(bytes.size());
    return true;
  }

  bool file_sha256(std::string_view path, std::string &hex, std::string *error) {
    auto fail = [error](std::string reason) {
      if (error) {
        *error = std::move(reason);
      }
      return false;
    };

    std::ifstream file {std::filesystem::path {std::string {path}}, std::ios::binary};
    if (!file) {
      return fail("could not open the file: "s + std::generic_category().message(errno));
    }
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    if (!context) {
      return fail("could not create a SHA-256 context");
    }
    if (EVP_DigestInit_ex(context, EVP_sha256(), nullptr) != 1) {
      EVP_MD_CTX_free(context);
      return fail("could not start SHA-256");
    }
    std::array<char, 64 * 1024> buffer {};
    while (file.read(buffer.data(), buffer.size()) || file.gcount() > 0) {
      if (EVP_DigestUpdate(context, buffer.data(), static_cast<std::size_t>(file.gcount())) != 1) {
        EVP_MD_CTX_free(context);
        return fail("SHA-256 update failed");
      }
      if (file.eof()) {
        break;
      }
    }
    if (file.bad()) {
      EVP_MD_CTX_free(context);
      return fail("reading the file failed: "s + std::generic_category().message(errno));
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest {};
    unsigned int length = 0;
    const auto ok = EVP_DigestFinal_ex(context, digest.data(), &length) == 1;
    EVP_MD_CTX_free(context);
    if (!ok) {
      return fail("SHA-256 finalization failed");
    }

    static constexpr char alphabet[] = "0123456789abcdef";
    hex.clear();
    hex.reserve(static_cast<std::size_t>(length) * 2);
    for (unsigned int i = 0; i < length; i++) {
      hex.push_back(alphabet[digest[i] >> 4]);
      hex.push_back(alphabet[digest[i] & 0x0F]);
    }
    return true;
  }

  bool commit_from_client(std::string_view id, std::string_view expected_sha256, std::string &host_path) {
    transfer_t transfer;
    if (!find(id, transfer) || transfer.direction != direction_e::to_host) {
      return false;
    }
    // The **contiguous** prefix, not the total. `received` counts bytes wherever
    // they landed and a retry can resend a range that already arrived, so a
    // total equal to the size is compatible with a file that still has a hole in
    // it: two copies of one range and none of another. The watermark cannot say
    // that.
    if (transfer.contiguous < transfer.size) {
      BOOST_LOG(warning) << "Crate refused an incomplete transfer: "sv
                         << transfer.contiguous << " of "sv << transfer.size
                         << " bytes readable"sv;
      return false;
    }

    // A hash is required, not optional.
    //
    // It used to be skipped when the client sent none, and `committed` was set
    // anyway — so the one thing that actually proves a multi-gigabyte reassembly
    // is correct could be opted out of by omitting a field. Nothing legitimate
    // omits it, and a file handed to somebody unverified is the failure this
    // whole route exists to prevent.
    if (expected_sha256.empty()) {
      BOOST_LOG(warning) << "Crate refused a transfer that came with no hash"sv;
      return false;
    }

    // A zero-byte file is never sent a range, and a file in a set stages nothing
    // until a range arrives (see `stage_one`), so there can be no file here to
    // hash. The client commits an empty file all the same, with the SHA-256 of
    // nothing, and that failed with "could not open the file" for every empty
    // file inside a copied folder.
    if (transfer.size == 0 && !ensure_staged(transfer.path, 0)) {
      return false;
    }

    std::string actual;
    if (std::string hash_error; !file_sha256(transfer.path, actual, &hash_error)) {
      BOOST_LOG(warning) << "Crate could not hash a received file, so it was not committed: "sv << hash_error;
      return false;
    }
    // Compared case-insensitively so a client that sends uppercase hex is not
    // told its perfectly good file is corrupt.
    std::string expected {expected_sha256};
    std::transform(expected.begin(), expected.end(), expected.begin(), [](unsigned char character) {
      return static_cast<char>(std::tolower(character));
    });
    if (expected != actual) {
      BOOST_LOG(warning) << "Crate transfer failed its hash and was discarded"sv;
      std::error_code code;
      remove_staged(transfer.path, code);
      std::lock_guard guard {g_lock};
      g_transfers.erase(std::string {id});
      g_ahead.erase(std::string {id});
      return false;
    }

    {
      std::lock_guard guard {g_lock};
      const auto found = g_transfers.find(std::string {id});
      if (found == g_transfers.end()) {
        return false;
      }
      found->second.committed = true;
      g_ahead.erase(std::string {id});
    }
    // A stream serving Explorer may be waiting on the tail of this file, and a
    // commit is the last thing that will ever land in it.
    g_wake.notify_all();
    host_path = transfer.path;
    return true;
  }

  void throttle(std::uint64_t bytes) {
    using clock = std::chrono::steady_clock;
    clock::duration wait {};
    {
      std::lock_guard guard {g_rate_lock};
      const auto ceiling = static_cast<double>(g_rate_mbps) * 1000.0 * 1000.0 / 8.0;
      if (ceiling <= 0) {
        return;
      }
      const auto seconds_for = [ceiling](double count) {
        return std::chrono::duration_cast<clock::duration>(std::chrono::duration<double> {count / ceiling});
      };
      const auto now = clock::now();
      // An engine that has been idle may move one range at once and no more:
      // the clock is never allowed to fall further behind now than one range's
      // worth, so idle time cannot be banked and spent as a burst.
      const auto floor = now - seconds_for(static_cast<double>(MAX_RANGE_BYTES));
      if (g_rate_next < floor) {
        g_rate_next = floor;
      }
      g_rate_next += seconds_for(static_cast<double>(bytes));
      if (g_rate_next > now) {
        wait = g_rate_next - now;
      }
    }
    // Outside the lock, and on a worker. The event thread never reaches here,
    // and no lock a frame could want is held across this sleep.
    //
    // Bounded so a very low ceiling cannot hold one range past the client's
    // 60-second range timeout. The booked time is not forgiven when the wait
    // is cut short: the clock stays where it is, so the next range waits that
    // much longer and the average still holds. The previous limiter wrote the
    // debt off before sleeping, which let four concurrent ranges each pace
    // themselves as though alone: 770 Mbps measured against a 300 Mbps ceiling.
    if (wait > clock::duration::zero()) {
      std::this_thread::sleep_for(std::min<clock::duration>(wait, std::chrono::seconds {30}));
    }
  }

}  // namespace crate
