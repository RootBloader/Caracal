#include "virtual_display_cleanup.h"

#include "display_helper_integration.h"
#include "src/logging.h"
#include "src/platform/windows/impersonating_display_device.h"
#include "src/platform/windows/virtual_display.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <display_device/windows/win_api_layer.h>
#include <display_device/windows/win_display_device.h>
#include <exception>
#include <memory>
#include <string>
#include <thread>

namespace platf::virtual_display_cleanup {
  namespace {
    bool has_active_virtual_display() {
      const auto virtual_displays = VDISPLAY::enumerateVirtualDisplays();
      return std::any_of(
        virtual_displays.begin(),
        virtual_displays.end(),
        [](const VDISPLAY::VirtualDisplayInfo &info) {
          return info.is_active;
        }
      );
    }

    std::size_t active_virtual_display_count() {
      const auto virtual_displays = VDISPLAY::enumerateVirtualDisplays();
      return static_cast<std::size_t>(std::count_if(
        virtual_displays.begin(),
        virtual_displays.end(),
        [](const VDISPLAY::VirtualDisplayInfo &info) {
          return info.is_active;
        }
      ));
    }

    bool wait_for_virtual_display_teardown(std::chrono::steady_clock::duration timeout) {
      constexpr auto kPollInterval = std::chrono::milliseconds(100);

      const auto deadline = std::chrono::steady_clock::now() + timeout;
      while (true) {
        const auto remaining = active_virtual_display_count();
        if (remaining == 0) {
          return true;
        }

        if (std::chrono::steady_clock::now() >= deadline) {
          BOOST_LOG(warning) << "Virtual display cleanup: teardown wait expired with "
                             << remaining << " virtual display(s) still enumerated.";
          return false;
        }

        std::this_thread::sleep_for(kPollInterval);
      }
    }

    bool restore_windows_display_database() {
      try {
        auto api = std::make_shared<display_device::WinApiLayer>();
        auto win_dd = std::make_shared<display_device::WinDisplayDevice>(api);
        auto impersonating_dd = std::make_shared<display_device::ImpersonatingDisplayDevice>(win_dd);
        return impersonating_dd->restoreMonitorSettings();
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "Virtual display cleanup: direct database restore threw exception: " << e.what();
      } catch (...) {
        BOOST_LOG(warning) << "Virtual display cleanup: direct database restore threw unknown exception.";
      }
      return false;
    }
  }  // namespace

  void run(const std::string_view reason) {
    BOOST_LOG(info) << "Virtual display cleanup: begin (reason=" << reason << ")";

    const bool had_active_virtual_display = has_active_virtual_display();
    VDISPLAY::setWatchdogFeedingEnabled(false);

    const bool virtual_displays_removed = VDISPLAY::removeAllVirtualDisplays();
    if (had_active_virtual_display && wait_for_virtual_display_teardown(std::chrono::seconds(5))) {
      BOOST_LOG(debug) << "Virtual display cleanup: teardown settled before restore.";
    }

    const bool helper_revert_dispatched = display_helper_integration::revert();
    const bool database_restore_applied = helper_revert_dispatched || restore_windows_display_database();

    BOOST_LOG(info) << "Virtual display cleanup: finished (reason=" << reason
                    << ", had_active_virtual_display=" << (had_active_virtual_display ? "true" : "false")
                    << ", virtual_displays_removed=" << (virtual_displays_removed ? "true" : "false")
                    << ", helper_revert_dispatched=" << (helper_revert_dispatched ? "true" : "false")
                    << ", database_restore_applied=" << (database_restore_applied ? "true" : "false")
                    << ")";
  }
}  // namespace platf::virtual_display_cleanup
