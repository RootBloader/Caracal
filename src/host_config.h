/**
 * @file src/host_config.h
 * @brief Reading and writing the host config file, with no server attached.
 *
 * The paired HTTPS channel and the in-process UI both configure the same host,
 * so they call the same code. Before this existed the two would have had
 * separate validation and separate ideas of what "applied" means, and the
 * drift shows up as a settings page that disagrees with itself.
 *
 * Nothing here knows about HTTP. get() builds the document GET /config serves,
 * apply() is the whole of POST /config minus the request parsing, and both are
 * callable from any thread.
 */
#pragma once

// standard includes
#include <mutex>
#include <string>
#include <string_view>

// lib includes
#include <nlohmann/json.hpp>

namespace host_config {

  /**
   * @brief What apply() decided, in the shape the HTTPS handler answers with.
   */
  struct result_t {
    int status;  ///< HTTP status: 200 written, 400 refused, 409 stale token, 500 write failed.
    nlohmann::json body;  ///< Response document, identical on both channels.
  };

  /**
   * @brief Serializes the read-compare-merge-write sequence in apply().
   *
   * The version token alone cannot do it: two writers can both read the same
   * token, both pass the comparison, and the second then clobbers the first.
   * confighttp::saveConfig takes this lock too, which is the only thing
   * standing between the legacy web UI and a corrupted config file.
   */
  extern std::mutex write_mutex;

  /**
   * @brief Hex-encode the SHA-256 digest of the raw config file bytes.
   *
   * The token identifies one exact revision of the file. A write must echo the
   * token it read, which refuses writes based on a stale read.
   *
   * @param raw Raw config file contents.
   * @return Lowercase hex SHA-256 of the contents.
   */
  std::string version_token(const std::string &raw);

  /**
   * @brief Merge incoming key/value pairs into the existing config text.
   *
   * Line-preserving read-modify-write: comments, blank lines, and untouched
   * keys are kept verbatim; a null or empty value removes a key. Pure, so it
   * needs no lock of its own; apply() calls it under write_mutex.
   *
   * @param existing Current file contents (empty when the file does not yet exist).
   * @param input_tree Parsed JSON object of key/value edits.
   * @return The merged file contents to write.
   */
  std::string merge_config(const std::string &existing, const nlohmann::json &input_tree);

  /**
   * @brief The configuration document: schema, current values, live enums.
   *
   * values comes from re-parsing the file, not from the running globals, so it
   * is what the host will read at its next start rather than what it holds now.
   *
   * @return { schema_version, config_version, keys, values, enums }.
   */
  nlohmann::json get();

  /**
   * @brief Validate a set of proposed settings and write the ones that pass.
   *
   * All or nothing: one bad key rejects the whole request, so a caller never
   * has to work out which half of its edit landed. Keys whose value the host
   * runs as a shell command are refused unless the trusted local bridge opts
   * in explicitly.
   *
   * @param config_version Token from the get() the caller based its edit on.
   * @param settings Object of key to value; a null value removes the key.
   * @param allow_commands True only for the host's local UI bridge.
   * @param source Who asked, for the log. Empty names the channel instead:
   *        the local UI when `allow_commands` is set, a paired client otherwise.
   * @return Status and body. On 200 the body carries the new token and the
   *         applied / pending_stream / pending_restart buckets.
   */
  result_t apply(const std::string &config_version, const nlohmann::json &settings,
                 bool allow_commands = false, std::string_view source = {});

}  // namespace host_config
