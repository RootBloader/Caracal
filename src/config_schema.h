/**
 * @file src/config_schema.h
 * @brief Declarations for the paired-channel configuration schema.
 *
 * Caracal: the schema behind GET/POST /config on the nvhttp HTTPS server. One
 * entry per key that config::apply_config understands, carrying the value type,
 * accepted range or value set, compile-time default, and effect class, so a
 * paired client can render a settings UI and the POST handler can refuse
 * anything the parser would not accept.
 */
#pragma once

// standard includes
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

namespace config_schema {

  constexpr int SCHEMA_VERSION = 1;  ///< Version of the schema document format itself.

  /**
   * @brief When a change to the key takes effect.
   */
  enum class effect_e {
    live,  ///< Consumers read the value per use; a change is picked up as soon as it is applied.
    next_stream,  ///< Read when a session, stream, or process starts; a change applies to the next stream.
    restart  ///< Bound at process or listener startup; a change needs a host restart.
  };

  /**
   * @brief Schema entry for a single configuration key.
   *
   * The "action" type is the odd one out: it is a command rather than a stored
   * value. A client renders it as a button and POSTs true for it; the host runs
   * the command and drops the key, so it never reaches the config file and has
   * no default, no current value, and nothing to revert. It is modelled as a
   * schema key so that commands ride the schema, the config POST and every
   * client's settings UI instead of each growing a special case.
   */
  struct key_schema_t {
    std::string_view name;  ///< Configuration key as written in the config file.
    std::string_view type;  ///< One of: int, double, bool, string, path, enum, enum_dynamic, int_map, json, string_list, action.
    std::string_view group;  ///< Grouping hint for client UIs.
    effect_e effect;  ///< When a change to this key takes effect.
    std::optional<double> min = std::nullopt;  ///< Inclusive lower bound for int/double keys.
    std::optional<double> max = std::nullopt;  ///< Inclusive upper bound for int/double keys.
    std::vector<std::string_view> values = {};  ///< Accepted values for enum keys.
    std::string_view enum_source = {};  ///< Name of the live enumeration in the GET document for enum_dynamic keys.
    nlohmann::json default_value = nullptr;  ///< Compile-time default; null when the default is computed at runtime.
    bool deprecated = false;  ///< True for keys kept only for config-file compatibility.
    bool lockout = false;  ///< True for keys that can lock the operator or a client out of the host (network, identity, and encryption settings). Still writable, but the client should confirm-and-revert.
    bool executes_command = false;  ///< True when the host runs this key's value as a shell command; such keys are read-only over the paired channel and POST /config refuses them.
  };

  /**
   * @brief All schema entries, one per key apply_config parses (minus flags and credential state).
   */
  const std::vector<key_schema_t> &keys();

  /**
   * @brief Look up a schema entry by key name.
   * @param name Configuration key name.
   * @return Pointer into the schema table, or nullptr for unknown keys.
   */
  const key_schema_t *find_key(std::string_view name);

  /**
   * @brief Validate a proposed value for one key and normalize it for the config writer.
   *
   * Treats the input as hostile: the type must match the schema, numbers must sit
   * inside the declared range, enum values must be members of the declared set, and
   * no plain-text value may contain a line break (a newline in a value would let one
   * key smuggle another line into the config file).
   *
   * @param key Schema entry the value is proposed for.
   * @param value Proposed JSON value; null always validates and means "remove the key".
   * @param normalized Receives the value in the shape merge_config should write.
   * @return An error message, or std::nullopt when the value is acceptable.
   */
  std::optional<std::string> validate(const key_schema_t &key, const nlohmann::json &value, nlohmann::json &normalized);

  /**
   * @brief Build the "keys" array of the GET /config document.
   */
  nlohmann::json schema_json();

  /**
   * @brief Apply a validated value for a live-class key to the running configuration.
   *
   * The live keys are plain bools whose consumers read the config global per
   * use, so a store to the global is the whole mid-session apply. A null value
   * means the key was removed from the file and puts the compile-time default
   * back in force.
   *
   * @param key Schema entry, expected to carry effect_e::live.
   * @param normalized Value in the shape validate() produced; null reverts to the default.
   * @return True when the key is a known live key and was applied.
   */
  bool apply_live(const key_schema_t &key, const nlohmann::json &normalized);

  /**
   * @brief Wire name of an effect class ("live", "next-stream", "restart").
   */
  std::string_view effect_name(effect_e effect);

}  // namespace config_schema
