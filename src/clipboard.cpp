/**
 * @file src/clipboard.cpp
 * @brief Universal Clipboard broker implementation.
 */
// local includes
#include "clipboard.h"

#include "logging.h"

// standard includes
#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace std::literals;

namespace clipboard {

  namespace {

    struct waiter_t {
      std::uint64_t after = 0;
      std::chrono::steady_clock::time_point deadline;
      std::function<void(poll_answer_t)> deliver;
    };

    std::mutex mutex;
    std::condition_variable cv;

    /// Held for the whole of `start_session` and `stop_session`, so the two
    /// cannot interleave. `stop_session` releases `mutex` before it joins the
    /// reaper, and a `start_session` slipping into that gap would move-assign a
    /// new thread over the joinable old one, which is `std::terminate`, and
    /// would clear the stop flag the old reaper is about to look at.
    std::mutex lifecycle_mutex;

    bool active = false;
    std::string owner_cert;
    std::uint64_t sequence = 0;
    std::optional<item_t> latest;
    std::vector<waiter_t> waiters;

    std::thread reaper;
    bool reaper_should_stop = false;
    /// Bumped under the lock whenever a waiter is registered. The reaper
    /// samples it before sleeping, so a registration that lands either side of
    /// it produces the same result: come back and recompute the deadline.
    std::uint64_t waiters_generation = 0;

    apply_fn apply_handler;
    apply_file_fn apply_file_handler;
    apply_rich_fn apply_rich_handler;
    session_fn session_handler;

    // The blob store for rich copies. A lock of its own, never held across
    // disk work and never taken together with the broker's.
    struct blob_t {
      std::string uti;
      std::filesystem::path path;
      std::uint64_t size = 0;
    };

    std::mutex blob_lock;
    std::filesystem::path blob_root;
    bool blob_open = false;  ///< Accepting blobs: only while a session runs.
    std::uint64_t blob_session = 0;  ///< Bumped per session, so a late write lands nowhere.
    std::uint64_t blob_counter = 0;
    std::deque<std::string> blob_order;  ///< Oldest first.
    std::unordered_map<std::string, blob_t> blobs;
    std::uint64_t blob_bytes = 0;

    /// What the store holds before the oldest blob goes: the current copy and
    /// the one before it, at the largest either can be. A copy never spans
    /// more than a handful of blobs, so the count only stops a client that
    /// uploads blobs and never names them.
    constexpr std::size_t MAX_BLOBS = 64;
    constexpr std::uint64_t MAX_STORE_BYTES = 2 * MAX_RICH_BYTES;

    /** @brief Empties the store and its directory. Called with blob_lock held. */
    void clear_blobs_locked() {
      blobs.clear();
      blob_order.clear();
      blob_bytes = 0;
      if (!blob_root.empty()) {
        std::error_code code;
        std::filesystem::remove_all(blob_root, code);
      }
    }

    /** @brief Drops the oldest blobs until the store is within its bounds. */
    void evict_locked() {
      while (!blob_order.empty() && (blob_order.size() > MAX_BLOBS || blob_bytes > MAX_STORE_BYTES)) {
        const auto oldest = blob_order.front();
        blob_order.pop_front();
        const auto found = blobs.find(oldest);
        if (found == blobs.end()) {
          continue;
        }
        blob_bytes -= found->second.size;
        std::error_code code;
        std::filesystem::remove(found->second.path, code);
        blobs.erase(found);
      }
    }

    /**
     * @brief Reserves a blob id and a path for it, or refuses.
     */
    bool reserve_blob(std::string_view uti, std::uint64_t size, std::string &id,
                      std::filesystem::path &path, std::uint64_t &session) {
      if (!is_valid_uti(uti) || size > MAX_RICH_BYTES) {
        return false;
      }
      std::lock_guard guard {blob_lock};
      if (!blob_open || blob_root.empty()) {
        return false;
      }
      id = "b-" + std::to_string(++blob_counter);
      path = blob_root / id;
      session = blob_session;
      return true;
    }

    /**
     * @brief Records a blob whose bytes are on disk, unless the session that
     * reserved it has ended.
     */
    bool register_blob(const std::string &id, std::string_view uti, const std::filesystem::path &path,
                       std::uint64_t size, std::uint64_t session) {
      std::lock_guard guard {blob_lock};
      if (!blob_open || session != blob_session) {
        std::error_code code;
        std::filesystem::remove(path, code);
        return false;
      }
      blobs[id] = blob_t {std::string {uti}, path, size};
      blob_order.push_back(id);
      blob_bytes += size;
      evict_locked();
      return blobs.count(id) > 0;
    }

    void open_blob_store() {
      std::lock_guard guard {blob_lock};
      clear_blobs_locked();
      ++blob_session;
      if (blob_root.empty()) {
        return;
      }
      std::error_code code;
      std::filesystem::create_directories(blob_root, code);
      if (code) {
        BOOST_LOG(warning) << "Clipboard could not create its blob directory: "sv << code.message();
        return;
      }
      blob_open = true;
    }

    void close_blob_store() {
      std::lock_guard guard {blob_lock};
      blob_open = false;
      ++blob_session;
      clear_blobs_locked();
    }

    /**
     * @brief One numeric field of an "HTML Format" header, or -1.
     */
    long long cf_html_field(std::string_view header, std::string_view name) {
      std::string key {name};
      key += ':';
      const auto at = header.find(key);
      if (at == std::string_view::npos) {
        return -1;
      }
      auto cursor = at + key.size();
      bool negative = false;
      if (cursor < header.size() && header[cursor] == '-') {
        negative = true;
        ++cursor;
      }
      long long value = 0;
      bool digits = false;
      while (cursor < header.size() && std::isdigit(static_cast<unsigned char>(header[cursor]))) {
        value = value * 10 + (header[cursor] - '0');
        digits = true;
        if (value > (1ll << 40)) {
          return -1;
        }
        ++cursor;
      }
      if (!digits || negative) {
        return -1;
      }
      return value;
    }

    /**
     * @brief Build the answer for a waiter that `latest` already satisfies.
     *
     * A client-origin item is never handed back to the client that uploaded it.
     * It still moves that client's cursor, which is what keeps the next poll
     * from asking about an item it produced itself.
     */
    poll_answer_t answer_from_latest_locked() {
      poll_answer_t answer;
      answer.sequence = sequence;
      if (!latest) {
        answer.result = poll_result_e::idle;
        return answer;
      }
      if (latest->origin == origin_e::host) {
        answer.result = poll_result_e::item;
        answer.item = *latest;
      } else {
        answer.result = poll_result_e::cursor;
      }
      return answer;
    }

    /**
     * @brief Take every waiter the newest item satisfies, leaving the rest.
     */
    std::vector<waiter_t> take_satisfied_locked() {
      std::vector<waiter_t> ready;
      std::vector<waiter_t> remaining;
      remaining.reserve(waiters.size());
      for (auto &waiter : waiters) {
        if (waiter.after < sequence) {
          ready.push_back(std::move(waiter));
        } else {
          remaining.push_back(std::move(waiter));
        }
      }
      waiters = std::move(remaining);
      return ready;
    }

    /**
     * @brief Expire waiters whose poll window has closed.
     *
     * The whole reason this thread exists. Everything else here is driven by a
     * caller; a timeout is not, and the HTTPS event thread must never be the
     * one waiting for it.
     */
    void reaper_loop() {
      for (;;) {
        std::vector<waiter_t> expired;
        {
          std::unique_lock lock {mutex};
          auto next = std::chrono::steady_clock::now() + 1s;
          for (const auto &waiter : waiters) {
            next = std::min(next, waiter.deadline);
          }
          // The predicate has to cover the registration as well as the stop.
          // Without the generation, `wait_until` keeps waiting until `next`
          // whenever the predicate is false, which throws away the notify
          // `wait_for_item` sends precisely so this loop can recompute `next`
          // for a newly registered, earlier deadline. Without the predicate at
          // all, a notify sent in the moment before this thread starts waiting
          // is lost and the loop sleeps out its old deadline instead. Sampling
          // the generation under the same lock the writers take makes both
          // orders behave the same.
          const auto observed = waiters_generation;
          cv.wait_until(lock, next, [observed] {
            return reaper_should_stop || waiters_generation != observed;
          });
          if (reaper_should_stop) {
            return;
          }

          const auto now = std::chrono::steady_clock::now();
          std::vector<waiter_t> remaining;
          remaining.reserve(waiters.size());
          for (auto &waiter : waiters) {
            if (waiter.deadline <= now) {
              expired.push_back(std::move(waiter));
            } else {
              remaining.push_back(std::move(waiter));
            }
          }
          waiters = std::move(remaining);
        }

        // Outside the lock. A deliver callback writes an HTTP response.
        for (auto &waiter : expired) {
          poll_answer_t answer;
          answer.result = poll_result_e::idle;
          {
            std::lock_guard lock {mutex};
            answer.sequence = sequence;
          }
          waiter.deliver(std::move(answer));
        }
      }
    }

  }  // namespace

  void set_platform_handlers(apply_fn apply, session_fn session, apply_file_fn apply_file,
                             apply_rich_fn apply_rich) {
    std::lock_guard lock {mutex};
    apply_handler = std::move(apply);
    session_handler = std::move(session);
    apply_file_handler = std::move(apply_file);
    apply_rich_handler = std::move(apply_rich);
  }

  void set_blob_root(std::string root) {
    std::lock_guard guard {blob_lock};
    if (root.empty()) {
      // `"" / "clipboard"` is a folder of that name in the working directory,
      // and the store empties its root with remove_all: whatever the caller
      // meant, it did not mean that. No root leaves the store closed.
      blob_root.clear();
      return;
    }
    blob_root = path_from_utf8(root) / "clipboard";
    // Whatever an earlier run left: a process that exits mid-stream never
    // reaches `stop_session`.
    clear_blobs_locked();
  }

  bool is_valid_uti(std::string_view uti) {
    if (uti.empty() || uti.size() > 128) {
      return false;
    }
    return std::all_of(uti.begin(), uti.end(), [](char c) {
      return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-';
    });
  }

  bool store_blob(std::string_view uti, std::string_view bytes, std::string &id) {
    std::filesystem::path path;
    std::uint64_t session = 0;
    if (!reserve_blob(uti, bytes.size(), id, path, session)) {
      return false;
    }
    {
      std::ofstream file {path, std::ios::binary | std::ios::trunc};
      if (!file) {
        BOOST_LOG(warning) << "Clipboard could not write a blob"sv;
        return false;
      }
      file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      if (!file) {
        file.close();
        std::error_code code;
        std::filesystem::remove(path, code);
        BOOST_LOG(warning) << "Clipboard could not write a blob"sv;
        return false;
      }
    }
    return register_blob(id, uti, path, bytes.size(), session);
  }

  bool adopt_blob(std::string_view uti, const std::string &source, representation_t &out) {
    std::error_code code;
    const auto from = path_from_utf8(source);
    const auto size = std::filesystem::file_size(from, code);
    if (code) {
      return false;
    }
    std::string id;
    std::filesystem::path path;
    std::uint64_t session = 0;
    if (!reserve_blob(uti, size, id, path, session)) {
      return false;
    }
    std::filesystem::copy_file(from, path,
                               std::filesystem::copy_options::overwrite_existing, code);
    if (code) {
      BOOST_LOG(warning) << "Clipboard could not take a copied representation: "sv << code.message();
      return false;
    }
    if (!register_blob(id, uti, path, size, session)) {
      return false;
    }
    out.uti = std::string {uti};
    out.blob = id;
    out.size = size;
    return true;
  }

  bool blob_file(std::string_view id, std::string &path, std::uint64_t &size) {
    std::lock_guard guard {blob_lock};
    const auto found = blobs.find(std::string {id});
    if (found == blobs.end()) {
      return false;
    }
    path = utf8_from_path(found->second.path);
    size = found->second.size;
    return true;
  }

  std::string cf_html_from_html(std::string_view html) {
    static constexpr std::string_view START = "<!--StartFragment-->";
    static constexpr std::string_view END = "<!--EndFragment-->";

    std::string lower {html};
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });

    std::string document;
    std::size_t fragment_start = 0;
    std::size_t fragment_end = 0;
    const auto body = lower.find("<body");
    const auto opened = body == std::string::npos ? std::string::npos : lower.find('>', body);
    const auto closed = lower.rfind("</body");
    if (opened != std::string::npos && closed != std::string::npos && closed > opened) {
      document.reserve(html.size() + START.size() + END.size());
      document.append(html.substr(0, opened + 1));
      document.append(START);
      fragment_start = document.size();
      document.append(html.substr(opened + 1, closed - opened - 1));
      fragment_end = document.size();
      document.append(END);
      document.append(html.substr(closed));
    } else {
      document = "<html><body>";
      document.append(START);
      fragment_start = document.size();
      document.append(html);
      fragment_end = document.size();
      document.append(END);
      document.append("</body></html>");
    }

    // Ten digits each, so the header's own length does not depend on the
    // numbers written into it.
    const auto header_for = [](std::size_t start_html, std::size_t end_html,
                               std::size_t start_fragment, std::size_t end_fragment) {
      char buffer[160];
      std::snprintf(buffer, sizeof(buffer),
                    "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\n"
                    "StartFragment:%010zu\r\nEndFragment:%010zu\r\n",
                    start_html, end_html, start_fragment, end_fragment);
      return std::string {buffer};
    };
    const auto length = header_for(0, 0, 0, 0).size();
    auto block = header_for(length, length + document.size(),
                            length + fragment_start, length + fragment_end);
    block.append(document);
    return block;
  }

  bool html_from_cf_html(std::string_view block, std::string &html) {
    while (!block.empty() && block.back() == '\0') {
      block.remove_suffix(1);
    }
    // The header is everything before the markup starts.
    const auto markup = block.find('<');
    const auto header = block.substr(0, markup == std::string_view::npos ? block.size() : markup);
    const auto size = static_cast<long long>(block.size());
    const auto start_html = cf_html_field(header, "StartHTML");
    const auto end_html = cf_html_field(header, "EndHTML");
    if (start_html >= 0 && end_html > start_html && end_html <= size) {
      html.assign(block.substr(static_cast<std::size_t>(start_html),
                               static_cast<std::size_t>(end_html - start_html)));
      return true;
    }
    const auto start_fragment = cf_html_field(header, "StartFragment");
    const auto end_fragment = cf_html_field(header, "EndFragment");
    if (start_fragment >= 0 && end_fragment > start_fragment && end_fragment <= size) {
      html.assign(block.substr(static_cast<std::size_t>(start_fragment),
                               static_cast<std::size_t>(end_fragment - start_fragment)));
      return true;
    }
    return false;
  }

  void start_session(std::string owner_certificate) {
    std::lock_guard lifecycle {lifecycle_mutex};
    session_fn notify;
    {
      std::lock_guard lock {mutex};
      if (active) {
        return;
      }
      active = true;
      owner_cert = std::move(owner_certificate);
      sequence = 0;
      latest.reset();
      waiters.clear();
      waiters_generation = 0;
      reaper_should_stop = false;
      notify = session_handler;
      // Created while the lock is held, and not after. Between setting `active`
      // and creating the thread there is a window in which a concurrent
      // `stop_session` would see an active session, set the stop flag, find
      // nothing joinable, and return; the thread would then be created and exit
      // immediately, leaving a joinable `std::thread` that the next
      // `start_session` move-assigns over, which is `std::terminate`. The new
      // thread simply blocks on this mutex until the block closes.
      reaper = std::thread {reaper_loop};
    }

    open_blob_store();
    if (notify) {
      notify(true);
    }
    BOOST_LOG(info) << "Clipboard sharing opened for the streaming client"sv;
  }

  /**
   * @brief Close the session.
   *
   * Never call this from a `deliver` or `complete` callback. Those run on
   * whichever thread resolved the poll, and when that thread is the reaper this
   * would be a self-join. Every caller today is the stream teardown or the
   * process-exit guard below.
   */
  void stop_session() {
    std::lock_guard lifecycle {lifecycle_mutex};
    std::vector<waiter_t> pending;
    session_fn notify;
    {
      std::lock_guard lock {mutex};
      if (!active) {
        return;
      }
      active = false;
      owner_cert.clear();
      sequence = 0;
      latest.reset();
      pending = std::move(waiters);
      waiters.clear();
      reaper_should_stop = true;
      notify = session_handler;
    }

    cv.notify_all();
    // Joined outside the lock: the reaper takes it on every wake.
    if (reaper.joinable()) {
      reaper.join();
    }

    close_blob_store();
    if (notify) {
      notify(false);
    }
    for (auto &waiter : pending) {
      poll_answer_t answer;
      answer.result = poll_result_e::ended;
      waiter.deliver(std::move(answer));
    }
    BOOST_LOG(info) << "Clipboard sharing closed; "sv << pending.size() << " waiting poll(s) released"sv;
  }

  bool session_active() {
    std::lock_guard lock {mutex};
    return active;
  }

  bool owns_session(std::string_view certificate) {
    std::lock_guard lock {mutex};
    // Exact certificate equality, the same comparison the pairing table uses.
    // Being paired is not enough: a second paired client, or this client
    // outside a stream, has no business reading the desktop's clipboard.
    return active && !certificate.empty() && certificate == owner_cert;
  }

  void publish_host_text(std::string utf8) {
    std::vector<waiter_t> ready;
    poll_answer_t answer;
    {
      std::lock_guard lock {mutex};
      if (!active) {
        return;
      }
      ++sequence;
      item_t item;
      item.id = "h" + std::to_string(sequence);
      item.origin = origin_e::host;
      item.sequence = sequence;
      item.kind = std::string {KIND_TEXT};
      item.text = std::move(utf8);
      latest = std::move(item);
      answer = answer_from_latest_locked();
      ready = take_satisfied_locked();
    }

    BOOST_LOG(debug) << "Clipboard host to client: text, "sv << answer.item.text.size()
                     << " bytes, sequence "sv << answer.sequence;
    for (auto &waiter : ready) {
      waiter.deliver(answer);
    }
  }

  void publish_host_folder(std::string set_id, std::string name, std::uint64_t size,
                           std::vector<crate::entry_t> entries, std::uint64_t skipped) {
    std::vector<waiter_t> ready;
    poll_answer_t answer;
    std::size_t count = entries.size();
    {
      std::lock_guard lock {mutex};
      if (!active) {
        return;
      }
      ++sequence;
      item_t item;
      item.id = "h" + std::to_string(sequence);
      item.origin = origin_e::host;
      item.sequence = sequence;
      item.kind = std::string {KIND_FILE};
      item.crate_id = std::move(set_id);
      item.name = std::move(name);
      item.size = size;
      item.entries = std::move(entries);
      item.skipped = skipped;
      latest = std::move(item);
      answer = answer_from_latest_locked();
      ready = take_satisfied_locked();
    }

    BOOST_LOG(info) << "Clipboard host to client: folder, "sv << count
                    << " entr(ies), "sv << answer.item.size << " bytes, sequence "sv
                    << answer.item.sequence;
    for (auto &waiter : ready) {
      waiter.deliver(answer);
    }
  }

  void publish_host_refusal(std::string reason) {
    std::vector<waiter_t> ready;
    poll_answer_t answer;
    {
      std::lock_guard lock {mutex};
      if (!active) {
        return;
      }
      ++sequence;
      item_t item;
      item.id = "h" + std::to_string(sequence);
      item.origin = origin_e::host;
      item.sequence = sequence;
      item.kind = std::string {KIND_REFUSED};
      // The reason travels in the text field, which is what every client
      // already decodes. `size` stays zero: there is no payload to count, and a
      // client that checked one against the other would throw the explanation
      // away for disagreeing with a byte count it never had.
      item.text = std::move(reason);
      latest = std::move(item);
      answer = answer_from_latest_locked();
      ready = take_satisfied_locked();
    }

    BOOST_LOG(info) << "Clipboard host to client: refused, sequence "sv
                    << answer.item.sequence << ": "sv << answer.item.text;
    for (auto &waiter : ready) {
      waiter.deliver(answer);
    }
  }

  void publish_host_file(std::string crate_id, std::string name, std::uint64_t size) {
    std::vector<waiter_t> ready;
    poll_answer_t answer;
    {
      std::lock_guard lock {mutex};
      if (!active) {
        return;
      }
      ++sequence;
      item_t item;
      item.id = "h" + std::to_string(sequence);
      item.origin = origin_e::host;
      item.sequence = sequence;
      item.kind = std::string {KIND_FILE};
      item.crate_id = std::move(crate_id);
      item.name = std::move(name);
      item.size = size;
      latest = std::move(item);
      answer = answer_from_latest_locked();
      ready = take_satisfied_locked();
    }

    BOOST_LOG(info) << "Clipboard host to client: file, "sv << answer.item.size
                    << " bytes, sequence "sv << answer.sequence;
    for (auto &waiter : ready) {
      waiter.deliver(answer);
    }
  }

  void wait_for_item(std::uint64_t after, std::chrono::milliseconds timeout, std::function<void(poll_answer_t)> deliver) {
    poll_answer_t answer;
    {
      std::lock_guard lock {mutex};
      if (!active) {
        answer.result = poll_result_e::ended;
      } else if (sequence > after) {
        answer = answer_from_latest_locked();
      } else {
        waiter_t waiter;
        waiter.after = after;
        waiter.deadline = std::chrono::steady_clock::now() + timeout;
        waiter.deliver = std::move(deliver);
        waiters.push_back(std::move(waiter));
        ++waiters_generation;
        cv.notify_all();
        return;
      }
    }
    deliver(std::move(answer));
  }

  void upload_text(std::string utf8, std::function<void(upload_answer_t)> complete) {
    apply_fn apply;
    {
      std::lock_guard lock {mutex};
      if (!active) {
        // Answered outside the lock below.
        apply = nullptr;
      } else {
        apply = apply_handler;
      }
    }

    if (!apply) {
      complete(upload_answer_t {});
      return;
    }

    const auto byte_count = utf8.size();
    auto text = utf8;
    apply(std::move(utf8), [text = std::move(text), byte_count, complete = std::move(complete)](bool ok) mutable {
      std::vector<waiter_t> ready;
      poll_answer_t answer;
      upload_answer_t reply;
      {
        std::lock_guard lock {mutex};
        if (!active) {
          reply.accepted = false;
        } else if (!ok) {
          // Windows would not take it. No sequence is spent and no item is
          // published, so the client's own copy stays the newest thing it
          // knows about and a paste keeps waiting rather than falling back to
          // whatever the desktop still holds.
          reply.accepted = true;
          reply.applied = false;
        } else {
          ++sequence;
          item_t item;
          item.id = "c" + std::to_string(sequence);
          item.origin = origin_e::client;
          item.sequence = sequence;
          item.kind = std::string {KIND_TEXT};
          item.text = std::move(text);
          latest = std::move(item);
          reply.accepted = true;
          reply.applied = true;
          reply.sequence = sequence;
          reply.id = latest->id;
          answer = answer_from_latest_locked();
          ready = take_satisfied_locked();
        }
      }

      if (reply.applied) {
        BOOST_LOG(debug) << "Clipboard client to host: text, "sv << byte_count
                         << " bytes, sequence "sv << reply.sequence << ", applied"sv;
      } else {
        BOOST_LOG(warning) << "Clipboard client to host: text, "sv << byte_count
                           << " bytes, not applied"sv;
      }
      for (auto &waiter : ready) {
        waiter.deliver(answer);
      }
      complete(std::move(reply));
    });
  }

  void upload_file(std::string transfer_id, std::string name, std::uint64_t size, std::function<void(upload_answer_t)> complete) {
    apply_file_fn apply;
    {
      std::lock_guard lock {mutex};
      apply = active ? apply_file_handler : nullptr;
    }

    if (!apply) {
      complete(upload_answer_t {});
      return;
    }

    apply(std::move(transfer_id), name, size, [name, size, complete = std::move(complete)](bool ok) mutable {
      std::vector<waiter_t> ready;
      poll_answer_t answer;
      upload_answer_t reply;
      {
        std::lock_guard lock {mutex};
        if (!active) {
          reply.accepted = false;
        } else if (!ok) {
          // Windows would not take it. No sequence is spent, so the client's
          // own copy stays the newest thing it knows about.
          reply.accepted = true;
          reply.applied = false;
        } else {
          ++sequence;
          item_t item;
          item.id = "c" + std::to_string(sequence);
          item.origin = origin_e::client;
          item.sequence = sequence;
          item.kind = std::string {KIND_FILE};
          item.name = name;
          item.size = size;
          latest = std::move(item);
          reply.accepted = true;
          reply.applied = true;
          reply.sequence = sequence;
          reply.id = latest->id;
          answer = answer_from_latest_locked();
          ready = take_satisfied_locked();
        }
      }

      if (reply.applied) {
        BOOST_LOG(info) << "Clipboard client to host: file, "sv << size
                        << " bytes, sequence "sv << reply.sequence << ", applied"sv;
      } else {
        BOOST_LOG(warning) << "Clipboard client to host: file, "sv << size
                           << " bytes, not applied"sv;
      }
      for (auto &waiter : ready) {
        waiter.deliver(answer);
      }
      complete(std::move(reply));
    });
  }

  void publish_host_rich(std::vector<representation_t> representations) {
    std::vector<waiter_t> ready;
    poll_answer_t answer;
    std::uint64_t total = 0;
    for (const auto &one : representations) {
      total += one.size;
    }
    const auto count = representations.size();
    {
      std::lock_guard lock {mutex};
      if (!active) {
        return;
      }
      ++sequence;
      item_t item;
      item.id = "h" + std::to_string(sequence);
      item.origin = origin_e::host;
      item.sequence = sequence;
      item.kind = std::string {KIND_RICH};
      item.size = total;
      item.representations = std::move(representations);
      latest = std::move(item);
      answer = answer_from_latest_locked();
      ready = take_satisfied_locked();
    }

    BOOST_LOG(info) << "Clipboard host to client: rich, "sv << count << " representation(s), "sv
                    << total << " bytes, sequence "sv << answer.sequence;
    for (auto &waiter : ready) {
      waiter.deliver(answer);
    }
  }

  void upload_rich(std::vector<representation_t> representations, std::function<void(upload_answer_t)> complete) {
    apply_rich_fn apply;
    {
      std::lock_guard lock {mutex};
      apply = active ? apply_rich_handler : nullptr;
    }
    if (!apply) {
      complete(upload_answer_t {});
      return;
    }

    std::vector<std::pair<std::string, std::string>> located;
    std::uint64_t total = 0;
    for (const auto &one : representations) {
      std::string path;
      std::uint64_t size = 0;
      if (!blob_file(one.blob, path, size)) {
        BOOST_LOG(warning) << "Clipboard client to host: rich copy names blob "sv << one.blob
                           << ", which is not in the store"sv;
        continue;
      }
      located.emplace_back(one.uti, std::move(path));
      total += size;
    }
    if (located.empty()) {
      upload_answer_t reply;
      reply.accepted = true;
      complete(std::move(reply));
      return;
    }

    apply(std::move(located), [representations = std::move(representations), total, complete = std::move(complete)](bool ok) mutable {
      std::vector<waiter_t> ready;
      poll_answer_t answer;
      upload_answer_t reply;
      {
        std::lock_guard lock {mutex};
        if (!active) {
          reply.accepted = false;
        } else if (!ok) {
          reply.accepted = true;
          reply.applied = false;
        } else {
          ++sequence;
          item_t item;
          item.id = "c" + std::to_string(sequence);
          item.origin = origin_e::client;
          item.sequence = sequence;
          item.kind = std::string {KIND_RICH};
          item.size = total;
          item.representations = std::move(representations);
          latest = std::move(item);
          reply.accepted = true;
          reply.applied = true;
          reply.sequence = sequence;
          reply.id = latest->id;
          answer = answer_from_latest_locked();
          ready = take_satisfied_locked();
        }
      }

      if (reply.applied) {
        BOOST_LOG(info) << "Clipboard client to host: rich, "sv << total
                        << " bytes, sequence "sv << reply.sequence << ", applied"sv;
      } else {
        BOOST_LOG(warning) << "Clipboard client to host: rich, "sv << total
                           << " bytes, not applied"sv;
      }
      for (auto &waiter : ready) {
        waiter.deliver(answer);
      }
      complete(std::move(reply));
    });
  }

  namespace {

    /**
     * @brief Closes any session still open when the process exits.
     *
     * Declared after `reaper`, so it is destroyed before it: namespace-scope
     * objects go in reverse order of construction. A process that exits
     * mid-stream without reaching `stream::session::join()` would otherwise run
     * `~std::thread` on a joinable thread, which is `std::terminate`.
     */
    struct reaper_guard_t {
      ~reaper_guard_t() {
        stop_session();
      }
    };

    const reaper_guard_t reaper_guard;

  }  // namespace

  bool is_valid_utf8(std::string_view bytes) {
    const auto *p = reinterpret_cast<const unsigned char *>(bytes.data());
    const auto *end = p + bytes.size();
    while (p < end) {
      const unsigned char lead = *p;
      int length = 0;
      std::uint32_t code = 0;
      if (lead < 0x80) {
        ++p;
        continue;
      } else if ((lead & 0xE0) == 0xC0) {
        length = 2;
        code = lead & 0x1F;
      } else if ((lead & 0xF0) == 0xE0) {
        length = 3;
        code = lead & 0x0F;
      } else if ((lead & 0xF8) == 0xF0) {
        length = 4;
        code = lead & 0x07;
      } else {
        return false;
      }

      if (end - p < length) {
        return false;
      }
      for (int i = 1; i < length; ++i) {
        const unsigned char continuation = p[i];
        if ((continuation & 0xC0) != 0x80) {
          return false;
        }
        code = (code << 6) | (continuation & 0x3F);
      }

      // Overlong encodings, UTF-16 surrogate halves, and anything past the
      // Unicode maximum are all malformed. Accepting any of them would mean
      // handing Windows a code unit it cannot store, or handing the client
      // bytes it cannot decode.
      if (length == 2 && code < 0x80) {
        return false;
      }
      if (length == 3 && code < 0x800) {
        return false;
      }
      if (length == 4 && code < 0x10000) {
        return false;
      }
      if (code > 0x10FFFF) {
        return false;
      }
      if (code >= 0xD800 && code <= 0xDFFF) {
        return false;
      }
      p += length;
    }
    return true;
  }

}  // namespace clipboard
