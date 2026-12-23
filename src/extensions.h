/**
 * @file src/extensions.h
 * @brief Optional host components: what is installed, what can be installed.
 *
 * An extension is a component a Caracal host installs on top of itself:
 * the ViGEmBus gamepad driver, the Steam streaming audio drivers, the
 * virtual display driver. Each is installed on request, never automatically,
 * and a feature that needs a missing extension names it as the reason.
 *
 * Everything here is server-agnostic: no HTTP types, no web-UI coupling.
 * The deferred paired-channel GET/POST /extensions endpoints will be thin
 * wrappers over these functions when the client side lands.
 */
#pragma once

// standard includes
#include <string>

// lib includes
#include <nlohmann/json.hpp>

namespace extensions {

  /**
   * @brief ViGEmBus driver state read from the installed driver file.
   */
  struct vigembus_status_t {
    bool installed;  ///< ViGEmBus.sys exists and its version could be read.
    std::string version;  ///< File version of the installed driver, empty when absent.
    bool version_compatible;  ///< Installed version is 1.17 or newer.
    std::string packaged_version;  ///< Version of the installer Caracal ships.
  };

  /**
   * @brief Read ViGEmBus driver version and installation status from the system.
   *
   * @return Status of the installed driver, all-false off Windows.
   */
  vigembus_status_t vigembus_status();

  /**
   * @brief What happened to an install request.
   */
  enum class install_outcome_e {
    ok,  ///< The install ran and succeeded.
    failed,  ///< The install ran and failed.
    refused,  ///< Nothing ran: unknown id, not installable, or a missing prerequisite.
  };

  /**
   * @brief Result of an install request, with the reason when it did not succeed.
   */
  struct install_result_t {
    install_outcome_e outcome;  ///< Whether the install succeeded, failed, or was refused.
    int exit_code;  ///< Installer process exit code when one ran, 0 otherwise.
    std::string error;  ///< Plain-English reason when the outcome is not ok.
  };

  /**
   * @brief Run the packaged ViGEmBus installer elevated and wait for it.
   *
   * @return Outcome with the installer exit code, refused when the packaged
   *         installer is absent or the platform is not Windows.
   */
  install_result_t vigembus_install();

  /**
   * @brief List every extension: id, name, install state, installable flag, why-needed hint.
   *
   * The inventory is fixed: vigembus (installable), steam_audio_speakers and
   * steam_audio_microphone (installable, one row each because a machine
   * routinely has one and not the other), virtual_display (state only, driven
   * by the Headless toggle). The array is the shape the deferred paired-channel
   * GET /extensions endpoint will serve verbatim.
   *
   * @return JSON array with one object per extension.
   */
  nlohmann::json list_json();

  /**
   * @brief Install one extension by id.
   *
   * The id is hostile input: it is matched exactly against the known ids and
   * never echoed back. Unknown ids and virtual_display are refused.
   *
   * @param id Extension id to install.
   * @return Outcome of the request.
   */
  install_result_t install(const std::string &id);

  /**
   * @brief Serialize an install result for the subcommand and the future endpoint.
   *
   * @param result Result to serialize.
   * @return JSON object: status, outcome, error when set, exit_code when an installer ran.
   */
  nlohmann::json to_json(const install_result_t &result);

}  // namespace extensions
