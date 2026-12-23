/**
 * @file tests/unit/platform/windows/test_mic_reopen.cpp
 * @brief Test src/platform/windows/mic_reopen.h.
 */
#include "src/platform/windows/mic_reopen.h"

#include <chrono>
#include <gtest/gtest.h>

using namespace std::literals;
using platf::steam_audio::mic_reopen_t;

namespace {
  constexpr mic_reopen_t::time_point start {1h};
}  // namespace

TEST(MicReopenTest, ADeviceThatNeverStartsIsGivenUpOn) {
  mic_reopen_t reopen;
  auto now = start;
  for (const auto delay : {250ms, 500ms, 1000ms, 2000ms, 4000ms}) {
    EXPECT_EQ(reopen.failed(now), delay);
    now += delay;
  }
  EXPECT_FALSE(reopen.failed(now).has_value());
  EXPECT_FALSE(reopen.failed(now + 1h).has_value());
}

TEST(MicReopenTest, ADeviceThatDiesRightAfterStartingIsGivenUpOn) {
  mic_reopen_t reopen;
  auto now = start;
  for (int attempt = 0; attempt < mic_reopen_t::max_attempts; ++attempt) {
    reopen.started(now);
    now += 1s;
    const auto delay = reopen.failed(now);
    ASSERT_TRUE(delay.has_value());
    now += *delay;
  }
  reopen.started(now);
  EXPECT_FALSE(reopen.failed(now + 1s).has_value());
}

TEST(MicReopenTest, PlayingForAWhileRestoresTheAttempts) {
  mic_reopen_t reopen;
  auto now = start;
  while (const auto delay = reopen.failed(now)) {
    now += *delay;
  }

  reopen.started(now);
  EXPECT_EQ(reopen.failed(now + mic_reopen_t::settled), 250ms);
  EXPECT_EQ(reopen.failed(now + mic_reopen_t::settled + 250ms), 500ms);
}
