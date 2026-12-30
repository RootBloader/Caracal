# windows specific target definitions
set_target_properties(sunshine PROPERTIES LINK_SEARCH_START_STATIC 1)

# Caracal: the host binary is Caracal.exe on Windows. The CMake target keeps its
# internal name sunshine, and so do the ~190 SUNSHINE_* variables, because none
# of them is visible to a user and renaming them is a large merge-conflict
# surface against upstream. install(TARGETS sunshine ...) picks OUTPUT_NAME up
# on its own; do not add a RENAME there.
set_target_properties(sunshine PROPERTIES OUTPUT_NAME Caracal)
set(CMAKE_FIND_LIBRARY_SUFFIXES ".dll")
find_library(ZLIB ZLIB1)
list(APPEND SUNSHINE_EXTERNAL_LIBRARIES
        $<TARGET_OBJECTS:sunshine_rc_object>
        Windowsapp.lib
        Wtsapi32.lib
        version.lib)

# Ensure the WGC capture helper is built alongside the host binary. The host
# launches it from <exe-dir>/tools/caracal_wgc_capture.exe, which the build tree
# already satisfies (Caracal.exe at the build root, helpers under tools/).
if (TARGET sunshine_wgc_capture)
    add_dependencies(sunshine sunshine_wgc_capture)
endif()

# Ensure the Windows display helper is built and placed next to the host binary
# so the runtime launcher can find it reliably.
if (TARGET sunshine_display_helper)
    # Build helper before the host to make the copy step reliable
    add_dependencies(sunshine sunshine_display_helper)

    # Copy helper next to Caracal.exe after build
    add_custom_command(TARGET sunshine POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:sunshine_display_helper>
                $<TARGET_FILE_DIR:sunshine>
        COMMENT "Copying caracal_display_helper next to Caracal.exe")
endif()

# Caracal: unit tests. The ordinary build leaves them out; test.sh builds the
# caracal_tests target and runs them.
# Each follows the tools/ pattern: compile the handful of sources under test plus
# logging, link the libraries the main build already resolved.
#
# googletest 1.17.0, pinned to its commit and the archive's SHA-256. The first
# configure downloads it into build/_deps.
include(FetchContent)
FetchContent_Declare(googletest
        URL "https://github.com/google/googletest/archive/52eb8108c5bdec04579160ae17225d66034bd723.tar.gz"
        URL_HASH SHA256=745c55415660044610f7fcd3af7a6420d5de16a7dbb9ebfe2e131275676232be)
set(INSTALL_GTEST OFF)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)  # cmake-lint: disable=C0103
FetchContent_MakeAvailable(googletest)
# Only test.sh builds these. FetchContent_Declare takes EXCLUDE_FROM_ALL from
# CMake 3.28, so set it on the targets.
set_target_properties(gtest gtest_main gmock gmock_main PROPERTIES EXCLUDE_FROM_ALL TRUE)

# caracal_test(<name> SOURCES <files, relative to the root> [LIBRARIES <libraries>])
# Linking src/logging.cpp brings in the libraries its FFmpeg, display-device and
# Boost hooks need.
add_custom_target(caracal_tests)
function(caracal_test name)
    cmake_parse_arguments(PARSE_ARGV 1 TEST "" "" "SOURCES;LIBRARIES")
    if("src/logging.cpp" IN_LIST TEST_SOURCES)
        list(APPEND TEST_LIBRARIES ${Boost_LIBRARIES} ${FFMPEG_LIBRARIES}
                libdisplaydevice::display_device ${OPENSSL_LIBRARIES} user32)
    endif()
    list(TRANSFORM TEST_SOURCES PREPEND "${CMAKE_SOURCE_DIR}/" REGEX "^(src|tests)/")
    set(target caracal_test_${name})
    add_executable(${target} EXCLUDE_FROM_ALL ${TEST_SOURCES})
    set_target_properties(${target} PROPERTIES CXX_STANDARD 23)
    target_include_directories(${target} PRIVATE "${CMAKE_SOURCE_DIR}")
    target_link_libraries(${target} gtest gtest_main ${TEST_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT} ${PLATFORM_LIBRARIES})
    target_compile_options(${target} PRIVATE ${SUNSHINE_COMPILE_OPTIONS})
    add_dependencies(caracal_tests ${target})
endfunction()

caracal_test(jumpstart
        SOURCES
        tests/unit/test_jumpstart.cpp
        src/jumpstart.cpp
        src/crypto.cpp
        src/logging.cpp)

# The rule that decides which pairing rows the old self-pairing app left behind.
# It deletes entries from the pairing database, so it is tested rather than
# trusted: too loose and a real Moonlight device stops connecting, too tight and
# a certificate that can start a stream stays trusted forever.
caracal_test(legacy_pairing
        SOURCES
        tests/unit/test_legacy_pairing.cpp
        src/legacy_pairing.cpp
        src/crypto.cpp
        src/logging.cpp)

# The service's working-directory calculation, which has no other way to fail
# loudly: get it wrong and the service starts, spawns nothing, and logs nothing.
caracal_test(service_main
        SOURCES
        tests/unit/test_service_main.cpp
        src/platform/windows/service_main.cpp
        LIBRARIES wtsapi32)

# Every Caracal process declares the same Windows application identity before
# the service, host and UI argument modes split. Test the value through the OS
# API rather than only pinning the string in source.
caracal_test(application_identity
        SOURCES
        tests/unit/test_application_identity.cpp
        src/platform/windows/application_identity.cpp)

# Universal Clipboard's rules, with the Win32 half replaced by the two handlers
# the broker takes. Who may use the clipboard, which item wins a race, what an
# echo looks like, and what a stream ending does to a waiting long poll are all
# decidable without a clipboard, a window, or a stream, so test.sh checks them.
caracal_test(clipboard
        SOURCES
        tests/unit/test_clipboard.cpp
        src/clipboard.cpp
        src/platform/windows/clipboard_formats.cpp
        src/logging.cpp)

# Caracal Crate's rules, with the disk and the network left out. Filename
# sanitising, range bounds, hash verification, the rate ceiling, and who may
# transfer are all decidable without a stream, so test.sh checks them.
#
# Linked with the host's own resources, manifest included, because the manifest
# declares longPathAware and that changes what a path longer than MAX_PATH does.
# Without it this binary would be testing a process the host is not.
caracal_test(crate
        SOURCES
        tests/unit/test_crate.cpp
        src/crate.cpp
        src/logging.cpp
        $<TARGET_OBJECTS:sunshine_rc_object>)

# The IPC pipes' overlapped reads and writes, against a real named pipe in this
# process. A read that finishes as its wait times out must keep its bytes, and
# only a pipe under load shows whether it does.
caracal_test(pipes
        SOURCES
        tests/unit/test_pipes.cpp
        src/platform/windows/ipc/pipes.cpp
        src/platform/windows/ipc/misc_utils.cpp
        src/logging.cpp
        LIBRARIES wtsapi32 advapi32 ole32)

# Audio rules that can be decided without a device or a stream. The WASAPI code
# around them can't run here, so whatever it has to get right is kept apart from it.
caracal_test(audio
        SOURCES
        tests/unit/test_audio_mapping.cpp
        tests/unit/platform/windows/test_audio_timing.cpp
        tests/unit/platform/windows/test_capture_target.cpp
        tests/unit/platform/windows/test_default_roles.cpp
        tests/unit/platform/windows/test_mic_decoder.cpp
        tests/unit/platform/windows/test_mic_reopen.cpp
        src/platform/windows/mic_decoder.cpp
        LIBRARIES ${Opus_LIBRARY})

# What the host does to a streamed display's color settings, with Windows' profile
# lists replaced by a map.
caracal_test(display_color
        SOURCES
        tests/unit/platform/windows/test_color_profile_recovery.cpp
        tests/unit/platform/windows/test_virtual_display_peak.cpp
        LIBRARIES libvirtualdisplay::driver)

# config::parse() against a sunshine.conf that still names encoder keys this
# build no longer has. Configs from Sunshine and older Caracal builds carry
# them, and the host has to warn about each one and start anyway.
caracal_test(config
        SOURCES
        tests/unit/test_config.cpp
        tests/unit/test_config_parity.cpp
        tests/unit/test_state_storage.cpp
        src/config.cpp
        src/file_handler.cpp
        src/logging.cpp
        src/state_storage.cpp
        LIBRARIES nlohmann_json::nlohmann_json)
target_compile_definitions(caracal_test_config PRIVATE ${SUNSHINE_DEFINITIONS}
        SUNSHINE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# Caracal: the native app is part of the product, so it builds with the
# ordinary build and ships in the ordinary package, in app\ beside the host
# binary. caracal_ui.cpp loads it from there. The app reads its version and its
# tray icon from Environment.ProcessPath, which is Caracal.exe because the app
# runs inside it, so the move does not change either.
#
# Published self-contained: the app carries its own .NET 8 runtime so a clean
# Windows PC needs no prerequisite. The cost is 162 MB against 414 KB
# framework-dependent, and WPF does not support trimming, so that size is the
# floor rather than something to tune. A framework-dependent app installs fine
# and then fails to launch, with no message saying why, on every PC without the
# Desktop Runtime.
set(CARACAL_APP_SOURCE_DIR "${CMAKE_SOURCE_DIR}/caracal-app")
set(CARACAL_APP_PUBLISH_DIR "${CMAKE_BINARY_DIR}/caracal-app-publish")

find_program(DOTNET_EXECUTABLE dotnet HINTS "C:/Program Files/dotnet")
if(NOT DOTNET_EXECUTABLE)
    message(FATAL_ERROR "dotnet was not found, and the Caracal app cannot be built without it. \
Install the .NET 8 SDK and put it on PATH (build.sh prepends /c/Program Files/dotnet). \
Failing here is deliberate: a package that quietly omitted the app would install a host with no UI.")
endif()

file(GLOB_RECURSE CARACAL_APP_SOURCES CONFIGURE_DEPENDS
        "${CARACAL_APP_SOURCE_DIR}/*.cs"
        "${CARACAL_APP_SOURCE_DIR}/*.xaml"
        "${CARACAL_APP_SOURCE_DIR}/*.csproj")

# bin/ and obj/ hold dotnet's own output, generated .cs files included. Globbing
# those in would make the publish depend on files the publish itself writes, so
# every build would find the target dirty and republish.
list(FILTER CARACAL_APP_SOURCES EXCLUDE REGEX "/(bin|obj)/")

# The publish now produces Caracal.dll and no apphost, because the project is an
# OutputType=Library. Keying the custom command on Caracal.exe would leave the
# target permanently dirty, republishing 161 MB on every build.
#
# The publish directory is emptied first. dotnet publish leaves whatever an
# earlier publish wrote, and the install rule takes the directory whole, so a
# file or folder the project no longer produces would still ship. The 13
# culture folders that SatelliteResourceLanguages dropped stayed behind as
# empty folders that way.
add_custom_command(
        OUTPUT "${CARACAL_APP_PUBLISH_DIR}/Caracal.dll"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${CARACAL_APP_PUBLISH_DIR}"
        COMMAND "${DOTNET_EXECUTABLE}" publish "${CARACAL_APP_SOURCE_DIR}/Caracal.App.csproj"
                -c Release
                -r win-x64
                --self-contained true
                -p:DebugType=none
                -p:DebugSymbols=false
                -o "${CARACAL_APP_PUBLISH_DIR}"
        DEPENDS ${CARACAL_APP_SOURCES}
        COMMENT "Publishing the Caracal app, self-contained win-x64"
        VERBATIM)

add_custom_target(caracal_app ALL DEPENDS "${CARACAL_APP_PUBLISH_DIR}/Caracal.dll")

# Check what the publish actually wrote. The failure this catches is a publish
# that succeeds and quietly omits the runtime, which would ship a host with no
# settings UI and no message saying why.
add_custom_command(TARGET caracal_app POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DPUBLISH_DIR=${CARACAL_APP_PUBLISH_DIR}
                -P "${CMAKE_SOURCE_DIR}/cmake/prep/verify_caracal_app_publish.cmake"
        COMMENT "Checking the Caracal app publish"
        VERBATIM)

# Stage the publish into app\ beside the host binary so the build tree is
# runnable without installing and loads the UI from the same place an install
# does, the same reason the display helper is copied above.
# copy_directory_if_different keeps the second build from re-copying 161 MB.
#
# Both targets stage, and both are needed. Hanging it off sunshine alone meant a
# change to nothing but C# republished into caracal-app-publish and never
# reached the build tree, because sunshine had not relinked and its POST_BUILD
# never ran. The build looked clean and the running build tree kept the old UI,
# which cost an hour of chasing a fix that was on disk the whole time.
add_dependencies(sunshine caracal_app)
add_custom_command(TARGET caracal_app POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
                "${CARACAL_APP_PUBLISH_DIR}" "$<TARGET_FILE_DIR:sunshine>/app"
        COMMENT "Staging the Caracal app into app next to Caracal.exe"
        VERBATIM)
add_custom_command(TARGET sunshine POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
                "${CARACAL_APP_PUBLISH_DIR}" "$<TARGET_FILE_DIR:sunshine>/app"
        COMMENT "Staging the Caracal app into app next to Caracal.exe"
        VERBATIM)
