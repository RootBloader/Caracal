/**
 * @file tests/unit/platform/windows/test_color_profile_recovery.cpp
 * @brief Test src/platform/windows/color_profile_recovery.h.
 */
#include "src/platform/windows/color_profile_recovery.h"

#include <gtest/gtest.h>
#include <map>
#include <set>
#include <string>
#include <utility>

using namespace platf::color_profile_recovery;

namespace {
  const std::wstring DISPLAY = LR"(\\?\DISPLAY#ABC1234#1&2a&43&UID260#{e6f07b5f})";
  const std::wstring OURS = L"caracal-color-001122334455.icm";

  /**
   * @brief Windows' profile lists, held in memory.
   */
  struct fake_lists_t: profile_lists_t {
    static std::pair<bool, bool> key(const slot_t slot) {
      return {slot.extended, slot.system_wide};
    }

    bool display_active(const std::wstring &) override {
      return active;
    }

    std::optional<std::wstring> current(const std::wstring &, const slot_t slot) override {
      if (!slot.system_wide && !signed_in) {
        return std::nullopt;
      }
      return active ? defaults[key(slot)] : std::wstring {};
    }

    bool assign(const std::wstring &, const slot_t slot, const std::wstring &profile) override {
      if (!active || !writable) {
        return false;
      }
      defaults[key(slot)] = profile;
      return true;
    }

    void remove(const std::wstring &, const slot_t slot, const std::wstring &profile) override {
      ++removals;
      if (defaults[key(slot)] == profile) {
        defaults[key(slot)].clear();
      }
    }

    void uninstall(const std::wstring &profile) override {
      uninstalled.insert(profile);
    }

    std::map<std::pair<bool, bool>, std::wstring> defaults;
    std::set<std::wstring> uninstalled;
    bool active = true;
    bool signed_in = true;
    bool writable = true;
    int removals = 0;
  };

  loan_t loan(const slot_t slot = {}) {
    return {DISPLAY, slot, L"factory.icm", OURS};
  }
}  // namespace

TEST(ColorProfileRecovery, PutsThePreviousProfileBack) {
  fake_lists_t lists;
  lists.defaults[{false, true}] = OURS;
  EXPECT_EQ(give_back(lists, loan()), outcome_e::restored);
  EXPECT_EQ((lists.defaults[{false, true}]), L"factory.icm");
  EXPECT_TRUE(lists.uninstalled.contains(OURS));
}

TEST(ColorProfileRecovery, ClearsASlotThatHadNoProfile) {
  fake_lists_t lists;
  lists.defaults[{false, true}] = OURS;
  auto empty = loan();
  empty.previous.clear();
  EXPECT_EQ(give_back(lists, empty), outcome_e::restored);
  EXPECT_EQ((lists.defaults[{false, true}]), L"");
}

// 2.4.8 read an unplugged display as a default somebody had changed, dropped
// the record, and left its own profile on the display for good.
TEST(ColorProfileRecovery, KeepsTheRecordWhileTheDisplayIsGone) {
  fake_lists_t lists;
  lists.defaults[{false, true}] = OURS;
  lists.active = false;
  EXPECT_EQ(give_back(lists, loan()), outcome_e::kept);
  EXPECT_EQ(lists.removals, 0);
  EXPECT_TRUE(lists.uninstalled.empty());

  lists.active = true;
  EXPECT_EQ(give_back(lists, loan()), outcome_e::restored);
  EXPECT_EQ((lists.defaults[{false, true}]), L"factory.icm");
}

TEST(ColorProfileRecovery, KeepsTheRecordWhileNobodyIsSignedIn) {
  fake_lists_t lists;
  lists.defaults[{true, false}] = OURS;
  lists.signed_in = false;
  EXPECT_EQ(give_back(lists, loan({true, false})), outcome_e::kept);
  EXPECT_EQ((lists.defaults[{true, false}]), OURS);
}

TEST(ColorProfileRecovery, KeepsTheRecordWhenTheRestoreFails) {
  fake_lists_t lists;
  lists.defaults[{false, true}] = OURS;
  lists.writable = false;
  EXPECT_EQ(give_back(lists, loan()), outcome_e::kept);
  EXPECT_EQ((lists.defaults[{false, true}]), OURS);
}

TEST(ColorProfileRecovery, LeavesAProfileSomeoneChose) {
  fake_lists_t lists;
  lists.defaults[{false, true}] = L"calibrated.icm";
  EXPECT_EQ(give_back(lists, loan()), outcome_e::changed_since);
  EXPECT_EQ((lists.defaults[{false, true}]), L"calibrated.icm");
}

TEST(ColorProfileRecovery, RemovesOnlyItsOwnStrays) {
  fake_lists_t lists;
  lists.defaults[{false, true}] = OURS;
  lists.defaults[{true, false}] = OURS;
  lists.defaults[{true, true}] = L"calibrated.icm";
  EXPECT_EQ(remove_strays(lists, DISPLAY), 2);
  EXPECT_EQ((lists.defaults[{false, true}]), L"");
  EXPECT_EQ((lists.defaults[{true, false}]), L"");
  EXPECT_EQ((lists.defaults[{true, true}]), L"calibrated.icm");
  EXPECT_EQ(remove_strays(lists, DISPLAY), 0);
}

TEST(ColorProfileRecovery, RecognizesADisplayThatCameBack) {
  EXPECT_EQ(stable_display_key(DISPLAY), stable_display_key(LR"(\\?\DISPLAY#ABC1234#1&2a&58&UID260#{e6f07b5f})"));
  EXPECT_NE(stable_display_key(DISPLAY), stable_display_key(LR"(\\?\DISPLAY#ABC1234#1&2a&43&UID264#{e6f07b5f})"));
  EXPECT_NE(stable_display_key(DISPLAY), stable_display_key(LR"(\\?\DISPLAY#XYZ9999#1&2a&43&UID260#{e6f07b5f})"));
  EXPECT_EQ(stable_display_key(L"no separators"), L"no separators");
}
