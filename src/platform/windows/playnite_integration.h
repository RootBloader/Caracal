/**
 * @file src/platform/windows/playnite_integration.h
 * @brief Caracal shim for the Vibeshine Playnite integration API.
 *
 * Caracal does not carry the Playnite subsystem. Lifted consumers
 * (foreground_app.cpp, game_activity.cpp) include this header unchanged and
 * take their no-Playnite paths: no game is ever reported active and no
 * install directory is ever cached. The declarations mirror Vibeshine's
 * playnite_integration.h so those files compile as written.
 */
#pragma once

#include <string>
#include <vector>

namespace platf::playnite {

  /**
   * @brief Latest game status as the Playnite plugin would report it.
   */
  struct active_game_status_t {
    bool active {false};  ///< Whether the game is currently reported as running.
    std::string id;  ///< Playnite game identifier.
    std::string exe;  ///< Executable path reported for the game.
    std::string install_dir;  ///< Install directory reported for the game.
  };

  /**
   * @brief Look up a cached install directory for a Playnite game.
   * @param playnite_id Playnite game identifier.
   * @param out Receives the cached install directory on success.
   * @return Always `false`: Caracal caches nothing.
   */
  inline bool get_cached_install_dir(const std::string &playnite_id, std::string &out) {
    (void) playnite_id;
    (void) out;
    return false;
  }

  /**
   * @brief Snapshot the latest game status.
   * @return Always inactive: Caracal has no Playnite plugin feed.
   */
  inline active_game_status_t get_active_game_status() {
    return {};
  }

  /**
   * @brief Snapshot every game currently reported as running.
   * @return Always empty: Caracal has no Playnite plugin feed.
   */
  inline std::vector<active_game_status_t> get_active_game_statuses() {
    return {};
  }

}  // namespace platf::playnite
