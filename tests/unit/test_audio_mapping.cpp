/**
 * @file tests/unit/test_audio_mapping.cpp
 * @brief Test src/audio_mapping.h.
 */
#include "src/audio_mapping.h"

#include <algorithm>
#include <cstdint>
#include <gtest/gtest.h>
#include <vector>

namespace {
  using mapping_t = std::vector<std::uint8_t>;

  // The encoder's own order, which is also what the client's decoder needs.
  const mapping_t surround51 {0, 1, 2, 3, 4, 5};
  const mapping_t surround71 {0, 1, 2, 3, 4, 5, 6, 7};

  mapping_t advertise(const mapping_t &mapping, const bool normal_surround) {
    const auto advertised = audio::advertised_mapping(mapping, normal_surround);
    return {advertised.begin(), advertised.begin() + mapping.size()};
  }

  /**
   * @brief What a Moonlight client does to a normal quality surround mapping.
   *
   * Mirrors NormalQualityOpusConfig in moonlight-common-c's RtspConnection.c: the last
   * channel moves to index 3 and everything from index 3 slides up by one.
   */
  mapping_t client_mapping(const mapping_t &advertised) {
    auto mapping = advertised;
    mapping[3] = advertised.back();
    std::copy(advertised.begin() + 3, advertised.end() - 1, mapping.begin() + 4);
    return mapping;
  }
}  // namespace

TEST(AudioMappingTest, ClientsRecoverTheNormalQualitySurroundMappings) {
  EXPECT_EQ(client_mapping(advertise(surround51, true)), surround51);
  EXPECT_EQ(client_mapping(advertise(surround71, true)), surround71);
}

TEST(AudioMappingTest, OtherMappingsAreAdvertisedAsEncoded) {
  EXPECT_EQ(advertise({0, 1}, false), (mapping_t {0, 1}));
  EXPECT_EQ(advertise(surround51, false), surround51);
  EXPECT_EQ(advertise(surround71, false), surround71);
}
