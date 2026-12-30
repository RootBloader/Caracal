#pragma once

#include <boost/property_tree/ptree_fwd.hpp>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace statefile {

  const std::string &caracal_state_path();

  /**
   * @brief Load a JSON state file.
   *
   * A missing or blank file yields an empty tree. So does a malformed one, which
   * is renamed aside: its content can't be recovered, and leaving it in place
   * would block every later write.
   *
   * @return False when the file exists but can't be inspected or read, so the
   *         caller doesn't overwrite state it could not see.
   */
  [[nodiscard]] bool load_tree(const std::filesystem::path &path, boost::property_tree::ptree &out);

  /**
   * @brief Write a JSON state file through a temporary file and an atomic replace.
   *
   * The JSON is parsed before it is written and read back afterwards. A failure
   * (a full disk, a virus scanner holding the file) is logged, never thrown:
   * callers run on detached threads and at startup before there is a log, where
   * an escaping exception ends the host.
   *
   * @return True when the file was written.
   */
  bool save_tree(const std::filesystem::path &path, const boost::property_tree::ptree &tree);

  /**
   * @brief Apply a restrictive, non-inherited ACL to a directory holding private key
   *        material (LocalSystem + Administrators full control, inheritance disabled).
   *
   * This is the runtime backstop for the credentials directory: it ensures the host
   * TLS private key is never left world-readable even if the installer's ACL-hardening
   * step is skipped or fails. Returns whether the restrictive ACL was applied and
   * verified.
   */
  [[nodiscard]] bool secure_private_directory(const std::string &path);

  /**
   * @brief Remember a Sunshine-managed virtual display device id in caracal_state.json.
   * @param device_id Device id of a virtual display created/resolved for a session.
   *
   * The display helper merges this list into its snapshot exclusions so virtual
   * displays are never captured into (or restored from) display baselines, even
   * when the virtual monitor uses a custom EDID the helper cannot classify.
   */
  void remember_virtual_display_device(const std::string &device_id);

  /**
   * @brief Load the remembered virtual display device ids from caracal_state.json.
   * @return The list of device IDs, or an empty vector if not found.
   */
  std::vector<std::string> load_virtual_display_devices();

  /**
   * @brief A pinned SDR white level that has not been put back yet.
   *
   * Written before the display is touched, so a process that dies mid-session
   * still leaves enough to undo the change on the next start. The user's own
   * slider position lives in `previous_nits`; `applied_nits` is what we set,
   * and exists so recovery can tell "still ours" from "the user has since
   * changed it themselves", and leave the latter alone.
   */
  struct sdr_white_undo_t {
    std::string monitor_device_path;  ///< UTF-8 device path of the pinned display.
    std::uint32_t previous_nits = 0;  ///< What the display read before we touched it.
    std::uint32_t applied_nits = 0;  ///< What we set it to, for the staleness check.
  };

  /**
   * @brief Record a pin in caracal_state.json before the display is changed.
   * @param undo The record to persist.
   * @return Whether the record is on disk. False means a crash after the pin
   *         would leave nothing to undo it with, so the caller should not pin.
   *         A failed write is reported through this, not thrown: the SDR pin
   *         calls it from a detached thread.
   */
  bool save_sdr_white_undo(const sdr_white_undo_t &undo);

  /**
   * @brief Read back a pin left by this or an earlier run.
   * @return The record, or empty when nothing is outstanding.
   */
  std::optional<sdr_white_undo_t> load_sdr_white_undo();

  /**
   * @brief Forget the outstanding pin, once the display has been put back.
   *
   * A failed write is logged, not thrown. A record that cannot be removed is
   * retried at the next start, which finds the display already restored and
   * drops it.
   */
  void clear_sdr_white_undo();

  /**
   * @brief A display color profile that Caracal 2.4.8 or earlier set and has not put back.
   *
   * Nothing writes this record anymore. `previous_profile` may be empty, since
   * most displays have no default profile until someone sets one, so validity
   * is keyed on `applied_profile`.
   */
  struct color_profile_undo_t {
    std::string monitor_device_path;  ///< UTF-8 device path of the display.
    std::string slot;  ///< "standard" (SDR list) or "extended" (Advanced Color list).
    /// "system" (the machine's list) or "user" (the signed-in user's own list,
    /// which Windows reads instead when "Use my settings for this device" is
    /// on). A record without one predates the field and is "system", the only
    /// list those builds wrote.
    std::string scope = "system";
    std::string previous_profile;  ///< The slot's default before us; empty when there was none.
    std::string applied_profile;  ///< The installed profile file name we associated.
  };

  /**
   * @brief Read back an association left by this or an earlier run.
   * @return The record, or empty when nothing is outstanding.
   */
  std::optional<color_profile_undo_t> load_color_profile_undo();

  /**
   * @brief Forget the outstanding association, once the slot has been put back.
   *
   * A failed write is logged, not thrown; see clear_sdr_white_undo.
   */
  void clear_color_profile_undo();

  /**
   * @brief Default recording devices the client microphone has not put back.
   *
   * Same contract as sdr_white_undo_t: written before the first device is changed,
   * honoured at the next start if the stream never restored them. A device that was
   * away when the stream ended stays in it, alone.
   */
  struct recording_default_undo_t {
    std::string previous_console;  ///< UTF-8 endpoint ID; empty when that role has nothing to put back.
    std::string previous_multimedia;  ///< As previous_console, for the multimedia role.
    std::string previous_communications;  ///< As previous_console, for the communications role.
    std::string applied;  ///< The endpoint the roles were given.
  };

  /**
   * @brief Record the default recording devices in caracal_state.json before they change.
   * @param undo The record to persist.
   * @return Whether the record is on disk; see save_sdr_white_undo.
   */
  bool save_recording_default_undo(const recording_default_undo_t &undo);

  /**
   * @brief Read back the devices left by this or an earlier run.
   *
   * A file that exists but can't be read is told apart from one without a record, because
   * the next save would overwrite the devices in it.
   *
   * @return The record, one with an empty `applied` when nothing is outstanding, or
   *         nothing when the file can't be read.
   */
  std::optional<recording_default_undo_t> load_recording_default_undo();

  /**
   * @brief Forget the outstanding devices, once they have been put back.
   *
   * A failed write is logged, not thrown; see clear_sdr_white_undo.
   */
  void clear_recording_default_undo();

  /**
   * @brief Record in caracal_state.json that the Steam Streaming Speakers are about to be hidden.
   * @param endpoint_id UTF-8 endpoint ID of the speakers.
   * @return Whether the record is on disk; see save_sdr_white_undo.
   */
  bool save_hidden_speakers(const std::string &endpoint_id);

  /**
   * @brief Read back the speakers this or an earlier run hid and hasn't shown again.
   * @return Their endpoint ID, or empty when nothing is outstanding or the file can't be read.
   */
  std::string load_hidden_speakers();

  /**
   * @brief Forget the hidden speakers, once they are visible.
   *
   * A failed write is logged, not thrown; see clear_sdr_white_undo.
   */
  void clear_hidden_speakers();

}  // namespace statefile
