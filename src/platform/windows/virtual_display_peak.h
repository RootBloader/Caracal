/**
 * @file src/platform/windows/virtual_display_peak.h
 * @brief The HDR peak a virtual display reports to Windows.
 */
#pragma once

#include <algorithm>
#include <cstdint>

#include <virtual_display/driver/control_protocol.h>

namespace VDISPLAY {

  /**
   * @brief The peak to create a virtual display with.
   *
   * The driver refuses to create a display outside its range, so the client's
   * number is clamped to it.
   *
   * @param client_nits What the client asked for, 0 when it didn't ask.
   */
  constexpr std::uint32_t hdr_peak_nits_for_client(const std::uint32_t client_nits) {
    namespace driver = virtual_display::driver;
    if (client_nits == 0) {
      return driver::kDefaultHdrMaxLuminanceNits;
    }
    return std::clamp(client_nits, driver::kMinHdrMaxLuminanceNits, driver::kMaxHdrMaxLuminanceNits);
  }

}  // namespace VDISPLAY
