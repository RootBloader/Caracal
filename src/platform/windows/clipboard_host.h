/**
 * @file src/platform/windows/clipboard_host.h
 * @brief The host's half of a clipboard the satellite owns.
 *
 * The clipboard itself lives in `Caracal.exe --ui`, because that process runs
 * as the logged-in user and this one runs as SYSTEM, which cannot marshal
 * Explorer's OLE data object and so cannot see a copied file at all. See
 * `src/platform/windows/clipboard.h` for the measurement.
 *
 * What stays here is everything the satellite has no business knowing: the
 * broker, its sequence, Crate, and the stream those belong to. This file is the
 * join between them, and it is deliberately the only place that knows a pipe is
 * involved.
 */
#pragma once

#ifdef _WIN32

  // standard includes
  #include <string>

namespace platf::clipboard_host {

  /**
   * @brief Installs the broker's platform handlers.
   *
   * From here on `clipboard::start_session` asks the satellite to observe and
   * `clipboard::upload_text` asks it to write, both over the existing pipe.
   * Called once at startup.
   */
  void install();

  /**
   * @brief Tells this file a satellite just attached.
   *
   * The satellite is told whether to observe the clipboard, from the session
   * that is running now. If a stream is already under way it is asked to start,
   * because the request made when the stream began went to a pipe nobody was on.
   * If none is, a satellite that outlived a host restart is told to stop.
   */
  void satellite_attached();

  /**
   * @brief Tells this file the satellite's pipe closed.
   *
   * Every clipboard write it was still holding open is failed, so the upload
   * behind each one answers its client now rather than at the end of the
   * stream.
   */
  void satellite_detached();

  /**
   * @brief Handles one message the satellite sent up.
   *
   * Four shapes, all of them one line of JSON:
   *
   * ```json
   * {"kind":"text","text":"..."}
   * {"kind":"file","path":"C:\\Users\\user\\Desktop\\report.pdf"}
   * {"kind":"write_result","id":7,"ok":true}
   * {"kind":"crate_fetch","transfer":"c-3","need":8388608}
   * ```
   *
   * A copy is published into the broker; a file is offered to Crate first,
   * because the client fetches the bytes itself and the item only names the
   * transfer. A write result completes the upload the host is still holding
   * open, which is what makes an upload's HTTP response an apply
   * acknowledgement rather than a receipt for having asked.
   *
   * A fetch is the other direction of the same idea: a promise on the Windows
   * clipboard has been read, and its stream is asking how far it may go. That is
   * also what turns the read into a request the client can see, since Crate
   * lives here and the satellite has no idea a transfer exists until it is
   * asked for. It answers `{"ok":true,"path":...,"size":N,"available":N}` — the
   * bytes themselves never come through here.
   *
   * @return A JSON reply for the caller, or an empty string.
   */
  std::string handle_from_satellite(const std::string &json_utf8);

}  // namespace platf::clipboard_host

#endif
