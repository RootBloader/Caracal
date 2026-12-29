# The Caracal installer: one WPF executable built from caracal-installer/, with
# the install tree appended to it. package-installer.ps1 stages that tree with
# `cmake --install`, which runs the install() rules in windows.cmake. Every
# component installs; the installer has no component selection.

find_program(POWERSHELL_EXECUTABLE
        NAMES pwsh.exe powershell.exe
        HINTS "C:/Program Files/PowerShell/7" "C:/Windows/System32/WindowsPowerShell/v1.0")

if(NOT POWERSHELL_EXECUTABLE)
    message(FATAL_ERROR "PowerShell was not found, and the installer cannot be packaged without it.")
endif()

set(CARACAL_INSTALLER_SOURCE_DIR "${CMAKE_SOURCE_DIR}/caracal-installer")
set(CARACAL_INSTALLER_PROJECT "${CARACAL_INSTALLER_SOURCE_DIR}/Caracal.Installer.csproj")

set(CARACAL_INSTALLER_OUTPUT
        "${CMAKE_BINARY_DIR}/cpack_artifacts/Caracal-${CMAKE_PROJECT_VERSION}-installer.exe")

file(GLOB_RECURSE CARACAL_INSTALLER_SOURCES CONFIGURE_DEPENDS
        "${CARACAL_INSTALLER_SOURCE_DIR}/*.cs"
        "${CARACAL_INSTALLER_SOURCE_DIR}/*.xaml"
        "${CARACAL_INSTALLER_SOURCE_DIR}/*.csproj"
        "${CARACAL_INSTALLER_SOURCE_DIR}/*.manifest"
        "${CARACAL_INSTALLER_SOURCE_DIR}/*.ps1")

# Same reason as caracal_app: bin/ and obj/ hold dotnet's own output, and globbing
# those in would make the target depend on files it writes itself.
list(FILTER CARACAL_INSTALLER_SOURCES EXCLUDE REGEX "/(bin|obj)/")

# Not part of ALL. Packaging stages the whole install tree and republishes a
# 66 MB self-contained binary, which is minutes of work nobody editing video.cpp
# wants on every build. `cmake --build build --target installer` when a package is
# actually wanted, which is what the release script calls.
add_custom_target(installer
        COMMAND "${POWERSHELL_EXECUTABLE}"
                -NoProfile
                -ExecutionPolicy Bypass
                -File "${CARACAL_INSTALLER_SOURCE_DIR}/package-installer.ps1"
                -BuildDir "${CMAKE_BINARY_DIR}"
                -InstallerProject "${CARACAL_INSTALLER_PROJECT}"
                -OutputExe "${CARACAL_INSTALLER_OUTPUT}"
                -Version "${CMAKE_PROJECT_VERSION}"
                -DotnetExe "${DOTNET_EXECUTABLE}"
        DEPENDS ${CARACAL_INSTALLER_SOURCES}
        COMMENT "Packaging Caracal-${CMAKE_PROJECT_VERSION}-installer.exe"
        VERBATIM
        USES_TERMINAL)

# The package is only meaningful against a built tree, since `cmake --install`
# copies what the targets produced.
add_dependencies(installer sunshine caracal_app)
