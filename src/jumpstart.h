/**
 * @file src/jumpstart.h
 * @brief Declarations for jumpstart pairing.
 *
 * Jumpstart pairs a client by physical possession: the client asks the host
 * for a nonce over TLS, writes a signed `jumpstart.txt` to a removable
 * drive, and a human carries the drive to the host. The host scans removable
 * volumes on arrival notification only, never on a timer.
 *
 * The exchange:
 * 1. The client sends GET /jumpstart?clientcert=<hex PEM> on the TLS
 *    listener. The host generates 32 random bytes, stores them against the
 *    fingerprint of the requesting certificate, and returns them together
 *    with the server certificate. Per-certificate storage means a second
 *    requester cannot clobber the nonce someone is already carrying.
 * 2. The client writes `jumpstart.txt` to a removable drive:
 *    @code
 *    caracal-jumpstart-v1
 *    nonce=<64 lowercase hex chars>
 *    fingerprint=<64 lowercase hex chars, SHA-256 over the DER certificate>
 *    timestamp=<unix seconds, decimal>
 *    signature=<512 lowercase hex chars, RSA-2048 PKCS#1 v1.5 SHA-256>
 *    @endcode
 *    The signature covers the first four lines exactly as written, each
 *    terminated by a single `\n`. Lines may end in `\n` or `\r\n`; the final
 *    newline is optional; anything else fails closed.
 * 3. On volume arrival the host checks removable drives for the file. The
 *    file must name a fingerprint the host holds a live nonce for, carry
 *    that exact nonce, and verify against the certificate presented at
 *    nonce-request time. The nonce is destroyed on first use, so a copied
 *    or stale file stops verifying. The timestamp is a stated expiry only,
 *    never the gate; the real bound is the nonce lifetime measured on the
 *    host's own monotonic clock, so a wrong wall clock cannot break pairing.
 * 4. A file that pairs is deleted from the drive, so the drive goes home
 *    clean and nobody has to be told to tidy up after a success. Only that
 *    outcome deletes: a drive carried to the wrong host first answers
 *    unknown_fingerprint there, and that host deleting it would destroy a
 *    jumpstart still on its way somewhere else. The delete is best effort
 *    and never fails the pairing, so a write-protected stick pairs and keeps
 *    its file; the file is spent either way.
 *
 * The scanner treats the file as an attack: a hard size ceiling is checked
 * before the file is opened, the format fails closed on any deviation, and
 * no path handling is derived from file contents.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

/**
 * @brief Jumpstart pairing: nonce issue, file verification, volume watcher.
 */
namespace jumpstart {
  constexpr std::size_t NONCE_BYTES = 32;  ///< Size of an issued nonce in bytes.
  constexpr std::uintmax_t FILE_SIZE_CEILING = 4096;  ///< Hard ceiling on jumpstart.txt, checked before the file is opened.
  constexpr std::chrono::minutes NONCE_LIFETIME {120};  ///< How long an issued nonce stays valid, measured on the host's steady clock.
  constexpr std::size_t PENDING_NONCE_LIMIT = 16;  ///< Cap on concurrently pending nonces; further requests are refused, never evicted.
  constexpr auto FILE_NAME = "jumpstart.txt";  ///< Fixed file name looked for at the root of an arriving removable volume.
  constexpr std::string_view FORMAT_MAGIC = "caracal-jumpstart-v1";  ///< First line of the file; also the first line of the signed payload.
  constexpr std::size_t SIGNATURE_HEX_CHARS = 512;  ///< Exact signature field length: RSA-2048, hex encoded.

  /**
   * @brief Encode bytes as lowercase hex, the encoding used throughout the jumpstart format.
   *
   * @param bytes Raw bytes to encode.
   * @return Lowercase hex string, two characters per byte.
   */
  std::string hex_lower(std::string_view bytes);

  /**
   * @brief Compute the jumpstart fingerprint of a certificate.
   *
   * @param cert_pem PEM text of the certificate.
   * @return Lowercase hex SHA-256 over the DER encoding, or an empty string when the PEM does not parse.
   */
  std::string cert_fingerprint(const std::string_view &cert_pem);

  /**
   * @brief Issue or replace the pending nonce for the requesting certificate.
   *
   * A repeat request from the same certificate replaces its own nonce. A
   * request from a new certificate while PENDING_NONCE_LIMIT entries are
   * live is refused rather than evicting, so nothing on the LAN can clobber
   * a nonce somebody is already carrying.
   *
   * @param client_cert_pem PEM text of the requesting client certificate.
   * @return NONCE_BYTES of random data, or an empty string when the certificate does not parse or the store is full.
   */
  std::string issue_nonce(const std::string &client_cert_pem);

  /**
   * @brief Fields of a strictly parsed jumpstart.txt.
   */
  struct file_fields_t {
    std::string nonce_hex;  ///< Nonce as 64 lowercase hex characters.
    std::string fingerprint_hex;  ///< Certificate fingerprint as 64 lowercase hex characters.
    std::string timestamp_text;  ///< Timestamp exactly as written in the file; part of the signed payload.
    std::uint64_t timestamp = 0;  ///< Timestamp parsed as unix seconds.
    std::string signature_hex;  ///< Signature as SIGNATURE_HEX_CHARS lowercase hex characters.
  };

  /**
   * @brief Strictly parse jumpstart.txt contents, failing closed on any deviation.
   *
   * @param contents Raw file bytes, already bounded by FILE_SIZE_CEILING.
   * @return Parsed fields, or std::nullopt when anything about the file is unexpected.
   */
  std::optional<file_fields_t> parse_file(std::string_view contents);

  /**
   * @brief Outcome of processing a jumpstart file.
   */
  enum class verify_e {
    paired,  ///< Nonce and signature verified; the client certificate should be paired.
    unreadable,  ///< The file could not be read, or its size exceeded the ceiling.
    malformed,  ///< The strict parse refused the contents.
    unknown_fingerprint,  ///< No live nonce is held for the named certificate.
    wrong_nonce,  ///< A nonce is held for the certificate but the file carries a different one; the held nonce is kept.
    bad_signature  ///< The nonce matched but the signature did not verify; the nonce is destroyed.
  };

  /**
   * @brief Certificate data handed to the pairing callback after verification.
   */
  struct paired_client_t {
    std::string cert_pem;  ///< PEM certificate presented at nonce-request time.
    std::string fingerprint_hex;  ///< Fingerprint of that certificate.
  };

  /**
   * @brief Verify file contents against the pending-nonce store and consume the nonce.
   *
   * The nonce is destroyed the moment a file names it, whether or not the
   * signature then verifies: a bad signature over the live nonce is an
   * active attempt and must not leave the nonce retryable. A file naming a
   * different nonce leaves the held nonce alone, so junk cannot clobber it.
   *
   * @param contents Raw file bytes.
   * @param out Filled with the certificate to pair when the result is verify_e::paired.
   * @return Outcome of the verification.
   */
  verify_e verify_and_consume(std::string_view contents, paired_client_t &out);

  /**
   * @brief Callback invoked with the verified client certificate to complete pairing.
   */
  using pair_cb_t = std::function<void(std::string cert_pem, const std::string &fingerprint_hex)>;

  /**
   * @brief Process one candidate jumpstart file: size ceiling, bounded read, verify, pair, delete.
   *
   * On verify_e::paired the file is deleted from the drive after the callback
   * returns. The delete is best effort: it is logged when it fails and the
   * pairing stands regardless. No other outcome deletes anything.
   *
   * @param path Path built from a drive letter and FILE_NAME, never from file contents.
   * @param cb Callback invoked on verify_e::paired with the certificate to pair.
   * @return Outcome of the verification. Unaffected by whether the delete succeeded.
   */
  verify_e process_file(const std::filesystem::path &path, const pair_cb_t &cb);

  /**
   * @brief What the host can tell a client about its own jumpstart attempt.
   *
   * The drive travels to a machine the user is not looking at, so without
   * this a refused file is indistinguishable from one still in a pocket:
   * both leave the client polling forever. Only outcomes carrying a
   * fingerprint can be attributed to a client, so a file too malformed to
   * parse, or unreadable, is not reported here and stays a log-only event.
   */
  struct attempt_status_t {
    enum class state_e {
      none,  ///< No live nonce and no recorded outcome: never issued, or aged out.
      waiting,  ///< A nonce is held and no file has named it yet.
      paired,  ///< A file verified and this certificate was paired.
      rejected  ///< A file named this certificate and was refused; `result` says how.
    };

    state_e state = state_e::none;
    verify_e result = verify_e::unreadable;  ///< Meaningful only when state is rejected or paired.
  };

  /**
   * @brief The host's view of one client's jumpstart attempt.
   *
   * @param fingerprint_hex Lowercase hex SHA-256 over the client certificate DER.
   * @return Current state, from the live nonce store and the retained outcomes.
   */
  attempt_status_t attempt_status(const std::string &fingerprint_hex);

  /**
   * @brief Count of live pending nonces.
   * @return Number of entries currently held.
   */
  std::size_t pending_count();

  /**
   * @brief Drop every pending nonce.
   */
  void clear_pending();

  /**
   * @brief Age every pending nonce backwards in time. Test hook for expiry.
   *
   * @param by Duration subtracted from each entry's issue time.
   */
  void age_pending_for_tests(std::chrono::steady_clock::duration by);

  /**
   * @brief Start the removable-volume watcher thread. Windows only; a no-op elsewhere.
   *
   * Scans happen on volume-arrival notification only, never on a timer, so
   * an idle host does no work.
   *
   * @param cb Callback invoked with the verified certificate when a valid file pairs.
   */
  void start_watcher(pair_cb_t cb);

  /**
   * @brief Stop the removable-volume watcher thread and forget the callback.
   */
  void stop_watcher();
}  // namespace jumpstart
