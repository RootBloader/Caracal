/**
 * @file src/platform/windows/mic_decoder.h
 * @brief Packet order, loss and decoding for the client microphone, free of any Windows dependency.
 *
 * Packets are decoded as they arrive. Holding each one back to wait for a late
 * neighbor would add a packet of delay to the whole stream, so order is only put
 * right among packets that are already queued. Everything else is judged from the
 * sequence number: a short gap is rebuilt, a long one is skipped, and a packet whose
 * place has already been played is dropped.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

// lib includes
#include <opus/opus.h>

namespace platf::steam_audio {

  constexpr int MIC_SAMPLE_RATE = 48000;  ///< Rate the client encodes at, and the pin rate.
  constexpr int MIC_MAX_FRAME_SAMPLES = 2880;  ///< The longest Opus frame the client can send, 60 ms at 48 kHz.
  constexpr int MIC_MAX_REBUILT_SAMPLES = 4800;  ///< The longest gap worth rebuilding, 100 ms at 48 kHz.

  /**
   * @brief How far behind a packet can be and still count as late, in packets.
   *
   * Further back than this, or late this many times over, the client has started counting again.
   */
  constexpr std::int32_t MIC_LATE_WINDOW = 64;

  /**
   * @brief One client microphone packet waiting to be decoded.
   */
  struct mic_packet_t {
    std::uint32_t sequence = 0;  ///< The client's packet number.
    std::vector<std::uint8_t> opus;  ///< Encoded audio.
    bool after_overflow = false;  ///< The packets before it were dropped here, not lost on the way.
  };

  /**
   * @brief Bounded queue between the network and the decoder, in sequence order.
   */
  class mic_queue_t {
  public:
    /**
     * @brief Create an empty queue.
     *
     * @param depth Most packets it holds.
     */
    explicit mic_queue_t(std::size_t depth):
        depth {depth} {
    }

    /**
     * @brief Queue a packet, ahead of any later ones that overtook it.
     *
     * A full queue drops from the front. The newest audio is the audio somebody is
     * waiting to hear, and the oldest is already late.
     *
     * @param sequence The client's packet number.
     * @param opus Encoded audio.
     * @return Packets dropped to make room.
     */
    std::size_t push(std::uint32_t sequence, std::vector<std::uint8_t> opus);

    /**
     * @brief Take the next packet.
     *
     * @return The packet, or nothing when the queue is empty.
     */
    std::optional<mic_packet_t> pop();

    /**
     * @brief Drop everything queued.
     */
    void clear();

    /**
     * @brief Whether nothing is queued.
     *
     * @return `true` when there is nothing to pop.
     */
    bool empty() const {
      return packets.empty();
    }

    /**
     * @brief Packets queued.
     *
     * @return How many packets can be popped.
     */
    std::size_t size() const {
      return packets.size();
    }

  private:
    std::size_t depth;
    std::deque<mic_packet_t> packets;
    bool overflowed = false;  ///< Packets were dropped since the last pop.
  };

  /**
   * @brief What to do with a packet, judged by its sequence number.
   */
  enum class mic_action_e {
    play,  ///< Decode it as the continuation of the last one.
    rebuild,  ///< Rebuild the missing packets before it, then decode it.
    restart,  ///< Reset the decoder, then decode it.
    drop,  ///< Its place has been played already.
  };

  /**
   * @brief A decision about one packet.
   */
  struct mic_decision_t {
    mic_action_e action;  ///< What to do.
    std::uint32_t missing = 0;  ///< Packets to rebuild first.

    bool operator==(const mic_decision_t &) const = default;
  };

  /**
   * @brief Judges each packet by its place in the client's 32-bit packet count.
   *
   * The client counts the packets it sends, so a mute leaves no gap: the first packet
   * after it has the next number.
   */
  class mic_sequencer_t {
  public:
    /**
     * @brief Judge the packet that was just taken from the queue.
     *
     * @param sequence The client's packet number.
     * @param after_overflow Whether the queue dropped the packets before it. That gap means
     *        audio is arriving faster than it plays, so rebuilding it would add to the backlog.
     * @param frame_samples Samples in the last packet decoded, at 48 kHz.
     * @return What to do with it.
     */
    mic_decision_t arrive(std::uint32_t sequence, bool after_overflow, int frame_samples);

    /**
     * @brief Note that the packet just judged wouldn't decode, so the next one finds it missing.
     */
    void damaged();

    /**
     * @brief Forget the count, as before the first packet.
     */
    void reset();

  private:
    /// The same number this many times over isn't a duplicate, it's a client that doesn't count.
    static constexpr int unnumbered_repeats = 3;
    /// Late packets in a row that mean the client's count started again.
    static constexpr int late_restart = 16;

    std::optional<std::uint32_t> last;
    int repeats = 0;
    int late_run = 0;
  };

  /**
   * @brief Totals of what the network did to the microphone.
   */
  struct mic_loss_t {
    std::uint64_t recovered = 0;  ///< Lost packets decoded from the copy in the packet after them.
    std::uint64_t concealed = 0;  ///< Lost packets the decoder extrapolated.
    std::uint64_t late = 0;  ///< Duplicates, and packets that came after their place was played.
  };

  /**
   * @brief Decodes microphone packets and fills in for lost ones.
   */
  class mic_decoder_t {
  public:
    /**
     * @brief Receives one decoded frame.
     *
     * The samples are mono at 48 kHz and may be changed in place. The last argument is
     * how many more frames the same packet still brings, which is zero unless this one
     * stands in for a lost packet.
     */
    using play_t = std::function<void(float *samples, int frames, std::size_t following)>;

    /**
     * @brief Create the Opus decoder.
     *
     * @return OPUS_OK, or the Opus error.
     */
    int open();

    /**
     * @brief Forget everything decoded so far, as before the first packet.
     */
    void reset();

    /**
     * @brief Decode one packet, and before it whatever is missing in front of it.
     *
     * @param packet Packet taken from the queue.
     * @param play Called for each frame, in the order they're to be played.
     * @return Samples decoded from the packet itself, zero when it was dropped, or the
     *         Opus error when it wouldn't decode.
     */
    int decode(const mic_packet_t &packet, const play_t &play);

    /**
     * @brief Totals since the decoder was created.
     *
     * @return The counters.
     */
    const mic_loss_t &loss() const {
      return totals;
    }

  private:
    /**
     * @brief Destroys an Opus decoder.
     */
    struct destroy_t {
      void operator()(OpusDecoder *decoder) const {
        opus_decoder_destroy(decoder);
      }
    };

    std::unique_ptr<OpusDecoder, destroy_t> decoder;
    mic_sequencer_t sequencer;
    mic_loss_t totals;
    std::vector<float> pcm = std::vector<float>(MIC_MAX_FRAME_SAMPLES);
    int frame_samples = MIC_SAMPLE_RATE / 50;  ///< Size of the last packet decoded; 20 ms until there is one.
  };

}  // namespace platf::steam_audio
