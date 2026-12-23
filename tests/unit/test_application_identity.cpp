/**
 * @file tests/unit/test_application_identity.cpp
 * @brief Tests for Caracal's shared Windows application identity.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shobjidl.h>

#include <gtest/gtest.h>

#include "src/platform/windows/application_identity.h"

TEST(ApplicationIdentity, WindowsReportsTheSharedCaracalIdentity) {
  ASSERT_TRUE(application_identity::establish());

  PWSTR actual = nullptr;
  const HRESULT result = GetCurrentProcessExplicitAppUserModelID(&actual);
  ASSERT_EQ(result, S_OK);
  ASSERT_NE(actual, nullptr);

  EXPECT_STREQ(actual, application_identity::app_user_model_id);
  CoTaskMemFree(actual);
}
