/**
 * @file src/platform/windows/game_activity.cpp
 */

#include "game_activity.h"

#include "foreground_app.h"
#include "src/logging.h"
#include "src/platform/windows/ipc/display_settings_client.h"

#include <condition_variable>
#include <mutex>
#include <thread>

using namespace std::chrono_literals;

namespace platf::game_activity {
  namespace {
    constexpr auto POLL_INTERVAL = 100ms;
    constexpr auto PROMOTION_DELAY = 300ms;
    // Briefly bridge the task-switcher/desktop foreground during a direct game-to-game
    // Alt+Tab, but return to the base desktop rate promptly when a non-game keeps focus.
    constexpr auto DEMOTION_DELAY = 750ms;
    constexpr auto RETRY_DELAY = 2s;
    constexpr auto EXPECTED_TRANSITION_LIFETIME = 5s;
  }  // namespace

  struct refresh_target_t::impl_t {
    explicit impl_t(refresh_target_options_t options):
        options {std::move(options)},
        applied_high {this->options.initial_high},
        candidate_high {this->options.initial_high},
        candidate_since {std::chrono::steady_clock::now()},
        worker {[this](std::stop_token stop_token) {
          run(stop_token);
        }} {
    }

    ~impl_t() {
      worker.request_stop();
      if (worker.joinable()) {
        worker.join();
      }
    }

    void run(std::stop_token stop_token) {
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
      auto retry_after = std::chrono::steady_clock::time_point {};

      while (!stop_token.stop_requested()) {
        const auto now = std::chrono::steady_clock::now();
        const bool fullscreen = foreground_app::fullscreen_on_capture_display(options.capture_rect);
        if (fullscreen != candidate_high) {
          candidate_high = fullscreen;
          candidate_since = now;
        }

        const auto required_delay = candidate_high ? PROMOTION_DELAY : DEMOTION_DELAY;
        if (candidate_high != applied_high && now - candidate_since >= required_delay && now >= retry_after) {
          const auto numerator = candidate_high ? options.high_refresh_numerator : options.base_refresh_numerator;
          const auto denominator = candidate_high ? options.high_refresh_denominator : options.base_refresh_denominator;
          begin_expected_transition();
          const bool applied = display_helper_client::send_refresh_rate(options.device_id, numerator, denominator);
          finish_expected_transition(applied);
          if (applied) {
            applied_high = candidate_high;
            BOOST_LOG(info) << "Virtual display refresh: display='" << options.display_name
                            << "' fullscreen=" << (candidate_high ? "1" : "0")
                            << " rate=" << numerator << '/' << denominator;
          } else {
            retry_after = now + RETRY_DELAY;
            BOOST_LOG(warning) << "Virtual display refresh: failed to apply " << numerator << '/' << denominator
                               << " to device='" << options.device_id << "'";
          }
        }

        std::this_thread::sleep_for(POLL_INTERVAL);
      }
    }

    void begin_expected_transition() {
      std::scoped_lock lock {transition_mutex};
      transition_expected = true;
      transition_in_progress = true;
      transition_succeeded = false;
      transition_deadline = std::chrono::steady_clock::now() + EXPECTED_TRANSITION_LIFETIME;
    }

    void finish_expected_transition(const bool success) {
      {
        std::scoped_lock lock {transition_mutex};
        transition_in_progress = false;
        transition_succeeded = success;
        if (!success) {
          transition_expected = false;
        }
      }
      transition_cv.notify_all();
    }

    bool wait_for_expected_refresh_change(const std::chrono::milliseconds timeout) {
      std::unique_lock lock {transition_mutex};
      if (!transition_expected || std::chrono::steady_clock::now() > transition_deadline) {
        transition_expected = false;
        return false;
      }
      if (transition_in_progress) {
        transition_cv.wait_for(lock, timeout, [&] {
          return !transition_in_progress;
        });
      }
      const bool accepted = transition_expected && !transition_in_progress && transition_succeeded &&
                            std::chrono::steady_clock::now() <= transition_deadline;
      transition_expected = false;
      return accepted;
    }

    refresh_target_options_t options;
    bool applied_high {false};
    bool candidate_high {false};
    std::chrono::steady_clock::time_point candidate_since {};

    std::mutex transition_mutex;
    std::condition_variable transition_cv;
    bool transition_expected {false};
    bool transition_in_progress {false};
    bool transition_succeeded {false};
    std::chrono::steady_clock::time_point transition_deadline {};

    std::jthread worker;
  };

  refresh_target_t::refresh_target_t(refresh_target_options_t options):
      impl_ {std::make_unique<impl_t>(std::move(options))} {
  }

  refresh_target_t::~refresh_target_t() = default;

  bool refresh_target_t::wait_for_expected_refresh_change(const std::chrono::milliseconds timeout) {
    return impl_ && impl_->wait_for_expected_refresh_change(timeout);
  }

  std::shared_ptr<refresh_target_t> make_refresh_target(refresh_target_options_t options) {
    if (options.device_id.empty() || options.base_refresh_numerator == 0 ||
        options.base_refresh_denominator == 0 || options.high_refresh_numerator == 0 ||
        options.high_refresh_denominator == 0) {
      return {};
    }
    return std::shared_ptr<refresh_target_t>(new refresh_target_t(std::move(options)));
  }

}  // namespace platf::game_activity
