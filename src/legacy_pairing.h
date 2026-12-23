/**
 * @file src/legacy_pairing.h
 * @brief Recognising the pairing rows the Caracal app made with itself.
 *
 * Until the app moved in-process it configured this host by pairing with it as
 * if it were a remote Moonlight client, so every launch that found its
 * credential missing appended another fully trusted device to the pairing
 * database. Those rows are not devices. The private keys behind them are gone,
 * nothing will ever present them again. Paired routes match the presented
 * certificate against this database, so each row would still authorize a
 * stream if its private key existed.
 *
 * This is its own file because it is the one piece of the merge that deletes
 * somebody's data, so it is a pure function with tests rather than a condition
 * buried in a loop.
 */
#pragma once

// standard includes
#include <string>
#include <string_view>

namespace legacy_pairing {

  /**
   * @brief The common name on a PEM certificate.
   *
   * @param cert_pem PEM-encoded certificate.
   * @return The subject's CN, or an empty string when the certificate will not
   *         parse or carries no CN.
   */
  std::string common_name(std::string_view cert_pem);

  /**
   * @brief Whether a pairing row is one the old Caracal app made with itself.
   *
   * Two conditions, both required. The name has to be one the app itself wrote
   * ("Caracal app" from its own PIN request, "caracalctl" from the console
   * default), and the certificate's subject has to be CN=Caracal, which every
   * app certificate carried and no Moonlight client does.
   *
   * Name alone would be a guess: a real device can be called "Caracal app" by
   * hand, and rewriting a pairing database on a guess is not something the
   * owner can undo.
   *
   * @param name Row name as stored.
   * @param cert_pem PEM certificate as stored.
   * @return True when the row is a leftover self-pairing and safe to remove.
   */
  bool is_self_pairing(std::string_view name, std::string_view cert_pem);

}  // namespace legacy_pairing
