/**
 * @file src/platform/windows/clipboard_host.cpp
 * @brief The host's half of a clipboard the satellite owns.
 */
#ifdef _WIN32

  // standard includes
  #include <chrono>
  #include <cstdint>
  #include <filesystem>
  #include <vector>
  #include <functional>
  #include <mutex>
  #include <string>
  #include <unordered_map>
  #include <utility>

  // lib includes
  #include <nlohmann/json.hpp>

  // local includes
  #include "src/clipboard.h"
  #include "src/crate.h"
  #include "src/logging.h"
  #include "src/platform/windows/caracal_ui_ipc.h"
  #include "src/platform/windows/clipboard_host.h"

using namespace std::literals;

namespace platf::clipboard_host {

  namespace {

    std::mutex g_lock;
    std::uint64_t g_next_write = 0;

    /**
     * @brief How long one fetch will wait for bytes before answering.
     *
     * Short on purpose: see `handle_from_satellite`. Long enough that a stream
     * keeping up with the network asks a handful of times a second rather than
     * hundreds, short enough that the settings bridge is never visibly stalled.
     */
    constexpr auto FETCH_SLICE = std::chrono::milliseconds {200};

    /**
     * @brief Writes the host has asked for and not yet heard back about.
     *
     * A write is a round trip: the broker holds an upload's HTTP response open
     * until Windows has actually taken the text, and Windows is in another
     * process now. The id is what pairs the answer with the caller waiting on
     * it.
     */
    std::unordered_map<std::uint64_t, std::function<void(bool)>> g_pending;

    /// Completes one pending write and forgets it. Safe to call for an id that
    /// is not there: a satellite that restarted mid-write answers nothing, and
    /// the timeout below is what covers that.
    void complete_write(std::uint64_t id, bool ok) {
      std::function<void(bool)> done;
      {
        std::lock_guard guard {g_lock};
        const auto found = g_pending.find(id);
        if (found == g_pending.end()) {
          return;
        }
        done = std::move(found->second);
        g_pending.erase(found);
      }
      if (done) {
        done(ok);
      }
    }

    /// Fails everything still waiting. Used when the satellite goes away, so a
    /// paste is told the truth rather than waiting on a process that has gone.
    void fail_all_pending() {
      std::unordered_map<std::uint64_t, std::function<void(bool)>> taken;
      {
        std::lock_guard guard {g_lock};
        taken.swap(g_pending);
      }
      for (auto &[id, done] : taken) {
        (void) id;
        if (done) {
          done(false);
        }
      }
    }

    /// Sends one write and records who is waiting for the answer.
    void ask_satellite_to_write(const char *kind, const std::string &payload,
                                std::function<void(bool)> done) {
      std::uint64_t id = 0;
      {
        std::lock_guard guard {g_lock};
        id = ++g_next_write;
        g_pending.emplace(id, std::move(done));
      }
      nlohmann::json message {
        {"event", "clipboard_write"},
        {"id", id},
        {"kind", kind},
        {"payload", payload}
      };
      if (!caracal_ui_ipc::send_to_satellite(message.dump())) {
        // No settings window attached. That is an ordinary state on a headless
        // host, and the honest answer to a paste is that it did not land.
        BOOST_LOG(warning) << "Clipboard write had nowhere to go: no settings window is attached"sv;
        complete_write(id, false);
      }
    }

  }  // namespace

  void install() {
    ::clipboard::set_platform_handlers(
      [](std::string utf8, std::function<void(bool)> done) {
        ask_satellite_to_write("text", utf8, std::move(done));
      },
      [](bool begin) {
        nlohmann::json message {{"event", "clipboard_observe"}, {"on", begin}};
        if (!caracal_ui_ipc::send_to_satellite(message.dump())) {
          BOOST_LOG(info) << "No settings window is attached; the clipboard is not being observed"sv;
        }
        if (!begin) {
          fail_all_pending();
        }
      },
      [](std::string transfer_id, std::string name, std::uint64_t size, std::function<void(bool)> done) {
        // The satellite needs the shape of what it is publishing: names and
        // sizes go in the descriptor Explorer reads, and each transfer id is
        // what that entry's stream asks for bytes with. Sent as one JSON string
        // because the write message has a single payload field.
        //
        // The id, the name and the size arrive in the client's upload request,
        // so they are checked against what Crate actually holds before they go
        // on the clipboard. A name taken as sent would reach Explorer's
        // descriptor unsanitised, `..\` and drive letters included; Crate's own
        // copy has been through `sanitise_name`. An id Crate never issued would
        // publish a file that fails the moment somebody pastes it.
        //
        // A set is a folder. Its entries go along, in the order they were
        // declared, because a `FILEGROUPDESCRIPTORW` is an ordered list and
        // `lindex` indexes into it.
        std::vector<crate::entry_t> entries;
        if (crate::is_set(transfer_id)) {
          if (!crate::find_set(transfer_id, entries) || entries.empty()) {
            BOOST_LOG(warning) << "Clipboard: a promise named set "sv << transfer_id
                               << ", which Crate does not hold; refused"sv;
            done(false);
            return;
          }
        } else {
          crate::transfer_t held;
          if (!crate::find(transfer_id, held) || held.direction != crate::direction_e::to_host) {
            BOOST_LOG(warning) << "Clipboard: a promise named transfer "sv << transfer_id
                               << ", which Crate does not hold; refused"sv;
            done(false);
            return;
          }
          name = held.name;
          size = held.size;
        }

        nlohmann::json promise {
          {"transfer", transfer_id},
          {"name", name},
          {"size", size}
        };

        if (!entries.empty()) {
          nlohmann::json listed = nlohmann::json::array();
          std::uint64_t total = 0;
          for (const auto &entry : entries) {
            nlohmann::json one {{"path", entry.path}};
            if (entry.directory) {
              one["directory"] = true;
            } else {
              one["transfer"] = entry.transfer_id;
              one["size"] = entry.size;
              total += entry.size;
            }
            listed.push_back(std::move(one));
          }
          promise["entries"] = std::move(listed);
          // The set's size is the sum, for the progress dialog rather than for
          // any single descriptor.
          promise["size"] = total;
        }
        ask_satellite_to_write("promise", promise.dump(), std::move(done));
      },
      [](std::vector<std::pair<std::string, std::string>> uti_and_path, std::function<void(bool)> done) {
        // Paths rather than bytes: a pipe frame is capped at 2 MiB and an image
        // is not. The satellite runs as the person, who can read the host's
        // store; it reads each file and sets every format it can in one write.
        nlohmann::json listed = nlohmann::json::array();
        for (auto &[uti, path] : uti_and_path) {
          listed.push_back({{"uti", uti}, {"path", path}});
        }
        nlohmann::json payload {{"representations", std::move(listed)}};
        ask_satellite_to_write("rich", payload.dump(), std::move(done));
      }
    );
  }

  void satellite_attached() {
    // A stream that began before this window attached, or while an earlier one
    // was down, asked nobody to watch the clipboard: the request went to a pipe
    // with no one on it and was never repeated. The window restarting mid-stream
    // (it is supervised, so a crash is followed by a respawn) left clipboard
    // sync dead for the rest of that stream.
    //
    // The answer is sent either way. A window that outlived a host restart is
    // still watching the clipboard for a stream that no longer exists, and this
    // is what tells it to stop.
    const auto tell = [](bool on) {
      const nlohmann::json message {{"event", "clipboard_observe"}, {"on", on}};
      caracal_ui_ipc::send_to_satellite(message.dump());
    };
    const bool active = ::clipboard::session_active();
    tell(active);
    // A stream starting or ending between the check and the send has sent the
    // satellite its own message already, and the answer above may have
    // overtaken it and turned it around. The state now is the one that stands.
    if (const bool now = ::clipboard::session_active(); now != active) {
      tell(now);
    }
  }

  void satellite_detached() {
    // Whatever the satellite was still holding open is not coming back: its
    // answer would have crossed the pipe that just closed. Failing the writes
    // now lets each upload's HTTP response say so, instead of the client
    // waiting on a process that has gone until its own timeout runs out.
    fail_all_pending();
  }

  std::string handle_from_satellite(const std::string &json_utf8) {
    nlohmann::json message;
    try {
      message = nlohmann::json::parse(json_utf8);
    } catch (const std::exception &) {
      return {};
    }
    if (!message.is_object()) {
      return {};
    }
    const auto kind = message.value("kind", std::string {});

    if (kind == "write_result") {
      complete_write(message.value("id", 0ull), message.value("ok", false));
      return {};
    }

    if (kind == "text") {
      ::clipboard::publish_host_text(message.value("text", std::string {}));
      return {};
    }

    // A copy with more than text in it: an image, styled text, a web page.
    // Each representation arrives as a file the satellite wrote, because a
    // pipe frame cannot carry an image; the store takes its own copy, and the
    // satellite deletes its files once this returns.
    if (kind == "rich") {
      std::vector<::clipboard::representation_t> taken;
      const auto listed = message.find("representations");
      if (listed != message.end() && listed->is_array()) {
        for (const auto &one : *listed) {
          if (!one.is_object()) {
            continue;
          }
          const auto uti = one.value("uti", std::string {});
          const auto path = one.value("path", std::string {});
          if (!::clipboard::is_valid_uti(uti) || path.empty()) {
            continue;
          }
          ::clipboard::representation_t representation;
          if (::clipboard::adopt_blob(uti, path, representation)) {
            taken.push_back(std::move(representation));
          }
        }
      }
      if (taken.empty()) {
        BOOST_LOG(info) << "Clipboard: a rich copy arrived with nothing the store could take"sv;
        return {};
      }
      ::clipboard::publish_host_rich(std::move(taken));
      return {};
    }

    // The satellite's stream asking how far it may read.
    //
    // Answered from here rather than in the satellite because Crate belongs to
    // the stream, and the satellite has no business knowing a transfer exists
    // until Explorer reads one. The first of these is also what turns a paste
    // into a request the Mac can see: `request_pull` is what its long poll on
    // `GET /crate/pull` is waiting for.
    //
    // The wait is deliberately short. Each request from the satellite runs on
    // a thread of its own, but a call that waited out a whole transfer would
    // hold that thread and the satellite's stream for as long as the paste
    // took; the satellite asks again instead, and a range landing wakes this
    // immediately.
    if (kind == "crate_fetch") {
      const auto id = message.value("transfer", std::string {});
      const auto need = message.value("need", 0ull);
      if (id.empty()) {
        return nlohmann::json {{"ok", false}}.dump();
      }

      crate::transfer_t transfer;
      if (!crate::find(id, transfer)) {
        // Gone: the session ended, or the transfer failed its hash at commit
        // and was discarded. Either way the read must fail rather than wait.
        return nlohmann::json {{"ok", false}}.dump();
      }

      crate::request_pull(id);
      if (need > 0) {
        crate::await_bytes(id, need, FETCH_SLICE);
      }
      // Re-read after the wait: `transfer` was copied before it, and the commit
      // that makes this true is exactly what the wait may have been waiting for.
      crate::transfer_t settled;
      const bool still_there = crate::find(id, settled);
      if (!still_there) {
        // Discarded while we waited — a failed hash deletes the file and forgets
        // the transfer. Saying so is what stops the stream serving the rest.
        return nlohmann::json {{"ok", false}}.dump();
      }
      return nlohmann::json {
        {"ok", true},
        {"path", settled.path},
        {"size", settled.size},
        {"available", crate::contiguous_bytes(id)},
        {"complete", settled.committed}
      }.dump();
    }

    if (kind == "file") {
      // An array, always, because selecting two things is ordinary. A single
      // regular file still takes the single-transfer path below, so that shape
      // is unchanged on the wire and in the client.
      std::vector<std::string> paths;
      const auto listed = message.find("paths");
      if (listed != message.end() && listed->is_array()) {
        for (const auto &one : *listed) {
          if (one.is_string() && !one.get<std::string>().empty()) {
            paths.push_back(one.get<std::string>());
          }
        }
      }
      if (paths.empty()) {
        return {};
      }
      // Files are Crate's, and Crate is an add-on to the clipboard. With it
      // off, a copied file has nothing to travel on; say so once, here, rather
      // than letting the offer fail with a reason that blames the file. Crate
      // opens a session with the stream only when it is switched on.
      if (!crate::session_active()) {
        BOOST_LOG(info) << "Clipboard: a file was copied, and Crate is off, so it stays on this PC"sv;
        return {};
      }
      const auto &path = paths.front();
      // Crate lives here, not in the satellite: it belongs to the stream, and
      // the item the client receives only names the transfer. The bytes are
      // fetched over Crate's own routes.
      //
      // A folder takes the set path, which is the same idea one level up: one
      // transfer per file, none for a directory, and the client builds the tree
      // from the manifest.
      // A set whenever it is not exactly one plain file: several items, or one
      // folder, or a mix. One file keeps its own shape because there is nothing
      // a manifest would add to it.
      std::error_code code;
      const bool one_plain_file =
        paths.size() == 1 && std::filesystem::is_regular_file(std::filesystem::path {path}, code) && !code;
      if (!one_plain_file) {
        std::vector<crate::entry_t> entries;
        std::string refusal;
        std::size_t skipped = 0;
        auto set_id = crate::offer_set_to_client(paths, entries, &refusal, &skipped);
        if (set_id.empty()) {
          BOOST_LOG(info) << "Crate would not offer the copied selection: "sv
                          << (refusal.empty()
                                ? std::string {"unreadable, too large, or too many entries"}
                                : refusal);
          // Said out loud to the person who pressed Ctrl-C. Without this the
          // whole event is a line in a log file on the machine they are not
          // looking at, and a refused copy is indistinguishable from a working
          // one until they try to paste.
          if (!refusal.empty()) {
            ::clipboard::publish_host_refusal(std::move(refusal));
          }
          return {};
        }
        std::uint64_t total = 0;
        for (const auto &entry : entries) {
          total += entry.size;
        }
        // Named for the person: one folder by its own name, a mixed selection by
        // how much of it there is.
        auto label = paths.size() == 1
                       ? std::filesystem::path {path}.filename().string()
                       : std::to_string(paths.size()) + " items";
        if (skipped > 0) {
          BOOST_LOG(warning) << "Crate left "sv << skipped
                             << " entr(ies) behind; the client is told the copy is short"sv;
        }
        ::clipboard::publish_host_folder(std::move(set_id), std::move(label),
                                         total, std::move(entries),
                                         static_cast<std::uint64_t>(skipped));
        return {};
      }

      auto id = crate::offer_to_client(path);
      if (id.empty()) {
        BOOST_LOG(info) << "Crate would not offer the copied item; it is "
                           "unreadable or too large"sv;
        return {};
      }
      crate::transfer_t transfer;
      if (!crate::find(id, transfer)) {
        BOOST_LOG(warning) << "Crate lost the offer it had just made"sv;
        return {};
      }
      ::clipboard::publish_host_file(std::move(id), transfer.name, transfer.size);
      return {};
    }

    return {};
  }

}  // namespace platf::clipboard_host

#endif
