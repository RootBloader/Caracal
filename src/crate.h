/**
 * @file src/crate.h
 * @brief Caracal Crate: file transfer between the streaming client and the
 *        Windows desktop session.
 *
 * This file owns everything about that which is not Win32 and not HTTP: who may
 * transfer, what a transfer is, where its bytes live, and the rate ceiling that
 * keeps it out of the stream's way. That split is deliberate and is the same
 * one `src/clipboard.h` uses: the rules below can be tested with no stream, no
 * clipboard, and no network.
 *
 * ### Transport
 *
 * The routes ride the existing mutually authenticated TLS API on TCP 9411. No
 * listener and no firewall port was added. Nothing goes near UDP 9413: that
 * socket carries keyboard, mouse, and cursor messages, and a file's bytes or a
 * retransmission of them queued ahead of a key transition is the one cost this
 * feature is not allowed to have.
 *
 * ### Threads
 *
 * The HTTPS server runs one event thread, and a file transfer must never be
 * carried on it. Every route hands off immediately: reads and writes happen on
 * whichever thread the HTTP layer dispatched to, and the functions here that
 * touch a disk are the ones that must not be called from the event thread.
 * They are marked as such individually.
 *
 * Nothing here runs on a capture, encode, or send thread, and nothing here
 * shares a lock with one. The only global state is this module's own registry,
 * so a transfer cannot be holding anything a frame needs.
 *
 * ### Rate ceiling
 *
 * File transfer is rate-limited while a stream is active, so it cannot fill
 * queues that session control needs. That is enforced in `throttle`, which
 * sleeps the *calling worker* and never the event thread.
 *
 * ### Lifetime
 *
 * Memory-only and scoped to one desktop session, exactly like the clipboard's.
 * Stopping the session discards every transfer and deletes any partial file
 * that was still being received, so a reconnect cannot resume work from a
 * session that no longer exists.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace crate {

  /**
   * @brief Which way a transfer is going.
   */
  enum class direction_e {
    to_host,  ///< The client is sending a file into the Windows session.
    to_client  ///< The host is offering a file for the client to fetch.
  };

  /**
   * @brief What one transfer is.
   */
  struct transfer_t {
    std::string id;  ///< Unique within the session. Diagnostics only; never shown to a user.
    direction_e direction = direction_e::to_host;
    std::string name;  ///< Base filename, already sanitised. No path separators.
    std::uint64_t size = 0;  ///< Declared total, in bytes.
    std::string path;  ///< Absolute host path. Where bytes are read from, or written to.
    std::uint64_t received = 0;  ///< Bytes written so far, for a to_host transfer.
    /**
     * @brief Bytes readable from the start of the file, with no gap.
     *
     * `received` counts bytes wherever they landed; this counts only the
     * unbroken prefix. Four ranges are in flight at once and they finish in
     * whatever order the network delivers them, so a total of 32 MB can easily
     * mean 8 MB followed by a hole. A stream serving Explorer reads forwards
     * from zero and must never be handed a hole, so it waits on this.
     */
    std::uint64_t contiguous = 0;
    bool committed = false;  ///< Whether a to_host transfer has been finished and verified.
    /// Whether the client has already been asked to send this one.
    ///
    /// Explorer reads a promised file in small pieces and every one of them
    /// arrives as a fetch, so "is it in the queue" is not the same question:
    /// the queue empties the instant the client picks the request up, and every
    /// read after that would queue it again. The client obeys, so the whole
    /// file crossed a second time and the second commit failed.
    ///
    /// Once, unless it stalls. A request whose answer was lost left the paste
    /// waiting on a send that was never coming, until Explorer gave up after 45
    /// seconds; so a read that finds nothing has moved for `PULL_STALL` asks
    /// again. See `request_pull`.
    bool pull_requested = false;
    /// When the request was handed to the client, and when a range last landed.
    /// Together they say whether a send is under way or has stopped.
    std::chrono::steady_clock::time_point pull_given {};
    std::chrono::steady_clock::time_point last_progress {};
  };

  /**
   * @brief How long a requested send may go without a byte before it is asked
   * for again.
   *
   * Longer than one range takes at the lowest ceiling a client can set, so a
   * slow send is never mistaken for a lost one, and well inside the 45 seconds
   * Explorer waits for a paste to make progress.
   */
  inline constexpr std::chrono::seconds PULL_STALL {15};

  /**
   * @brief The largest single range a client may ask for or send.
   *
   * Bounds the memory one request can cost the host regardless of what a client
   * asks for. A transfer is many of these rather than one big one, which is
   * also what lets several connections carry different ranges at once.
   */
  inline constexpr std::uint64_t MAX_RANGE_BYTES = 8ull * 1024 * 1024;

  /**
   * @brief The largest file this build will accept or offer.
   *
   * Not a protocol limit so much as a refusal to let a typo allocate a disk.
   */
  inline constexpr std::uint64_t MAX_FILE_BYTES = 64ull * 1024 * 1024 * 1024;

  /**
   * @brief Where partially received files are staged.
   *
   * Injected rather than read from `platf::appdata()` directly, for the same
   * reason the clipboard takes its Win32 half as handlers: it keeps everything
   * here testable with no platform layer, and it means a test can stage into a
   * temporary directory of its own.
   *
   * Defaults to a subdirectory of the system temporary directory if never set.
   */
  void set_staging_root(std::string path);

  /**
   * @brief The rate ceiling, in Mbps. Zero removes it.
   *
   * Injected rather than read from `config` for the same reason as above.
   */
  void set_rate_ceiling_mbps(int mbps);

  /**
   * @brief Delete anything left in the staging directory.
   *
   * **Touches a disk. Never call this from the HTTPS event thread.**
   *
   * Staged files are cleared when a session ends, which covers every orderly
   * exit and none of the others. A crash, a kill, or a machine losing power
   * leaves them on disk for good: the next session recreates the same path,
   * finds it already there, and simply adds to it. Gigabytes accumulate that
   * nothing will ever read again, because a transfer id is only meaningful
   * inside the session that issued it.
   *
   * Refuses while a session is running - those files are in use - so this is
   * safe to call from a timer without checking first.
   *
   * @return Whether anything was removed.
   */
  bool sweep_staging_if_idle();

  /**
   * @brief Open Crate for one streaming client.
   *
   * @param owner_certificate PEM of the client that owns the running stream.
   */
  void start_session(std::string owner_certificate);

  /**
   * @brief Close Crate.
   *
   * Discards every transfer and deletes any partially received file. Safe to
   * call twice and safe to call with nothing running.
   */
  void stop_session();

  /** @return Whether a Crate session is open right now. */
  bool session_active();

  /**
   * @brief Whether a certificate owns the running Crate session.
   *
   * Being paired is not sufficient. Another paired client, or the same client
   * outside a stream, is refused.
   */
  bool owns_session(std::string_view certificate);

  /**
   * @brief Register a file the client is about to send into the session.
   *
   * Creates the destination file immediately so a full disk fails here rather
   * than halfway through. Returns an empty string when no session is running,
   * the size is impossible, or the file could not be created.
   *
   * @param name Client-supplied filename. Sanitised here, not by the caller.
   * @param size Declared total in bytes.
   */
  std::string offer_from_client(std::string_view name, std::uint64_t size);

  /**
   * @brief Ask the client to start sending a transfer it has only declared.
   *
   * A lazy Mac-to-Windows paste declares the file at copy time and sends
   * nothing. When Explorer finally reads it, this is what turns that read into
   * a request the client can see: the client is holding a long poll on
   * `GET /crate/pull`, and this is what that poll answers with.
   *
   * Idempotent. Explorer reads in small pieces and every one of them arrives
   * here; only the first needs to wake anybody.
   */
  void request_pull(std::string_view id);

  /**
   * @brief Wait for a transfer the client should start sending.
   *
   * **Blocks. Never call this from the HTTPS event thread** — it is meant for
   * a worker holding a long poll open.
   *
   * @param id Set to the transfer to send.
   * @param timeout How long to wait before answering "nothing yet".
   * @return False on timeout, or if the session ended while waiting.
   */
  bool await_pull_request(std::string &id, std::chrono::milliseconds timeout);

  /**
   * @brief Wait until `bytes` of a to_host transfer can be read from the start.
   *
   * Waits on the contiguous prefix, not the total: see `transfer_t::contiguous`.
   *
   * **Blocks**, but the caller chooses for how long, and the caller here is the
   * pipe thread that serves the settings window. So the timeout is short and
   * the satellite asks again — a stream that waited a whole transfer out in one
   * call would freeze the settings bridge for as long as the paste took.
   *
   * The reason a reader waits at all rather than being handed a short answer:
   * a zero-length read means end of file, so a stream that is only *waiting*
   * must not answer.
   *
   * @return False on timeout, if the transfer is unknown, or if the session
   *         ended — all of which mean the read should fail rather than wait
   *         longer. A stalled transfer that blocked forever would hang
   *         Explorer's file dialog, which is worse than a failed paste.
   */
  bool await_bytes(std::string_view id, std::uint64_t bytes,
                   std::chrono::milliseconds timeout);

  /** @return Bytes of a to_host transfer written so far, wherever they landed. */
  std::uint64_t received_bytes(std::string_view id);

  /**
   * @brief How much of a to_host transfer can be read from the start.
   *
   * See `transfer_t::contiguous`. This is the number a reader may trust; it is
   * what `await_bytes` waits on, and it is what the satellite is told when it
   * asks how far it can read.
   */
  std::uint64_t contiguous_bytes(std::string_view id);

  /**
   * @brief Register a host file for the client to fetch.
   *
   * @param path Absolute path to an existing file in the Windows session.
   * @return The transfer id, or empty when the file cannot be read.
   */
  std::string offer_to_client(std::string_view path);

  /** @brief Look up a transfer. False when the id is unknown. */
  bool find(std::string_view id, transfer_t &out);

  /**
   * @brief Read a byte range of a to_client transfer.
   *
   * **Touches a disk. Never call this from the HTTPS event thread.**
   *
   * @return False when the id is unknown, the range is outside the file, the
   *         range is larger than ::MAX_RANGE_BYTES, or the read failed.
   */
  bool read_range(std::string_view id, std::uint64_t offset, std::uint64_t length, std::string &out);

  /**
   * @brief Write a byte range of a to_host transfer.
   *
   * **Touches a disk. Never call this from the HTTPS event thread.**
   *
   * Ranges may arrive in any order and on any connection, which is what lets
   * several of them be in flight at once.
   *
   * @return False when the id is unknown, the range would run past the declared
   *         size, or the write failed.
   */
  bool write_range(std::string_view id, std::uint64_t offset, std::string_view bytes);

  /**
   * @brief Finish a to_host transfer and verify it.
   *
   * **Touches a disk. Never call this from the HTTPS event thread.**
   *
   * The whole file is hashed and compared with what the client declared. A
   * mismatch fails the transfer and deletes the file rather than landing
   * something subtly wrong where a person will later open it.
   *
   * @param id Transfer to finish.
   * @param expected_sha256 Lowercase hex of the client's SHA-256 of the file.
   * @param host_path Set to the final absolute path on success.
   * @return False when the id is unknown, bytes are missing, or the hash differs.
   */
  bool commit_from_client(std::string_view id, std::string_view expected_sha256, std::string &host_path);

  /**
   * @brief Lowercase hex SHA-256 of a file on disk.
   *
   * **Touches a disk. Never call this from the HTTPS event thread.**
   *
   * @param path File to hash.
   * @param hex Set to the digest on success.
   * @param error When not null, set to the reason on failure.
   * @return False when the file cannot be opened or read, or hashing fails.
   */
  bool file_sha256(std::string_view path, std::string &hex, std::string *error = nullptr);

  /**
   * @brief Sleep the calling worker long enough to hold the rate ceiling.
   *
   * Called by a worker after moving `bytes`. Never called on the event thread,
   * and never while a lock a frame could want is held.
   */
  void throttle(std::uint64_t bytes);

  /**
   * @brief Strip a client-supplied filename down to something safe to create.
   *
   * Directory separators, drive letters, `..`, control characters, and the
   * characters Windows forbids are all removed. Reserved device names such as
   * `CON` and `LPT1` are given a suffix, because a file named after one cannot
   * be created at all. Returns "file" when nothing usable is left.
   */
  std::string sanitise_name(std::string_view name);

  /**
   * @brief One entry in a transfer: a file or a directory, at a relative path.
   */
  struct entry_t {
    /// Relative to the set's root, `/`-separated, already sanitised. Never
    /// absolute, never containing `..`, never naming a reserved device.
    std::string path;
    std::uint64_t size = 0;  ///< Zero for a directory.
    bool directory = false;
    /**
     * @brief The transfer carrying this entry's bytes. Empty for a directory.
     *
     * Every file entry is an ordinary transfer with its own id, so it gets the
     * watermark, the retries, the hash and the commit that one file already has,
     * and no route below needed changing to support a folder.
     */
    std::string transfer_id;
  };

  /**
   * @brief What a path can be after sanitising.
   *
   * The distinction matters because two very different things used to be one
   * `false`. A path trying to escape its root is a **client to stop trusting**;
   * a path too long for the destination is a **limitation of the destination**.
   * Treating the second like the first meant one deeply nested file refused an
   * entire folder — measured on a real tree, where `node_modules`-shaped paths
   * pass two hundred characters without being unusual.
   */
  enum class path_verdict_e {
    ok,
    /// Not representable here: too long, or nested past what Windows resolves.
    /// Drop this entry, keep the rest, and say which — the folder arriving
    /// almost complete beats the folder not arriving.
    skip,
    /// Traversal, absolute, a drive letter, a UNC prefix. Refuse the whole set:
    /// a client that sends one of these is not negotiating.
    refuse
  };

  /**
   * @brief Sanitise a relative path, keeping its separators.
   *
   * ``sanitise_name`` throws separators away, which is right for a filename and
   * wrong for a tree: a folder's entries *are* paths. So this keeps the shape and
   * is stricter about everything else.
   *
   * **Refuses rather than repairs** where repairing would be a surprise. A `..`
   * component fails the whole set, because silently stripping it turns
   * `../../secrets` into a real file landing where the client never named it.
   *
   * Each surviving component goes through the same rules as a filename —
   * forbidden characters, reserved device names, trailing dots and spaces.
   *
   * @param out Set to the sanitised `/`-separated path when the verdict is `ok`.
   */
  path_verdict_e sanitise_relative_path(std::string_view path, std::string &out);

  /// How much of a relative path the staging root leaves room for.
  ///
  /// Measured against the real root rather than guessed. It used to be a
  /// hardcoded 200 against a root that could spend 229 of Windows' 260, which is
  /// how a real tree came to be refused as "not usable".
  std::size_t relative_path_budget();

  /// The most entries one copy **from this PC** may carry. A refusal to let a
  /// copy of a home directory allocate a host.
  ///
  /// This manifest leaves over HTTPS in the clipboard poll body, which has no
  /// framing limit worth reaching. It was 20,000 while the Mac presented a copy
  /// through a File Provider, which handled entries one at a time; the Crate
  /// drive builds the whole tree in memory at once, and the walk here reads
  /// 20,000 entries in about a tenth of a second. What is left is a backstop
  /// against a copy of a whole drive, and the Mac's
  /// `CrateProtocol.maxEntriesFromHost` matches it.
  inline constexpr std::size_t MAX_ENTRIES_TO_CLIENT = 250000;

  /// The most entries one copy **from the client** may carry, and a much lower
  /// number for a reason that has nothing to do with taste.
  ///
  /// This manifest does not go over HTTPS. It crosses the named pipe to the
  /// satellite, which frames at `kMaxFramedMessageBytes` = 2 MiB (`ipc/pipes.cpp`), and it
  /// is JSON-escaped **twice** on the way: once as the `payload` string of the
  /// `clipboard_write` message, and again inside the `{"ev": …}` envelope
  /// `send_to_satellite` wraps everything in. A file entry with an 85-character
  /// path measures about 163 bytes after both, so 2 MiB holds roughly 12,900.
  ///
  /// Going over does not get through. `FramedPipe::send` refuses a frame over
  /// the limit, logs it, and the clipboard write fails, so the paste is dropped
  /// instead of arriving cut. Twelve thousand keeps a margin for paths longer
  /// than the average.
  ///
  /// The old shared cap of 20000 was already past this. Nobody had hit it
  /// because a folder that big had to be refused by the entry cap first.
  inline constexpr std::size_t MAX_ENTRIES_FROM_CLIENT = 12000;

  /// The deepest a relative path may nest.
  ///
  /// Not a Windows limit — staging uses extended-length paths, which have none
  /// worth reaching. This is a bound on absurdity: a tree deeper than this is
  /// either generated or a loop, and either way it is worth refusing the entry
  /// rather than following it. Thirty-two was too low for real code, where a
  /// `node_modules` chain nests further than anyone would nest by hand.
  inline constexpr std::size_t MAX_DEPTH = 128;

  /**
   * @brief Declare a set of entries the client is about to be able to send.
   *
   * The multi-file counterpart of ``offer_from_client``. Every file entry becomes
   * a transfer of its own; a directory entry becomes a created directory and
   * nothing else, because it carries no bytes.
   *
   * Refuses the **whole set** rather than part of it when any path is refused,
   * when two paths collide after sanitising, or when the entry count or total
   * size is beyond what this build will accept. A partial folder is worse than a
   * refused one: the person cannot tell which files are missing.
   *
   * @param wanted Entries as the client declared them, parents before children.
   * @param root_name What the set is called. Sanitised as a filename.
   * @param set_id Set to the new set's id.
   * @param granted Set to the entries as the host recorded them, in the same
   *        order, each carrying its sanitised path and its transfer id.
   * @return False if nothing was created.
   */
  bool offer_set_from_client(const std::vector<entry_t> &wanted,
                             std::string_view root_name,
                             std::string &set_id, std::vector<entry_t> &granted);

  /**
   * @brief Offer a directory on this host for the client to fetch.
   *
   * Walks it, refuses symlinks rather than following them, and declares one
   * to_client transfer per file. An empty directory still becomes an entry, which
   * is the only way an empty folder ever reaches the other side.
   *
   * @param out Set to the entries, parents before children.
   * @return The set id, or empty.
   */
  /**
   * @brief Offer several copied items — files, folders, or a mix — as one set.
   *
   * Entry paths are relative to **where the client will paste**, not to any one
   * root: a selected file is `notes.txt`, a selected folder is `Project` plus
   * `Project/sub/leaf.txt`. That is what lets one selection of two files and a
   * folder be a single set, and it is why the receiving side needs no idea
   * whether a set came from one root or five.
   *
   * @param refusal Optional. When the answer is empty and this is not null, it
   *   receives a finished sentence saying why, for the client to show. A
   *   pointer rather than a reference so it can be defaulted: every caller that
   *   does not care, including the tests, keeps the two-argument shape.
   */
  std::string offer_set_to_client(const std::vector<std::string> &paths,
                                  std::vector<entry_t> &out,
                                  std::string *refusal = nullptr,
                                  std::size_t *skipped = nullptr);

  /** @brief The entries of a set, in the order they were declared. */
  bool find_set(std::string_view set_id, std::vector<entry_t> &out);

  /** @return Whether an id names a set rather than a single transfer. */
  bool is_set(std::string_view id);

}  // namespace crate
