/**
 * @file tests/unit/test_clipboard.cpp
 * @brief Tests the Universal Clipboard broker: authorization, sequence, echo
 *        suppression, races, encoding, long-poll lifetime, and rich copies.
 *
 * The Win32 half is replaced by the two handlers the broker takes, so every
 * rule below is checked without a clipboard, a window, or a stream.
 */

#include "src/clipboard.h"
#ifdef _WIN32
  #include "src/platform/windows/clipboard_formats.h"

  // clang-format off
  #include <winsock2.h>
  #include <windows.h>
  // clang-format on
#endif

#include <algorithm>
#include <cstring>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

  /**
   * @brief Stands in for the Windows clipboard window's thread.
   *
   * `applies` records every write. `deferred` holds an apply open so a test can
   * check what happens while an upload is still in flight, which is the state a
   * waiting paste depends on.
   */
  class fake_clipboard_t {
  public:
    void install(bool defer = false, bool succeed = true) {
      _defer = defer;
      _succeed = succeed;
      clipboard::set_platform_handlers(
        [this](std::string text, std::function<void(bool)> done) {
          std::lock_guard lock {_mutex};
          _applies.push_back(text);
          if (_defer) {
            _pending.push_back(std::move(done));
            return;
          }
          const bool ok = _succeed;
          // Called inline, standing in for a clipboard that took the text
          // immediately.
          done(ok);
        },
        [this](bool begin) {
          _observing.store(begin);
        }
      );
    }

    void resolve_pending(bool ok) {
      std::vector<std::function<void(bool)>> pending;
      {
        std::lock_guard lock {_mutex};
        pending.swap(_pending);
      }
      for (auto &done : pending) {
        done(ok);
      }
    }

    std::vector<std::string> applies() {
      std::lock_guard lock {_mutex};
      return _applies;
    }

    bool observing() const {
      return _observing.load();
    }

  private:
    std::mutex _mutex;
    std::vector<std::string> _applies;
    std::vector<std::function<void(bool)>> _pending;
    std::atomic_bool _observing {false};
    bool _defer = false;
    bool _succeed = true;
  };

  /**
   * @brief Collects the answer a long poll eventually gets.
   *
   * Always held through a shared_ptr, and the delivery callback holds one too.
   * A registered waiter outlives the scope that created it: it is released when
   * the broker publishes, when the poll window closes, or when the session
   * ends, and the last of those can happen after the test body has returned.
   * The real routes capture the HTTP response the same way for the same reason.
   */
  struct poll_sink_t {
    std::mutex mutex;
    std::vector<clipboard::poll_answer_t> answers;

    std::size_t count() {
      std::lock_guard lock {mutex};
      return answers.size();
    }

    clipboard::poll_answer_t at(std::size_t index) {
      std::lock_guard lock {mutex};
      return answers.at(index);
    }
  };

  using sink_ptr = std::shared_ptr<poll_sink_t>;

  sink_ptr make_sink() {
    return std::make_shared<poll_sink_t>();
  }

  std::function<void(clipboard::poll_answer_t)> deliver_to(sink_ptr sink) {
    return [sink](clipboard::poll_answer_t answer) {
      std::lock_guard lock {sink->mutex};
      sink->answers.push_back(std::move(answer));
    };
  }

  clipboard::upload_answer_t upload_and_wait(const std::string &text) {
    clipboard::upload_answer_t captured;
    std::atomic_bool done {false};
    clipboard::upload_text(text, [&](clipboard::upload_answer_t answer) {
      captured = std::move(answer);
      done.store(true);
    });
    for (int i = 0; i < 200 && !done.load(); ++i) {
      std::this_thread::sleep_for(1ms);
    }
    EXPECT_TRUE(done.load());
    return captured;
  }

  class ClipboardTest: public ::testing::Test {
  protected:
    void TearDown() override {
      clipboard::stop_session();
      clipboard::set_platform_handlers(nullptr, nullptr);
    }

    fake_clipboard_t windows;
  };

}  // namespace

// MARK: - Authorization and lifetime

TEST_F(ClipboardTest, StartingAndStoppingFromTwoThreadsNeverStrandsTheReaper) {
  windows.install();
  // stop_session lets go of its lock before it joins the reaper. A start that
  // slipped into that gap move-assigned a new thread over a joinable one, which
  // is std::terminate, so this is checked by the process surviving.
  std::atomic_bool go {false};
  std::thread starter {[&go] {
    while (!go.load()) {
      std::this_thread::yield();
    }
    for (int i = 0; i < 200; ++i) {
      clipboard::start_session("owner-pem");
    }
  }};
  std::thread stopper {[&go] {
    while (!go.load()) {
      std::this_thread::yield();
    }
    for (int i = 0; i < 200; ++i) {
      clipboard::stop_session();
    }
  }};
  go.store(true);
  starter.join();
  stopper.join();

  clipboard::stop_session();
  EXPECT_FALSE(clipboard::session_active());
  // And the broker still works afterwards.
  clipboard::start_session("owner-pem");
  EXPECT_TRUE(clipboard::owns_session("owner-pem"));
}

TEST_F(ClipboardTest, OnlyTheStreamOwnerIsAdmitted) {
  windows.install();
  EXPECT_FALSE(clipboard::session_active());
  // Outside a stream, nobody owns the clipboard, the owner included.
  EXPECT_FALSE(clipboard::owns_session("owner-pem"));

  clipboard::start_session("owner-pem");
  EXPECT_TRUE(clipboard::session_active());
  EXPECT_TRUE(clipboard::owns_session("owner-pem"));
  // A second paired client is refused even though the host trusts it.
  EXPECT_FALSE(clipboard::owns_session("other-paired-pem"));
  // An empty certificate is what an unpaired connection produces.
  EXPECT_FALSE(clipboard::owns_session(""));

  clipboard::stop_session();
  EXPECT_FALSE(clipboard::session_active());
  EXPECT_FALSE(clipboard::owns_session("owner-pem"));
}

TEST_F(ClipboardTest, ObservationFollowsTheSession) {
  windows.install();
  EXPECT_FALSE(windows.observing());
  clipboard::start_session("owner-pem");
  EXPECT_TRUE(windows.observing());
  clipboard::stop_session();
  EXPECT_FALSE(windows.observing());
}

TEST_F(ClipboardTest, StreamEndReleasesWaitingPolls) {
  windows.install();
  clipboard::start_session("owner-pem");

  auto sink = make_sink();
  clipboard::wait_for_item(0, 30s, deliver_to(sink));
  EXPECT_EQ(sink->count(), 0u);

  clipboard::stop_session();
  ASSERT_EQ(sink->count(), 1u);
  EXPECT_EQ(sink->at(0).result, clipboard::poll_result_e::ended);
}

TEST_F(ClipboardTest, ARestartCannotDeliverAnEarlierSessionsWork) {
  windows.install();
  clipboard::start_session("owner-pem");
  clipboard::publish_host_text("first session");
  clipboard::stop_session();

  // A reconnect starts from an empty broker at sequence zero. The client's
  // cursor starts at zero too, so nothing from before is delivered.
  clipboard::start_session("owner-pem");
  auto sink = make_sink();
  clipboard::wait_for_item(0, 30s, deliver_to(sink));
  EXPECT_EQ(sink->count(), 0u);
  clipboard::stop_session();
  ASSERT_EQ(sink->count(), 1u);
  EXPECT_EQ(sink->at(0).result, clipboard::poll_result_e::ended);
}

TEST_F(ClipboardTest, PublishingOutsideASessionDoesNothing) {
  windows.install();
  clipboard::publish_host_text("nobody asked");
  auto sink = make_sink();
  clipboard::wait_for_item(0, 30s, deliver_to(sink));
  ASSERT_EQ(sink->count(), 1u);
  EXPECT_EQ(sink->at(0).result, clipboard::poll_result_e::ended);
}

// MARK: - Host to client

TEST_F(ClipboardTest, HostCopyReachesAWaitingPoll) {
  windows.install();
  clipboard::start_session("owner-pem");

  auto sink = make_sink();
  clipboard::wait_for_item(0, 30s, deliver_to(sink));
  clipboard::publish_host_text("from windows");

  ASSERT_EQ(sink->count(), 1u);
  const auto answer = sink->at(0);
  EXPECT_EQ(answer.result, clipboard::poll_result_e::item);
  EXPECT_EQ(answer.item.origin, clipboard::origin_e::host);
  EXPECT_EQ(answer.item.sequence, 1u);
  EXPECT_EQ(answer.item.text, "from windows");
}

TEST_F(ClipboardTest, APollAnsweredImmediatelyWhenSomethingIsAlreadyNewer) {
  windows.install();
  clipboard::start_session("owner-pem");
  clipboard::publish_host_text("already here");

  auto sink = make_sink();
  clipboard::wait_for_item(0, 30s, deliver_to(sink));
  ASSERT_EQ(sink->count(), 1u);
  EXPECT_EQ(sink->at(0).item.text, "already here");

  // Asking again from the same cursor waits rather than repeating the item.
  auto second = make_sink();
  clipboard::wait_for_item(1, 30s, deliver_to(second));
  EXPECT_EQ(second->count(), 0u);
}

TEST_F(ClipboardTest, IdenticalTextCopiedTwiceIsTwoItems) {
  windows.install();
  clipboard::start_session("owner-pem");

  clipboard::publish_host_text("same words");
  clipboard::publish_host_text("same words");

  auto sink = make_sink();
  clipboard::wait_for_item(1, 30s, deliver_to(sink));
  ASSERT_EQ(sink->count(), 1u);
  EXPECT_EQ(sink->at(0).item.sequence, 2u);
  EXPECT_EQ(sink->at(0).item.text, "same words");
}

TEST_F(ClipboardTest, APollTimesOutCloseToItsOwnDeadline) {
  windows.install();
  clipboard::start_session("owner-pem");

  // Registered after the reaper has already gone to sleep, which is the case
  // that catches a wait_until whose predicate swallows the wakeup: the reaper
  // has to come back, see the earlier deadline, and re-arm for it rather than
  // sleeping out its old one.
  std::this_thread::sleep_for(30ms);

  auto sink = make_sink();
  const auto started = std::chrono::steady_clock::now();
  clipboard::wait_for_item(0, 50ms, deliver_to(sink));
  for (int i = 0; i < 200 && sink->count() == 0; ++i) {
    std::this_thread::sleep_for(2ms);
  }
  const auto elapsed = std::chrono::steady_clock::now() - started;

  ASSERT_EQ(sink->count(), 1u);
  EXPECT_EQ(sink->at(0).result, clipboard::poll_result_e::idle);
  EXPECT_EQ(sink->at(0).sequence, 0u);
  // Generous for a loaded CI box, and still far below the one-second ceiling a
  // swallowed wakeup would produce.
  EXPECT_LT(elapsed, 400ms);
}

// MARK: - Client to host

TEST_F(ClipboardTest, ClientUploadIsAppliedAndPublished) {
  windows.install();
  clipboard::start_session("owner-pem");

  const auto answer = upload_and_wait("from the mac");
  EXPECT_TRUE(answer.accepted);
  EXPECT_TRUE(answer.applied);
  EXPECT_EQ(answer.sequence, 1u);
  ASSERT_EQ(windows.applies().size(), 1u);
  EXPECT_EQ(windows.applies().at(0), "from the mac");
}

TEST_F(ClipboardTest, ClientsOwnUploadComesBackAsACursorNotAnEcho) {
  windows.install();
  clipboard::start_session("owner-pem");

  auto sink = make_sink();
  clipboard::wait_for_item(0, 30s, deliver_to(sink));
  upload_and_wait("from the mac");

  ASSERT_EQ(sink->count(), 1u);
  EXPECT_EQ(sink->at(0).result, clipboard::poll_result_e::cursor);
  EXPECT_EQ(sink->at(0).sequence, 1u);
  // No text travels back. The client already has it.
  EXPECT_TRUE(sink->at(0).item.text.empty());
}

TEST_F(ClipboardTest, AnUploadWindowsRefusesSpendsNoSequence) {
  windows.install(false, false);
  clipboard::start_session("owner-pem");

  const auto answer = upload_and_wait("never landed");
  EXPECT_TRUE(answer.accepted);
  EXPECT_FALSE(answer.applied);
  EXPECT_EQ(answer.sequence, 0u);

  // Nothing was published, so a poll from the start still waits.
  auto sink = make_sink();
  clipboard::wait_for_item(0, 30s, deliver_to(sink));
  EXPECT_EQ(sink->count(), 0u);
}

TEST_F(ClipboardTest, UploadOutsideASessionIsRefused) {
  windows.install();
  const auto answer = upload_and_wait("no stream");
  EXPECT_FALSE(answer.accepted);
  EXPECT_TRUE(windows.applies().empty());
}

TEST_F(ClipboardTest, AnUploadStillInFlightWhenTheStreamEndsIsNotPublished) {
  windows.install(true);
  clipboard::start_session("owner-pem");

  clipboard::upload_answer_t captured;
  std::atomic_bool done {false};
  clipboard::upload_text("in flight", [&](clipboard::upload_answer_t answer) {
    captured = std::move(answer);
    done.store(true);
  });
  EXPECT_FALSE(done.load());

  clipboard::stop_session();
  windows.resolve_pending(true);

  EXPECT_TRUE(done.load());
  EXPECT_FALSE(captured.accepted);
}

// MARK: - The single HTTPS event thread

TEST_F(ClipboardTest, ALongPollDoesNotOccupyTheCallingThread) {
  windows.install();
  clipboard::start_session("owner-pem");

  auto sink = make_sink();
  const auto started = std::chrono::steady_clock::now();
  clipboard::wait_for_item(0, 30s, deliver_to(sink));
  const auto elapsed = std::chrono::steady_clock::now() - started;

  // The HTTPS server runs one event thread. Registering a 30-second poll has
  // to cost that thread microseconds; blocking it would stall /serverinfo,
  // pairing, and launch behind a clipboard nobody is using.
  EXPECT_LT(elapsed, 500ms);
  EXPECT_EQ(sink->count(), 0u);

  // Everything else still answers while that poll is outstanding, which is
  // what another request arriving on the same thread depends on.
  EXPECT_TRUE(clipboard::session_active());
  EXPECT_TRUE(clipboard::owns_session("owner-pem"));
  EXPECT_FALSE(clipboard::owns_session("other-paired-pem"));

  const auto upload = upload_and_wait("served while a poll is open");
  EXPECT_TRUE(upload.applied);
  // The open poll was satisfied by that upload rather than left hanging.
  EXPECT_EQ(sink->count(), 1u);
}

TEST_F(ClipboardTest, ManyOutstandingPollsAreAllReleasedByOnePublish) {
  windows.install();
  clipboard::start_session("owner-pem");

  std::vector<sink_ptr> sinks;
  for (int i = 0; i < 8; ++i) {
    sinks.push_back(make_sink());
    clipboard::wait_for_item(0, 30s, deliver_to(sinks.back()));
  }
  clipboard::publish_host_text("one copy");

  for (const auto &sink : sinks) {
    ASSERT_EQ(sink->count(), 1u);
    EXPECT_EQ(sink->at(0).item.text, "one copy");
  }
}

// MARK: - Races

TEST_F(ClipboardTest, TheLatestChangeWins) {
  windows.install();
  clipboard::start_session("owner-pem");

  clipboard::publish_host_text("windows first");
  const auto answer = upload_and_wait("mac second");
  EXPECT_EQ(answer.sequence, 2u);

  // A poll standing at the host item is told the newest thing is the client's
  // own, so it moves its cursor past it rather than pasting the older text.
  auto sink = make_sink();
  clipboard::wait_for_item(1, 30s, deliver_to(sink));
  ASSERT_EQ(sink->count(), 1u);
  EXPECT_EQ(sink->at(0).result, clipboard::poll_result_e::cursor);
  EXPECT_EQ(sink->at(0).sequence, 2u);
}

// MARK: - Encoding

TEST_F(ClipboardTest, ValidUtf8IsAccepted) {
  EXPECT_TRUE(clipboard::is_valid_utf8(""));
  EXPECT_TRUE(clipboard::is_valid_utf8("plain ascii"));
  EXPECT_TRUE(clipboard::is_valid_utf8("\xF0\x9F\x99\x82"));  // U+1F642, outside the BMP
  EXPECT_TRUE(clipboard::is_valid_utf8("e\xCC\x81"));  // e + combining acute, unnormalized
  EXPECT_TRUE(clipboard::is_valid_utf8("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"));  // CJK
  EXPECT_TRUE(clipboard::is_valid_utf8("\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D"));  // Hebrew, RTL
  EXPECT_TRUE(clipboard::is_valid_utf8("a\tb\nc\r\nd\re"));  // tabs and every line ending
}

TEST_F(ClipboardTest, MalformedUtf8IsRefusedRatherThanReplaced) {
  EXPECT_FALSE(clipboard::is_valid_utf8("\xFF"));  // never a lead byte
  EXPECT_FALSE(clipboard::is_valid_utf8("\x80"));  // continuation with no lead
  EXPECT_FALSE(clipboard::is_valid_utf8("\xC3"));  // truncated two-byte sequence
  EXPECT_FALSE(clipboard::is_valid_utf8("\xE2\x82"));  // truncated three-byte sequence
  EXPECT_FALSE(clipboard::is_valid_utf8("\xC0\xAF"));  // overlong '/'
  EXPECT_FALSE(clipboard::is_valid_utf8("\xE0\x80\xAF"));  // overlong, three bytes
  EXPECT_FALSE(clipboard::is_valid_utf8("\xED\xA0\x80"));  // U+D800, a surrogate half
  EXPECT_FALSE(clipboard::is_valid_utf8("\xF4\x90\x80\x80"));  // past U+10FFFF
  EXPECT_FALSE(clipboard::is_valid_utf8("\xF0\x82\x82\xAC"));  // overlong, four bytes
}

TEST_F(ClipboardTest, LineEndingsAndEmptyTextCrossExactly) {
  windows.install();
  clipboard::start_session("owner-pem");

  const std::string mixed = "cr\rlf\ncrlf\r\ntab\tend";
  upload_and_wait(mixed);
  ASSERT_EQ(windows.applies().size(), 1u);
  EXPECT_EQ(windows.applies().at(0), mixed);

  // An empty clipboard is a real state, not a missing one.
  clipboard::publish_host_text("");
  auto sink = make_sink();
  clipboard::wait_for_item(1, 30s, deliver_to(sink));
  ASSERT_EQ(sink->count(), 1u);
  EXPECT_EQ(sink->at(0).result, clipboard::poll_result_e::item);
  EXPECT_TRUE(sink->at(0).item.text.empty());
}

// MARK: - Rich copies

namespace {

  /// A blob store in a directory of its own, emptied before and after.
  class RichClipboardTest: public ClipboardTest {
  protected:
    void SetUp() override {
      _root = std::filesystem::temp_directory_path() / "caracal-clipboard-tests";
      std::filesystem::remove_all(_root);
      std::filesystem::create_directories(_root);
      clipboard::set_blob_root(clipboard::utf8_from_path(_root));
    }

    void TearDown() override {
      ClipboardTest::TearDown();
      std::filesystem::remove_all(_root);
    }

    static std::string read_all(const std::string &utf8_path) {
      std::ifstream file {clipboard::path_from_utf8(utf8_path), std::ios::binary};
      return std::string {std::istreambuf_iterator<char> {file}, std::istreambuf_iterator<char> {}};
    }

    std::filesystem::path _root;
  };

  /// One field of a CF_HTML header, as a number.
  long long header_field(const std::string &block, const std::string &name) {
    const auto at = block.find(name + ":");
    if (at == std::string::npos) {
      return -1;
    }
    return std::stoll(block.substr(at + name.size() + 1, 10));
  }

}  // namespace

TEST(ClipboardFormats, UniformTypeIdentifiersAreCheckedNotTrusted) {
  EXPECT_TRUE(clipboard::is_valid_uti("public.png"));
  EXPECT_TRUE(clipboard::is_valid_uti("public.utf8-plain-text"));
  EXPECT_TRUE(clipboard::is_valid_uti("com.apple.flat-rtfd"));
  EXPECT_FALSE(clipboard::is_valid_uti(""));
  EXPECT_FALSE(clipboard::is_valid_uti("../../etc/passwd"));
  EXPECT_FALSE(clipboard::is_valid_uti("public png"));
  EXPECT_FALSE(clipboard::is_valid_uti("public\\png"));
  EXPECT_FALSE(clipboard::is_valid_uti(std::string(129, 'a')));
  EXPECT_TRUE(clipboard::is_valid_uti(std::string(128, 'a')));
}

TEST(ClipboardFormats, HtmlGetsAHeaderWhoseOffsetsAreTrue) {
  const std::string html = "<html><head><meta charset=\"utf-8\"></head><body><b>bold</b> caf\xC3\xA9</body></html>";
  const auto block = clipboard::cf_html_from_html(html);
  ASSERT_EQ(block.rfind("Version:0.9\r\n", 0), 0u);

  const auto start_html = header_field(block, "StartHTML");
  const auto end_html = header_field(block, "EndHTML");
  const auto start_fragment = header_field(block, "StartFragment");
  const auto end_fragment = header_field(block, "EndFragment");
  // Applications trust these byte offsets and nothing else.
  EXPECT_EQ(block.substr(start_html, 6), "<html>");
  EXPECT_EQ(static_cast<std::size_t>(end_html), block.size());
  EXPECT_EQ(block.substr(start_fragment, end_fragment - start_fragment), "<b>bold</b> caf\xC3\xA9");
  EXPECT_EQ(block.substr(start_fragment - 20, 20), "<!--StartFragment-->");
  EXPECT_EQ(block.substr(end_fragment, 18), "<!--EndFragment-->");
}

TEST(ClipboardFormats, AFragmentWithNoDocumentIsWrappedInOne) {
  const auto block = clipboard::cf_html_from_html("<i>just this</i>");
  const auto start_fragment = header_field(block, "StartFragment");
  const auto end_fragment = header_field(block, "EndFragment");
  EXPECT_EQ(block.substr(start_fragment, end_fragment - start_fragment), "<i>just this</i>");
  EXPECT_NE(block.find("<html><body>"), std::string::npos);
}

TEST(ClipboardFormats, HtmlSurvivesTheRoundTrip) {
  const std::string html = "<html><body><p>one</p><p>two</p></body></html>";
  auto block = clipboard::cf_html_from_html(html);
  // Windows hands the block back rounded up and null-terminated.
  block.append(3, '\0');
  std::string back;
  ASSERT_TRUE(clipboard::html_from_cf_html(block, back));
  EXPECT_NE(back.find("<p>one</p><p>two</p>"), std::string::npos);
  EXPECT_EQ(back.rfind("<html>", 0), 0u);
}

TEST(ClipboardFormats, AHeaderWithoutADocumentFallsBackToTheFragment) {
  // StartHTML of -1 is allowed by the format and written by some browsers.
  const std::string markup = "<!--StartFragment--><b>x</b><!--EndFragment-->";
  const std::string head = "Version:1.0\r\nStartHTML:-1\r\nEndHTML:-1\r\nStartFragment:0000000000\r\nEndFragment:0000000000\r\n";
  std::string block = head + markup;
  const auto fragment = head.size() + 20;
  char numbers[64];
  std::snprintf(numbers, sizeof(numbers), "StartFragment:%010zu\r\nEndFragment:%010zu\r\n", fragment, fragment + 8);
  block.replace(block.find("StartFragment:"), std::string {numbers}.size(), numbers);
  std::string back;
  ASSERT_TRUE(clipboard::html_from_cf_html(block, back));
  EXPECT_EQ(back, "<b>x</b>");
}

TEST(ClipboardFormats, OffsetsPastTheEndAreRefused) {
  const std::string block = "Version:0.9\r\nStartHTML:0000000010\r\nEndHTML:0000099999\r\n"
                            "StartFragment:0000000010\r\nEndFragment:0000099999\r\n<b>x</b>";
  std::string back;
  EXPECT_FALSE(clipboard::html_from_cf_html(block, back));
  EXPECT_FALSE(clipboard::html_from_cf_html("no header at all", back));
}

TEST_F(RichClipboardTest, TheStoreTakesBlobsOnlyDuringASession) {
  windows.install();
  std::string id;
  EXPECT_FALSE(clipboard::store_blob("public.png", "bytes", id));

  clipboard::start_session("owner-pem");
  ASSERT_TRUE(clipboard::store_blob("public.png", "png bytes", id));
  std::string path;
  std::uint64_t size = 0;
  ASSERT_TRUE(clipboard::blob_file(id, path, size));
  EXPECT_EQ(size, 9u);
  EXPECT_EQ(read_all(path), "png bytes");

  // Everything goes with the stream, from memory and from the disk.
  clipboard::stop_session();
  EXPECT_FALSE(clipboard::blob_file(id, path, size));
  EXPECT_FALSE(std::filesystem::exists(clipboard::path_from_utf8(path)));
}

TEST_F(RichClipboardTest, TheStoreRefusesWhatItShouldNotHold) {
  windows.install();
  clipboard::start_session("owner-pem");
  std::string id;
  EXPECT_FALSE(clipboard::store_blob("../escape", "bytes", id));
  const std::string huge(clipboard::MAX_RICH_BYTES + 1, 'x');
  EXPECT_FALSE(clipboard::store_blob("public.png", huge, id));
}

TEST_F(RichClipboardTest, TheOldestBlobsGoFirst) {
  windows.install();
  clipboard::start_session("owner-pem");
  std::vector<std::string> ids;
  for (int i = 0; i < 65; i++) {
    std::string id;
    ASSERT_TRUE(clipboard::store_blob("public.png", "b" + std::to_string(i), id));
    ids.push_back(id);
  }
  std::string path;
  std::uint64_t size = 0;
  EXPECT_FALSE(clipboard::blob_file(ids.front(), path, size));
  EXPECT_TRUE(clipboard::blob_file(ids.back(), path, size));
}

TEST_F(RichClipboardTest, AdoptingTakesACopyTheSourceCanOutlive) {
  windows.install();
  clipboard::start_session("owner-pem");
  const auto source = _root / "from-the-desktop";
  {
    std::ofstream file {source, std::ios::binary};
    file << "rtf";
  }
  clipboard::representation_t taken;
  ASSERT_TRUE(clipboard::adopt_blob("public.rtf", clipboard::utf8_from_path(source), taken));
  std::filesystem::remove(source);
  EXPECT_EQ(taken.uti, "public.rtf");
  EXPECT_EQ(taken.size, 3u);
  std::string path;
  std::uint64_t size = 0;
  ASSERT_TRUE(clipboard::blob_file(taken.blob, path, size));
  EXPECT_EQ(read_all(path), "rtf");
}

TEST_F(RichClipboardTest, AHostRichCopyReachesAWaitingPoll) {
  windows.install();
  clipboard::start_session("owner-pem");
  std::string png;
  std::string text;
  ASSERT_TRUE(clipboard::store_blob("public.png", "image", png));
  ASSERT_TRUE(clipboard::store_blob("public.utf8-plain-text", "words", text));

  auto sink = make_sink();
  clipboard::wait_for_item(0, 30s, deliver_to(sink));
  clipboard::publish_host_rich({{"public.png", png, 5}, {"public.utf8-plain-text", text, 5}});

  ASSERT_EQ(sink->count(), 1u);
  const auto answer = sink->at(0);
  EXPECT_EQ(answer.result, clipboard::poll_result_e::item);
  EXPECT_EQ(answer.item.kind, clipboard::KIND_RICH);
  ASSERT_EQ(answer.item.representations.size(), 2u);
  EXPECT_EQ(answer.item.representations[0].uti, "public.png");
  EXPECT_EQ(answer.item.representations[0].blob, png);
  EXPECT_EQ(answer.item.size, 10u);
}

TEST_F(RichClipboardTest, AClientRichCopyIsHandedToWindowsByPath) {
  std::vector<std::pair<std::string, std::string>> handed;
  clipboard::set_platform_handlers(
    [](std::string, std::function<void(bool)> done) {
      done(true);
    },
    [](bool) {},
    nullptr,
    [&handed](std::vector<std::pair<std::string, std::string>> uti_and_path, std::function<void(bool)> done) {
      handed = std::move(uti_and_path);
      done(true);
    });
  clipboard::start_session("owner-pem");
  std::string rtf;
  ASSERT_TRUE(clipboard::store_blob("public.rtf", "{\\rtf1 x}", rtf));

  clipboard::upload_answer_t captured;
  std::atomic_bool done {false};
  clipboard::upload_rich({{"public.rtf", rtf, 8}, {"public.png", "b-does-not-exist", 1}},
                         [&](clipboard::upload_answer_t answer) {
                           captured = std::move(answer);
                           done.store(true);
                         });
  ASSERT_TRUE(done.load());
  EXPECT_TRUE(captured.accepted);
  EXPECT_TRUE(captured.applied);
  EXPECT_EQ(captured.sequence, 1u);
  // A blob the store never had is left out, not passed on.
  ASSERT_EQ(handed.size(), 1u);
  EXPECT_EQ(handed[0].first, "public.rtf");
  EXPECT_EQ(read_all(handed[0].second), "{\\rtf1 x}");
}

TEST_F(RichClipboardTest, ARichCopyWindowsRefusedSpendsNoSequence) {
  clipboard::set_platform_handlers(
    [](std::string, std::function<void(bool)> done) {
      done(true);
    },
    [](bool) {},
    nullptr,
    [](std::vector<std::pair<std::string, std::string>>, std::function<void(bool)> done) {
      done(false);
    });
  clipboard::start_session("owner-pem");
  std::string png;
  ASSERT_TRUE(clipboard::store_blob("public.png", "image", png));
  clipboard::upload_answer_t captured;
  clipboard::upload_rich({{"public.png", png, 5}}, [&](clipboard::upload_answer_t answer) {
    captured = std::move(answer);
  });
  EXPECT_TRUE(captured.accepted);
  EXPECT_FALSE(captured.applied);
  // The next copy is still sequence one.
  clipboard::publish_host_text("after");
  auto sink = make_sink();
  clipboard::wait_for_item(0, 30s, deliver_to(sink));
  ASSERT_EQ(sink->count(), 1u);
  EXPECT_EQ(sink->at(0).sequence, 1u);
}

#ifdef _WIN32
// MARK: - Windows clipboard formats

namespace {

  /// A 2x1 PNG: one opaque red pixel, one fully transparent one.
  const std::string TWO_PIXELS {
    "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52\x00\x00\x00\x02\x00\x00\x00\x01"
    "\x08\x06\x00\x00\x00\xf4\x22\x7f\x8a\x00\x00\x00\x0f\x49\x44\x41\x54\x78\x9c\x63\xf8\xcf\xc0\x00"
    "\x44\x0c\x0c\x00\x0c\xfc\x01\xff\x5c\xfd\x14\x95\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82",
    72
  };

}  // namespace

TEST(ClipboardFormats, APictureBecomesABitmapAndBackAgain) {
  std::string dib;
  ASSERT_TRUE(platf::clipboard_formats::dib_from_image(TWO_PIXELS, dib));
  BITMAPINFOHEADER header {};
  ASSERT_GE(dib.size(), sizeof(header) + 8);
  std::memcpy(&header, dib.data(), sizeof(header));
  EXPECT_EQ(header.biWidth, 2);
  EXPECT_EQ(header.biHeight, 1);
  EXPECT_EQ(header.biBitCount, 32);
  // Red stays red; transparent becomes white, because a bitmap's fourth byte
  // means different things to different readers.
  const auto *pixels = reinterpret_cast<const unsigned char *>(dib.data() + sizeof(header));
  EXPECT_EQ(pixels[0], 0);
  EXPECT_EQ(pixels[1], 0);
  EXPECT_EQ(pixels[2], 255);
  EXPECT_EQ(pixels[4], 255);
  EXPECT_EQ(pixels[5], 255);
  EXPECT_EQ(pixels[6], 255);

  std::string png;
  ASSERT_TRUE(platf::clipboard_formats::png_from_dib(dib, png));
  EXPECT_EQ(png.rfind("\x89PNG", 0), 0u);
  std::string again;
  ASSERT_TRUE(platf::clipboard_formats::dib_from_image(png, again));
  EXPECT_EQ(again, dib);
}

TEST(ClipboardFormats, WordsLocalPicturesTravelInsideItsHtml) {
  const auto folder = std::filesystem::temp_directory_path() / "caracal-clipboard-formats";
  std::filesystem::create_directories(folder);
  const auto picture = folder / "clip image 1.png";
  {
    std::ofstream file {picture, std::ios::binary};
    file << TWO_PIXELS;
  }
  // As Word writes it: forward slashes, and a space percent-encoded.
  auto url = "file:///" + clipboard::utf8_from_path(picture);
  std::replace(url.begin(), url.end(), '\\', '/');
  for (std::size_t at = url.find(' '); at != std::string::npos; at = url.find(' ')) {
    url.replace(at, 1, "%20");
  }
  std::string html = "<p>Words <img width=2 src=\"" + url + "\"> and <img data-src=\"" + url +
                     "\"> and <img src='https://example.com/a.png'></p>";

  EXPECT_EQ(platf::clipboard_formats::inline_local_images(html, 1 << 20), 1u);
  EXPECT_NE(html.find("src=\"data:image/png;base64,"), std::string::npos);
  // The lazy-loading attribute and the web address are not this code's to touch.
  EXPECT_NE(html.find("data-src=\"file:///"), std::string::npos);
  EXPECT_NE(html.find("src='https://example.com/a.png'"), std::string::npos);

  // Nothing is inlined past the budget.
  std::string tight = "<img src=\"" + url + "\">";
  EXPECT_EQ(platf::clipboard_formats::inline_local_images(tight, 10), 0u);
  std::filesystem::remove_all(folder);
}

TEST(ClipboardFormats, OnlyLocalAddressesAreFollowedIntoCopiedHtml) {
  const auto folder = std::filesystem::temp_directory_path() / "caracal-clipboard-formats-local";
  std::filesystem::create_directories(folder);
  const auto picture = folder / "local.png";
  {
    std::ofstream file {picture, std::ios::binary};
    file << TWO_PIXELS;
  }
  auto path = clipboard::utf8_from_path(picture);
  std::replace(path.begin(), path.end(), '\\', '/');

  // `localhost` names this machine, so it is a local file like any other.
  std::string local = "<img src=\"file://localhost/" + path + "\">";
  EXPECT_EQ(platf::clipboard_formats::inline_local_images(local, 1 << 20), 1u);
  EXPECT_NE(local.find("data:image/png;base64,"), std::string::npos);

  // Any other host is a network share. Following it makes this process connect
  // to a server the copied page chose, and Windows offers the signed-in user's
  // credentials to it.
  std::string remote = "<img src=\"file://example.invalid/" + path + "\">";
  EXPECT_EQ(platf::clipboard_formats::inline_local_images(remote, 1 << 20), 0u);
  EXPECT_NE(remote.find("file://example.invalid/"), std::string::npos);

  // A UNC path reached by percent-encoding the separators, which only exists
  // after decoding.
  std::string disguised = "<img src=\"file:///%5C%5Cexample.invalid%5Cshare%5Cx.png\">";
  EXPECT_EQ(platf::clipboard_formats::inline_local_images(disguised, 1 << 20), 0u);
  std::filesystem::remove_all(folder);
}
#endif
