/**
 * @file src/extensions.cpp
 * @brief Optional host components: status and install, lifted out of confighttp.
 */
// standard includes
#include <charconv>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

// local includes
#include "extensions.h"
#include "logging.h"

#ifdef _WIN32
  // lib includes
  #include <boost/filesystem.hpp>
  #include <boost/process/v1.hpp>

  // local includes
  #include "platform/common.h"
  #include "platform/windows/misc.h"
  #include "platform/windows/steam_audio.h"
  #include "platform/windows/virtual_display.h"
#endif

using namespace std::literals;

namespace extensions {

  /**
   * @brief The two Steam streaming audio rows, in the order they are listed.
   *
   * One row per device rather than one for the pair. They are separate .inf
   * files installing separate devices, and a machine that has had Steam almost
   * always has the speakers without the microphone, because Steam creates the
   * speakers on its first stream and the microphone only on request. Reported
   * as a pair, that machine read "not installed" about speakers the person can
   * see in Device Manager.
   */
  struct steam_audio_row_t {
    const char *id;  ///< Extension id, also the install id.
    const char *name;  ///< Row title.
    const char *hint;  ///< Why it is wanted.
  };

  constexpr steam_audio_row_t STEAM_AUDIO_ROWS[] = {
    {"steam_audio_speakers", "Steam Streaming Speakers", "The sink host audio is captured through. Without it Caracal captures whatever your default output device is, and everything else on the machine hears the stream too."},
    {"steam_audio_microphone", "Steam Streaming Microphone", "The source client mic passthrough will use. Nothing else needs it."},
  };

#ifdef _WIN32

  /**
   * @brief Map an extension id to the Steam audio device it stands for.
   *
   * @param id Id from the inventory, or from a caller that made one up.
   * @return The device, or nothing when the id is not one of the two.
   */
  static std::optional<platf::steam_audio::device_e> steam_audio_device(const std::string &id) {
    if (id == STEAM_AUDIO_ROWS[0].id) {
      return platf::steam_audio::device_e::speakers;
    }
    if (id == STEAM_AUDIO_ROWS[1].id) {
      return platf::steam_audio::device_e::microphone;
    }
    return std::nullopt;
  }

  vigembus_status_t vigembus_status() {
    vigembus_status_t status {false, "", false, VIGEMBUS_PACKAGED_VERSION};

    auto system_root = std::getenv("SystemRoot");
    std::filesystem::path driver_path = std::filesystem::path(system_root ? system_root : "C:\\Windows") / "System32" / "drivers" / "ViGEmBus.sys";

    std::error_code ec;
    if (!std::filesystem::exists(driver_path, ec)) {
      return status;
    }

    status.installed = platf::getFileVersionInfo(driver_path, status.version);
    if (!status.installed) {
      return status;
    }

    // The driver works with Sunshine's input path from 1.17 on. The version
    // string comes from the file's version resource, but parse it as if it
    // did not: no exceptions, no assumptions about its shape.
    auto parse_part = [](std::string_view part) -> int {
      int value = -1;
      std::from_chars(part.data(), part.data() + part.size(), value);
      return value;
    };

    auto first_dot = status.version.find('.');
    if (first_dot != std::string::npos) {
      auto second_dot = status.version.find('.', first_dot + 1);
      auto major = parse_part(std::string_view(status.version).substr(0, first_dot));
      auto minor = parse_part(std::string_view(status.version).substr(first_dot + 1, second_dot == std::string::npos ? std::string::npos : second_dot - first_dot - 1));
      if (major >= 0 && minor >= 0) {
        status.version_compatible = (major > 1) || (major == 1 && minor >= 17);
      }
    }

    return status;
  }

  install_result_t vigembus_install() {
    // The install used to run from the settings app, which asked for elevation
    // through UAC. It runs inside the host now, and the host has whatever token
    // it started with: run_command's elevated flag only fetches the console
    // user's administrator token when the caller is SYSTEM. So a host started
    // from a console by an administrator who did not elevate gets a limited
    // token, the driver install is denied, and the only clue is an exit code.
    // Say so before starting an installer that cannot succeed.
    if (!platf::is_running_as_system() && !platf::is_process_elevated()) {
      return {install_outcome_e::refused, 0, "Installing ViGEmBus needs administrator rights, and Caracal does not have them. Install Caracal so it runs as a service, or start Caracal.exe as an administrator, then try again."};
    }

    // The packaged installer ships beside the host binary.
    const std::filesystem::path installer_path = platf::appdata().parent_path() / "third-party" / "vigembus_installer.exe";

    std::error_code exists_ec;
    if (!std::filesystem::exists(installer_path, exists_ec)) {
      return {install_outcome_e::refused, 0, std::format("The packaged ViGEmBus installer is missing at {}", installer_path.string())};
    }

    // Run the installer elevated and non-interactive, and wait for it.
    std::error_code ec;
    boost::filesystem::path working_dir = boost::filesystem::path(installer_path.string()).parent_path();
    boost::process::v1::environment env = boost::this_process::environment();

    // Quoted: the packaged layout puts the installer under Program Files,
    // and an unquoted spaced path leans on CreateProcess prefix guessing.
    const std::string install_cmd = std::format("\"{}\" /quiet", installer_path.string());
    auto child = platf::run_command(true, false, install_cmd, working_dir, env, nullptr, ec, nullptr);

    if (ec) {
      return {install_outcome_e::failed, 0, std::format("The ViGEmBus installer failed to start: {}", ec.message())};
    }

    child.wait(ec);
    if (ec) {
      return {install_outcome_e::failed, 0, std::format("Waiting on the ViGEmBus installer failed: {}", ec.message())};
    }

    int exit_code = child.exit_code();
    if (exit_code != 0) {
      return {install_outcome_e::failed, exit_code, std::format("The ViGEmBus installer exited with code {}", exit_code)};
    }

    BOOST_LOG(info) << "ViGEmBus installer completed successfully"sv;
    return {install_outcome_e::ok, 0, ""};
  }

  /**
   * @brief Install one Steam streaming audio device.
   *
   * @param device Which device to install.
   * @return Outcome, refused when nothing could run.
   */
  static install_result_t steam_audio_install(platf::steam_audio::device_e device) {
    // Same trap as ViGEmBus: a driver install from a host with a limited token
    // is denied by Windows, and the only thing that comes back is a number.
    if (!platf::is_running_as_system() && !platf::is_process_elevated()) {
      return {install_outcome_e::refused, 0, "Installing the Steam streaming audio drivers needs administrator rights, and Caracal does not have them. Install Caracal so it runs as a service, or start Caracal.exe as an administrator, then try again."};
    }

    auto result = platf::steam_audio::install(device);
    if (result.ok) {
      return {install_outcome_e::ok, 0, ""};
    }

    // No driver file anywhere means nothing ran at all.
    return {result.no_source ? install_outcome_e::refused : install_outcome_e::failed, 0, result.error};
  }

#else

  vigembus_status_t vigembus_status() {
    return {false, "", false, ""};
  }

  install_result_t vigembus_install() {
    return {install_outcome_e::refused, 0, "ViGEmBus is only available on Windows"};
  }

#endif

  nlohmann::json list_json() {
    nlohmann::json list = nlohmann::json::array();

    // ViGEmBus: the virtual gamepad driver, packaged with Caracal.
    {
      auto status = vigembus_status();
      nlohmann::json entry;
      entry["id"] = "vigembus";
      entry["name"] = "ViGEmBus virtual gamepad driver";
      entry["installed"] = status.installed;
#ifdef _WIN32
      entry["installable"] = true;
#else
      entry["installable"] = false;
      entry["error"] = "ViGEmBus is only available on Windows";
#endif
      entry["version"] = status.version;
      entry["packaged_version"] = status.packaged_version;
      entry["version_compatible"] = status.version_compatible;
      entry["hint"] = "Without it a controller pairs and streams but does nothing.";
      list.push_back(entry);
    }

    // Steam streaming audio: the Speakers sink and the Microphone source, one
    // row each. Steam's driver files are used when they are there; Caracal's
    // packaged copies are used when they are not.
#ifdef _WIN32
    auto audio_status = platf::steam_audio::status();
#endif
    for (const auto &row : STEAM_AUDIO_ROWS) {
      nlohmann::json entry;
      entry["id"] = row.id;
      entry["name"] = row.name;
      entry["hint"] = row.hint;
#ifdef _WIN32
      entry["installable"] = true;
      const auto &device = platf::steam_audio::device_of(audio_status, *steam_audio_device(row.id));
      entry["installed"] = device.present;
      // Only worth saying about a device that is not there. A machine can have
      // a working device whose installer files have since been deleted, and
      // that is not a problem anybody needs told about.
      if (!device.present && !device.blocked.empty()) {
        entry["blocked"] = device.blocked;
      }
      if (!audio_status.error.empty()) {
        entry["error"] = audio_status.error;
      }
#else
      entry["installable"] = false;
      entry["installed"] = false;
      entry["error"] = "Steam streaming audio is only available on Windows";
#endif
      list.push_back(entry);
    }

    // The virtual display driver: state only. The Headless toggle drives it.
    {
      nlohmann::json entry;
      entry["id"] = "virtual_display";
      entry["name"] = "Virtual display driver";
      entry["installable"] = false;
#ifdef _WIN32
      entry["installed"] = VDISPLAY::isVirtualDisplayDriverInstalled();
#else
      entry["installed"] = false;
#endif
      entry["hint"] = "State only. The Headless toggle turns it on and off; it is never installed from here.";
      list.push_back(entry);
    }

    return list;
  }

  install_result_t install(const std::string &id) {
    // The id is hostile input: exact matches against the known inventory
    // only, and it is never echoed back.
    if (id == "vigembus") {
      return vigembus_install();
    }

    if (id == STEAM_AUDIO_ROWS[0].id || id == STEAM_AUDIO_ROWS[1].id) {
#ifdef _WIN32
      return steam_audio_install(*steam_audio_device(id));
#else
      return {install_outcome_e::refused, 0, "Steam streaming audio is only available on Windows"};
#endif
    }

    // The old id, from before the two devices were separated. It still works
    // from the command line, and installs whichever of the two is missing.
    if (id == "steam_audio") {
#ifdef _WIN32
      auto audio_status = platf::steam_audio::status();
      for (const auto &row : STEAM_AUDIO_ROWS) {
        auto device = *steam_audio_device(row.id);
        if (platf::steam_audio::device_of(audio_status, device).present) {
          continue;
        }

        // The first failure wins, so what the person reads is the reason the
        // thing that stopped stopped, not whatever happened afterwards.
        auto result = steam_audio_install(device);
        if (result.outcome != install_outcome_e::ok) {
          return result;
        }
      }
      return {install_outcome_e::ok, 0, ""};
#else
      return {install_outcome_e::refused, 0, "Steam streaming audio is only available on Windows"};
#endif
    }

    if (id == "virtual_display") {
      return {install_outcome_e::refused, 0, "The virtual display driver is driven by the Headless toggle and is never installed from here"};
    }

    return {install_outcome_e::refused, 0, "Unknown extension id. Known ids: vigembus, steam_audio_speakers, steam_audio_microphone, virtual_display"};
  }

  nlohmann::json to_json(const install_result_t &result) {
    nlohmann::json tree;
    tree["status"] = (result.outcome == install_outcome_e::ok);
    switch (result.outcome) {
      case install_outcome_e::ok:
        tree["outcome"] = "ok";
        break;
      case install_outcome_e::failed:
        tree["outcome"] = "failed";
        break;
      case install_outcome_e::refused:
        tree["outcome"] = "refused";
        break;
    }
    if (result.exit_code != 0) {
      tree["exit_code"] = result.exit_code;
    }
    if (!result.error.empty()) {
      tree["error"] = result.error;
    }
    return tree;
  }

}  // namespace extensions
