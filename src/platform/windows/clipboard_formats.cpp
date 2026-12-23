/**
 * @file src/platform/windows/clipboard_formats.cpp
 * @brief Image conversions between the Mac's pasteboard types and the formats
 * Windows applications read.
 */
#ifdef _WIN32

  // local includes
  #include "clipboard_formats.h"

  #include "src/logging.h"
  #include "src/utility.h"

  // standard includes
  #include <algorithm>
  #include <cctype>
  #include <cstdint>
  #include <cstring>
  #include <cwctype>
  #include <optional>
  #include <vector>

  // platform includes
  // clang-format off
  #include <winsock2.h>
  #include <windows.h>
  #include <objbase.h>
  #include <wincodec.h>
  #include <wincrypt.h>
  // clang-format on

using namespace std::literals;

namespace platf::clipboard_formats {

  namespace {

    /**
     * @brief The largest image turned into a bitmap, in pixels.
     *
     * A bitmap is four bytes a pixel whatever the source compressed to, so a
     * small PNG can ask for a very large allocation. Forty million pixels is a
     * 6K display at twice its size, and a 160 MB block.
     */
    constexpr std::uint64_t MAX_PIXELS = 40'000'000;

    /// Owns one COM reference.
    template<class T>
    struct com_t {
      T *p = nullptr;

      com_t() = default;
      com_t(const com_t &) = delete;
      com_t &operator=(const com_t &) = delete;

      ~com_t() {
        if (p) {
          p->Release();
        }
      }

      T **put() {
        return &p;
      }

      T *operator->() const {
        return p;
      }
    };

    /**
     * @brief COM for the length of one conversion.
     *
     * The clipboard window's thread may or may not have COM already, in either
     * apartment. WIC works in both, so an apartment that is already there is
     * used as it is, and one this entered is left again.
     */
    struct com_scope_t {
      HRESULT result;

      com_scope_t():
          result {CoInitializeEx(nullptr, COINIT_MULTITHREADED)} {
      }

      ~com_scope_t() {
        if (SUCCEEDED(result)) {
          CoUninitialize();
        }
      }

      bool usable() const {
        return SUCCEEDED(result) || result == RPC_E_CHANGED_MODE;
      }
    };

    bool make_factory(com_t<IWICImagingFactory> &factory) {
      const auto made = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                         IID_PPV_ARGS(factory.put()));
      if (FAILED(made)) {
        BOOST_LOG(warning) << "Clipboard: the imaging component is unavailable: 0x"sv
                           << util::hex(made).to_string_view();
        return false;
      }
      return true;
    }

    /// The first frame of an encoded image. `encoded` must outlive `frame`.
    bool decode(IWICImagingFactory *factory, std::string_view encoded, com_t<IWICBitmapFrameDecode> &frame) {
      if (encoded.empty() || encoded.size() > MAXDWORD) {
        return false;
      }
      com_t<IWICStream> stream;
      if (FAILED(factory->CreateStream(stream.put()))) {
        return false;
      }
      // Read only; the cast is what the signature asks for, not a write.
      auto *bytes = reinterpret_cast<BYTE *>(const_cast<char *>(encoded.data()));
      if (FAILED(stream->InitializeFromMemory(bytes, static_cast<DWORD>(encoded.size())))) {
        return false;
      }
      com_t<IWICBitmapDecoder> decoder;
      const auto opened = factory->CreateDecoderFromStream(stream.p, nullptr, WICDecodeMetadataCacheOnDemand, decoder.put());
      if (FAILED(opened)) {
        BOOST_LOG(info) << "Clipboard: no codec here reads this image: 0x"sv
                        << util::hex(opened).to_string_view();
        return false;
      }
      return SUCCEEDED(decoder->GetFrame(0, frame.put()));
    }

    /// `source` in another pixel format. The converter keeps `source` alive.
    bool convert(IWICImagingFactory *factory, IWICBitmapSource *source, const WICPixelFormatGUID &format,
                 com_t<IWICFormatConverter> &converted) {
      if (FAILED(factory->CreateFormatConverter(converted.put()))) {
        return false;
      }
      return SUCCEEDED(converted->Initialize(source, format, WICBitmapDitherTypeNone, nullptr, 0.0,
                                             WICBitmapPaletteTypeCustom));
    }

    bool encode_png(IWICImagingFactory *factory, IWICBitmapSource *source, std::string &png) {
      com_t<IStream> memory;
      if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, memory.put()))) {
        return false;
      }
      com_t<IWICBitmapEncoder> encoder;
      if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put())) ||
          FAILED(encoder->Initialize(memory.p, WICBitmapEncoderNoCache))) {
        return false;
      }
      com_t<IWICBitmapFrameEncode> frame;
      if (FAILED(encoder->CreateNewFrame(frame.put(), nullptr)) || FAILED(frame->Initialize(nullptr))) {
        return false;
      }
      UINT width = 0;
      UINT height = 0;
      if (FAILED(source->GetSize(&width, &height)) || FAILED(frame->SetSize(width, height))) {
        return false;
      }

      // The encoder is offered the source's own format and answers with the
      // nearest it can write; anything else is converted first rather than
      // left to `WriteSource`, which does not convert on every Windows.
      WICPixelFormatGUID have {};
      if (FAILED(source->GetPixelFormat(&have))) {
        return false;
      }
      WICPixelFormatGUID want = have;
      if (FAILED(frame->SetPixelFormat(&want))) {
        return false;
      }
      com_t<IWICFormatConverter> fitted;
      IWICBitmapSource *writing = source;
      if (!IsEqualGUID(want, have)) {
        if (!convert(factory, source, want, fitted)) {
          return false;
        }
        writing = fitted.p;
      }
      if (FAILED(frame->WriteSource(writing, nullptr)) || FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
        return false;
      }

      STATSTG stat {};
      HGLOBAL global = nullptr;
      if (FAILED(memory->Stat(&stat, STATFLAG_NONAME)) || FAILED(GetHGlobalFromStream(memory.p, &global))) {
        return false;
      }
      const auto *bytes = static_cast<const char *>(GlobalLock(global));
      if (!bytes) {
        return false;
      }
      png.assign(bytes, static_cast<std::size_t>(stat.cbSize.QuadPart));
      GlobalUnlock(global);
      return !png.empty();
    }

    /// A `CF_DIB` block with the file header a `.bmp` has, so WIC can read it.
    bool bmp_from_dib(std::string_view dib, std::string &bmp) {
      BITMAPINFOHEADER header {};
      if (dib.size() < sizeof(header)) {
        return false;
      }
      std::memcpy(&header, dib.data(), sizeof(header));
      if (header.biSize < sizeof(header) || header.biSize >= dib.size()) {
        return false;
      }
      // The pixels start after the header, the three or four masks a plain
      // info header is followed by when it uses bitfields (a V4 or V5 header
      // carries them inside itself), and the colour table.
      std::uint64_t masks = 0;
      if (header.biSize == sizeof(header)) {
        if (header.biCompression == BI_BITFIELDS) {
          masks = 3 * sizeof(DWORD);
        } else if (header.biCompression == 6 /* BI_ALPHABITFIELDS */) {
          masks = 4 * sizeof(DWORD);
        }
      }
      std::uint64_t colours = header.biClrUsed;
      if (colours == 0 && header.biBitCount > 0 && header.biBitCount <= 8) {
        colours = 1ull << header.biBitCount;
      }
      const std::uint64_t offset = sizeof(BITMAPFILEHEADER) + header.biSize + masks + colours * sizeof(RGBQUAD);
      if (offset >= sizeof(BITMAPFILEHEADER) + dib.size()) {
        return false;
      }

      BITMAPFILEHEADER file {};
      file.bfType = 0x4D42;  // "BM"
      file.bfSize = static_cast<DWORD>(sizeof(file) + dib.size());
      file.bfOffBits = static_cast<DWORD>(offset);
      bmp.resize(sizeof(file) + dib.size());
      std::memcpy(bmp.data(), &file, sizeof(file));
      std::memcpy(bmp.data() + sizeof(file), dib.data(), dib.size());
      return true;
    }

    /// The largest single picture inlined into copied HTML.
    constexpr std::size_t MAX_INLINE_PICTURE = 16 * 1024 * 1024;

    bool starts_with_nocase(std::string_view text, std::string_view prefix) {
      if (text.size() < prefix.size()) {
        return false;
      }
      for (std::size_t i = 0; i < prefix.size(); i++) {
        if (std::tolower(static_cast<unsigned char>(text[i])) != std::tolower(static_cast<unsigned char>(prefix[i]))) {
          return false;
        }
      }
      return true;
    }

    int hex_digit(char c) {
      if (c >= '0' && c <= '9') {
        return c - '0';
      }
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    }

    /// The Windows path a `file:` URL names, or nothing for one that is not a
    /// path on a local drive.
    ///
    /// The HTML being read is whatever a web page or document put on the
    /// clipboard, so a `file://server/share/x.png` in it is a page asking this
    /// process to open a connection to a server of the page's choosing, and
    /// Windows answers a share by sending the signed-in user's NTLM
    /// credentials. Only `X:\` paths are followed.
    std::optional<std::wstring> path_from_file_url(std::string_view url) {
      if (!starts_with_nocase(url, "file:")) {
        return std::nullopt;
      }
      std::string raw {url.substr(5)};
      // Attribute values arrive HTML-escaped.
      for (std::size_t at = raw.find("&amp;"); at != std::string::npos; at = raw.find("&amp;", at + 1)) {
        raw.replace(at, 5, "&");
      }
      std::string decoded;
      for (std::size_t i = 0; i < raw.size(); i++) {
        if (raw[i] == '%' && i + 2 < raw.size() && hex_digit(raw[i + 1]) >= 0 && hex_digit(raw[i + 2]) >= 0) {
          decoded.push_back(static_cast<char>(hex_digit(raw[i + 1]) * 16 + hex_digit(raw[i + 2])));
          i += 2;
        } else {
          decoded.push_back(raw[i]);
        }
      }
      std::string path;
      if (decoded.rfind("///", 0) == 0) {
        path = decoded.substr(3);  // file:///C:/...
      } else if (decoded.rfind("//", 0) == 0) {
        // file://host/path. Only this machine's own name makes it a local file;
        // any other host is a network share.
        const auto slash = decoded.find('/', 2);
        if (slash == std::string::npos) {
          return std::nullopt;
        }
        std::string host = decoded.substr(2, slash - 2);
        std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) {
          return static_cast<char>(std::tolower(c));
        });
        if (host != "localhost") {
          return std::nullopt;
        }
        path = decoded.substr(slash + 1);  // file://localhost/C:/...
      } else if (decoded.rfind("/", 0) == 0) {
        path = decoded.substr(1);
      } else {
        path = decoded;
      }
      std::replace(path.begin(), path.end(), '/', '\\');
      // Checked on the decoded and normalised text, because `%5C%5C` and
      // `///\\server` both turn into a UNC path only after the steps above.
      if (path.size() < 3 || !std::isalpha(static_cast<unsigned char>(path[0])) || path[1] != ':' || path[2] != '\\') {
        return std::nullopt;
      }
      const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()), nullptr, 0);
      if (length <= 0) {
        return std::nullopt;
      }
      std::wstring wide(static_cast<std::size_t>(length), L'\0');
      MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()), wide.data(), length);
      return wide;
    }

    /// The type of a picture a Mac can show, by its extension.
    const char *picture_type(const std::wstring &path) {
      const auto dot = path.find_last_of(L'.');
      if (dot == std::wstring::npos) {
        return nullptr;
      }
      std::wstring extension = path.substr(dot + 1);
      std::transform(extension.begin(), extension.end(), extension.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
      });
      if (extension == L"png") {
        return "image/png";
      }
      if (extension == L"jpg" || extension == L"jpeg") {
        return "image/jpeg";
      }
      if (extension == L"gif") {
        return "image/gif";
      }
      if (extension == L"bmp") {
        return "image/bmp";
      }
      if (extension == L"webp") {
        return "image/webp";
      }
      return nullptr;  // EMF, WMF and the rest: nothing on the Mac draws them in HTML.
    }

    bool read_whole_file(const std::wstring &path, std::string &out) {
      HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (file == INVALID_HANDLE_VALUE) {
        return false;
      }
      LARGE_INTEGER size {};
      bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0 &&
                static_cast<std::uint64_t>(size.QuadPart) <= MAX_INLINE_PICTURE;
      if (ok) {
        out.resize(static_cast<std::size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(file, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size();
      }
      CloseHandle(file);
      return ok;
    }

    std::string base64(std::string_view bytes) {
      DWORD length = 0;
      const auto *data = reinterpret_cast<const BYTE *>(bytes.data());
      const DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
      if (!CryptBinaryToStringA(data, static_cast<DWORD>(bytes.size()), flags, nullptr, &length) || length == 0) {
        return {};
      }
      std::string out(length, '\0');
      if (!CryptBinaryToStringA(data, static_cast<DWORD>(bytes.size()), flags, out.data(), &length)) {
        return {};
      }
      out.resize(length);
      return out;
    }

  }  // namespace

  std::size_t inline_local_images(std::string &html, std::size_t budget) {
    struct replacement_t {
      std::size_t start;
      std::size_t length;
      std::string value;
    };

    std::vector<replacement_t> found;
    std::size_t spent = 0;
    std::size_t at = 0;
    while ((at = html.find_first_of("sS", at)) != std::string::npos) {
      const auto here = at;
      at++;
      // `src` as an attribute of its own, not the end of `data-src`.
      if (!starts_with_nocase(std::string_view {html}.substr(here), "src") ||
          here == 0 || !std::isspace(static_cast<unsigned char>(html[here - 1]))) {
        continue;
      }
      auto cursor = here + 3;
      while (cursor < html.size() && std::isspace(static_cast<unsigned char>(html[cursor]))) {
        cursor++;
      }
      if (cursor >= html.size() || html[cursor] != '=') {
        continue;
      }
      cursor++;
      while (cursor < html.size() && std::isspace(static_cast<unsigned char>(html[cursor]))) {
        cursor++;
      }
      if (cursor >= html.size() || (html[cursor] != '"' && html[cursor] != '\'')) {
        continue;
      }
      const auto quote = html[cursor];
      const auto end = html.find(quote, cursor + 1);
      if (end == std::string::npos) {
        break;
      }
      at = end + 1;
      const auto value = std::string_view {html}.substr(cursor + 1, end - cursor - 1);
      const auto path = path_from_file_url(value);
      if (!path) {
        continue;
      }
      const auto *type = picture_type(*path);
      std::string bytes;
      if (!type || !read_whole_file(*path, bytes)) {
        continue;
      }
      auto inlined = "data:" + std::string {type} + ";base64," + base64(bytes);
      if (inlined.size() <= std::strlen("data:;base64,") + std::strlen(type) || spent + inlined.size() > budget) {
        continue;
      }
      spent += inlined.size();
      found.push_back({cursor + 1, end - cursor - 1, std::move(inlined)});
    }
    // From the end, so each position is still where it was found.
    for (auto it = found.rbegin(); it != found.rend(); ++it) {
      html.replace(it->start, it->length, it->value);
    }
    return found.size();
  }

  bool png_from_image(std::string_view encoded, std::string &png) {
    com_scope_t com;
    com_t<IWICImagingFactory> factory;
    if (!com.usable() || !make_factory(factory)) {
      return false;
    }
    com_t<IWICBitmapFrameDecode> frame;
    if (!decode(factory.p, encoded, frame)) {
      return false;
    }
    return encode_png(factory.p, frame.p, png);
  }

  bool dib_from_image(std::string_view encoded, std::string &dib) {
    com_scope_t com;
    com_t<IWICImagingFactory> factory;
    if (!com.usable() || !make_factory(factory)) {
      return false;
    }
    com_t<IWICBitmapFrameDecode> frame;
    if (!decode(factory.p, encoded, frame)) {
      return false;
    }
    UINT width = 0;
    UINT height = 0;
    if (FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0) {
      return false;
    }
    if (static_cast<std::uint64_t>(width) * height > MAX_PIXELS) {
      BOOST_LOG(info) << "Clipboard: an image of "sv << width << 'x' << height
                      << " is too large to offer as a bitmap; it goes on as PNG only"sv;
      return false;
    }

    // Premultiplied, so compositing over white is one addition: a pixel's
    // colour already carries its alpha, and white fills the rest.
    com_t<IWICFormatConverter> premultiplied;
    if (!convert(factory.p, frame.p, GUID_WICPixelFormat32bppPBGRA, premultiplied)) {
      return false;
    }
    const UINT stride = width * 4;
    std::vector<BYTE> pixels(static_cast<std::size_t>(stride) * height);
    if (FAILED(premultiplied->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data()))) {
      return false;
    }

    BITMAPINFOHEADER header {};
    header.biSize = sizeof(header);
    header.biWidth = static_cast<LONG>(width);
    // Positive: bottom-up, the orientation every reader of a bitmap accepts.
    header.biHeight = static_cast<LONG>(height);
    header.biPlanes = 1;
    header.biBitCount = 32;
    header.biCompression = BI_RGB;
    header.biSizeImage = static_cast<DWORD>(pixels.size());

    dib.resize(sizeof(header) + pixels.size());
    std::memcpy(dib.data(), &header, sizeof(header));
    auto *out = reinterpret_cast<BYTE *>(dib.data() + sizeof(header));
    for (UINT row = 0; row < height; row++) {
      const BYTE *from = pixels.data() + static_cast<std::size_t>(height - 1 - row) * stride;
      BYTE *to = out + static_cast<std::size_t>(row) * stride;
      for (UINT x = 0; x < width; x++) {
        const BYTE alpha = from[3];
        const BYTE white = static_cast<BYTE>(255 - alpha);
        to[0] = static_cast<BYTE>(from[0] + white);
        to[1] = static_cast<BYTE>(from[1] + white);
        to[2] = static_cast<BYTE>(from[2] + white);
        to[3] = 255;
        from += 4;
        to += 4;
      }
    }
    return true;
  }

  bool png_from_dib(std::string_view dib, std::string &png) {
    std::string bmp;
    if (!bmp_from_dib(dib, bmp)) {
      return false;
    }
    return png_from_image(bmp, png);
  }

}  // namespace platf::clipboard_formats

#endif
