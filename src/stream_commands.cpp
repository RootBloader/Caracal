/**
 * @file src/stream_commands.cpp
 * @brief Global commands that run before and after a desktop stream.
 */

#include "stream_commands.h"

#include <algorithm>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem.hpp>
#include <boost/process/v1.hpp>
#include <boost/program_options/parsers.hpp>

#include "config.h"
#include "logging.h"

namespace stream_commands {
  using namespace std::literals;

  namespace {
    std::mutex command_mutex;
    boost::process::v1::environment command_environment = boost::this_process::environment();
    std::vector<config::prep_cmd_t> commands;
    std::size_t completed_commands = 0;
    bool session_active = false;

    std::string_view::iterator find_match(
      std::string_view::iterator begin,
      const std::string_view::iterator end
    ) {
      int depth = 0;
      --begin;
      do {
        ++begin;
        if (begin == end) {
          break;
        }
        if (*begin == '(') {
          ++depth;
        } else if (*begin == ')') {
          --depth;
        }
      } while (begin != end && depth != 0);

      if (begin == end) {
        throw std::out_of_range("Missing closing bracket ')'");
      }
      return begin;
    }

    std::string expand_environment(
      boost::process::v1::environment &environment,
      const std::string_view raw
    ) {
      auto position = raw.begin();
      auto dollar = std::find(position, raw.end(), '$');
      std::stringstream expanded;

      while (dollar != raw.end()) {
        auto next = dollar + 1;
        if (next == raw.end()) {
          // A '$' at the very end stays literal. Breaking with `dollar` still on it dropped it,
          // because the final write below stops at `dollar`.
          dollar = raw.end();
          break;
        }
        if (*next == '(') {
          expanded.write(position, dollar - position);
          const auto variable_begin = next + 1;
          const auto variable_end = find_match(next, raw.end());
          auto variable_name = std::string {variable_begin, variable_end};
#ifdef _WIN32
          const auto existing = std::find_if(environment.cbegin(), environment.cend(), [&](const auto &entry) {
            return boost::iequals(entry.get_name(), variable_name);
          });
          if (existing != environment.cend()) {
            variable_name = existing->get_name();
          }
#endif
          expanded << environment[variable_name].to_string();
          position = variable_end + 1;
          next = variable_end;
        } else if (*next == '$') {
          expanded.write(position, next - position);
          position = next + 1;
          ++next;
        }
        dollar = std::find(next, raw.end(), '$');
      }

      expanded.write(position, dollar - position);
      return expanded.str();
    }

    /**
     * @brief Expand `$(NAME)` references, or keep the command as written when it can't be.
     *
     * An unclosed `$(` makes expand_environment throw. refresh() runs in main() before anything
     * catches, so one typo in a start or undo command took the host down at startup, and every
     * restart after it, instead of costing that one command its expansion.
     *
     * @param environment Environment the references are looked up in.
     * @param raw The command as it is in the configuration.
     * @return The expanded command, or `raw` when it could not be expanded.
     */
    std::string expand_or_keep(boost::process::v1::environment &environment, const std::string &raw) {
      try {
        return expand_environment(environment, raw);
      } catch (const std::exception &error) {
        BOOST_LOG(warning) << "Could not expand the environment references in stream command ["sv << raw
                           << "]: "sv << error.what() << "; it will run as written"sv;
        return raw;
      }
    }

    boost::filesystem::path command_working_directory(const std::string &command) {
      std::vector<std::string> parts;
      try {
#ifdef _WIN32
        parts = boost::program_options::split_winmain(command);
#else
        parts = boost::program_options::split_unix(command);
#endif
      } catch (const std::exception &parse_error) {
        BOOST_LOG(error) << "Could not parse stream command ["sv << command << "]: "sv << parse_error.what();
        return {};
      }
      if (parts.empty() || parts.front().find("://") != std::string::npos) {
        return {};
      }

      boost::filesystem::path executable(parts.front());
      if (!executable.is_absolute()) {
        executable = boost::process::v1::search_path(parts.front());
      }
      return executable.empty() ? boost::filesystem::path {} : executable.parent_path();
    }

    void refresh_locked() {
      command_environment = boost::process::v1::environment(boost::this_process::environment());
      commands.clear();
      commands.reserve(config::sunshine.prep_cmds.size());
      for (const auto &command : config::sunshine.prep_cmds) {
        commands.emplace_back(
          expand_or_keep(command_environment, command.do_cmd),
          expand_or_keep(command_environment, command.undo_cmd),
          bool {command.elevated}
        );
      }
      completed_commands = 0;
    }

    void set_launch_environment(const rtsp_stream::launch_session_t &session) {
      command_environment["SUNSHINE_CLIENT_WIDTH"] = std::to_string(session.width);
      command_environment["SUNSHINE_CLIENT_HEIGHT"] = std::to_string(session.height);
      command_environment["SUNSHINE_CLIENT_FPS"] = std::to_string(session.fps);
      command_environment["SUNSHINE_CLIENT_HDR"] = session.enable_hdr ? "true" : "false";
      command_environment["SUNSHINE_CLIENT_GCMAP"] = std::to_string(session.gcmap);
      command_environment["SUNSHINE_CLIENT_HOST_AUDIO"] = session.host_audio ? "true" : "false";
      command_environment["SUNSHINE_CLIENT_ENABLE_SOPS"] = session.enable_sops ? "true" : "false";

      switch (session.surround_info & 65535) {
        case 6:
          command_environment["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "5.1";
          break;
        case 8:
          command_environment["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "7.1";
          break;
        case 2:
        default:
          command_environment["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "2.0";
          break;
      }
      command_environment["SUNSHINE_CLIENT_AUDIO_SURROUND_PARAMS"] = session.surround_params;
    }

    /**
     * @brief Run the undo commands of every start command that ran, newest first.
     *
     * @return How many undo commands were started.
     */
    std::size_t stop_locked() {
      std::error_code ec;
      std::size_t undone = 0;
      for (auto index = completed_commands; index > 0; --index) {
        const auto &command = commands[index - 1];
        if (command.undo_cmd.empty()) {
          continue;
        }
        ++undone;

        auto working_directory = command_working_directory(command.undo_cmd);
        BOOST_LOG(info) << "Executing stream undo command: ["sv << command.undo_cmd << ']';
        auto child = platf::run_command(
          command.elevated,
          true,
          command.undo_cmd,
          working_directory,
          command_environment,
          nullptr,
          ec,
          nullptr
        );
        if (ec) {
          BOOST_LOG(warning) << "Could not run stream undo command ["sv << command.undo_cmd << "]: "sv << ec.message();
          ec.clear();
          continue;
        }
        child.wait(ec);
        if (ec) {
          BOOST_LOG(warning) << "Waiting for stream undo command failed: "sv << ec.message();
          ec.clear();
        } else if (child.exit_code() != 0) {
          BOOST_LOG(warning) << "Stream undo command exited with code "sv << child.exit_code();
        }
      }
      completed_commands = 0;
      session_active = false;
      return undone;
    }

    class deinit_t final: public platf::deinit_t {
    public:
      ~deinit_t() override {
        stop();
      }
    };
  }  // namespace

  void refresh() {
    std::lock_guard lock {command_mutex};
    if (session_active) {
      BOOST_LOG(warning) << "Ignored a stream-command refresh while a desktop session was active"sv;
      return;
    }
    refresh_locked();
  }

  int start(const std::shared_ptr<rtsp_stream::launch_session_t> &launch_session) {
    std::lock_guard lock {command_mutex};
    if (session_active) {
      return 409;
    }

    refresh_locked();
    set_launch_environment(*launch_session);
    session_active = true;

    std::error_code ec;
    std::size_t ran = 0;
    for (std::size_t index = 0; index < commands.size(); ++index) {
      const auto &command = commands[index];
      completed_commands = index + 1;
      if (command.do_cmd.empty()) {
        continue;
      }

      auto working_directory = command_working_directory(command.do_cmd);
      BOOST_LOG(info) << "Executing stream start command: ["sv << command.do_cmd << ']';
      auto child = platf::run_command(
        command.elevated,
        true,
        command.do_cmd,
        working_directory,
        command_environment,
        nullptr,
        ec,
        nullptr
      );
      if (ec == std::errc::permission_denied) {
        BOOST_LOG(warning) << "Could not run stream start command before interactive login: "sv << ec.message();
        ec.clear();
        continue;
      }
      if (ec) {
        BOOST_LOG(error) << "Could not run stream start command ["sv << command.do_cmd << "]: "sv << ec.message();
        stop_locked();
        return 503;
      }

      child.wait(ec);
      if (ec) {
        BOOST_LOG(error) << "Waiting for stream start command failed: "sv << ec.message();
        stop_locked();
        return 503;
      }
      if (child.exit_code() != 0) {
        BOOST_LOG(error) << "Stream start command exited with code "sv << child.exit_code();
        stop_locked();
        return 503;
      }
      ++ran;
    }

    if (ran == 0) {
      BOOST_LOG(info) << "Desktop session started"sv;
    } else {
      BOOST_LOG(info) << "Desktop session started; "sv << ran << " stream start command(s) ran"sv;
    }
    return 0;
  }

  bool active() {
    std::lock_guard lock {command_mutex};
    return session_active;
  }

  void stop() {
    std::lock_guard lock {command_mutex};
    if (!session_active && completed_commands == 0) {
      return;
    }
    if (const auto undone = stop_locked(); undone > 0) {
      BOOST_LOG(info) << "Desktop stream commands stopped; "sv << undone << " undo command(s) ran"sv;
    } else {
      BOOST_LOG(debug) << "Desktop stream commands stopped; none to undo"sv;
    }
  }

  std::unique_ptr<platf::deinit_t> init() {
    return std::make_unique<deinit_t>();
  }
}  // namespace stream_commands
