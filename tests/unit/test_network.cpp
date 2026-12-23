/**
 * @file tests/unit/test_network.cpp
 * @brief Test src/network.*
 */
#include "../tests_common.h"

#include <src/network.h>

struct MdnsInstanceNameTest: BaseTest, testing::WithParamInterface<std::tuple<std::string, std::string>> {};

TEST_P(MdnsInstanceNameTest, Run) {
  auto [input, expected] = GetParam();
  ASSERT_EQ(net::mdns_instance_name(input), expected);
}

INSTANTIATE_TEST_SUITE_P(
  MdnsInstanceNameTests,
  MdnsInstanceNameTest,
  testing::Values(
    std::make_tuple("shortname-123", "shortname-123"),
    std::make_tuple("space 123", "space-123"),
    std::make_tuple("hostname.domain.test", "hostname"),
    // The fallback when a hostname has nothing usable in it is the product name,
    // which net::mdns_instance_name has spelled Caracal since the rebrand.
    std::make_tuple("&", "Caracal"),
    std::make_tuple("", "Caracal"),
    std::make_tuple("😁", "Caracal"),
    // A non-ASCII byte ends the name at that point; it goes through isalnum as an unsigned char
    std::make_tuple("caf\xC3\xA9-pc", "caf"),
    std::make_tuple(std::string(128, 'a'), std::string(63, 'a'))
  )
);

struct AnyAddressTest: BaseTest {};

/**
 * @brief Test the wildcard listening address for each address family
 */
TEST_F(AnyAddressTest, WildcardPerFamily) {
  ASSERT_EQ(net::af_to_any_address_string(net::af_e::IPV4), "0.0.0.0");
  ASSERT_EQ(net::af_to_any_address_string(net::af_e::BOTH), "::");
}
