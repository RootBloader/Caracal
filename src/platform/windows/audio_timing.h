/**
 * @file src/platform/windows/audio_timing.h
 * @brief Timing rules for WASAPI loopback capture, free of any Windows dependency.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstdint>

namespace platf::audio {

  /**
   * @brief Convert a WASAPI device period to a wait in whole milliseconds.
   *
   * A REFERENCE_TIME counts 100 ns units, 10,000 to the millisecond. The result
   * rounds up so the wait covers the whole period, and is never zero, because a
   * zero wait would spin the capture thread.
   *
   * @param device_period Device period in 100 ns units.
   * @return Milliseconds to wait, from 1 to 1000.
   */
  constexpr std::uint32_t device_period_ms(std::int64_t device_period) {
    return (std::uint32_t) std::clamp<std::int64_t>((device_period + 9999) / 10000, 1, 1000);
  }

  /**
   * @brief Decides how much silence stands in for a loopback endpoint that has gone quiet.
   *
   * WASAPI loopback delivers nothing at all while nothing plays, so a client that
   * wants continuous audio has to be sent silence instead. A wait that times out
   * doesn't prove the endpoint is quiet: the wait is one device period, and so is
   * the time between two buffers. Silence is therefore paid out by elapsed time, and
   * stays behind the clock by two periods (at least 20 ms) plus everything the
   * endpoint's buffer can hold. Audio that comes late, even a full buffer at once, is
   * then for a time no silence was written for, and the stream doesn't get ahead of
   * real time.
   *
   * That holds only when each time passed in was read before the queue was. Audio can
   * arrive between a look at an empty queue and a later clock reading, and silence paid
   * out up to that reading would cover the same time again.
   */
  class silence_clock_t {
  public:
    using time_point = std::chrono::steady_clock::time_point;  ///< Clock the elapsed time is measured with.

    /**
     * @brief Start with everything before `now` accounted for.
     *
     * @param sample_rate Capture rate in hertz.
     * @param device_period Device period in 100 ns units.
     * @param buffer_frames Frames the endpoint's buffer holds.
     * @param now Current time.
     */
    silence_clock_t(std::uint32_t sample_rate, std::int64_t device_period, std::uint32_t buffer_frames, time_point now):
        rate {sample_rate},
        margin {std::max<std::int64_t>(2 * device_period, 200000) * 100 + buffer_frames * nanoseconds_per_second / sample_rate},
        covered_until {now} {
    }

    /**
     * @brief Note that the endpoint delivered audio, which covers the time until it was read.
     *
     * @param read_at When the queue was read.
     */
    void captured(time_point read_at) {
      covered_until = read_at;
    }

    /**
     * @brief Take the silence that is due.
     *
     * @param read_at When the queue was read and found empty.
     * @param room Most frames the caller can store. Time beyond them is skipped, so a
     *             stalled capture thread doesn't come back with a backlog of silence.
     * @return Frames of silence to write; zero while audio may still be on its way.
     */
    std::uint32_t take(time_point read_at, std::uint32_t room) {
      const auto due_until = read_at - std::chrono::duration_cast<time_point::duration>(margin);
      const auto due = std::chrono::duration_cast<std::chrono::nanoseconds>(due_until - covered_until).count();
      if (due <= 0) {
        return 0;
      }
      if (due >= room * nanoseconds_per_second / rate) {
        covered_until = due_until;
        return room;
      }

      const auto frames = due * rate / nanoseconds_per_second;
      // Rounded up, so the fractions lost here can't add up to extra frames.
      covered_until += std::chrono::ceil<time_point::duration>(std::chrono::nanoseconds {(frames * nanoseconds_per_second + rate - 1) / rate});
      return (std::uint32_t) frames;
    }

  private:
    static constexpr std::int64_t nanoseconds_per_second = 1000000000;

    std::int64_t rate;
    std::chrono::nanoseconds margin;
    time_point covered_until;  ///< Audio, real or silent, exists up to here.
  };

}  // namespace platf::audio
