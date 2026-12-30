/**
 * @file src/upnp.cpp
 * @brief Definitions for UPnP port mapping.
 */
// standard includes
#include <stddef.h>  // workaround for type_t error in miniupnpc 2.3.3, see https://github.com/miniupnp/miniupnp/commit/e263ab6f56c382e10fed31347ec68095d691a0e8
#include <future>
#include <thread>

// lib includes
#include <miniupnpc/miniupnpc.h>
#include <miniupnpc/upnpcommands.h>
#include <miniupnpc/upnperrors.h>

// local includes
#include "config.h"
#include "globals.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "rtsp.h"
#include "stream.h"
#include "upnp.h"
#include "utility.h"

using namespace std::literals;

namespace upnp {

  /**
   * @brief UPnP port mapping description and lease state.
   */
  struct mapping_t {
    struct {
      std::string wan;
      std::string lan;
      std::string proto;
    } port;  ///< WAN/LAN/protocol tuple for the mapped port.

    std::string description;  ///< Human-readable UPnP lease description advertised to the gateway.
  };

  static std::string_view status_string(int status) {
#if (MINIUPNPC_API_VERSION >= 18)
    switch (status) {
      case UPNP_NO_IGD:
        return "No IGD device found"sv;
      case UPNP_CONNECTED_IGD:
        return "Valid IGD device found"sv;
      case UPNP_PRIVATEIP_IGD:
        return "Valid IGD device found, but its external address is private"sv;
      case UPNP_DISCONNECTED_IGD:
        return "Valid IGD device found, but it isn't connected"sv;
      case UPNP_UNKNOWN_DEVICE:
        return "A UPnP device has been found, but it wasn't recognized as an IGD"sv;
    }
#else
    switch (status) {
      case 0:
        return "No IGD device found"sv;
      case 1:
        return "Valid IGD device found"sv;
      case 2:
        return "Valid IGD device found, but it isn't connected"sv;
      case 3:
        return "A UPnP device has been found, but it wasn't recognized as an IGD"sv;
    }
#endif

    return "Unknown status"sv;
  }

  /**
   * This function is a wrapper around UPNP_GetValidIGD() that returns the status code. There is a pre-processor
   * check to determine which version of the function to call based on the version of the MiniUPnPc library.
   */
  int UPNP_GetValidIGDStatus(device_t &device, urls_t *urls, IGDdatas *data, std::array<char, INET6_ADDRESS_STRLEN> &lan_addr) {
#if (MINIUPNPC_API_VERSION >= 18)
    return UPNP_GetValidIGD(device.get(), &urls->el, data, lan_addr.data(), (int) lan_addr.size(), nullptr, 0);
#else
    return UPNP_GetValidIGD(device.get(), &urls->el, data, lan_addr.data(), (int) lan_addr.size());
#endif
  }

  /**
   * @brief Search the network for UPnP gateways, giving up as soon as Caracal shuts down.
   * @details miniupnpc can't cancel a search, and one that finds no IPv6 gateway takes 16 seconds.
   * A shutdown leaves the search's thread behind, so that thread touches nothing but its own result.
   * @param ip_version `IPv4` or `IPv6`.
   * @return The devices found, or null after an error or a shutdown.
   */
  static device_t discover(int ip_version) {
    std::promise<device_t> found;
    auto result = found.get_future();
    std::thread([ip_version, found = std::move(found)]() mutable {
      int err = 0;
      device_t device {upnpDiscover(2000, nullptr, nullptr, 0, ip_version, 2, &err)};
      found.set_value(err ? device_t {} : std::move(device));
    }).detach();

    auto shutdown_event = mail::man->event<bool>(mail::shutdown);
    while (result.wait_for(100ms) != std::future_status::ready) {
      if (shutdown_event->peek()) {
        return {};
      }
    }
    return result.get();
  }

  /**
   * @brief RAII helper that runs shutdown cleanup when destroyed.
   */
  class deinit_t: public platf::deinit_t {
  public:
    deinit_t() {
      auto rtsp = std::to_string(rtsp_stream::RTSP_SETUP_PORT);
      auto video = std::to_string(stream::VIDEO_STREAM_PORT);
      auto audio = std::to_string(stream::AUDIO_STREAM_PORT);
      auto control = std::to_string(stream::CONTROL_PORT);
      auto api = std::to_string(nvhttp::API_PORT);

      mappings.assign({
        {{rtsp, rtsp, "TCP"s}, "Caracal - RTSP"s},
        {{video, video, "UDP"s}, "Caracal - Video"s},
        {{audio, audio, "UDP"s}, "Caracal - Audio"s},
        {{control, control, "UDP"s}, "Caracal - Control"s},
        {{api, api, "TCP"s}, "Caracal - TLS API"s},
      });

      // Start the mapping thread
      upnp_thread = std::jthread {&deinit_t::upnp_thread_proc, this};
    }

    /**
     * @brief Destroy the UPnP deinitializer.
     */
    ~deinit_t() {
      upnp_thread.join();
    }

    /**
     * @brief Opens pinholes for IPv6 traffic if the IGD is capable.
     * @details Unsupported discovery and firewall-control paths log at debug level. A rejected pinhole logs a warning.
     * @return `true` if the pinholes were opened successfully.
     */
    bool create_ipv6_pinholes() {
      auto device = discover(IPv6);
      if (!device) {
        BOOST_LOG(debug) << "Couldn't discover any IPv6 UPNP devices"sv;
        return false;
      }

      IGDdatas data;
      urls_t urls;
      std::array<char, INET6_ADDRESS_STRLEN> lan_addr;
      auto status = upnp::UPNP_GetValidIGDStatus(device, &urls, &data, lan_addr);
      if (!is_usable_igd_status(status)) {
        BOOST_LOG(debug) << "No valid IPv6 IGD: "sv << status_string(status);
        return false;
      }

      if (data.IPv6FC.controlurl[0] != 0) {
        int firewallEnabled;
        int pinholeAllowed;

        // Check if this firewall supports IPv6 pinholes
        auto err = UPNP_GetFirewallStatus(urls->controlURL_6FC, data.IPv6FC.servicetype, &firewallEnabled, &pinholeAllowed);
        if (err == UPNPCOMMAND_SUCCESS) {
          BOOST_LOG(debug) << "UPnP IPv6 firewall control available. Firewall is "sv
                           << (firewallEnabled ? "enabled"sv : "disabled"sv)
                           << ", pinhole is "sv
                           << (pinholeAllowed ? "allowed"sv : "disallowed"sv);

          if (pinholeAllowed) {
            // Create pinholes for each port
            auto mapping_period = std::to_string(PORT_MAPPING_LIFETIME.count());
            auto shutdown_event = mail::man->event<bool>(mail::shutdown);

            bool all_pinholes_created = true;
            for (auto it = std::begin(mappings); it != std::end(mappings) && !shutdown_event->peek(); ++it) {
              auto mapping = *it;
              char uniqueId[8];
              const auto protocol_number = ipv6_protocol_number(mapping.port.proto);
              if (protocol_number.empty()) {
                BOOST_LOG(error) << "Unsupported IPv6 pinhole protocol: "sv << mapping.port.proto;
                all_pinholes_created = false;
                continue;
              }

              // Open a pinhole for the LAN port, since there will be no WAN->LAN port mapping on IPv6
              err = UPNP_AddPinhole(urls->controlURL_6FC, data.IPv6FC.servicetype, "", "0", lan_addr.data(), mapping.port.lan.c_str(), protocol_number.data(), mapping_period.c_str(), uniqueId);
              if (err == UPNPCOMMAND_SUCCESS) {
                BOOST_LOG(debug) << "Successfully created pinhole for "sv << mapping.port.proto << ' ' << mapping.port.lan;
              } else {
                BOOST_LOG(warning) << "Failed to create IPv6 pinhole for "sv << mapping.port.proto << ' ' << mapping.port.lan << ": "sv << err << " ("sv << strupnperror(err) << ')';
                all_pinholes_created = false;
              }
            }

            return all_pinholes_created;
          } else {
            BOOST_LOG(debug) << "IPv6 pinholes are not allowed by the IGD"sv;
            return false;
          }
        } else {
          BOOST_LOG(debug) << "Failed to get IPv6 firewall status: "sv << err;
          return false;
        }
      } else {
        BOOST_LOG(debug) << "IPv6 Firewall Control is not supported by the IGD"sv;
        return false;
      }
    }

    /**
     * @brief Maps a port via UPnP.
     * @param data IGDdatas from UPNP_GetValidIGD()
     * @param urls urls_t from UPNP_GetValidIGD()
     * @param lan_addr Local IP address to map to
     * @param mapping Information about port to map
     * @return `true` on success.
     */
    bool map_upnp_port(const IGDdatas &data, const urls_t &urls, const std::string &lan_addr, const mapping_t &mapping) {
      char intClient[16];
      char intPort[6];
      char desc[80];
      char enabled[4];
      char leaseDuration[16];
      bool indefinite = false;

      // First check if this port is already mapped successfully
      BOOST_LOG(debug) << "Checking for existing UPnP port mapping for "sv << mapping.port.wan;
      auto err = UPNP_GetSpecificPortMappingEntry(
        urls->controlURL,
        data.first.servicetype,
        // In params
        mapping.port.wan.c_str(),
        mapping.port.proto.c_str(),
        nullptr,
        // Out params
        intClient,
        intPort,
        desc,
        enabled,
        leaseDuration
      );
      if (err == 714) {  // NoSuchEntryInArray
        BOOST_LOG(debug) << "Mapping entry not found for "sv << mapping.port.wan;
      } else if (err == UPNPCOMMAND_SUCCESS) {
        // Some routers change the description, so we can't check that here
        if (!std::strcmp(intClient, lan_addr.c_str())) {
          if (std::atoi(leaseDuration) == 0) {
            BOOST_LOG(debug) << "Static mapping entry found for "sv << mapping.port.wan;

            // It's a static mapping, so we're done here
            return true;
          } else {
            BOOST_LOG(debug) << "Mapping entry found for "sv << mapping.port.wan << " ("sv << leaseDuration << " seconds remaining)"sv;
          }
        } else {
          BOOST_LOG(warning) << "UPnP conflict detected with: "sv << intClient;

          // Some UPnP IGDs won't let unauthenticated clients delete other conflicting port mappings
          // for security reasons, but we will give it a try anyway.
          err = UPNP_DeletePortMapping(
            urls->controlURL,
            data.first.servicetype,
            mapping.port.wan.c_str(),
            mapping.port.proto.c_str(),
            nullptr
          );
          if (err) {
            BOOST_LOG(error) << "Unable to delete conflicting UPnP port mapping: "sv << err;
            return false;
          }
        }
      } else {
        BOOST_LOG(error) << "UPNP_GetSpecificPortMappingEntry() failed: "sv << err;

        // If we get a strange error from the router, we'll assume it's some old broken IGDv1
        // device and only use indefinite lease durations to hopefully avoid confusing it.
        if (err != 606) {  // Unauthorized
          indefinite = true;
        }
      }

      // Add/update the port mapping
      auto mapping_period = std::to_string(indefinite ? 0 : PORT_MAPPING_LIFETIME.count());
      err = UPNP_AddPortMapping(
        urls->controlURL,
        data.first.servicetype,
        mapping.port.wan.c_str(),
        mapping.port.lan.c_str(),
        lan_addr.data(),
        mapping.description.c_str(),
        mapping.port.proto.c_str(),
        nullptr,
        mapping_period.c_str()
      );

      if (err != UPNPCOMMAND_SUCCESS && !indefinite) {
        // This may be an old/broken IGD that doesn't like non-static mappings.
        BOOST_LOG(debug) << "Trying static mapping after failure: "sv << err;
        err = UPNP_AddPortMapping(
          urls->controlURL,
          data.first.servicetype,
          mapping.port.wan.c_str(),
          mapping.port.lan.c_str(),
          lan_addr.data(),
          mapping.description.c_str(),
          mapping.port.proto.c_str(),
          nullptr,
          "0"
        );
      }

      if (err) {
        BOOST_LOG(error) << "Failed to map "sv << mapping.port.proto << ' ' << mapping.port.lan << ": "sv << err;
        return false;
      }

      BOOST_LOG(debug) << "Successfully mapped "sv << mapping.port.proto << ' ' << mapping.port.lan;
      return true;
    }

    /**
     * @brief Unmaps all ports.
     * @param urls urls_t from UPNP_GetValidIGD()
     * @param data IGDdatas from UPNP_GetValidIGD()
     */
    void unmap_all_upnp_ports(const urls_t &urls, const IGDdatas &data) {
      for (auto it = std::begin(mappings); it != std::end(mappings); ++it) {
        auto status = UPNP_DeletePortMapping(
          urls->controlURL,
          data.first.servicetype,
          it->port.wan.c_str(),
          it->port.proto.c_str(),
          nullptr
        );

        if (status && status != 714) {  // NoSuchEntryInArray
          BOOST_LOG(warning) << "Failed to unmap "sv << it->port.proto << ' ' << it->port.lan << ": "sv << status;
        } else {
          BOOST_LOG(debug) << "Successfully unmapped "sv << it->port.proto << ' ' << it->port.lan;
        }
      }
    }

    /**
     * @brief Maintains UPnP port forwarding rules
     */
    void upnp_thread_proc() {
      platf::set_thread_name("upnp");
      auto shutdown_event = mail::man->event<bool>(mail::shutdown);
      bool mapped = false;
      bool have_mapping_target = false;
      // The external address this thread last published, or empty when it has
      // published none. Ownership is decided by comparing it against the live
      // config value: equal means the discovery is still what is being served
      // and may be refreshed or withdrawn, different means somebody set
      // external_ip by hand or through Host setup and their answer stands.
      std::string published_external_ip;
      IGDdatas data;
      IGDdatas mapped_data;
      urls_t mapped_urls;
      auto address_family = net::af_from_enum_string(config::sunshine.address_family);

      // Refresh UPnP rules every few minutes. They can be lost if the router reboots,
      // WAN IP address changes, or various other conditions.
      do {
        auto device = discover(IPv4);
        if (shutdown_event->peek()) {
          break;
        }
        if (!device) {
          BOOST_LOG(warning) << "Couldn't discover any IPv4 UPNP devices"sv;
          mapped = false;
          continue;
        }

        for (auto dev = device.get(); dev != nullptr; dev = dev->pNext) {
          BOOST_LOG(debug) << "Found device: "sv << dev->descURL;
        }

        std::array<char, INET6_ADDRESS_STRLEN> lan_addr;

        urls_t urls;
        auto status = upnp::UPNP_GetValidIGDStatus(device, &urls, &data, lan_addr);
        if (!is_usable_igd_status(status)) {
          BOOST_LOG(error) << status_string(status);
          mapped = false;
          continue;
        }

        std::string lan_addr_str {lan_addr.data()};

        BOOST_LOG(debug) << "Found valid IGD device: "sv << urls->rootdescURL;

        bool all_ports_mapped = true;
        bool mapping_attempted = false;
        for (auto it = std::begin(mappings); it != std::end(mappings) && !shutdown_event->peek(); ++it) {
          mapping_attempted = true;
          all_ports_mapped = map_upnp_port(data, urls, lan_addr_str, *it) && all_ports_mapped;
        }

        if (!mapping_attempted) {
          break;
        }

        if (!all_ports_mapped) {
          BOOST_LOG(warning) << "UPnP port mapping is incomplete; Caracal will retry in "sv << REFRESH_INTERVAL.count() << " seconds"sv;
        } else {
          // Asked on every pass rather than only the first, because this is the
          // one place the WAN address is learned and a 5G or DHCP WAN changes it
          // under a running host. Only the log line is held to the first pass.
          std::array<char, 16> external_address {};
          auto external_status = UPNP_GetExternalIPAddress(urls->controlURL, data.first.servicetype, external_address.data());
          if (!has_public_wan_status(status) || external_status != UPNPCOMMAND_SUCCESS || external_address[0] == '\0' || !std::strcmp(external_address.data(), "0.0.0.0")) {
            if (!mapped) {
              BOOST_LOG(warning) << "The router accepted Caracal's local UPnP mappings, but reports no public IPv4 WAN address. The mappings cannot make Caracal reachable from the Internet."sv;
            }
            // Withdraw an address that stopped being public. Leaving the last
            // good one in place points clients at a WAN that no longer reaches
            // this host, which is worse than answering with no ExternalIP.
            if (!published_external_ip.empty() && config::nvhttp.external_ip == published_external_ip) {
              BOOST_LOG(info) << "Withdrawing "sv << config::nvhttp.external_ip << " as this host's external address"sv;
              config::nvhttp.external_ip.clear();
            }
            published_external_ip.clear();
          } else {
            if (!mapped) {
              BOOST_LOG(info) << "Completed UPnP port mappings to "sv << lan_addr_str << " via "sv << urls->rootdescURL << " (external address "sv << external_address.data() << ')';
            }
            // The gateway that just mapped these ports is the only party that
            // knows the address they are reachable at, so the host publishes it
            // and /serverinfo carries ExternalIP. A client cannot work this out
            // for itself: a client asking STUN learns the address *it* exits
            // through, which is an unrelated network the moment that client is
            // on a hotspot or a VPN, and a client that stores that answer as the
            // host's address can never reach the host again.
            //
            // An external_ip set by hand or through Host setup is the user's own
            // answer and wins: this fills the blank and then maintains only what
            // it filled, which is why ownership is re-tested against the live
            // value on every pass instead of latched once. The assignment stays
            // within the string's small-buffer capacity, since an IPv4 literal is
            // at most 15 characters, so a serverinfo request reading it
            // concurrently sees the old address or the new one rather than a
            // freed pointer.
            if (config::nvhttp.external_ip.empty() || config::nvhttp.external_ip == published_external_ip) {
              if (config::nvhttp.external_ip != external_address.data()) {
                BOOST_LOG(info) << "Serving "sv << external_address.data() << " as this host's external address"sv;
                config::nvhttp.external_ip = external_address.data();
              }
              published_external_ip = external_address.data();
            } else if (!published_external_ip.empty()) {
              BOOST_LOG(info) << "Leaving the configured external address "sv << config::nvhttp.external_ip << " in place; the gateway reports "sv << external_address.data();
              published_external_ip.clear();
            }
          }
        }

        // If we are listening on IPv6 and the IGD has an IPv6 firewall enabled, try to create IPv6 firewall pinholes
        if (address_family == net::af_e::BOTH) {
          if (create_ipv6_pinholes() && !mapped) {
            // Only log the first time through
            BOOST_LOG(info) << "Successfully opened IPv6 pinholes on the IGD"sv;
          }
        }

        mapped = all_ports_mapped;
        mapped_data = data;
        mapped_urls = std::move(urls);
        have_mapping_target = true;
      } while (!shutdown_event->view(REFRESH_INTERVAL));

      if (have_mapping_target) {
        // Unmap ports upon termination
        BOOST_LOG(info) << "Unmapping UPNP ports..."sv;
        unmap_all_upnp_ports(mapped_urls, mapped_data);
      }
    }

    std::vector<mapping_t> mappings;  ///< Port mappings Sunshine should keep registered with the gateway.
    std::jthread upnp_thread;  ///< Worker thread that refreshes mappings until shutdown.
  };

  /**
   * @brief Start UPnP port mapping and return its shutdown guard.
   */
  std::unique_ptr<platf::deinit_t> start() {
    if (!config::sunshine.flags[config::flag::UPNP]) {
      return nullptr;
    }

    return std::make_unique<deinit_t>();
  }
}  // namespace upnp
