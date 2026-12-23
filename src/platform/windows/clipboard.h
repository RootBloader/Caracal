/**
 * @file src/platform/windows/clipboard.h
 * @brief Windows clipboard ownership for the streamed desktop session.
 *
 * The clipboard is owned by a window, and clipboard calls must run on that
 * window's own thread. This code is the same in both processes that can own
 * one; what differs is where a copy is published to, which is the seam
 * `set_publisher` provides.
 *
 * ### Who owns the clipboard, and why it is not the host
 *
 * It used to be the host's hidden `session_monitor` window. That window is in
 * the right session and the right window station, and it can read plain text
 * and write anything — but the host runs as **SYSTEM** and Explorer runs as the
 * logged-in user. A file copy is published through `OleSetClipboard`, which
 * leaves only a private `DataObject` marker on the Win32 clipboard and keeps
 * the real formats inside a COM object. Reading that means `OleGetClipboard`,
 * which has to marshal Explorer's `IDataObject` across a user boundary SYSTEM
 * cannot cross: the call succeeds and hands back an object advertising no
 * formats at all, which is indistinguishable from an empty clipboard.
 *
 * Measured:
 *
 * ```
 * Clipboard window: session=1 station=WinSta0 desktop=Default user=SYSTEM
 * Clipboard change: hdrop=0 unicodetext=0
 * Clipboard change offered: DataObject
 * Clipboard holds no single file this build can read (0x8004006A); it offers: nothing
 * ```
 *
 * Impersonating the user on the reading thread does not fix it — COM does not
 * use a thread's impersonation token for outgoing calls unless cloaking was
 * enabled before COM security was locked in for the process.
 *
 * So the owner is the `Caracal.exe --ui` satellite, which already runs as the
 * logged-in user in whichever session they are actually looking at, and already
 * has a pipe to the host.
 *
 * Everything here happens on the owning window's thread. Callers reach it only
 * by posting messages, so none of them can be blocked by a clipboard another
 * process is holding open.
 */
#pragma once

#ifdef _WIN32

  // standard includes
  #include <cstdint>
  #include <functional>
  #include <string>

  // platform includes
  // winsock2.h before windows.h, the same order foreground_app.h uses. This
  // header is reached from translation units that also pull in Boost.Asio, and
  // windows.h drags in the original winsock.h if it gets there first.
  // clang-format off
  #include <winsock2.h>
  #include <windows.h>
  // clang-format on

namespace platf::clipboard {

  /**
   * @brief Where a copy noticed here is sent.
   *
   * One line of JSON: `{"kind":"text","text":"..."}`,
   * `{"kind":"file","paths":["..."]}`, or
   * `{"kind":"rich","representations":[{"uti","path","size"}]}` with each
   * representation in a file of its own. In the satellite this goes over the pipe to
   * the host; a test or a future in-process owner can hand it straight to the
   * broker instead. Keeping it a callback is what stops this file from having
   * to know which process it is in.
   */
  using publish_fn = std::function<void(const std::string &json_utf8)>;

  /** @brief Install the destination for copies noticed here. */
  void set_publisher(publish_fn publish);

  /**
   * @brief Hand a window with a message pump to the clipboard code.
   *
   * Pass nullptr as the window goes away. Does not install the broker's
   * platform handlers: the process that owns the clipboard is not necessarily
   * the process that owns the broker, so those are wired separately.
   */
  void attach_window(HWND window);

  /**
   * @brief Start or stop observing, from any thread.
   *
   * Posts to the window's thread and returns. Called by the satellite when the
   * host says a stream has opened or closed.
   */
  void set_observing(bool observing);

  /**
   * @brief Put text or a file on the clipboard, from any thread.
   *
   * Posts to the window's thread and returns; `done` runs there once Windows
   * has taken it or the retries have run out.
   */
  void write_text(std::string utf8, std::function<void(bool)> done);

  /**
   * @brief Put a file the client has only *declared* on the clipboard.
   *
   * The lazy Mac-to-Windows paste. Nothing has crossed the network at this
   * point: what goes on the clipboard is a virtual file that fetches the
   * transfer the first time somebody reads it, so `done(true)` means the
   * clipboard holds the file, not that its bytes are here.
   *
   * See `clipboard_promise.h` for what that costs and why it is shaped this way.
   */
  void write_promise(std::string promise_json, std::function<void(bool)> done);

  /**
   * @brief Put an image or styled text from the client on the clipboard.
   *
   * `rich_json` is `{"representations":[{"uti","path"}]}`, each path a file in
   * the host's store that this process reads. Every format Windows has a
   * counterpart for goes on in one write; `done(false)` means none did.
   */
  void write_rich(std::string rich_json, std::function<void(bool)> done);

  /**
   * @brief Offer a window message to the clipboard code.
   *
   * Call this first from the session monitor's window procedure. Returns true
   * when the message belonged here, in which case `result` is what the window
   * procedure should return.
   */
  bool handle_message(HWND window, UINT message, WPARAM wparam, LPARAM lparam, LRESULT &result);

}  // namespace platf::clipboard

#endif
