/**
 * @file src/legacy_pairing.cpp
 * @brief Recognising the pairing rows the Caracal app made with itself.
 */
// standard includes
#include <array>
#include <string>
#include <string_view>

// lib includes
#include <openssl/x509.h>

// local includes
#include "crypto.h"
#include "legacy_pairing.h"

using namespace std::literals;

namespace legacy_pairing {

  namespace {
    /// Names the old app wrote for itself: its PIN request, and the console default.
    constexpr std::array LEGACY_NAMES {"Caracal app"sv, "caracalctl"sv};

    /// Subject common name on every certificate the old app generated.
    constexpr auto LEGACY_COMMON_NAME = "Caracal"sv;
  }  // namespace

  std::string common_name(std::string_view cert_pem) {
    if (cert_pem.empty()) {
      return {};
    }
    auto x509 = crypto::x509(cert_pem);
    if (!x509) {
      return {};
    }
    char cn[256] {};
    const int len = X509_NAME_get_text_by_NID(X509_get_subject_name(x509.get()), NID_commonName, cn, sizeof(cn));
    return len > 0 ? std::string {cn, static_cast<std::size_t>(len)} : std::string {};
  }

  bool is_self_pairing(std::string_view name, std::string_view cert_pem) {
    for (const auto legacy : LEGACY_NAMES) {
      if (name == legacy) {
        return common_name(cert_pem) == LEGACY_COMMON_NAME;
      }
    }
    return false;
  }

}  // namespace legacy_pairing
