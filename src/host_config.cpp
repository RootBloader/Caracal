/**
 * @file src/host_config.cpp
 * @brief Reading and writing the host config file, with no server attached.
 */
// standard includes
#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

// local includes
#include "caracal_bridge.h"
#include "config.h"
#include "config_schema.h"
#include "crypto.h"
#include "display_device.h"
#include "platform/windows/display_helper_integration.h"
#include "file_handler.h"
#include "host_config.h"
#include "logging.h"
#include "platform/common.h"

using namespace std::literals;

namespace host_config {

  std::mutex write_mutex;

  namespace {

    /**
     * @brief Run the command an action-typed schema key stands for.
     *
     * The dispatch table. Which keys are actions is the schema's business, not
     * this function's; what each one does is this function's business and
     * nobody else's, so a second action needs a schema entry and one more line
     * here. Called with host_config::write_mutex held, since the merge that
     * finds the key runs under it.
     *
     * @param name Configuration key name, already known to be action-typed.
     */
    void run_action(const std::string &name) {
      if (name == "reset_display_device_config") {
        BOOST_LOG(info) << "Resetting display device config..."sv;
        std::ignore = display_helper_integration::reset_persistence();
        return;
      }
      BOOST_LOG(warning) << "Action key '"sv << name << "' has no command behind it"sv;
    }

    /**
     * @brief Describe one requested setting for the log, hiding redacted values.
     *
     * @param name Configuration key name.
     * @param value Normalized value; null or an empty string removes the key.
     * @return For example `'upnp' = false` or `'output_name' removed`.
     */
    std::string describe_setting(const std::string &name, const nlohmann::json &value) {
      if (value.is_null() || (value.is_string() && value.get<std::string>().empty())) {
        return "'" + name + "' removed";
      }
      if (std::ranges::find(config::redacted_config, name) != config::redacted_config.end()) {
        return "'" + name + "' = [redacted]";
      }
      constexpr std::size_t max_value_length = 120;
      auto text = value.is_string() ? value.get<std::string>() : value.dump();
      if (text.size() > max_value_length) {
        text = text.substr(0, max_value_length) + "...";
      }
      return "'" + name + "' = " + text;
    }

  }  // namespace

  std::string version_token(const std::string &raw) {
    const auto digest = crypto::hash(raw);
    static constexpr char hex_chars[] = "0123456789abcdef";
    std::string token;
    token.reserve(digest.size() * 2);
    for (const auto byte : digest) {
      token.push_back(hex_chars[byte >> 4]);
      token.push_back(hex_chars[byte & 0x0F]);
    }
    return token;
  }

  /**
   * @brief Merge incoming key/value pairs into the existing config text.
   *
   * Caracal: upstream rebuilt the whole file from the POST body, so every key the caller
   * omitted was deleted and there was no merge. A Caracal host carries config keys
   * upstream does not know, so a writer built against upstream's key list would silently
   * drop them. This is a read-modify-write against the parsed key set: comments, blank
   * lines, and untouched keys are preserved verbatim; a key present in the body replaces
   * its existing line in place, or is appended if it is new; an empty or null value
   * removes the key, which matches upstream's "empty means fall back to default".
   *
   * Action keys are the exception to all of that: they are commands rather than
   * values, so they are run here and never written. This is the one place that
   * sees a write actually commit, which is why running them lives here.
   *
   * @param existing Current file contents (empty when the file does not yet exist).
   * @param input_tree Parsed JSON object from the request body.
   * @return The merged file contents to write.
   */
  std::string merge_config(const std::string &existing, const nlohmann::json &input_tree) {
    // Edits keyed by config key. A nullopt value means "remove this key".
    std::map<std::string, std::optional<std::string>> edits;
    for (const auto &[k, v] : input_tree.items()) {
      // Whether a key is a command is the schema's answer, not a name this
      // function knows: a new action needs nothing here.
      if (const auto *schema = config_schema::find_key(k); schema && schema->type == "action") {
        if (v.is_boolean() && v.get<bool>()) {
          run_action(k);
        }
        continue;  // never reaches the file
      }
      if (v.is_null() || (v.is_string() && v.get<std::string>().empty())) {
        edits[k] = std::nullopt;
      } else {
        // v.dump() produces valid JSON, which is not what we want for plain string
        // values in this key = value format, so unwrap strings the way upstream did.
        edits[k] = v.is_string() ? v.get<std::string>() : v.dump();
      }
    }

    auto trim = [](const std::string &s) -> std::string {
      const auto b = s.find_first_not_of(" \t\r\n");
      if (b == std::string::npos) {
        return {};
      }
      const auto e = s.find_last_not_of(" \t\r\n");
      return s.substr(b, e - b + 1);
    };

    // Preserve the file's dominant line ending rather than mixing CRLF and LF.
    const std::string nl = (existing.find("\r\n") != std::string::npos) ? "\r\n" : "\n";

    // Split into lines without their terminators.
    std::vector<std::string> lines;
    {
      std::string cur;
      for (const char c : existing) {
        if (c == '\n') {
          if (!cur.empty() && cur.back() == '\r') {
            cur.pop_back();
          }
          lines.push_back(std::move(cur));
          cur.clear();
        } else {
          cur.push_back(c);
        }
      }
      if (!cur.empty()) {
        if (cur.back() == '\r') {
          cur.pop_back();
        }
        lines.push_back(std::move(cur));
      }
    }

    // The last line a value that starts on `first` occupies. The reader treats a
    // value that opens with '[' as running to the matching ']', across lines,
    // counting brackets the way config.cpp's skip_list does. Replacing or
    // dropping only the first line left the rest of a multi-line list in the
    // file as stray lines, and any of them containing '=' was then read as a
    // setting of its own.
    //
    // A list that never closes is treated as one line: the reader would take the
    // whole rest of the file as its value, and an edit is no reason to follow it.
    auto last_line_of_value = [&lines](std::size_t first, std::size_t eq) -> std::size_t {
      const auto &head = lines[first];
      const auto open = head.find_first_not_of(" \t", eq + 1);
      if (open == std::string::npos || head[open] != '[') {
        return first;
      }
      int depth = 1;
      std::size_t row = first;
      std::size_t column = open + 1;
      for (;;) {
        const auto &text = lines[row];
        for (; column < text.size(); ++column) {
          if (text[column] == '[') {
            ++depth;
          } else if (text[column] == ']' && --depth == 0) {
            return row;
          }
        }
        if (++row >= lines.size()) {
          return first;
        }
        column = 0;
      }
    };

    std::set<std::string> applied;
    std::vector<std::string> out;
    out.reserve(lines.size() + edits.size());

    for (std::size_t index = 0; index < lines.size(); ++index) {
      const auto &line = lines[index];
      const std::string t = trim(line);
      if (!t.empty() && t.front() != '#') {
        const auto eq = line.find('=');
        if (eq != std::string::npos) {
          const std::string key = trim(line.substr(0, eq));
          const auto it = edits.find(key);
          if (it != edits.end()) {
            applied.insert(key);
            index = last_line_of_value(index, eq);
            if (!it->second.has_value()) {
              continue;  // removal: drop the line
            }
            out.push_back(key + " = " + *it->second);
            continue;
          }
        }
      }
      out.push_back(line);  // comment, blank, or untouched key: keep verbatim
    }

    // Append keys that had no existing line.
    for (const auto &[k, v] : edits) {
      if (v.has_value() && applied.find(k) == applied.end()) {
        out.push_back(k + " = " + *v);
      }
    }

    std::string result;
    for (const auto &line : out) {
      result += line;
      result += nl;
    }
    return result;
  }

  nlohmann::json get() {
    const auto raw = file_handler::read_file(config::sunshine.config_file.c_str());

    nlohmann::json doc;
    doc["schema_version"] = config_schema::SCHEMA_VERSION;
    doc["config_version"] = version_token(raw);
    doc["keys"] = config_schema::schema_json();

    nlohmann::json values = nlohmann::json::object();
    for (auto &[name, value] : config::parse_config(raw)) {
      values[name] = value;
    }
    doc["values"] = values;

    nlohmann::json displays = nlohmann::json::array();
    for (const auto &device : display_device::enumerate_devices()) {
      displays.push_back(nlohmann::json {
        {"id", device.m_device_id},
        {"friendly_name", device.m_friendly_name},
        {"output_name", device.m_display_name},
      });
    }
    nlohmann::json gamepads = nlohmann::json::array();
    for (const auto &option : platf::supported_gamepads(nullptr)) {
      gamepads.push_back(option.name);
    }
    doc["enums"] = nlohmann::json {
      {"displays", displays},
      {"gamepads", gamepads},
    };

    return doc;
  }

  result_t apply(const std::string &config_version, const nlohmann::json &settings,
                 bool allow_commands, std::string_view source) {
    const std::string requester = !source.empty() ? std::string {source} :
                                  allow_commands  ? "the local UI"s :
                                                    "a paired client"s;

    if (!settings.is_object()) {
      BOOST_LOG(warning) << "Config update from "sv << requester << " refused: 'settings' is not an object"sv;
      return {400, nlohmann::json {{"status", false}, {"error", "'settings' must be an object"}}};
    }

    nlohmann::json normalized = nlohmann::json::object();
    nlohmann::json errors = nlohmann::json::array();
    for (const auto &[name, value] : settings.items()) {
      const auto *key = config_schema::find_key(name);
      if (!key) {
        errors.push_back(nlohmann::json {{"key", name}, {"error", "unknown configuration key"}});
        continue;
      }
      // A paired client must never gain arbitrary code execution on the host.
      // The in-process or satellite Caracal UI is the host's own control
      // surface and opts in through the local bridge.
      if (key->executes_command && !allow_commands) {
        errors.push_back(nlohmann::json {{"key", name}, {"error", "command execution is not permitted through this channel"}});
        continue;
      }
      nlohmann::json normal_value;
      if (auto err = config_schema::validate(*key, value, normal_value)) {
        errors.push_back(nlohmann::json {{"key", name}, {"error", *err}});
        continue;
      }
      normalized[name] = std::move(normal_value);
    }

    if (!errors.empty()) {
      std::string reasons;
      for (const auto &item : errors) {
        reasons += (reasons.empty() ? "'"s : "; '"s) + item.at("key").get<std::string>() + "': " + item.at("error").get<std::string>();
      }
      BOOST_LOG(warning) << "Config update from "sv << requester << " refused: "sv << reasons;
      return {400, nlohmann::json {{"status", false}, {"errors", errors}}};
    }
    if (normalized.empty()) {
      BOOST_LOG(warning) << "Config update from "sv << requester << " refused: it named no keys"sv;
      return {400, nlohmann::json {{"status", false}, {"error", "'settings' must name at least one key"}}};
    }

    std::string merged;
    {
      // Held across read, compare, merge and write. The token catches the
      // caller who read an old revision; this catches the two callers who read
      // the same revision at the same moment.
      std::lock_guard lg {write_mutex};

      const auto existing = file_handler::read_file(config::sunshine.config_file.c_str());
      if (const auto current = version_token(existing); current != config_version) {
        BOOST_LOG(warning) << "Config update from "sv << requester << " refused: it was based on an older version of the config"sv;
        return {409, nlohmann::json {{"status", false}, {"error", "config_version is stale"}, {"config_version", current}}};
      }

      merged = merge_config(existing, normalized);
      if (file_handler::write_file(config::sunshine.config_file.c_str(), merged) != 0) {
        BOOST_LOG(error) << "Config update from "sv << requester << " failed: could not write "sv << config::sunshine.config_file;
        return {500, nlohmann::json {{"status", false}, {"error", "Failed to write config file"}}};
      }
    }

    // Live keys take effect now: their consumers read the config globals per
    // use, so storing the new value is the whole apply. Next-stream keys wait
    // for config::reapply() at the next session setup, restart keys for the
    // next process start. The buckets report what actually happened, not what
    // the schema merely promises: a live-declared key apply_live cannot store
    // is reported as pending_stream, never as applied.
    nlohmann::json effects = nlohmann::json::object();
    nlohmann::json applied = nlohmann::json::array();
    nlohmann::json pending_stream = nlohmann::json::array();
    nlohmann::json pending_restart = nlohmann::json::array();
    std::string changes;  // One entry per key, with when it takes effect.
    for (const auto &item : normalized.items()) {
      const auto *key = config_schema::find_key(item.key());
      effects[item.key()] = std::string {config_schema::effect_name(key->effect)};
      std::string_view when;
      switch (key->effect) {
        case config_schema::effect_e::live:
          if (config_schema::apply_live(*key, item.value())) {
            applied.push_back(item.key());
            when = "now"sv;
          } else {
            BOOST_LOG(warning) << "Live-declared config key '"sv << item.key() << "' has no live apply path; deferring to next stream"sv;
            pending_stream.push_back(item.key());
            when = "next stream"sv;
          }
          break;
        case config_schema::effect_e::next_stream:
          pending_stream.push_back(item.key());
          when = "next stream"sv;
          break;
        case config_schema::effect_e::restart:
          pending_restart.push_back(item.key());
          when = "after restart"sv;
          break;
      }
      changes += (changes.empty() ? ""s : ", "s) + describe_setting(item.key(), item.value()) + " (" + std::string {when} + ")";
    }
    BOOST_LOG(info) << "Config updated by "sv << requester << ": "sv << changes;

    // The local UI used to notice writes with a file watcher and a 750 ms
    // debounce, which meant it learned about a remote client's write late and
    // about its own write twice. This tells it exactly once, at the moment the
    // bytes landed.
    try {
      nlohmann::json event;
      event["event"] = "config_changed";
      event["config_version"] = version_token(merged);
      caracal_bridge::raise_event(event.dump());
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "Could not tell the UI the config changed: "sv << e.what();
    }

    return {200, nlohmann::json {
                   {"status", true},
                   {"config_version", version_token(merged)},
                   {"applied", applied},
                   {"pending_stream", pending_stream},
                   {"pending_restart", pending_restart},
                   {"effects", effects},
                 }};
  }

}  // namespace host_config
