/**
 * @file src/platform/windows/clipboard_promise.cpp
 * @brief A file on the Windows clipboard whose bytes do not exist yet.
 */
#ifdef _WIN32

  // local includes
  #include "clipboard_promise.h"

  // FILEGROUPDESCRIPTORW, CFSTR_FILECONTENTS, SHCreateStdEnumFmtEtc.
  #include <shlobj.h>
  // IDataObjectAsyncCapability.
  #include <shldisp.h>

  #include "src/logging.h"
  #include "src/utility.h"
  #include "utf_utils.h"

  // standard includes
  #include <algorithm>
  #include <atomic>
  #include <chrono>
  #include <condition_variable>
  #include <cstring>
  #include <deque>
  #include <functional>
  #include <mutex>
  #include <new>
  #include <string>
  #include <thread>
  #include <vector>

using namespace std::literals;

namespace platf::clipboard {

  namespace {

    /**
     * @brief How long a read waits with no progress at all before giving up.
     *
     * Not a transfer budget: the clock restarts every time another range lands,
     * so a slow but moving transfer is never cut off however long it takes. This
     * bounds only a transfer that has *stopped* — a client that went away
     * mid-paste, a network that dropped — because Explorer's dialog waiting
     * forever is worse than a paste that reports it failed.
     */
    constexpr auto STALL_BUDGET = std::chrono::seconds {45};

    /// One read of the staged file. Large enough that a gigabyte is a few
    /// hundred reads, small enough to be an unremarkable allocation.
    constexpr DWORD READ_CHUNK = 1024 * 1024;

    /// How long `publish_promise` waits for `OleSetClipboard` to answer. It is a
    /// few allocations and no network, on a thread of its own — but it does have
    /// to round-trip a sent message through the caller, so it is not instant.
    constexpr ULONGLONG PUBLISH_TIMEOUT_MS = 5000;

    std::mutex g_fetch_lock;
    fetch_fn g_fetch;

    fetch_answer_t ask_host(const std::string &transfer, std::uint64_t need) {
      fetch_fn fetch;
      {
        std::lock_guard guard {g_fetch_lock};
        fetch = g_fetch;
      }
      if (!fetch) {
        return {};
      }
      return fetch(transfer, need);
    }

    /**
     * @brief Which promises should stand down.
     *
     * A generation rather than a flag: retiring is per-session, and a flag set
     * when one stream ended would also kill the next session's promises.
     */
    std::atomic<std::uint64_t> g_generation {0};
    std::atomic<std::uint64_t> g_retire_through {0};

    /// Clipboard formats, registered once each. `RegisterClipboardFormat` is
    /// idempotent and returns the same id for the same name process-wide, but
    /// there is no reason to ask more than once.
    UINT cf_descriptor() {
      static const UINT format = RegisterClipboardFormat(CFSTR_FILEDESCRIPTORW);
      return format;
    }

    UINT cf_contents() {
      static const UINT format = RegisterClipboardFormat(CFSTR_FILECONTENTS);
      return format;
    }

    UINT cf_drop_effect() {
      static const UINT format = RegisterClipboardFormat(CFSTR_PREFERREDDROPEFFECT);
      return format;
    }

    /** @brief An HGLOBAL holding a copy of `bytes`, or null. */
    HGLOBAL global_copy(const void *bytes, std::size_t count) {
      HGLOBAL block = GlobalAlloc(GHND, count);
      if (!block) {
        return nullptr;
      }
      auto *destination = GlobalLock(block);
      if (!destination) {
        GlobalFree(block);
        return nullptr;
      }
      std::memcpy(destination, bytes, count);
      GlobalUnlock(block);
      return block;
    }

    /**
     * @brief One thread in the multi-threaded apartment, kept for the process.
     *
     * ### Why a promise needs one
     *
     * An object's calls are dispatched by whichever apartment it was *marshalled
     * from*, and that is the whole of the multi-file freeze. Streams used to be
     * created inside `GetData`, which runs on the promise's STA thread, so their
     * stubs were built in that STA and every `Read` was delivered by that
     * thread's message pump. `Read` blocks while bytes cross the network and
     * pumps nothing while it does, so for the length of a paste that apartment
     * was dead — and any call Explorer made into it waited there, its own UI
     * thread included.
     *
     * One file hid this. Explorer takes the descriptor and the single stream
     * before the first blocking read and never comes back, so nothing of its own
     * is ever queued behind the dead pump. With several it must return for
     * `GetData(lindex = k + 1)`, and that call sits in the channel behind entry
     * k's entire transfer.
     *
     * Marshalling from here fixes it at the root: an object whose stub lives in
     * the MTA is dispatched by COM's own RPC thread pool, concurrently, with no
     * message pump anywhere in the path. The streams never needed an apartment
     * that pumps. Only `OleSetClipboard` does, and that stays where it was.
     *
     * A free-threaded marshaler is not this and would not have worked: it hands
     * back the raw pointer only for `MSHCTX_INPROC` and falls through to the
     * standard marshaler out of process, which builds the stub in the calling
     * apartment — the STA again.
     *
     * ### Shape
     *
     * One thread, started on first use and never stopped, running jobs one at a
     * time. The jobs are a `new` and a marshal; nothing here touches the network,
     * so serialising them costs nothing worth measuring. What must not be here is
     * anything that blocks, which is the mistake this exists to undo.
     */
    std::mutex g_mta_lock;
    std::condition_variable g_mta_wake;

    struct mta_job_t {
      const std::function<void()> *work = nullptr;
      bool done = false;
    };

    std::deque<mta_job_t *> g_mta_jobs;
    bool g_mta_started = false;
    bool g_mta_ready = false;
    bool g_mta_failed = false;

    void mta_home() {
      // Not `OleInitialize`: that demands an STA, which is the one thing this
      // thread must not be.
      const HRESULT entered = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      {
        std::lock_guard guard {g_mta_lock};
        if (SUCCEEDED(entered)) {
          g_mta_ready = true;
        } else {
          g_mta_failed = true;
        }
      }
      g_mta_wake.notify_all();
      if (FAILED(entered)) {
        BOOST_LOG(warning) << "Clipboard promise could not enter the MTA: 0x"sv
                           << util::hex(entered).to_string_view();
        return;
      }

      for (;;) {
        mta_job_t *job = nullptr;
        {
          std::unique_lock guard {g_mta_lock};
          g_mta_wake.wait(guard, []() {
            return !g_mta_jobs.empty();
          });
          job = g_mta_jobs.front();
          g_mta_jobs.pop_front();
        }
        (*job->work)();
        {
          std::lock_guard guard {g_mta_lock};
          job->done = true;
        }
        g_mta_wake.notify_all();
      }
    }

    /// Runs `work` on the MTA thread and waits for it. False means that thread
    /// could not be had, and the caller must fail rather than quietly do the
    /// work here — doing it here is what put the stub in the STA.
    bool run_in_mta(const std::function<void()> &work) {
      std::unique_lock guard {g_mta_lock};
      if (!g_mta_started) {
        g_mta_started = true;
        std::thread {mta_home}.detach();
      }
      g_mta_wake.wait(guard, []() {
        return g_mta_ready || g_mta_failed;
      });
      if (!g_mta_ready) {
        return false;
      }
      mta_job_t job {&work, false};
      g_mta_jobs.push_back(&job);
      g_mta_wake.notify_all();
      g_mta_wake.wait(guard, [&job]() {
        return job.done;
      });
      return true;
    }

    class crate_data_object_t;

    /**
     * @brief The bytes of one promised file, fetched as they are read.
     *
     * Reads forwards. `Seek` is supported because Explorer's copy engine uses it
     * to size a stream, but a backwards read is served from the staged file like
     * any other: the file is preallocated at full length the moment the transfer
     * is declared, so what varies is only how much of it is valid, and that is
     * what `available` tracks.
     */
    class crate_stream_t: public IStream {
    public:
      crate_stream_t(crate_data_object_t *owner, std::string transfer, std::wstring name,
                     std::uint64_t size, std::uint64_t position);
      virtual ~crate_stream_t();

      // IUnknown
      HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (!out) {
          return E_POINTER;
        }
        if (iid == IID_IUnknown || iid == IID_ISequentialStream || iid == IID_IStream) {
          *out = static_cast<IStream *>(this);
          AddRef();
          return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
      }

      ULONG STDMETHODCALLTYPE AddRef() override {
        return refs.fetch_add(1, std::memory_order_relaxed) + 1;
      }

      ULONG STDMETHODCALLTYPE Release() override {
        const auto left = refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (left == 0) {
          delete this;
        }
        return left;
      }

      // ISequentialStream
      HRESULT STDMETHODCALLTYPE Read(void *buffer, ULONG wanted, ULONG *read) override;

      HRESULT STDMETHODCALLTYPE Write(const void *, ULONG, ULONG *) override {
        return STG_E_ACCESSDENIED;
      }

      // IStream
      HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER *now) override;
      HRESULT STDMETHODCALLTYPE CopyTo(IStream *target, ULARGE_INTEGER count,
                                       ULARGE_INTEGER *read, ULARGE_INTEGER *written) override;
      HRESULT STDMETHODCALLTYPE Stat(STATSTG *out, DWORD flags) override;
      HRESULT STDMETHODCALLTYPE Clone(IStream **out) override;

      HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override {
        return STG_E_ACCESSDENIED;
      }

      HRESULT STDMETHODCALLTYPE Commit(DWORD) override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE Revert() override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
        return STG_E_INVALIDFUNCTION;
      }

      HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
        return STG_E_INVALIDFUNCTION;
      }

    private:
      /// The body of `Read`, with `lock` already held. `CopyTo` calls this
      /// rather than `Read` so it can hold the lock across the whole copy
      /// instead of surrendering it between chunks.
      HRESULT read_locked(void *buffer, ULONG wanted, ULONG *read);
      /// Waits until `need` bytes can be read from the start. False means the
      /// read must fail: the transfer is gone, or it has stopped moving.
      bool wait_for(std::uint64_t need);
      /// Opens the staged file once the host has named it.
      bool open_source();

      std::atomic<ULONG> refs {1};
      /// One caller reads a stream at a time, but `Clone` and `Stat` can arrive
      /// on another RPC thread while a read is in flight.
      std::mutex lock;

      crate_data_object_t *owner;
      std::string transfer;
      std::wstring name;
      std::uint64_t size;
      std::uint64_t position;
      std::uint64_t available = 0;
      bool asked = false;
      /// Whether the host has confirmed the transfer finished and its hash
      /// agreed. Until then no read may be served from cache. See `wait_for`.
      bool complete = false;
      std::string path;
      HANDLE source = INVALID_HANDLE_VALUE;
    };

    /**
     * @brief One promised file, offered to whoever reads the clipboard.
     *
     * Immutable once constructed. Every `GetData` for the contents hands back a
     * fresh stream, so there is no shared position and no shared handle, which
     * is what makes this safe to serve from more than one thread.
     *
     * ### Why it says it can be pasted asynchronously
     *
     * Explorer pastes virtual files on a background thread, with its progress
     * dialog, only for a data object that answers `IDataObjectAsyncCapability`
     * with "yes". Without it the whole copy runs on the Explorer window's own
     * thread: no progress dialog, and a window that stops responding until the
     * last byte lands. On a fast transfer that is under a second and nobody
     * notices. Measured with 83 files that the Mac first had to download from
     * iCloud, about a second each: Explorer froze for the length of the paste
     * and never showed a progress bar.
     */
    class crate_data_object_t: public IDataObject, public IDataObjectAsyncCapability {
    public:
      explicit crate_data_object_t(std::vector<promise_entry_t> entries):
          entries {std::move(entries)} {}

      virtual ~crate_data_object_t() = default;

      // IUnknown
      HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (!out) {
          return E_POINTER;
        }
        if (iid == IID_IUnknown || iid == IID_IDataObject) {
          *out = static_cast<IDataObject *>(this);
          AddRef();
          return S_OK;
        }
        if (iid == __uuidof(IDataObjectAsyncCapability)) {
          *out = static_cast<IDataObjectAsyncCapability *>(this);
          AddRef();
          return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
      }

      // IDataObjectAsyncCapability. Explorer asks, sets the mode it will use,
      // and brackets the paste with Start and End; nothing here has to change
      // how the data is served, because the streams already block only the
      // thread that reads them.
      HRESULT STDMETHODCALLTYPE SetAsyncMode(WINBOOL async) override {
        async_mode.store(async != FALSE, std::memory_order_relaxed);
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE GetAsyncMode(WINBOOL *async) override {
        if (!async) {
          return E_INVALIDARG;
        }
        *async = async_mode.load(std::memory_order_relaxed) ? TRUE : FALSE;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE StartOperation(IBindCtx *) override {
        in_operation.store(true, std::memory_order_relaxed);
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE InOperation(WINBOOL *busy) override {
        if (!busy) {
          return E_INVALIDARG;
        }
        *busy = in_operation.load(std::memory_order_relaxed) ? TRUE : FALSE;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE EndOperation(HRESULT, IBindCtx *, DWORD) override {
        in_operation.store(false, std::memory_order_relaxed);
        return S_OK;
      }

      ULONG STDMETHODCALLTYPE AddRef() override {
        return refs.fetch_add(1, std::memory_order_relaxed) + 1;
      }

      ULONG STDMETHODCALLTYPE Release() override {
        const auto left = refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (left == 0) {
          delete this;
        }
        return left;
      }

      /// Whether anything outside this process still holds the object or one of
      /// its streams. Every stream holds a reference, so one answer covers both.
      bool only_ours() const {
        return refs.load(std::memory_order_acquire) <= 1;
      }

      // IDataObject
      HRESULT STDMETHODCALLTYPE GetData(FORMATETC *format, STGMEDIUM *medium) override {
        if (!format || !medium) {
          return E_INVALIDARG;
        }
        *medium = {};

        if (format->cfFormat == cf_descriptor() && (format->tymed & TYMED_HGLOBAL)) {
          // `FILEGROUPDESCRIPTORW` declares one trailing descriptor, so N of them
          // is the struct plus N-1 more. Getting this wrong writes past the
          // allocation, which is why the size is computed once and used for both
          // the allocation and the copy.
          const auto bytes = sizeof(FILEGROUPDESCRIPTORW)
                             + (entries.size() - 1) * sizeof(FILEDESCRIPTORW);
          std::vector<std::uint8_t> block(bytes, 0);
          auto *group = reinterpret_cast<FILEGROUPDESCRIPTORW *>(block.data());
          group->cItems = static_cast<UINT>(entries.size());
          for (std::size_t i = 0; i < entries.size(); i++) {
            const auto &source = entries[i];
            auto &file = group->fgd[i];
            if (source.directory) {
              // No size and no contents stream. A directory entry exists so that
              // an *empty* folder crosses at all; Explorer creates it from this
              // flag and never asks for its bytes.
              file.dwFlags = FD_ATTRIBUTES;
              file.dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
            } else {
              // FD_PROGRESSUI is what asks Explorer for its own progress dialog,
              // and FD_FILESIZE is what lets that dialog show a percentage
              // instead of a barber pole. Both are the point of doing it this
              // way.
              file.dwFlags = FD_ATTRIBUTES | FD_FILESIZE | FD_PROGRESSUI;
              file.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
              file.nFileSizeLow = static_cast<DWORD>(source.size & 0xFFFFFFFFull);
              file.nFileSizeHigh = static_cast<DWORD>(source.size >> 32);
            }
            // Never truncated. The host leaves out any entry whose path does not
            // fit when the copy is offered (`offer_set_from_client`), so one
            // that arrives here too long is refused rather than cut: a shortened
            // path is a wrong name, or a name another entry already has.
            if (source.path.size() >= MAX_PATH) {
              return DV_E_FORMATETC;
            }
            std::copy(source.path.begin(), source.path.end(), file.cFileName);
            file.cFileName[source.path.size()] = L'\0';
          }

          medium->hGlobal = global_copy(block.data(), bytes);
          if (!medium->hGlobal) {
            return STG_E_MEDIUMFULL;
          }
          medium->tymed = TYMED_HGLOBAL;
          return S_OK;
        }

        if (format->cfFormat == cf_contents() && (format->tymed & TYMED_ISTREAM)) {
          // -1 means "the caller did not say", which for a one-entry group is
          // index zero. For a folder it is a caller that does not know what it
          // is asking for, and answering entry zero would hand it the wrong file.
          const auto wanted = format->lindex < 0
                                ? (entries.size() == 1 ? 0 : -1)
                                : format->lindex;
          if (wanted < 0 || static_cast<std::size_t>(wanted) >= entries.size()) {
            return DV_E_LINDEX;
          }
          const auto &entry = entries[static_cast<std::size_t>(wanted)];
          if (entry.directory) {
            // Asking a directory for its contents is a caller mistake, not an
            // empty file: answering an empty stream would create a *file* where a
            // folder belongs.
            return DV_E_LINDEX;
          }
          // Built on the MTA thread rather than here, because an object is
          // dispatched by the apartment it was marshalled from and here is the
          // STA whose pump a read would block. See `mta_home`.
          //
          // What comes back is a proxy in *this* apartment. Handing that to
          // Explorer does not chain a second hop: marshalling a proxy hands out
          // another reference to the original object, so Explorer's reads land
          // straight on the MTA and its RPC pool serves them side by side.
          IStream *packet = nullptr;
          HRESULT marshalled = E_FAIL;
          auto *const owner = this;
          const auto ran = run_in_mta([&]() {
            auto *stream = new (std::nothrow) crate_stream_t {
              owner, entry.transfer, entry.path, entry.size, 0
            };
            if (!stream) {
              marshalled = E_OUTOFMEMORY;
              return;
            }
            marshalled = CoMarshalInterThreadInterfaceInStream(IID_IStream, stream, &packet);
            // The packet holds a reference of its own now. Ours existed only to
            // build it, and dropping it here is what makes a marshal that failed
            // delete the stream instead of stranding it.
            stream->Release();
          });
          if (!ran) {
            return E_FAIL;
          }
          if (FAILED(marshalled)) {
            return marshalled;
          }
          IStream *proxy = nullptr;
          // Releases the packet whether it succeeds or fails, which is why there
          // is no `CoReleaseMarshalData` here. A marshalled packet abandoned
          // instead would hold the stream alive, the stream would hold this
          // object, and `only_ours` would never be true again — the promise
          // thread would outlive the process's interest in it.
          const auto got = CoGetInterfaceAndReleaseStream(packet, IID_IStream,
                                                          reinterpret_cast<void **>(&proxy));
          if (FAILED(got)) {
            return got;
          }
          medium->tymed = TYMED_ISTREAM;
          medium->pstm = proxy;
          return S_OK;
        }

        if (format->cfFormat == cf_drop_effect() && (format->tymed & TYMED_HGLOBAL)) {
          // Says "copy", so a paste never reads as a move and never asks
          // Explorer to delete a source that does not exist here.
          const DWORD effect = DROPEFFECT_COPY;
          medium->hGlobal = global_copy(&effect, sizeof(effect));
          if (!medium->hGlobal) {
            return STG_E_MEDIUMFULL;
          }
          medium->tymed = TYMED_HGLOBAL;
          return S_OK;
        }

        return DV_E_FORMATETC;
      }

      HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC *, STGMEDIUM *) override {
        // Every format here is one this object allocates itself. A caller with
        // its own medium to fill is told so rather than handed something it did
        // not ask for.
        return E_NOTIMPL;
      }

      HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC *format) override {
        if (!format) {
          return E_INVALIDARG;
        }
        if (format->cfFormat == cf_descriptor() && (format->tymed & TYMED_HGLOBAL)) {
          return S_OK;
        }
        if (format->cfFormat == cf_contents() && (format->tymed & TYMED_ISTREAM)) {
          // Any index the group covers, and -1 for a caller that has not chosen.
          if (format->lindex >= 0 && static_cast<std::size_t>(format->lindex) >= entries.size()) {
            return DV_E_LINDEX;
          }
          return S_OK;
        }
        if (format->cfFormat == cf_drop_effect() && (format->tymed & TYMED_HGLOBAL)) {
          return S_OK;
        }
        return DV_E_FORMATETC;
      }

      HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC *, FORMATETC *out) override {
        if (out) {
          *out = {};
          out->ptd = nullptr;
        }
        return E_NOTIMPL;
      }

      HRESULT STDMETHODCALLTYPE SetData(FORMATETC *, STGMEDIUM *, BOOL) override {
        return E_NOTIMPL;
      }

      HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC **out) override {
        if (!out) {
          return E_POINTER;
        }
        *out = nullptr;
        if (direction != DATADIR_GET) {
          return E_NOTIMPL;
        }
        FORMATETC formats[] = {
          {static_cast<CLIPFORMAT>(cf_descriptor()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
          {static_cast<CLIPFORMAT>(cf_contents()), nullptr, DVASPECT_CONTENT, -1, TYMED_ISTREAM},
          {static_cast<CLIPFORMAT>(cf_drop_effect()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}
        };
        return SHCreateStdEnumFmtEtc(ARRAYSIZE(formats), formats, out);
      }

      HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override {
        return OLE_E_ADVISENOTSUPPORTED;
      }

      HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override {
        return OLE_E_ADVISENOTSUPPORTED;
      }

      HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA **) override {
        return OLE_E_ADVISENOTSUPPORTED;
      }

    private:
      std::atomic<ULONG> refs {1};
      /// Ordered, and the order is the contract: `lindex` indexes into this.
      std::vector<promise_entry_t> entries;
      /// Asynchronous unless Explorer says otherwise.
      std::atomic<bool> async_mode {true};
      std::atomic<bool> in_operation {false};
    };

    crate_stream_t::crate_stream_t(crate_data_object_t *owner, std::string transfer,
                                   std::wstring name, std::uint64_t size, std::uint64_t position):
        owner {owner},
        transfer {std::move(transfer)},
        name {std::move(name)},
        size {size},
        position {position} {
      // The stream keeps its data object alive, which is also how the promise's
      // thread knows a paste is still in progress: one reference count answers
      // both questions.
      if (owner) {
        owner->AddRef();
      }
    }

    crate_stream_t::~crate_stream_t() {
      if (source != INVALID_HANDLE_VALUE) {
        CloseHandle(source);
      }
      if (owner) {
        owner->Release();
      }
    }

    bool crate_stream_t::open_source() {
      if (source != INVALID_HANDLE_VALUE) {
        return true;
      }
      if (path.empty()) {
        return false;
      }
      const auto wide = utf_utils::from_utf8(path);
      if (wide.empty()) {
        return false;
      }
      // Shared every way, delete included: the host owns this file and discards
      // it when the session ends or the transfer fails its hash. An open handle
      // that blocked that would leave a gigabyte on disk that nothing can name.
      source = CreateFileW(wide.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (source == INVALID_HANDLE_VALUE) {
        BOOST_LOG(warning) << "Clipboard promise could not open the staged file: "sv
                           << GetLastError();
        return false;
      }
      return true;
    }

    bool crate_stream_t::wait_for(std::uint64_t need) {
      // The cache is only trustworthy once the host has said the transfer is
      // finished *and verified*. Before that, "enough bytes have arrived" is not
      // the same claim as "these bytes are the file": a commit that fails its
      // hash deletes the staged file and forgets the transfer, and a stream that
      // had stopped asking would go on serving what it had — in full, with no
      // sign anything was wrong. The staged file is opened with
      // FILE_SHARE_DELETE, so even the deletion does not interrupt it.
      //
      // So while a transfer is in flight every read asks. That is not the cost
      // it looks like: the host answers immediately when the bytes are there and
      // only waits when they are not, which is the waiting this loop is for.
      if (complete && need <= available) {
        return true;
      }
      auto give_up_at = std::chrono::steady_clock::now() + STALL_BUDGET;
      for (;;) {
        const auto answer = ask_host(transfer, need);
        if (!answer.ok) {
          return false;
        }
        asked = true;
        path = answer.path;
        complete = answer.complete;
        if (answer.size > 0) {
          size = answer.size;
        }
        if (answer.available > available) {
          // Something moved, so the transfer is alive and the clock restarts.
          available = answer.available;
          give_up_at = std::chrono::steady_clock::now() + STALL_BUDGET;
        }
        if (need <= available) {
          return true;
        }
        if (std::chrono::steady_clock::now() >= give_up_at) {
          BOOST_LOG(warning) << "Clipboard promise gave up waiting at "sv << available
                             << " of "sv << size << " bytes"sv;
          return false;
        }
        // No sleep: the host holds each of these for a fraction of a second
        // waiting for a range, so this loop is paced by the transfer itself.
      }
    }

    HRESULT crate_stream_t::Read(void *buffer, ULONG wanted, ULONG *read) {
      std::lock_guard guard {lock};
      return read_locked(buffer, wanted, read);
    }

    HRESULT crate_stream_t::read_locked(void *buffer, ULONG wanted, ULONG *read) {
      if (read) {
        *read = 0;
      }
      if (!buffer) {
        return STG_E_INVALIDPOINTER;
      }

      if (size == 0 && !asked) {
        // An empty file still has to be asked for, so the client sends it and
        // commits it rather than being left holding a transfer nobody claimed.
        wait_for(0);
      }
      if (position >= size) {
        return S_OK;  // End of file. Not an error, and must not be one.
      }

      const auto want = std::min<std::uint64_t>(wanted, size - position);
      if (want == 0) {
        return S_OK;
      }
      if (!wait_for(position + want) || !open_source()) {
        return STG_E_READFAULT;
      }

      // Positional, so nothing depends on a file pointer another read moved.
      OVERLAPPED where {};
      where.Offset = static_cast<DWORD>(position & 0xFFFFFFFFull);
      where.OffsetHigh = static_cast<DWORD>(position >> 32);
      DWORD got = 0;
      if (!ReadFile(source, buffer, static_cast<DWORD>(want), &got, &where)) {
        BOOST_LOG(warning) << "Clipboard promise could not read the staged file: "sv
                           << GetLastError();
        return STG_E_READFAULT;
      }
      position += got;
      if (read) {
        *read = got;
      }
      return S_OK;
    }

    HRESULT crate_stream_t::Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER *now) {
      std::lock_guard guard {lock};
      std::int64_t target = 0;
      switch (origin) {
        case STREAM_SEEK_SET:
          target = move.QuadPart;
          break;
        case STREAM_SEEK_CUR:
          target = static_cast<std::int64_t>(position) + move.QuadPart;
          break;
        case STREAM_SEEK_END:
          target = static_cast<std::int64_t>(size) + move.QuadPart;
          break;
        default:
          return STG_E_INVALIDFUNCTION;
      }
      if (target < 0) {
        return STG_E_INVALIDFUNCTION;
      }
      // Past the end is legal for a seek and simply reads nothing.
      position = static_cast<std::uint64_t>(target);
      if (now) {
        now->QuadPart = position;
      }
      return S_OK;
    }

    HRESULT crate_stream_t::CopyTo(IStream *target, ULARGE_INTEGER count,
                                   ULARGE_INTEGER *read, ULARGE_INTEGER *written) {
      if (read) {
        read->QuadPart = 0;
      }
      if (written) {
        written->QuadPart = 0;
      }
      if (!target) {
        return STG_E_INVALIDPOINTER;
      }

      // Explorer's copy engine reaches for this, and a stream that answered
      // E_NOTIMPL would send it down a slower path for no reason. Implemented
      // in terms of the read body so the waiting, the retries, and the failure
      // all behave identically either way.
      std::vector<char> buffer;
      try {
        buffer.resize(READ_CHUNK);
      } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
      }

      // Held once, for the whole copy, and `read_locked` is why that is possible.
      // Calling `Read` here would take and drop the lock per chunk, which was
      // harmless only while one apartment served every call in turn: a `Seek`
      // arriving between two chunks would move `position` under the copy and
      // send the wrong bytes. Now that reads are dispatched by the RPC pool,
      // that race is reachable.
      std::lock_guard guard {lock};
      std::uint64_t left = count.QuadPart;
      while (left > 0) {
        ULONG got = 0;
        const auto chunk = static_cast<ULONG>(std::min<std::uint64_t>(left, buffer.size()));
        const auto status = read_locked(buffer.data(), chunk, &got);
        if (FAILED(status)) {
          return status;
        }
        if (got == 0) {
          break;  // End of file before the caller's count ran out.
        }
        if (read) {
          read->QuadPart += got;
        }
        ULONG put = 0;
        const auto wrote = target->Write(buffer.data(), got, &put);
        if (written) {
          written->QuadPart += put;
        }
        if (FAILED(wrote) || put != got) {
          return FAILED(wrote) ? wrote : STG_E_CANTSAVE;
        }
        left -= got;
      }
      return S_OK;
    }

    HRESULT crate_stream_t::Stat(STATSTG *out, DWORD flags) {
      if (!out) {
        return STG_E_INVALIDPOINTER;
      }
      std::lock_guard guard {lock};
      *out = {};
      out->type = STGTY_STREAM;
      out->cbSize.QuadPart = size;
      out->grfMode = STGM_READ;
      if ((flags & STATFLAG_NONAME) == 0) {
        const auto bytes = (name.size() + 1) * sizeof(wchar_t);
        out->pwcsName = static_cast<LPOLESTR>(CoTaskMemAlloc(bytes));
        if (!out->pwcsName) {
          return E_OUTOFMEMORY;
        }
        std::memcpy(out->pwcsName, name.c_str(), bytes);
      }
      return S_OK;
    }

    HRESULT crate_stream_t::Clone(IStream **out) {
      if (!out) {
        return E_POINTER;
      }
      std::lock_guard guard {lock};
      // A fresh handle and a fresh position of its own, starting where this one
      // is. Sharing the handle would mean two readers moving one file pointer.
      auto *copy = new (std::nothrow) crate_stream_t {owner, transfer, name, size, position};
      if (!copy) {
        *out = nullptr;
        return E_OUTOFMEMORY;
      }
      *out = copy;
      return S_OK;
    }

    /**
     * @brief What `publish_promise` hands its thread, and gets back.
     *
     * Read only until `ready` is signalled. The thread copies everything it
     * needs before signalling, because the caller's frame goes away immediately
     * afterwards.
     */
    struct promise_start_t {
      std::vector<promise_entry_t> entries;
      HANDLE ready = nullptr;
      bool ok = false;
      DWORD sequence = 0;
    };

    /**
     * @brief Owns one promise for as long as anybody can reach it.
     *
     * The pump is the point. A cross-process call into an STA object is
     * dispatched by that thread's message loop, so this thread is what actually
     * serves Explorer's reads — and spends most of a paste blocked inside one.
     */
    DWORD WINAPI promise_thread(LPVOID parameter) {
      auto *start = static_cast<promise_start_t *>(parameter);

      const HRESULT initialised = OleInitialize(nullptr);
      if (FAILED(initialised)) {
        BOOST_LOG(warning) << "Clipboard promise could not enter an STA: 0x"sv
                           << util::hex(initialised).to_string_view();
        SetEvent(start->ready);
        return 0;
      }

      const auto generation = g_generation.fetch_add(1, std::memory_order_relaxed) + 1;
      // Moved before the event is signalled, because after that the caller's
      // frame is free to go away and `start` with it.
      auto *object = new (std::nothrow) crate_data_object_t {std::move(start->entries)};
      if (!object) {
        SetEvent(start->ready);
        OleUninitialize();
        return 0;
      }

      const HRESULT set = OleSetClipboard(object);
      start->ok = SUCCEEDED(set);
      start->sequence = GetClipboardSequenceNumber();
      // Nothing above this line may be touched after the caller is released.
      SetEvent(start->ready);

      if (FAILED(set)) {
        BOOST_LOG(warning) << "OleSetClipboard refused a promise: 0x"sv
                           << util::hex(set).to_string_view();
        object->Release();
        OleUninitialize();
        return 0;
      }

      for (;;) {
        // A wait rather than GetMessage, so retirement is noticed on a quiet
        // clipboard as well as a busy one.
        MsgWaitForMultipleObjectsEx(0, nullptr, 2000, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG message;
        while (PeekMessage(&message, nullptr, 0, 0, PM_REMOVE)) {
          if (message.message == WM_QUIT) {
            break;
          }
          TranslateMessage(&message);
          DispatchMessage(&message);
        }

        if (g_retire_through.load(std::memory_order_acquire) >= generation) {
          if (OleIsCurrentClipboard(object) == S_OK) {
            OleSetClipboard(nullptr);
          }
          break;
        }
        // Somebody else has taken the clipboard and nothing outside still holds
        // this object or one of its streams, so there is nothing left to serve.
        if (OleIsCurrentClipboard(object) != S_OK && object->only_ours()) {
          break;
        }
      }

      object->Release();
      OleUninitialize();
      return 0;
    }

  }  // namespace

  void set_fetcher(fetch_fn fetch) {
    std::lock_guard guard {g_fetch_lock};
    g_fetch = std::move(fetch);
  }

  bool publish_promise(std::vector<promise_entry_t> entries, DWORD &sequence) {
    sequence = 0;
    if (entries.empty()) {
      return false;
    }
    promise_start_t start;
    start.entries = std::move(entries);
    start.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!start.ready) {
      return false;
    }
    auto release = util::fail_guard([&]() {
      CloseHandle(start.ready);
    });

    HANDLE thread = CreateThread(nullptr, 0, promise_thread, &start, 0, nullptr);
    if (!thread) {
      return false;
    }
    // A **pumping** wait, and that is not a refinement.
    //
    // `OleSetClipboard` on the new thread calls `EmptyClipboard`, which
    // `SendMessage`s `WM_DESTROYCLIPBOARD` to the *current* clipboard owner —
    // and that owner is this thread's own window, because every text and file
    // write this process has made left it owning the clipboard. A plain
    // `WaitForSingleObject` pumps nothing, so that sent message cannot be
    // delivered while we sit here: the publish blocks until this wait times out,
    // reports failure, and nothing ever reaches the clipboard.
    //
    // Only *sent* messages are dispatched. A posted one could re-enter the
    // clipboard code — a queued write, a change notification — while a write is
    // half done, and this is the middle of one.
    const auto give_up_at = GetTickCount64() + PUBLISH_TIMEOUT_MS;
    bool published = false;
    for (;;) {
      const auto now = GetTickCount64();
      const DWORD remaining = now >= give_up_at
                                ? 0
                                : static_cast<DWORD>(give_up_at - now);
      const auto waited = MsgWaitForMultipleObjects(1, &start.ready, FALSE,
                                                   remaining, QS_SENDMESSAGE);
      if (waited == WAIT_OBJECT_0) {
        published = true;
        break;
      }
      if (waited == WAIT_OBJECT_0 + 1) {
        // The peek itself is what services the sent message; nothing is
        // removed, so the posted queue is left exactly as it was.
        MSG message;
        PeekMessage(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        continue;
      }
      break;  // Timed out, or the wait failed.
    }
    CloseHandle(thread);
    if (!published) {
      BOOST_LOG(warning) << "Clipboard promise did not publish in time"sv;
      // The thread is still running and still reading `start`, so this frame
      // cannot be allowed to go away. Still pumping, for the same reason.
      while (MsgWaitForMultipleObjects(1, &start.ready, FALSE, INFINITE,
                                       QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1) {
        MSG message;
        PeekMessage(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
      }
      return false;
    }
    sequence = start.sequence;
    return start.ok;
  }

  void retire_promises() {
    g_retire_through.store(g_generation.load(std::memory_order_acquire),
                           std::memory_order_release);
  }

}  // namespace platf::clipboard

#endif
