/**
 * @file src/platform/windows/clipboard_formats.h
 * @brief Image conversions between the Mac's pasteboard types and the formats
 * Windows applications read.
 *
 * A Mac copies an image as PNG or TIFF, sometimes JPEG or HEIC. Windows
 * applications look for "PNG" first and fall back to a device-independent
 * bitmap, and plenty (Paint, most games' chat boxes, older Office) read only
 * the bitmap. So a copy from the Mac goes on as both, and a copy made here that
 * offers only a bitmap is turned into PNG before it travels, because nothing on
 * a Mac reads a bitmap.
 *
 * Every call decodes and encodes through the Windows Imaging Component, which
 * also means HEIC works exactly when the HEIF extension from the Store is
 * installed, and not otherwise.
 */
#pragma once

#ifdef _WIN32

  // standard includes
  #include <cstddef>
  #include <string>
  #include <string_view>

namespace platf::clipboard_formats {

  /**
   * @brief Decode an image in any format Windows has a codec for, and encode it
   * as PNG.
   */
  bool png_from_image(std::string_view encoded, std::string &png);

  /**
   * @brief Decode an image and lay it out as a `CF_DIB` block.
   *
   * 32 bits a pixel, bottom-up, `BI_RGB`, with transparency composited over
   * white and every pixel opaque. A bitmap's fourth byte means alpha to some
   * readers and nothing to others; opaque is the one answer both read the same
   * way, and the PNG beside it keeps the real transparency for the readers that
   * want it. Windows derives `CF_DIBV5` and `CF_BITMAP` from this on request.
   */
  bool dib_from_image(std::string_view encoded, std::string &dib);

  /**
   * @brief Encode a `CF_DIB` block as PNG.
   */
  bool png_from_dib(std::string_view dib, std::string &png);

  /**
   * @brief Put the local pictures an HTML fragment names by path inside it.
   *
   * Word and Outlook copy HTML whose pictures are temporary files,
   * `src="file:///C:/Users/.../clip_image002.png"`. Nothing on the Mac can
   * open those, so each is read here while it still exists and becomes a
   * `data:` URL. Web addresses are left alone; the Mac fetches those.
   *
   * @param budget The most bytes the inlined pictures may add.
   * @return How many pictures were inlined.
   */
  std::size_t inline_local_images(std::string &html, std::size_t budget);

}  // namespace platf::clipboard_formats

#endif
