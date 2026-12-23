/**
 * @file src/platform/windows/clipboard_promise.h
 * @brief A file on the Windows clipboard whose bytes do not exist yet.
 *
 * ### What this is for
 *
 * Somebody copies a 2 GB file on the Mac. Nothing should cross the network for
 * that, because most copies are never pasted anywhere — and if one is pasted on
 * the Mac itself, the bytes were never needed on Windows at all. So the client
 * *declares* the file to Crate at copy time and sends nothing, and what goes on
 * the Windows clipboard is a promise: a name, a size, and a stream that asks
 * for bytes the first time something reads it.
 *
 * Windows has a shape for exactly this. A virtual file is `CF_HDROP`'s
 * counterpart: a `FILEGROUPDESCRIPTORW` naming and sizing the file, and
 * `CFSTR_FILECONTENTS` served as `TYMED_ISTREAM`. Explorer's copy engine
 * understands it natively — it is how attachments are dragged out of Outlook and
 * files out of a zip — which means the paste gets Explorer's own progress
 * dialog, its own cancel button, and its own error reporting, for free. Nothing
 * here draws any UI.
 *
 * ### Two apartments, and which one serves what
 *
 * `OleSetClipboard` requires a single-threaded apartment, and a cross-process
 * caller reaching an STA object is dispatched **by that thread's message pump**.
 * So a promise owns an STA thread, and that thread lives exactly as long as the
 * promise is reachable: it retires once the clipboard has moved on and nobody
 * outside holds a reference. The common case is one at a time. Sharing it with
 * anything that must stay responsive — the window that observes copies, above
 * all — is what that separation is for.
 *
 * The **streams do not live there**, and that is not a detail. `IStream::Read`
 * blocks while the range it needs crosses the network and pumps nothing while it
 * does, so a stream whose stub sat in the STA made that apartment dead for the
 * length of a paste. One file hid it: Explorer takes the descriptor and the one
 * stream before the first blocking read and never returns. Several did not, and
 * the freeze was Explorer's own UI thread waiting in a pump that was not
 * running, because a multi-entry paste has to come back for
 * `GetData(lindex = k + 1)`.
 *
 * So a stream is created and marshalled on a thread in the multi-threaded
 * apartment instead. An object is dispatched by the apartment it was marshalled
 * from, and an MTA stub is served by COM's own RPC thread pool, concurrently,
 * with no message pump in the path. A free-threaded marshaler is a different
 * thing and would not have done it: it hands back the raw pointer only for
 * `MSHCTX_INPROC` and falls through to the standard marshaler out of process,
 * which builds the stub in the calling apartment — the STA again.
 *
 * The consequence to keep in mind when touching `crate_stream_t`: its methods
 * really can run at the same time on different threads now. `lock` is what makes
 * that safe, and `CopyTo` holds it across the whole copy rather than per chunk.
 */
#pragma once

#ifdef _WIN32

  // standard includes
  #include <cstdint>
  #include <functional>
  #include <string>
  #include <vector>

  // platform includes
  // clang-format off
  #include <winsock2.h>
  #include <windows.h>
  // clang-format on

namespace platf::clipboard {

  /**
   * @brief What the host says about a transfer's progress.
   */
  struct fetch_answer_t {
    /// False means stop: the session ended, or the transfer failed and was
    /// discarded. A stream that gets this fails its read rather than waiting.
    bool ok = false;
    std::string path;  ///< Absolute path of the staged file, readable now.
    std::uint64_t size = 0;  ///< The transfer's total size.
    /// Bytes readable from the start with no gap. Ranges land out of order, so
    /// this is a contiguous watermark and not a count.
    std::uint64_t available = 0;
    /// Whether the transfer is finished **and its hash agreed**.
    ///
    /// Until this is true, `available` is a promise about bytes that have
    /// arrived and not about bytes that are correct. A stream that stopped asking
    /// once it had enough would serve a file whose commit later failed its hash
    /// and was discarded — in full, and as though nothing were wrong.
    bool complete = false;
  };

  /**
   * @brief Asks the host for a transfer's progress, waiting briefly for it.
   *
   * The seam that keeps this file out of the IPC layer, exactly as `publish_fn`
   * does for the other direction. In the satellite this is one round trip over
   * the pipe; the host answers it by nudging Crate to pull and then waiting a
   * fraction of a second for a range to land.
   *
   * Called from whichever thread is serving a paste, so an implementation must
   * be safe to call from several at once.
   *
   * @param transfer The Crate transfer id.
   * @param need How many bytes from the start the caller is waiting for.
   */
  using fetch_fn = std::function<fetch_answer_t(const std::string &transfer, std::uint64_t need)>;

  /** @brief Installs the way promises ask for bytes. Call before publishing. */
  void set_fetcher(fetch_fn fetch);

  /**
   * @brief One item in a promise: a file to be fetched, or a directory to create.
   */
  struct promise_entry_t {
    /// The Crate transfer carrying this entry. Empty for a directory, which has
    /// no bytes at all — Explorer creates it from the attribute flag alone.
    std::string transfer;
    /// Relative to the promised root, and **backslash-separated**: that is what
    /// `FILEDESCRIPTORW::cFileName` means for a tree, and it is how Explorer
    /// reconstructs the nesting.
    std::wstring path;
    std::uint64_t size = 0;
    bool directory = false;
  };

  /**
   * @brief Puts a promise for one Crate transfer or folder on the clipboard.
   *
   * `entries` is ordered, and the order **is** the contract: a
   * `FILEGROUPDESCRIPTORW` is a list and `CFSTR_FILECONTENTS` is asked for by
   * `lindex` into it, so entry *n* here is what index *n* will fetch. A single
   * file is one entry whose path has no separators, which is byte-identical to
   * what a lone file produced before folders existed.
   *
   * Blocks only for the `OleSetClipboard` itself, which is a few allocations
   * and no network. Must be called from a thread that is not already an MTA;
   * the promise's own thread is the one that ends up in an STA, not this one.
   *
   * @param sequence Set to the clipboard sequence number the publish produced,
   *        so the caller can recognise and ignore the change notification its
   *        own write is about to cause.
   * @return Whether Windows took it.
   */
  bool publish_promise(std::vector<promise_entry_t> entries, DWORD &sequence);

  /**
   * @brief Drops any promise this process still owns.
   *
   * Called when the stream ends. A promise outliving its session is a file
   * nobody can ever fetch: the transfer went with the session, so pasting it
   * would fail after Explorer had already opened a progress dialog. Emptying
   * the clipboard says so up front.
   *
   * Does nothing if something else has since taken the clipboard.
   */
  void retire_promises();

}  // namespace platf::clipboard

#endif
