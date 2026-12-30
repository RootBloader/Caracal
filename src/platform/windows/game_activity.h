/**
 * @file src/platform/windows/game_activity.h
 * @brief Raises a virtual display's refresh rate while a full-screen window is on it.
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <winsock2.h>
#include <windows.h>

namespace platf::game_activity {

  struct refresh_target_options_t {
    std::string display_name;
    std::string device_id;
    RECT capture_rect {};
    std::uint32_t base_refresh_numerator {0};
    std::uint32_t base_refresh_denominator {1};
    std::uint32_t high_refresh_numerator {0};
    std::uint32_t high_refresh_denominator {1};
    bool initial_high {false};
  };

  class refresh_target_t {
  public:
    ~refresh_target_t();

    refresh_target_t(const refresh_target_t &) = delete;
    refresh_target_t &operator=(const refresh_target_t &) = delete;

    // Called by WGC when DXGI reports a display change. If a refresh-only request is
    // in flight, wait for it to settle and consume permission for one soft refresh.
    bool wait_for_expected_refresh_change(std::chrono::milliseconds timeout);

  private:
    struct impl_t;
    explicit refresh_target_t(refresh_target_options_t options);

    std::unique_ptr<impl_t> impl_;

    friend std::shared_ptr<refresh_target_t> make_refresh_target(refresh_target_options_t options);
  };

  std::shared_ptr<refresh_target_t> make_refresh_target(refresh_target_options_t options);

}  // namespace platf::game_activity
