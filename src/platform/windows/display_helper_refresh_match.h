/**
 * @file src/platform/windows/display_helper_refresh_match.h
 * @brief The refresh-rate comparison the display helper verifies with.
 *
 * Verification has to agree with the layer that applied the mode. libdisplaydevice
 * decides a mode took using win_utils::fuzzyCompareRefreshRates, so anything
 * checking afterwards that the display is in the requested state has to use the
 * same window, and this header is the only place the helper gets it from.
 *
 * The failure this exists to prevent: ask the virtual display driver for 60 and it
 * realises the NTSC rate 59.94. setDisplayModes accepts that. A stricter check --
 * the 1e-4 relative tolerance the helper used to carry, which is 0.006 Hz at
 * 60 -- rejects it, so the mode staircase fails every rung while capture stays
 * gated, and that outlasts the 10 s no-video timeout in every Moonlight client.
 *
 * Keeping it shared with libdisplaydevice prevents a helper-only tolerance from
 * silently deciding whether streams start.
 */
#pragma once

#ifdef _WIN32

  // standard includes
  #include <cmath>
  #include <limits>
  #include <variant>

  // lib includes
  // Note: win_api_utils.h reaches windows.h, so in a translation unit that also
  // uses winsock2 this header has to come after whatever includes winsock2.h
  // first. It does not force the ordering itself, because the two consumers
  // disagree about which arrives first and forcing it here only moves the warning.
  #include <display_device/types.h>
  #include <display_device/windows/win_api_utils.h>

namespace display_helper {

  namespace detail {
    /**
     * @brief Denominator used when a refresh rate arrives as a double rather than a ratio.
     *
     * fuzzyCompareRefreshRates takes Rationals. A double has to be widened into one to
     * reach it, and 1/1000 Hz of rounding is three orders of magnitude below the 0.9 Hz
     * window it compares against, so the conversion cannot change a verdict.
     */
    inline constexpr unsigned int REFRESH_RATE_SCALE = 1000u;

    /**
     * @brief Widen a refresh rate into the Rational form fuzzyCompareRefreshRates takes.
     * @param value Refresh rate held either as a ratio or as a double.
     * @return The value as a Rational, or a zero denominator when it cannot be represented.
     *
     * A zero denominator is what fuzzyCompareRefreshRates already treats as "not
     * comparable", so an unrepresentable value fails the comparison rather than
     * silently matching.
     */
    [[nodiscard]] inline display_device::Rational to_rational(const display_device::FloatingPoint &value) {
      if (std::holds_alternative<display_device::Rational>(value)) {
        return std::get<display_device::Rational>(value);
      }

      const double raw {std::get<double>(value)};
      if (!std::isfinite(raw) || raw < 0.0) {
        return {0u, 0u};
      }

      const double scaled {std::round(raw * static_cast<double>(REFRESH_RATE_SCALE))};
      if (scaled > static_cast<double>(std::numeric_limits<unsigned int>::max())) {
        return {0u, 0u};
      }

      return {static_cast<unsigned int>(scaled), REFRESH_RATE_SCALE};
    }
  }  // namespace detail

  /**
   * @brief Whether an applied refresh rate counts as the one that was requested.
   * @param desired Refresh rate the configuration asked for.
   * @param actual Refresh rate the display reports after the mode was applied.
   * @return True when libdisplaydevice would consider the two the same rate.
   *
   * @examples
   * const bool took = refresh_rate_matches(display_device::Rational {60, 1},
   *                                        display_device::Rational {5994, 100});
   * @examples_end
   */
  [[nodiscard]] inline bool refresh_rate_matches(const display_device::FloatingPoint &desired, const display_device::FloatingPoint &actual) {
    return display_device::win_utils::fuzzyCompareRefreshRates(detail::to_rational(desired), detail::to_rational(actual));
  }

}  // namespace display_helper

#endif  // _WIN32
