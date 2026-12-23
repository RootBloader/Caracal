/**
 * @file tests/unit/test_jumpstart.cpp
 * @brief Test src/jumpstart.* against synthetic files.
 *
 * These tests play the client half with locally generated RSA-2048 identities:
 * request a nonce, compose jumpstart.txt, sign it, and feed it to the host-side
 * verifier both as raw contents and as real files on disk. The format they
 * write is the one src/jumpstart.h documents.
 */
// test imports
#include <gtest/gtest.h>

// standard imports
#include <filesystem>
#include <fstream>

// local imports
#include <src/crypto.h>
#include <src/jumpstart.h>

namespace {

  /**
   * @brief A synthetic client identity: keypair, certificate, fingerprint.
   */
  struct identity_t {
    crypto::creds_t creds;
    std::string fingerprint;
  };

  identity_t make_identity() {
    auto creds = crypto::gen_creds("Jumpstart Test Client", 2048);
    auto fingerprint = jumpstart::cert_fingerprint(creds.x509);
    return {std::move(creds), std::move(fingerprint)};
  }

  std::string sign_hex(const std::string &pkey_pem, const std::string &payload) {
    auto pkey = crypto::pkey(pkey_pem);
    auto signature = crypto::sign256(pkey, payload);
    return jumpstart::hex_lower({(const char *) signature.data(), signature.size()});
  }

  std::string compose(const std::string &nonce_hex, const std::string &fingerprint_hex, const std::string &timestamp_text, const std::string &signature_hex, const std::string &line_ending = "\n", bool final_newline = true) {
    std::string file;
    file.append(jumpstart::FORMAT_MAGIC).append(line_ending);
    file.append("nonce=").append(nonce_hex).append(line_ending);
    file.append("fingerprint=").append(fingerprint_hex).append(line_ending);
    file.append("timestamp=").append(timestamp_text).append(line_ending);
    file.append("signature=").append(signature_hex);
    if (final_newline) {
      file.append(line_ending);
    }
    return file;
  }

  /**
   * @brief Compose a file signed by `signer` naming `named` and carrying `nonce_raw`.
   */
  std::string make_file(const identity_t &named, const identity_t &signer, const std::string &nonce_raw, const std::string &timestamp_text, const std::string &line_ending = "\n", bool final_newline = true) {
    auto nonce_hex = jumpstart::hex_lower(nonce_raw);
    // The first four lines of the composed file verbatim, `key=` prefixes
    // included. This mirrored signed_payload's old prefix-stripping form, so
    // the suite passed while every file a real client wrote was rejected.
    // Keep it built from the same pieces compose() writes, in the same shape.
    std::string payload;
    payload.append(jumpstart::FORMAT_MAGIC).append("\n");
    payload.append("nonce=").append(nonce_hex).append("\n");
    payload.append("fingerprint=").append(named.fingerprint).append("\n");
    payload.append("timestamp=").append(timestamp_text).append("\n");
    return compose(nonce_hex, named.fingerprint, timestamp_text, sign_hex(signer.creds.pkey, payload), line_ending, final_newline);
  }

  std::string now_text() {
    return std::to_string((std::uint64_t) std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  }

  class JumpstartTest: public ::testing::Test {
  protected:
    void SetUp() override {
      jumpstart::clear_pending();
      std::error_code ec;
      std::filesystem::create_directories(temp_dir, ec);
      ASSERT_FALSE(ec);
    }

    void TearDown() override {
      jumpstart::clear_pending();
      std::error_code ec;
      std::filesystem::remove_all(temp_dir, ec);
    }

    std::filesystem::path write_temp(const std::string &name, const std::string &contents) {
      auto path = temp_dir / name;
      std::ofstream out {path, std::ios::binary};
      out.write(contents.data(), (std::streamsize) contents.size());
      out.close();
      return path;
    }

    std::filesystem::path temp_dir = std::filesystem::temp_directory_path() / "caracal_jumpstart_test";
  };

}  // namespace

TEST_F(JumpstartTest, FingerprintIsStableAndRejectsGarbage) {
  auto identity = make_identity();
  ASSERT_EQ(identity.fingerprint.size(), 64u);
  ASSERT_EQ(identity.fingerprint, jumpstart::cert_fingerprint(identity.creds.x509));
  ASSERT_TRUE(jumpstart::cert_fingerprint("not a certificate").empty());
  ASSERT_TRUE(jumpstart::issue_nonce("not a certificate").empty());
}

TEST_F(JumpstartTest, ParseAcceptsCanonicalFile) {
  auto fields = jumpstart::parse_file(compose(std::string(64, 'a'), std::string(64, 'b'), "1753200000", std::string(512, 'c')));
  ASSERT_TRUE(fields.has_value());
  ASSERT_EQ(fields->nonce_hex, std::string(64, 'a'));
  ASSERT_EQ(fields->fingerprint_hex, std::string(64, 'b'));
  ASSERT_EQ(fields->timestamp_text, "1753200000");
  ASSERT_EQ(fields->timestamp, 1753200000u);
  ASSERT_EQ(fields->signature_hex, std::string(512, 'c'));
}

TEST_F(JumpstartTest, ParseAcceptsCrlfAndMissingFinalNewline) {
  ASSERT_TRUE(jumpstart::parse_file(compose(std::string(64, 'a'), std::string(64, 'b'), "1", std::string(512, 'c'), "\r\n")).has_value());
  ASSERT_TRUE(jumpstart::parse_file(compose(std::string(64, 'a'), std::string(64, 'b'), "1", std::string(512, 'c'), "\n", false)).has_value());
}

TEST_F(JumpstartTest, ParseFailsClosedOnAnyDeviation) {
  const auto nonce = std::string(64, 'a');
  const auto fp = std::string(64, 'b');
  const auto sig = std::string(512, 'c');
  const auto good = compose(nonce, fp, "1753200000", sig);
  ASSERT_TRUE(jumpstart::parse_file(good).has_value());

  // empty and truncated files
  EXPECT_FALSE(jumpstart::parse_file("").has_value());
  EXPECT_FALSE(jumpstart::parse_file(jumpstart::FORMAT_MAGIC).has_value());
  EXPECT_FALSE(jumpstart::parse_file(good.substr(0, good.size() / 2)).has_value());

  // wrong magic
  EXPECT_FALSE(jumpstart::parse_file("caracal-jumpstart-v2\nnonce=" + nonce + "\nfingerprint=" + fp + "\ntimestamp=1\nsignature=" + sig + "\n").has_value());

  // uppercase hex anywhere
  EXPECT_FALSE(jumpstart::parse_file(compose(std::string(64, 'A'), fp, "1", sig)).has_value());
  EXPECT_FALSE(jumpstart::parse_file(compose(nonce, fp, "1", std::string(512, 'C'))).has_value());

  // wrong field lengths
  EXPECT_FALSE(jumpstart::parse_file(compose(std::string(62, 'a'), fp, "1", sig)).has_value());
  EXPECT_FALSE(jumpstart::parse_file(compose(std::string(66, 'a'), fp, "1", sig)).has_value());
  EXPECT_FALSE(jumpstart::parse_file(compose(nonce, fp, "1", std::string(510, 'c'))).has_value());
  EXPECT_FALSE(jumpstart::parse_file(compose(nonce, fp, "", sig)).has_value());
  EXPECT_FALSE(jumpstart::parse_file(compose(nonce, fp, std::string(21, '1'), sig)).has_value());

  // timestamp that overflows an unsigned 64-bit value
  EXPECT_FALSE(jumpstart::parse_file(compose(nonce, fp, "99999999999999999999", sig)).has_value());

  // non-hex, non-digit contamination
  EXPECT_FALSE(jumpstart::parse_file(compose(std::string(63, 'a') + "g", fp, "1", sig)).has_value());
  EXPECT_FALSE(jumpstart::parse_file(compose(nonce, fp, "17532x0000", sig)).has_value());

  // whitespace where none is allowed
  EXPECT_FALSE(jumpstart::parse_file(compose(nonce + " ", fp, "1", sig)).has_value());
  EXPECT_FALSE(jumpstart::parse_file(" " + good).has_value());

  // structural damage: extra trailing line, blank line, six lines, CR-only endings
  EXPECT_FALSE(jumpstart::parse_file(good + "\n").has_value());
  EXPECT_FALSE(jumpstart::parse_file(good + "extra=1\n").has_value());
  EXPECT_FALSE(jumpstart::parse_file(compose(nonce, fp, "1", sig, "\r")).has_value());

  // oversized contents
  EXPECT_FALSE(jumpstart::parse_file(good + std::string(jumpstart::FILE_SIZE_CEILING, ' ')).has_value());
}

TEST_F(JumpstartTest, FullExchangePairsOnceAndDestroysTheNonce) {
  auto identity = make_identity();
  auto nonce = jumpstart::issue_nonce(identity.creds.x509);
  ASSERT_EQ(nonce.size(), jumpstart::NONCE_BYTES);
  ASSERT_EQ(jumpstart::pending_count(), 1u);

  auto file = make_file(identity, identity, nonce, now_text());
  jumpstart::paired_client_t client;
  ASSERT_EQ(jumpstart::verify_and_consume(file, client), jumpstart::verify_e::paired);
  ASSERT_EQ(client.cert_pem, identity.creds.x509);
  ASSERT_EQ(client.fingerprint_hex, identity.fingerprint);
  ASSERT_EQ(jumpstart::pending_count(), 0u);

  // the same file a second time is a replay and the nonce is gone
  ASSERT_EQ(jumpstart::verify_and_consume(file, client), jumpstart::verify_e::unknown_fingerprint);
}

TEST_F(JumpstartTest, WrongNonceKeepsTheHeldNonce) {
  auto identity = make_identity();
  auto nonce = jumpstart::issue_nonce(identity.creds.x509);

  // correctly signed file carrying a nonce the host never issued
  auto stale = make_file(identity, identity, std::string(jumpstart::NONCE_BYTES, 'x'), now_text());
  jumpstart::paired_client_t client;
  ASSERT_EQ(jumpstart::verify_and_consume(stale, client), jumpstart::verify_e::wrong_nonce);
  ASSERT_EQ(jumpstart::pending_count(), 1u);

  // the real file still pairs: junk could not clobber the held nonce
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(identity, identity, nonce, now_text()), client), jumpstart::verify_e::paired);
}

TEST_F(JumpstartTest, BadSignatureDestroysTheNonce) {
  auto identity = make_identity();
  auto imposter = make_identity();
  auto nonce = jumpstart::issue_nonce(identity.creds.x509);

  // correct nonce, signed by a key that does not match the certificate
  auto forged = make_file(identity, imposter, nonce, now_text());
  jumpstart::paired_client_t client;
  ASSERT_EQ(jumpstart::verify_and_consume(forged, client), jumpstart::verify_e::bad_signature);
  ASSERT_EQ(jumpstart::pending_count(), 0u);

  // the legitimate file is dead too: the nonce was spent by the attempt
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(identity, identity, nonce, now_text()), client), jumpstart::verify_e::unknown_fingerprint);
}

TEST_F(JumpstartTest, ReissueReplacesOnlyTheOwnNonce) {
  auto identity = make_identity();
  auto first = jumpstart::issue_nonce(identity.creds.x509);
  auto second = jumpstart::issue_nonce(identity.creds.x509);
  ASSERT_NE(first, second);
  ASSERT_EQ(jumpstart::pending_count(), 1u);

  jumpstart::paired_client_t client;
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(identity, identity, first, now_text()), client), jumpstart::verify_e::wrong_nonce);
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(identity, identity, second, now_text()), client), jumpstart::verify_e::paired);
}

TEST_F(JumpstartTest, SecondCertificateCannotClobber) {
  auto first = make_identity();
  auto other = make_identity();
  auto first_nonce = jumpstart::issue_nonce(first.creds.x509);
  ASSERT_FALSE(jumpstart::issue_nonce(other.creds.x509).empty());
  ASSERT_EQ(jumpstart::pending_count(), 2u);

  // the first client's nonce survived the second request
  jumpstart::paired_client_t client;
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(first, first, first_nonce, now_text()), client), jumpstart::verify_e::paired);
  ASSERT_EQ(client.fingerprint_hex, first.fingerprint);
}

TEST_F(JumpstartTest, FullStoreRefusesInsteadOfEvicting) {
  auto first = make_identity();
  auto first_nonce = jumpstart::issue_nonce(first.creds.x509);
  ASSERT_FALSE(first_nonce.empty());

  for (std::size_t i = 1; i < jumpstart::PENDING_NONCE_LIMIT; ++i) {
    ASSERT_FALSE(jumpstart::issue_nonce(make_identity().creds.x509).empty());
  }
  ASSERT_EQ(jumpstart::pending_count(), jumpstart::PENDING_NONCE_LIMIT);

  // a new certificate is refused, not granted by eviction
  ASSERT_TRUE(jumpstart::issue_nonce(make_identity().creds.x509).empty());

  // a certificate already holding a nonce may still replace its own
  ASSERT_FALSE(jumpstart::issue_nonce(first.creds.x509).empty());
  ASSERT_EQ(jumpstart::pending_count(), jumpstart::PENDING_NONCE_LIMIT);

  // and the first entry was never evicted by any of it
  jumpstart::paired_client_t client;
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(first, first, first_nonce, now_text()), client), jumpstart::verify_e::wrong_nonce);
}

TEST_F(JumpstartTest, NonceExpiresOnTheHostSteadyClock) {
  auto identity = make_identity();
  auto nonce = jumpstart::issue_nonce(identity.creds.x509);
  jumpstart::age_pending_for_tests(jumpstart::NONCE_LIFETIME + std::chrono::minutes {1});

  jumpstart::paired_client_t client;
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(identity, identity, nonce, now_text()), client), jumpstart::verify_e::unknown_fingerprint);
  ASSERT_EQ(jumpstart::pending_count(), 0u);
}

TEST_F(JumpstartTest, TimestampIsCourtesyNeverTheGate) {
  // a live nonce with an ancient stated timestamp still pairs: the stated
  // expiry is a courtesy and a wrong wall clock must not break pairing
  auto identity = make_identity();
  auto nonce = jumpstart::issue_nonce(identity.creds.x509);
  jumpstart::paired_client_t client;
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(identity, identity, nonce, "1"), client), jumpstart::verify_e::paired);
}

TEST_F(JumpstartTest, ProcessFilePairsFromDisk) {
  auto identity = make_identity();
  auto nonce = jumpstart::issue_nonce(identity.creds.x509);
  auto path = write_temp("jumpstart.txt", make_file(identity, identity, nonce, now_text()));

  std::string paired_cert;
  std::string paired_fingerprint;
  auto result = jumpstart::process_file(path, [&](std::string cert_pem, const std::string &fingerprint_hex) {
    paired_cert = std::move(cert_pem);
    paired_fingerprint = fingerprint_hex;
  });
  ASSERT_EQ(result, jumpstart::verify_e::paired);
  ASSERT_EQ(paired_cert, identity.creds.x509);
  ASSERT_EQ(paired_fingerprint, identity.fingerprint);

  // the drive goes home clean: a file that paired is deleted
  ASSERT_FALSE(std::filesystem::exists(path));
}

TEST_F(JumpstartTest, ProcessFileLeavesAFileItDidNotPair) {
  // a drive can reach the wrong host first, which holds no nonce for this
  // certificate. Deleting there would destroy a jumpstart still on its way
  // to the host it was written for, so only a pairing deletes.
  auto identity = make_identity();
  auto nonce = jumpstart::issue_nonce(identity.creds.x509);
  jumpstart::clear_pending();

  auto unknown = write_temp("jumpstart.txt", make_file(identity, identity, nonce, now_text()));
  ASSERT_EQ(jumpstart::process_file(unknown, nullptr), jumpstart::verify_e::unknown_fingerprint);
  ASSERT_TRUE(std::filesystem::exists(unknown));

  auto malformed = write_temp("jumpstart.txt", "not a jumpstart file");
  ASSERT_EQ(jumpstart::process_file(malformed, nullptr), jumpstart::verify_e::malformed);
  ASSERT_TRUE(std::filesystem::exists(malformed));
}

TEST_F(JumpstartTest, ProcessFileRefusesOversizeBeforeParsing) {
  auto path = write_temp("jumpstart.txt", std::string(jumpstart::FILE_SIZE_CEILING + 1, 'a'));
  auto result = jumpstart::process_file(path, [](std::string, const std::string &) {
    FAIL() << "oversize file must never reach the pairing callback";
  });
  ASSERT_EQ(result, jumpstart::verify_e::unreadable);
}

TEST_F(JumpstartTest, ProcessFileHandlesMissingAndMalformed) {
  ASSERT_EQ(jumpstart::process_file(temp_dir / "absent.txt", nullptr), jumpstart::verify_e::unreadable);
  ASSERT_EQ(jumpstart::process_file(write_temp("jumpstart.txt", "not a jumpstart file"), nullptr), jumpstart::verify_e::malformed);
}

TEST_F(JumpstartTest, AttemptStatusReportsNothingBeforeAnyRequest) {
  auto identity = make_identity();
  ASSERT_EQ(jumpstart::attempt_status(identity.fingerprint).state, jumpstart::attempt_status_t::state_e::none);
}

TEST_F(JumpstartTest, AttemptStatusWaitsWhileANonceIsLive) {
  auto identity = make_identity();
  ASSERT_FALSE(jumpstart::issue_nonce(identity.creds.x509).empty());
  ASSERT_EQ(jumpstart::attempt_status(identity.fingerprint).state, jumpstart::attempt_status_t::state_e::waiting);
}

TEST_F(JumpstartTest, AttemptStatusReportsPairedAndTheRefusalReasons) {
  auto identity = make_identity();
  auto other = make_identity();

  auto nonce = jumpstart::issue_nonce(identity.creds.x509);
  jumpstart::paired_client_t client;
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(identity, identity, nonce, now_text()), client), jumpstart::verify_e::paired);
  auto status = jumpstart::attempt_status(identity.fingerprint);
  ASSERT_EQ(status.state, jumpstart::attempt_status_t::state_e::paired);

  // Signed by a key that does not match the named certificate.
  nonce = jumpstart::issue_nonce(identity.creds.x509);
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(identity, other, nonce, now_text()), client), jumpstart::verify_e::bad_signature);
  status = jumpstart::attempt_status(identity.fingerprint);
  ASSERT_EQ(status.state, jumpstart::attempt_status_t::state_e::rejected);
  ASSERT_EQ(status.result, jumpstart::verify_e::bad_signature);

  // A file arriving with no nonce outstanding at all.
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(identity, identity, nonce, now_text()), client), jumpstart::verify_e::unknown_fingerprint);
  status = jumpstart::attempt_status(identity.fingerprint);
  ASSERT_EQ(status.state, jumpstart::attempt_status_t::state_e::rejected);
  ASSERT_EQ(status.result, jumpstart::verify_e::unknown_fingerprint);
}

TEST_F(JumpstartTest, AttemptStatusClearsARefusalWhenTheClientRetries) {
  auto identity = make_identity();
  auto other = make_identity();

  auto nonce = jumpstart::issue_nonce(identity.creds.x509);
  jumpstart::paired_client_t client;
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(identity, other, nonce, now_text()), client), jumpstart::verify_e::bad_signature);
  ASSERT_EQ(jumpstart::attempt_status(identity.fingerprint).state, jumpstart::attempt_status_t::state_e::rejected);

  // Asking for a new nonce supersedes the refusal. Without this the client
  // would poll its own stale rejection for the rest of the nonce lifetime.
  ASSERT_FALSE(jumpstart::issue_nonce(identity.creds.x509).empty());
  ASSERT_EQ(jumpstart::attempt_status(identity.fingerprint).state, jumpstart::attempt_status_t::state_e::waiting);
}

TEST_F(JumpstartTest, AttemptStatusAgesOutWithTheNonceLifetime) {
  auto identity = make_identity();
  auto other = make_identity();

  auto nonce = jumpstart::issue_nonce(identity.creds.x509);
  jumpstart::paired_client_t client;
  ASSERT_EQ(jumpstart::verify_and_consume(make_file(identity, other, nonce, now_text()), client), jumpstart::verify_e::bad_signature);

  jumpstart::age_pending_for_tests(jumpstart::NONCE_LIFETIME + std::chrono::minutes(1));
  ASSERT_EQ(jumpstart::attempt_status(identity.fingerprint).state, jumpstart::attempt_status_t::state_e::none);
}
