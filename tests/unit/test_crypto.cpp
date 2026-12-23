/**
 * @file tests/unit/test_crypto.cpp
 * @brief Test src/crypto.*.
 */
// test imports
#include "../tests_common.h"

// lib imports
#include <openssl/x509.h>

// local imports
#include <src/crypto.h>

TEST(CryptoTest, GeneratedCredentialsExposeSubjectAndVerifySignatures) {
  constexpr std::string_view common_name = "Sunshine Test Host";
  constexpr std::string_view payload = "payload";

  auto creds = crypto::gen_creds(common_name, 2048);
  ASSERT_FALSE(creds.x509.empty());
  ASSERT_FALSE(creds.pkey.empty());

  auto cert = crypto::x509(creds.x509);
  auto pkey = crypto::pkey(creds.pkey);
  ASSERT_NE(cert.get(), nullptr);
  ASSERT_NE(pkey.get(), nullptr);

  const auto subject = X509_get_subject_name(cert.get());
  ASSERT_NE(subject, nullptr);

  const auto common_name_index = X509_NAME_get_index_by_NID(subject, NID_commonName, -1);
  ASSERT_GE(common_name_index, 0);

  const auto common_name_entry = X509_NAME_get_entry(subject, common_name_index);
  ASSERT_NE(common_name_entry, nullptr);

  const auto common_name_data = X509_NAME_ENTRY_get_data(common_name_entry);
  ASSERT_NE(common_name_data, nullptr);

  const std::string_view parsed_common_name {
    reinterpret_cast<const char *>(ASN1_STRING_get0_data(common_name_data)),
    static_cast<std::size_t>(ASN1_STRING_length(common_name_data))
  };
  ASSERT_EQ(parsed_common_name, common_name);

  ASSERT_FALSE(crypto::signature(cert).empty());

  const auto signature = crypto::sign256(pkey, payload);
  ASSERT_FALSE(signature.empty());
  ASSERT_TRUE(crypto::verify256(cert, payload, {reinterpret_cast<const char *>(signature.data()), signature.size()}));
}

TEST(CryptoTest, GcmDecryptReturnsAnErrorForInputShorterThanTheTag) {
  crypto::cipher::gcm_t cipher {crypto::aes_t(16, 0x42), false};
  crypto::aes_t iv(12, 0);
  std::vector<std::uint8_t> plaintext;

  // The length of this input can come straight off the wire, so it must not throw.
  for (std::size_t length = 0; length < crypto::cipher::tag_size; ++length) {
    const std::string input(length, 'x');
    EXPECT_EQ(cipher.decrypt(input, plaintext, &iv), -1) << "length " << length;
  }
}

TEST(CryptoTest, GcmRoundTripsAndRejectsTamperedInput) {
  const crypto::aes_t key(16, 0x42);
  crypto::cipher::gcm_t sender {key, false};
  crypto::cipher::gcm_t receiver {key, false};
  crypto::aes_t iv(12, 0x07);

  constexpr std::string_view message = "control stream payload";
  std::vector<std::uint8_t> tagged(crypto::cipher::tag_size + crypto::cipher::round_to_pkcs7_padded(message.size()));
  const auto written = sender.encrypt(message, tagged.data(), &iv);
  ASSERT_EQ(written, static_cast<int>(message.size()));
  tagged.resize(crypto::cipher::tag_size + written);

  std::vector<std::uint8_t> plaintext;
  ASSERT_EQ(receiver.decrypt({reinterpret_cast<const char *>(tagged.data()), tagged.size()}, plaintext, &iv), 0);
  EXPECT_EQ(std::string(plaintext.begin(), plaintext.end()), message);

  // A flipped ciphertext bit fails the authentication tag.
  tagged.back() ^= 0x01;
  EXPECT_NE(receiver.decrypt({reinterpret_cast<const char *>(tagged.data()), tagged.size()}, plaintext, &iv), 0);
}
