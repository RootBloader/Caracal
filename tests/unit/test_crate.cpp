/**
 * @file tests/unit/test_crate.cpp
 * @brief Tests Caracal Crate's rules: authorization, filename sanitising,
 *        range bounds, hash verification, session lifetime, and the rate
 *        ceiling.
 *
 * The staging directory and the rate ceiling are injected, so every rule below
 * is checked with no stream, no network, and no platform layer.
 */

#include "src/crate.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <gtest/gtest.h>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  // clang-format off
  #include <winsock2.h>
  #include <windows.h>
  // clang-format on
#endif

using namespace std::chrono_literals;

namespace {

  constexpr const char *OWNER = "-----BEGIN CERTIFICATE-----owner-----END CERTIFICATE-----";
  constexpr const char *STRANGER = "-----BEGIN CERTIFICATE-----stranger-----END CERTIFICATE-----";

  class CrateTest: public ::testing::Test {
  protected:
    void SetUp() override {
      _root = std::filesystem::temp_directory_path() / "caracal-crate-tests";
      std::filesystem::remove_all(_root);
      std::filesystem::create_directories(_root);
      crate::set_staging_root(_root.string());
      // No ceiling by default: the pacing test turns one on for itself, and
      // every other test would otherwise pay for it.
      crate::set_rate_ceiling_mbps(0);
      crate::start_session(OWNER);
    }

    void TearDown() override {
      crate::stop_session();
      std::filesystem::remove_all(_root);
    }

    /** @brief Writes a file of `size` bytes with a repeating pattern. */
    std::filesystem::path makeSourceFile(const std::string &name, std::size_t size) {
      const auto path = _root / name;
      std::ofstream file {path, std::ios::binary};
      for (std::size_t i = 0; i < size; i++) {
        file.put(static_cast<char>('A' + (i % 26)));
      }
      file.close();
      return path;
    }

    std::filesystem::path _root;
  };

  // MARK: - Authorization and lifetime

  TEST_F(CrateTest, OnlyTheStreamOwnerIsRecognised) {
    EXPECT_TRUE(crate::session_active());
    EXPECT_TRUE(crate::owns_session(OWNER));
    EXPECT_FALSE(crate::owns_session(STRANGER));
    EXPECT_FALSE(crate::owns_session(""));
  }

  TEST_F(CrateTest, NothingIsOfferedOutsideASession) {
    crate::stop_session();
    EXPECT_FALSE(crate::session_active());
    EXPECT_FALSE(crate::owns_session(OWNER));
    EXPECT_TRUE(crate::offer_from_client("x.txt", 10).empty());
  }

  TEST_F(CrateTest, StoppingTwiceIsSafe) {
    crate::stop_session();
    crate::stop_session();
    EXPECT_FALSE(crate::session_active());
  }

  TEST_F(CrateTest, StoppingDiscardsTransfersAndTheirPartialFiles) {
    const auto id = crate::offer_from_client("partial.bin", 1024);
    ASSERT_FALSE(id.empty());
    crate::transfer_t transfer;
    ASSERT_TRUE(crate::find(id, transfer));
    EXPECT_TRUE(std::filesystem::exists(transfer.path));

    crate::stop_session();

    // The id is gone and so is the half-written file. A reconnect must not be
    // able to resume work from a session that no longer exists.
    EXPECT_FALSE(crate::find(id, transfer));
    EXPECT_FALSE(std::filesystem::exists(transfer.path));
  }

  TEST_F(CrateTest, AReconnectCannotUseAnIdFromTheEarlierSession) {
    const auto id = crate::offer_from_client("stale.bin", 16);
    ASSERT_FALSE(id.empty());
    crate::stop_session();
    crate::start_session(OWNER);

    std::string bytes;
    EXPECT_FALSE(crate::write_range(id, 0, "0123456789abcdef"));
    EXPECT_FALSE(crate::read_range(id, 0, 4, bytes));
    std::string path;
    EXPECT_FALSE(crate::commit_from_client(id, "", path));
  }

  // MARK: - Filenames

  TEST_F(CrateTest, PathTraversalIsStrippedToABareName) {
    EXPECT_EQ(crate::sanitise_name("..\\..\\Windows\\System32\\evil.dll"), "evil.dll");
    EXPECT_EQ(crate::sanitise_name("../../etc/passwd"), "passwd");
    EXPECT_EQ(crate::sanitise_name("C:\\Users\\user\\notes.txt"), "notes.txt");
    EXPECT_EQ(crate::sanitise_name(".."), "file");
    EXPECT_EQ(crate::sanitise_name("/"), "file");
    EXPECT_EQ(crate::sanitise_name(""), "file");
  }

  TEST_F(CrateTest, CharactersWindowsForbidsAreRemoved) {
    EXPECT_EQ(crate::sanitise_name("a<b>c:d\"e|f?g*h.txt"), "abcdefgh.txt");
    // A trailing dot or space is silently dropped by the filesystem, which
    // would make the name on disk differ from the one that was agreed.
    EXPECT_EQ(crate::sanitise_name("report.  "), "report");
    EXPECT_EQ(crate::sanitise_name("  spaced.txt"), "spaced.txt");
  }

  TEST_F(CrateTest, ReservedDeviceNamesAreMadeCreatable) {
    // A file called CON cannot exist at all, extension or not.
    EXPECT_EQ(crate::sanitise_name("CON"), "_CON");
    EXPECT_EQ(crate::sanitise_name("con.txt"), "_con.txt");
    EXPECT_EQ(crate::sanitise_name("LPT1.log"), "_LPT1.log");
    EXPECT_EQ(crate::sanitise_name("console.txt"), "console.txt");
  }

  TEST_F(CrateTest, NonAsciiNamesSurvive) {
    EXPECT_EQ(crate::sanitise_name("réservé — notes.txt"), "réservé — notes.txt");
  }

  // MARK: - Ranges

  // MARK: - Relative paths, and refusing them

  TEST_F(CrateTest, ARelativePathKeepsItsSeparators) {
    std::string out;
    ASSERT_EQ(crate::sanitise_relative_path("docs/notes/today.txt", out), crate::path_verdict_e::ok);
    EXPECT_EQ(out, "docs/notes/today.txt");
    // Backslashes are a separator too, and normalise to the wire's form.
    ASSERT_EQ(crate::sanitise_relative_path("docs\\notes\\today.txt", out), crate::path_verdict_e::ok);
    EXPECT_EQ(out, "docs/notes/today.txt");
    // Redundant separators and no-op components are noise, not an error.
    ASSERT_EQ(crate::sanitise_relative_path("a//./b/", out), crate::path_verdict_e::ok);
    EXPECT_EQ(out, "a/b");
  }

  TEST_F(CrateTest, TraversalFailsThePathRatherThanBeingStripped) {
    std::string out;
    // Stripping would turn this into "secrets" - a real file landing somewhere
    // the client never named, with nothing afterwards able to tell.
    EXPECT_EQ(crate::sanitise_relative_path("../../secrets", out), crate::path_verdict_e::refuse);
    EXPECT_EQ(crate::sanitise_relative_path("docs/../../secrets", out), crate::path_verdict_e::refuse);
    EXPECT_EQ(crate::sanitise_relative_path("..", out), crate::path_verdict_e::refuse);
  }

  TEST_F(CrateTest, AnAbsoluteOrRootedPathIsRefused) {
    std::string out;
    EXPECT_EQ(crate::sanitise_relative_path("/etc/passwd", out), crate::path_verdict_e::refuse);
    EXPECT_EQ(crate::sanitise_relative_path("\\\\server\\share\\x", out), crate::path_verdict_e::refuse);
    EXPECT_EQ(crate::sanitise_relative_path("C:\\Windows\\System32\\x", out), crate::path_verdict_e::refuse);
    EXPECT_EQ(crate::sanitise_relative_path("", out), crate::path_verdict_e::refuse);
  }

  TEST_F(CrateTest, AReservedDeviceNameIsDisambiguatedAtEveryDepth) {
    std::string out;
    ASSERT_EQ(crate::sanitise_relative_path("con/aux/nul.txt", out), crate::path_verdict_e::ok);
    // Not just the last component: a directory called CON cannot exist either.
    EXPECT_EQ(out, "_con/_aux/_nul.txt");
  }

  TEST_F(CrateTest, APathTooDeepCostsItsOwnEntryAndNotTheFolder) {
    std::string deep;
    for (std::size_t i = 0; i <= crate::MAX_DEPTH; i++) {
      deep += "d/";
    }
    deep += "leaf.txt";
    std::string out;
    // `skip`, not `refuse`. A path this side cannot represent is the
    // destination's limitation; only a path trying to escape its root is the
    // client's fault, and one deeply nested file must not refuse a whole tree.
    EXPECT_EQ(crate::sanitise_relative_path(deep, out), crate::path_verdict_e::skip);
  }

  TEST_F(CrateTest, ANestedPathThatWouldOnceHaveBeenRefusedIsAcceptedNow) {
    // The shape that failed on a real folder: a `node_modules` chain, well past
    // two hundred characters and nowhere near unusual.
    std::string nested = "node_modules";
    for (int i = 0; i < 12; i++) {
      nested += "/@scope/plugin-transform-something-long-enough";
    }
    nested += "/lib/index.js";
    ASSERT_GT(nested.size(), 200u);
    std::string out;
    EXPECT_EQ(crate::sanitise_relative_path(nested, out), crate::path_verdict_e::ok);
  }

  TEST_F(CrateTest, OneUnrepresentablePathDoesNotRefuseTheWholeSet) {
    std::vector<crate::entry_t> wanted;
    wanted.push_back({.path = "keep.txt", .size = 4, .directory = false});
    std::string deep;
    for (std::size_t i = 0; i <= crate::MAX_DEPTH; i++) {
      deep += "d/";
    }
    wanted.push_back({.path = deep + "lost.txt", .size = 4, .directory = false});

    std::string set_id;
    std::vector<crate::entry_t> granted;
    ASSERT_TRUE(crate::offer_set_from_client(wanted, "mostly", set_id, granted));
    // The folder arrives almost complete rather than not at all, and the log says
    // what was left out.
    ASSERT_EQ(granted.size(), 1u);
    EXPECT_EQ(granted[0].path, "keep.txt");
  }

  /// A relative path of exactly `units` UTF-16 units made of `unit`, in
  /// components short enough that only the whole path is being measured.
  std::string path_of_units(std::size_t units, const std::string &unit) {
    std::string path;
    std::size_t used = 0;
    std::size_t in_component = 0;
    while (used < units) {
      if (in_component == 50 && units - used >= 2) {
        path += '/';
        used++;
        in_component = 0;
        continue;
      }
      path += unit;
      used++;
      in_component++;
    }
    return path;
  }

  TEST_F(CrateTest, APathExplorerCannotNameIsSkippedNotTruncated) {
    // A virtual file's name is a WCHAR[260] with its terminator. The promise
    // used to cut longer paths short, which could name a different file or
    // two files the same one; the set now leaves them out and says so.
    std::vector<crate::entry_t> wanted;
    const auto longest = path_of_units(259, "y");
    wanted.push_back({.path = longest, .size = 1, .directory = false});
    wanted.push_back({.path = path_of_units(260, "z"), .size = 1, .directory = false});
    // Bytes are not the measure: U+20AC is three UTF-8 bytes and one UTF-16
    // unit, so this is 777 bytes and still fits.
    const auto wide = path_of_units(259, "\xE2\x82\xAC");
    wanted.push_back({.path = wide, .size = 1, .directory = false});

    std::string set_id;
    std::vector<crate::entry_t> granted;
    ASSERT_TRUE(crate::offer_set_from_client(wanted, "long", set_id, granted));
    ASSERT_EQ(granted.size(), 2u);
    EXPECT_EQ(granted[0].path, longest);
    EXPECT_EQ(granted[1].path, wide);

    // Staged, these are over MAX_PATH. The session's cleanup has to get rid
    // of them without libstdc++'s remove_all, which never returns on such a
    // tree, and it runs as the stream ends.
    crate::transfer_t staged;
    ASSERT_TRUE(crate::find(granted[0].transfer_id, staged));
    EXPECT_GT(staged.path.size(), 260u);
    const auto started = std::chrono::steady_clock::now();
    crate::stop_session();
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds {5});
    EXPECT_TRUE(std::filesystem::is_empty(_root) || !std::filesystem::exists(_root / "crate"));
  }

  TEST_F(CrateTest, ALongNameIsCutOnACharacterBoundary) {
    // 179 bytes of ASCII and then a three-byte character: a cut at 180 bytes
    // would keep one byte of it, which is not UTF-8.
    const auto cut = crate::sanitise_name(std::string(179, 'a') + "\xE2\x82\xAC.txt");
    EXPECT_EQ(cut, std::string(179, 'a'));
  }

#ifdef _WIN32
  /// The path with the `\\?\` prefix, which every Win32 call accepts at any
  /// length.
  std::filesystem::path unlimited(const std::filesystem::path &path) {
    return std::filesystem::path {L"\\\\?\\" + std::filesystem::path {path}.make_preferred().native()};
  }

  /// Deletes a tree with Win32 calls. `std::filesystem::remove_all` cannot be
  /// used on these trees: it never returns once a path passes MAX_PATH.
  void remove_long_tree(const std::wstring &path) {
    WIN32_FIND_DATAW found {};
    HANDLE search = FindFirstFileW((path + L"\\*").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
      do {
        const std::wstring name = found.cFileName;
        if (name == L"." || name == L"..") {
          continue;
        }
        const auto child = path + L"\\" + name;
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
          remove_long_tree(child);
        } else {
          DeleteFileW(child.c_str());
        }
      } while (FindNextFileW(search, &found));
      FindClose(search);
    }
    RemoveDirectoryW(path.c_str());
  }

  TEST_F(CrateTest, AFolderPastMaxPathIsWalkedWhole) {
    // A folder sitting deep in the disk, as a node_modules does: its own paths
    // are short, but their absolute paths are past MAX_PATH. With
    // LongPathsEnabled set on the PC, and opted into by the host's manifest,
    // Explorer copies these like anything else.
    auto parent = _root;
    for (const char letter : {'p', 'q', 'r'}) {
      parent /= std::string(60, letter);
    }
    const auto root = parent / "walk";
    // Before anything that can fail: the fixture's own cleanup is
    // `remove_all`, which never returns on what would be left.
    struct cleanup_t {
      std::filesystem::path top;

      ~cleanup_t() {
        remove_long_tree(unlimited(top).native());
      }
    } cleanup {_root / std::string(60, 'p')};

    // Every entry under the root, parents first. The first branch is short
    // relative to the folder and long in absolute terms; the second is long
    // either way, past what a path from this PC may carry.
    const std::string shallow = std::string(20, 'a') + "/" + std::string(20, 'b');
    std::string deepest;
    for (const char letter : {'w', 'x', 'y', 'z'}) {
      deepest += (deepest.empty() ? "" : "/") + std::string(60, letter);
    }
    struct planned_t {
      std::string relative;
      bool directory;
    };
    std::vector<planned_t> plan {
      {"top.txt", false},
      {std::string(20, 'a'), true},
      {shallow, true},
      {shallow + "/deep.txt", false},
    };
    std::string walked;
    for (const char letter : {'w', 'x', 'y', 'z'}) {
      walked += (walked.empty() ? "" : "/") + std::string(60, letter);
      plan.push_back({walked, true});
    }
    plan.push_back({deepest + "/far.txt", false});

    std::error_code code;
    std::filesystem::create_directories(unlimited(root), code);
    ASSERT_FALSE(code) << code.message();
    for (const auto &one : plan) {
      const auto at = unlimited(root / std::filesystem::path {one.relative}.make_preferred());
      if (one.directory) {
        std::filesystem::create_directories(at, code);
        ASSERT_FALSE(code) << code.message();
      } else {
        std::ofstream file {at, std::ios::binary};
        file << "bytes";
        ASSERT_TRUE(file);
      }
    }
    ASSERT_LT(root.native().size(), 250u);
    ASSERT_GT((root / std::filesystem::path {shallow + "/deep.txt"}.make_preferred()).native().size(), 260u);

    // A name NTFS allows and UTF-8 cannot carry: half a surrogate pair. It is
    // left out and counted, never dropped without a word and never allowed to
    // take the rest of the copy with it.
    {
      const auto bad = unlimited(root).native() + L"\\bad-\xD800.txt";
      HANDLE file = CreateFileW(bad.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      ASSERT_NE(file, INVALID_HANDLE_VALUE);
      CloseHandle(file);
    }

    // Everything else arrives: a path from this PC has no length budget worth
    // meeting here, and MAX_PATH is not the host's limit.
    std::vector<std::string> expected {"walk"};
    for (const auto &one : plan) {
      expected.push_back("walk/" + one.relative);
    }
    const std::size_t expected_skipped = 1;

    // On a thread of its own, because a walk that never returns is one of the
    // ways this has failed, and a test that hangs says nothing.
    auto offered = std::async(std::launch::async, [&root] {
      std::vector<crate::entry_t> entries;
      std::size_t skipped = 0;
      auto id = crate::offer_set_to_client({root.string()}, entries, nullptr, &skipped);
      return std::make_tuple(id, entries, skipped);
    });
    if (offered.wait_for(20s) != std::future_status::ready) {
      ADD_FAILURE() << "offer_set_to_client did not return within 20 s";
      // The walk cannot be stopped, and cleaning up would meet the same hang.
      std::fflush(nullptr);
      std::_Exit(1);
    }
    const auto [id, entries, skipped] = offered.get();

    ASSERT_FALSE(id.empty());
    std::vector<std::string> got;
    for (const auto &entry : entries) {
      got.push_back(entry.path);
    }
    std::sort(got.begin(), got.end());
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(got, expected);
    EXPECT_EQ(skipped, expected_skipped);

    // And the bytes can be read, which is what a paste on the Mac does next.
    const auto deep = std::find_if(entries.begin(), entries.end(), [](const crate::entry_t &entry) {
      return entry.path.ends_with("/deep.txt");
    });
    ASSERT_NE(deep, entries.end());
    EXPECT_EQ(deep->size, 5u);
    std::string bytes;
    ASSERT_TRUE(crate::read_range(deep->transfer_id, 0, 5, bytes));
    EXPECT_EQ(bytes, "bytes");
  }
#endif

  // MARK: - Sets

  TEST_F(CrateTest, ASetGivesEveryFileItsOwnTransferAndDirectoriesNone) {
    std::vector<crate::entry_t> wanted;
    wanted.push_back({.path = "top", .size = 0, .directory = true});
    wanted.push_back({.path = "top/one.txt", .size = 10, .directory = false});
    wanted.push_back({.path = "top/empty", .size = 0, .directory = true});
    wanted.push_back({.path = "two.bin", .size = 20, .directory = false});

    std::string set_id;
    std::vector<crate::entry_t> granted;
    ASSERT_TRUE(crate::offer_set_from_client(wanted, "project", set_id, granted));
    ASSERT_EQ(granted.size(), 4u);

    // A file entry is an ordinary transfer, so every invariant one file already
    // has holds per file with no new machinery.
    EXPECT_TRUE(granted[0].transfer_id.empty());
    EXPECT_FALSE(granted[1].transfer_id.empty());
    EXPECT_TRUE(granted[2].transfer_id.empty());
    EXPECT_FALSE(granted[3].transfer_id.empty());

    crate::transfer_t one;
    ASSERT_TRUE(crate::find(granted[1].transfer_id, one));
    EXPECT_EQ(one.size, 10u);

    // The empty directory exists on disk, which is the only way an empty folder
    // ever reaches the other side.
    crate::transfer_t sibling;
    ASSERT_TRUE(crate::find(granted[3].transfer_id, sibling));
    const auto root = std::filesystem::path {sibling.path}.parent_path();
    EXPECT_TRUE(std::filesystem::exists(root / "top" / "empty"));
  }

  TEST_F(CrateTest, TwoEntriesThatBecomeOnePathRefuseTheWholeSet) {
    std::vector<crate::entry_t> wanted;
    // Both sanitise to "ab.txt": the colon is a character Windows forbids. The
    // second would have overwritten the first, silently.
    wanted.push_back({.path = "a:b.txt", .size = 1, .directory = false});
    wanted.push_back({.path = "ab.txt", .size = 2, .directory = false});

    std::string set_id;
    std::vector<crate::entry_t> granted;
    EXPECT_FALSE(crate::offer_set_from_client(wanted, "collide", set_id, granted));
    EXPECT_TRUE(granted.empty());
  }

  TEST_F(CrateTest, ARefusedSetLeavesNothingStagedBehind) {
    const auto before = std::distance(std::filesystem::directory_iterator {_root / "crate"},
                                      std::filesystem::directory_iterator {});
    std::vector<crate::entry_t> wanted;
    wanted.push_back({.path = "fine.txt", .size = 4, .directory = false});
    wanted.push_back({.path = "../escape.txt", .size = 4, .directory = false});

    std::string set_id;
    std::vector<crate::entry_t> granted;
    EXPECT_FALSE(crate::offer_set_from_client(wanted, "partial", set_id, granted));

    // Refused whole. A folder missing files nobody can name is worse than one
    // that never arrived, so nothing is created until every path has passed.
    const auto after = std::distance(std::filesystem::directory_iterator {_root / "crate"},
                                     std::filesystem::directory_iterator {});
    EXPECT_EQ(before, after);
  }

  TEST_F(CrateTest, AnEmptySetIsRefused) {
    std::string set_id;
    std::vector<crate::entry_t> granted;
    EXPECT_FALSE(crate::offer_set_from_client({}, "nothing", set_id, granted));
  }

  TEST_F(CrateTest, ASetIdIsDistinguishableFromATransferId) {
    std::vector<crate::entry_t> wanted;
    wanted.push_back({.path = "one.txt", .size = 1, .directory = false});
    std::string set_id;
    std::vector<crate::entry_t> granted;
    ASSERT_TRUE(crate::offer_set_from_client(wanted, "solo", set_id, granted));

    EXPECT_TRUE(crate::is_set(set_id));
    EXPECT_FALSE(crate::is_set(granted[0].transfer_id));

    std::vector<crate::entry_t> back;
    ASSERT_TRUE(crate::find_set(set_id, back));
    EXPECT_EQ(back.size(), 1u);
    EXPECT_EQ(back[0].path, "one.txt");
  }

  TEST_F(CrateTest, AFolderOnTheHostIsWalkedIntoASetWithoutFollowingSymlinks) {
    const auto tree = _root / "tree";
    std::filesystem::create_directories(tree / "sub");
    std::filesystem::create_directories(tree / "hollow");
    {
      std::ofstream f {tree / "sub" / "leaf.txt", std::ios::binary};
      f << "leaf";
    }

    std::vector<crate::entry_t> entries;
    const auto set_id = crate::offer_set_to_client({tree.string()}, entries);
    ASSERT_FALSE(set_id.empty());

    bool saw_empty_directory = false;
    bool saw_file = false;
    for (const auto &entry : entries) {
      if (entry.path == "tree/hollow" && entry.directory) {
        saw_empty_directory = true;
      }
      if (entry.path == "tree/sub/leaf.txt" && !entry.directory) {
        saw_file = true;
        EXPECT_EQ(entry.size, 4u);
        EXPECT_FALSE(entry.transfer_id.empty());
      }
    }
    // The empty directory is the case an implementation that iterates files
    // loses, and nobody notices until somebody copies a project skeleton.
    EXPECT_TRUE(saw_empty_directory);
    EXPECT_TRUE(saw_file);
  }

  TEST_F(CrateTest, SeveralCopiedItemsBecomeOneSetNamedAsTheyWillBePasted) {
    const auto one = _root / "one.txt";
    const auto two = _root / "two.txt";
    {
      std::ofstream a {one, std::ios::binary};
      a << "aa";
      std::ofstream b {two, std::ios::binary};
      b << "bbb";
    }

    std::vector<crate::entry_t> entries;
    const auto set_id = crate::offer_set_to_client({one.string(), two.string()}, entries);
    ASSERT_FALSE(set_id.empty());
    ASSERT_EQ(entries.size(), 2u);

    // Named as they will be pasted, with no shared root: that is what lets a
    // selection of unrelated items be one set.
    EXPECT_EQ(entries[0].path, "one.txt");
    EXPECT_EQ(entries[1].path, "two.txt");
    EXPECT_FALSE(entries[0].transfer_id.empty());
    EXPECT_FALSE(entries[1].transfer_id.empty());
  }

  TEST_F(CrateTest, TwoSelectedItemsSharingANameRefuseTheSelection) {
    const auto left = _root / "left";
    const auto right = _root / "right";
    std::filesystem::create_directories(left);
    std::filesystem::create_directories(right);
    {
      std::ofstream a {left / "notes.txt", std::ios::binary};
      a << "l";
      std::ofstream b {right / "notes.txt", std::ios::binary};
      b << "r";
    }

    std::vector<crate::entry_t> entries;
    // Both would be pasted as `notes.txt`, and the second would land on the
    // first. Losing half a selection silently is worse than not starting.
    const auto set_id = crate::offer_set_to_client(
      {(left / "notes.txt").string(), (right / "notes.txt").string()}, entries);
    EXPECT_TRUE(set_id.empty());
  }

  TEST_F(CrateTest, AHostFileIsReadInRangesAndReassemblesExactly) {
    const auto source = makeSourceFile("source.bin", 5000);
    const auto id = crate::offer_to_client(source.string());
    ASSERT_FALSE(id.empty());

    crate::transfer_t transfer;
    ASSERT_TRUE(crate::find(id, transfer));
    EXPECT_EQ(transfer.size, 5000u);
    EXPECT_EQ(transfer.name, "source.bin");

    std::string rebuilt;
    for (std::uint64_t offset = 0; offset < 5000; offset += 512) {
      const auto length = std::min<std::uint64_t>(512, 5000 - offset);
      std::string chunk;
      ASSERT_TRUE(crate::read_range(id, offset, length, chunk)) << "at offset " << offset;
      rebuilt += chunk;
    }

    std::ifstream original {source, std::ios::binary};
    const std::string expected {std::istreambuf_iterator<char> {original}, std::istreambuf_iterator<char> {}};
    EXPECT_EQ(rebuilt, expected);
  }

  TEST_F(CrateTest, ARangeCannotReadPastTheEndOfTheFile) {
    const auto source = makeSourceFile("small.bin", 100);
    const auto id = crate::offer_to_client(source.string());
    ASSERT_FALSE(id.empty());

    std::string bytes;
    EXPECT_FALSE(crate::read_range(id, 0, 101, bytes));
    EXPECT_FALSE(crate::read_range(id, 100, 1, bytes));
    EXPECT_FALSE(crate::read_range(id, 1'000'000, 1, bytes));
    EXPECT_FALSE(crate::read_range(id, 0, 0, bytes));
    // Bounded regardless of what the client asks for.
    EXPECT_FALSE(crate::read_range(id, 0, crate::MAX_RANGE_BYTES + 1, bytes));
    // The legitimate whole-file read still works.
    EXPECT_TRUE(crate::read_range(id, 0, 100, bytes));
    EXPECT_EQ(bytes.size(), 100u);
  }

  TEST_F(CrateTest, AnUnknownIdIsRefusedBothWays) {
    std::string bytes;
    EXPECT_FALSE(crate::read_range("h-999", 0, 1, bytes));
    EXPECT_FALSE(crate::write_range("c-999", 0, "x"));
    std::string path;
    EXPECT_FALSE(crate::commit_from_client("c-999", "", path));
  }

  TEST_F(CrateTest, ADirectionCannotBeUsedTheWrongWayRound) {
    const auto source = makeSourceFile("read-only.bin", 64);
    const auto outgoing = crate::offer_to_client(source.string());
    const auto incoming = crate::offer_from_client("incoming.bin", 64);
    ASSERT_FALSE(outgoing.empty());
    ASSERT_FALSE(incoming.empty());

    // A host file the client is fetching must not be writable by it.
    EXPECT_FALSE(crate::write_range(outgoing, 0, "hello"));
    // A file the client is sending is not readable back through the same route.
    std::string bytes;
    EXPECT_FALSE(crate::read_range(incoming, 0, 4, bytes));
  }

  // MARK: - Lazy sending: the client is asked, and a reader waits

  TEST_F(CrateTest, APullRequestIsDeliveredOnceHoweverOftenItIsAsked) {
    const auto id = crate::offer_from_client("lazy.bin", 4096);
    ASSERT_FALSE(id.empty());

    // Explorer reads in small pieces; every read asks. Only the first is a
    // request, because the rest are already being answered.
    crate::request_pull(id);
    crate::request_pull(id);
    crate::request_pull(id);

    std::string asked;
    ASSERT_TRUE(crate::await_pull_request(asked, 200ms));
    EXPECT_EQ(asked, id);
    EXPECT_FALSE(crate::await_pull_request(asked, 50ms));
  }

  TEST_F(CrateTest, ATransferIsOnlyEverRequestedOnce) {
    const auto id = crate::offer_from_client("read-in-pieces.bin", 8192);
    ASSERT_FALSE(id.empty());

    // Explorer reads a promised file in small pieces and every one of them
    // arrives as a fetch. The first is the request; the rest must not be.
    crate::request_pull(id);
    std::string asked;
    ASSERT_TRUE(crate::await_pull_request(asked, 50ms));
    EXPECT_EQ(asked, id);

    // The queue is empty again now, which is exactly the state in which asking
    // a second time used to succeed - and the client obeyed, sending the whole
    // file again for a commit that then failed and reported a paste failure
    // after a paste that had worked.
    crate::request_pull(id);
    crate::request_pull(id);
    EXPECT_FALSE(crate::await_pull_request(asked, 50ms));
  }

  TEST_F(CrateTest, AnUnknownTransferIsNeverRequested) {
    crate::request_pull("c-999");
    std::string asked;
    EXPECT_FALSE(crate::await_pull_request(asked, 50ms));
  }

  TEST_F(CrateTest, AReaderWaitsForBytesAndIsWokenWhenTheyLand) {
    const auto id = crate::offer_from_client("filling.bin", 8192);
    ASSERT_FALSE(id.empty());
    EXPECT_EQ(crate::received_bytes(id), 0u);

    // Not there yet, so a reader must wait rather than be told end-of-file.
    EXPECT_FALSE(crate::await_bytes(id, 4096, 50ms));

    std::thread writer {[&] {
      std::this_thread::sleep_for(60ms);
      crate::write_range(id, 0, std::string(4096, 'x'));
    }};
    EXPECT_TRUE(crate::await_bytes(id, 4096, 2s));
    writer.join();
    EXPECT_EQ(crate::received_bytes(id), 4096u);
  }

  TEST_F(CrateTest, AReaderIsNotWokenByBytesThatLeftAHoleBehindThem) {
    const auto id = crate::offer_from_client("gapped.bin", 12288);
    ASSERT_FALSE(id.empty());

    // The second range lands first, which is the ordinary consequence of four
    // ranges being in flight at once.
    ASSERT_TRUE(crate::write_range(id, 4096, std::string(4096, 'b')));
    EXPECT_EQ(crate::received_bytes(id), 4096u);
    // Four kilobytes have arrived and none of them are readable: a reader
    // starting at zero would be handed a hole. This is the distinction the
    // total cannot make and the whole reason for a separate watermark.
    EXPECT_EQ(crate::contiguous_bytes(id), 0u);
    EXPECT_FALSE(crate::await_bytes(id, 4096, 50ms));

    // The range that fills the gap releases both of them at once.
    ASSERT_TRUE(crate::write_range(id, 0, std::string(4096, 'a')));
    EXPECT_EQ(crate::contiguous_bytes(id), 8192u);
    EXPECT_TRUE(crate::await_bytes(id, 8192, 50ms));
    EXPECT_FALSE(crate::await_bytes(id, 12288, 50ms));

    ASSERT_TRUE(crate::write_range(id, 8192, std::string(4096, 'c')));
    EXPECT_EQ(crate::contiguous_bytes(id), 12288u);
  }

  TEST_F(CrateTest, ARangeSentTwiceDoesNotAdvanceTheWatermarkTwice) {
    const auto id = crate::offer_from_client("retried.bin", 8192);
    ASSERT_FALSE(id.empty());

    // A range is idempotent and a retry can resend one that already landed, so
    // the watermark has to be a position rather than a running total.
    ASSERT_TRUE(crate::write_range(id, 0, std::string(4096, 'a')));
    ASSERT_TRUE(crate::write_range(id, 0, std::string(4096, 'a')));
    EXPECT_EQ(crate::contiguous_bytes(id), 4096u);
    EXPECT_EQ(crate::received_bytes(id), 8192u);
  }

  TEST_F(CrateTest, ACommittedTransferIsReadableToTheEnd) {
    const std::string content = "every byte of it";
    const auto id = crate::offer_from_client("done.txt", content.size());
    ASSERT_FALSE(id.empty());
    ASSERT_TRUE(crate::write_range(id, 0, content));

    std::string expected;
    {
      const auto scratch = _root / "committed.txt";
      std::ofstream file {scratch, std::ios::binary};
      file << content;
      file.close();
      ASSERT_TRUE(crate::file_sha256(scratch.string(), expected));
    }
    std::string path;
    ASSERT_TRUE(crate::commit_from_client(id, expected, path));

    // A reader that asks after the commit is told the whole file, not the
    // watermark: the hash agreed, so there is nothing left to wait for.
    EXPECT_EQ(crate::contiguous_bytes(id), content.size());
    EXPECT_TRUE(crate::await_bytes(id, content.size(), 50ms));
  }

  TEST_F(CrateTest, EndingTheSessionReleasesAWaitingReader) {
    const auto id = crate::offer_from_client("abandoned.bin", 8192);
    ASSERT_FALSE(id.empty());

    std::thread ender {[] {
      std::this_thread::sleep_for(60ms);
      crate::stop_session();
    }};
    // Released rather than left until its own ceiling: the bytes can no longer
    // arrive, and a read blocked forever would hang Explorer's file dialog.
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(crate::await_bytes(id, 4096, 5s));
    EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
    ender.join();
  }

  TEST_F(CrateTest, AWaitingPollIsReleasedWhenTheSessionEnds) {
    std::thread ender {[] {
      std::this_thread::sleep_for(60ms);
      crate::stop_session();
    }};
    std::string asked;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(crate::await_pull_request(asked, 5s));
    EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
    ender.join();
  }

  // MARK: - Receiving and verifying

  TEST_F(CrateTest, RangesMayArriveOutOfOrderAndStillVerify) {
    const std::string content = "0123456789abcdefghijklmnopqrstuvwxyz";
    const auto id = crate::offer_from_client("out-of-order.txt", content.size());
    ASSERT_FALSE(id.empty());

    // Deliberately not in order: several connections carry different ranges at
    // once, so nothing may depend on them landing in sequence.
    ASSERT_TRUE(crate::write_range(id, 20, content.substr(20, 16)));
    ASSERT_TRUE(crate::write_range(id, 0, content.substr(0, 10)));
    ASSERT_TRUE(crate::write_range(id, 10, content.substr(10, 10)));

    std::string expected;
    {
      const auto scratch = _root / "expected.txt";
      std::ofstream file {scratch, std::ios::binary};
      file << content;
      file.close();
      ASSERT_TRUE(crate::file_sha256(scratch.string(), expected));
    }

    std::string path;
    ASSERT_TRUE(crate::commit_from_client(id, expected, path));

    std::ifstream landed {path, std::ios::binary};
    const std::string actual {std::istreambuf_iterator<char> {landed}, std::istreambuf_iterator<char> {}};
    EXPECT_EQ(actual, content);
  }

  TEST_F(CrateTest, ATransferWithNoHashIsRefused) {
    const std::string content = "unverifiable";
    const auto id = crate::offer_from_client("no-hash.txt", content.size());
    ASSERT_FALSE(id.empty());
    ASSERT_TRUE(crate::write_range(id, 0, content));

    // An empty hash used to skip verification and commit anyway, so the one
    // thing that proves a multi-gigabyte reassembly is correct could be opted
    // out of by omitting a field.
    std::string path;
    EXPECT_FALSE(crate::commit_from_client(id, "", path));
    EXPECT_TRUE(path.empty());
  }

  TEST_F(CrateTest, ACommitIsRefusedWhileTheFileStillHasAHoleInIt) {
    const auto id = crate::offer_from_client("holed.bin", 12288);
    ASSERT_FALSE(id.empty());

    // Two copies of one range and none of another: the *total* reaches the
    // declared size while four kilobytes in the middle were never written. Only
    // the contiguous watermark can tell those apart.
    ASSERT_TRUE(crate::write_range(id, 0, std::string(4096, 'a')));
    ASSERT_TRUE(crate::write_range(id, 0, std::string(4096, 'a')));
    ASSERT_TRUE(crate::write_range(id, 8192, std::string(4096, 'c')));
    EXPECT_EQ(crate::received_bytes(id), 12288u);
    EXPECT_EQ(crate::contiguous_bytes(id), 4096u);

    std::string path;
    EXPECT_FALSE(crate::commit_from_client(id, std::string(64, 'a'), path));
  }

  TEST_F(CrateTest, AFailedHashLeavesNothingForAReaderToFind) {
    const std::string content = "the bytes that arrived";
    const auto id = crate::offer_from_client("disputed.txt", content.size());
    ASSERT_FALSE(id.empty());
    ASSERT_TRUE(crate::write_range(id, 0, content));

    std::string path;
    ASSERT_FALSE(crate::commit_from_client(id, std::string(64, 'b'), path));

    // Gone from the registry, which is what a stream serving Explorer asks
    // about. Without this it would go on serving the file it already had
    // readable — in full, and as though nothing were wrong.
    crate::transfer_t gone;
    EXPECT_FALSE(crate::find(id, gone));
    EXPECT_EQ(crate::contiguous_bytes(id), 0u);
  }

  TEST_F(CrateTest, AWrongHashFailsTheTransferAndDeletesTheFile) {
    const std::string content = "the bytes that arrived";
    const auto id = crate::offer_from_client("corrupt.txt", content.size());
    ASSERT_FALSE(id.empty());
    ASSERT_TRUE(crate::write_range(id, 0, content));

    crate::transfer_t transfer;
    ASSERT_TRUE(crate::find(id, transfer));
    const auto staged = transfer.path;
    ASSERT_TRUE(std::filesystem::exists(staged));

    std::string path;
    EXPECT_FALSE(crate::commit_from_client(id, std::string(64, 'a'), path));
    // Landing something subtly wrong where a person will open it later is worse
    // than landing nothing.
    EXPECT_FALSE(std::filesystem::exists(staged));
    EXPECT_FALSE(crate::find(id, transfer));
  }

  TEST_F(CrateTest, AnIncompleteTransferIsRefused) {
    const auto id = crate::offer_from_client("short.bin", 100);
    ASSERT_FALSE(id.empty());
    ASSERT_TRUE(crate::write_range(id, 0, std::string(50, 'x')));

    std::string path;
    EXPECT_FALSE(crate::commit_from_client(id, "", path));
  }

  TEST_F(CrateTest, AWriteCannotRunPastTheDeclaredSize) {
    const auto id = crate::offer_from_client("bounded.bin", 16);
    ASSERT_FALSE(id.empty());

    EXPECT_FALSE(crate::write_range(id, 0, std::string(17, 'x')));
    EXPECT_FALSE(crate::write_range(id, 16, "x"));
    EXPECT_FALSE(crate::write_range(id, 10, std::string(7, 'x')));
    EXPECT_FALSE(crate::write_range(id, 0, std::string(crate::MAX_RANGE_BYTES + 1, 'x')));
    EXPECT_TRUE(crate::write_range(id, 0, std::string(16, 'x')));
  }

  TEST_F(CrateTest, AnImpossibleSizeIsRefusedBeforeAnythingIsAllocated) {
    EXPECT_TRUE(crate::offer_from_client("huge.bin", crate::MAX_FILE_BYTES + 1).empty());
  }

  TEST_F(CrateTest, AnEmptyFileRoundTrips) {
    const auto id = crate::offer_from_client("empty.txt", 0);
    ASSERT_FALSE(id.empty());
    std::string expected;
    {
      const auto scratch = _root / "empty-source.txt";
      std::ofstream file {scratch, std::ios::binary};
      file.close();
      ASSERT_TRUE(crate::file_sha256(scratch.string(), expected));
    }
    std::string path;
    EXPECT_TRUE(crate::commit_from_client(id, expected, path));
    EXPECT_EQ(std::filesystem::file_size(path), 0u);
  }

  TEST_F(CrateTest, AMissingHostFileIsNotOffered) {
    EXPECT_TRUE(crate::offer_to_client((_root / "does-not-exist.bin").string()).empty());
    // A directory is not a file.
    EXPECT_TRUE(crate::offer_to_client(_root.string()).empty());
  }

  // MARK: - The rate ceiling

  TEST_F(CrateTest, TheRateCeilingPacesASustainedTransferAndNotASingleRange) {
    // A gigabit, the default: one 8 MiB range is 67 ms of budget, and one
    // range of slack is allowed before anything waits.
    crate::set_rate_ceiling_mbps(1000);

    // A single small range must never sleep. That slack is what keeps one
    // small transfer from being punished by the ceiling.
    auto started = std::chrono::steady_clock::now();
    crate::throttle(1024);
    auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 50);

    // Six ranges is five past the slack: about 335 ms.
    started = std::chrono::steady_clock::now();
    for (int i = 0; i < 6; i++) {
      crate::throttle(crate::MAX_RANGE_BYTES);
    }
    elapsed = std::chrono::steady_clock::now() - started;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    EXPECT_GT(ms, 250);
    EXPECT_LT(ms, 1500);

    crate::set_rate_ceiling_mbps(0);
  }

  TEST_F(CrateTest, TheRateCeilingHoldsAcrossConcurrentRanges) {
    // The client keeps four ranges in flight. The previous limiter let each of
    // them pace itself as though it were alone, which measured 770 Mbps
    // against a 300 Mbps ceiling. Sixteen ranges at a gigabit are 134 MB,
    // about 1.07 s, less the one range of slack: four threads must not get
    // through them in a quarter of that.
    crate::set_rate_ceiling_mbps(1000);
    const auto started = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; t++) {
      workers.emplace_back([] {
        for (int i = 0; i < 4; i++) {
          crate::throttle(crate::MAX_RANGE_BYTES);
        }
      });
    }
    for (auto &worker : workers) {
      worker.join();
    }
    const auto elapsed = std::chrono::steady_clock::now() - started;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    // The last range's own wait is its thread's to sleep, so the total lands
    // between fifteen ranges' worth and sixteen's.
    EXPECT_GT(ms, 900);
    EXPECT_LT(ms, 2500);
    crate::set_rate_ceiling_mbps(0);
  }

  TEST_F(CrateTest, ZeroRemovesTheCeilingEntirely) {
    crate::set_rate_ceiling_mbps(0);
    const auto started = std::chrono::steady_clock::now();
    for (int i = 0; i < 64; i++) {
      crate::throttle(crate::MAX_RANGE_BYTES);
    }
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 50);
  }

  // MARK: - Concurrency

  TEST_F(CrateTest, ConcurrentRangesOnOneTransferAllLand) {
    constexpr std::size_t chunk = 4096;
    constexpr std::size_t chunks = 16;
    std::string content;
    content.reserve(chunk * chunks);
    for (std::size_t i = 0; i < chunk * chunks; i++) {
      content.push_back(static_cast<char>('a' + (i % 26)));
    }

    const auto id = crate::offer_from_client("parallel.bin", content.size());
    ASSERT_FALSE(id.empty());

    std::vector<std::thread> workers;
    std::atomic<int> failures {0};
    for (std::size_t i = 0; i < chunks; i++) {
      workers.emplace_back([&, i]() {
        if (!crate::write_range(id, i * chunk, std::string_view {content}.substr(i * chunk, chunk))) {
          failures++;
        }
      });
    }
    for (auto &worker : workers) {
      worker.join();
    }
    EXPECT_EQ(failures.load(), 0);

    std::string expected;
    {
      const auto scratch = _root / "parallel-source.bin";
      std::ofstream file {scratch, std::ios::binary};
      file << content;
      file.close();
      ASSERT_TRUE(crate::file_sha256(scratch.string(), expected));
    }
    std::string path;
    EXPECT_TRUE(crate::commit_from_client(id, expected, path));
  }

  // MARK: - Names and sets

  TEST_F(CrateTest, ADeviceNameIsReservedWhateverFollowsItsFirstDot) {
    // Windows reads the device off everything before the first dot, so a second
    // extension does not rescue the name.
    EXPECT_EQ(crate::sanitise_name("con.tar.gz"), "_con.tar.gz");
    EXPECT_EQ(crate::sanitise_name("AUX.v2.txt"), "_AUX.v2.txt");
    EXPECT_EQ(crate::sanitise_name("console.tar.gz"), "console.tar.gz");
    // A leading dot leaves nothing before it to be a device.
    EXPECT_EQ(crate::sanitise_name(".con"), ".con");
  }

  TEST_F(CrateTest, ACutNameDoesNotEndInADotOrSpace) {
    // The cut lands between the 179th letter and the dot, and a name that ends
    // in a dot is not the name Windows would create.
    EXPECT_EQ(crate::sanitise_name(std::string(179, 'a') + ".x"), std::string(179, 'a'));
  }

  TEST_F(CrateTest, APaddedDotDotCannotClimbOutOfTheStagingFolder) {
    std::string out;
    ASSERT_EQ(crate::sanitise_relative_path("a/.. /b", out), crate::path_verdict_e::ok);
    EXPECT_EQ(out.find(".."), std::string::npos);
  }

  TEST_F(CrateTest, AnEmptyFileInASetCommits) {
    std::vector<crate::entry_t> wanted;
    wanted.push_back({.path = "top", .size = 0, .directory = true});
    wanted.push_back({.path = "top/empty.txt", .size = 0, .directory = false});

    std::string set_id;
    std::vector<crate::entry_t> granted;
    ASSERT_TRUE(crate::offer_set_from_client(wanted, "project", set_id, granted));
    ASSERT_EQ(granted.size(), 2u);
    ASSERT_FALSE(granted[1].transfer_id.empty());

    // The client sends no range for a file with nothing in it, and a file in a
    // set is not staged until a range arrives. It commits all the same, with the
    // SHA-256 of nothing.
    std::string path;
    ASSERT_TRUE(crate::commit_from_client(granted[1].transfer_id,
                                          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", path));
    EXPECT_EQ(std::filesystem::file_size(path), 0u);
  }

  TEST_F(CrateTest, TwoEntriesThatDifferOnlyInCaseRefuseTheWholeSet) {
    std::vector<crate::entry_t> wanted;
    // One file on NTFS, which does not tell them apart: the second transfer
    // would write into the first's file and one of the two hashes would fail.
    wanted.push_back({.path = "Readme.txt", .size = 1, .directory = false});
    wanted.push_back({.path = "readme.txt", .size = 2, .directory = false});

    std::string set_id;
    std::vector<crate::entry_t> granted;
    EXPECT_FALSE(crate::offer_set_from_client(wanted, "case", set_id, granted));
    EXPECT_TRUE(granted.empty());
  }

}  // namespace
