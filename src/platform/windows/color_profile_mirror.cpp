/**
 * @file src/platform/windows/color_profile_mirror.cpp
 * @brief Session-scoped mirror of the client display's color identity.
 */
#include "color_profile_mirror.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>

#include <windows.h>
#include <icm.h>

#include <openssl/evp.h>

#include "src/config.h"
#include "src/crypto.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/state_storage.h"
#include "src/utility.h"

#include "misc.h"
#include "utf_utils.h"
#include "virtual_display.h"

namespace platf::color_mirror {

  using namespace std::literals;

  namespace {

    // ---------------------------------------------------------------- session

    struct session_state_t {
      bool active = false;
      std::string client_cert;
      /// Bumped by every start_session. An apply thread carries the value it was
      /// launched under, so one that outlives its session, or a later session of
      /// the same client, finds the number moved and does nothing.
      std::uint64_t generation = 0;

      bool owning = false;
      std::wstring monitor_device_path;
      VDISPLAY::color_profile_slot_e slot = VDISPLAY::color_profile_slot_e::standard;
      bool system_wide = true;  ///< Which list the association went into; see effective_list_is_system_wide.
      std::wstring previous_profile;  ///< Empty when the slot had no default.
      std::wstring applied_profile;
    };

    std::mutex &state_mutex() {
      static std::mutex mutex;
      return mutex;
    }

    session_state_t &state() {
      static session_state_t s;
      return s;
    }

    const char *slot_name(const VDISPLAY::color_profile_slot_e slot) {
      return slot == VDISPLAY::color_profile_slot_e::extended ? "extended" : "standard";
    }

    std::optional<VDISPLAY::color_profile_slot_e> slot_from_name(const std::string &name) {
      if (name == "standard") {
        return VDISPLAY::color_profile_slot_e::standard;
      }
      if (name == "extended") {
        return VDISPLAY::color_profile_slot_e::extended;
      }
      return std::nullopt;
    }

    const char *list_name(const bool system_wide) {
      return system_wide ? "system" : "user";
    }

    std::optional<bool> list_from_name(const std::string &name) {
      if (name == "system") {
        return true;
      }
      if (name == "user") {
        return false;
      }
      return std::nullopt;
    }

    enum class as_user_e {
      ran,
      nobody_signed_in,
      impersonation_failed,
    };

    /**
     * Run `work` as the signed-in console user. A host started from that
     * user's console already is the user; a SYSTEM host impersonates them,
     * which reaches their registry hive because main() turns off the process's
     * HKEY_CURRENT_USER cache. No user token means nobody is signed in.
     */
    as_user_e run_as_console_user(const std::function<void()> &work) {
      if (!platf::is_running_as_system()) {
        work();
        return as_user_e::ran;
      }
      HANDLE token = platf::retrieve_users_token(false);
      if (!token) {
        return as_user_e::nobody_signed_in;
      }
      const auto ec = platf::impersonate_current_user(token, work);
      CloseHandle(token);
      return ec ? as_user_e::impersonation_failed : as_user_e::ran;
    }

    /**
     * Run `work` as the account whose registry holds the list: the host itself
     * for the system-wide list, the signed-in user for their own. False when
     * it's the user's list and there's no user to act as, which is not the
     * same as a list that was read and found empty.
     */
    bool with_list(const bool system_wide, const std::function<void()> &work) {
      if (system_wide) {
        work();
        return true;
      }
      return run_as_console_user(work) == as_user_e::ran;
    }

    /**
     * Which list Windows composes the streamed display from: the signed-in
     * user's own when they have "Use my settings for this device" on for it,
     * the system-wide one otherwise. With nobody signed in, the desktop is the
     * sign-in screen's, which reads the system-wide list. Empty when Windows
     * didn't answer, and then nothing it reads can be promised.
     */
    std::optional<bool> effective_list_is_system_wide(const std::wstring &path) {
      std::optional<bool> system_wide;
      switch (run_as_console_user([&]() {
        system_wide = VDISPLAY::display_reads_system_wide_profiles(path);
      })) {
        case as_user_e::ran:
          return system_wide;
        case as_user_e::nobody_signed_in:
          return true;
        case as_user_e::impersonation_failed:
          return std::nullopt;
      }
      return std::nullopt;
    }

    void uninstall_profile(const std::wstring &name);
    void restore_owned_locked(session_state_t &s);

    /// The part of a monitor's device path that survives re-enumeration.
    ///
    /// A path reads
    /// `\\?\DISPLAY#SDD500B#1&28a6823a&43&UID260#{e6f07b5f-...}`, and Windows
    /// rebuilds that third chunk whenever the display re-enumerates: a dock, a
    /// driver reload, a GPU reset. The same panel on the same port came back
    /// as `1&28a6823a&58&UID260` here, which made a whole-path comparison read
    /// one monitor as two and stranded the undo record pointing at a path that
    /// no longer resolves. The hardware id and the output UID are what say
    /// "this panel on this output"; the number between them is a counter.
    std::wstring stable_display_key(const std::wstring &path) {
      const auto first = path.find(L'#');
      if (first == std::wstring::npos) {
        return path;
      }
      const auto second = path.find(L'#', first + 1);
      if (second == std::wstring::npos) {
        return path;
      }
      const auto third = path.find(L'#', second + 1);

      std::wstring key = path.substr(first + 1, second - first - 1);
      const auto instance = path.substr(
        second + 1,
        third == std::wstring::npos ? std::wstring::npos : third - second - 1
      );
      for (size_t start = 0; start <= instance.size();) {
        const auto amp = instance.find(L'&', start);
        const auto token = instance.substr(
          start,
          amp == std::wstring::npos ? instance.size() - start : amp - start
        );
        if (token.rfind(L"UID", 0) == 0) {
          key.append(L"#").append(token);
          break;
        }
        if (amp == std::wstring::npos) {
          break;
        }
        start = amp + 1;
      }
      return key;
    }

    /// Same resolution route as sdr_white_level.cpp, for the same reason: the
    /// virtual display is not addressable the instant it exists, and the
    /// resolver is the piece that waits for it.
    std::optional<std::wstring> streamed_monitor_path() {
      const auto output = config::runtime_output_name_override().value_or(config::video.output_name);
      const bool is_virtual =
        config::video.virtual_display_mode != config::video_t::virtual_display_mode_e::disabled;

      std::optional<std::wstring> display_name;
      if (!output.empty()) {
        display_name = utf_utils::from_utf8(output);
      }
      return VDISPLAY::resolveStreamedMonitorDevicePath(display_name, std::nullopt, is_virtual);
    }

    // ------------------------------------------------------ install/uninstall

    struct install_api_t {
      BOOL(WINAPI *install)(PCWSTR, PCWSTR) = nullptr;
      BOOL(WINAPI *uninstall)(PCWSTR, PCWSTR, BOOL) = nullptr;

      bool available() const {
        return install && uninstall;
      }
    };

    const install_api_t &install_api() {
      static const install_api_t api = []() {
        install_api_t result;
        const HMODULE module = LoadLibraryExW(L"Mscms.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) {
          return result;
        }
        result.install = reinterpret_cast<decltype(result.install)>(GetProcAddress(module, "InstallColorProfileW"));
        result.uninstall = reinterpret_cast<decltype(result.uninstall)>(GetProcAddress(module, "UninstallColorProfileW"));
        return result;
      }();
      return api;
    }

    // ------------------------------------------------------------- ICC bytes
    //
    // Big-endian byte building. ICC files are big-endian throughout; every
    // helper below appends to a byte vector.

    void put_u32(std::vector<std::uint8_t> &out, const std::uint32_t v) {
      out.push_back(static_cast<std::uint8_t>(v >> 24));
      out.push_back(static_cast<std::uint8_t>(v >> 16));
      out.push_back(static_cast<std::uint8_t>(v >> 8));
      out.push_back(static_cast<std::uint8_t>(v));
    }

    void put_u16(std::vector<std::uint8_t> &out, const std::uint16_t v) {
      out.push_back(static_cast<std::uint8_t>(v >> 8));
      out.push_back(static_cast<std::uint8_t>(v));
    }

    void put_sig(std::vector<std::uint8_t> &out, const char (&sig)[5]) {
      out.insert(out.end(), sig, sig + 4);
    }

    /// s15Fixed16Number: signed 16.16 fixed point, the ICC and MHC2 number type.
    std::int32_t s15f16(const double v) {
      const double scaled = v * 65536.0;
      const double clamped = std::clamp(scaled, -2147483648.0, 2147483647.0);
      return static_cast<std::int32_t>(std::lround(clamped));
    }

    void put_s15f16(std::vector<std::uint8_t> &out, const double v) {
      put_u32(out, static_cast<std::uint32_t>(s15f16(v)));
    }

    std::uint32_t read_u32(const std::vector<std::uint8_t> &data, const std::size_t offset) {
      return (static_cast<std::uint32_t>(data[offset]) << 24) |
             (static_cast<std::uint32_t>(data[offset + 1]) << 16) |
             (static_cast<std::uint32_t>(data[offset + 2]) << 8) |
             static_cast<std::uint32_t>(data[offset + 3]);
    }

    /// Tag blobs extracted from the client's profile, keyed by signature.
    using tag_map_t = std::map<std::string, std::vector<std::uint8_t>>;

    /**
     * Parse an ICC profile's tag table. Hostile input: the bytes came off the
     * network, so every offset and size is bounds-checked and the caller gets
     * an empty result rather than an exception for anything malformed.
     */
    std::optional<tag_map_t> parse_icc_tags(const std::vector<std::uint8_t> &icc) {
      constexpr std::size_t kHeader = 128;
      if (icc.size() < kHeader + 4) {
        return std::nullopt;
      }
      const auto declared_size = read_u32(icc, 0);
      if (declared_size != icc.size()) {
        return std::nullopt;
      }
      if (std::memcmp(icc.data() + 36, "acsp", 4) != 0) {
        return std::nullopt;
      }
      const auto tag_count = read_u32(icc, kHeader);
      if (tag_count == 0 || tag_count > 1024) {
        return std::nullopt;
      }
      const std::size_t table_end = kHeader + 4 + static_cast<std::size_t>(tag_count) * 12;
      if (icc.size() < table_end) {
        return std::nullopt;
      }

      // Only the tags a matrix-shaper profile is rebuilt from are copied out.
      // Every table entry is range-checked, but a hostile profile can point all
      // 1024 of them at the same span of the file: copying each is 1024 times
      // the upload (4 GiB for the 4 MiB the route accepts), and an allocation
      // failure on this detached thread ends the host process.
      static constexpr std::string_view kWanted[] = {"wtpt", "rXYZ", "gXYZ", "bXYZ", "rTRC", "gTRC", "bTRC", "chad"};

      tag_map_t tags;
      for (std::uint32_t i = 0; i < tag_count; ++i) {
        const std::size_t entry = kHeader + 4 + static_cast<std::size_t>(i) * 12;
        const std::string sig(reinterpret_cast<const char *>(icc.data() + entry), 4);
        const auto offset = read_u32(icc, entry + 4);
        const auto size = read_u32(icc, entry + 8);
        if (offset < table_end || size < 8 || offset + static_cast<std::uint64_t>(size) > icc.size()) {
          return std::nullopt;
        }
        if (std::find(std::begin(kWanted), std::end(kWanted), std::string_view {sig}) == std::end(kWanted) || tags.contains(sig)) {
          continue;
        }
        tags.emplace(sig, std::vector<std::uint8_t>(icc.begin() + offset, icc.begin() + offset + size));
      }
      return tags;
    }

    bool is_tag_type(const std::vector<std::uint8_t> &tag, const char (&type)[5]) {
      return tag.size() >= 8 && std::memcmp(tag.data(), type, 4) == 0;
    }

    /**
     * Whether a tag is as long as its own header says. parse_icc_tags only proves
     * a tag lies inside the file, so a hostile profile can still carry an 'XYZ '
     * tag of eight bytes or a 'curv' whose entry count runs past its end. Those
     * would be installed and associated as the display's profile, so they are
     * refused here and the caller falls back to the parametric summary.
     */
    bool tag_payload_is_complete(const std::vector<std::uint8_t> &tag) {
      if (is_tag_type(tag, "XYZ ")) {
        return tag.size() >= 20;  // signature, reserved, one XYZNumber (three s15Fixed16)
      }
      if (is_tag_type(tag, "curv")) {
        // signature, reserved, u32 entry count, then that many u16 entries
        return tag.size() >= 12 && tag.size() - 12 >= static_cast<std::uint64_t>(read_u32(tag, 8)) * 2;
      }
      if (is_tag_type(tag, "para")) {
        // signature, reserved, u16 function type, u16 reserved, then the function's s15Fixed16 parameters
        constexpr std::size_t kParameterCount[] = {1, 3, 4, 5, 7};
        if (tag.size() < 12) {
          return false;
        }
        const std::size_t function = (static_cast<std::size_t>(tag[8]) << 8) | tag[9];
        return function < std::size(kParameterCount) && tag.size() - 12 >= kParameterCount[function] * 4;
      }
      if (is_tag_type(tag, "sf32")) {
        return tag.size() >= 8 + 9 * 4;  // the chad matrix: nine s15Fixed16 numbers
      }
      return false;
    }

    // ------------------------------------------------------------ tag builders

    std::vector<std::uint8_t> mluc_tag(const std::string &text) {
      std::vector<std::uint8_t> out;
      put_sig(out, "mluc");
      put_u32(out, 0);
      put_u32(out, 1);  // one record
      put_u32(out, 12);  // record size
      out.push_back('e');
      out.push_back('n');
      out.push_back('U');
      out.push_back('S');
      // UTF-16BE, ASCII subset: anything outside it becomes '?'. The string
      // is a display name, not data.
      const std::uint32_t byte_len = static_cast<std::uint32_t>(text.size() * 2);
      put_u32(out, byte_len);
      put_u32(out, 28);  // offset of the string from the tag start
      for (const char c : text) {
        out.push_back(0);
        out.push_back(static_cast<std::uint8_t>((c >= 0x20 && c < 0x7F) ? c : '?'));
      }
      return out;
    }

    std::vector<std::uint8_t> xyz_tag(const double x, const double y, const double z) {
      std::vector<std::uint8_t> out;
      put_sig(out, "XYZ ");
      put_u32(out, 0);
      put_s15f16(out, x);
      put_s15f16(out, y);
      put_s15f16(out, z);
      return out;
    }

    std::vector<std::uint8_t> sf32_tag(const double (&m)[9]) {
      std::vector<std::uint8_t> out;
      put_sig(out, "sf32");
      put_u32(out, 0);
      for (const double v : m) {
        put_s15f16(out, v);
      }
      return out;
    }

    /// parametricCurveType. Type 3 is the sRGB/BT.709 shape
    /// Y = (aX+b)^g for X >= d, Y = cX below; type 0 is a bare power.
    std::vector<std::uint8_t> para_tag(const std::uint16_t function, const std::vector<double> &params) {
      std::vector<std::uint8_t> out;
      put_sig(out, "para");
      put_u32(out, 0);
      put_u16(out, function);
      put_u16(out, 0);
      for (const double p : params) {
        put_s15f16(out, p);
      }
      return out;
    }

    std::vector<std::uint8_t> transfer_tag(const std::string &transfer, const double gamma) {
      if (transfer == "gamma") {
        const double g = std::clamp(gamma, 0.5, 5.0);
        return para_tag(0, {g});
      }
      if (transfer == "bt709") {
        // The BT.709 OETF inverse as an ICC type 3 curve.
        return para_tag(3, {1.0 / 0.45, 1.0 / 1.099, 0.099 / 1.099, 1.0 / 4.5, 0.081});
      }
      // Piecewise sRGB, byte-identical in shape to Apple's own Display P3
      // profile (para type 3: 2.4, 1/1.055, 0.055/1.055, 1/12.92, 0.04045).
      return para_tag(3, {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045});
    }

    /**
     * The MHC2 tag, layout per Microsoft's display-calibration-mhc page:
     * 36-byte header with ST.2086 min/peak in s15Fixed16 nits. Zero LUT entries
     * and zero matrix/LUT offsets mean identity, which is the whole point: this
     * profile describes the client panel, it does not transform pixels (capture
     * would never see the transform anyway).
     */
    std::vector<std::uint8_t> mhc2_identity_tag(const double min_nits, const double peak_nits) {
      std::vector<std::uint8_t> out;
      put_sig(out, "MHC2");
      put_u32(out, 0);
      put_u32(out, 0);  // LUT entry count: identity
      put_s15f16(out, min_nits);
      put_s15f16(out, peak_nits);
      put_u32(out, 0);  // matrix offset: identity
      put_u32(out, 0);  // red LUT offset
      put_u32(out, 0);  // green LUT offset
      put_u32(out, 0);  // blue LUT offset
      return out;
    }

    // ------------------------------------------------- parametric colorimetry

    struct mat3_t {
      double m[3][3];
    };

    std::optional<mat3_t> invert(const mat3_t &a) {
      const double det =
        a.m[0][0] * (a.m[1][1] * a.m[2][2] - a.m[1][2] * a.m[2][1]) -
        a.m[0][1] * (a.m[1][0] * a.m[2][2] - a.m[1][2] * a.m[2][0]) +
        a.m[0][2] * (a.m[1][0] * a.m[2][1] - a.m[1][1] * a.m[2][0]);
      if (std::fabs(det) < 1e-12) {
        return std::nullopt;
      }
      const double inv_det = 1.0 / det;
      mat3_t r;
      r.m[0][0] = (a.m[1][1] * a.m[2][2] - a.m[1][2] * a.m[2][1]) * inv_det;
      r.m[0][1] = (a.m[0][2] * a.m[2][1] - a.m[0][1] * a.m[2][2]) * inv_det;
      r.m[0][2] = (a.m[0][1] * a.m[1][2] - a.m[0][2] * a.m[1][1]) * inv_det;
      r.m[1][0] = (a.m[1][2] * a.m[2][0] - a.m[1][0] * a.m[2][2]) * inv_det;
      r.m[1][1] = (a.m[0][0] * a.m[2][2] - a.m[0][2] * a.m[2][0]) * inv_det;
      r.m[1][2] = (a.m[0][2] * a.m[1][0] - a.m[0][0] * a.m[1][2]) * inv_det;
      r.m[2][0] = (a.m[1][0] * a.m[2][1] - a.m[1][1] * a.m[2][0]) * inv_det;
      r.m[2][1] = (a.m[0][1] * a.m[2][0] - a.m[0][0] * a.m[2][1]) * inv_det;
      r.m[2][2] = (a.m[0][0] * a.m[1][1] - a.m[0][1] * a.m[1][0]) * inv_det;
      return r;
    }

    void mat_vec(const mat3_t &a, const double v[3], double out[3]) {
      for (int i = 0; i < 3; ++i) {
        out[i] = a.m[i][0] * v[0] + a.m[i][1] * v[1] + a.m[i][2] * v[2];
      }
    }

    mat3_t mat_mul(const mat3_t &a, const mat3_t &b) {
      mat3_t r {};
      for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
          r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
        }
      }
      return r;
    }

    /// xy chromaticity to XYZ at Y = 1.
    bool xy_to_xyz(const double xy[2], double out[3]) {
      if (xy[1] <= 1e-6) {
        return false;
      }
      out[0] = xy[0] / xy[1];
      out[1] = 1.0;
      out[2] = (1.0 - xy[0] - xy[1]) / xy[1];
      return true;
    }

    /**
     * D50-adapted colorants and the chad matrix from primaries and white,
     * exactly the construction ICC v4 specifies for a matrix-shaper display
     * profile: colorant scale factors solved against the profile's white,
     * then a Bradford adaptation from that white to the D50 PCS illuminant
     * (ICC.1:2010 annex E; the Bradford matrix is the one lcms and MHC2Gen
     * use). No other color math exists in this module.
     */
    struct colorants_t {
      double r[3], g[3], b[3];
      double chad[9];
    };

    std::optional<colorants_t> derive_colorants(const parametric_t &p) {
      double xyz_r[3], xyz_g[3], xyz_b[3], xyz_w[3];
      if (!xy_to_xyz(p.red_xy, xyz_r) || !xy_to_xyz(p.green_xy, xyz_g) ||
          !xy_to_xyz(p.blue_xy, xyz_b) || !xy_to_xyz(p.white_xy, xyz_w)) {
        return std::nullopt;
      }

      const mat3_t primaries {{{xyz_r[0], xyz_g[0], xyz_b[0]},
                               {xyz_r[1], xyz_g[1], xyz_b[1]},
                               {xyz_r[2], xyz_g[2], xyz_b[2]}}};
      const auto inverse = invert(primaries);
      if (!inverse) {
        return std::nullopt;
      }
      double scale[3];
      mat_vec(*inverse, xyz_w, scale);
      if (scale[0] <= 0 || scale[1] <= 0 || scale[2] <= 0) {
        return std::nullopt;
      }

      // Bradford cone response matrix and the D50 PCS illuminant.
      const mat3_t bradford {{{0.8951, 0.2664, -0.1614},
                              {-0.7502, 1.7135, 0.0367},
                              {0.0389, -0.0685, 1.0296}}};
      const auto bradford_inv = invert(bradford);
      const double d50[3] = {0.96422, 1.0, 0.82521};
      double cone_src[3], cone_dst[3];
      mat_vec(bradford, xyz_w, cone_src);
      mat_vec(bradford, d50, cone_dst);
      if (cone_src[0] <= 0 || cone_src[1] <= 0 || cone_src[2] <= 0) {
        return std::nullopt;
      }
      mat3_t gain {};
      gain.m[0][0] = cone_dst[0] / cone_src[0];
      gain.m[1][1] = cone_dst[1] / cone_src[1];
      gain.m[2][2] = cone_dst[2] / cone_src[2];
      const mat3_t adapt = mat_mul(*bradford_inv, mat_mul(gain, bradford));

      colorants_t out {};
      const double *sources[3] = {xyz_r, xyz_g, xyz_b};
      double *targets[3] = {out.r, out.g, out.b};
      for (int i = 0; i < 3; ++i) {
        const double scaled[3] = {sources[i][0] * scale[i], sources[i][1] * scale[i], sources[i][2] * scale[i]};
        mat_vec(adapt, scaled, targets[i]);
      }
      for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
          out.chad[i * 3 + j] = adapt.m[i][j];
        }
      }
      return out;
    }

    // --------------------------------------------------------- profile writer

    struct named_tag_t {
      char sig[5];
      std::vector<std::uint8_t> data;
    };

    /**
     * Serialize a v4 display profile. Identical tag data is written once and
     * shared, which is how Apple's own profiles store their three TRCs and
     * what keeps the output in the same few-hundred-byte class as its source.
     * The profile ID is the spec's MD5 (computed with the ID, flags, and
     * rendering intent fields zeroed).
     */
    std::vector<std::uint8_t> serialize_profile(const std::vector<named_tag_t> &tags) {
      struct entry_t {
        const char *sig;
        std::uint32_t offset;
        std::uint32_t size;
      };

      std::vector<entry_t> table;
      std::vector<std::uint8_t> body;
      std::map<std::vector<std::uint8_t>, std::uint32_t> dedup;

      const std::uint32_t table_end = 128 + 4 + static_cast<std::uint32_t>(tags.size()) * 12;
      for (const auto &tag : tags) {
        const auto found = dedup.find(tag.data);
        if (found != dedup.end()) {
          table.push_back({tag.sig, found->second, static_cast<std::uint32_t>(tag.data.size())});
          continue;
        }
        while ((table_end + body.size()) % 4 != 0) {
          body.push_back(0);
        }
        const auto offset = table_end + static_cast<std::uint32_t>(body.size());
        body.insert(body.end(), tag.data.begin(), tag.data.end());
        dedup.emplace(tag.data, offset);
        table.push_back({tag.sig, offset, static_cast<std::uint32_t>(tag.data.size())});
      }

      const std::uint32_t total = table_end + static_cast<std::uint32_t>(body.size());

      std::vector<std::uint8_t> out;
      out.reserve(total);
      put_u32(out, total);
      put_sig(out, "CCLR");  // preferred CMM: ours, informational only
      put_u32(out, 0x04400000);  // version 4.4
      put_sig(out, "mntr");
      put_sig(out, "RGB ");
      put_sig(out, "XYZ ");
      SYSTEMTIME st {};
      GetSystemTime(&st);
      put_u16(out, st.wYear);
      put_u16(out, st.wMonth);
      put_u16(out, st.wDay);
      put_u16(out, st.wHour);
      put_u16(out, st.wMinute);
      put_u16(out, st.wSecond);
      put_sig(out, "acsp");
      put_sig(out, "MSFT");  // primary platform: the store this lands in
      put_u32(out, 0);  // flags
      put_u32(out, 0);  // device manufacturer
      put_u32(out, 0);  // device model
      put_u32(out, 0);  // attributes (8 bytes)
      put_u32(out, 0);
      put_u32(out, 0);  // rendering intent: perceptual
      put_s15f16(out, 0.9642);  // PCS illuminant: D50
      put_s15f16(out, 1.0);
      put_s15f16(out, 0.8249);
      put_sig(out, "CCLR");  // creator
      out.resize(128, 0);  // profile ID + reserved

      put_u32(out, static_cast<std::uint32_t>(tags.size()));
      for (const auto &entry : table) {
        out.insert(out.end(), entry.sig, entry.sig + 4);
        put_u32(out, entry.offset);
        put_u32(out, entry.size);
      }
      out.insert(out.end(), body.begin(), body.end());

      // Profile ID: MD5 over the file with flags (44..48), rendering intent
      // (64..68), and the ID field itself (84..100) zeroed, per ICC.1 6.
      std::vector<std::uint8_t> hashed = out;
      std::fill(hashed.begin() + 44, hashed.begin() + 48, 0);
      std::fill(hashed.begin() + 64, hashed.begin() + 68, 0);
      std::fill(hashed.begin() + 84, hashed.begin() + 100, 0);
      unsigned char digest[EVP_MAX_MD_SIZE];
      unsigned int digest_len = 0;
      if (EVP_Digest(hashed.data(), hashed.size(), digest, &digest_len, EVP_md5(), nullptr) == 1 && digest_len >= 16) {
        std::copy(digest, digest + 16, out.begin() + 84);
      }
      return out;
    }

    /// Luminance the lumi and MHC2 tags carry. One client number serves both
    /// MHC2 peak (MaxCLL-flavoured) and lumi (full-frame max): the client only
    /// measures one ceiling, and overstating full-frame max is harmless here
    /// because nothing tone-maps against this profile on the capture path.
    double effective_peak_nits(const parametric_t &p) {
      if (p.max_luminance_nits > 0) {
        return std::min(p.max_luminance_nits, 10000.0);
      }
      if (p.sdr_white_nits > 0) {
        return static_cast<double>(p.sdr_white_nits);
      }
      return 200.0;  // the client's normalised reference white; conservative
    }

    /**
     * Build the profile from the client's raw ICC: rXYZ/gXYZ/bXYZ/wtpt/chad
     * and all three TRC blobs are lifted verbatim, so the identity Windows
     * sees is bit-for-bit the identity macOS composites against. Only desc,
     * cprt, lumi, and MHC2 are ours.
     */
    std::optional<std::vector<std::uint8_t>> build_from_icc(
      const std::vector<std::uint8_t> &icc,
      const std::string &description,
      const double min_nits,
      const double peak_nits
    ) {
      const auto tags = parse_icc_tags(icc);
      if (!tags) {
        return std::nullopt;
      }

      const char *required[] = {"wtpt", "rXYZ", "gXYZ", "bXYZ", "rTRC", "gTRC", "bTRC"};
      for (const auto *sig : required) {
        const auto found = tags->find(sig);
        if (found == tags->end()) {
          return std::nullopt;
        }
        // XYZ colorants must be XYZ typed; curves may be 'curv' or 'para'.
        if (sig[1] == 'X' || sig[0] == 'w') {
          if (!is_tag_type(found->second, "XYZ ")) {
            return std::nullopt;
          }
        } else if (!is_tag_type(found->second, "curv") && !is_tag_type(found->second, "para")) {
          return std::nullopt;
        }
        if (!tag_payload_is_complete(found->second)) {
          return std::nullopt;
        }
      }

      std::vector<named_tag_t> out;
      out.push_back({"desc", mluc_tag(description)});
      out.push_back({"cprt", mluc_tag("Generated by Caracal Color from the client display profile")});
      out.push_back({"wtpt", tags->at("wtpt")});
      out.push_back({"rXYZ", tags->at("rXYZ")});
      out.push_back({"gXYZ", tags->at("gXYZ")});
      out.push_back({"bXYZ", tags->at("bXYZ")});
      const auto chad = tags->find("chad");
      if (chad != tags->end() && is_tag_type(chad->second, "sf32") && tag_payload_is_complete(chad->second)) {
        out.push_back({"chad", chad->second});
      }
      out.push_back({"rTRC", tags->at("rTRC")});
      out.push_back({"gTRC", tags->at("gTRC")});
      out.push_back({"bTRC", tags->at("bTRC")});
      out.push_back({"lumi", xyz_tag(0.0, peak_nits, 0.0)});
      out.push_back({"MHC2", mhc2_identity_tag(min_nits, peak_nits)});
      return serialize_profile(out);
    }

    /// Build the profile from the parametric summary (the cLUT fallback).
    std::optional<std::vector<std::uint8_t>> build_from_parametric(
      const parametric_t &p,
      const std::string &description,
      const double min_nits,
      const double peak_nits
    ) {
      const auto colorants = derive_colorants(p);
      if (!colorants) {
        return std::nullopt;
      }

      const auto trc = transfer_tag(p.transfer, p.gamma);
      std::vector<named_tag_t> out;
      out.push_back({"desc", mluc_tag(description)});
      out.push_back({"cprt", mluc_tag("Generated by Caracal Color from the client display profile")});
      out.push_back({"wtpt", xyz_tag(0.96422, 1.0, 0.82521)});
      out.push_back({"rXYZ", xyz_tag(colorants->r[0], colorants->r[1], colorants->r[2])});
      out.push_back({"gXYZ", xyz_tag(colorants->g[0], colorants->g[1], colorants->g[2])});
      out.push_back({"bXYZ", xyz_tag(colorants->b[0], colorants->b[1], colorants->b[2])});
      out.push_back({"chad", sf32_tag(colorants->chad)});
      out.push_back({"rTRC", trc});
      out.push_back({"gTRC", trc});
      out.push_back({"bTRC", trc});
      out.push_back({"lumi", xyz_tag(0.0, peak_nits, 0.0)});
      out.push_back({"MHC2", mhc2_identity_tag(min_nits, peak_nits)});
      return serialize_profile(out);
    }

    /// The per-client installed file name. Deterministic so a reconnect
    /// overwrites its own file instead of accumulating one per session.
    std::string profile_file_name(const std::string &client_cert) {
      const auto digest = crypto::hash(client_cert);
      const std::string hex = util::hex_vec(std::vector<std::uint8_t>(digest.begin(), digest.begin() + 6));
      return "caracal-color-" + hex + ".icm";
    }

    // ------------------------------------------------------------ apply core

    apply_reply_t apply_now(const apply_request_t &request, const std::string &client_cert, const std::uint64_t generation) {
      apply_reply_t reply;
      reply.mechanism = request.hdr_mode ? "pq" : "srgb";
      const auto slot = request.hdr_mode ? VDISPLAY::color_profile_slot_e::extended : VDISPLAY::color_profile_slot_e::standard;
      reply.slot = slot_name(slot);
      reply.host_display_mode = "unknown";

      // Resolved before the module mutex is taken. Waiting for a virtual display
      // to become addressable can run to ten seconds when it never does, and the
      // mutex is also what session_active() and owns_session() take on the HTTPS
      // event thread and what stop_session() takes at teardown. Holding it
      // across the wait stalled both for as long.
      const auto path = streamed_monitor_path();

      std::lock_guard<std::mutex> guard(state_mutex());
      auto &s = state();

      // The wait is long enough for the session to end, or for the same client
      // to start another. Applying then would leave a profile on a display
      // nobody is streaming, owned by a session that has already run its restore.
      if (!s.active || s.generation != generation) {
        BOOST_LOG(debug) << "Caracal Color: the session ended before the profile could be applied; nothing applied."sv;
        reply.error = "no_active_session";
        return reply;
      }

      if (!path || path->empty()) {
        BOOST_LOG(warning) << "Caracal Color: could not resolve the streamed display; nothing applied."sv;
        reply.error = "display_unresolved";
        return reply;
      }

      if (const auto mode = VDISPLAY::get_display_color_mode(*path)) {
        reply.host_display_mode = *mode;
      }

      // Written to a list Windows doesn't read, the profile reads back as
      // applied and changes nothing, so the list comes from Windows itself.
      const auto system_wide = effective_list_is_system_wide(*path);
      if (!system_wide) {
        BOOST_LOG(warning) << "Caracal Color: Windows didn't say which color profile list it reads for the streamed display; nothing applied."sv;
        reply.error = "scope_unknown";
        return reply;
      }

      // The mode-mismatch case: an SDR session while the streamed display is in
      // HDR mode, reachable only when streaming a physical display. The
      // standard slot is still the only one written; the reply carries the
      // mismatch so the client can log it. The SDR-white slider lever for this
      // case is not implemented, because it has not been measured on a PC where
      // the case is reachable.
      if (!request.hdr_mode && reply.host_display_mode == "HDR") {
        BOOST_LOG(warning) << "Caracal Color: SDR session but the streamed display is in HDR mode; "
                              "writing the standard slot only, which HDR mode does not consult."sv;
      }

      if (s.owning && s.slot != slot) {
        // One session has one negotiated mode; a second apply against the
        // other slot means the client and host disagree about the session.
        reply.error = "mode_conflict";
        return reply;
      }

      if (s.owning && s.system_wide != *system_wide) {
        // "Use my settings for this device" changed during the session, so
        // Windows now reads the other list. Put back the one we wrote, then
        // apply to the one it reads as a first application.
        BOOST_LOG(info) << "Caracal Color: Windows now reads the "sv << list_name(*system_wide)
                        << " list for the streamed display; moving the profile out of the "sv
                        << list_name(s.system_wide) << " list."sv;
        restore_owned_locked(s);
      }

      const std::string file_name = profile_file_name(client_cert);
      const std::string description = "Caracal Color (" +
                                      (request.profile_name.empty() ? std::string("client display") : request.profile_name.substr(0, 96)) + ")";
      const double peak_nits = effective_peak_nits(request.parametric);
      const double min_nits = std::clamp(request.parametric.min_luminance_nits, 0.0, 10.0);

      std::optional<std::vector<std::uint8_t>> profile;
      if (request.icc_is_matrix_shaper && !request.icc.empty()) {
        profile = build_from_icc(request.icc, description, min_nits, peak_nits);
        reply.source = "icc";
        if (!profile) {
          BOOST_LOG(warning) << "Caracal Color: the client ICC did not parse as a matrix-shaper; trying the parametric summary."sv;
        }
      }
      if (!profile && request.parametric.valid) {
        profile = build_from_parametric(request.parametric, description, min_nits, peak_nits);
        reply.source = "parametric";
      }
      if (!profile) {
        reply.source.clear();
        reply.error = "profile_unusable";
        return reply;
      }

      // The config-dir copy is the audit trail and regeneration source; the
      // installed copy in the system color store is what associations name.
      const auto audit_path = std::filesystem::path(platf::appdata()) / file_name;
      std::error_code ec;
      std::filesystem::create_directories(audit_path.parent_path(), ec);
      {
        std::ofstream file(audit_path, std::ios::binary | std::ios::trunc);
        if (file) {
          file.write(reinterpret_cast<const char *>(profile->data()), static_cast<std::streamsize>(profile->size()));
        }
        if (!file) {
          BOOST_LOG(warning) << "Caracal Color: could not write the audit copy at "sv << audit_path.string()
                             << "; continuing with the install."sv;
        }
      }

      const auto &api = install_api();
      if (!api.available()) {
        reply.error = "mscms_unavailable";
        return reply;
      }
      const std::wstring wide_path = audit_path.wstring();
      if (!api.install(nullptr, wide_path.c_str())) {
        BOOST_LOG(warning) << "Caracal Color: InstallColorProfileW failed (error "sv << GetLastError() << ")."sv;
        reply.error = "install_failed";
        return reply;
      }

      const std::wstring wide_name = utf_utils::from_utf8(file_name);
      if (!s.owning) {
        // Capture the slot's default BEFORE touching it — unless an undo
        // record already exists for this display and slot, in which case the
        // record's previous is the true previous: the current default is our
        // own leftover from a run that died, and capturing it would bake our
        // profile in as "the user's".
        std::optional<std::wstring> previous;
        const auto leftover = statefile::load_color_profile_undo();
        const bool same_slot_list_and_display =
          leftover && leftover->slot == slot_name(slot) && leftover->scope == list_name(*system_wide) &&
          stable_display_key(utf_utils::from_utf8(leftover->monitor_device_path)) ==
            stable_display_key(*path);
        if (same_slot_list_and_display) {
          previous = utf_utils::from_utf8(leftover->previous_profile);
          BOOST_LOG(info) << "Caracal Color: adopting the undo record a previous run left; the slot's true previous default is '"sv
                          << leftover->previous_profile << "'."sv;
          // Which file that run applied does not change what the baseline is,
          // but a different one is still associated and installed. Drop it, or
          // the slot ends up holding two of ours and only one gets cleaned up.
          if (leftover->applied_profile != file_name) {
            const auto stale = utf_utils::from_utf8(leftover->applied_profile);
            with_list(*system_wide, [&]() {
              VDISPLAY::remove_display_color_profile(*path, stale, slot, *system_wide);
            });
            uninstall_profile(stale);
          }
        } else {
          if (leftover) {
            // A record for some other display, slot or list. Restore it here
            // if it can be; recovery only runs at start, and a display that
            // came back after that never gets a second attempt.
            restore_from_and_delete_undo_if_exists();
            if (statefile::load_color_profile_undo()) {
              // Its display is gone or its user isn't signed in, so nothing
              // can restore it now. Proceed anyway: refusing here is what
              // turned one re-enumeration into a feature that stayed off
              // across restarts, because the record is on disk and the check
              // that stranded it runs before every apply.
              BOOST_LOG(warning) << "Caracal Color: dropping an undo record that can't be restored now ("sv
                                 << leftover->monitor_device_path << ", "sv << leftover->slot << ", "sv
                                 << leftover->scope << " list, previous '"sv << leftover->previous_profile
                                 << "'); that slot keeps "sv << leftover->applied_profile << "."sv;
              statefile::clear_color_profile_undo();
            }
          }
          with_list(*system_wide, [&]() {
            previous = VDISPLAY::get_display_default_color_profile(*path, slot, *system_wide).value_or(L"");
          });
        }
        if (!previous) {
          BOOST_LOG(warning) << "Caracal Color: the signed-in user's color profile list couldn't be read; nothing applied."sv;
          reply.error = "list_unreachable";
          return reply;
        }

        // The record is what lets a crash be undone, so an association that
        // cannot be recorded is not made.
        statefile::color_profile_undo_t undo;
        undo.monitor_device_path = utf_utils::to_utf8(*path);
        undo.slot = slot_name(slot);
        undo.scope = list_name(*system_wide);
        undo.previous_profile = utf_utils::to_utf8(*previous);
        undo.applied_profile = file_name;
        if (!statefile::save_color_profile_undo(undo)) {
          BOOST_LOG(warning) << "Caracal Color: could not record the undo state; leaving the slot alone."sv;
          reply.error = "undo_unwritable";
          return reply;
        }
        s.previous_profile = *previous;
      }

      VDISPLAY::advanced_color_profile_result_t result;
      const bool reached = with_list(*system_wide, [&]() {
        result = VDISPLAY::set_display_default_color_profile(*path, wide_name, slot, *system_wide);
      });
      if (!reached || !result.success) {
        BOOST_LOG(warning) << "Caracal Color: association failed in the "sv << list_name(*system_wide)
                           << " list (association=0x"sv << std::hex << result.association_status
                           << ", default=0x"sv << result.default_status << std::dec << ")."sv;
        if (!s.owning) {
          statefile::clear_color_profile_undo();
          s.previous_profile.clear();
        }
        reply.error = "association_failed";
        return reply;
      }

      // Read back from the list Windows reads: an association that did not
      // become its default is not the state the client was promised.
      std::optional<std::wstring> now_default;
      with_list(*system_wide, [&]() {
        now_default = VDISPLAY::get_display_default_color_profile(*path, slot, *system_wide);
      });
      if (!now_default || *now_default != wide_name) {
        BOOST_LOG(warning) << "Caracal Color: the slot's default did not read back as ours; reverting."sv;
        with_list(*system_wide, [&]() {
          VDISPLAY::remove_display_color_profile(*path, wide_name, slot, *system_wide);
        });
        if (!s.owning) {
          statefile::clear_color_profile_undo();
          s.previous_profile.clear();
        }
        reply.error = "association_not_effective";
        return reply;
      }

      s.owning = true;
      s.monitor_device_path = *path;
      s.slot = slot;
      s.system_wide = *system_wide;
      s.applied_profile = wide_name;

      reply.applied = true;
      reply.profile = file_name;
      BOOST_LOG(info) << "Caracal Color: "sv << reply.slot << " slot default is now "sv << file_name
                      << " ("sv << list_name(*system_wide) << " list, source "sv << reply.source
                      << ", host display "sv << reply.host_display_mode
                      << ", was '"sv << utf_utils::to_utf8(s.previous_profile) << "')."sv;
      return reply;
    }

    void uninstall_profile(const std::wstring &name) {
      const auto &api = install_api();
      if (!api.available()) {
        return;
      }
      if (!api.uninstall(nullptr, name.c_str(), TRUE)) {
        // Not worth failing a restore over: the association is already gone,
        // and the next apply overwrites this file in place.
        BOOST_LOG(debug) << "Caracal Color: UninstallColorProfileW left "sv << utf_utils::to_utf8(name)
                         << " behind (error "sv << GetLastError() << ")."sv;
      }
    }

    /// Put the slot back and forget the undo record. The module mutex must be
    /// held: stop_session needs the restore and its own bookkeeping in one
    /// critical section.
    void restore_owned_locked(session_state_t &s) {
      if (!s.owning) {
        return;
      }

      const auto keep_record_for_next_start = [&s](const char *why) {
        BOOST_LOG(warning) << "Caracal Color: "sv << why << "; keeping the undo record for the next start."sv;
        s.owning = false;
        s.monitor_device_path.clear();
        s.previous_profile.clear();
        s.applied_profile.clear();
      };

      std::optional<std::wstring> current;
      if (!with_list(s.system_wide, [&]() {
            current = VDISPLAY::get_display_default_color_profile(s.monitor_device_path, s.slot, s.system_wide);
          })) {
        keep_record_for_next_start("nobody is signed in to restore the user's color profile list as");
        return;
      }

      if (current && *current == s.applied_profile) {
        if (!s.previous_profile.empty()) {
          VDISPLAY::advanced_color_profile_result_t restored;
          const bool reached = with_list(s.system_wide, [&]() {
            restored = VDISPLAY::set_display_default_color_profile(s.monitor_device_path, s.previous_profile, s.slot, s.system_wide);
          });
          if (!reached || !restored.success) {
            keep_record_for_next_start("could not restore the previous default");
            return;
          }
        }
        with_list(s.system_wide, [&]() {
          VDISPLAY::remove_display_color_profile(s.monitor_device_path, s.applied_profile, s.slot, s.system_wide);
        });
        BOOST_LOG(info) << "Caracal Color: restored the "sv << slot_name(s.slot) << " slot in the "sv
                        << list_name(s.system_wide) << " list to '"sv << utf_utils::to_utf8(s.previous_profile) << "'."sv;
      } else {
        // The user changed the slot mid-session. Their choice wins; our
        // association is litter either way and removing it does not touch
        // their default.
        BOOST_LOG(info) << "Caracal Color: the "sv << slot_name(s.slot)
                        << " default changed during the session; leaving it as the user set it."sv;
        with_list(s.system_wide, [&]() {
          VDISPLAY::remove_display_color_profile(s.monitor_device_path, s.applied_profile, s.slot, s.system_wide);
        });
      }

      uninstall_profile(s.applied_profile);
      s.owning = false;
      s.monitor_device_path.clear();
      s.previous_profile.clear();
      s.applied_profile.clear();
      // Only after the slot is actually back: a crash mid-restore stays
      // recoverable rather than being forgotten.
      statefile::clear_color_profile_undo();
    }

  }  // namespace

  void start_session(const std::string &client_cert) {
    std::lock_guard<std::mutex> guard(state_mutex());
    auto &s = state();
    s.active = true;
    s.client_cert = client_cert;
    ++s.generation;
  }

  void stop_session() {
    std::lock_guard<std::mutex> guard(state_mutex());
    auto &s = state();
    // Deactivate and restore in one critical section. As two separate locks, an
    // apply already queued behind the mutex ran between them: it saw an active
    // session, associated a profile, and stop_session then forgot the session
    // with nothing left to take that profile back off.
    s.active = false;
    s.client_cert.clear();
    restore_owned_locked(s);
  }

  bool session_active() {
    std::lock_guard<std::mutex> guard(state_mutex());
    return state().active;
  }

  bool owns_session(const std::string &client_cert) {
    std::lock_guard<std::mutex> guard(state_mutex());
    const auto &s = state();
    return s.active && !client_cert.empty() && client_cert == s.client_cert;
  }

  void apply_async(apply_request_t request, std::function<void(const apply_reply_t &)> callback) {
    std::string client_cert;
    std::uint64_t generation = 0;
    bool active = false;
    {
      std::lock_guard<std::mutex> guard(state_mutex());
      const auto &s = state();
      active = s.active;
      client_cert = s.client_cert;
      generation = s.generation;
    }
    if (!active) {
      // Outside the lock: the callback writes an HTTP response.
      apply_reply_t reply;
      reply.error = "no_active_session";
      callback(reply);
      return;
    }

    // Detached for the same reason sdr_white's pin is: resolving the streamed
    // display can wait seconds and this must not sit on the HTTPS event
    // thread. Ordering against teardown is the module mutex plus the session
    // generation, which apply_now checks once it holds the mutex.
    std::thread([request = std::move(request), callback = std::move(callback), client_cert = std::move(client_cert), generation]() {
      callback(apply_now(request, client_cert, generation));
    }).detach();
  }

  void restore_and_clear_undo() {
    std::lock_guard<std::mutex> guard(state_mutex());
    restore_owned_locked(state());
  }

  bool owning_undo() {
    std::lock_guard<std::mutex> guard(state_mutex());
    return state().owning;
  }

  void restore_from_and_delete_undo_if_exists() {
    const auto undo = statefile::load_color_profile_undo();
    if (!undo) {
      return;
    }
    const auto slot = slot_from_name(undo->slot);
    const auto system_wide = list_from_name(undo->scope);
    if (!slot || !system_wide) {
      statefile::clear_color_profile_undo();
      return;
    }

    const auto path = utf_utils::from_utf8(undo->monitor_device_path);
    // Addressability check, not a mode read: a display that is not active has
    // no color mode and no reachable slots. Keep the record; the display may
    // come back, and the next session's apply adopts the record instead of
    // overwriting it.
    if (!VDISPLAY::get_display_color_mode(path)) {
      BOOST_LOG(debug) << "Caracal Color: an association is outstanding but its display is unavailable."sv;
      return;
    }

    const auto applied = utf_utils::from_utf8(undo->applied_profile);
    std::optional<std::wstring> current;
    if (!with_list(*system_wide, [&]() {
          current = VDISPLAY::get_display_default_color_profile(path, *slot, *system_wide);
        })) {
      // At service start the user usually isn't signed in yet. Keep the
      // record; the next session's apply adopts it or restores it.
      BOOST_LOG(debug) << "Caracal Color: an association is outstanding in the user's list and nobody is signed in."sv;
      return;
    }
    if (!current || *current != applied) {
      // Someone has chosen a different default since. Their choice wins; our
      // association and installed file are still ours to clean up.
      BOOST_LOG(info) << "Caracal Color: an outstanding association no longer reads as ours; leaving the default alone."sv;
      with_list(*system_wide, [&]() {
        VDISPLAY::remove_display_color_profile(path, applied, *slot, *system_wide);
      });
      uninstall_profile(applied);
      statefile::clear_color_profile_undo();
      return;
    }

    if (!undo->previous_profile.empty()) {
      const auto previous = utf_utils::from_utf8(undo->previous_profile);
      VDISPLAY::advanced_color_profile_result_t restored;
      const bool reached = with_list(*system_wide, [&]() {
        restored = VDISPLAY::set_display_default_color_profile(path, previous, *slot, *system_wide);
      });
      if (!reached || !restored.success) {
        BOOST_LOG(warning) << "Caracal Color: could not undo a leftover association; will retry at next start."sv;
        return;
      }
    }
    with_list(*system_wide, [&]() {
      VDISPLAY::remove_display_color_profile(path, applied, *slot, *system_wide);
    });
    uninstall_profile(applied);
    BOOST_LOG(info) << "Caracal Color: undid an association left by an earlier run; the "sv << undo->slot
                    << " slot in the "sv << undo->scope << " list is back to '"sv << undo->previous_profile << "'."sv;
    statefile::clear_color_profile_undo();
  }

}  // namespace platf::color_mirror
