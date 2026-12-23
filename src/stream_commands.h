/**
 * @file src/stream_commands.h
 * @brief Global commands that run before and after a desktop stream.
 */
#pragma once

#include <memory>

#include "platform/common.h"
#include "rtsp.h"

namespace stream_commands {
  /**
   * @brief Run the configured stream-start commands.
   *
   * @param launch_session Client settings exposed to the commands as environment variables.
   * @return Zero on success, or an HTTP status code suitable for `/launch`.
   */
  int start(const std::shared_ptr<rtsp_stream::launch_session_t> &launch_session);

  /**
   * @brief Whether a desktop session has run its start commands and can be resumed or cancelled.
   */
  bool active();

  /**
   * @brief Run the undo commands for the active desktop session.
   */
  void stop();

  /**
   * @brief Reload global commands and their environment from the current configuration.
   */
  void refresh();

  /**
   * @brief Return a shutdown guard that undoes an active session's commands.
   */
  std::unique_ptr<platf::deinit_t> init();
}  // namespace stream_commands
