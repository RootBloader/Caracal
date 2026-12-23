/**
 * @file tests/unit/platform/windows/test_audio_timing.cpp
 * @brief Test src/platform/windows/audio_timing.h.
 */
#include "src/platform/windows/audio_timing.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>

using namespace std::literals;
using platf::audio::device_period_ms;
using platf::audio::silence_clock_t;

namespace {
  constexpr std::uint32_t rate = 48000;
  constexpr std::int64_t period = 100000;  // 10 ms in REFERENCE_TIME units
  constexpr std::uint32_t buffer = 1056;  // 22 ms, a usual size for a 10 ms period
  constexpr std::uint32_t room = 4800;

  std::int64_t frames_in(std::chrono::nanoseconds time) {
    return time.count() * rate / 1000000000;
  }
}  // namespace

TEST(AudioTimingTest, DevicePeriodIsConvertedToMilliseconds) {
  EXPECT_EQ(device_period_ms(100000), 10u);
  EXPECT_EQ(device_period_ms(30000), 3u);
}

TEST(AudioTimingTest, DevicePeriodRoundsUpAndIsNeverZero) {
  EXPECT_EQ(device_period_ms(101587), 11u);
  EXPECT_EQ(device_period_ms(26667), 3u);
  EXPECT_EQ(device_period_ms(1), 1u);
  EXPECT_EQ(device_period_ms(0), 1u);
  EXPECT_EQ(device_period_ms(-1), 1u);
}

TEST(AudioTimingTest, ALatePacketIsNotReplacedWithSilence) {
  const silence_clock_t::time_point start {1h};
  silence_clock_t silence {rate, period, buffer, start};

  // Each packet covers 10 ms and lands up to 9 ms late, so every wait times out first.
  for (int packet = 1; packet <= 100; ++packet) {
    const auto due = start + packet * 10ms;
    EXPECT_EQ(silence.take(due, room), 0u);
    EXPECT_EQ(silence.take(due + 8ms, room), 0u);
    silence.captured(due + 9ms);
  }
}

TEST(AudioTimingTest, AQuietEndpointGetsSilenceInRealTime) {
  const silence_clock_t::time_point start {1h};
  silence_clock_t silence {rate, period, buffer, start};

  std::int64_t written = 0;
  // An odd step, so the frame count never divides evenly.
  for (auto elapsed = 0ns; elapsed <= 10s; elapsed += 10333333ns) {
    written += silence.take(start + elapsed, room);
    EXPECT_LE(written, frames_in(elapsed));
    // Behind by two periods and the endpoint's buffer, and no further.
    EXPECT_GE(written, frames_in(elapsed - 43ms));
  }
}

TEST(AudioTimingTest, ReturningAudioDoesNotOverlapSilence) {
  const silence_clock_t::time_point start {1h};
  silence_clock_t silence {rate, period, buffer, start};

  std::int64_t written = 0;
  for (auto elapsed = 10ms; elapsed <= 500ms; elapsed += 10ms) {
    written += silence.take(start + elapsed, room);
  }
  // The first packet after the quiet spell holds the 10 ms that end at 510 ms.
  silence.captured(start + 510ms);
  written += frames_in(10ms);
  EXPECT_LE(written, frames_in(510ms));
  EXPECT_EQ(silence.take(start + 530ms, room), 0u);
}

TEST(AudioTimingTest, AFullBufferThatComesLateDoesNotPutTheStreamAhead) {
  constexpr std::uint32_t deep_buffer = 1920;  // 40 ms
  const silence_clock_t::time_point start {1h};
  silence_clock_t silence {rate, period, deep_buffer, start};

  // Twice a second, 40 ms of audio is held back and then comes all at once.
  std::int64_t written = 0;
  for (int tick = 1; tick <= 1000; ++tick) {
    const auto elapsed = tick * 10ms;
    const int phase = tick % 50;
    if (phase >= 1 && phase <= 3) {
      written += silence.take(start + elapsed, room);
    } else {
      written += frames_in(phase == 4 ? 40ms : 10ms);
      silence.captured(start + elapsed);
    }
    ASSERT_LE(written, frames_in(elapsed));
  }
}

TEST(AudioTimingTest, SilenceIsPaidOnlyUpToTheLastLookAtTheQueue) {
  const silence_clock_t::time_point start {1h};
  silence_clock_t silence {rate, period, buffer, start};

  // The queue is found empty at 10 ms, and the capture thread doesn't run again until
  // 110 ms. Audio that came in the meantime is still queued, so none of it is silence.
  auto read_too_late = silence;
  EXPECT_GT(read_too_late.take(start + 110ms, room), 0u);
  EXPECT_EQ(silence.take(start + 10ms, room), 0u);
}

TEST(AudioTimingTest, AStalledCaptureThreadDoesNotReturnABacklogOfSilence) {
  const silence_clock_t::time_point start {1h};
  silence_clock_t silence {rate, period, buffer, start};

  EXPECT_EQ(silence.take(start + 72h, room), room);
  EXPECT_EQ(silence.take(start + 72h, room), 0u);
  EXPECT_EQ(silence.take(start + 72h + 10ms, room), 480u);
}
