# windows specific packaging
install(TARGETS sunshine RUNTIME DESTINATION "." COMPONENT application)
install(FILES "${CMAKE_SOURCE_DIR}/LICENSE" "${CMAKE_SOURCE_DIR}/NOTICE" DESTINATION "." COMPONENT application)

install(FILES "${CMAKE_SOURCE_DIR}/THIRD-PARTY-NOTICES.txt" DESTINATION "licenses" COMPONENT application)
# build-deps is not a submodule. The build only downloads its prebuilt FFmpeg
# (ffmpeg.cmake), so its license is kept in third-party/licenses/.
foreach(library IN ITEMS
        build-deps
        libdisplaydevice
        libvirtualdisplay
        moonlight-common-c
        nvapi
        Simple-Web-Server
        tray
        ViGEmClient)
    file(GLOB library_license
            "${CMAKE_SOURCE_DIR}/third-party/licenses/${library}.txt"
            "${CMAKE_SOURCE_DIR}/third-party/${library}/LICENSE"
            "${CMAKE_SOURCE_DIR}/third-party/${library}/LICENSE.txt"
            "${CMAKE_SOURCE_DIR}/third-party/${library}/License.txt")
    if(NOT library_license)
        message(FATAL_ERROR "third-party/${library} has no license file. Run git submodule update --init.")
    endif()
    list(GET library_license 0 library_license)
    install(FILES "${library_license}"
            DESTINATION "licenses"
            RENAME "${library}.txt"
            COMPONENT application)
endforeach()

# The settings UI, built by the caracal_app target, into app\. The whole publish
# directory goes in together: a self-contained publish lays Caracal.dll, the .NET
# runtime and the WPF native libraries out side by side, and none of it loads if
# they are separated. caracal_ui.cpp loads hostfxr.dll from app\ and adds app\ to
# the DLL search path first. It is part of the application component rather than
# an optional one, because the UI is not a second application any more; the host
# loads it in process.
install(DIRECTORY "${CARACAL_APP_PUBLISH_DIR}/"
        DESTINATION "app"
        COMPONENT application)

# Hardening: include zlib1.dll (loaded via LoadLibrary() in openssl's libcrypto.a)
install(FILES "${ZLIB}" DESTINATION "." COMPONENT application)

# ARM64: include minhook-detours DLL (shared library for ARM64)
if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64" AND DEFINED _MINHOOK_DLL)
    install(FILES "${_MINHOOK_DLL}" DESTINATION "." COMPONENT application)
endif()

# ViGEmBus installer
set(SUNSHINE_THIRD_PARTY_DIR "third-party")
set(VIGEMBUS_INSTALLER "${CMAKE_BINARY_DIR}/${SUNSHINE_THIRD_PARTY_DIR}/vigembus_installer.exe")
set(VIGEMBUS_DOWNLOAD_URL_1 "https://github.com/nefarius/ViGEmBus/releases/download")
set(VIGEMBUS_DOWNLOAD_URL_2 "v${VIGEMBUS_PACKAGED_V_2}/ViGEmBus_${VIGEMBUS_PACKAGED_V}_x64_x86_arm64.exe")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/${SUNSHINE_THIRD_PARTY_DIR}")
file(DOWNLOAD
        "${VIGEMBUS_DOWNLOAD_URL_1}/${VIGEMBUS_DOWNLOAD_URL_2}"
        ${VIGEMBUS_INSTALLER}
        SHOW_PROGRESS
        EXPECTED_HASH SHA256=155c50f1eec07bdc28d2f61a3e3c2c6c132fee7328412de224695f89143316bc
        TIMEOUT 60
)
install(FILES ${VIGEMBUS_INSTALLER}
        DESTINATION "${SUNSHINE_THIRD_PARTY_DIR}"
        RENAME "vigembus_installer.exe"
        COMPONENT gamepad)

# Keep the signed driver and catalog together. DisplayDriverSteps.cs manages
# the signing certificate in the Root and TrustedPublisher stores.
install(DIRECTORY "${SUNSHINE_SOURCE_ASSETS_DIR}/windows/drivers/sunshine/"
        DESTINATION "${SUNSHINE_THIRD_PARTY_DIR}/display-driver"
        COMPONENT display_driver)

# Without this optional payload, audio driver installation needs Steam's local files.
set(STEAM_AUDIO_DRIVER_SOURCE_DIR "${SUNSHINE_SOURCE_ASSETS_DIR}/windows/drivers/steam-audio")
if(EXISTS "${STEAM_AUDIO_DRIVER_SOURCE_DIR}/SteamStreamingSpeakers.inf")
    install(DIRECTORY "${STEAM_AUDIO_DRIVER_SOURCE_DIR}/"
            DESTINATION "${SUNSHINE_THIRD_PARTY_DIR}/steam-audio-drivers"
            COMPONENT steam_audio_driver)
else()
    message(WARNING
            "No Steam streaming audio drivers in ${STEAM_AUDIO_DRIVER_SOURCE_DIR}. "
            "Caracal will only be able to install them on machines that still have Steam's own copies.")
endif()

# Adding tools
install(TARGETS dxgi-info RUNTIME DESTINATION "tools" COMPONENT dxgi)
install(TARGETS audio-info RUNTIME DESTINATION "tools" COMPONENT audio)

# No sunshinesvc.exe here any more. The service is Caracal.exe --service.

# Out-of-process WGC capture helper
if (TARGET sunshine_wgc_capture)
    install(TARGETS sunshine_wgc_capture RUNTIME DESTINATION "tools" COMPONENT application)
endif()

# Display helper used for applying/reverting display settings
if (TARGET sunshine_display_helper)
    install(TARGETS sunshine_display_helper RUNTIME DESTINATION "tools" COMPONENT application)
endif()

# Mandatory scripts
install(DIRECTORY "${SUNSHINE_SOURCE_ASSETS_DIR}/windows/misc/service/"
        DESTINATION "scripts"
        COMPONENT assets)
install(DIRECTORY "${SUNSHINE_SOURCE_ASSETS_DIR}/windows/misc/migration/"
        DESTINATION "scripts"
        COMPONENT assets)
install(DIRECTORY "${SUNSHINE_SOURCE_ASSETS_DIR}/windows/misc/path/"
        DESTINATION "scripts"
        COMPONENT assets)

# Configurable options for the service
install(DIRECTORY "${SUNSHINE_SOURCE_ASSETS_DIR}/windows/misc/autostart/"
        DESTINATION "scripts"
        COMPONENT autostart)

# scripts
install(DIRECTORY "${SUNSHINE_SOURCE_ASSETS_DIR}/windows/misc/firewall/"
        DESTINATION "scripts"
        COMPONENT firewall)

# Caracal assets
install(DIRECTORY "${SUNSHINE_SOURCE_ASSETS_DIR}/windows/assets/"
        DESTINATION "${SUNSHINE_ASSETS_DIR}"
        COMPONENT assets)

# copy assets (excluding shaders) to build directory, for running without install
file(COPY "${SUNSHINE_SOURCE_ASSETS_DIR}/windows/assets/"
        DESTINATION "${CMAKE_BINARY_DIR}/assets"
        PATTERN "shaders" EXCLUDE)
# use junction for shaders directory
cmake_path(CONVERT "${SUNSHINE_SOURCE_ASSETS_DIR}/windows/assets/shaders"
        TO_NATIVE_PATH_LIST shaders_in_build_src_native)
cmake_path(CONVERT "${CMAKE_BINARY_DIR}/assets/shaders" TO_NATIVE_PATH_LIST shaders_in_build_dest_native)
execute_process(COMMAND cmd.exe /c mklink /J "${shaders_in_build_dest_native}" "${shaders_in_build_src_native}")

# One package: the .exe, built by cmake/packaging/windows_installer.cmake from
# the WPF project in caracal-installer/. Build it with
# `cmake --build build --target installer`. It has no component selection and
# installs everything; stopping a running host, the Start Menu entries and the
# shortcut cleanup are StopHostStep and ShortcutsStep in caracal-installer/.
include(${CMAKE_MODULE_PATH}/packaging/windows_installer.cmake)

