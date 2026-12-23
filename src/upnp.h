/**
 * @file src/upnp.h
 * @brief Declarations for UPnP port mapping.
 */
#pragma once

// standard includes
#include <string_view>

// lib includes
#include <miniupnpc/miniupnpc.h>

// local includes
#include "platform/common.h"

/**
 * @brief UPnP port mapping.
 */
namespace upnp {
  constexpr auto INET6_ADDRESS_STRLEN = 46;  ///< Protocol or platform constant for inet6 address strlen.
  constexpr auto IPv4 = 0;  ///< I pv4.
  constexpr auto IPv6 = 1;  ///< I pv6.
  constexpr auto PORT_MAPPING_LIFETIME = 3600s;  ///< GameStream port offset for port mapping lifetime.
  constexpr auto REFRESH_INTERVAL = 120s;  ///< Protocol or platform constant for refresh interval.

  /**
   * @brief Convert a port-mapping transport name to its IPv6 firewall protocol number.
   * @param protocol Port-mapping transport name.
   * @return `6` for TCP, `17` for UDP, or an empty view for an unsupported protocol.
   */
  [[nodiscard]] constexpr std::string_view ipv6_protocol_number(std::string_view protocol) noexcept {
    if (protocol == "TCP") {
      return "6";
    }
    if (protocol == "UDP") {
      return "17";
    }
    return {};
  }

  /**
   * @brief Owning pointer to miniupnpc device discovery results.
   */
  using device_t = util::safe_ptr<UPNPDev, freeUPNPDevlist>;

  KITTY_USING_MOVE_T(urls_t, UPNPUrls, , {
    FreeUPNPUrls(&el);
  });  ///< Alias for element type.

  /**
   * @brief Check whether MiniUPnPc returned an IGD that can be used for mappings.
   * @param status Return value from UPNP_GetValidIGD().
   * @return `true` for connected, private-address, and disconnected IGDs.
   */
  [[nodiscard]] constexpr bool is_usable_igd_status(int status) noexcept {
#if (MINIUPNPC_API_VERSION >= 18)
    return status == UPNP_CONNECTED_IGD ||
           status == UPNP_PRIVATEIP_IGD ||
           status == UPNP_DISCONNECTED_IGD;
#else
    return status == 1 || status == 2;
#endif
  }

  /**
   * @brief Check whether MiniUPnPc says the selected IGD has a public IPv4 WAN.
   * @param status Return value from UPNP_GetValidIGD().
   * @return `true` only for a connected IGD with a non-private WAN address.
   */
  [[nodiscard]] constexpr bool has_public_wan_status(int status) noexcept {
#if (MINIUPNPC_API_VERSION >= 18)
    return status == UPNP_CONNECTED_IGD;
#else
    return status == 1;
#endif
  }

  /**
   * @brief Get the valid IGD status.
   * @param device The device.
   * @param urls The URLs.
   * @param data The IGD data.
   * @param lan_addr The LAN address.
   * @return The UPnP Status.
   * @retval 0 No IGD found.
   * @retval 1 A valid connected IGD has been found.
   * @retval 2 A valid connected IGD has been found with a private external address.
   * @retval 3 A valid IGD has been found but it reported as not connected.
   * @retval 4 An UPnP device has been found but was not recognized as an IGD.
   */
  int UPNP_GetValidIGDStatus(device_t &device, urls_t *urls, IGDdatas *data, std::array<char, INET6_ADDRESS_STRLEN> &lan_addr);

  /**
   * @brief Start UPnP port mapping and return its shutdown guard.
   *
   * @return Start status.
   */
  [[nodiscard]] std::unique_ptr<platf::deinit_t> start();
}  // namespace upnp
