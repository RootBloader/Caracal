/**
 * @file file_handler.cpp
 * @brief Definitions for file handling functions.
 */

// standard includes
#include <filesystem>
#include <fstream>
#include <system_error>

#ifdef _WIN32
  #include <windows.h>
#else
  #include <fcntl.h>
  #include <unistd.h>
#endif

// local includes
#include "file_handler.h"
#include "logging.h"

namespace file_handler {
  std::string get_parent_directory(const std::string &path) {
    // remove any trailing path separators
    std::string trimmed_path = path;
    while (!trimmed_path.empty() && trimmed_path.back() == '/') {
      trimmed_path.pop_back();
    }

    std::filesystem::path p(trimmed_path);
    return p.parent_path().string();
  }

  bool make_directory(const std::string &path) {
    // first, check if the directory already exists
    if (std::filesystem::exists(path)) {
      return true;
    }

    return std::filesystem::create_directories(path);
  }

  std::string read_file(const char *path) {
    if (!std::filesystem::exists(path)) {
      BOOST_LOG(debug) << "Missing file: " << path;
      return {};
    }

    std::ifstream in(path);
    return std::string {(std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()};
  }

  int write_file(const char *path, const std::string_view &contents) {
    // Caracal: write atomically. Upstream truncated the destination in place with a
    // bare ofstream, so a crash mid-write left a truncated config and a headless host
    // restarted on defaults with nobody watching. We write a sibling temp file, flush
    // it to disk, then rename it over the target, which is atomic on a single volume.
    namespace fs = std::filesystem;
    std::error_code ec;

    fs::path target(path);
    fs::path tmp = target;
    tmp += ".caracal.tmp";

    {
      std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
      if (!out.is_open()) {
        BOOST_LOG(error) << "write_file: cannot open temp file: " << tmp.string();
        return -1;
      }
      out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
      out.flush();
      if (!out.good()) {
        BOOST_LOG(error) << "write_file: failed writing temp file: " << tmp.string();
        fs::remove(tmp, ec);
        return -1;
      }
    }

    // Flush the temp file's bytes to stable storage before the rename, so the rename
    // can never publish a name that points at data still sitting in a cache.
#ifdef _WIN32
    {
      HANDLE h = CreateFileW(tmp.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(h);
        CloseHandle(h);
      }
    }
    // MinGW's std::filesystem::rename maps to _wrename, which refuses to replace an
    // existing file, so use MoveFileEx with REPLACE_EXISTING for a true atomic swap.
    //
    // Replacing a file that is open elsewhere fails unless the opener allowed
    // deletes, and ordinary readers (the display helper reading its state, a virus
    // scanner looking at what was just written) do not. They let go within a
    // moment, so a sharing failure is retried briefly before the write is given up
    // on, which used to lose a state or config update outright.
    BOOL moved = FALSE;
    DWORD move_error = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 10; ++attempt) {
      moved = MoveFileExW(tmp.wstring().c_str(), target.wstring().c_str(),
                          MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
      if (moved) {
        break;
      }
      move_error = GetLastError();
      if (move_error != ERROR_SHARING_VIOLATION && move_error != ERROR_ACCESS_DENIED && move_error != ERROR_LOCK_VIOLATION) {
        break;
      }
      Sleep(50);
    }
    if (!moved) {
      BOOST_LOG(error) << "write_file: MoveFileEx failed for: " << target.string() << " (error " << move_error << ")";
      fs::remove(tmp, ec);
      return -1;
    }
#else
    {
      int fd = ::open(tmp.c_str(), O_WRONLY);
      if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
      }
    }
    fs::rename(tmp, target, ec);
    if (ec) {
      BOOST_LOG(error) << "write_file: rename failed for: " << target.string() << ": " << ec.message();
      fs::remove(tmp, ec);
      return -1;
    }
#endif

    return 0;
  }
}  // namespace file_handler
