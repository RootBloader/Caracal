/**
 * @file src/clipboard.h
 * @brief Universal Clipboard broker: session state, sequence, and long polls.
 *
 * Caracal v3 shares one clipboard between the streaming client and the Windows
 * desktop session. This file owns everything about that which is not Win32: who
 * may use it, what the newest item is, and which waiting long polls a new item
 * satisfies. The operating-system half lives in
 * `src/platform/windows/clipboard.h` and reaches this through the two handlers
 * installed by `set_apply_handler` and `set_session_handler`, which is what
 * lets the rules below be tested with no clipboard and no window.
 *
 * ### Transport
 *
 * The routes ride the existing mutually authenticated TLS API on TCP 9411. No
 * listener and no firewall port was added. Nothing goes near UDP 9413: that
 * socket carries keyboard, mouse, and cursor messages, and a clipboard payload
 * or a retransmission of one queued ahead of a key transition is the single
 * cost this feature is not allowed to have.
 *
 * ### Threads
 *
 * The HTTPS server runs one event thread. Nothing here blocks it: a long poll
 * registers a waiter and returns, an upload hands the text to the clipboard
 * window's own thread and returns, and both responses are completed later from
 * whichever thread resolved them. One broker thread exists for the whole
 * session and does nothing but expire waiters whose poll window has closed.
 *
 * ### Lifetime
 *
 * Every bit of this is memory-only and scoped to one desktop session. Stopping
 * the session cancels the outstanding polls, discards the sequence and the
 * payload, and stops clipboard observation. It deliberately does not restore
 * either machine's previous clipboard: a synchronized update is meant to
 * survive the stream that carried it.
 */
#pragma once

// local includes
#include "src/crate.h"

// standard includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace clipboard {

  /**
   * @brief Which side produced an item.
   */
  enum class origin_e {
    host,  ///< Copied in the Windows session.
    client,  ///< Copied on the streaming client and uploaded.
    none  ///< No item; used when a poll times out with nothing published.
  };

  /**
   * @brief What an item carries.
   *
   * One kind today. It travels as a string rather than a flag so a client on a
   * newer protocol can name a kind this host has never heard of and be refused
   * cleanly instead of misread.
   */
  inline constexpr std::string_view KIND_TEXT = "text";

  /**
   * @brief A file, carried by Caracal Crate rather than by this item.
   *
   * The item names a transfer and a size; the bytes move over Crate's own
   * routes on the same port. Keeping them out of the item is what stops a
   * clipboard long poll from ever holding a gigabyte open.
   */
  inline constexpr std::string_view KIND_FILE = "file";

  /**
   * @brief A copy this host declined, and the reason it declined it.
   *
   * `text` carries a finished sentence meant for a person; there is no
   * transfer, no size and no manifest. It exists because the alternative was
   * silence: a folder past `crate::MAX_ENTRIES_TO_CLIENT` produced a warning in
   * this host's own log and nothing whatever on the client, so a refused copy
   * and a working one looked exactly the same from the keyboard.
   *
   * A client too old to know the kind refuses it cleanly rather than misreading
   * it, which is the property the string carries in the first place.
   */
  inline constexpr std::string_view KIND_REFUSED = "refused";

  /**
   * @brief A copy carried as several representations of the same thing.
   *
   * A screenshot is PNG and TIFF; a paragraph out of a browser is HTML, RTF
   * and plain text. Which one the receiving application takes is its own
   * decision, so every representation travels, each as its own blob, and each
   * side maps them to and from its own clipboard formats. The wire names a
   * representation by its macOS uniform type identifier in both directions.
   *
   * Eager, unlike a file: images and styled text are small and are pasted into
   * an application a moment later. And the clipboard's own, not Crate's: the
   * bytes cross on `PUT` and `GET /clipboard/blob`, so rich copies work with
   * Crate switched off on either side.
   */
  inline constexpr std::string_view KIND_RICH = "rich";

  /// The most one rich copy may carry, across all of its representations.
  inline constexpr std::uint64_t MAX_RICH_BYTES = 64ull * 1024 * 1024;

  /**
   * @brief One representation of a rich copy.
   */
  struct representation_t {
    std::string uti;  ///< macOS uniform type identifier, e.g. `public.png`.
    std::string blob;  ///< The blob holding the bytes, in this module's store.
    std::uint64_t size = 0;  ///< Bytes.
  };

  /**
   * @brief One clipboard item.
   */
  struct item_t {
    std::string id;  ///< Unique for the item. Diagnostics only; never shown to a user.
    origin_e origin = origin_e::none;  ///< Which side copied it.
    std::uint64_t sequence = 0;  ///< Monotonic within the session. The referee for a race.
    std::string kind {KIND_TEXT};  ///< Payload kind.
    /**
     * @brief For a copied **folder**, its entries in the order they were walked.
     *
     * Empty for text and for a single file. Parents come before children, which
     * is what lets the client build the tree in one pass.
     */
    std::vector<crate::entry_t> entries;
    std::string text;  ///< Strict UTF-8. Line endings are preserved exactly. Empty for a file.
    std::string crate_id;  ///< The Crate transfer holding the bytes, for a file.
    std::string name;  ///< Base filename, for a file.
    std::uint64_t size = 0;  ///< File size in bytes, for a file.
    /// How many entries the walk left behind because their paths could not be
    /// represented here. Reported so the other side can say the copy is short.
    std::uint64_t skipped = 0;
    /// Every representation of a rich copy, richest first. Empty otherwise.
    std::vector<representation_t> representations;
  };

  /**
   * @brief How a long poll ended.
   */
  enum class poll_result_e {
    item,  ///< A host item is ready to apply on the client.
    cursor,  ///< The newest item is the client's own; move the cursor past it.
    idle,  ///< The poll window closed with nothing newer. Ask again.
    ended  ///< The clipboard session is over.
  };

  /**
   * @brief What one long poll answers with.
   */
  struct poll_answer_t {
    poll_result_e result = poll_result_e::idle;
    std::uint64_t sequence = 0;  ///< Newest sequence known when the poll was answered.
    item_t item;  ///< Valid only for poll_result_e::item.
  };

  /**
   * @brief What one upload answers with.
   */
  struct upload_answer_t {
    bool accepted = false;  ///< False when no clipboard session was running.
    bool applied = false;  ///< Whether Windows actually took the text.
    std::uint64_t sequence = 0;  ///< Sequence assigned to the item, when applied.
    std::string id;  ///< Item id, when applied.
  };

  /// Writes UTF-8 text to the Windows clipboard and reports the outcome later.
  using apply_fn = std::function<void(std::string, std::function<void(bool)>)>;
  /**
   * @brief Puts a promise for a Crate transfer on the Windows clipboard.
   *
   * A promise, not a path: the client declares a file when somebody copies it
   * and sends nothing. What goes on the clipboard is a virtual file — a name, a
   * size, and a stream that asks for bytes the first time anybody reads it. So
   * this takes the transfer id rather than a location, because at the moment it
   * is called there is no file anywhere to point at.
   */
  using apply_file_fn = std::function<void(std::string transfer_id, std::string name,
                                           std::uint64_t size, std::function<void(bool)>)>;
  /// Starts and stops clipboard observation in the desktop session.
  using session_fn = std::function<void(bool)>;
  /**
   * @brief Puts a rich copy on the Windows clipboard.
   *
   * Given each representation's type and the file its bytes are in. The
   * platform maps types to Windows formats, sets every one it can in a single
   * write, and reports false when it could set none.
   */
  using apply_rich_fn = std::function<void(std::vector<std::pair<std::string, std::string>> uti_and_path,
                                           std::function<void(bool)>)>;

  /**
   * @brief Install the platform handlers. Called once at startup.
   *
   * @param apply Writes text to the Windows clipboard asynchronously.
   * @param session Adds and removes the clipboard format listener.
   */
  void set_platform_handlers(apply_fn apply, session_fn session, apply_file_fn apply_file = nullptr,
                             apply_rich_fn apply_rich = nullptr);

  /**
   * @brief Where rich copies keep their bytes: a `clipboard` directory under
   * `root`, which is UTF-8. Called once at startup, before any session.
   *
   * Not Crate's staging directory, and not tied to Crate being on. The store is
   * emptied when a session starts and when it stops.
   */
  void set_blob_root(std::string root);

  /**
   * @brief Whether a string is plausible as a uniform type identifier.
   *
   * Letters, digits, dots and hyphens, 1 to 128 of them. The type is used to
   * choose a Windows format and never as a path, but it is checked anyway.
   */
  bool is_valid_uti(std::string_view uti);

  /**
   * @brief Stores one representation's bytes and names the blob.
   *
   * **Touches a disk. Never call this from the HTTPS event thread.**
   *
   * @return False when there is no session, the bytes are over
   *         `MAX_RICH_BYTES`, the type is not plausible, or the write failed.
   */
  bool store_blob(std::string_view uti, std::string_view bytes, std::string &id);

  /**
   * @brief Copies a file the desktop session wrote into the store.
   *
   * **Touches a disk. Never call this from the HTTPS event thread.**
   *
   * How a copy made on Windows gets here: the satellite writes each
   * representation to a file of its own, because a pipe message cannot carry
   * an image, and this takes a copy so the satellite can delete its file as
   * soon as the call returns.
   */
  bool adopt_blob(std::string_view uti, const std::string &source, representation_t &out);

  /**
   * @brief Where a blob's bytes are, and how many there are.
   *
   * The path is UTF-8, like every path this module takes or gives: it travels
   * in JSON to the desktop session, and a narrow `std::filesystem::path` string
   * on Windows is the ANSI code page, which a user name outside it would not
   * survive.
   */
  bool blob_file(std::string_view id, std::string &path, std::uint64_t &size);

  /** @brief A UTF-8 string as a path, on every platform. */
  inline std::filesystem::path path_from_utf8(std::string_view utf8) {
    return std::filesystem::path {std::u8string {reinterpret_cast<const char8_t *>(utf8.data()), utf8.size()}};
  }

  /** @brief A path as UTF-8, on every platform. */
  inline std::string utf8_from_path(const std::filesystem::path &path) {
    const auto wide = path.u8string();
    return std::string {reinterpret_cast<const char *>(wide.data()), wide.size()};
  }

  /**
   * @brief Wrap HTML in the header Windows' "HTML Format" requires.
   *
   * The header gives byte offsets of the document and of the fragment, and
   * applications that read the format trust them: HTML placed on the clipboard
   * without it is ignored by Word, Outlook and every browser. The fragment is
   * the body's contents when the HTML has a body, and all of it otherwise.
   */
  std::string cf_html_from_html(std::string_view html);

  /**
   * @brief The HTML inside an "HTML Format" block, without its header.
   *
   * The whole document when the header names one, otherwise the fragment.
   * False when the header is missing or its offsets do not fit the block.
   */
  bool html_from_cf_html(std::string_view block, std::string &html);

  /**
   * @brief Open clipboard sharing for one streaming client.
   *
   * No baseline needs recording here. Nothing that existed before the stream is
   * published: the format listener reports changes, not contents, and this
   * broker starts with no item at all.
   *
   * @param owner_certificate PEM of the client that owns the running stream.
   */
  void start_session(std::string owner_certificate);

  /**
   * @brief Close clipboard sharing.
   *
   * Answers every outstanding long poll with poll_result_e::ended, stops
   * observation, and discards the sequence and payload. Safe to call twice and
   * safe to call with nothing running.
   */
  void stop_session();

  /** @return Whether a clipboard session is open right now. */
  bool session_active();

  /**
   * @brief Whether a certificate owns the running clipboard session.
   *
   * Being paired is not sufficient. Another paired client, or the same client
   * outside a stream, is refused.
   */
  bool owns_session(std::string_view certificate);

  /**
   * @brief Publish text copied in the Windows session.
   *
   * Called from the clipboard window's thread. Assigns the next sequence and
   * completes every long poll waiting for something newer.
   */
  void publish_host_text(std::string utf8);

  /**
   * @brief Publish a file copied in the Windows session.
   *
   * Called from the clipboard window's thread once the file has been offered to
   * Crate. The item names the transfer; the client fetches the bytes itself.
   */
  void publish_host_file(std::string crate_id, std::string name, std::uint64_t size);

  /**
   * @brief Tell the client a copy was declined, and why.
   *
   * @param reason A finished sentence for a person, not a code.
   *
   * Publishes like any other item, so it takes its turn in the sequence and the
   * client's cursor advances past it. Nothing is staged, nothing is registered,
   * and the client's own clipboard is left alone: a refused copy must not also
   * destroy whatever the person had copied before it.
   */
  void publish_host_refusal(std::string reason);

  /**
   * @brief Publish a folder copied in the Windows session.
   *
   * Same idea one level up: the item names a **set**, and each entry names its
   * own transfer. The client builds the tree from the manifest and fetches only
   * the entries somebody actually opens, so a copied folder costs nothing until
   * it is pasted.
   *
   * @param size The sum of the file entries, for the client's progress.
   */
  void publish_host_folder(std::string set_id, std::string name, std::uint64_t size,
                           std::vector<crate::entry_t> entries, std::uint64_t skipped = 0);

  /**
   * @brief Register a long poll.
   *
   * `deliver` is invoked exactly once: immediately when something newer than
   * `after` already exists, later when one is published, when `timeout` runs
   * out, or when the session ends. It is never invoked while the broker's lock
   * is held, so completing an HTTP response from it cannot deadlock the broker.
   */
  void wait_for_item(std::uint64_t after, std::chrono::milliseconds timeout, std::function<void(poll_answer_t)> deliver);

  /**
   * @brief Apply client text to the Windows clipboard and publish it.
   *
   * Returns immediately. `complete` runs once the clipboard window's thread has
   * taken the text or given up retrying, which is what makes the upload's HTTP
   * response the client's apply acknowledgement rather than a receipt for
   * having sent it.
   */
  void upload_text(std::string utf8, std::function<void(upload_answer_t)> complete);

  /**
   * @brief Put a file the client has declared on the Windows clipboard.
   *
   * `transfer_id` is what `POST /crate/offer` answered with. **No bytes have
   * crossed at this point and none will until somebody pastes**: the clipboard
   * gets a virtual file whose stream pulls the transfer when it is first read.
   *
   * Returns immediately. `complete` runs once the clipboard window's thread has
   * published the promise or given up — which is a much smaller claim than the
   * old eager path made, and the honest one: what is acknowledged here is that
   * the file is *on* the clipboard, not that its bytes have arrived.
   */
  void upload_file(std::string transfer_id, std::string name, std::uint64_t size, std::function<void(upload_answer_t)> complete);

  /**
   * @brief Publish a rich copy made in the Windows session.
   *
   * Every blob named must already be in the store.
   */
  void publish_host_rich(std::vector<representation_t> representations);

  /**
   * @brief Apply a client's rich copy to the Windows clipboard.
   *
   * Every blob named must already be in the store, uploaded with
   * `store_blob`. Answered like `upload_text`: `applied` is false when Windows
   * took none of the representations, and no sequence is spent then.
   */
  void upload_rich(std::vector<representation_t> representations, std::function<void(upload_answer_t)> complete);

  /**
   * @brief Whether a byte sequence is well-formed UTF-8.
   *
   * Strict: overlong encodings, surrogate halves, and anything past U+10FFFF
   * are rejected. A clipboard that substituted replacement characters would
   * hand somebody text they did not copy.
   */
  bool is_valid_utf8(std::string_view bytes);

}  // namespace clipboard
