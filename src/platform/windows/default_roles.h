/**
 * @file src/platform/windows/default_roles.h
 * @brief Borrowing Windows' default audio devices and giving them back, free of any Windows dependency.
 *
 * Windows keeps a separate default device for each role: console, multimedia and
 * communications. A headset set as the default communications device is only that, so
 * the roles are saved and restored one at a time.
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>

namespace platf::audio {

  constexpr std::size_t role_count = 3;  ///< Console, multimedia and communications, in ERole order.

  using role_ids_t = std::array<std::wstring, role_count>;  ///< One endpoint ID per role; empty when there is none.

  /**
   * @brief The default devices of one direction, playback or recording.
   */
  class default_roles_t {
  public:
    virtual ~default_roles_t() = default;

    /**
     * @brief Read the default device of one role.
     *
     * @param role Role to read.
     * @return Endpoint ID, or empty when there is no default device.
     */
    virtual std::wstring current(std::size_t role) = 0;

    /**
     * @brief Set the default device of one role.
     *
     * @param role Role to set.
     * @param id Endpoint ID.
     * @return `true` when Windows accepted it.
     */
    virtual bool assign(std::size_t role, const std::wstring &id) = 0;

    /**
     * @brief Whether an endpoint is there to be used.
     *
     * @param id Endpoint ID.
     * @return `true` when the endpoint is active.
     */
    virtual bool available(const std::wstring &id) = 0;
  };

  /**
   * @brief Read the default device of every role.
   *
   * @param roles Default devices to read.
   * @return Endpoint ID per role.
   */
  inline role_ids_t read_roles(default_roles_t &roles) {
    role_ids_t ids;
    for (std::size_t role = 0; role < role_count; ++role) {
      ids[role] = roles.current(role);
    }
    return ids;
  }

  /**
   * @brief Give each role its own device, where it doesn't have it already.
   *
   * @param roles Default devices to change.
   * @param ids Device for each role; a role with an empty one is left alone.
   */
  inline void assign_roles(default_roles_t &roles, const role_ids_t &ids) {
    for (std::size_t role = 0; role < role_count; ++role) {
      if (!ids[role].empty() && roles.current(role) != ids[role]) {
        roles.assign(role, ids[role]);
      }
    }
  }

  /**
   * @brief Hides one device from Windows and shows it again.
   *
   * Windows keeps a device hidden across restarts, and a search for active devices doesn't
   * find it. The record says that Caracal hid it, so a later start can show it again and
   * leave alone a device that was disabled by hand.
   */
  class device_visibility_t {
  public:
    virtual ~device_visibility_t() = default;

    /**
     * @brief Whether Windows shows the recorded device.
     *
     * @return Empty when there is no record, or the device isn't there to ask about.
     */
    virtual std::optional<bool> visible() = 0;

    /**
     * @brief Hide the device or show it.
     *
     * @param visible Whether to show it.
     * @return `true` when Windows accepted it.
     */
    virtual bool set_visible(bool visible) = 0;

    /**
     * @brief Record that the device is about to be hidden.
     *
     * @return `true` when the record would survive a crash.
     */
    virtual bool record() = 0;

    /**
     * @brief Drop the record.
     */
    virtual void clear() = 0;

    /**
     * @brief Wait before the next attempt to show the device.
     */
    virtual void wait() = 0;
  };

  constexpr int show_attempts = 3;  ///< Times show_again() tries.

  /**
   * @brief Show a device again, and drop its record once it is.
   *
   * @param device Device to show.
   * @return `false` when it's still hidden. The record stays for the next start.
   */
  inline bool show_again(device_visibility_t &device) {
    for (int attempt = 0; attempt < show_attempts; ++attempt) {
      if (attempt > 0) {
        device.wait();
      }
      if (device.set_visible(true)) {
        device.clear();
        return true;
      }
    }
    return false;
  }

  /**
   * @brief Show a device that an earlier run hid and never showed again.
   *
   * @param device Device in the record.
   * @return `false` when it's still hidden.
   */
  inline bool show_if_left_hidden(device_visibility_t &device) {
    const auto visible = device.visible();
    if (!visible) {
      return true;
    }
    if (*visible) {
      device.clear();
      return true;
    }
    return show_again(device);
  }

  /**
   * @brief Move the roles off a device and onto whatever Windows picks without it.
   *
   * Roles that have another device keep it.
   *
   * @param roles Default devices to change.
   * @param unwanted Device to move off.
   * @param visibility Hides that device and shows it again.
   * @return `true` when a role was moved.
   */
  inline bool move_roles_off(default_roles_t &roles, const std::wstring &unwanted, device_visibility_t &visibility) {
    auto wanted = read_roles(roles);
    if (std::find(wanted.begin(), wanted.end(), unwanted) == wanted.end() || !visibility.record()) {
      return false;
    }
    const bool hidden = visibility.set_visible(false);
    const auto picked = read_roles(roles);
    // Even when hiding it failed, in case Windows hid it anyway.
    if (!show_again(visibility) || !hidden) {
      return false;
    }

    bool moved = false;
    for (std::size_t role = 0; role < role_count; ++role) {
      if (wanted[role] == unwanted) {
        // Empty when there is no other device to move to.
        wanted[role] = picked[role];
        moved = moved || !picked[role].empty();
      }
    }
    assign_roles(roles, wanted);
    return moved;
  }

  /**
   * @brief What became of the roles restore_roles() was asked to put back.
   */
  struct restored_roles_t {
    role_ids_t ids;  ///< Device each role ended up with; empty when it couldn't be given one.
    role_ids_t pending;  ///< Device each role is still owed; empty when it's owed none.
    std::size_t count = 0;  ///< Roles that were put back.
  };

  /**
   * @brief Put back the roles that still have the device they were given.
   *
   * A role with any other device was changed since, by hand or by another application,
   * and that choice stands. A role with no device at all wasn't: Windows reports none
   * while its audio service is down.
   *
   * @param roles Default devices to change.
   * @param previous Device to put back in each role; an empty one is left alone.
   * @param applied Device the roles were given.
   * @return What was put back, and what couldn't be.
   */
  inline restored_roles_t restore_roles(default_roles_t &roles, const role_ids_t &previous, const std::wstring &applied) {
    // Read before anything changes, in case setting one role moves another with it.
    restored_roles_t result {read_roles(roles), {}, 0};
    for (std::size_t role = 0; role < role_count; ++role) {
      auto &now = result.ids[role];
      const auto &id = previous[role];
      if ((!now.empty() && now != applied) || id == applied) {
        continue;
      }

      now.clear();
      if (id.empty()) {
        continue;
      }
      if (roles.available(id) && roles.assign(role, id)) {
        now = id;
        ++result.count;
      } else {
        result.pending[role] = id;
      }
    }
    return result;
  }

  /**
   * @brief Put playback roles back, and let one whose device is gone share another role's.
   *
   * A role left on the stream's device plays where nobody hears it. It gets the first
   * device any role ended up with instead, in the order console, multimedia,
   * communications.
   *
   * @param roles Default devices to change.
   * @param previous Device to put back in each role.
   * @param applied Device the roles were given.
   * @return What was put back. A role that shares a device has one in `ids` and its own in `pending`.
   */
  inline restored_roles_t restore_or_share_roles(default_roles_t &roles, const role_ids_t &previous, const std::wstring &applied) {
    auto result = restore_roles(roles, previous, applied);
    const auto found = std::find_if(result.ids.begin(), result.ids.end(), [&applied](const std::wstring &id) {
      return !id.empty() && id != applied;
    });
    if (found == result.ids.end()) {
      return result;
    }

    const auto shared = *found;
    for (std::size_t role = 0; role < role_count; ++role) {
      if (result.ids[role].empty() && roles.assign(role, shared)) {
        result.ids[role] = shared;
        ++result.count;
      }
    }
    return result;
  }

  /**
   * @brief The devices some roles had before they were given another one.
   */
  struct role_loan_t {
    role_ids_t previous;  ///< Device each role is owed; empty when it's owed none.
    std::wstring applied;  ///< Device the roles were given.
  };

  /**
   * @brief Where a loan is kept, so that it outlives the process.
   */
  class role_record_t {
  public:
    virtual ~role_record_t() = default;

    /**
     * @brief Read the loan an earlier stream or run couldn't settle.
     *
     * @return The loan, an empty one when there is none, or nothing when it can't be read.
     */
    virtual std::optional<role_loan_t> load() = 0;

    /**
     * @brief Keep a loan, in place of the one before.
     *
     * @param loan Loan to keep.
     * @return `true` when it was written.
     */
    virtual bool save(const role_loan_t &loan) = 0;

    /**
     * @brief Forget the loan, once every role is settled.
     */
    virtual void clear() = 0;
  };

  /**
   * @brief Put back what a loan owes, and keep a record of only what couldn't be.
   *
   * Windows gives the roles of a device that's gone to another one, and can hand them back
   * when it returns. Neither is somebody's choice, so nothing is settled until it's there.
   *
   * @param roles Default devices to change.
   * @param loan Loan to settle.
   * @param record Where that loan is kept.
   * @return What was put back, and what is still owed.
   */
  inline restored_roles_t settle_roles(default_roles_t &roles, const role_loan_t &loan, role_record_t &record) {
    if (loan.previous == role_ids_t {}) {
      return {};
    }

    const bool applied_available = roles.available(loan.applied);
    auto result = restore_roles(roles, loan.previous, loan.applied);
    if (!applied_available) {
      result.pending = loan.previous;
    }

    if (result.pending == role_ids_t {}) {
      record.clear();
    } else if (result.pending != loan.previous) {
      record.save({result.pending, loan.applied});
    }
    return result;
  }

  /**
   * @brief One device borrowing every role for as long as anybody needs it to.
   *
   * Concurrent streams share it. The first one saves the previous devices and the last
   * one puts them back, so no stream ever saves the borrowed device as a previous one.
   */
  class role_takeover_t {
  public:
    /**
     * @brief Join the takeover, and give the device every role if this is the first to join.
     *
     * Nothing is changed when the previous devices can't be recorded: a crash would then
     * leave the borrowed device in place for good. Nor when the record can't be read,
     * because writing it would lose what is still owed. For the same reason a role isn't
     * taken when its device can't be read.
     *
     * @param roles Default devices to change.
     * @param id Device to give the roles to.
     * @param record Written before the first role changes, if any has to.
     * @return Roles that were changed.
     */
    std::size_t join(default_roles_t &roles, const std::wstring &id, role_record_t &record) {
      if (holders++ > 0) {
        return 0;
      }

      const auto kept = record.load();
      if (!kept) {
        return 0;
      }

      role_loan_t next {{}, id};
      std::array<bool, role_count> wanted {};
      for (std::size_t role = 0; role < role_count; ++role) {
        const auto current = roles.current(role);
        // Still on loan from an earlier stream, so it's owed what it had before that one.
        // The device can have another ID since, if its driver was installed again.
        const bool on_loan = current.empty() || current == id || current == kept->applied;
        next.previous[role] = on_loan ? kept->previous[role] : current;
        wanted[role] = current != id && !next.previous[role].empty();
      }
      if (next.previous == role_ids_t {} || !record.save(next)) {
        return 0;
      }
      loan = std::move(next);

      std::size_t changed = 0;
      for (std::size_t role = 0; role < role_count; ++role) {
        if (wanted[role] && roles.assign(role, id)) {
          ++changed;
        }
      }
      return changed;
    }

    /**
     * @brief Leave the takeover, and put the previous devices back if this is the last to leave.
     *
     * A device that can't be put back stays in the record. The next stream to leave tries
     * it again, and so does the next start.
     *
     * @param roles Default devices to change.
     * @param record The record join() wrote.
     * @return What was put back, and what is still owed.
     */
    restored_roles_t leave(default_roles_t &roles, role_record_t &record) {
      if (holders == 0 || --holders > 0) {
        return {};
      }
      return settle_roles(roles, std::exchange(loan, {}), record);
    }

  private:
    std::size_t holders = 0;
    role_loan_t loan;
  };

}  // namespace platf::audio
