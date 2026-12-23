/**
 * @file src/platform/windows/clipboard.cpp
 * @brief Windows clipboard ownership for the streamed desktop session.
 */
#ifdef _WIN32

  // local includes
  #include "clipboard.h"

  #include "clipboard_formats.h"
  #include "clipboard_promise.h"

  // DROPFILES and DragQueryFileW, for the CF_HDROP half.
  #include <shlobj.h>

  // lib includes
  #include <nlohmann/json.hpp>

  #include "src/clipboard.h"
  #include "src/logging.h"
  #include "src/utility.h"
  #include "utf_utils.h"

  // standard includes
  #include <algorithm>
  #include <atomic>
  #include <cstring>
  #include <deque>
  #include <filesystem>
  #include <fstream>
  #include <functional>
  #include <memory>
  #include <optional>
  #include <string>
  #include <utility>
  #include <vector>

using namespace std::literals;

namespace platf::clipboard {

  namespace {

    /// Begin observing. Posted by the broker when a stream starts.
    constexpr UINT WM_CARACAL_CLIPBOARD_BEGIN = WM_APP + 0x40;
    /// Stop observing. Posted by the broker when the stream ends.
    constexpr UINT WM_CARACAL_CLIPBOARD_END = WM_APP + 0x41;
    /// Write client text. lparam is an owned `write_request_t *`.
    constexpr UINT WM_CARACAL_CLIPBOARD_WRITE = WM_APP + 0x42;

    /// Retry timers. Another process can hold the clipboard open for a moment
    /// after a copy; the answer is to come back shortly, on this thread, rather
    /// than to spin or to make a stream thread wait.
    constexpr UINT_PTR TIMER_READ = 1;
    constexpr UINT_PTR TIMER_WRITE = 2;
    constexpr UINT RETRY_INTERVAL_MS = 30;
    constexpr int MAX_ATTEMPTS = 12;  ///< About 360 ms of trying.

    /// What a queued write is asking for.
    ///
    /// There is no `file`. A `CF_HDROP` write of an absolute path was the eager
    /// path: the client uploaded a whole file first and this put the result on
    /// the clipboard. That path is gone in both directions — a client-copied
    /// file is now a promise, and its bytes cross only if somebody pastes — and
    /// the writer went with it rather than being left as an unreachable
    /// fallback. A fallback nothing calls is a fallback nobody has tested.
    enum class write_kind_e {
      text,
      promise,
      rich  ///< An image or styled text: several formats in one write.
    };

    struct write_request_t {
      write_kind_e kind = write_kind_e::text;
      /// The text, or — for a promise — the whole promise object as JSON.
      ///
      /// One field, deliberately. There used to be `name` and `size` beside it,
      /// filled by the IPC layer from a payload it had parsed itself, and that
      /// split is what let the two ends drift: a promise grew entries, the
      /// parser here started expecting the object, and the sender was still
      /// handing over three scalars. Nothing carries part of a promise now.
      std::string utf8;
      std::function<void(bool)> done;
      int attempts = 0;
      /// A rich write's formats, read and converted on the first attempt, so a
      /// busy clipboard's retries do not decode the image again.
      std::vector<std::pair<UINT, std::string>> formats;
      bool prepared = false;
    };

    /// Written on the window's thread, read on the HTTPS and broker threads to
    /// post messages. Atomic because those are different threads.
    std::atomic<HWND> clipboard_window {nullptr};

    /// Whether the host last asked for the clipboard to be observed. The pipe's
    /// reader thread starts before the window exists, and the host sends its
    /// request the moment this process attaches, so the request can arrive with
    /// nowhere to post it. It is kept here and acted on when the window shows up.
    std::atomic<bool> observing_wanted {false};

    // Everything below is touched only on the window's own thread, which is
    // what makes it lock-free.
    ::platf::clipboard::publish_fn publisher;

    /// Sends one copy wherever the owning process wants it.
    void publish(const nlohmann::json &item) {
      if (publisher) {
        publisher(item.dump());
      }
    }

    bool listening = false;
    std::optional<DWORD> suppressed_sequence;
    /// What the last apply wrote, and how long an echo of it is still
    /// plausible. See the WM_CLIPBOARDUPDATE handler.
    std::string last_written_text;
    ULONGLONG echo_window_ends = 0;
    /// The last copied paths published. A notification carrying the same paths
    /// is Clipboard History or a viewer re-setting the clipboard, not a new
    /// copy; see `try_read_file`. Cleared by anything else reaching the
    /// clipboard, so copying a file, then text, then the same file again sends
    /// it again.
    std::string last_read_path;
    std::deque<std::unique_ptr<write_request_t>> pending_writes;
    int read_attempts = 0;

    /// How long after an apply a second, sequence-mismatched notification
    /// carrying the identical text is still treated as an echo. Clipboard
    /// History re-sets the clipboard within a frame or two of the original
    /// write; a person copying the same words again takes seconds.
    constexpr ULONGLONG ECHO_WINDOW_MS = 400;
    /// The same, for a rich write. Matched on time alone: comparing an image
    /// with the one written would mean reading it back, and nobody copies a
    /// second image within 400 ms of a paste.
    ULONGLONG rich_echo_window_ends = 0;

    /// The formats a rich copy maps to. Registered by name, which returns the
    /// same number for the same name in every process of the session.
    UINT png_format() {
      static const UINT format = RegisterClipboardFormatW(L"PNG");
      return format;
    }

    UINT jfif_format() {
      static const UINT format = RegisterClipboardFormatW(L"JFIF");
      return format;
    }

    UINT html_format() {
      static const UINT format = RegisterClipboardFormatW(L"HTML Format");
      return format;
    }

    UINT rtf_format() {
      static const UINT format = RegisterClipboardFormatW(L"Rich Text Format");
      return format;
    }

    /// Where this process leaves a rich copy's representations for the host to
    /// take. Under the person's own profile; the host, as SYSTEM, can read it.
    std::filesystem::path rich_handoff_folder() {
      std::filesystem::path folder;
      PWSTR local = nullptr;
      if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
        folder = std::filesystem::path {local} / L"Caracal" / L"clipboard";
      }
      CoTaskMemFree(local);
      return folder;
    }

    enum class attempt_e {
      ok,  ///< Done.
      retry,  ///< The clipboard was busy. Come back shortly.
      failed  ///< Not going to work however long we wait.
    };

    /**
     * @brief What one OLE clipboard read found.
     */
    struct ole_read_t {
      HRESULT initialised = S_OK;
      HRESULT got = S_OK;
      HRESULT queried = S_OK;
      /// Every path on the clipboard, in the order Explorer listed them. More
      /// than one is an ordinary selection, not an error — it used to be
      /// refused with "multiple files (2)", which named the problem and did
      /// nothing about it.
      std::vector<std::wstring> paths;
      std::string offered;
    };

    /**
     * @brief Reads the OLE clipboard, on a thread guaranteed to be an STA.
     *
     * Explorer publishes a file copy through `OleSetClipboard`, which leaves
     * only a private "DataObject" marker on the Win32 clipboard and keeps the
     * real formats inside a COM object. `IsClipboardFormatAvailable(CF_HDROP)`
     * therefore reports nothing, and the only way in is `OleGetClipboard`.
     *
     * That call needs a single-threaded apartment. Calling `OleInitialize` on
     * the clipboard window's own thread is not enough: if something already put
     * that thread in a multithreaded apartment, `OleInitialize` answers
     * `RPC_E_CHANGED_MODE` and `OleGetClipboard` then returns an object with no
     * formats at all - measured, and it looks exactly like an empty clipboard.
     * A thread of our own removes the question.
     *
     * It is a fresh thread per read rather than a standing one because a
     * clipboard change is rare and a joined thread cannot outlive the session.
     */
    DWORD WINAPI ole_read_worker(LPVOID parameter) {
      // The worker holds its own reference. A read that outlives the caller's
      // five-second wait finishes into memory that is still alive, instead of
      // into the stack frame of a function that has already returned.
      const std::unique_ptr<std::shared_ptr<ole_read_t>> handoff {
        static_cast<std::shared_ptr<ole_read_t> *>(parameter)
      };
      auto *result = handoff->get();

      result->initialised = OleInitialize(nullptr);
      if (FAILED(result->initialised)) {
        return 0;
      }

      IDataObject *data = nullptr;
      result->got = OleGetClipboard(&data);
      if (SUCCEEDED(result->got) && data) {
        FORMATETC format = {CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        result->queried = data->QueryGetData(&format);
        if (result->queried == S_OK) {
          STGMEDIUM medium = {};
          if (SUCCEEDED(data->GetData(&format, &medium))) {
            auto drop = static_cast<HDROP>(GlobalLock(medium.hGlobal));
            if (drop) {
              const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
              for (UINT i = 0; i < count; i++) {
                const UINT length = DragQueryFileW(drop, i, nullptr, 0);
                std::wstring one;
                one.resize(length);
                if (DragQueryFileW(drop, i, one.data(), length + 1) != 0) {
                  result->paths.push_back(std::move(one));
                }
              }
              GlobalUnlock(medium.hGlobal);
            }
            ReleaseStgMedium(&medium);
          }
        } else {
          // Name what it does offer, so a refusal is never just a number.
          IEnumFORMATETC *formats = nullptr;
          if (SUCCEEDED(data->EnumFormatEtc(DATADIR_GET, &formats)) && formats) {
            FORMATETC entry;
            int seen = 0;
            while (formats->Next(1, &entry, nullptr) == S_OK && seen < 32) {
              wchar_t name[128] = L"";
              if (GetClipboardFormatNameW(entry.cfFormat, name, 128) > 0) {
                result->offered += utf_utils::to_utf8(name);
              } else {
                result->offered += "#" + std::to_string(entry.cfFormat);
              }
              result->offered += "/tymed" + std::to_string(entry.tymed) + " ";
              if (entry.ptd) {
                CoTaskMemFree(entry.ptd);
              }
              seen++;
            }
            formats->Release();
          }
        }
      }
      if (data) {
        data->Release();
      }
      OleUninitialize();
      return 0;
    }

    /** @brief Runs one OLE clipboard read and waits for it. */
    ole_read_t read_ole_clipboard() {
      auto shared = std::make_shared<ole_read_t>();
      auto *handoff = new std::shared_ptr<ole_read_t>(shared);
      HANDLE thread = CreateThread(nullptr, 0, ole_read_worker, handoff, 0, nullptr);
      if (!thread) {
        delete handoff;
        return {};
      }
      // Bounded: an unreachable clipboard owner must not wedge the window's
      // message pump. Five seconds is far longer than any healthy read.
      //
      // A read that times out is abandoned, not read: the worker may still be
      // writing into the result, so this answers with a failure of its own and
      // leaves the worker's copy to it.
      if (WaitForSingleObject(thread, 5000) != WAIT_OBJECT_0) {
        BOOST_LOG(warning) << "OLE clipboard read did not finish in time"sv;
        CloseHandle(thread);
        ole_read_t abandoned;
        abandoned.got = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        return abandoned;
      }
      CloseHandle(thread);
      return *shared;
    }

    /**
     * @brief Read CF_HDROP and publish the copied paths.
     *
     * Every path of a selection travels, files and folders alike. The host
     * offers them to Crate; the client fetches the bytes itself only when
     * somebody pastes, so this publishes in constant time whatever the size.
     */
    attempt_e try_read_file(HWND window) {
      (void) window;
      const auto read = read_ole_clipboard();
      if (FAILED(read.initialised)) {
        BOOST_LOG(warning) << "Could not enter an STA to read the clipboard: 0x"sv
                           << util::hex(read.initialised).to_string_view();
        return attempt_e::ok;
      }
      if (FAILED(read.got)) {
        BOOST_LOG(info) << "OleGetClipboard failed: 0x"sv
                        << util::hex(read.got).to_string_view();
        return attempt_e::ok;
      }
      if (read.paths.empty()) {
        BOOST_LOG(info) << "Clipboard holds nothing this build can read (0x"sv
                        << util::hex(read.queried).to_string_view() << "); it offers: "sv
                        << (read.offered.empty() ? std::string {"nothing"} : read.offered);
        return attempt_e::ok;
      }

      nlohmann::json listed = nlohmann::json::array();
      std::string joined;
      for (const auto &wide : read.paths) {
        auto one = utf_utils::to_utf8(wide);
        if (one.empty()) {
          BOOST_LOG(warning) << "Clipboard could not read a copied path as UTF-8"sv;
          continue;
        }
        joined += one;
        joined.push_back('\0');
        listed.push_back(std::move(one));
      }
      if (listed.empty()) {
        return attempt_e::ok;
      }
      const auto &utf8_path = joined;
      // The same echo window text already has, and a folder needs it more.
      // Windows Clipboard History reopens and re-sets the clipboard after a
      // copy, so one Command-C produces several notifications — and the host
      // answers each by *walking the whole tree*. Measured: one copy of a large
      // folder walked four times in twelve seconds, each walk registering a
      // transfer per file.
      //
      // Matched on the path rather than the sequence, because these
      // notifications carry sequence numbers our own write never produced. A
      // person copying the same folder again seconds later gets one walk, which
      // is the behaviour that matters; copying it again a minute later gets a
      // fresh one.
      // No time window. The same paths are the same copy, however long ago —
      // and re-reading them is not free: the host answers by *walking the whole
      // tree* and registering a transfer per file.
      //
      // Measured: a 9,841-entry folder re-offered every 850 ms, slipping past a
      // 400 ms window every time, until the set counter reached **254,944**.
      // Something re-sets the Windows clipboard steadily — Clipboard History,
      // or a viewer polling it — and each notification looked new because it
      // arrived after the window closed.
      //
      // Skipping a genuine second copy of the same folder costs nothing: it is
      // already the clipboard's contents, and the other side already has it.
      // Copying something *else* resets this, which is the case that matters.
      if (utf8_path == last_read_path) {
        return attempt_e::ok;
      }
      last_read_path = utf8_path;

      // Only the paths travel. Offering them to Crate is the host's job: this
      // process is the logged-in user and owns the clipboard, and the host owns
      // the broker, the transfers and the stream they belong to.
      //
      // Always an array, even for one. Selecting two files is an ordinary thing
      // to do and used to be refused outright — "multiple files (2)", which named
      // the situation and then discarded it.
      BOOST_LOG(debug) << "Clipboard read "sv << listed.size() << " copied item(s)"sv;
      publish(nlohmann::json {{"kind", "file"}, {"paths", std::move(listed)}});
      return attempt_e::ok;
    }

    /// Whether the clipboard holds more than text: an image, styled text, or a
    /// piece of a web page.
    bool offers_rich() {
      return IsClipboardFormatAvailable(png_format()) || IsClipboardFormatAvailable(CF_DIB) ||
             IsClipboardFormatAvailable(html_format()) || IsClipboardFormatAvailable(rtf_format());
    }

    /// One format's bytes, whole. The clipboard must be open.
    bool read_format(UINT format, std::string &out) {
      HANDLE handle = GetClipboardData(format);
      if (!handle) {
        return false;
      }
      const auto size = GlobalSize(handle);
      const auto *data = static_cast<const char *>(GlobalLock(handle));
      if (!data) {
        return false;
      }
      out.assign(data, size);
      GlobalUnlock(handle);
      return true;
    }

    /// Text formats are null-terminated inside a block that is rounded up.
    void trim_at_null(std::string &bytes) {
      const auto end = bytes.find('\0');
      if (end != std::string::npos) {
        bytes.resize(end);
      }
    }

    /**
     * @brief Read an image or styled text and publish every representation.
     *
     * Each one travels as the Mac names it: PNG (a bitmap is converted, since
     * nothing on a Mac reads one), HTML without the Windows header, RTF, and
     * the plain text beside them for applications that take only text. They
     * are written to files for the host, because a pipe frame cannot carry an
     * image, and deleted once the host has taken its copy.
     */
    attempt_e try_read_rich(HWND window) {
      if (GetTickCount64() < rich_echo_window_ends) {
        rich_echo_window_ends = 0;
        return attempt_e::ok;
      }

      std::string png;
      std::string dib;
      std::string html_block;
      std::string rtf;
      std::string text_block;
      if (!OpenClipboard(window)) {
        return attempt_e::retry;
      }
      if (IsClipboardFormatAvailable(png_format())) {
        read_format(png_format(), png);
      }
      if (png.empty() && IsClipboardFormatAvailable(CF_DIB)) {
        read_format(CF_DIB, dib);
      }
      if (IsClipboardFormatAvailable(html_format())) {
        read_format(html_format(), html_block);
      }
      if (IsClipboardFormatAvailable(rtf_format())) {
        read_format(rtf_format(), rtf);
      }
      if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        read_format(CF_UNICODETEXT, text_block);
      }
      CloseClipboard();

      // Converted after the clipboard is closed. Holding it open while an image
      // is encoded would stall every other application's copy and paste.
      if (png.empty() && !dib.empty() && !platf::clipboard_formats::png_from_dib(dib, png)) {
        BOOST_LOG(warning) << "Clipboard: a copied bitmap could not be converted to PNG"sv;
      }
      std::string html;
      if (!html_block.empty() && !::clipboard::html_from_cf_html(html_block, html)) {
        BOOST_LOG(warning) << "Clipboard: copied HTML had no usable header; left out"sv;
        html.clear();
      }
      // Word and Outlook name their pictures by temporary path, and those
      // files mean nothing anywhere else. Read now, while they exist.
      if (!html.empty()) {
        const auto inlined = platf::clipboard_formats::inline_local_images(html, ::clipboard::MAX_RICH_BYTES / 2);
        if (inlined > 0) {
          BOOST_LOG(info) << "Clipboard: "sv << inlined << " picture(s) from local files put inside the copied HTML"sv;
        }
      }
      trim_at_null(rtf);
      std::string text;
      if (text_block.size() >= sizeof(wchar_t)) {
        const auto *wide = reinterpret_cast<const wchar_t *>(text_block.data());
        const auto capacity = text_block.size() / sizeof(wchar_t);
        std::size_t length = 0;
        while (length < capacity && wide[length] != L'\0') {
          ++length;
        }
        text = utf_utils::to_utf8(std::wstring {wide, length});
      }

      // Richest first. Which one an application takes is its own choice.
      std::vector<std::pair<std::string, std::string *>> found;
      if (!png.empty()) {
        found.emplace_back("public.png", &png);
      }
      if (!html.empty()) {
        found.emplace_back("public.html", &html);
      }
      if (!rtf.empty()) {
        found.emplace_back("public.rtf", &rtf);
      }
      if (!text.empty()) {
        found.emplace_back("public.utf8-plain-text", &text);
      }

      // Over the limit, the largest goes until it fits. That is nearly always
      // the image, and the text beside it still travels.
      std::uint64_t total = 0;
      for (const auto &one : found) {
        total += one.second->size();
      }
      while (total > ::clipboard::MAX_RICH_BYTES && !found.empty()) {
        const auto largest = std::max_element(found.begin(), found.end(), [](const auto &a, const auto &b) {
          return a.second->size() < b.second->size();
        });
        BOOST_LOG(info) << "Clipboard: "sv << largest->first << " of "sv << largest->second->size()
                        << " bytes is over the limit for one copy; left out"sv;
        total -= largest->second->size();
        found.erase(largest);
      }

      const bool rich = std::any_of(found.begin(), found.end(), [](const auto &one) {
        return one.first != "public.utf8-plain-text";
      });
      if (!rich) {
        // Nothing richer survived. Plain text, if there is any, still travels
        // as the ordinary text item it is.
        if (!text.empty()) {
          publish(nlohmann::json {{"kind", "text"}, {"text", text}});
          last_read_path.clear();
        } else {
          BOOST_LOG(info) << "Clipboard: nothing in this copy could travel"sv;
        }
        return attempt_e::ok;
      }

      const auto folder = rich_handoff_folder();
      std::error_code code;
      if (folder.empty() || (std::filesystem::create_directories(folder, code), code)) {
        BOOST_LOG(warning) << "Clipboard: nowhere to put a copied image for the host"sv;
        return attempt_e::failed;
      }
      static std::uint64_t counter = 0;
      const auto stem = "copy-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++counter) + "-";
      nlohmann::json listed = nlohmann::json::array();
      std::vector<std::filesystem::path> written;
      for (std::size_t i = 0; i < found.size(); i++) {
        const auto path = folder / (stem + std::to_string(i));
        std::ofstream file {path, std::ios::binary | std::ios::trunc};
        file.write(found[i].second->data(), static_cast<std::streamsize>(found[i].second->size()));
        file.close();
        if (!file) {
          std::filesystem::remove(path, code);
          continue;
        }
        written.push_back(path);
        listed.push_back({{"uti", found[i].first},
                          {"path", ::clipboard::utf8_from_path(path)},
                          {"size", found[i].second->size()}});
      }
      if (!listed.empty()) {
        BOOST_LOG(debug) << "Clipboard read a rich copy in "sv << listed.size() << " representation(s)"sv;
        // Synchronous: the host has its own copy of every file by the time
        // this returns.
        publish(nlohmann::json {{"kind", "rich"}, {"representations", std::move(listed)}});
      }
      for (const auto &path : written) {
        std::filesystem::remove(path, code);
      }
      last_read_path.clear();
      return attempt_e::ok;
    }

    /**
     * @brief Read CF_UNICODETEXT and publish it as a host item.
     */
    attempt_e try_read(HWND window) {
      // What the clipboard is actually offering. Several of the paths below
      // return quietly, and without this a copy that never travelled looked
      // identical to a clipboard that was never read at all.
      BOOST_LOG(debug) << "Clipboard change: hdrop="sv << IsClipboardFormatAvailable(CF_HDROP)
                       << " unicodetext="sv << IsClipboardFormatAvailable(CF_UNICODETEXT);

      // Files are asked about first, and that order is the whole of it.
      // Copying a file in Explorer puts CF_UNICODETEXT on the clipboard as well
      // as CF_HDROP - the text being the name - so checking text first
      // published the filename as a string and the file itself never travelled.
      // The client half had the same bug in the same shape.
      if (IsClipboardFormatAvailable(CF_HDROP)) {
        return try_read_file(window);
      }

      // Then anything richer than text. An image or a styled paragraph also
      // offers plain text, and asking about text first sent only the words.
      if (offers_rich()) {
        return try_read_rich(window);
      }

      if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        // A private format. Ignored, and deliberately not turned into an empty
        // item: clearing the client's clipboard because somebody copied one of
        // these here would lose what they still wanted.
        //
        // Name every format that *is* there. Checking two formats and finding
        // neither says nothing about what the copy actually was: an Explorer
        // file copy, for one, does not always advertise CF_HDROP.
        if (OpenClipboard(window)) {
          std::string offered;
          UINT format = 0;
          while ((format = EnumClipboardFormats(format)) != 0) {
            wchar_t name[128] = L"";
            if (GetClipboardFormatNameW(format, name, 128) > 0) {
              offered += utf_utils::to_utf8(name);
            } else {
              offered += "#" + std::to_string(format);
            }
            offered += " ";
          }
          CloseClipboard();
          BOOST_LOG(debug) << "Clipboard change offered: "sv << offered;
        }
        // Not text, and no raw CF_HDROP. It may still be a file: Explorer
        // publishes one through OLE and leaves only a private marker on the
        // Win32 clipboard. Gating this on recognising that marker by name was
        // itself a failure point - the id RegisterClipboardFormat returns did
        // not match the one on the clipboard - so the read is simply attempted
        // and reports what it found.
        return try_read_file(window);
      }

      if (!OpenClipboard(window)) {
        return attempt_e::retry;
      }

      std::wstring wide;
      {
        HANDLE handle = GetClipboardData(CF_UNICODETEXT);
        if (!handle) {
          CloseClipboard();
          return attempt_e::retry;
        }
        auto *data = static_cast<const wchar_t *>(GlobalLock(handle));
        if (!data) {
          CloseClipboard();
          return attempt_e::retry;
        }
        const auto bytes = GlobalSize(handle);
        // The block is null-terminated. Measure inside it rather than trusting
        // the allocation size, which is rounded up.
        const auto capacity = bytes / sizeof(wchar_t);
        std::size_t length = 0;
        while (length < capacity && data[length] != L'\0') {
          ++length;
        }
        wide.assign(data, length);
        GlobalUnlock(handle);
      }
      CloseClipboard();

      std::string utf8;
      if (!wide.empty()) {
        // Strict. `to_utf8` uses WC_ERR_INVALID_CHARS, so an unpaired surrogate
        // is refused rather than replaced. Nothing else touches the bytes: tabs,
        // newlines, and CR/LF/CRLF cross exactly as Windows stored them.
        utf8 = utf_utils::to_utf8(wide);
        if (utf8.empty()) {
          BOOST_LOG(warning) << "Clipboard text was not valid UTF-16; not shared"sv;
          return attempt_e::failed;
        }
      }

      // Windows 10 and 11's Clipboard History service reopens and re-sets the
      // clipboard immediately after a change, which bumps the sequence number a
      // second time and produces a second notification our own write's sequence
      // no longer matches. Publishing that would hand the client back the text
      // it had just sent us. The window is deliberately short and the text has
      // to be identical, so somebody copying the same words again a second
      // later still publishes a new item, which is the behavior that matters.
      if (GetTickCount64() < echo_window_ends && utf8 == last_written_text) {
        echo_window_ends = 0;
        return attempt_e::ok;
      }

      // An empty clipboard is a real state and travels as an empty item.
      publish(nlohmann::json {{"kind", "text"}, {"text", utf8}});
      // Something other than the last copied files is the clipboard now, so a
      // later copy of those same files is a new copy and must travel again.
      last_read_path.clear();
      return attempt_e::ok;
    }

    /**
     * @brief Publish a promise for a Crate transfer.
     *
     * Nothing here touches the Win32 clipboard: a virtual file goes on through
     * `OleSetClipboard`, which is a different mechanism with a different owner —
     * a thread of the promise's own, for the reasons in `clipboard_promise.h`.
     * What comes back is the sequence number that publish produced, which is
     * suppressed exactly as the other two writes suppress theirs.
     *
     * Never retries. The retry loop above exists because another process can
     * hold the Win32 clipboard open for a moment, and the OLE clipboard has no
     * equivalent: `OleSetClipboard` either takes it or has failed for a reason
     * that waiting will not change.
     */
    attempt_e try_write_promise(const write_request_t &request) {
      // `utf8` is the promise object the host sent: an id, a name, a size, and
      // for a folder the ordered entries. Parsed here rather than in the IPC
      // layer so that layer stays a transport and this file stays the only one
      // that knows what a promise is made of.
      nlohmann::json promise;
      try {
        promise = nlohmann::json::parse(request.utf8);
      } catch (const std::exception &e) {
        // Named. "not applied" was the only thing a failed promise said, and it
        // covers a parse failure, an empty manifest and a refused
        // OleSetClipboard equally.
        BOOST_LOG(warning) << "Clipboard promise was not readable: "sv << e.what();
        return attempt_e::failed;
      }
      if (!promise.is_object()) {
        BOOST_LOG(warning) << "Clipboard promise was not an object"sv;
        return attempt_e::failed;
      }

      const auto root = promise.value("name", std::string {});
      const auto total = promise.value("size", 0ull);
      std::vector<promise_entry_t> entries;

      const auto listed = promise.find("entries");
      if (listed != promise.end() && listed->is_array() && !listed->empty()) {
        // Used as they arrive. Manifest paths are relative to **where the person
        // is pasting** and already carry the folder's own name, so nothing is
        // prepended here — a set can be several unrelated items with no shared
        // root, and there would be nothing to prepend.
        for (const auto &item : *listed) {
          if (!item.is_object()) {
            continue;
          }
          promise_entry_t entry;
          entry.directory = item.value("directory", false);
          entry.transfer = item.value("transfer", std::string {});
          entry.size = entry.directory ? 0 : item.value("size", 0ull);
          auto relative = utf_utils::from_utf8(item.value("path", std::string {}));
          if (relative.empty()) {
            continue;
          }
          // Backslashes: that is what a descriptor path means to Explorer.
          std::replace(relative.begin(), relative.end(), L'/', L'\\');
          entry.path = std::move(relative);
          entries.push_back(std::move(entry));
        }
      } else {
        // One file. No separators in the path, which is byte-identical to what
        // a lone file produced before folders existed.
        promise_entry_t entry;
        entry.transfer = promise.value("transfer", std::string {});
        entry.path = utf_utils::from_utf8(root);
        entry.size = total;
        entries.push_back(std::move(entry));
      }

      if (entries.empty()) {
        BOOST_LOG(warning) << "Clipboard promise named nothing to put on the clipboard"sv;
        return attempt_e::failed;
      }
      const auto count = entries.size();

      DWORD sequence = 0;
      if (!publish_promise(std::move(entries), sequence)) {
        return attempt_e::failed;
      }
      suppressed_sequence = sequence;
      last_read_path.clear();
      BOOST_LOG(info) << "Clipboard holds a promise for "sv << total << " bytes across "sv
                      << count << " entr(ies), transfer "sv << promise.value("transfer", std::string {});
      return attempt_e::ok;
    }

    /// A whole file the host named, if it is within one copy's limit.
    bool read_whole(const std::string &utf8_path, std::string &bytes) {
      std::ifstream file {::clipboard::path_from_utf8(utf8_path), std::ios::binary | std::ios::ate};
      if (!file) {
        return false;
      }
      const auto size = static_cast<std::streamoff>(file.tellg());
      if (size < 0 || static_cast<std::uint64_t>(size) > ::clipboard::MAX_RICH_BYTES) {
        return false;
      }
      bytes.resize(static_cast<std::size_t>(size));
      file.seekg(0);
      file.read(bytes.data(), size);
      return static_cast<bool>(file);
    }

    /**
     * @brief Map a Mac copy's representations to Windows formats.
     *
     * An image goes on as "PNG", which is what current applications look for,
     * and as `CF_DIB`, which is what the rest can read; a TIFF, JPEG or HEIC
     * with no PNG beside it is converted, and JPEG and TIFF also go on as
     * themselves. Styled text goes on as "Rich Text Format" and "HTML Format",
     * the plain text beside it as `CF_UNICODETEXT`. A type with no Windows
     * counterpart (PDF, a flat RTFD) is left out.
     */
    void prepare_rich(write_request_t &request) {
      request.prepared = true;
      nlohmann::json payload;
      try {
        payload = nlohmann::json::parse(request.utf8);
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "Clipboard rich copy was not readable: "sv << e.what();
        return;
      }
      const auto listed = payload.find("representations");
      if (listed == payload.end() || !listed->is_array()) {
        return;
      }

      std::string png, jpeg, tiff, heic, rtf, html, text;
      for (const auto &one : *listed) {
        if (!one.is_object()) {
          continue;
        }
        const auto uti = one.value("uti", std::string {});
        std::string *into = nullptr;
        if (uti == "public.png") {
          into = &png;
        } else if (uti == "public.jpeg") {
          into = &jpeg;
        } else if (uti == "public.tiff") {
          into = &tiff;
        } else if (uti == "public.heic" || uti == "public.heif") {
          into = &heic;
        } else if (uti == "public.rtf") {
          into = &rtf;
        } else if (uti == "public.html") {
          into = &html;
        } else if (uti == "public.utf8-plain-text") {
          into = &text;
        } else {
          BOOST_LOG(debug) << "Clipboard: "sv << uti << " has no Windows format; left out"sv;
          continue;
        }
        if (!read_whole(one.value("path", std::string {}), *into)) {
          BOOST_LOG(warning) << "Clipboard: could not read the "sv << uti << " the client sent"sv;
          into->clear();
        }
      }

      auto &formats = request.formats;
      const std::string *image = !png.empty() ? &png : !tiff.empty() ? &tiff : !jpeg.empty() ? &jpeg : !heic.empty() ? &heic : nullptr;
      if (image) {
        if (png.empty() && !platf::clipboard_formats::png_from_image(*image, png)) {
          BOOST_LOG(info) << "Clipboard: a copied image could not be converted to PNG"sv;
        }
        std::string dib;
        if (!platf::clipboard_formats::dib_from_image(!png.empty() ? png : *image, dib)) {
          BOOST_LOG(info) << "Clipboard: a copied image could not be laid out as a bitmap"sv;
          dib.clear();
        }
        if (!png.empty()) {
          formats.emplace_back(png_format(), std::move(png));
        }
        if (!jpeg.empty()) {
          formats.emplace_back(jfif_format(), std::move(jpeg));
        }
        if (!tiff.empty()) {
          formats.emplace_back(CF_TIFF, std::move(tiff));
        }
        if (!dib.empty()) {
          formats.emplace_back(CF_DIB, std::move(dib));
        }
      }
      if (!rtf.empty()) {
        rtf.push_back('\0');
        formats.emplace_back(rtf_format(), std::move(rtf));
      }
      if (!html.empty()) {
        auto block = ::clipboard::cf_html_from_html(html);
        block.push_back('\0');
        formats.emplace_back(html_format(), std::move(block));
      }
      if (!text.empty()) {
        const auto wide = utf_utils::from_utf8(text);
        if (!wide.empty()) {
          std::string bytes(reinterpret_cast<const char *>(wide.c_str()), (wide.size() + 1) * sizeof(wchar_t));
          formats.emplace_back(CF_UNICODETEXT, std::move(bytes));
        }
      }
    }

    /**
     * @brief Put a rich copy on the clipboard, every format in one write.
     */
    attempt_e try_write_rich(HWND window, write_request_t &request) {
      if (!request.prepared) {
        prepare_rich(request);
      }
      if (request.formats.empty()) {
        BOOST_LOG(warning) << "Clipboard rich copy had nothing Windows can hold"sv;
        return attempt_e::failed;
      }

      // Every block is filled before the clipboard is opened, for the reason
      // `try_write` gives.
      std::vector<std::pair<UINT, HGLOBAL>> blocks;
      auto free_blocks = [&blocks] {
        for (auto &one : blocks) {
          if (one.second) {
            GlobalFree(one.second);
          }
        }
      };
      for (const auto &[format, bytes] : request.formats) {
        HGLOBAL block = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
        void *destination = block ? GlobalLock(block) : nullptr;
        if (!destination) {
          if (block) {
            GlobalFree(block);
          }
          free_blocks();
          return attempt_e::failed;
        }
        std::memcpy(destination, bytes.data(), bytes.size());
        GlobalUnlock(block);
        blocks.emplace_back(format, block);
      }

      if (!OpenClipboard(window)) {
        free_blocks();
        return attempt_e::retry;
      }
      if (!EmptyClipboard()) {
        CloseClipboard();
        free_blocks();
        return attempt_e::retry;
      }
      int taken = 0;
      for (auto &one : blocks) {
        // The clipboard owns a block it accepted, and only that one.
        if (SetClipboardData(one.first, one.second)) {
          one.second = nullptr;
          taken++;
        }
      }
      CloseClipboard();
      free_blocks();
      if (taken == 0) {
        return attempt_e::retry;
      }

      suppressed_sequence = GetClipboardSequenceNumber();
      rich_echo_window_ends = GetTickCount64() + ECHO_WINDOW_MS;
      last_read_path.clear();
      BOOST_LOG(info) << "Clipboard holds a rich copy in "sv << taken << " of "sv << blocks.size() << " format(s)"sv;
      return attempt_e::ok;
    }

    /**
     * @brief Write UTF-8 text to CF_UNICODETEXT.
     */
    attempt_e try_write(HWND window, const std::string &utf8) {
      std::wstring wide;
      if (!utf8.empty()) {
        wide = utf_utils::from_utf8(utf8);
        if (wide.empty()) {
          BOOST_LOG(warning) << "Client clipboard text was not valid UTF-8; refused"sv;
          return attempt_e::failed;
        }
      }

      // The block is built and filled before the clipboard is opened, and the
      // only thing between EmptyClipboard and SetClipboardData is the call
      // itself. Emptying first and then failing to allocate would leave the
      // desktop with no clipboard at all: empty for the length of a retry, or
      // permanently if the attempts run out.
      HGLOBAL block = GlobalAlloc(GMEM_MOVEABLE, (wide.size() + 1) * sizeof(wchar_t));
      if (!block) {
        return attempt_e::failed;
      }
      auto *destination = static_cast<wchar_t *>(GlobalLock(block));
      if (!destination) {
        GlobalFree(block);
        return attempt_e::failed;
      }
      std::copy(wide.begin(), wide.end(), destination);
      destination[wide.size()] = L'\0';
      GlobalUnlock(block);

      if (!OpenClipboard(window)) {
        GlobalFree(block);
        return attempt_e::retry;
      }
      if (!EmptyClipboard()) {
        CloseClipboard();
        GlobalFree(block);
        return attempt_e::retry;
      }
      if (!SetClipboardData(CF_UNICODETEXT, block)) {
        CloseClipboard();
        GlobalFree(block);
        return attempt_e::retry;
      }
      // The clipboard owns the block now.
      CloseClipboard();

      // Exactly one notification comes from this write, and it is the one to
      // ignore. Matching on the sequence number rather than on the text is the
      // difference between suppressing an echo and suppressing a real copy:
      // somebody copying the same words again later gets a different sequence
      // number and still publishes a new item.
      suppressed_sequence = GetClipboardSequenceNumber();
      last_written_text = utf8;
      echo_window_ends = GetTickCount64() + ECHO_WINDOW_MS;
      last_read_path.clear();
      return attempt_e::ok;
    }

    void pump_reads(HWND window);
    void pump_writes(HWND window);

    void pump_reads(HWND window) {
      const auto result = try_read(window);
      if (result != attempt_e::retry) {
        KillTimer(window, TIMER_READ);
        read_attempts = 0;
        return;
      }
      if (++read_attempts >= MAX_ATTEMPTS) {
        KillTimer(window, TIMER_READ);
        read_attempts = 0;
        BOOST_LOG(warning) << "Clipboard stayed busy; this copy was not shared"sv;
        return;
      }
      SetTimer(window, TIMER_READ, RETRY_INTERVAL_MS, nullptr);
    }

    void pump_writes(HWND window) {
      while (!pending_writes.empty()) {
        auto &request = pending_writes.front();
        attempt_e result;
        switch (request->kind) {
          case write_kind_e::promise:
            result = try_write_promise(*request);
            break;
          case write_kind_e::rich:
            result = try_write_rich(window, *request);
            break;
          default:
            result = try_write(window, request->utf8);
            break;
        }
        if (result == attempt_e::retry && ++request->attempts < MAX_ATTEMPTS) {
          SetTimer(window, TIMER_WRITE, RETRY_INTERVAL_MS, nullptr);
          return;
        }
        auto done = std::move(request->done);
        const bool ok = result == attempt_e::ok;
        if (!ok) {
          BOOST_LOG(warning) << "Clipboard write gave up after "sv << request->attempts
                             << " attempt(s)"sv;
        }
        pending_writes.pop_front();
        if (done) {
          done(ok);
        }
      }
      KillTimer(window, TIMER_WRITE);
    }

    void begin_listening(HWND window) {
      if (listening) {
        return;
      }
      if (!AddClipboardFormatListener(window)) {
        BOOST_LOG(error) << "Could not observe the clipboard: "sv << GetLastError();
        return;
      }
      listening = true;
      read_attempts = 0;

      // Which session, window station and desktop this window actually lives
      // in, and as whom. The clipboard is per window station, so a host that
      // can read plain text but sees an OLE data object with no formats at all
      // is very likely looking at a different station than the one Explorer
      // writes to - and that cannot be told from outside the process.
      {
        DWORD session = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        wchar_t station[256] = L"?";
        wchar_t desktop[256] = L"?";
        DWORD needed = 0;
        GetUserObjectInformationW(GetProcessWindowStation(), UOI_NAME, station,
                                  sizeof(station), &needed);
        GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
                                  desktop, sizeof(desktop), &needed);
        wchar_t user[256] = L"?";
        DWORD user_length = 256;
        GetUserNameW(user, &user_length);
        BOOST_LOG(info) << "Clipboard window: session="sv << session
                        << " station="sv << utf_utils::to_utf8(station)
                        << " desktop="sv << utf_utils::to_utf8(desktop)
                        << " user="sv << utf_utils::to_utf8(user);
      }
      // No baseline of the contents is taken, and none is needed: the listener
      // reports changes, not what is already there, so whatever Windows was
      // holding before the stream stays where it is until somebody copies.
      suppressed_sequence.reset();
      last_written_text.clear();
      echo_window_ends = 0;
      rich_echo_window_ends = 0;
      last_read_path.clear();
      // Whatever a satellite that died mid-copy left for the host.
      if (const auto folder = rich_handoff_folder(); !folder.empty()) {
        std::error_code code;
        std::filesystem::remove_all(folder, code);
      }
      BOOST_LOG(info) << "Observing the Windows clipboard for this stream"sv;
    }

    /**
     * @brief Answer writes that were posted but never dispatched.
     *
     * The message loop stops on WM_QUIT, and anything still in the queue is
     * dropped with it. Each of those carries an owned request and a client's
     * POST waiting on the other end, so they are taken off the queue by hand
     * and refused. Runs on the window's thread, after the loop has exited.
     */
    void drain_posted_writes() {
      MSG message {};
      while (PeekMessage(&message, nullptr, WM_CARACAL_CLIPBOARD_WRITE, WM_CARACAL_CLIPBOARD_WRITE, PM_REMOVE)) {
        std::unique_ptr<write_request_t> request {reinterpret_cast<write_request_t *>(message.lParam)};
        if (request && request->done) {
          request->done(false);
        }
      }
    }

    void end_listening(HWND window) {
      if (listening) {
        RemoveClipboardFormatListener(window);
        listening = false;
      }
      KillTimer(window, TIMER_READ);
      KillTimer(window, TIMER_WRITE);
      read_attempts = 0;
      suppressed_sequence.reset();
      last_written_text.clear();
      echo_window_ends = 0;
      rich_echo_window_ends = 0;
      last_read_path.clear();
      auto abandoned = std::move(pending_writes);
      pending_writes.clear();
      for (auto &request : abandoned) {
        if (request->done) {
          request->done(false);
        }
      }
      // A promise cannot outlive the session that could have fulfilled it: the
      // transfer went with the stream, so pasting it would fail after Explorer
      // had already opened a progress dialog. Better to say so now.
      retire_promises();
    }

  }  // namespace

  void set_publisher(publish_fn publish) {
    publisher = std::move(publish);
  }

  void attach_window(HWND window) {
    if (!window) {
      // Order matters: clearing the window first means no further write can be
      // posted, so the drain below cannot race one.
      HWND previous = clipboard_window.exchange(nullptr);
      if (previous) {
        end_listening(previous);
        drain_posted_writes();
      }
      return;
    }
    clipboard_window.store(window);
    if (observing_wanted.load()) {
      PostMessage(window, WM_CARACAL_CLIPBOARD_BEGIN, 0, 0);
    }
  }

  void set_observing(bool observing) {
    observing_wanted.store(observing);
    HWND target = clipboard_window.load();
    if (!target) {
      return;
    }
    PostMessage(target, observing ? WM_CARACAL_CLIPBOARD_BEGIN : WM_CARACAL_CLIPBOARD_END, 0, 0);
  }

  namespace {

    /// Posts one write to the owning window's thread. The caller may be any
    /// thread; the clipboard belongs to that one.
    void post_write(write_kind_e kind, std::string payload,
                    std::function<void(bool)> done) {
      HWND target = clipboard_window.load();
      auto request = std::make_unique<write_request_t>();
      request->kind = kind;
      request->utf8 = std::move(payload);
      request->done = std::move(done);
      if (!target || !PostMessage(target, WM_CARACAL_CLIPBOARD_WRITE, 0, reinterpret_cast<LPARAM>(request.get()))) {
        // Said out loud. This answered "not applied" with no line anywhere, and
        // it is one of three silent ways a clipboard write can fail — which is
        // three ways a paste looks identical from the outside.
        BOOST_LOG(warning) << "Clipboard write could not be posted: "sv
                           << (target ? "the window refused it"sv : "there is no clipboard window"sv);
        if (request->done) {
          request->done(false);
        }
        return;
      }
      (void) request.release();
    }

  }  // namespace

  void write_text(std::string utf8, std::function<void(bool)> done) {
    post_write(write_kind_e::text, std::move(utf8), std::move(done));
  }

  void write_promise(std::string promise_json, std::function<void(bool)> done) {
    post_write(write_kind_e::promise, std::move(promise_json), std::move(done));
  }

  void write_rich(std::string rich_json, std::function<void(bool)> done) {
    post_write(write_kind_e::rich, std::move(rich_json), std::move(done));
  }

  bool handle_message(HWND window, UINT message, WPARAM wparam, LPARAM lparam, LRESULT &result) {
    result = 0;
    switch (message) {
      case WM_CARACAL_CLIPBOARD_BEGIN:
        // A begin posted from attach_window can be overtaken by the host saying
        // stop; the latest request is the one that stands.
        if (observing_wanted.load()) {
          begin_listening(window);
        }
        return true;

      case WM_CARACAL_CLIPBOARD_END:
        end_listening(window);
        return true;

      case WM_CARACAL_CLIPBOARD_WRITE:
        {
          std::unique_ptr<write_request_t> request {reinterpret_cast<write_request_t *>(lparam)};
          if (!request) {
            return true;
          }
          if (!listening) {
            // The stream ended between the upload arriving and this message
            // being dispatched.
            BOOST_LOG(warning) << "Clipboard write arrived while not observing; dropped"sv;
            if (request->done) {
              request->done(false);
            }
            return true;
          }
          pending_writes.push_back(std::move(request));
          pump_writes(window);
          return true;
        }

      case WM_CLIPBOARDUPDATE:
        {
          if (!listening) {
            return true;
          }
          const DWORD current = GetClipboardSequenceNumber();
          if (suppressed_sequence && *suppressed_sequence == current) {
            // This is the notification our own write caused. Consume the
            // suppression so the next change, identical text included, is
            // published normally.
            suppressed_sequence.reset();
            return true;
          }
          read_attempts = 0;
          pump_reads(window);
          return true;
        }

      case WM_TIMER:
        if (wparam == TIMER_READ) {
          pump_reads(window);
          return true;
        }
        if (wparam == TIMER_WRITE) {
          pump_writes(window);
          return true;
        }
        return false;

      default:
        return false;
    }
  }

}  // namespace platf::clipboard

#endif
