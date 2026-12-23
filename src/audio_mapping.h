/**
 * @file src/audio_mapping.h
 * @brief Opus channel mappings as Moonlight clients expect them advertised.
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace audio {

  constexpr std::size_t max_mapped_channels = 8;  ///< Channels in 7.1, the largest layout streamed.

  /**
   * @brief Channel mapping to advertise for one surround stream configuration.
   *
   * GFE advertises an incorrect mapping for the normal quality surround configurations, so
   * Moonlight moves the last channel to index 3 and slides the rest up by one. The normal
   * quality mappings are rotated the other way here to cancel that out. The rotation has to
   * cover every channel, because the client's does.
   *
   * @param mapping Mapping the encoder uses, one entry per channel.
   * @param normal_surround Whether this is 5.1 or 7.1 at normal quality.
   * @return Mapping whose first `mapping.size()` entries are valid.
   */
  inline std::array<std::uint8_t, max_mapped_channels> advertised_mapping(std::span<const std::uint8_t> mapping, bool normal_surround) {
    std::array<std::uint8_t, max_mapped_channels> advertised {};
    const auto end = std::copy(mapping.begin(), mapping.end(), advertised.begin());
    if (normal_surround) {
      std::rotate(advertised.begin() + 3, advertised.begin() + 4, end);
    }
    return advertised;
  }

}  // namespace audio
