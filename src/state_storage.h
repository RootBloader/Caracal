#pragma once

#include <boost/property_tree/ptree_fwd.hpp>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace statefile {

  const std::string &sunshine_state_path();

  const std::string &caracal_state_path();

  std::mutex &state_mutex();

  /**
   * @brief Write a property-tree JSON file through a temporary file and atomic replace.
   *
   * Callers that are updating shared Sunshine/Vibeshine state should still hold state_mutex()
   * around their read/modify/write transaction; this helper only prevents partial or
   * interleaved on-disk writes from leaving malformed JSON behind.
   */
  void write_json_atomic(const std::string &path, const boost::property_tree::ptree &tree);

  /**
   * @brief Load an existing JSON file before a read/modify/write update.
   *
   * Returns true (with @p tree populated, or empty when there is nothing usable to
   * preserve) when it is safe for the caller to proceed and rewrite the file:
   *   - Missing or blank files yield an empty tree.
   *   - A readable-but-malformed file is quarantined (renamed aside) and yields an
   *     empty tree, so a single corrupt file can no longer permanently wedge a
   *     writer (the bad content was already unrecoverable).
   *
   * Returns false only when the file cannot be inspected or opened (I/O, permission,
   * or a non-regular path) so the caller does not overwrite state it could not read.
   */
  bool load_json_for_update(const std::string &path, boost::property_tree::ptree &tree);

  /**
   * @brief Best-effort repair for Windows config ACL inheritance.
   *
   * A previous session history build could protect the shared config directory
   * while tightening the history database. This restores inheritance on the
   * shared config directory and known mutable config/state files without
   * touching intentionally private subdirectories such as credentials.
   */
  void repair_config_permissions();

  void migrate_recent_state_keys();

  /**
   * @brief Apply a restrictive, non-inherited ACL to a directory holding private key
   *        material (LocalSystem + Administrators full control, inheritance disabled).
   *
   * This is the runtime backstop for the credentials directory: it ensures the host
   * TLS private key is never left world-readable even if the installer's ACL-hardening
   * step is skipped or fails. Returns whether the restrictive ACL was applied and
   * verified; always succeeds without changing permissions on non-Windows.
   */
  [[nodiscard]] bool secure_private_directory(const std::string &path);

  /**
   * @brief Persist the snapshot exclusion device list to caracal_state.json.
   * @param devices List of device IDs to exclude from display snapshots.
   *
   * This is called when config is saved/applied so that the display helper
   * can read the exclusion list directly without depending on IPC from Sunshine.
   */
  void save_snapshot_exclude_devices(const std::vector<std::string> &devices);

  /**
   * @brief Load the snapshot exclusion device list from caracal_state.json.
   * @return The list of device IDs to exclude, or an empty vector if not found.
   */
  std::vector<std::string> load_snapshot_exclude_devices();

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
   * @brief A display color-profile association Caracal Color has not put back.
   *
   * Same contract as sdr_white_undo_t: written before the association is
   * touched, honoured at the next start if the session never restored it.
   * `previous_profile` may legitimately be empty — most displays have no
   * default profile in a slot until someone sets one — so validity is keyed
   * on `applied_profile` instead.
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
   * @brief Record a profile association in caracal_state.json before it is made.
   * @param undo The record to persist.
   * @return Whether the record is on disk; see save_sdr_white_undo.
   */
  bool save_color_profile_undo(const color_profile_undo_t &undo);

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
