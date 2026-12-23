/**
 * @file src/platform/windows/sdr_white_level.cpp
 * @brief Session-scoped pin of the Windows SDR content brightness.
 */
#include "sdr_white_level.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "src/config.h"
#include "src/logging.h"
#include "src/state_storage.h"

#include "utf_utils.h"
#include "virtual_display.h"

namespace platf::sdr_white {

  using namespace std::literals;

  namespace {
    struct pin_state_t {
      bool owning = false;
      std::wstring monitor_device_path;
      std::uint32_t previous_nits = 0;
      std::uint32_t applied_nits = 0;
    };

    std::mutex &pin_mutex() {
      static std::mutex mutex;
      return mutex;
    }

    pin_state_t &pin_state() {
      static pin_state_t state;
      return state;
    }

    /// Bumped by every restore. A pin thread carries the value it was launched
    /// under; one that finds the number moved belongs to a session that has
    /// already ended and must not touch the slider.
    ///
    /// The mutex alone does not order this: restore_and_clear_undo only waits
    /// for a pin that already holds it. A pin still starting up, or queued behind
    /// the mutex, ran after the restore had found nothing to undo, and left the
    /// slider pinned with no session left to put it back.
    std::atomic<std::uint64_t> &pin_generation() {
      static std::atomic<std::uint64_t> generation {0};
      return generation;
    }

    /// The display this session streams from.
    ///
    /// Deliberately routed through VDISPLAY::resolveStreamedMonitorDevicePath
    /// rather than resolved here: a virtual display does not exist when the
    /// session begins and is not addressable the instant it is created, and
    /// that helper already waits. Pinning before the display is ready would
    /// silently do nothing on the first stream after a cold start.
    std::optional<std::wstring> streamed_monitor_path() {
      const auto output = config::runtime_output_name_override().value_or(config::video.output_name);
      const bool is_virtual =
        config::video.virtual_display_mode != config::video_t::virtual_display_mode_e::disabled;

      std::optional<std::wstring> display_name;
      if (!output.empty()) {
        display_name = utf_utils::from_utf8(output);
      }
      return VDISPLAY::resolveStreamedMonitorDevicePath(display_name, std::nullopt, is_virtual);
    }

    /// The pin itself, and slow by nature: the streamed display has to become
    /// enumerable before it can be addressed, and the setter reads back to
    /// confirm. Runs off the session-start path; see apply_for_session.
    void apply_now(const int nits, const std::uint64_t generation) {
      // Whether to bother at all, checked before the slow part.
      const auto still_wanted = [generation]() {
        if (pin_generation().load(std::memory_order_acquire) != generation) {
          // The session this pin was started for has ended.
          BOOST_LOG(debug) << "SDR white level: the session ended before the pin could be applied; leaving it alone."sv;
          return false;
        }
        if (pin_state().owning) {
          // A second concurrent session must not pin over the first: it would
          // read our value as the user's and bake it in permanently on restore.
          BOOST_LOG(debug) << "SDR white level: already pinned for this session; leaving it alone."sv;
          return false;
        }
        return true;
      };

      {
        std::lock_guard<std::mutex> guard(pin_mutex());
        if (!still_wanted()) {
          return;
        }
      }

      // Resolved without the mutex. When the display never becomes addressable
      // this waits ten seconds, and restore_and_clear_undo takes the same mutex
      // from the session teardown path: holding it here made the teardown wait
      // out the whole search for a display it was about to put the level back on.
      const auto path = streamed_monitor_path();

      std::lock_guard<std::mutex> guard(pin_mutex());
      if (!still_wanted()) {
        return;
      }
      auto &state = pin_state();

      if (!path || path->empty()) {
        BOOST_LOG(warning) << "SDR white level: could not resolve the streamed display; leaving it alone."sv;
        return;
      }

      const auto current = VDISPLAY::get_sdr_white_level_nits(*path);
      if (!current) {
        // No such setting unless the display is in HDR mode. Nothing to pin,
        // and nothing worth warning about: an SDR desktop is a normal state.
        BOOST_LOG(debug) << "SDR white level: display is not in HDR mode; nothing to pin."sv;
        return;
      }

      // Write the undo record BEFORE touching anything. A crash between the two
      // leaves a recoverable trace; a crash after setting but before writing
      // would not, and the user's slider would be gone for good.
      //
      // The record names the level Windows will hold after the write, not the
      // one that was asked for. The setter clamps to the slider's range and
      // snaps to its 4-nit steps, so a request for 203 reads back as 204, and a
      // record saying 203 made the next start decide the user had moved the
      // slider since, drop the record, and leave the pin in place for good.
      const auto previous = *current;
      const auto planned = VDISPLAY::quantize_sdr_white_nits(static_cast<std::uint32_t>(nits));
      if (!statefile::save_sdr_white_undo({utf_utils::to_utf8(*path), previous, planned})) {
        // Without the record a crash would leave the pin with nothing to undo it.
        BOOST_LOG(warning) << "SDR white level: could not record the undo state; leaving the level alone."sv;
        return;
      }

      const auto result = VDISPLAY::set_sdr_white_level_nits(*path, static_cast<std::uint32_t>(nits));
      if (!result.applied) {
        statefile::clear_sdr_white_undo();
        BOOST_LOG(warning) << "SDR white level: could not pin to "sv << nits
                           << " nits (status="sv << result.status << ")."sv;
        return;
      }
      if (result.current_nits != planned) {
        // Windows settled somewhere other than the plan; the record has to say where.
        (void) statefile::save_sdr_white_undo({utf_utils::to_utf8(*path), previous, result.current_nits});
      }

      state.owning = true;
      state.monitor_device_path = *path;
      state.previous_nits = previous;
      state.applied_nits = result.current_nits;
      // A pin that leaves the value where it was is routine; log it at debug.
      auto &pin_log = result.current_nits == previous ? debug : info;
      BOOST_LOG(pin_log) << "SDR white level: pinned to "sv << result.current_nits
                         << " nits for this session (was "sv << previous << ")."sv;
    }
  }  // namespace

  void apply_for_session(const int nits) {
    if (nits <= 0) {
      return;
    }
    // Detached, because this must not sit on the session-start path. It ran
    // there once and took eleven seconds -- a second past the client's initial
    // ping timeout -- so the stream never started at all. Nothing about the
    // picture depends on this landing promptly; it is a brightness setting.
    //
    // Ordering against teardown is the mutex plus the generation: a pin that
    // already holds the mutex is waited for, so the restore sees what it did,
    // and one that does not yet hold it finds the generation moved and gives up.
    const auto generation = pin_generation().load(std::memory_order_acquire);
    std::thread([nits, generation] {
      apply_now(nits, generation);
    }).detach();
  }

  void restore_and_clear_undo() {
    // Before the lock, so a pin queued behind it is already stale when it gets in.
    pin_generation().fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> guard(pin_mutex());
    auto &state = pin_state();
    if (!state.owning) {
      return;
    }

    const auto result = VDISPLAY::set_sdr_white_level_nits(state.monitor_device_path, state.previous_nits);
    if (!result.applied) {
      // Leave the disk record in place: the next start gets another go.
      BOOST_LOG(warning) << "SDR white level: could not restore "sv << state.previous_nits
                         << " nits (status="sv << result.status << "); will retry at next start."sv;
      state = {};
      return;
    }

    auto &restore_log = state.applied_nits == state.previous_nits ? debug : info;
    BOOST_LOG(restore_log) << "SDR white level: restored to "sv << state.previous_nits << " nits."sv;
    state = {};
    // Only after the display is actually back: a crash mid-restore stays
    // recoverable rather than being forgotten.
    statefile::clear_sdr_white_undo();
  }

  void restore_from_and_delete_undo_if_exists() {
    const auto undo = statefile::load_sdr_white_undo();
    if (!undo) {
      return;
    }

    const auto path = utf_utils::from_utf8(undo->monitor_device_path);
    const auto current = VDISPLAY::get_sdr_white_level_nits(path);
    if (!current) {
      // The display is gone or is not in HDR mode. Keep the record: it costs
      // nothing and the display may come back.
      BOOST_LOG(debug) << "SDR white level: a pin is outstanding but its display is unavailable."sv;
      return;
    }

    if (*current != undo->applied_nits) {
      // Someone has moved the slider since. Their choice wins, and the record
      // has served its purpose.
      BOOST_LOG(info) << "SDR white level: an outstanding pin no longer matches the display ("sv
                      << *current << " vs "sv << undo->applied_nits << "); leaving it alone."sv;
      statefile::clear_sdr_white_undo();
      return;
    }

    const auto result = VDISPLAY::set_sdr_white_level_nits(path, undo->previous_nits);
    if (!result.applied) {
      BOOST_LOG(warning) << "SDR white level: could not undo a leftover pin (status="sv
                         << result.status << "); will retry at next start."sv;
      return;
    }
    auto &undo_log = undo->applied_nits == undo->previous_nits ? debug : info;
    BOOST_LOG(undo_log) << "SDR white level: undid a pin left by an earlier run, back to "sv
                        << undo->previous_nits << " nits."sv;
    statefile::clear_sdr_white_undo();
  }

  bool owning_undo() {
    std::lock_guard<std::mutex> guard(pin_mutex());
    return pin_state().owning;
  }

}  // namespace platf::sdr_white
