/**
 * @file tests/integration/test_config_parity.cpp
 * @brief Parity checks across the seams where Caracal was grafted onto Sunshine.
 *
 * Caracal is a Sunshine fork carrying a lifted Vibeshine display stack, so several
 * things exist in two copies that have to agree. Nothing in the build enforces that,
 * and every copy here has drifted at least once:
 *
 *  - config::apply_config parses a key set; config_schema serves the one a paired
 *    client may write. A key in the first and not the second is parsed but
 *    unreachable over the network, because host_config::apply rejects unknown keys.
 * test_config_consistency.cpp covers a different axis: config.cpp against the
 * upstream web UI and docs. That UI is not built or served on Windows, so it says
 * nothing about the surface Caracal actually exposes. This file is that surface.
 *
 * These are source-text checks. They are coarse, but they run without a Windows
 * display attached and they fail on the shape of the mistake rather than its
 * symptom, which is what was missing when each of these last drifted.
 */
#include "../tests_common.h"

// standard includes
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

class ConfigParityTest: public BaseTest {
protected:
  /**
   * @brief Read a repository file by its path relative to the source root.
   *
   * Deliberately not file_handler::read_file, which returns an empty string for a
   * missing file behind a debug log. Every check here scans for the *absence* of
   * something, so an empty read turns each of them into an unconditional pass. That
   * is the failure mode that let 21 unreachable config keys accumulate, so a source
   * file that cannot be read is a test failure and not a silent zero.
   *
   * Reads from SUNSHINE_SOURCE_DIR rather than the working directory. The copies
   * tests/CMakeLists.txt stages next to the test binary are refreshed by
   * configure_file at CMake configure time, so they go stale as soon as a source
   * file changes without a reconfigure.
   */
  static std::string read_source(const std::string &relative_path) {
    const std::filesystem::path full = std::filesystem::path(SUNSHINE_SOURCE_DIR) / relative_path;

    std::ifstream in(full, std::ios::binary);
    if (!in) {
      ADD_FAILURE() << "Could not open " << full.string()
                    << ". Parity checks scan for absence, so an unreadable source file "
                       "would make them pass without checking anything.";
      return {};
    }

    std::ostringstream buffer;
    buffer << in.rdbuf();
    std::string contents = buffer.str();
    if (contents.empty()) {
      ADD_FAILURE() << full.string() << " is empty.";
    }
    return contents;
  }

  /**
   * @brief Every config key config::apply_config reads out of the config file.
   *
   * Covers both the `*_f(vars, "name", ...)` helpers and the direct `vars.find("name")`
   * lookups, which the helper-only pattern in test_config_consistency.cpp misses.
   */
  static std::set<std::string> parsed_config_keys() {
    const std::string content = read_source("src/config.cpp");
    const std::regex pattern {R"DELIM((?:vars\s*,\s*"([a-zA-Z_0-9]+)"|vars\.find\(\s*"([a-zA-Z_0-9]+)"\s*\)))DELIM"};

    std::set<std::string> keys;
    for (std::sregex_iterator it {content.begin(), content.end(), pattern}, end; it != end; ++it) {
      const std::string name = (*it)[1].matched ? (*it)[1].str() : (*it)[2].str();
      if (!name.empty()) {
        keys.insert(name);
      }
    }
    return keys;
  }

  /**
   * @brief Every key config_schema serves, paired with its declared type.
   */
  static std::map<std::string, std::string, std::less<>> schema_keys() {
    const std::string content = read_source("src/config_schema.cpp");
    const std::regex pattern {R"DELIM(\.name = "([a-zA-Z_0-9]+)"\s*,\s*\.type = "([a-z_]+)")DELIM"};

    std::map<std::string, std::string, std::less<>> keys;
    for (std::sregex_iterator it {content.begin(), content.end(), pattern}, end; it != end; ++it) {
      keys.emplace((*it)[1].str(), (*it)[2].str());
    }
    return keys;
  }

  /**
   * @brief Keys apply_config parses that config_schema deliberately does not serve.
   *
   * Every entry needs a reason and an expiry condition. This is not a place to
   * silence a new failure: the default answer for a parsed key is a schema entry.
   */
  static const std::map<std::string, std::string_view, std::less<>> &schema_exemptions() {
    // Empty, and worth keeping that way. It briefly held ten keys across two
    // subsystems -- the frame limiter and RTX HDR -- whose config surface was lifted
    // from Vibeshine while the code behind it was deliberately left out. The answer
    // was to finish the removal rather than to carry the exemptions: a key nothing
    // reads is not a key that needs an excuse, it is a key that needs deleting.
    //
    // If something has to go here, it needs a reason and the condition that retires
    // it. "Parsed but not consumed" is a reason to delete the key, not to exempt it.
    static const std::map<std::string, std::string_view, std::less<>> exemptions {};
    return exemptions;
  }

  /**
   * @brief Source text of a display helper engine, stripped of comments.
   *
   * The engines document each other, so comment text mentioning a rejected pattern
   * would otherwise read as the pattern itself.
   */
  static std::string engine_code(const std::string &relative_path) {
    const std::string content = read_source(relative_path);

    std::string stripped;
    stripped.reserve(content.size());
    for (size_t i = 0; i < content.size();) {
      if (content.compare(i, 2, "//") == 0) {
        const size_t line_end = content.find('\n', i);
        i = (line_end == std::string::npos) ? content.size() : line_end;
        continue;
      }
      if (content.compare(i, 2, "/*") == 0) {
        const size_t block_end = content.find("*/", i + 2);
        i = (block_end == std::string::npos) ? content.size() : block_end + 2;
        continue;
      }
      stripped.push_back(content[i]);
      ++i;
    }
    return stripped;
  }
};

/**
 * @brief A key apply_config parses but the schema omits cannot be set by a client.
 *
 * host_config::apply rejects the whole request on an unknown key, so an omission
 * here is not a missing label; it makes the setting unreachable over the paired
 * channel entirely. This test keeps the local and paired settings surfaces in
 * sync when parsed keys are added or removed.
 */
TEST_F(ConfigParityTest, SchemaCoversEveryParsedKey) {
  const auto parsed = parsed_config_keys();
  const auto schema = schema_keys();
  const auto &exemptions = schema_exemptions();

  ASSERT_FALSE(parsed.empty()) << "Extracted no keys from config.cpp; the parse patterns are stale.";
  ASSERT_FALSE(schema.empty()) << "Extracted no keys from config_schema.cpp; the parse patterns are stale.";

  std::vector<std::string> missing;
  for (const auto &key : parsed) {
    if (schema.contains(key) || exemptions.contains(key)) {
      continue;
    }
    missing.push_back(key);
  }

  if (!missing.empty()) {
    std::string message = std::format(
      "{} config key(s) are parsed by config::apply_config but absent from config_schema.cpp.\n"
      "POST /config rejects unknown keys, so these cannot be set by a paired client:\n",
      missing.size()
    );
    for (const auto &key : missing) {
      message += std::format("  {}\n", key);
    }
    FAIL() << message;
  }
}

/**
 * @brief A schema key nothing parses is a control that silently does nothing.
 *
 * Action keys are the exception by design: they are commands run by
 * host_config::run_action and never written to the config file.
 */
TEST_F(ConfigParityTest, EverySchemaKeyIsParsedOrIsAnAction) {
  const auto parsed = parsed_config_keys();
  const auto schema = schema_keys();

  ASSERT_FALSE(parsed.empty()) << "Extracted no keys from config.cpp; the parse patterns are stale.";
  ASSERT_FALSE(schema.empty()) << "Extracted no keys from config_schema.cpp; the parse patterns are stale.";

  std::vector<std::string> orphaned;
  for (const auto &[key, type] : schema) {
    if (type == "action" || parsed.contains(key)) {
      continue;
    }
    orphaned.push_back(key);
  }

  if (!orphaned.empty()) {
    std::string message = std::format(
      "{} schema key(s) are served to clients but never parsed by config::apply_config.\n"
      "A client can write these and the host will ignore them:\n",
      orphaned.size()
    );
    for (const auto &key : orphaned) {
      message += std::format("  {}\n", key);
    }
    FAIL() << message;
  }
}

/**
 * @brief Defaults duplicated across the schema and runtime must stay aligned.
 *
 * The schema is what Serval and Caracal's generated form show before a value is
 * saved. config.cpp is what the host actually runs. A mismatch makes a control
 * claim one value while a fresh host uses another.
 */
TEST_F(ConfigParityTest, StreamingDefaultsStayAligned) {
  const std::string schema = read_source("src/config_schema.cpp");
  const std::string runtime = read_source("src/config.cpp");
  const std::string declarations = read_source("src/config.h");

  EXPECT_NE(schema.find(R"(.name = "dd_virtual_display_scale", .type = "enum", .group = "display_device", .effect = next_stream, .values = {"0", "100", "125", "150", "175", "200", "225", "250", "300", "350", "400", "450", "500"}, .default_value = "125")"), std::string::npos);
  EXPECT_NE(runtime.find("125,  // virtual_display_scale_percent"), std::string::npos);

  EXPECT_NE(schema.find(R"(.name = "wgc_pacing_smoothing", .type = "bool", .group = "capture", .effect = next_stream, .default_value = true)"), std::string::npos);
  EXPECT_NE(runtime.find("true,  // wgc_pacing_smoothing"), std::string::npos);

  EXPECT_NE(schema.find(R"(.name = "wgc_constant_pacing", .type = "bool", .group = "capture", .effect = next_stream, .default_value = true)"), std::string::npos);
  EXPECT_NE(runtime.find("true,  // wgc_constant_pacing"), std::string::npos);

  // nvenc_twopass lives in nvenc_config.h rather than the config.cpp initializer, so the
  // runtime half of this pair is the member default and the parser's unknown-value fallback.
  EXPECT_NE(schema.find(R"(.name = "nvenc_twopass", .type = "enum", .group = "encoder_nvenc", .effect = next_stream, .values = {"disabled", "quarter_res", "full_res"}, .default_value = "disabled")"), std::string::npos);
  EXPECT_NE(read_source("src/nvenc/nvenc_config.h").find("two_pass = nvenc_two_pass::disabled"), std::string::npos);

  // nvenc_split_encode's runtime default is in the same two places.
  EXPECT_NE(schema.find(R"(.name = "nvenc_split_encode", .type = "enum", .group = "encoder_nvenc", .effect = next_stream, .values = {"disabled", "driver_decides", "enabled"}, .default_value = "enabled")"), std::string::npos);
  EXPECT_NE(read_source("src/nvenc/nvenc_config.h").find("split_frame_encoding = nvenc_split_frame_encoding::force_enabled"), std::string::npos);

  // capture carries no compile-time default on purpose: an absent default is what makes a
  // client render the empty value as "Automatic" rather than a blank row, and it is also
  // what keeps wgc_requested false in platf::display() so a failed WGC helper still falls
  // back to Desktop Duplication.
  EXPECT_NE(schema.find(R"(.name = "capture", .type = "enum", .group = "capture", .effect = next_stream, .values = {"ddx", "wgc", "wgcc"})"), std::string::npos);
  EXPECT_EQ(schema.find(R"(.name = "capture", .type = "enum", .group = "capture", .effect = next_stream, .values = {"ddx", "wgc", "wgcc"}, .default_value)"), std::string::npos);

  EXPECT_NE(schema.find(R"(.name = "frame_limiter_auto_virtual_framegen", .type = "enum", .group = "capture", .effect = next_stream, .values = {"disabled", "enabled", "legacy"}, .default_value = "legacy")"), std::string::npos);
  EXPECT_NE(runtime.find("frame_limiter_t::virtual_display_capture_mode_e::legacy"), std::string::npos);
  // The member initializer, not the enumerator declaration: matching the bare
  // enumerator would pass whatever the default is, since all three are declared.
  EXPECT_NE(declarations.find("virtual_display_capture_mode_e::legacy\n    };"), std::string::npos);
}

/**
 * @brief The display helper must verify refresh rates the way the mode was applied.
 *
 * libdisplaydevice decides a mode took with win_utils::fuzzyCompareRefreshRates and
 * its 0.9 Hz window. The helper once carried a private 1e-4 relative comparator
 * instead, which is 0.006 Hz at 60 and rejects the 59.94 the virtual display driver
 * actually realises.
 *
 * display_helper::refresh_rate_matches is the single place that window lives.
 */
TEST_F(ConfigParityTest, DisplayHelperDoesNotHandRollARefreshTolerance) {
  struct engine_t {
    std::string_view label;
    std::string path;
  };

  const std::vector<engine_t> engines {
    {"display helper", "tools/display_settings_helper.cpp"},
  };

  // Any literal tolerance in an engine is a second answer to a question that
  // display_helper_refresh_match.h already answers.
  const std::regex tolerance {R"DELIM((1e-4|1e-3|0\.0001|nearly_equal))DELIM"};

  std::vector<std::string> offenders;
  for (const auto &engine : engines) {
    const std::string code = engine_code(engine.path);
    ASSERT_FALSE(code.empty()) << engine.path << " produced no code after comment stripping.";

    if (std::regex_search(code, tolerance)) {
      offenders.push_back(std::format(
        "{} ({}) hand-rolls a refresh comparison; use display_helper::refresh_rate_matches",
        engine.label,
        engine.path
      ));
    }

    if (code.find("refresh_rate_matches") == std::string::npos) {
      offenders.push_back(std::format(
        "{} ({}) never calls display_helper::refresh_rate_matches; it has stopped verifying "
        "refresh rates through the shared comparator",
        engine.label,
        engine.path
      ));
    }
  }

  if (!offenders.empty()) {
    std::string message = "The display helper bypasses shared refresh-rate verification:\n";
    for (const auto &offender : offenders) {
      message += std::format("  {}\n", offender);
    }
    FAIL() << message;
  }
}

/**
 * @brief The helper must not carry its own copies of the shared path bodies.
 *
 * tools/display_helper_paths.h owns state-file path resolution. The helper used
 * to define all of these privately, and the copies had already diverged: its compute_log_dir
 * returned the first existing candidate without probing it for writability, so it
 * could settle on a %PROGRAMDATA%\Caracal created by a SYSTEM-run helper that the
 * current user cannot write to and never fall through to %APPDATA%.
 */
TEST_F(ConfigParityTest, DisplayHelperDoesNotRedefineSharedPathBodies) {
  const std::string code = engine_code("tools/display_settings_helper.cpp");
  ASSERT_FALSE(code.empty()) << "Display helper produced no code after comment stripping.";

  // Definitions, not calls: a trailing "(" plus a parameter list and a brace.
  const std::vector<std::string_view> shared_bodies {
    "compute_install_data_dir",
    "compute_log_dir",
    "compute_snapshot_dir",
    "make_snapshot_paths",
    "snapshot_search_roots",
    "executable_config_search_roots",
    "ensure_single_instance",
    "hide_console_window",
    "make_named_mutex",
  };

  std::vector<std::string> redefined;
  for (const auto &name : shared_bodies) {
    const std::regex definition {std::format(R"DELIM(\b{}\s*\([^;)]*\)\s*(?:const\s*)?\{{)DELIM", name)};
    if (std::regex_search(code, definition)) {
      redefined.push_back(std::string {name});
    }
  }

  if (!redefined.empty()) {
    std::string message =
      "The display helper defines bodies that tools/display_helper_paths.h owns.\n"
      "A private copy can disagree about where the helper state lives:\n";
    for (const auto &name : redefined) {
      message += std::format("  {}\n", name);
    }
    FAIL() << message;
  }
}

/**
 * @brief The shared refresh comparator must stay pinned to libdisplaydevice's window.
 *
 * refresh_rate_matches delegates to fuzzyCompareRefreshRates rather than restating its
 * tolerance, so verification cannot drift from the layer that applies the mode. If the
 * delegation is replaced by a local constant, this is the check that notices.
 */
TEST_F(ConfigParityTest, SharedRefreshComparatorDelegatesToLibdisplaydevice) {
  const std::string code = engine_code("src/platform/windows/display_helper_refresh_match.h");
  ASSERT_FALSE(code.empty()) << "Shared refresh comparator produced no code after comment stripping.";

  EXPECT_NE(code.find("win_utils::fuzzyCompareRefreshRates"), std::string::npos)
    << "display_helper::refresh_rate_matches no longer delegates to "
       "win_utils::fuzzyCompareRefreshRates. Verification has to use the same window as the "
       "layer that applied the mode, or a mode that took will read as one that did not.";
}
