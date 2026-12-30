/**
 * @file src/platform/windows/ipc/display_settings_client.h
 * @brief Client helper to send display apply/revert commands to the helper process.
 */
#pragma once

#include <cstdint>
#include <string>

namespace platf::display_helper_client {
  // Send APPLY with JSON payload (SingleDisplayConfiguration) and wait for the
  // helper's result.
  bool send_apply_json(const std::string &json);

  // Change only one display's refresh rate. This does not alter session snapshots,
  // topology, resolution, HDR, or the helper's restore state.
  bool send_refresh_rate(const std::string &device_id, std::uint32_t numerator, std::uint32_t denominator);

  // Send REVERT.
  bool send_revert();

  // Fast, best-effort DISARM using only an already-connected cached pipe. It
  // never starts anonymous/named-pipe connection setup; lock acquisition and
  // send initiation use timeout_ms as their budget. Intended for stream-start
  // paths where helper activity must be stopped promptly.
  bool send_disarm_restore_fast(int timeout_ms);

  // Save the current OS display state to session_current (rotate current->previous) without applying config.
  bool send_snapshot_current(const std::string &json_payload = {});

  // Lightweight liveness probe; returns true if a Ping frame was sent.
  // This does not wait for a reply; it only validates a healthy send path.
  bool send_ping();

  // Fast liveness probe using only an already-connected cached pipe.
  bool send_ping_fast(int timeout_ms);

  // Reset the cached connection so the next send will reconnect.
  void reset_connection();

  // Reset helper-side persistence/state (best-effort)
  bool send_reset();
}  // namespace platf::display_helper_client
