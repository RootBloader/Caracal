/**
 * @file globals.h
 * @brief Declarations for globally accessible variables and functions.
 */
#pragma once

// standard includes
#include <atomic>

// local includes
#include "entry_handler.h"
#include "thread_pool.h"

/**
 * @brief A thread pool for processing tasks.
 *
 * **One thread**, and the input message pump is one of its tasks -
 * `input::passthrough` pushes `passthrough_next_message` here and that task
 * re-pushes itself. So anything queued here that blocks, or that does bulk I/O,
 * does not merely wait its turn: it stops input for as long as it runs.
 */
extern thread_pool_util::ThreadPool task_pool;

/**
 * @brief A thread pool for Caracal Crate, separate from the one input uses.
 *
 * Crate's work is the opposite shape to everything else on `task_pool`. A pull
 * request is a **long poll** that waits up to twenty seconds for somebody to
 * paste; a commit hashes a file that may be gigabytes; a range does real disk
 * I/O. None of that can share a single-threaded pool with the input pump.
 *
 * Measured, and it is not subtle: with the client holding a pull poll open for
 * the life of a session - which it does, that is how a lazy paste is asked for -
 * the one `task_pool` thread was parked essentially always, and the stream
 * delivered about one input message every twenty seconds. Three streams in a
 * row, input frozen in all three.
 *
 * Six threads: four concurrent ranges is the protocol's ceiling, plus the
 * standing poll, plus one so a commit's hash never queues behind them.
 */
extern thread_pool_util::ThreadPool crate_pool;

/**
 * @brief Whether the native Windows cursor is composed into the capture.
 *
 * Nothing writes it any more, so it is always true and the cursor is always
 * composed. It survives as a variable rather than a constant because the
 * capture backends take it per frame and Desktop Duplication genuinely branches
 * on it, so folding it away would mean editing the `capture` and `snapshot`
 * signatures across every backend for no behavioural gain and a large merge
 * surface against upstream.
 *
 * Two things used to drive it: a Cursor Sync client override, and upstream's
 * Control-Alt-Shift-N host chord. Both were removed. The WGC backend that
 * Windows 11 23H2 and later default to accepts the flag and drops it, so
 * neither did anything on a current machine, and a setting that works only on
 * one of two capture paths is worse than no setting.
 */
extern std::atomic_bool display_cursor;

#ifdef _WIN32
  // Declare global singleton used for NVIDIA control panel modifications
  #include "platform/windows/nvprefs/nvprefs_interface.h"

/**
 * @brief A global singleton used for NVIDIA control panel modifications.
 */
extern nvprefs::nvprefs_interface nvprefs_instance;
#endif

/**
 * @brief Handles process-wide communication.
 */
namespace mail {
/**
 * @def MAIL(x)
 * @brief Macro for MAIL.
 */
#define MAIL(x) \
  constexpr auto x = std::string_view { \
    #x \
  }

  /**
   * @brief A process-wide communication mechanism.
   */
  extern safe::mail_t man;

  // Global mail
  MAIL(shutdown);  ///< Shutdown.
  MAIL(broadcast_shutdown);  ///< Broadcast shutdown.
  MAIL(video_packets);  ///< Video packets.
  MAIL(audio_packets);  ///< Audio packets.
  MAIL(switch_display);  ///< Switch display.

  // Local mail
  MAIL(touch_port);  ///< Touch port.
  MAIL(idr);  ///< IDR.
  MAIL(invalidate_ref_frames);  ///< Invalidate ref frames.
  MAIL(gamepad_feedback);  ///< Gamepad feedback.
  MAIL(hdr);  ///< HDR.
#undef MAIL

}  // namespace mail
