/**
 * @file src/platform/windows/mic_decoder.cpp
 * @brief Definitions for client microphone packet order, loss and decoding.
 */
// class header include
#include "mic_decoder.h"

// standard includes
#include <algorithm>
#include <iterator>
#include <utility>

namespace platf::steam_audio {

  namespace {

    /**
     * @brief Distance between two packet numbers, across the wrap at 32 bits.
     *
     * @param sequence Packet number to place.
     * @param reference Packet number to measure from.
     * @return Packets that `sequence` is ahead of `reference`; negative when it's behind.
     */
    std::int32_t ahead_of(std::uint32_t sequence, std::uint32_t reference) {
      return static_cast<std::int32_t>(sequence - reference);
    }

    /**
     * @brief Whether a packet carries a copy of the one before it.
     *
     * @param opus Encoded packet.
     * @return `true` when the previous packet can be decoded from this one.
     */
    bool carries_previous(const std::vector<std::uint8_t> &opus) {
      const auto length = static_cast<opus_int32>(opus.size());
      const unsigned char *frames[48];
      opus_int16 sizes[48];

      // opus_packet_has_lbrr reads the first byte of the first frame, and a packet of
      // silence can end before it.
      return opus_packet_parse(opus.data(), length, nullptr, frames, sizes, nullptr) > 0 &&
             sizes[0] > 0 &&
             opus_packet_has_lbrr(opus.data(), length) == 1;
    }

  }  // namespace

  std::size_t mic_queue_t::push(std::uint32_t sequence, std::vector<std::uint8_t> opus) {
    std::size_t dropped = 0;
    while (!packets.empty() && packets.size() >= depth) {
      packets.pop_front();
      overflowed = true;
      ++dropped;
    }

    auto position = packets.end();
    while (position != packets.begin()) {
      const auto ahead = ahead_of(sequence, std::prev(position)->sequence);
      if (ahead >= 0 || ahead < -MIC_LATE_WINDOW) {
        break;
      }
      --position;
    }
    packets.insert(position, mic_packet_t {sequence, std::move(opus)});
    return dropped;
  }

  std::optional<mic_packet_t> mic_queue_t::pop() {
    if (packets.empty()) {
      return std::nullopt;
    }
    auto packet = std::move(packets.front());
    packets.pop_front();
    packet.after_overflow = std::exchange(overflowed, false);
    return packet;
  }

  void mic_queue_t::clear() {
    packets.clear();
    overflowed = false;
  }

  mic_decision_t mic_sequencer_t::arrive(std::uint32_t sequence, bool after_overflow, int frame_samples) {
    if (!last) {
      last = sequence;
      return {mic_action_e::restart};
    }

    const auto ahead = ahead_of(sequence, *last);
    if (ahead == 0) {
      repeats = std::min(repeats + 1, unnumbered_repeats);
      return {repeats < unnumbered_repeats ? mic_action_e::drop : mic_action_e::play};
    }
    repeats = 0;

    if (ahead < 0 && ahead >= -MIC_LATE_WINDOW && ++late_run < late_restart) {
      return {mic_action_e::drop};
    }
    late_run = 0;
    last = sequence;
    if (ahead < 0) {
      return {mic_action_e::restart};
    }

    const auto missing = static_cast<std::uint32_t>(ahead) - 1;
    if (missing == 0) {
      return {mic_action_e::play};
    }
    if (missing > static_cast<std::uint32_t>(std::max(1, MIC_MAX_REBUILT_SAMPLES / frame_samples))) {
      return {mic_action_e::restart};
    }
    if (after_overflow) {
      return {mic_action_e::play};
    }
    return {mic_action_e::rebuild, missing};
  }

  void mic_sequencer_t::damaged() {
    // A client that doesn't count has no next number for the gap to show up in.
    if (last && repeats == 0) {
      --*last;
    }
  }

  void mic_sequencer_t::reset() {
    last.reset();
    repeats = 0;
    late_run = 0;
  }

  int mic_decoder_t::open() {
    int error = OPUS_OK;
    decoder.reset(opus_decoder_create(MIC_SAMPLE_RATE, 1, &error));
    if (error == OPUS_OK && !decoder) {
      error = OPUS_ALLOC_FAIL;
    }
    return error;
  }

  void mic_decoder_t::reset() {
    opus_decoder_ctl(decoder.get(), OPUS_RESET_STATE);
    sequencer.reset();
  }

  int mic_decoder_t::decode(const mic_packet_t &packet, const play_t &play) {
    const auto data = packet.opus.data();
    const auto length = static_cast<opus_int32>(packet.opus.size());

    const auto decision = sequencer.arrive(packet.sequence, packet.after_overflow, frame_samples);
    if (decision.action == mic_action_e::drop) {
      ++totals.late;
      return 0;
    }
    if (decision.action == mic_action_e::restart) {
      opus_decoder_ctl(decoder.get(), OPUS_RESET_STATE);
    }

    for (auto left = decision.missing; left > 0; --left) {
      // The copy is only of the packet right before this one.
      int frames = 0;
      if (left == 1 && carries_previous(packet.opus)) {
        frames = opus_decode_float(decoder.get(), data, length, pcm.data(), frame_samples, 1);
      }
      if (frames > 0) {
        ++totals.recovered;
      } else {
        frames = opus_decode_float(decoder.get(), nullptr, 0, pcm.data(), frame_samples, 0);
        if (frames <= 0) {
          continue;
        }
        ++totals.concealed;
      }
      play(pcm.data(), frames, left);
    }

    const int frames = opus_decode_float(decoder.get(), data, length, pcm.data(), MIC_MAX_FRAME_SAMPLES, 0);
    if (frames <= 0) {
      sequencer.damaged();
      return frames < 0 ? frames : OPUS_INVALID_PACKET;
    }
    frame_samples = frames;
    play(pcm.data(), frames, 0);
    return frames;
  }

}  // namespace platf::steam_audio
