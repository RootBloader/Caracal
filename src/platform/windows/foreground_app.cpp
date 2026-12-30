/**
 * @file src/platform/windows/foreground_app.cpp
 */

#include "foreground_app.h"

#include <cwchar>

namespace platf::foreground_app {
  namespace {

    bool foreground_window_is_windows_shell(HWND hwnd) {
      wchar_t class_name[256] {};
      if (!GetClassNameW(hwnd, class_name, static_cast<int>(sizeof(class_name) / sizeof(class_name[0])))) {
        return false;
      }

      return wcscmp(class_name, L"Progman") == 0 ||
             wcscmp(class_name, L"WorkerW") == 0 ||
             wcscmp(class_name, L"SHELLDLL_DefView") == 0 ||
             wcscmp(class_name, L"Shell_TrayWnd") == 0 ||
             wcscmp(class_name, L"Shell_SecondaryTrayWnd") == 0;
    }

  }  // namespace

  bool fullscreen_on_capture_display(const RECT &capture_rect) {
    HWND hwnd = GetForegroundWindow();
    if (!hwnd || hwnd == GetDesktopWindow() || hwnd == GetShellWindow()) {
      return false;
    }
    if (foreground_window_is_windows_shell(hwnd)) {
      return false;
    }
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
      return false;
    }

    const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & (WS_CAPTION | WS_THICKFRAME)) != 0) {
      return false;
    }

    RECT window_rect {};
    if (!GetWindowRect(hwnd, &window_rect)) {
      return false;
    }

    RECT intersection {};
    if (!IntersectRect(&intersection, &window_rect, &capture_rect)) {
      return false;
    }

    const auto capture_area = static_cast<long long>(capture_rect.right - capture_rect.left) *
                              static_cast<long long>(capture_rect.bottom - capture_rect.top);
    const auto intersection_area = static_cast<long long>(intersection.right - intersection.left) *
                                   static_cast<long long>(intersection.bottom - intersection.top);
    return capture_area > 0 && intersection_area * 100 >= capture_area * 90;
  }

}  // namespace platf::foreground_app
