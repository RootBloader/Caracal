# windows specific compile definitions

enable_language(RC)
set(CMAKE_RC_COMPILER windres)
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static")

# The prebuilt FFmpeg archive and MSYS2's static libraries carry DWARF debug
# info: 44 MB across Caracal.exe and the four tools in 2.5.0. Caracal's own
# sources compile without -g and nothing reads DWARF at runtime, so Release
# links drop it. The COFF symbol table stays, so gdb still shows function names.
set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE} -Wl,--strip-debug")

# gcc complains about misleading indentation in some mingw includes
list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-misleading-indentation)

# Disable warnings for Windows ARM64
if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64")
    list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-dll-attribute-on-redeclaration)  # Boost
    list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-unknown-warning-option)  # ViGEmClient
    list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-unused-variable)  # Boost
endif()

# see gcc bug 98723. Simple-Web-Server's server_http.hpp, which nvhttp.h and
# httpcommon.cpp include, switches its path matching to boost::regex on this.
add_definitions(-DUSE_BOOST_REGEX)

# curl
add_definitions(-DCURL_STATICLIB)
include_directories(SYSTEM ${CURL_STATIC_INCLUDE_DIRS})
link_directories(${CURL_STATIC_LIBRARY_DIRS})

# miniupnpc
add_definitions(-DMINIUPNP_STATICLIB)

# extra tools/binaries for audio/display devices
add_subdirectory(tools)  # todo - this is temporary, only tools for Windows are needed, for now

# nvidia
include_directories(SYSTEM "${CMAKE_SOURCE_DIR}/third-party/nvapi")
file(GLOB NVPREFS_FILES CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/third-party/nvapi/*.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/nvprefs/*.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/nvprefs/*.h")

# vigem
include_directories(SYSTEM "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/include")
include_directories(SYSTEM "${CMAKE_SOURCE_DIR}/third-party")
set(SUNSHINE_WINDOWS_VDISPLAY_SOURCES
        "${CMAKE_SOURCE_DIR}/src/platform/windows/color_profile_recovery.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/sdr_white_level.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/virtual_display.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/virtual_display_sunshine.cpp")

# sunshine icon
if(NOT DEFINED SUNSHINE_ICON_PATH)
    set(SUNSHINE_ICON_PATH "${CMAKE_SOURCE_DIR}/caracal.ico")
endif()

# Create a separate object library for the RC file with minimal includes
add_library(sunshine_rc_object OBJECT "${CMAKE_SOURCE_DIR}/src/platform/windows/windows.rc")

# Set minimal properties for RC compilation - only what's needed for the resource file
# Otherwise compilation can fail due to "line too long" errors
set_target_properties(sunshine_rc_object PROPERTIES
    COMPILE_DEFINITIONS "PROJECT_ICON_PATH=${SUNSHINE_ICON_PATH};PROJECT_MANIFEST_PATH=${CMAKE_SOURCE_DIR}/src_assets/windows/misc/caracal.manifest;PROJECT_NAME=${PROJECT_NAME};PROJECT_VENDOR=${SUNSHINE_PUBLISHER_NAME};PROJECT_VERSION=${PROJECT_VERSION};PROJECT_VERSION_MAJOR=${PROJECT_VERSION_MAJOR};PROJECT_VERSION_MINOR=${PROJECT_VERSION_MINOR};PROJECT_VERSION_PATCH=${PROJECT_VERSION_PATCH};RC_VERSION_BUILD=${RC_VERSION_BUILD};RC_VERSION_REVISION=${RC_VERSION_REVISION}"  # cmake-lint: disable=C0301
    INCLUDE_DIRECTORIES ""
)

# ViGEmBus version
set(VIGEMBUS_PACKAGED_V "1.21.442")
set(VIGEMBUS_PACKAGED_V_2 "${VIGEMBUS_PACKAGED_V}.0")
list(APPEND SUNSHINE_DEFINITIONS VIGEMBUS_PACKAGED_VERSION="${VIGEMBUS_PACKAGED_V_2}")

set(PLATFORM_TARGET_FILES
        "${CMAKE_SOURCE_DIR}/src/platform/windows/publish.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/application_identity.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/application_identity.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/caracal_ui.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/caracal_ui.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/caracal_ui_ipc.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/caracal_ui_ipc.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/service_main.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/service_main.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/misc.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/misc.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/pipes.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/pipes.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/misc_utils.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/misc_utils.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/process_handler.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/process_handler.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/display_settings_client.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/display_settings_client.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/ipc_session.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/ipc_session.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_helper_coordinator.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_helper_coordinator.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_helper_request_helpers.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_helper_request_helpers.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_helper_integration.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_helper_integration.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_helper_session_deferral.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_helper_session_deferral.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/virtual_display.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/virtual_display_cleanup.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/virtual_display_cleanup.cpp"
        ${SUNSHINE_WINDOWS_VDISPLAY_SOURCES}
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_helper_watchdog.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_helper_watchdog.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/playnite_integration.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/clipboard.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/clipboard.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/clipboard_formats.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/clipboard_formats.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/clipboard_host.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/clipboard_promise.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/clipboard_promise.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/foreground_app.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/foreground_app.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/game_activity.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/game_activity.cpp"
        "${CMAKE_SOURCE_DIR}/tools/playnite_launcher/focus_utils.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/input.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_base.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_vram.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_vram.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_ram.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_wgc.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/audio.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/audio_timing.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/capture_target.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/default_roles.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/mic_decoder.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/mic_decoder.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/mic_reopen.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/steam_audio.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/utf_utils.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/utf_utils.h"
        "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/src/ViGEmClient.cpp"
        "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/include/ViGEm/Client.h"
        "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/include/ViGEm/Common.h"
        "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/include/ViGEm/Util.h"
        "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/include/ViGEm/km/BusShared.h"
        ${NVPREFS_FILES})

set(OPENSSL_LIBRARIES
        libssl.a
        libcrypto.a)

list(PREPEND PLATFORM_LIBRARIES
        ${CURL_STATIC_LIBRARIES}
        avrt
        d3d11
        # OleInitialize, for the STA thread the in-process UI runs on. The two
        # helper exes link ole32 in tools/CMakeLists.txt; the host never did.
        ole32
        D3DCompiler
        dwmapi
        dxgi
        iphlpapi
        ksuser
        libssp.a
        libstdc++.a
        libwinpthread.a
        minhook::minhook
        ntdll
        setupapi
        shlwapi
        shell32
        crypt32
        taskschd
        synchronization.lib
        userenv
        # The Windows Imaging Component, for images on the clipboard: PNG and
        # bitmaps in both directions, and TIFF, JPEG and HEIC from the Mac.
        uuid
        windowscodecs
        ws2_32
        wsock32
)
