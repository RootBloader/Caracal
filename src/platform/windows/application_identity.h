/**
 * @file src/platform/windows/application_identity.h
 * @brief Shared Windows identity for Caracal's cooperating processes.
 */
#pragma once

namespace application_identity {
  inline constexpr wchar_t app_user_model_id[] = L"RootBloader.Caracal";

  /**
   * @brief Assign the Caracal AppUserModelID to the calling process.
   * @return Whether Windows accepted the identity.
   */
  bool establish();
}  // namespace application_identity
