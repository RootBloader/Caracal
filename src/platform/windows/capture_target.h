/**
 * @file src/platform/windows/capture_target.h
 * @brief Which playback endpoint a stream captures, free of any Windows dependency.
 */
#pragma once

// standard includes
#include <functional>
#include <string>

namespace platf::audio {

  /**
   * @brief The endpoint to capture, and what to do when Windows' default device changes.
   */
  struct capture_target_t {
    std::string sink;  ///< Sink that was chosen; empty when none was.
    std::wstring device_id;  ///< Its endpoint; empty to capture the default device.

    /**
     * @brief Whether capture goes wherever the default device goes.
     *
     * @return `true` without a chosen sink, and while the chosen one is missing.
     */
    bool follows_default() const {
      return device_id.empty();
    }

    /**
     * @brief Whether a sink was chosen that isn't there.
     *
     * @return `true` when the default device is only standing in for it.
     */
    bool missing() const {
      return !sink.empty() && device_id.empty();
    }
  };

  /**
   * @brief Pick the endpoint to capture.
   *
   * The sink that audio was routed to comes first, whichever stream routed it. Only the
   * first of several streams does, and the others would hear nothing anywhere else.
   *
   * @param assigned Sink that was made the default device; empty when the default was kept.
   * @param configured Sink named in the configuration; empty when there is none.
   * @param find Finds a sink's endpoint ID, or returns an empty one when it isn't active.
   * @return What to capture.
   */
  inline capture_target_t capture_target(const std::string &assigned, const std::string &configured, const std::function<std::wstring(const std::string &sink)> &find) {
    const auto &sink = assigned.empty() ? configured : assigned;
    return {sink, sink.empty() ? std::wstring {} : find(sink)};
  }

}  // namespace platf::audio
