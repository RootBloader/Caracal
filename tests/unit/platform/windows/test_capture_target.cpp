/**
 * @file tests/unit/platform/windows/test_capture_target.cpp
 * @brief Test src/platform/windows/capture_target.h.
 */
#include "src/platform/windows/capture_target.h"

#include <gtest/gtest.h>
#include <string>

using platf::audio::capture_target;

namespace {
  /**
   * @brief Finds every sink but the unplugged one.
   */
  std::wstring find(const std::string &sink) {
    return sink == "unplugged" ? L"" : L"id of " + std::wstring(sink.begin(), sink.end());
  }
}  // namespace

TEST(CaptureTargetTest, WithoutAChosenSinkTheDefaultDeviceIsFollowed) {
  const auto target = capture_target("", "", find);
  EXPECT_TRUE(target.follows_default());
  EXPECT_FALSE(target.missing());
}

TEST(CaptureTargetTest, AChosenSinkIsCapturedWhateverTheDefaultIs) {
  for (const auto &target : {capture_target("virtual", "", find), capture_target("", "virtual", find)}) {
    EXPECT_EQ(target.device_id, L"id of virtual");
    EXPECT_FALSE(target.follows_default());
    EXPECT_FALSE(target.missing());
  }
}

TEST(CaptureTargetTest, EveryStreamCapturesTheSinkAudioWasRoutedTo) {
  EXPECT_EQ(capture_target("virtual", "speakers", find).device_id, L"id of virtual");
}

TEST(CaptureTargetTest, AMissingSinkFallsBackToTheDefaultDevice) {
  const auto target = capture_target("unplugged", "speakers", find);
  EXPECT_TRUE(target.follows_default());
  EXPECT_TRUE(target.missing());
  EXPECT_EQ(target.sink, "unplugged");
}
