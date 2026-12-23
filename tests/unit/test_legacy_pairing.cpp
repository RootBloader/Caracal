/**
 * @file tests/unit/test_legacy_pairing.cpp
 * @brief Tests for recognising the app's own leftover pairing rows.
 *
 * This is the only code in the merge that deletes somebody's data, and the
 * data is a pairing database: get the match wrong in one direction and a real
 * Moonlight device silently stops connecting, get it wrong in the other and a
 * certificate that can start a stream stays trusted forever. So the rule gets
 * tests rather than trust.
 */
#include <gtest/gtest.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <string>

#include "src/legacy_pairing.h"

namespace {

  /**
   * @brief A self-signed certificate with the given common name, PEM-encoded.
   *
   * Built rather than pasted, so the test cannot pass because it happens to
   * hold a certificate someone once generated.
   */
  std::string self_signed_pem(const char *common_name) {
    EVP_PKEY *pkey = EVP_RSA_gen(2048);
    X509 *cert = X509_new();
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), 0);
    X509_gmtime_adj(X509_getm_notAfter(cert), 60 * 60 * 24);
    X509_set_pubkey(cert, pkey);

    X509_NAME *name = X509_get_subject_name(cert);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>(common_name), -1, -1, 0);
    X509_set_issuer_name(cert, name);
    X509_sign(cert, pkey, EVP_sha256());

    BIO *bio = BIO_new(BIO_s_mem());
    PEM_write_bio_X509(bio, cert);
    char *data = nullptr;
    const long len = BIO_get_mem_data(bio, &data);
    std::string pem(data, static_cast<std::size_t>(len));

    BIO_free(bio);
    X509_free(cert);
    EVP_PKEY_free(pkey);
    return pem;
  }

}  // namespace

TEST(LegacyPairingCommonName, ReadsTheSubjectCn) {
  EXPECT_EQ(legacy_pairing::common_name(self_signed_pem("Caracal")), "Caracal");
  EXPECT_EQ(legacy_pairing::common_name(self_signed_pem("NVIDIA GameStream Client")), "NVIDIA GameStream Client");
}

TEST(LegacyPairingCommonName, SurvivesRubbish) {
  EXPECT_EQ(legacy_pairing::common_name(""), "");
  EXPECT_EQ(legacy_pairing::common_name("not a certificate"), "");
  EXPECT_EQ(legacy_pairing::common_name("-----BEGIN CERTIFICATE-----\nnope\n-----END CERTIFICATE-----\n"), "");
}

TEST(LegacyPairingMatch, RemovesTheAppsOwnRows) {
  const auto ours = self_signed_pem("Caracal");
  EXPECT_TRUE(legacy_pairing::is_self_pairing("Caracal app", ours));
  EXPECT_TRUE(legacy_pairing::is_self_pairing("caracalctl", ours));
}

TEST(LegacyPairingMatch, KeepsARealDeviceWearingThatName) {
  // Somebody can name a Moonlight device "Caracal app" by hand. Its certificate
  // is its own, so the row stays.
  const auto theirs = self_signed_pem("NVIDIA GameStream Client");
  EXPECT_FALSE(legacy_pairing::is_self_pairing("Caracal app", theirs));
  EXPECT_FALSE(legacy_pairing::is_self_pairing("caracalctl", theirs));
}

TEST(LegacyPairingMatch, KeepsEveryOtherRow) {
  const auto ours = self_signed_pem("Caracal");
  // The certificate alone is not enough either: a device the user named still
  // belongs to the user, whatever is on its certificate.
  EXPECT_FALSE(legacy_pairing::is_self_pairing("Example MacBook", ours));
  EXPECT_FALSE(legacy_pairing::is_self_pairing("", ours));
  EXPECT_FALSE(legacy_pairing::is_self_pairing("Caracal App", ours));  // case matters
  EXPECT_FALSE(legacy_pairing::is_self_pairing("Caracal app", ""));
}
