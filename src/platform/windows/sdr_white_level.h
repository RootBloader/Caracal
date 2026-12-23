/**
 * @file src/platform/windows/sdr_white_level.h
 * @brief Pin the streamed display's Windows SDR content brightness for a session.
 *
 * Windows composites SDR content into an HDR desktop at whatever its "SDR
 * content brightness" slider says, bakes that into the framebuffer before the
 * host captures it, and transmits nothing about it. The client divides by its
 * own reference white. The two sliders have never heard of each other, so
 * streamed desktop white lands anywhere from roughly 0.4x to 4.8x of the
 * client's own white — a paper-white gain error, and the whole of what "HDR
 * looks washed out over streaming" turns out to be.
 *
 * The client sends the number it wants; this pins Windows to it for the life of
 * the session and puts it back afterwards. The slider is a user-visible
 * setting, so the undo record is written to disk before the display is touched
 * and honoured on the next start if a session never got to undo its own change.
 */
#pragma once

namespace platf::sdr_white {

  /**
   * @brief Pin the streamed display's SDR white level for this session.
   *
   * Does nothing at all when `nits` is zero, which is what the client sends
   * when it has nothing to say: an SDR stream, a display whose PQ macOS
   * composites absolutely, or the feature switched off. Does nothing when a pin
   * is already outstanding, so a second concurrent session cannot capture the
   * first session's value as if it were the user's.
   *
   * @param nits The level the client asked for, or 0 to leave Windows alone.
   */
  void apply_for_session(int nits);

  /**
   * @brief Put the level back. Idempotent, and safe when nothing was pinned.
   */
  void restore_and_clear_undo();

  /**
   * @brief Undo a pin that outlived its process — a crash, a trap, a power cut.
   *
   * Named after nvprefs_interface::restore_from_and_delete_undo_file_if_exists,
   * which solves the same problem for the same reason. Refuses when the display
   * no longer reads as the value we set, on the grounds that the user has since
   * chosen something and it is not ours to overwrite.
   */
  void restore_from_and_delete_undo_if_exists();

  /**
   * @brief Whether a pin is outstanding and owned by this process.
   */
  bool owning_undo();

}  // namespace platf::sdr_white
