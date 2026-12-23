/**
 * @file src/platform/windows/color_profile_recovery.h
 * @brief Take back display color profiles that Caracal 2.4.8 and earlier set.
 *
 * Those versions made the client display's ICC profile the streamed display's
 * default for the length of a stream. Color-managed Windows apps converted
 * their colors to that profile, the client's Mac converted them again, and an
 * sRGB red of FF0000 left the PC as EA3323. In HDR, Windows ignored the
 * profile. No version since sets one.
 *
 * A display that was unreachable when a stream ended kept the profile, and the
 * record of what to put back was dropped with it. So besides the record, this
 * looks for any default that carries Caracal's own file name.
 */
#pragma once

#include <algorithm>
#include <optional>
#include <string>

namespace platf::color_profile_recovery {

  /// One default-profile list of one display.
  struct slot_t {
    bool extended = false;  ///< The Advanced Color list rather than the SDR one.
    bool system_wide = true;  ///< The machine's list rather than the signed-in user's own.
  };

  /// What an earlier version wrote down before it changed a slot.
  struct loan_t {
    std::wstring display;
    slot_t slot;
    std::wstring previous;  ///< Empty when the slot had no default.
    std::wstring applied;
  };

  /// Windows' profile lists, behind an interface so the rules can be tested.
  struct profile_lists_t {
    virtual ~profile_lists_t() = default;

    /// Whether Windows can address the display at all right now.
    virtual bool display_active(const std::wstring &display) = 0;

    /// The slot's default, empty when it has none. No value means the list
    /// couldn't be opened, which happens while nobody is signed in.
    virtual std::optional<std::wstring> current(const std::wstring &display, slot_t slot) = 0;

    virtual bool assign(const std::wstring &display, slot_t slot, const std::wstring &profile) = 0;
    virtual void remove(const std::wstring &display, slot_t slot, const std::wstring &profile) = 0;
    virtual void uninstall(const std::wstring &profile) = 0;
  };

  enum class outcome_e {
    kept,  ///< Nothing could be done now. The record has to survive.
    restored,  ///< The previous default is back.
    changed_since,  ///< Someone picked another default, and it stays.
  };

  /// Whether a profile file name is one Caracal generated.
  inline bool is_ours(const std::wstring &profile) {
    return profile.starts_with(L"caracal-color-") && profile.ends_with(L".icm");
  }

  /**
   * @brief The part of a monitor's device path that survives re-enumeration.
   *
   * In `\\?\DISPLAY#ABC1234#1&28a6823a&43&UID260#{...}` Windows changes the
   * number before the UID whenever the display comes back. The hardware ID and
   * the UID name the panel and the output.
   */
  inline std::wstring stable_display_key(const std::wstring &path) {
    const auto first = path.find(L'#');
    const auto second = first == std::wstring::npos ? first : path.find(L'#', first + 1);
    if (second == std::wstring::npos) {
      return path;
    }
    const auto end = std::min(path.find(L'#', second + 1), path.size());
    auto key = path.substr(first + 1, second - first - 1);
    const auto uid = path.find(L"&UID", second);
    if (uid < end) {
      key += path.substr(uid, std::min(path.find(L'&', uid + 1), end) - uid);
    }
    return key;
  }

  /**
   * @brief Put one recorded slot back.
   *
   * An unreachable display and a changed default both read as "not our
   * profile", so reachability is checked first. Treating the two alike is what
   * dropped the record and left the profile in place.
   */
  inline outcome_e give_back(profile_lists_t &lists, const loan_t &loan) {
    if (!lists.display_active(loan.display)) {
      return outcome_e::kept;
    }
    const auto current = lists.current(loan.display, loan.slot);
    if (!current) {
      return outcome_e::kept;
    }
    const bool still_ours = *current == loan.applied;
    if (still_ours && !loan.previous.empty() && !lists.assign(loan.display, loan.slot, loan.previous)) {
      return outcome_e::kept;
    }
    lists.remove(loan.display, loan.slot, loan.applied);
    lists.uninstall(loan.applied);
    return still_ours ? outcome_e::restored : outcome_e::changed_since;
  }

  /**
   * @brief Remove Caracal's profiles from every list of a display.
   *
   * Covers slots whose record is gone. The previous default isn't known, so
   * Windows falls back to the next profile in the list, or to none.
   *
   * @return How many slots still had one.
   */
  inline int remove_strays(profile_lists_t &lists, const std::wstring &display) {
    if (!lists.display_active(display)) {
      return 0;
    }
    int removed = 0;
    for (const bool system_wide : {true, false}) {
      for (const bool extended : {false, true}) {
        const slot_t slot {extended, system_wide};
        const auto current = lists.current(display, slot);
        if (current && is_ours(*current)) {
          lists.remove(display, slot, *current);
          lists.uninstall(*current);
          ++removed;
        }
      }
    }
    return removed;
  }

  /// Put back what the record on disk names, if its display is there.
  void run_at_start();

  /**
   * @brief Clean the streamed display once it can be addressed.
   *
   * A virtual display only exists during a stream, so start-up can't reach it.
   * Runs on its own thread, because waiting for the display can take seconds.
   */
  void run_for_session();

}  // namespace platf::color_profile_recovery
