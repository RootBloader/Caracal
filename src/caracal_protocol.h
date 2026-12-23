#pragma once

#include <cstdint>
#include <string_view>

namespace caracal_protocol {
  // 3 adds Universal Clipboard, 4 adds Caracal Crate, 5 adds the paired
  // restart route, and 6 adds rich copies (images and styled text) on the
  // clipboard's own blob routes and drops `/crate/digest`. All use the existing
  // TLS API port, with no new listener or firewall rule.
  inline constexpr int VERSION = 6;

  inline constexpr std::uint16_t API_PORT = 9411;
  inline constexpr std::uint16_t RTSP_PORT = 9412;
  inline constexpr std::uint16_t CONTROL_PORT = 9413;
  inline constexpr std::uint16_t VIDEO_PORT = 9414;
  inline constexpr std::uint16_t AUDIO_PORT = 9415;

  inline constexpr std::string_view BONJOUR_SERVICE_TYPE = "_caracal._tcp";
}  // namespace caracal_protocol
