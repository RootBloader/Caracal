/**
 * @file src/platform/windows/display_helper_integration.h
 * @brief High-level wrappers to use the display helper from Sunshine start/stop events.
 */
#pragma once

#include "src/config.h"
#include "src/display_helper_builder.h"
#include "src/rtsp.h"

#include <display_device/types.h>
#include <chrono>
#include <optional>
#include <vector>

namespace display_helper_integration {
  // Launch the helper (if needed) and process the provided builder request.
  // Returns true if the helper accepted the command; false to allow fallback.
  bool apply(const DisplayApplyRequest &request);

  // Retry a deferred APPLY request once a user session is available.
  bool apply_pending_if_ready();

  // Clear any deferred APPLY request (used when sessions end).
  void clear_pending_apply();

  // Launch the helper (if needed) and send REVERT.
  // Returns true if the helper accepted the command; false to allow fallback.
  bool revert();

  // Attempt to cancel any pending restore/revert requests on a running helper.
  // Returns true if a DISARM command was sent successfully.
  bool disarm_pending_restore();

  // Request the helper to reset its persistence/state.
  bool reset_persistence();

  // Ask the helper to capture the current display snapshot without applying changes.
  bool snapshot_current_display_state();

  // Enumerate display devices via helper (or return nullopt on failure).
  std::optional<display_device::EnumeratedDeviceList> enumerate_devices(
    display_device::DeviceEnumerationDetail detail = display_device::DeviceEnumerationDetail::Minimal
  );

  // Capture the currently active topology before applying changes.
  std::optional<std::vector<std::vector<std::string>>> capture_current_topology();

  // Returns milliseconds since the last successful display-helper APPLY completed.
  // Returns a very large value if no apply has ever been performed.
  int64_t ms_since_last_apply();

  // Ping the display helper every 10 s for as long as the host runs. The helper
  // reads 30 s of silence as the host having died and, two minutes after that,
  // restores the displays it had before the stream. No-op if already running.
  void start_heartbeat();

  // Stop the heartbeat thread. Call before the host tears down at exit.
  void stop_heartbeat();

}  // namespace display_helper_integration
