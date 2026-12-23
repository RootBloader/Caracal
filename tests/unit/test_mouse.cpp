/**
 * @file tests/unit/test_mouse.cpp
 * @brief Test src/input.*.
 */
#include "../tests_common.h"

#include <src/input.h>

#include <vector>

struct MouseHIDTest: PlatformTestSuite, testing::WithParamInterface<util::point_t> {
  void SetUp() override {
    BaseTest::SetUp();
#ifdef _WIN32
    // TODO: Windows tests are failing, `get_mouse_loc` seems broken and `platf::abs_mouse` too
    //       the alternative `platf::abs_mouse` method seem to work better during tests,
    //       but I'm not sure about real work
    GTEST_SKIP() << "TODO Windows";
#elif defined(__linux__) || defined(__FreeBSD__)
    // TODO: Inputtino waiting https://github.com/games-on-whales/inputtino/issues/6 is resolved.
    GTEST_SKIP() << "TODO Inputtino";
#endif
  }

  void TearDown() override {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    BaseTest::TearDown();
  }
};

INSTANTIATE_TEST_SUITE_P(
  MouseInputs,
  MouseHIDTest,
  testing::Values(
    util::point_t {40, 40},
    util::point_t {70, 150}
  )
);

// todo: add tests for hitting screen edges

TEST_P(MouseHIDTest, MoveInputTest) {
  util::point_t mouse_delta = GetParam();

  BOOST_LOG(tests) << "MoveInputTest:: got param: " << mouse_delta;
  platf::input_t input = platf::input();
  BOOST_LOG(tests) << "MoveInputTest:: init input";

  BOOST_LOG(tests) << "MoveInputTest:: get current mouse loc";
  auto old_loc = platf::get_mouse_loc(input);
  BOOST_LOG(tests) << "MoveInputTest:: got current mouse loc: " << old_loc;

  BOOST_LOG(tests) << "MoveInputTest:: move: " << mouse_delta;
  platf::move_mouse(input, mouse_delta.x, mouse_delta.y);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  BOOST_LOG(tests) << "MoveInputTest:: moved: " << mouse_delta;

  BOOST_LOG(tests) << "MoveInputTest:: get updated mouse loc";
  auto new_loc = platf::get_mouse_loc(input);
  BOOST_LOG(tests) << "MoveInputTest:: got updated mouse loc: " << new_loc;

  bool has_input_moved = old_loc.x != new_loc.x && old_loc.y != new_loc.y;

  if (!has_input_moved) {
    BOOST_LOG(tests) << "MoveInputTest:: haven't moved";
  } else {
    BOOST_LOG(tests) << "MoveInputTest:: moved";
  }

  EXPECT_TRUE(has_input_moved);

  // Verify we moved as much as we requested
  EXPECT_EQ(new_loc.x - old_loc.x, mouse_delta.x);
  EXPECT_EQ(new_loc.y - old_loc.y, mouse_delta.y);
}

TEST_P(MouseHIDTest, AbsMoveInputTest) {
  util::point_t mouse_pos = GetParam();
  BOOST_LOG(tests) << "AbsMoveInputTest:: got param: " << mouse_pos;

  platf::input_t input = platf::input();
  BOOST_LOG(tests) << "AbsMoveInputTest:: init input";

  BOOST_LOG(tests) << "AbsMoveInputTest:: get current mouse loc";
  auto old_loc = platf::get_mouse_loc(input);
  BOOST_LOG(tests) << "AbsMoveInputTest:: got current mouse loc: " << old_loc;

#ifdef _WIN32
  platf::touch_port_t abs_port {
    0,
    0,
    65535,
    65535
  };
#elif defined(__linux__) || defined(__FreeBSD__)
  platf::touch_port_t abs_port {
    0,
    0,
    19200,
    12000
  };
#else
  platf::touch_port_t abs_port {};
#endif
  BOOST_LOG(tests) << "AbsMoveInputTest:: move: " << mouse_pos;
  platf::abs_mouse(input, abs_port, mouse_pos.x, mouse_pos.y);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  BOOST_LOG(tests) << "AbsMoveInputTest:: moved: " << mouse_pos;

  BOOST_LOG(tests) << "AbsMoveInputTest:: get updated mouse loc";
  auto new_loc = platf::get_mouse_loc(input);
  BOOST_LOG(tests) << "AbsMoveInputTest:: got updated mouse loc: " << new_loc;

  bool has_input_moved = old_loc.x != new_loc.x || old_loc.y != new_loc.y;

  if (!has_input_moved) {
    BOOST_LOG(tests) << "AbsMoveInputTest:: haven't moved";
  } else {
    BOOST_LOG(tests) << "AbsMoveInputTest:: moved";
  }

  EXPECT_TRUE(has_input_moved);

  // Verify we moved to the absolute coordinate
  EXPECT_EQ(new_loc.x, mouse_pos.x);
  EXPECT_EQ(new_loc.y, mouse_pos.y);
}

namespace {
  /**
   * @brief Lay out an input message the way Limelight does.
   *
   * A big-endian size that counts everything after itself, a little-endian magic, then
   * `body` bytes of payload. `size` overrides the size field, for the packets that lie.
   */
  std::vector<std::uint8_t> input_message(std::uint32_t magic, std::size_t body, std::int64_t size = -1) {
    std::vector<std::uint8_t> data(8 + body, 0);
    const auto field = static_cast<std::uint32_t>(size >= 0 ? size : 4 + body);
    data[0] = static_cast<std::uint8_t>(field >> 24);
    data[1] = static_cast<std::uint8_t>(field >> 16);
    data[2] = static_cast<std::uint8_t>(field >> 8);
    data[3] = static_cast<std::uint8_t>(field);
    data[4] = static_cast<std::uint8_t>(magic);
    data[5] = static_cast<std::uint8_t>(magic >> 8);
    data[6] = static_cast<std::uint8_t>(magic >> 16);
    data[7] = static_cast<std::uint8_t>(magic >> 24);
    return data;
  }

  constexpr std::uint32_t test_key_down_magic = 0x00000003;
  constexpr std::uint32_t test_button_down_magic = 0x00000008;
  constexpr std::uint32_t test_scroll_magic = 0x0000000A;
  constexpr std::uint32_t test_controller_magic = 0x0000000C;
  constexpr std::uint32_t test_text_magic = 0x00000017;
}  // namespace

TEST(InputPacketTest, FullSizePacketsAreAccepted) {
  // Sizes are the packed structs in moonlight-common-c/src/Input.h.
  EXPECT_TRUE(input::packet_well_formed(input_message(test_key_down_magic, 6)));
  EXPECT_TRUE(input::packet_well_formed(input_message(test_button_down_magic, 1)));
  EXPECT_TRUE(input::packet_well_formed(input_message(test_scroll_magic, 6)));
  EXPECT_TRUE(input::packet_well_formed(input_message(test_controller_magic, 26)));
}

TEST(InputPacketTest, ATruncatedPacketIsRefused) {
  EXPECT_FALSE(input::packet_well_formed(input_message(test_key_down_magic, 5)));
  EXPECT_FALSE(input::packet_well_formed(input_message(test_button_down_magic, 0)));
  EXPECT_FALSE(input::packet_well_formed(input_message(test_controller_magic, 25)));
}

TEST(InputPacketTest, AMessageShorterThanItsHeaderIsRefused) {
  for (std::size_t length = 0; length < 8; ++length) {
    EXPECT_FALSE(input::packet_well_formed(std::vector<std::uint8_t>(length, 0))) << length;
  }
}

TEST(InputPacketTest, ATypeTheHostIgnoresNeedsOnlyAHeader) {
  EXPECT_TRUE(input::packet_well_formed(input_message(0x00000099, 0)));
}

TEST(InputPacketTest, TextIsCheckedAgainstItsOwnSizeField) {
  // "hello": the size field counts the magic and the five bytes.
  EXPECT_TRUE(input::packet_well_formed(input_message(test_text_magic, 5)));
  EXPECT_TRUE(input::packet_well_formed(input_message(test_text_magic, 32)));

  // No text, a field too small to hold even the magic, one that claims more than the
  // protocol allows, and one that claims more than arrived.
  EXPECT_FALSE(input::packet_well_formed(input_message(test_text_magic, 0)));
  EXPECT_FALSE(input::packet_well_formed(input_message(test_text_magic, 5, 0)));
  EXPECT_FALSE(input::packet_well_formed(input_message(test_text_magic, 33)));
  EXPECT_FALSE(input::packet_well_formed(input_message(test_text_magic, 5, 4 + 32)));
  EXPECT_FALSE(input::packet_well_formed(input_message(test_text_magic, 5, 0xFFFFFFF0u)));
}
