/**
 * @file src/platform/windows/color_profile_mirror.h
 * @brief Mirror the streaming client's display color identity onto the streamed display.
 *
 * The client's compositor matches every pixel against its display's ICC
 * profile, so the only way a streamed desktop can land 1:1 on that panel is
 * for Windows to know the same identity. The client POSTs its display profile
 * after the stream starts; this module generates a Windows MHC profile from
 * it (the raw ICC's own colorant and curve tags when the profile is a
 * matrix-shaper, a parametric reconstruction when it is LUT-based), installs
 * it into the system color store, and associates it as the default of exactly
 * one slot: the standard list for an SDR session, the extended (Advanced
 * Color) list for an HDR session. The other slot is never touched. The slot
 * is written in whichever list Windows reads for the display: the signed-in
 * user's own when they have "Use my settings for this device" on for it, the
 * system-wide one otherwise. A profile in the other list reads back as set
 * and changes nothing.
 *
 * Every mutation is recorded in caracal_state.json before it is made and put
 * back at session end, with the same crash-recovery contract as the SDR
 * white-level pin next door: a record that outlives its process is honoured
 * at the next start, and a slot the user has since changed is not ours to
 * overwrite.
 *
 * Measured constraint this design rests on: capture taps the composited
 * frame before the composition-to-panel conversion, so no profile or ACM
 * state changes what goes on the wire. The association is metadata
 * correctness for Windows and color-managed apps; the client fixes its own
 * decode tagging from the mechanism field in this module's reply. A third
 * lever exists if a future plan needs pixel transforms: Caracal's encode
 * shaders, not this module.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace platf::color_mirror {

  /// Parametric summary of the client display profile, used when the raw ICC
  /// is LUT-based and its matrix tags do not exist. The client derives these
  /// by sampling its profile, not by reading tags.
  struct parametric_t {
    double red_xy[2] {};
    double green_xy[2] {};
    double blue_xy[2] {};
    double white_xy[2] {};
    std::string transfer;  ///< "srgb", "gamma", or "bt709".
    double gamma = 2.2;  ///< Exponent when transfer is "gamma".
    double max_luminance_nits = 0.0;
    double min_luminance_nits = 0.0;
    int sdr_white_nits = 0;
    bool valid = false;
  };

  struct apply_request_t {
    bool hdr_mode = false;  ///< The negotiated stream mode, not the display's.
    std::vector<std::uint8_t> icc;  ///< Raw client ICC bytes; may be empty.
    bool icc_is_matrix_shaper = false;  ///< Client-side kColorSyncSigAToB0Tag check.
    parametric_t parametric;
    std::string profile_name;  ///< Client's profile description, for logs and desc.
  };

  struct apply_reply_t {
    bool applied = false;
    std::string mechanism;  ///< "srgb": wire carries sRGB, client should tag it so. "pq": HDR wire, tagging unchanged.
    std::string slot;  ///< "standard" or "extended".
    std::string source;  ///< "icc" (tags copied verbatim) or "parametric".
    std::string host_display_mode;  ///< "SDR", "WCG", "HDR", or "unknown".
    std::string profile;  ///< Installed profile file name.
    std::string error;  ///< Token when applied is false.
  };

  /// Session ownership, clipboard-shaped: started by the first session when
  /// the host toggle is on, keyed on the owning client's certificate so a
  /// second paired client cannot rewrite the streamer's display.
  void start_session(const std::string &client_cert);

  /// Ends the session: restores whatever this session applied, then forgets
  /// the owner. Safe when nothing was applied, safe to call twice.
  void stop_session();

  bool session_active();
  bool owns_session(const std::string &client_cert);

  /**
   * @brief Apply the client's profile off the HTTPS event thread.
   *
   * The work waits for the streamed display to become enumerable and reads
   * back what it wrote, which can take seconds; the callback fires from a
   * worker thread when the outcome is known. Idempotent per session: a
   * re-POST from a reconnect regenerates and re-associates but keeps the
   * first application's undo record, so the value restored at session end is
   * still the one the user had before the session ever touched the display.
   */
  void apply_async(apply_request_t request, std::function<void(const apply_reply_t &)> callback);

  /// Put the slot back and forget the undo record. Runs in the last-session
  /// teardown while the display is still in its streaming configuration.
  void restore_and_clear_undo();

  /// Whether an association is outstanding and owned by this process.
  bool owning_undo();

  /**
   * @brief Undo an association a dead process left behind.
   *
   * Mirrors sdr_white::restore_from_and_delete_undo_if_exists: refuses when
   * the slot's default no longer reads as the profile we set, keeps the
   * record when the display is not currently addressable, and otherwise
   * restores the previous default (or clears the slot when there was none)
   * and uninstalls our profile from the system color store.
   */
  void restore_from_and_delete_undo_if_exists();

}  // namespace platf::color_mirror
