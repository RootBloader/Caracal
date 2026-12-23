/**
 * @file tests/unit/test_service_main.cpp
 * @brief Tests for the service working-directory calculation.
 *
 * The old service wrapper lived in tools\ and stripped two path components to
 * reach the install root. Caracal.exe lives in the install root and strips one.
 * Getting this wrong sets the service's working directory to C:\Program Files,
 * and the only symptom is a service that starts, loops every three seconds and
 * writes nothing anywhere.
 */
#include <gtest/gtest.h>

#include "src/platform/windows/service_main.h"

TEST(ServiceMainInstallRoot, StripsOnlyTheFileName) {
  EXPECT_EQ(service_main::install_root_from_module_path(LR"(C:\Program Files\Caracal\Caracal.exe)"),
            LR"(C:\Program Files\Caracal)");
}

TEST(ServiceMainInstallRoot, HandlesABuildTreePath) {
  EXPECT_EQ(service_main::install_root_from_module_path(LR"(C:\src\caracal\build\Caracal.exe)"),
            LR"(C:\src\caracal\build)");
}

TEST(ServiceMainInstallRoot, AcceptsForwardSlashes) {
  EXPECT_EQ(service_main::install_root_from_module_path(L"C:/Program Files/Caracal/Caracal.exe"),
            L"C:/Program Files/Caracal");
}

TEST(ServiceMainInstallRoot, ReturnsABareNameUnchanged) {
  EXPECT_EQ(service_main::install_root_from_module_path(L"Caracal.exe"), L"Caracal.exe");
}
