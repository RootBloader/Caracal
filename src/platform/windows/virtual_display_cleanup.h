#pragma once

#include <string_view>

namespace platf::virtual_display_cleanup {
  // Remove every virtual display, then restore the host's display layout: through
  // the display helper, or from the Windows display database if it can't be reached.
  void run(std::string_view reason);
}  // namespace platf::virtual_display_cleanup
