/**
 * @file tests/unit/platform/windows/test_default_roles.cpp
 * @brief Test src/platform/windows/default_roles.h.
 */
#include "src/platform/windows/default_roles.h"

#include <gtest/gtest.h>
#include <optional>
#include <set>
#include <string>
#include <utility>

using namespace platf::audio;

namespace {
  /**
   * @brief Windows' default devices, held in memory.
   */
  struct fake_roles_t: default_roles_t {
    explicit fake_roles_t(role_ids_t ids):
        ids {std::move(ids)} {
    }

    std::wstring current(const std::size_t role) override {
      return service_down ? std::wstring {} : ids[role];
    }

    bool assign(const std::size_t role, const std::wstring &id) override {
      ++assignments;
      if (!available(id)) {
        return false;
      }
      ids[role] = id;
      return true;
    }

    bool available(const std::wstring &id) override {
      return !service_down && !unplugged.contains(id);
    }

    role_ids_t ids;
    std::set<std::wstring> unplugged;
    bool service_down = false;
    int assignments = 0;
  };

  /**
   * @brief The record that would survive a crash.
   */
  struct fake_record_t: role_record_t {
    std::optional<role_loan_t> load() override {
      return readable ? std::optional {loan} : std::nullopt;
    }

    bool save(const role_loan_t &saved) override {
      ++saves;
      if (writable) {
        loan = saved;
      }
      return writable;
    }

    void clear() override {
      loan = {};
    }

    role_loan_t loan;
    int saves = 0;
    bool readable = true;
    bool writable = true;
  };

  /**
   * @brief The unwanted device, and how the roles follow it when it's hidden and shown.
   */
  struct fake_visibility_t: device_visibility_t {
    fake_visibility_t(fake_roles_t &roles, role_ids_t without):
        roles {roles},
        with {roles.ids},
        without {std::move(without)} {
    }

    std::optional<bool> visible() override {
      return recorded && present ? std::optional {shown} : std::nullopt;
    }

    bool set_visible(const bool visible) override {
      ++calls;
      if (visible ? failing_shows > 0 : hide_fails) {
        failing_shows -= visible;
        return false;
      }
      recorded_when_hidden = visible ? recorded_when_hidden : recorded;
      shown = visible;
      // Windows takes the device back as soon as it can see it again.
      roles.ids = visible ? with : without;
      return true;
    }

    bool record() override {
      recorded = recorded || writable;
      return writable;
    }

    void clear() override {
      recorded = false;
    }

    void wait() override {
      ++waits;
    }

    fake_roles_t &roles;
    role_ids_t with;
    role_ids_t without;
    bool shown = true;
    bool present = true;
    bool recorded = false;
    bool recorded_when_hidden = false;
    bool writable = true;
    bool hide_fails = false;
    int failing_shows = 0;
    int calls = 0;
    int waits = 0;
  };

  const std::wstring borrowed = L"virtual";
  const role_ids_t all_borrowed {borrowed, borrowed, borrowed};
  const role_ids_t separate {L"desk", L"desk", L"headset"};
}  // namespace

TEST(DefaultRolesTest, EachRoleGetsItsOwnDeviceBack) {
  fake_roles_t roles {all_borrowed};
  EXPECT_EQ(restore_roles(roles, separate, borrowed).count, 3u);
  EXPECT_EQ(roles.ids, separate);
}

TEST(DefaultRolesTest, ARoleChangedSinceIsLeftAlone) {
  fake_roles_t roles {{borrowed, L"speakers", borrowed}};
  EXPECT_EQ(restore_roles(roles, separate, borrowed).count, 2u);
  EXPECT_EQ(roles.ids, (role_ids_t {L"desk", L"speakers", L"headset"}));
}

TEST(DefaultRolesTest, EachRoleIsReadAndAssignedSeparately) {
  fake_roles_t roles {separate};
  EXPECT_EQ(read_roles(roles), separate);

  // Installing a driver can make Windows switch to the new device.
  roles.ids = {L"new", L"new", L"headset"};
  assign_roles(roles, separate);
  EXPECT_EQ(roles.ids, separate);
  EXPECT_EQ(roles.assignments, 2);
}

TEST(DefaultRolesTest, OnlyRolesOnTheUnwantedDeviceAreMovedOffIt) {
  fake_roles_t roles {{borrowed, borrowed, L"headset"}};
  fake_visibility_t device {roles, {L"desk", L"desk", L"headset"}};
  EXPECT_TRUE(move_roles_off(roles, borrowed, device));
  EXPECT_EQ(roles.ids, separate);
}

TEST(DefaultRolesTest, TheOnlyDeviceKeepsItsRoles) {
  fake_roles_t roles {all_borrowed};
  fake_visibility_t device {roles, {}};
  EXPECT_FALSE(move_roles_off(roles, borrowed, device));
  EXPECT_EQ(roles.ids, all_borrowed);
}

TEST(DefaultRolesTest, ADeviceWithNoRolesIsNeverHidden) {
  fake_roles_t roles {separate};
  fake_visibility_t device {roles, {}};
  EXPECT_FALSE(move_roles_off(roles, borrowed, device));
  EXPECT_EQ(device.calls, 0);
  EXPECT_FALSE(device.recorded);
}

TEST(HiddenDeviceTest, ItIsRecordedBeforeItIsHidden) {
  fake_roles_t roles {all_borrowed};
  fake_visibility_t device {roles, separate};
  EXPECT_TRUE(move_roles_off(roles, borrowed, device));
  EXPECT_TRUE(device.recorded_when_hidden);
  EXPECT_TRUE(device.shown);
  EXPECT_FALSE(device.recorded);
  EXPECT_EQ(device.waits, 0);
}

TEST(HiddenDeviceTest, ItIsNotHiddenWithoutARecord) {
  fake_roles_t roles {all_borrowed};
  fake_visibility_t device {roles, separate};
  device.writable = false;
  EXPECT_FALSE(move_roles_off(roles, borrowed, device));
  EXPECT_EQ(device.calls, 0);
  EXPECT_EQ(roles.ids, all_borrowed);
}

TEST(HiddenDeviceTest, ShowingItIsTriedAgain) {
  fake_roles_t roles {all_borrowed};
  fake_visibility_t device {roles, separate};
  device.failing_shows = show_attempts - 1;
  EXPECT_TRUE(move_roles_off(roles, borrowed, device));
  EXPECT_TRUE(device.shown);
  EXPECT_FALSE(device.recorded);
  EXPECT_EQ(device.waits, show_attempts - 1);
  EXPECT_EQ(roles.ids, separate);
}

TEST(HiddenDeviceTest, TheNextStartShowsItWhenEveryAttemptFails) {
  fake_roles_t roles {all_borrowed};
  fake_visibility_t device {roles, separate};
  device.failing_shows = show_attempts;
  EXPECT_FALSE(move_roles_off(roles, borrowed, device));
  EXPECT_FALSE(device.shown);
  EXPECT_TRUE(device.recorded);

  EXPECT_TRUE(show_if_left_hidden(device));
  EXPECT_TRUE(device.shown);
  EXPECT_FALSE(device.recorded);
}

TEST(HiddenDeviceTest, ItIsShownEvenIfHidingItReportedAFailure) {
  fake_roles_t roles {all_borrowed};
  fake_visibility_t device {roles, separate};
  device.hide_fails = true;
  EXPECT_FALSE(move_roles_off(roles, borrowed, device));
  EXPECT_EQ(device.calls, 2);
  EXPECT_FALSE(device.recorded);
}

TEST(HiddenDeviceTest, ItStaysRecordedWhileItCannotBeShown) {
  fake_roles_t roles {separate};
  fake_visibility_t device {roles, separate};
  device.shown = false;
  device.recorded = true;
  device.failing_shows = show_attempts;
  EXPECT_FALSE(show_if_left_hidden(device));
  EXPECT_TRUE(device.recorded);

  // Its driver is being installed again, for example.
  device.present = false;
  EXPECT_TRUE(show_if_left_hidden(device));
  EXPECT_TRUE(device.recorded);
}

TEST(HiddenDeviceTest, ADeviceDisabledByHandIsLeftAlone) {
  fake_roles_t roles {separate};
  fake_visibility_t device {roles, separate};
  device.shown = false;
  EXPECT_TRUE(show_if_left_hidden(device));
  EXPECT_FALSE(device.shown);
  EXPECT_EQ(device.calls, 0);
}

TEST(HiddenDeviceTest, ARecordOfAVisibleDeviceIsDropped) {
  fake_roles_t roles {separate};
  fake_visibility_t device {roles, separate};
  device.recorded = true;
  EXPECT_TRUE(show_if_left_hidden(device));
  EXPECT_FALSE(device.recorded);
  EXPECT_EQ(device.calls, 0);
}

TEST(DefaultRolesTest, ADeviceThatIsGoneIsStillOwed) {
  fake_roles_t roles {all_borrowed};
  roles.unplugged = {L"headset"};
  const auto restored = restore_roles(roles, separate, borrowed);
  EXPECT_EQ(restored.count, 2u);
  EXPECT_EQ(restored.pending, (role_ids_t {L"", L"", L"headset"}));
  EXPECT_EQ(roles.ids, (role_ids_t {L"desk", L"desk", borrowed}));
}

TEST(DefaultRolesTest, ARoleThatHadNoDeviceIsLeftAlone) {
  fake_roles_t roles {all_borrowed};
  EXPECT_EQ(restore_roles(roles, {L"desk", L"", L"desk"}, borrowed).count, 2u);
  EXPECT_EQ(roles.ids, (role_ids_t {L"desk", borrowed, L"desk"}));
}

TEST(DefaultRolesTest, APlaybackRoleWhoseDeviceIsGoneSharesTheConsoleDevice) {
  fake_roles_t roles {all_borrowed};
  roles.unplugged = {L"headset"};
  const auto restored = restore_or_share_roles(roles, separate, borrowed);
  EXPECT_EQ(roles.ids, (role_ids_t {L"desk", L"desk", L"desk"}));
  EXPECT_EQ(restored.ids, roles.ids);
  EXPECT_EQ(restored.pending, (role_ids_t {L"", L"", L"headset"}));
}

TEST(DefaultRolesTest, PlaybackSharesWhicheverDeviceIsLeft) {
  fake_roles_t roles {all_borrowed};
  roles.unplugged = {L"desk"};
  restore_or_share_roles(roles, separate, borrowed);
  EXPECT_EQ(roles.ids, (role_ids_t {L"headset", L"headset", L"headset"}));

  // One picked during the stream counts too.
  roles.ids = {L"studio", borrowed, borrowed};
  roles.unplugged = {L"desk", L"headset"};
  restore_or_share_roles(roles, separate, borrowed);
  EXPECT_EQ(roles.ids, (role_ids_t {L"studio", L"studio", L"studio"}));
}

TEST(DefaultRolesTest, PlaybackWithNoDeviceLeftIsReported) {
  fake_roles_t roles {all_borrowed};
  roles.unplugged = {L"desk", L"headset"};
  const auto restored = restore_or_share_roles(roles, separate, borrowed);
  EXPECT_EQ(restored.ids, role_ids_t {});
  EXPECT_EQ(restored.count, 0u);
  EXPECT_EQ(roles.ids, all_borrowed);
}

TEST(DefaultRolesTest, APlaybackRoleThatHadTheDeviceBeforeKeepsIt) {
  fake_roles_t roles {all_borrowed};
  restore_or_share_roles(roles, {L"desk", L"desk", borrowed}, borrowed);
  EXPECT_EQ(roles.ids, (role_ids_t {L"desk", L"desk", borrowed}));
}

TEST(RoleTakeoverTest, EveryRoleIsBorrowedAndGivenBack) {
  fake_roles_t roles {separate};
  fake_record_t record;
  role_takeover_t takeover;

  EXPECT_EQ(takeover.join(roles, borrowed, record), 3u);
  EXPECT_EQ(roles.ids, all_borrowed);
  EXPECT_EQ(record.loan.previous, separate);
  EXPECT_EQ(record.loan.applied, borrowed);

  EXPECT_EQ(takeover.leave(roles, record).count, 3u);
  EXPECT_EQ(roles.ids, separate);
  EXPECT_TRUE(record.loan.applied.empty());
}

TEST(RoleTakeoverTest, ConcurrentStreamsNeverSaveTheBorrowedDevice) {
  fake_roles_t roles {separate};
  fake_record_t record;
  role_takeover_t takeover;

  takeover.join(roles, borrowed, record);
  EXPECT_EQ(takeover.join(roles, borrowed, record), 0u);
  EXPECT_EQ(record.saves, 1);
  EXPECT_EQ(record.loan.previous, separate);

  EXPECT_EQ(takeover.leave(roles, record).count, 0u);
  EXPECT_EQ(roles.ids, all_borrowed);
  EXPECT_EQ(takeover.leave(roles, record).count, 3u);
  EXPECT_EQ(roles.ids, separate);
}

TEST(RoleTakeoverTest, ASecondStreamDoesNotUndoAChangeMadeDuringTheFirst) {
  fake_roles_t roles {separate};
  fake_record_t record;
  role_takeover_t takeover;

  takeover.join(roles, borrowed, record);
  roles.ids[2] = L"studio";
  takeover.join(roles, borrowed, record);
  EXPECT_EQ(roles.ids[2], L"studio");

  takeover.leave(roles, record);
  takeover.leave(roles, record);
  EXPECT_EQ(roles.ids, (role_ids_t {L"desk", L"desk", L"studio"}));
}

TEST(RoleTakeoverTest, NothingHappensWhenTheDeviceHasEveryRoleAlready) {
  fake_roles_t roles {all_borrowed};
  fake_record_t record;
  role_takeover_t takeover;

  takeover.join(roles, borrowed, record);
  takeover.leave(roles, record);
  EXPECT_EQ(roles.ids, all_borrowed);
  EXPECT_EQ(roles.assignments, 0);
  EXPECT_EQ(record.saves, 0);
}

TEST(RoleTakeoverTest, ARoleTheDeviceAlreadyHadStaysWithIt) {
  fake_roles_t roles {{L"desk", L"desk", borrowed}};
  fake_record_t record;
  role_takeover_t takeover;

  EXPECT_EQ(takeover.join(roles, borrowed, record), 2u);
  EXPECT_EQ(takeover.leave(roles, record).count, 2u);
  EXPECT_EQ(roles.ids, (role_ids_t {L"desk", L"desk", borrowed}));
}

TEST(RoleTakeoverTest, NothingIsBorrowedWithoutARecordToUndoItWith) {
  fake_roles_t roles {separate};
  fake_record_t record;
  record.writable = false;
  role_takeover_t takeover;

  EXPECT_EQ(takeover.join(roles, borrowed, record), 0u);
  EXPECT_EQ(roles.ids, separate);
  EXPECT_EQ(takeover.leave(roles, record).count, 0u);
  EXPECT_EQ(roles.assignments, 0);
}

TEST(RoleTakeoverTest, TheNextStreamSavesTheDevicesAgain) {
  fake_roles_t roles {separate};
  fake_record_t record;
  role_takeover_t takeover;

  takeover.join(roles, borrowed, record);
  takeover.leave(roles, record);
  const role_ids_t changed {L"studio", L"studio", L"studio"};
  roles.ids = changed;
  takeover.join(roles, borrowed, record);
  EXPECT_EQ(record.loan.previous, changed);
  takeover.leave(roles, record);
  EXPECT_EQ(roles.ids, changed);
}

TEST(RoleTakeoverTest, ADeviceThatIsGoneComesBackAfterALaterStream) {
  fake_roles_t roles {separate};
  fake_record_t record;
  role_takeover_t takeover;

  takeover.join(roles, borrowed, record);
  roles.unplugged = {L"headset"};
  EXPECT_EQ(takeover.leave(roles, record).count, 2u);
  EXPECT_EQ(roles.ids, (role_ids_t {L"desk", L"desk", borrowed}));
  EXPECT_EQ(record.loan.previous, (role_ids_t {L"", L"", L"headset"}));

  // Still away for the whole of the next stream.
  takeover.join(roles, borrowed, record);
  EXPECT_EQ(record.loan.previous, separate);
  takeover.leave(roles, record);
  EXPECT_EQ(record.loan.previous, (role_ids_t {L"", L"", L"headset"}));

  takeover.join(roles, borrowed, record);
  roles.unplugged.clear();
  takeover.leave(roles, record);
  EXPECT_EQ(roles.ids, separate);
  EXPECT_TRUE(record.loan.applied.empty());
}

TEST(RoleTakeoverTest, NothingIsForgottenWhileTheAudioServiceIsDown) {
  fake_roles_t roles {separate};
  fake_record_t record;
  role_takeover_t takeover;

  takeover.join(roles, borrowed, record);
  roles.service_down = true;
  EXPECT_EQ(takeover.leave(roles, record).count, 0u);
  EXPECT_EQ(record.loan.previous, separate);
  EXPECT_EQ(record.loan.applied, borrowed);

  // What the next start does with the record.
  roles.service_down = false;
  EXPECT_EQ(settle_roles(roles, *record.load(), record).count, 3u);
  EXPECT_EQ(roles.ids, separate);
  EXPECT_TRUE(record.loan.applied.empty());
}

TEST(RoleTakeoverTest, ARecordFromAnEarlierRunIsCarriedOver) {
  // Communications is still borrowed. The other two have been given a new device since.
  fake_roles_t roles {{L"studio", L"studio", borrowed}};
  fake_record_t record;
  record.loan = {separate, borrowed};
  role_takeover_t takeover;

  EXPECT_EQ(takeover.join(roles, borrowed, record), 2u);
  EXPECT_EQ(record.loan.previous, (role_ids_t {L"studio", L"studio", L"headset"}));
  EXPECT_EQ(takeover.leave(roles, record).count, 3u);
  EXPECT_EQ(roles.ids, (role_ids_t {L"studio", L"studio", L"headset"}));
}

TEST(RoleTakeoverTest, ARoleWithoutAKnownDeviceIsNotBorrowed) {
  const role_ids_t unread {L"desk", L"desk", L""};
  fake_roles_t roles {unread};
  fake_record_t record;
  role_takeover_t takeover;

  EXPECT_EQ(takeover.join(roles, borrowed, record), 2u);
  EXPECT_EQ(takeover.leave(roles, record).count, 2u);
  EXPECT_EQ(roles.ids, unread);
}

TEST(RoleTakeoverTest, NothingIsForgottenWhileTheBorrowedDeviceIsGone) {
  fake_roles_t roles {separate};
  fake_record_t record;
  role_takeover_t takeover;

  // Windows moves the roles to a device that's left, and nobody chose it.
  takeover.join(roles, borrowed, record);
  roles.unplugged = {borrowed};
  roles.ids = {L"desk", L"desk", L"desk"};
  takeover.leave(roles, record);
  EXPECT_EQ(roles.ids, (role_ids_t {L"desk", L"desk", L"desk"}));
  EXPECT_EQ(record.loan.previous, separate);

  // Nor does a start without the device settle anything.
  settle_roles(roles, *record.load(), record);
  EXPECT_EQ(record.loan.previous, separate);
  EXPECT_EQ(record.saves, 1);

  // Windows hands the roles back when the device returns.
  roles.unplugged.clear();
  roles.ids = all_borrowed;
  takeover.join(roles, borrowed, record);
  EXPECT_EQ(takeover.leave(roles, record).count, 3u);
  EXPECT_EQ(roles.ids, separate);
  EXPECT_TRUE(record.loan.applied.empty());
}

TEST(RoleTakeoverTest, ARecordThatCannotBeReadIsNotOverwritten) {
  const role_ids_t mixed {L"studio", L"studio", borrowed};
  fake_roles_t roles {mixed};
  fake_record_t record;
  record.loan = {separate, borrowed};
  record.readable = false;
  role_takeover_t takeover;

  EXPECT_EQ(takeover.join(roles, borrowed, record), 0u);
  EXPECT_EQ(takeover.leave(roles, record).count, 0u);
  EXPECT_EQ(roles.ids, mixed);
  EXPECT_EQ(record.loan.previous, separate);
  EXPECT_EQ(record.loan.applied, borrowed);
}

TEST(RoleTakeoverTest, ARecordOutlivesANewIdForTheBorrowedDevice) {
  // The driver was installed again, and Windows moved the roles to the new endpoint.
  fake_roles_t roles {all_borrowed};
  fake_record_t record;
  record.loan = {separate, L"virtual, installed before"};
  role_takeover_t takeover;

  EXPECT_EQ(takeover.join(roles, borrowed, record), 0u);
  EXPECT_EQ(record.loan.previous, separate);
  EXPECT_EQ(record.loan.applied, borrowed);
  EXPECT_EQ(takeover.leave(roles, record).count, 3u);
  EXPECT_EQ(roles.ids, separate);
}
