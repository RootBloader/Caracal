/**
 * @file src/platform/windows/mic_reopen.h
 * @brief When to reopen a microphone device that failed, free of any Windows dependency.
 */
#pragma once

// standard includes
#include <chrono>
#include <optional>

namespace platf::steam_audio {

  /**
   * @brief Bounds the attempts to reopen a device that wouldn't start or went away.
   *
   * Restarting the Windows audio service or the device's driver takes a few seconds, so
   * the delays double from a quarter of a second to four. A device that plays for a while
   * earns its attempts back. One that starts and dies straight away doesn't, or it would
   * be reopened for the rest of the stream.
   */
  class mic_reopen_t {
  public:
    using time_point = std::chrono::steady_clock::time_point;  ///< Clock the device is timed with.

    static constexpr int max_attempts = 5;  ///< Reopens before giving up, 7.75 seconds in all.
    static constexpr std::chrono::milliseconds first_delay {250};  ///< Delay before the first reopen.
    static constexpr std::chrono::seconds settled {10};  ///< Playing for this long restores every attempt.

    /**
     * @brief Note that the device started.
     *
     * @param now Current time.
     */
    void started(time_point now) {
      started_at = now;
    }

    /**
     * @brief Note that the device failed, and ask what to do about it.
     *
     * @param now Current time.
     * @return How long to wait before reopening it, or nothing to give up.
     */
    std::optional<std::chrono::milliseconds> failed(time_point now) {
      if (started_at && now - *started_at >= settled) {
        attempts = 0;
      }
      started_at.reset();

      if (attempts >= max_attempts) {
        return std::nullopt;
      }
      return first_delay * (1 << attempts++);
    }

  private:
    std::optional<time_point> started_at;
    int attempts = 0;
  };

}  // namespace platf::steam_audio
