/**
 * @file tests/unit/platform/windows/test_mic_decoder.cpp
 * @brief Test src/platform/windows/mic_decoder.*.
 */
#include "src/platform/windows/mic_decoder.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <numbers>
#include <utility>
#include <vector>

using namespace platf::steam_audio;

namespace {
  constexpr int packet_samples = 960;  // 20 ms, what the client sends
  constexpr mic_decision_t play {mic_action_e::play};
  constexpr mic_decision_t restart {mic_action_e::restart};
  constexpr mic_decision_t drop {mic_action_e::drop};

  constexpr mic_decision_t rebuild(const std::uint32_t missing) {
    return {mic_action_e::rebuild, missing};
  }

  mic_decision_t arrive(mic_sequencer_t &sequencer, const std::uint32_t sequence) {
    return sequencer.arrive(sequence, false, packet_samples);
  }

  /**
   * @brief A sequencer that has already played one packet.
   */
  mic_sequencer_t after(const std::uint32_t sequence) {
    mic_sequencer_t sequencer;
    arrive(sequencer, sequence);
    return sequencer;
  }

  /**
   * @brief Take everything out of a queue and list the sequence numbers.
   */
  std::vector<std::uint32_t> drain(mic_queue_t &queue) {
    std::vector<std::uint32_t> sequences;
    while (const auto packet = queue.pop()) {
      sequences.push_back(packet->sequence);
    }
    return sequences;
  }

  /**
   * @brief Encode a voiced sound with syllables, set up the way the client's encoder is.
   */
  std::vector<mic_packet_t> encode_speech(const int count) {
    int error = OPUS_OK;
    const std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder {
      opus_encoder_create(MIC_SAMPLE_RATE, 1, OPUS_APPLICATION_VOIP, &error),
      opus_encoder_destroy
    };
    if (!encoder || error != OPUS_OK) {
      return {};
    }
    opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(24000));
    opus_encoder_ctl(encoder.get(), OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(encoder.get(), OPUS_SET_PACKET_LOSS_PERC(10));

    std::vector<mic_packet_t> packets;
    std::vector<float> pcm(packet_samples);
    int sample = 0;
    for (int index = 0; index < count; ++index) {
      for (auto &value : pcm) {
        const double time = (double) sample++ / MIC_SAMPLE_RATE;
        const double syllable = 0.55 + 0.45 * std::sin(2 * std::numbers::pi * 4 * time);
        double voice = 0;
        for (int harmonic = 1; harmonic <= 12; ++harmonic) {
          voice += std::sin(2 * std::numbers::pi * 140 * harmonic * time) / harmonic;
        }
        value = (float) (0.25 * syllable * voice);
      }

      mic_packet_t packet {(std::uint32_t) index + 1, std::vector<std::uint8_t>(1275)};
      const auto length = opus_encode_float(encoder.get(), pcm.data(), packet_samples, packet.opus.data(), (opus_int32) packet.opus.size());
      if (length <= 0) {
        return {};
      }
      packet.opus.resize(length);
      packets.push_back(std::move(packet));
    }
    return packets;
  }

  /**
   * @brief Everything one decoder played, frame by frame.
   */
  struct playback_t {
    playback_t() {
      EXPECT_EQ(decoder.open(), OPUS_OK);
    }

    int feed(const mic_packet_t &packet) {
      return decoder.decode(packet, [this](float *samples, int count, std::size_t following) {
        frames.emplace_back(samples, samples + count);
        still_to_come.push_back(following);
      });
    }

    mic_decoder_t decoder;
    std::vector<std::vector<float>> frames;
    std::vector<std::size_t> still_to_come;
  };

  double energy(const std::vector<float> &samples) {
    double sum = 0;
    for (const auto sample : samples) {
      sum += (double) sample * sample;
    }
    return sum;
  }

  double error_energy(const std::vector<float> &actual, const std::vector<float> &expected) {
    double sum = 0;
    for (std::size_t i = 0; i < std::min(actual.size(), expected.size()); ++i) {
      const double difference = (double) actual[i] - expected[i];
      sum += difference * difference;
    }
    return sum;
  }

  /**
   * @brief A packet whose copy of the one before it is present and worth hearing.
   */
  std::size_t packet_after_speech(const std::vector<mic_packet_t> &packets, const std::vector<std::vector<float>> &frames) {
    for (std::size_t index = 10; index < packets.size(); ++index) {
      const auto &opus = packets[index].opus;
      if (opus_packet_has_lbrr(opus.data(), (opus_int32) opus.size()) == 1 && energy(frames[index - 1]) > 1) {
        return index;
      }
    }
    return 0;
  }
}  // namespace

TEST(MicSequencerTest, PacketsInOrderArePlayed) {
  mic_sequencer_t sequencer;
  EXPECT_EQ(arrive(sequencer, 1), restart);
  for (std::uint32_t sequence = 2; sequence < 100; ++sequence) {
    EXPECT_EQ(arrive(sequencer, sequence), play);
  }
}

TEST(MicSequencerTest, AShortGapIsRebuilt) {
  auto sequencer = after(10);
  EXPECT_EQ(arrive(sequencer, 12), rebuild(1));
  EXPECT_EQ(arrive(sequencer, 13), play);
  EXPECT_EQ(arrive(sequencer, 19), rebuild(5));
}

TEST(MicSequencerTest, ALongGapRestartsTheDecoder) {
  auto sequencer = after(10);
  EXPECT_EQ(arrive(sequencer, 17), restart);
  EXPECT_EQ(arrive(sequencer, 18), play);
}

TEST(MicSequencerTest, TheLongestRebuiltGapDependsOnThePacketDuration) {
  EXPECT_EQ(after(10).arrive(12, false, 2880), rebuild(1));
  EXPECT_EQ(after(10).arrive(13, false, 2880), restart);
  EXPECT_EQ(after(10).arrive(21, false, 480), rebuild(10));
  EXPECT_EQ(after(10).arrive(22, false, 480), restart);
}

TEST(MicSequencerTest, DuplicatesAreDropped) {
  auto sequencer = after(10);
  EXPECT_EQ(arrive(sequencer, 10), drop);
  EXPECT_EQ(arrive(sequencer, 11), play);
  EXPECT_EQ(arrive(sequencer, 10), drop);
  EXPECT_EQ(arrive(sequencer, 11), drop);
  EXPECT_EQ(arrive(sequencer, 12), play);
}

TEST(MicSequencerTest, ASwappedPacketIsDroppedOnceItsPlaceIsRebuilt) {
  auto sequencer = after(10);
  EXPECT_EQ(arrive(sequencer, 12), rebuild(1));
  EXPECT_EQ(arrive(sequencer, 11), drop);
  EXPECT_EQ(arrive(sequencer, 13), play);
}

TEST(MicSequencerTest, TheCountWrapsAt32Bits) {
  auto sequencer = after(0xFFFFFFFE);
  EXPECT_EQ(arrive(sequencer, 0xFFFFFFFF), play);
  EXPECT_EQ(arrive(sequencer, 0), play);
  EXPECT_EQ(arrive(sequencer, 0xFFFFFFFF), drop);
  EXPECT_EQ(arrive(sequencer, 1), play);

  sequencer = after(0xFFFFFFFF);
  EXPECT_EQ(arrive(sequencer, 1), rebuild(1));
}

TEST(MicSequencerTest, AClientThatStartsCountingAgainIsPlayed) {
  auto sequencer = after(5000);
  EXPECT_EQ(arrive(sequencer, 1), restart);
  EXPECT_EQ(arrive(sequencer, 2), play);

  // Close behind the old count it looks late at first.
  sequencer = after(40);
  int dropped = 0;
  std::uint32_t sequence = 1;
  while (arrive(sequencer, sequence) == drop) {
    ++sequence;
    ASSERT_LT(++dropped, 20);
  }
  EXPECT_EQ(arrive(sequencer, sequence + 1), play);
}

TEST(MicSequencerTest, AClientThatDoesNotCountIsPlayed) {
  for (const std::uint32_t constant : {0u, 7u}) {
    mic_sequencer_t sequencer;
    int played = 0;
    for (int packet = 0; packet < 100; ++packet) {
      played += arrive(sequencer, constant) != drop;
    }
    EXPECT_EQ(played, 98);
  }
}

TEST(MicSequencerTest, AGapTheQueueMadeIsNotRebuilt) {
  EXPECT_EQ(after(10).arrive(13, true, packet_samples), play);
  EXPECT_EQ(after(10).arrive(40, true, packet_samples), restart);
}

TEST(MicSequencerTest, APacketThatWouldNotDecodeIsMissingForTheNextOne) {
  auto sequencer = after(10);
  EXPECT_EQ(arrive(sequencer, 11), play);
  sequencer.damaged();
  EXPECT_EQ(arrive(sequencer, 12), rebuild(1));
  EXPECT_EQ(arrive(sequencer, 13), play);
}

TEST(MicQueueTest, SwappedPacketsArePutInOrder) {
  mic_queue_t queue {25};
  for (const std::uint32_t sequence : {1, 3, 2, 4, 6, 7, 5}) {
    EXPECT_EQ(queue.push(sequence, {0}), 0u);
  }
  EXPECT_EQ(drain(queue), (std::vector<std::uint32_t> {1, 2, 3, 4, 5, 6, 7}));
}

TEST(MicQueueTest, OrderHoldsAcrossTheWrap) {
  mic_queue_t queue {25};
  for (const std::uint32_t sequence : {0xFFFFFFFEu, 0u, 0xFFFFFFFFu, 1u}) {
    queue.push(sequence, {0});
  }
  EXPECT_EQ(drain(queue), (std::vector<std::uint32_t> {0xFFFFFFFE, 0xFFFFFFFF, 0, 1}));
}

TEST(MicQueueTest, ACountThatStartsAgainStaysInArrivalOrder) {
  mic_queue_t queue {25};
  for (const std::uint32_t sequence : {5000, 5001, 1, 2}) {
    queue.push(sequence, {0});
  }
  EXPECT_EQ(drain(queue), (std::vector<std::uint32_t> {5000, 5001, 1, 2}));
}

TEST(MicQueueTest, PacketsWithoutACountStayInArrivalOrder) {
  mic_queue_t queue {25};
  for (std::uint8_t marker = 0; marker < 4; ++marker) {
    queue.push(0, {marker});
  }
  for (std::uint8_t marker = 0; marker < 4; ++marker) {
    const auto packet = queue.pop();
    ASSERT_TRUE(packet.has_value());
    EXPECT_EQ(packet->opus, (std::vector<std::uint8_t> {marker}));
  }
}

TEST(MicQueueTest, AFullQueueDropsTheOldestAndMarksTheGap) {
  mic_queue_t queue {3};
  std::size_t dropped = 0;
  for (std::uint32_t sequence = 1; sequence <= 5; ++sequence) {
    dropped += queue.push(sequence, {0});
  }
  EXPECT_EQ(dropped, 2u);
  EXPECT_EQ(queue.size(), 3u);

  const auto first = queue.pop();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->sequence, 3u);
  EXPECT_TRUE(first->after_overflow);

  const auto second = queue.pop();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->sequence, 4u);
  EXPECT_FALSE(second->after_overflow);
}

TEST(MicDecoderTest, ALostPacketIsRecoveredFromTheNextOne) {
  const auto packets = encode_speech(60);
  ASSERT_EQ(packets.size(), 60u);

  playback_t complete;
  for (const auto &packet : packets) {
    ASSERT_EQ(complete.feed(packet), packet_samples);
  }
  ASSERT_EQ(complete.frames.size(), packets.size());

  const auto next = packet_after_speech(packets, complete.frames);
  ASSERT_GT(next, 0u) << "the encoder put no copy of the previous packet in any packet";
  const auto lost = next - 1;

  playback_t lossy;
  for (std::size_t index = 0; index < packets.size(); ++index) {
    if (index != lost) {
      EXPECT_EQ(lossy.feed(packets[index]), packet_samples);
    }
  }

  // The lost packet's place is filled, so everything after it keeps its time.
  ASSERT_EQ(lossy.frames.size(), packets.size());
  EXPECT_EQ(lossy.still_to_come[lost], 1u);
  EXPECT_EQ(lossy.still_to_come[next], 0u);
  EXPECT_EQ(lossy.decoder.loss().recovered, 1u);
  EXPECT_EQ(lossy.decoder.loss().concealed, 0u);

  // Silence would be wrong by the whole energy of what was lost.
  EXPECT_LT(error_energy(lossy.frames[lost], complete.frames[lost]), energy(complete.frames[lost]));
}

TEST(MicDecoderTest, ARunOfLostPacketsIsConcealedThenRecovered) {
  const auto packets = encode_speech(60);
  ASSERT_EQ(packets.size(), 60u);

  playback_t complete;
  for (const auto &packet : packets) {
    complete.feed(packet);
  }
  const auto next = packet_after_speech(packets, complete.frames);
  ASSERT_GT(next, 0u);

  playback_t lossy;
  for (std::size_t index = 0; index < packets.size(); ++index) {
    if (index + 3 < next || index >= next) {
      lossy.feed(packets[index]);
    }
  }
  EXPECT_EQ(lossy.frames.size(), packets.size());
  EXPECT_EQ(lossy.decoder.loss().recovered, 1u);
  EXPECT_EQ(lossy.decoder.loss().concealed, 2u);
}

TEST(MicDecoderTest, ALongGapIsSkipped) {
  const auto packets = encode_speech(40);
  ASSERT_EQ(packets.size(), 40u);

  playback_t playback;
  playback.feed(packets[0]);
  playback.feed(packets[30]);
  EXPECT_EQ(playback.frames.size(), 2u);
  EXPECT_EQ(playback.decoder.loss().recovered, 0u);
  EXPECT_EQ(playback.decoder.loss().concealed, 0u);
}

TEST(MicDecoderTest, DuplicateAndLatePacketsAreNotPlayed) {
  const auto packets = encode_speech(5);
  ASSERT_EQ(packets.size(), 5u);

  playback_t playback;
  playback.feed(packets[0]);
  playback.feed(packets[1]);
  EXPECT_EQ(playback.feed(packets[1]), 0);
  EXPECT_EQ(playback.feed(packets[0]), 0);
  EXPECT_EQ(playback.feed(packets[2]), packet_samples);
  EXPECT_EQ(playback.frames.size(), 3u);
  EXPECT_EQ(playback.decoder.loss().late, 2u);
}

TEST(MicDecoderTest, ADamagedPacketIsFilledInByTheNextOne) {
  const auto packets = encode_speech(20);
  ASSERT_EQ(packets.size(), 20u);

  playback_t playback;
  for (std::size_t index = 0; index < packets.size(); ++index) {
    if (index == 12) {
      // A header that promises frames and a frame count of zero.
      EXPECT_LT(playback.feed({packets[index].sequence, {0x03, 0x00}}), 0);
    } else {
      EXPECT_EQ(playback.feed(packets[index]), packet_samples);
    }
  }
  EXPECT_EQ(playback.frames.size(), packets.size());
  EXPECT_EQ(playback.decoder.loss().recovered + playback.decoder.loss().concealed, 1u);
}

TEST(MicDecoderTest, APacketWithNoAudioInItIsSafeToInspect) {
  const auto packets = encode_speech(3);
  ASSERT_EQ(packets.size(), 3u);

  playback_t playback;
  playback.feed(packets[0]);
  // A header alone, after a gap: there is no first byte of audio to look for a copy in.
  EXPECT_GT(playback.feed({3, {packets[2].opus.front()}}), 0);
  EXPECT_EQ(playback.decoder.loss().concealed, 1u);
}

TEST(MicDecoderTest, ResettingForgetsTheCount) {
  const auto packets = encode_speech(10);
  ASSERT_EQ(packets.size(), 10u);

  playback_t playback;
  playback.feed(packets[8]);
  playback.decoder.reset();
  EXPECT_EQ(playback.feed(packets[2]), packet_samples);
  EXPECT_EQ(playback.feed(packets[3]), packet_samples);
  EXPECT_EQ(playback.decoder.loss().late, 0u);
}
