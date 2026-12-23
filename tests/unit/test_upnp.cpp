/**
 * @file tests/unit/test_upnp.cpp
 * @brief Tests for MiniUPnPc IGD status handling.
 */
#include "../tests_common.h"

#include <src/upnp.h>

#if (MINIUPNPC_API_VERSION >= 18)
static_assert(upnp::is_usable_igd_status(UPNP_CONNECTED_IGD));
static_assert(upnp::is_usable_igd_status(UPNP_PRIVATEIP_IGD));
static_assert(upnp::is_usable_igd_status(UPNP_DISCONNECTED_IGD));
static_assert(upnp::has_public_wan_status(UPNP_CONNECTED_IGD));
static_assert(!upnp::has_public_wan_status(UPNP_PRIVATEIP_IGD));
static_assert(!upnp::has_public_wan_status(UPNP_DISCONNECTED_IGD));
static_assert(!upnp::is_usable_igd_status(UPNP_NO_IGD));
static_assert(!upnp::is_usable_igd_status(UPNP_UNKNOWN_DEVICE));
#else
static_assert(upnp::is_usable_igd_status(1));
static_assert(upnp::is_usable_igd_status(2));
static_assert(upnp::has_public_wan_status(1));
static_assert(!upnp::has_public_wan_status(2));
static_assert(!upnp::is_usable_igd_status(0));
static_assert(!upnp::is_usable_igd_status(3));
#endif

static_assert(upnp::ipv6_protocol_number("TCP") == "6");
static_assert(upnp::ipv6_protocol_number("UDP") == "17");
static_assert(upnp::ipv6_protocol_number("SCTP").empty());

TEST(UpnpStatusTest, AcceptsEveryUsableIgdStatus) {
#if (MINIUPNPC_API_VERSION >= 18)
  EXPECT_TRUE(upnp::is_usable_igd_status(UPNP_CONNECTED_IGD));
  EXPECT_TRUE(upnp::is_usable_igd_status(UPNP_PRIVATEIP_IGD));
  EXPECT_TRUE(upnp::is_usable_igd_status(UPNP_DISCONNECTED_IGD));
  EXPECT_TRUE(upnp::has_public_wan_status(UPNP_CONNECTED_IGD));
  EXPECT_FALSE(upnp::has_public_wan_status(UPNP_PRIVATEIP_IGD));
  EXPECT_FALSE(upnp::has_public_wan_status(UPNP_DISCONNECTED_IGD));
  EXPECT_FALSE(upnp::is_usable_igd_status(UPNP_NO_IGD));
  EXPECT_FALSE(upnp::is_usable_igd_status(UPNP_UNKNOWN_DEVICE));
#else
  EXPECT_TRUE(upnp::is_usable_igd_status(1));
  EXPECT_TRUE(upnp::is_usable_igd_status(2));
  EXPECT_TRUE(upnp::has_public_wan_status(1));
  EXPECT_FALSE(upnp::has_public_wan_status(2));
  EXPECT_FALSE(upnp::is_usable_igd_status(0));
  EXPECT_FALSE(upnp::is_usable_igd_status(3));
#endif
}

TEST(UpnpProtocolTest, UsesIpProtocolNumbersForIpv6Pinholes) {
  EXPECT_EQ(upnp::ipv6_protocol_number("TCP"), "6");
  EXPECT_EQ(upnp::ipv6_protocol_number("UDP"), "17");
  EXPECT_TRUE(upnp::ipv6_protocol_number("SCTP").empty());
}
