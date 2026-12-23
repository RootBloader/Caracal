/**
 * @file src/platform/windows/application_identity.cpp
 * @brief Gives every Caracal process mode one Windows application identity.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shobjidl.h>

#include "src/platform/windows/application_identity.h"

namespace application_identity {
  bool establish() {
    return SUCCEEDED(SetCurrentProcessExplicitAppUserModelID(app_user_model_id));
  }
}  // namespace application_identity
