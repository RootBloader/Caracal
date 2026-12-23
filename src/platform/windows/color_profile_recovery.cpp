/**
 * @file src/platform/windows/color_profile_recovery.cpp
 * @brief Take back display color profiles that Caracal 2.4.8 and earlier set.
 */
#include "color_profile_recovery.h"

#include <functional>
#include <mutex>
#include <thread>

#include <windows.h>

#include "src/config.h"
#include "src/logging.h"
#include "src/state_storage.h"

#include "misc.h"
#include "utf_utils.h"
#include "virtual_display.h"

namespace platf::color_profile_recovery {

  using namespace std::literals;

  namespace {

    /// Start-up and a session can both get here, and the record has one owner.
    std::mutex &recovery_mutex() {
      static std::mutex mutex;
      return mutex;
    }

    VDISPLAY::color_profile_slot_e windows_slot(const slot_t slot) {
      return slot.extended ? VDISPLAY::color_profile_slot_e::extended : VDISPLAY::color_profile_slot_e::standard;
    }

    /**
     * Run `work` as the account whose registry holds the list: the host itself
     * for the system-wide list, the signed-in user for their own. False when
     * there's no user to act as.
     */
    bool with_list(const bool system_wide, const std::function<void()> &work) {
      if (system_wide || !platf::is_running_as_system()) {
        work();
        return true;
      }
      HANDLE token = platf::retrieve_users_token(false);
      if (!token) {
        return false;
      }
      const auto ec = platf::impersonate_current_user(token, work);
      CloseHandle(token);
      return !ec;
    }

    struct windows_profile_lists_t: profile_lists_t {
      bool display_active(const std::wstring &display) override {
        // A display that isn't active has no color mode.
        return VDISPLAY::get_display_color_mode(display).has_value();
      }

      std::optional<std::wstring> current(const std::wstring &display, const slot_t slot) override {
        std::wstring name;
        if (!with_list(slot.system_wide, [&]() {
              name = VDISPLAY::get_display_default_color_profile(display, windows_slot(slot), slot.system_wide).value_or(L"");
            })) {
          return std::nullopt;
        }
        return name;
      }

      bool assign(const std::wstring &display, const slot_t slot, const std::wstring &profile) override {
        bool assigned = false;
        with_list(slot.system_wide, [&]() {
          assigned = VDISPLAY::set_display_default_color_profile(display, profile, windows_slot(slot), slot.system_wide).success;
        });
        return assigned;
      }

      void remove(const std::wstring &display, const slot_t slot, const std::wstring &profile) override {
        with_list(slot.system_wide, [&]() {
          VDISPLAY::remove_display_color_profile(display, profile, windows_slot(slot), slot.system_wide);
        });
      }

      void uninstall(const std::wstring &profile) override {
        using uninstall_t = BOOL(WINAPI *)(PCWSTR, PCWSTR, BOOL);
        static const auto uninstall_profile = []() -> uninstall_t {
          const HMODULE module = LoadLibraryExW(L"Mscms.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
          return module ? reinterpret_cast<uninstall_t>(GetProcAddress(module, "UninstallColorProfileW")) : nullptr;
        }();
        // Fails when the file is already gone, which is the wanted state.
        if (uninstall_profile && !uninstall_profile(nullptr, profile.c_str(), TRUE)) {
          BOOST_LOG(debug) << "Color profile recovery: "sv << utf_utils::to_utf8(profile)
                           << " wasn't uninstalled (error "sv << GetLastError() << ")."sv;
        }
      }
    };

    /**
     * @param streamed The path the streamed display has now, which replaces the
     *                 recorded one when both name the same panel and output.
     */
    void give_back_recorded(profile_lists_t &lists, const std::optional<std::wstring> &streamed) {
      const auto undo = statefile::load_color_profile_undo();
      if (!undo) {
        return;
      }
      loan_t loan {
        utf_utils::from_utf8(undo->monitor_device_path),
        {undo->slot == "extended", undo->scope != "user"},
        utf_utils::from_utf8(undo->previous_profile),
        utf_utils::from_utf8(undo->applied_profile),
      };
      if (streamed && stable_display_key(*streamed) == stable_display_key(loan.display)) {
        loan.display = *streamed;
      }

      switch (give_back(lists, loan)) {
        case outcome_e::kept:
          BOOST_LOG(debug) << "Color profile recovery: the display or its profile list can't be reached yet; keeping the record."sv;
          return;
        case outcome_e::restored:
          BOOST_LOG(info) << "Color profile recovery: a display's default color profile is back to '"sv << undo->previous_profile << "'."sv;
          break;
        case outcome_e::changed_since:
          BOOST_LOG(info) << "Color profile recovery: a display's default color profile was changed since, and stays."sv;
          break;
      }
      statefile::clear_color_profile_undo();
    }

    std::optional<std::wstring> streamed_display() {
      const auto output = config::runtime_output_name_override().value_or(config::video.output_name);
      std::optional<std::wstring> name;
      if (!output.empty()) {
        name = utf_utils::from_utf8(output);
      }
      return VDISPLAY::resolveStreamedMonitorDevicePath(
        name,
        std::nullopt,
        config::video.virtual_display_mode != config::video_t::virtual_display_mode_e::disabled
      );
    }

  }  // namespace

  void run_at_start() {
    std::lock_guard<std::mutex> guard(recovery_mutex());
    windows_profile_lists_t lists;
    give_back_recorded(lists, std::nullopt);
  }

  void run_for_session() {
    std::thread([]() {
      const auto display = streamed_display();
      if (!display || display->empty()) {
        return;
      }
      std::lock_guard<std::mutex> guard(recovery_mutex());
      windows_profile_lists_t lists;
      give_back_recorded(lists, display);
      if (const auto removed = remove_strays(lists, *display); removed > 0) {
        BOOST_LOG(info) << "Color profile recovery: removed "sv << removed
                        << " color profile(s) an earlier version left on the streamed display."sv;
      }
    }).detach();
  }

}  // namespace platf::color_profile_recovery
