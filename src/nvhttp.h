/**
 * @file src/nvhttp.h
 * @brief Declarations for the nvhttp (GameStream) server.
 */
// macros
#pragma once

// standard includes
#include <chrono>
#include <string>

// lib includes
#include <boost/property_tree/ptree.hpp>
#include <nlohmann/json.hpp>
#include <Simple-Web-Server/server_https.hpp>

// local includes
#include "caracal_protocol.h"
#include "crypto.h"
#include "thread_safe.h"

/**
 * @brief Contains all the functions and variables related to the nvhttp (GameStream) server.
 */
namespace nvhttp {

  /**
   * @brief The protocol version.
   * @details The version of the GameStream protocol we are mocking.
   * @note The negative 4th number indicates to Moonlight that this is Sunshine.
   */
  constexpr auto VERSION = "7.1.431.-1";

  /**
   * @brief The GFE version we are replicating.
   */
  constexpr auto GFE_VERSION = "3.23.0.74";

  /**
   * @brief Fixed Caracal TLS API port.
   */
  constexpr auto API_PORT = caracal_protocol::API_PORT;

  /**
   * @brief Start the nvhttp server.
   * @examples
   * nvhttp::start();
   * @examples_end
   */
  void start();

  /**
   * @brief Setup the nvhttp server.
   * @param pkey
   * @param cert
   */
  void setup(const std::string &pkey, const std::string &cert);

  /**
   * @brief Simple-Web-Server HTTPS backend configured for Sunshine certificate handling.
   */
  class SunshineHTTPS: public SimpleWeb::HTTPS {
  public:
    /**
     * @brief Construct an HTTPS connection using Sunshine's TLS context.
     *
     * @param io_context Boost.Asio context used for network operations.
     * @param ctx TLS context configured with Sunshine's certificate and key.
     */
    SunshineHTTPS(boost::asio::io_context &io_context, boost::asio::ssl::context &ctx):
        SimpleWeb::HTTPS(io_context, ctx) {
    }

    virtual ~SunshineHTTPS() {
      // Gracefully shutdown the TLS connection
      SimpleWeb::error_code ec;
      shutdown(ec);
    }
  };

  /**
   * @brief Enumerates supported pAIR PHASE options.
   */
  enum class PAIR_PHASE {
    NONE,  ///< Sunshine is not in a pairing phase
    GETSERVERCERT,  ///< Sunshine is in the get server certificate phase
    CLIENTCHALLENGE,  ///< Sunshine is in the client challenge phase
    SERVERCHALLENGERESP,  ///< Sunshine is in the server challenge response phase
    CLIENTPAIRINGSECRET  ///< Sunshine is in the client pairing secret phase
  };

  /**
   * @brief Pairing handshake state exchanged with a Moonlight client.
   */
  struct pair_session_t {
    struct {
      std::string uniqueID = {};
      std::string cert = {};
      std::string name = {};
    } client;  ///< Client object or client certificate data owned by this state..

    std::unique_ptr<crypto::aes_t> cipher_key = {};  ///< Cipher key.
    std::vector<uint8_t> clienthash = {};  ///< Client certificate hash used during pairing.

    std::string serversecret = {};  ///< Server pairing secret.
    std::string serverchallenge = {};  ///< Server challenge sent during pairing.

    struct {
      util::Either<
        std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response>,
        std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Response>>
        response;
      std::string salt = {};
    } async_insert_pin;  ///< Async insert pin.

    /**
     * @brief used as a security measure to prevent out of order calls
     */
    PAIR_PHASE last_phase = PAIR_PHASE::NONE;

    /**
     * @brief When the client asked to pair.
     *
     * Upstream never swept this map, so a client that walked away left an entry
     * behind for the life of the process, and the next PIN typed at the host
     * went to that stale entry instead of to whoever was waiting. A UI with a
     * Pair button makes that the common case rather than a rare one, so
     * sessions expire.
     */
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

    /**
     * @brief Address the pairing request came from, for the UI to name.
     */
    std::string peer = {};
  };

  /**
   * @brief removes the temporary pairing session
   * @param sess
   */
  void remove_session(const pair_session_t &sess);

  /**
   * @brief Pair, phase 1
   *
   * Moonlight will send a salt and client certificate, we'll also need the user provided pin.
   *
   * PIN and SALT will be used to derive a shared AES key that needs to be stored
   * in order to be used to decrypt_symmetric in the next phases.
   *
   * At this stage we only have to send back our public certificate.
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param pin PIN supplied by the client during pairing.
   */
  void getservercert(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &pin);

  /**
   * @brief Pair, phase 2
   *
   * Using the AES key that we generated in phase 1 we have to decrypt the client challenge,
   *
   * We generate a SHA256 hash with the following:
   *  - Decrypted challenge
   *  - Server certificate signature
   *  - Server secret: a randomly generated secret
   *
   * The hash + server_challenge will then be AES encrypted and sent as the `challengeresponse` in the returned XML
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param challenge Client challenge bytes from the pairing request.
   */
  void clientchallenge(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &challenge);

  /**
   * @brief Pair, phase 3
   *
   * Moonlight will send back a `serverchallengeresp`: an AES encrypted client hash,
   * we have to send back the `pairingsecret`:
   * using our private key we have to sign the certificate_signature + server_secret (generated in phase 2)
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param encrypted_response Encrypted response.
   */
  void serverchallengeresp(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &encrypted_response);

  /**
   * @brief Pair, phase 4 (final)
   *
   * We now have to use everything we exchanged before in order to verify and finally pair the clients
   *
   * We'll check the client_hash obtained at phase 3, it should contain the following:
   *   - The original server_challenge
   *   - The signature of the X509 client_cert
   *   - The unencrypted client_pairing_secret
   * We'll check that SHA256(server_challenge + client_public_cert_signature + client_secret) == client_hash
   *
   * Then using the client certificate public key we should be able to verify that
   * the client secret has been signed by Moonlight
   * On success the client's certificate is added to the paired list directly, as normalized PEM.
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param client_pairing_secret Client pairing secret.
   */
  void clientpairingsecret(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &client_pairing_secret);

  /**
   * @brief Compare the user supplied pin to the Moonlight pin.
   * @param pin The user supplied pin.
   * @param name The user supplied name.
   * @return `true` if the pin is correct, `false` otherwise.
   * @examples
   * bool pin_status = nvhttp::pin("1234", "laptop");
   * @examples_end
   */
  bool pin(std::string pin, std::string name);

  /**
   * @brief What one attempt to hand over a PIN came to.
   *
   * `status` is an HTTP status because the paired-channel route answers with
   * it verbatim; the in-process UI reads the same numbers rather than a second
   * vocabulary that could drift from it.
   */
  struct pin_result_t {
    int status;  ///< 200 submitted, 409 nothing waiting, 400 rejected, 429 rate limited.
    nlohmann::json body;  ///< `{ status: bool, state: "...", error?: "..." }`.
  };

  /**
   * @brief Hand a PIN to the pairing session that is waiting for one.
   *
   * The accept half of PIN pairing, shared by the paired HTTPS route and the
   * host's own UI so the two cannot disagree about what a PIN did. A 200 means
   * only that the PIN was well formed and the client's parked request was
   * answered: whether the PIN was *right* is settled two round trips later,
   * and arrives as a pairing_done or pairing_failed event.
   *
   * @param pin Four digits, as shown by the client.
   * @param name Name to file the device under once it pairs.
   * @return Status and body for the caller to render or send.
   */
  pin_result_t accept_pin(const std::string &pin, const std::string &name);

  /**
   * @brief Whether anybody is waiting to pair, and whether pairing is allowed.
   *
   * Expires abandoned sessions as a side effect, so a UI that polls this keeps
   * the map swept without a thread of its own.
   *
   * @return `{ waiting, peer, waiting_seconds, expires_in_seconds, locked_out,
   *            retry_after_seconds, failures, attempt_limit, lockout_minutes }`.
   */
  nlohmann::json pairing_state();

  /**
   * @brief Forget every wrong-PIN timestamp immediately.
   *
   * This is exposed only through the host's local UI bridge. Paired clients
   * cannot reset the rate limit they are subject to.
   *
   * @return Fresh pairing state after the reset.
   */
  nlohmann::json reset_pairing_failures();

  /**
   * @brief The paired-device list, with fingerprints and pairing times.
   * @return JSON array of `{name, uuid, fingerprint, paired_at, enabled}`.
   */
  nlohmann::json pairing_clients_json();

  /**
   * @brief Remove single client.
   * @param uuid The UUID of the client to remove.
   * @examples
   * nvhttp::unpair_client("4D7BB2DD-5704-A405-B41C-891A022932E1");
   * @examples_end
   *
   * @return True when the client entry was found and removed.
   */
  bool unpair_client(std::string_view uuid);

  /**
   * @brief Enable or disable a client.
   * @param uuid The UUID of the client.
   * @param enabled Whether the client should be enabled.
   * @return true if the client was found and updated.
   */
  bool set_client_enabled(std::string_view uuid, bool enabled);

  /**
   * @brief Give a paired client a new name.
   *
   * The name is only what this host calls the device: the list in the UI and
   * the log. The device never sees it, and its certificate is untouched.
   *
   * @param uuid The UUID of the client.
   * @param name The new name, already trimmed and checked by the caller.
   * @return true if the client was found and renamed.
   */
  bool rename_client(std::string_view uuid, std::string_view name);

  /**
   * @brief A client name as a person may set it, or empty with the reason.
   *
   * Surrounding whitespace goes. Control characters are refused rather than
   * stripped, because a name that silently loses characters is a different
   * name from the one that was typed. At most 64 characters, counted as
   * characters rather than UTF-8 bytes. The host's window and the paired
   * channel both check a new name with this.
   *
   * @param raw The name as it arrived.
   * @param why Set to the reason when the name is refused.
   * @return The trimmed name, or empty when it is refused.
   */
  std::string clean_client_name(std::string_view raw, std::string &why);
  /**
   * @brief Get cert by UUID.
   *
   * @param uuid Client UUID being looked up or removed.
   * @return PEM certificate for the paired client, or an empty string when unknown.
   */
  std::string get_cert_by_uuid(std::string_view uuid);

  /**
   * @brief Get all paired clients.
   * @return The list of all paired clients.
   * @examples
   * nlohmann::json clients = nvhttp::get_all_clients();
   * @examples_end
   */
  nlohmann::json get_all_clients();
}  // namespace nvhttp
