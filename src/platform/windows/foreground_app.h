/**
 * @file src/platform/windows/foreground_app.h
 * @brief Foreground window test for desktop streaming.
 */
#pragma once

#include <winsock2.h>
#include <windows.h>

namespace platf::foreground_app {

  /**
   * @brief Whether the foreground window covers the captured display.
   *
   * Cheap enough for the Cursor Sync sampling loop.
   */
  bool fullscreen_on_capture_display(const RECT &capture_rect);

}  // namespace platf::foreground_app
