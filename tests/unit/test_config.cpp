/**
 * @file tests/unit/test_config.cpp
 * @brief Tests that config::parse() reads a sunshine.conf holding keys this
 *        build no longer has.
 *
 * Configs written by Sunshine or by older Caracal builds can still carry the
 * VA-API, VideoToolbox, Vulkan and older NVENC keys. Caracal has no encoder
 * behind them, and the host has to start with them in the file.
 */

#include "src/config.h"
#include "src/entry_handler.h"
#include "src/platform/common.h"
#include "src/platform/windows/caracal_ui_ipc.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <vector>

// config.cpp's links into the rest of the host, cut down to what parse() calls.
// appdata() is called during static initialization, for the default paths, so
// it can't depend on anything the tests set up.
namespace platf {
  std::filesystem::path appdata() {
    static const auto dir = std::filesystem::temp_directory_path() / "caracal-config-tests";
    return dir;
  }

  std::string get_host_name() {
    return "host.example";
  }

  // The list input.cpp gives before input is up. config.cpp's defaults take
  // the first entry during static initialization.
  std::vector<supported_gamepad_t> &supported_gamepads(input_t *) {
    static std::vector<supported_gamepad_t> gamepads {
      {"auto", true, ""},
      {"x360", false, ""},
      {"ds4", false, ""},
    };
    return gamepads;
  }
}  // namespace platf

namespace caracal_ui_ipc {
  bool satellite_present() {
    return false;
  }

  bool launch_satellite_here() {
    return false;
  }
}  // namespace caracal_ui_ipc

namespace service_ctrl {
  bool is_service_running() {
    return false;
  }

  bool start_service() {
    return false;
  }

  bool signal_show_ui() {
    return false;
  }
}  // namespace service_ctrl

namespace {
  constexpr const char *RETIRED_KEYS[] = {
    "vaapi_strict_rc_buffer",
    "vt_coder",
    "vt_software",
    "vt_realtime",
    "vk_tune",
    "vk_rc_mode",
    "nv_preset",
    "nv_coder",
  };
}  // namespace

TEST(ConfigTest, RetiredEncoderKeysAreReportedAndSkipped) {
  const auto dir = platf::appdata();
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  const auto file = dir / "sunshine.conf";
  {
    std::ofstream out {file};
    out << "vaapi_strict_rc_buffer = enabled\n"
           "vt_coder = cabac\n"
           "vt_software = allowed\n"
           "vt_realtime = enabled\n"
           "vk_tune = 1\n"
           "vk_rc_mode = 2\n"
           "nv_preset = p4\n"
           "nv_coder = cabac\n"
           // A key that still exists, after the retired ones: parsing has to
           // carry on past them.
           "qp = 31\n";
  }

  std::string arg0 = "Caracal.exe";
  std::string config_path = file.string();
  std::vector<char *> argv {arg0.data(), config_path.data()};

  testing::internal::CaptureStdout();
  const int result = config::parse(static_cast<int>(argv.size()), argv.data());
  const std::string printed = testing::internal::GetCapturedStdout();

  EXPECT_EQ(result, 0);
  EXPECT_EQ(config::video.qp, 31);
  for (const auto *key : RETIRED_KEYS) {
    const std::string warning = std::string {"Unrecognized configurable option ["} + key + "]";
    EXPECT_NE(printed.find(warning), std::string::npos) << key;
  }

  std::filesystem::remove_all(dir);
}
