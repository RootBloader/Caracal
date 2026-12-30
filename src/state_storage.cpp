#include "state_storage.h"

#include "config.h"
#include "file_handler.h"
#include "logging.h"
#include "utility.h"

#include <algorithm>
#include <atomic>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

#include <winsock2.h>
#include <Windows.h>
#include <AclAPI.h>

using namespace std::literals;

namespace statefile {
  namespace {
    namespace fs = std::filesystem;
    namespace pt = boost::property_tree;

    /// Held for a whole read, or a whole read/change/write, of the state file.
    std::mutex state_mutex;

    /**
     * @brief Best-effort rename of an unparseable state file out of the way so a
     *        fresh, valid file can replace it. Preserves the bad copy for forensics.
     *
     * Callers hold state_mutex during their read/modify/write transaction, so this
     * runs serialized with respect to other writers of the same file.
     */
    void quarantine_corrupt_state(const fs::path &path) {
      static std::atomic<unsigned> sequence {0};
      std::error_code ec;
      const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch()
      )
                           .count();
      fs::path quarantine = path;
      // Include a process-unique counter so two corrupt-detections in the same
      // wall-clock second cannot overwrite each other's forensic copy.
      quarantine += ".corrupt-" + std::to_string(stamp) + "-" + std::to_string(sequence.fetch_add(1));
      fs::rename(path, quarantine, ec);
      if (ec) {
        // The subsequent atomic write replaces the file in place anyway, so this is non-fatal.
        BOOST_LOG(warning) << "statefile: could not quarantine corrupt file "sv << path.string()
                           << " (will overwrite in place): "sv << ec.message();
      } else {
        BOOST_LOG(warning) << "statefile: quarantined corrupt state file to "sv << quarantine.string();
      }
    }

    pt::ptree &ensure_root(pt::ptree &tree) {
      auto it = tree.find("root");
      if (it == tree.not_found()) {
        auto inserted = tree.insert(tree.end(), std::make_pair(std::string("root"), pt::ptree {}));
        return inserted->second;
      }
      return it->second;
    }

    void clear_readonly_attribute(const fs::path &path) {
      if (path.empty()) {
        return;
      }
      const auto wide_path = path.wstring();
      const DWORD attributes = GetFileAttributesW(wide_path.c_str());
      if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_READONLY)) {
        return;
      }
      if (SetFileAttributesW(wide_path.c_str(), attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY))) {
        BOOST_LOG(debug) << "statefile: cleared read-only attribute on "sv << path.string();
      } else {
        BOOST_LOG(warning) << "statefile: failed to clear read-only attribute on "sv << path.string()
                           << " (error="sv << GetLastError() << ')';
      }
    }

    bool set_token_privilege(LPCWSTR privilege_name, bool enable) {
      HANDLE raw_token = nullptr;
      if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &raw_token)) {
        return false;
      }
      auto close_token = util::fail_guard([&raw_token]() {
        if (raw_token) {
          CloseHandle(raw_token);
        }
      });

      LUID luid;
      if (!LookupPrivilegeValueW(nullptr, privilege_name, &luid)) {
        return false;
      }
      TOKEN_PRIVILEGES privileges {};
      privileges.PrivilegeCount = 1;
      privileges.Privileges[0].Luid = luid;
      privileges.Privileges[0].Attributes = enable ? SE_PRIVILEGE_ENABLED : 0;
      if (!AdjustTokenPrivileges(raw_token, FALSE, &privileges, sizeof(privileges), nullptr, nullptr)) {
        return false;
      }
      return GetLastError() == ERROR_SUCCESS;
    }

    // Last-resort recovery: a botched upgrade can leave a config/state file owned by
    // a foreign account with a DACL the service cannot rewrite. The streaming host
    // runs as LocalSystem, so granting it ownership lets the inheritance reset retry
    // succeed. Best-effort and scoped to our own config paths. The required privileges
    // are enabled only for the duration of the ownership change, not process-wide.
    bool take_ownership_as_system(const fs::path &path) {
      const bool restore_enabled = set_token_privilege(L"SeRestorePrivilege", true);
      const bool take_enabled = set_token_privilege(L"SeTakeOwnershipPrivilege", true);
      auto disable_privileges = util::fail_guard([&]() {
        if (restore_enabled) {
          set_token_privilege(L"SeRestorePrivilege", false);
        }
        if (take_enabled) {
          set_token_privilege(L"SeTakeOwnershipPrivilege", false);
        }
      });
      if (!restore_enabled && !take_enabled) {
        return false;
      }

      alignas(DWORD) BYTE sid_buffer[SECURITY_MAX_SID_SIZE];
      DWORD sid_size = sizeof(sid_buffer);
      if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, sid_buffer, &sid_size)) {
        return false;
      }

      const auto wide_path = path.wstring();
      const DWORD status = SetNamedSecurityInfoW(
        const_cast<LPWSTR>(wide_path.c_str()),
        SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION,
        sid_buffer,
        nullptr,
        nullptr,
        nullptr
      );
      if (status != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "statefile: failed to take ownership of "sv << path.string()
                           << " (error="sv << status << ')';
        return false;
      }
      BOOST_LOG(info) << "statefile: took ownership of "sv << path.string() << " to repair permissions"sv;
      return true;
    }
  }  // namespace

  bool load_tree(const fs::path &path, pt::ptree &out) {
    out = {};
    if (path.empty()) {
      BOOST_LOG(error) << "statefile: the state path is empty";
      return false;
    }

    std::error_code ec;
    if (!fs::exists(path, ec)) {
      if (ec) {
        BOOST_LOG(error) << "statefile: unable to inspect "sv << path.string() << ": "sv << ec.message();
        return false;
      }
      return true;
    }

    if (!fs::is_regular_file(path, ec) || ec) {
      if (ec) {
        BOOST_LOG(error) << "statefile: unable to inspect "sv << path.string() << ": "sv << ec.message();
      } else {
        BOOST_LOG(error) << "statefile: "sv << path.string() << " isn't a file"sv;
      }
      return false;
    }

    // Read the raw bytes ourselves so we can tell an I/O/permission failure
    // (which must NOT clobber the on-disk state) apart from genuinely malformed
    // content (which is safe to discard and recreate). boost::read_json folds
    // both cases into a single json_parser_error, so it cannot disambiguate them.
    // The read is done by size and validated against gcount so that a truncated
    // or failed read is refused, never mistaken for corrupt.
    std::string content;
    {
      std::ifstream in(path, std::ios::binary);
      if (!in.is_open()) {
        BOOST_LOG(error) << "statefile: could not open "sv << path.string() << " for reading"sv;
        return false;
      }
      in.seekg(0, std::ios::end);
      const std::streamoff size = in.tellg();
      if (size < 0) {
        BOOST_LOG(error) << "statefile: could not determine the size of "sv << path.string();
        return false;
      }
      if (size > 0) {
        in.seekg(0, std::ios::beg);
        content.resize(static_cast<size_t>(size));
        in.read(content.data(), size);
        if (in.bad() || in.gcount() != size) {
          BOOST_LOG(error) << "statefile: read error or short read on "sv << path.string();
          return false;
        }
      }
    }

    // Strip a leading UTF-8 BOM so a BOM-prefixed but otherwise valid file is
    // parsed (and preserved) rather than discarded as corrupt.
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF) {
      content.erase(0, 3);
    }

    // A blank/whitespace-only file is a benign partial-write artifact; treat it
    // like a missing file so the caller recreates valid content.
    if (content.find_first_not_of(" \t\r\n\f\v"sv) == std::string::npos) {
      return true;
    }

    try {
      pt::ptree parsed;
      std::istringstream is(content);
      pt::read_json(is, parsed);
      out = std::move(parsed);
      return true;
    } catch (const std::exception &e) {
      BOOST_LOG(error) << "statefile: "sv << path.string()
                       << " contains malformed JSON ("sv << e.what()
                       << "); quarantining it and recreating from current state"sv;
      quarantine_corrupt_state(path);
      return true;
    }
  }

  bool save_tree(const fs::path &path, const pt::ptree &tree) {
    try {
      std::ostringstream out;
      pt::write_json(out, tree);
      const std::string contents = out.str();

      pt::ptree parsed;
      std::istringstream in(contents);
      pt::read_json(in, parsed);
      if (file_handler::write_file(path.string().c_str(), contents) != 0) {
        throw std::runtime_error("the file could not be replaced");
      }
      pt::read_json(path.string(), parsed);
      return true;
    } catch (const std::exception &e) {
      BOOST_LOG(error) << "statefile: failed to write "sv << path.string() << ": "sv << e.what();
      return false;
    }
  }

  const std::string &caracal_state_path() {
    if (!config::nvhttp.caracal_file_state.empty()) {
      // This file was called vibeshine_state.json until the rename. It holds virtual
      // display ownership, so an install that upgrades into the new name and finds
      // nothing there has forgotten which displays are its own. Move the old file
      // across once, and only when the new name does not already exist. A failure is
      // not fatal: it means starting from an empty state.
      static std::once_flag migrate_once;
      std::call_once(migrate_once, [] {
        const fs::path new_path(config::nvhttp.caracal_file_state);
        if (new_path.empty() || new_path.filename() != "caracal_state.json") {
          return;
        }
        std::error_code ec;
        if (fs::exists(new_path, ec)) {
          return;
        }
        const fs::path old_path = new_path.parent_path() / "vibeshine_state.json";
        if (!fs::exists(old_path, ec)) {
          return;
        }
        fs::rename(old_path, new_path, ec);
        if (ec) {
          BOOST_LOG(warning) << "statefile: could not move " << old_path.string()
                             << " to its new name (" << ec.message() << "); starting from empty state";
          return;
        }
        BOOST_LOG(info) << "statefile: migrated " << old_path.string() << " to " << new_path.string();
      });
      return config::nvhttp.caracal_file_state;
    }
    return config::nvhttp.file_state;
  }

  bool secure_private_directory(const std::string &path) {
    if (path.empty()) {
      return false;
    }
    fs::path dir(path);
    std::error_code ec;
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
      return false;
    }
    const auto wide_path = dir.wstring();
    const DWORD attributes = GetFileAttributesW(wide_path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
      return false;
    }

    clear_readonly_attribute(dir);

    // Build an explicit, NON-inherited DACL granting full control to LocalSystem and
    // the local Administrators group only. Applied with PROTECTED_DACL so no
    // %ProgramFiles% "Users:(RX)" ACE can cascade in and expose the TLS private key.
    alignas(DWORD) BYTE system_sid[SECURITY_MAX_SID_SIZE];
    alignas(DWORD) BYTE admins_sid[SECURITY_MAX_SID_SIZE];
    DWORD system_size = sizeof(system_sid);
    DWORD admins_size = sizeof(admins_sid);
    if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, system_sid, &system_size) ||
        !CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admins_sid, &admins_size)) {
      return false;
    }

    // Always include the current process user so the running host never loses access
    // to its own credentials (e.g. Caracal.exe run directly as a non-admin user). When
    // running as the LocalSystem service this is the SYSTEM SID (already granted), so no
    // additional non-admin principal is added.
    alignas(TOKEN_USER) BYTE token_user_buf[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER) + 16];
    PSID user_sid = nullptr;
    HANDLE process_token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &process_token)) {
      return false;
    }
    DWORD token_len = 0;
    const bool token_user_ok = GetTokenInformation(
      process_token,
      TokenUser,
      token_user_buf,
      sizeof(token_user_buf),
      &token_len
    );
    CloseHandle(process_token);
    if (!token_user_ok) {
      return false;
    }
    PSID candidate = reinterpret_cast<TOKEN_USER *>(token_user_buf)->User.Sid;
    if (!candidate || !IsValidSid(candidate)) {
      return false;
    }
    if (!EqualSid(candidate, system_sid)) {
      user_sid = candidate;
    }

    EXPLICIT_ACCESS_W entries[3] {};
    ULONG entry_count = 0;
    const auto add_full_control = [&](PSID sid, TRUSTEE_TYPE trustee_type) {
      entries[entry_count].grfAccessPermissions = FILE_ALL_ACCESS;
      entries[entry_count].grfAccessMode = SET_ACCESS;
      entries[entry_count].grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
      entries[entry_count].Trustee.TrusteeForm = TRUSTEE_IS_SID;
      entries[entry_count].Trustee.TrusteeType = trustee_type;
      entries[entry_count].Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);
      ++entry_count;
    };
    add_full_control(system_sid, TRUSTEE_IS_USER);
    add_full_control(admins_sid, TRUSTEE_IS_GROUP);
    if (user_sid) {
      add_full_control(user_sid, TRUSTEE_IS_UNKNOWN);
    }

    PACL new_dacl = nullptr;
    if (SetEntriesInAclW(entry_count, entries, nullptr, &new_dacl) != ERROR_SUCCESS || !new_dacl) {
      return false;
    }
    auto free_dacl = util::fail_guard([&new_dacl]() {
      if (new_dacl) {
        LocalFree(new_dacl);
      }
    });

    const DWORD info = DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION;
    DWORD status = SetNamedSecurityInfoW(
      const_cast<LPWSTR>(wide_path.c_str()),
      SE_FILE_OBJECT,
      info,
      nullptr,
      nullptr,
      new_dacl,
      nullptr
    );
    if (status != ERROR_SUCCESS && take_ownership_as_system(dir)) {
      status = SetNamedSecurityInfoW(
        const_cast<LPWSTR>(wide_path.c_str()),
        SE_FILE_OBJECT,
        info,
        nullptr,
        nullptr,
        new_dacl,
        nullptr
      );
    }
    if (status != ERROR_SUCCESS) {
      BOOST_LOG(warning) << "statefile: failed to harden private directory "sv << dir.string()
                         << " (error="sv << status << ')';
      return false;
    }

    PSECURITY_DESCRIPTOR security_descriptor = nullptr;
    PACL actual_dacl = nullptr;
    const DWORD verify_status = GetNamedSecurityInfoW(
      const_cast<LPWSTR>(wide_path.c_str()),
      SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION,
      nullptr,
      nullptr,
      &actual_dacl,
      nullptr,
      &security_descriptor
    );
    auto free_security_descriptor = util::fail_guard([&security_descriptor]() {
      if (security_descriptor) {
        LocalFree(security_descriptor);
      }
    });
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    ACL_SIZE_INFORMATION acl_info {};
    bool verified = verify_status == ERROR_SUCCESS &&
                    security_descriptor && actual_dacl &&
                    GetSecurityDescriptorControl(security_descriptor, &control, &revision) &&
                    (control & SE_DACL_PROTECTED) != 0 &&
                    GetAclInformation(actual_dacl, &acl_info, sizeof(acl_info), AclSizeInformation) &&
                    acl_info.AceCount == entry_count;
    if (verified) {
      PSID expected_sids[3] {system_sid, admins_sid, user_sid};
      bool matched_sids[3] {};
      constexpr BYTE expected_ace_flags = CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE;
      for (DWORD ace_index = 0; ace_index < acl_info.AceCount && verified; ++ace_index) {
        void *raw_ace = nullptr;
        if (!GetAce(actual_dacl, ace_index, &raw_ace) || !raw_ace) {
          verified = false;
          break;
        }
        const auto *allowed_ace = static_cast<const ACCESS_ALLOWED_ACE *>(raw_ace);
        if (allowed_ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE ||
            allowed_ace->Header.AceFlags != expected_ace_flags ||
            allowed_ace->Mask != FILE_ALL_ACCESS) {
          verified = false;
          break;
        }

        PSID ace_sid = const_cast<DWORD *>(&allowed_ace->SidStart);
        if (!IsValidSid(ace_sid)) {
          verified = false;
          break;
        }
        bool matched = false;
        for (ULONG expected_index = 0; expected_index < entry_count; ++expected_index) {
          if (!matched_sids[expected_index] && expected_sids[expected_index] &&
              EqualSid(ace_sid, expected_sids[expected_index])) {
            matched_sids[expected_index] = true;
            matched = true;
            break;
          }
        }
        verified = matched;
      }
      for (ULONG expected_index = 0; expected_index < entry_count && verified; ++expected_index) {
        verified = matched_sids[expected_index];
      }
    }
    if (!verified) {
      BOOST_LOG(warning) << "statefile: private directory ACL verification failed for "sv << dir.string()
                         << " (error="sv << verify_status << ')';
      return false;
    }

    BOOST_LOG(debug) << "statefile: hardened private directory "sv << dir.string();
    return true;
  }

  namespace {
    /**
     * @brief Read one entry of Caracal's state file.
     *
     * @param key Entry under the file's root.
     * @return The entry, or nothing when the file or the entry is missing.
     */
    std::optional<pt::ptree> read_state(const char *key) {
      const auto &path_str = caracal_state_path();
      if (path_str.empty()) {
        return std::nullopt;
      }

      std::lock_guard<std::mutex> guard(state_mutex);
      pt::ptree root;
      if (!load_tree(fs::path(path_str), root)) {
        return std::nullopt;
      }
      if (const auto entry = root.get_child_optional(std::string {"root."} + key)) {
        return *entry;
      }
      return std::nullopt;
    }

    /**
     * @brief Change Caracal's state file.
     *
     * @param edit Changes the file's root. Returns false to leave the file as it is.
     * @return True when the change was written.
     */
    template<class Edit>
    bool update_state(Edit &&edit) {
      const auto &path_str = caracal_state_path();
      if (path_str.empty()) {
        return false;
      }

      std::lock_guard<std::mutex> guard(state_mutex);
      const fs::path path(path_str);
      pt::ptree root;
      return load_tree(path, root) && edit(ensure_root(root)) && save_tree(path, root);
    }

    std::vector<std::string> device_ids(const pt::ptree &entry) {
      std::vector<std::string> ids;
      for (const auto &item : entry) {
        if (auto id = item.second.get_value<std::string>(""); !id.empty()) {
          ids.push_back(std::move(id));
        }
      }
      return ids;
    }

    void erase_state(const char *key) {
      (void) update_state([&](pt::ptree &state) {
        state.erase(key);
        return true;
      });
    }
  }  // namespace

  void remember_virtual_display_device(const std::string &device_id) {
    if (device_id.empty()) {
      return;
    }
    std::vector<std::string> devices;
    const bool updated = update_state([&](pt::ptree &state) {
      if (const auto entry = state.get_child_optional("virtual_display_devices")) {
        devices = device_ids(*entry);
      }

      const auto ascii_lower = [](char ch) {
        return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
      };
      const auto equals_ci = [&](const std::string &lhs, const std::string &rhs) {
        return lhs.size() == rhs.size() &&
               std::equal(lhs.begin(), lhs.end(), rhs.begin(), [&](char a, char b) {
                 return ascii_lower(a) == ascii_lower(b);
               });
      };
      for (const auto &existing : devices) {
        if (equals_ci(existing, device_id)) {
          return false;  // already remembered; avoid rewriting the state file
        }
      }

      devices.push_back(device_id);
      constexpr size_t kMaxRememberedVirtualDisplays = 16;
      if (devices.size() > kMaxRememberedVirtualDisplays) {
        devices.erase(devices.begin(), devices.end() - kMaxRememberedVirtualDisplays);
      }

      pt::ptree devices_pt;
      for (const auto &id : devices) {
        pt::ptree item;
        item.put_value(id);
        devices_pt.push_back({"", item});
      }
      state.put_child("virtual_display_devices", devices_pt);
      return true;
    });
    if (updated) {
      BOOST_LOG(info) << "statefile: remembered virtual display device " << device_id
                      << " (" << devices.size() << " total) in Caracal state";
    }
  }

  bool save_sdr_white_undo(const sdr_white_undo_t &undo) {
    if (undo.monitor_device_path.empty()) {
      return false;
    }
    return update_state([&](pt::ptree &state) {
      state.put("sdr_white_undo.monitor_device_path", undo.monitor_device_path);
      state.put("sdr_white_undo.previous_nits", undo.previous_nits);
      state.put("sdr_white_undo.applied_nits", undo.applied_nits);
      return true;
    });
  }

  std::optional<sdr_white_undo_t> load_sdr_white_undo() {
    const auto undo_opt = read_state("sdr_white_undo");
    if (!undo_opt) {
      return std::nullopt;
    }

    try {
      sdr_white_undo_t undo;
      undo.monitor_device_path = undo_opt->get<std::string>("monitor_device_path", "");
      undo.previous_nits = undo_opt->get<std::uint32_t>("previous_nits", 0);
      undo.applied_nits = undo_opt->get<std::uint32_t>("applied_nits", 0);
      if (undo.monitor_device_path.empty() || undo.previous_nits == 0) {
        return std::nullopt;
      }
      return undo;
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "Failed to read the SDR white level undo record: "sv << e.what();
      return std::nullopt;
    }
  }

  void clear_sdr_white_undo() {
    erase_state("sdr_white_undo");
  }

  std::optional<color_profile_undo_t> load_color_profile_undo() {
    const auto undo_opt = read_state("color_profile_undo");
    if (!undo_opt) {
      return std::nullopt;
    }

    try {
      color_profile_undo_t undo;
      undo.monitor_device_path = undo_opt->get<std::string>("monitor_device_path", "");
      undo.slot = undo_opt->get<std::string>("slot", "");
      undo.scope = undo_opt->get<std::string>("scope", "system");
      undo.previous_profile = undo_opt->get<std::string>("previous_profile", "");
      undo.applied_profile = undo_opt->get<std::string>("applied_profile", "");
      // previous_profile may be empty (no default existed); the record is only
      // meaningless without a display, a slot, a list, or the profile we installed.
      if (undo.monitor_device_path.empty() || undo.applied_profile.empty() ||
          (undo.slot != "standard" && undo.slot != "extended") ||
          (undo.scope != "system" && undo.scope != "user")) {
        return std::nullopt;
      }
      return undo;
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "Failed to read the color profile undo record: "sv << e.what();
      return std::nullopt;
    }
  }

  void clear_color_profile_undo() {
    erase_state("color_profile_undo");
  }

  bool save_recording_default_undo(const recording_default_undo_t &undo) {
    if (undo.applied.empty()) {
      return false;
    }
    return update_state([&](pt::ptree &state) {
      state.put("recording_default_undo.previous_console", undo.previous_console);
      state.put("recording_default_undo.previous_multimedia", undo.previous_multimedia);
      state.put("recording_default_undo.previous_communications", undo.previous_communications);
      state.put("recording_default_undo.applied", undo.applied);
      return true;
    });
  }

  std::optional<recording_default_undo_t> load_recording_default_undo() {
    const auto &path_str = caracal_state_path();
    if (path_str.empty()) {
      return std::nullopt;
    }

    std::lock_guard<std::mutex> guard(state_mutex);
    pt::ptree root;
    if (!load_tree(fs::path(path_str), root)) {
      return std::nullopt;
    }

    const auto undo_opt = root.get_child_optional("root.recording_default_undo");
    if (!undo_opt) {
      return recording_default_undo_t {};
    }

    try {
      recording_default_undo_t undo;
      undo.previous_console = undo_opt->get<std::string>("previous_console", "");
      undo.previous_multimedia = undo_opt->get<std::string>("previous_multimedia", "");
      undo.previous_communications = undo_opt->get<std::string>("previous_communications", "");
      undo.applied = undo_opt->get<std::string>("applied", "");
      return undo;
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "Failed to read the default recording device undo record: "sv << e.what();
      return std::nullopt;
    }
  }

  void clear_recording_default_undo() {
    erase_state("recording_default_undo");
  }

  bool save_hidden_speakers(const std::string &endpoint_id) {
    if (endpoint_id.empty()) {
      return false;
    }
    return update_state([&](pt::ptree &state) {
      state.put("hidden_speakers", endpoint_id);
      return true;
    });
  }

  std::string load_hidden_speakers() {
    const auto endpoint_id = read_state("hidden_speakers");
    return endpoint_id ? endpoint_id->get_value<std::string>("") : std::string {};
  }

  void clear_hidden_speakers() {
    erase_state("hidden_speakers");
  }

  std::vector<std::string> load_virtual_display_devices() {
    const auto entry = read_state("virtual_display_devices");
    return entry ? device_ids(*entry) : std::vector<std::string> {};
  }

}  // namespace statefile
