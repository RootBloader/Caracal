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
# caracal_tests target and runs them. Upstream's BUILD_TESTS suite stays off.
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
set(CARACAL_GTEST_SOURCE_DIR "${googletest_SOURCE_DIR}")

add_executable(caracal_test_jumpstart EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/unit/test_jumpstart.cpp"
        "${CMAKE_SOURCE_DIR}/src/jumpstart.cpp"
        "${CMAKE_SOURCE_DIR}/src/crypto.cpp"
        "${CMAKE_SOURCE_DIR}/src/logging.cpp")
set_target_properties(caracal_test_jumpstart PROPERTIES CXX_STANDARD 23)
target_include_directories(caracal_test_jumpstart PRIVATE
        "${CMAKE_SOURCE_DIR}"
        "${CARACAL_GTEST_SOURCE_DIR}/googletest/include")
target_link_libraries(caracal_test_jumpstart
        gtest
        gtest_main
        ${Boost_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        ${FFMPEG_LIBRARIES}  # this is included only for logging
        libdisplaydevice::display_device  # this is included only for logging
        ${OPENSSL_LIBRARIES}
        user32
        ${PLATFORM_LIBRARIES})
target_compile_options(caracal_test_jumpstart PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

# The rule that decides which pairing rows the old self-pairing app left behind.
# It deletes entries from the pairing database, so it is tested rather than
# trusted: too loose and a real Moonlight device stops connecting, too tight and
# a certificate that can start a stream stays trusted forever.
add_executable(caracal_test_legacy_pairing EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/unit/test_legacy_pairing.cpp"
        "${CMAKE_SOURCE_DIR}/src/legacy_pairing.cpp"
        "${CMAKE_SOURCE_DIR}/src/crypto.cpp"
        "${CMAKE_SOURCE_DIR}/src/logging.cpp")
set_target_properties(caracal_test_legacy_pairing PROPERTIES CXX_STANDARD 23)
target_include_directories(caracal_test_legacy_pairing PRIVATE
        "${CMAKE_SOURCE_DIR}"
        "${CARACAL_GTEST_SOURCE_DIR}/googletest/include")
target_link_libraries(caracal_test_legacy_pairing
        gtest
        gtest_main
        ${Boost_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        ${FFMPEG_LIBRARIES}  # this is included only for logging
        libdisplaydevice::display_device  # this is included only for logging
        ${OPENSSL_LIBRARIES}
        user32
        ${PLATFORM_LIBRARIES})
target_compile_options(caracal_test_legacy_pairing PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

# The service's working-directory calculation, which has no other way to fail
# loudly: get it wrong and the service starts, spawns nothing, and logs nothing.
add_executable(caracal_test_service_main EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/unit/test_service_main.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/service_main.cpp")
set_target_properties(caracal_test_service_main PROPERTIES CXX_STANDARD 23)
target_include_directories(caracal_test_service_main PRIVATE
        "${CMAKE_SOURCE_DIR}"
        "${CARACAL_GTEST_SOURCE_DIR}/googletest/include")
target_link_libraries(caracal_test_service_main
        gtest
        gtest_main
        ${CMAKE_THREAD_LIBS_INIT}
        wtsapi32
        ${PLATFORM_LIBRARIES})
target_compile_options(caracal_test_service_main PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

# Every Caracal process declares the same Windows application identity before
# the service, host and UI argument modes split. Test the value through the OS
# API rather than only pinning the string in source.
add_executable(caracal_test_application_identity EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/unit/test_application_identity.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/application_identity.cpp")
set_target_properties(caracal_test_application_identity PROPERTIES CXX_STANDARD 23)
target_include_directories(caracal_test_application_identity PRIVATE
        "${CMAKE_SOURCE_DIR}"
        "${CARACAL_GTEST_SOURCE_DIR}/googletest/include")
target_link_libraries(caracal_test_application_identity
        gtest
        gtest_main
        ${CMAKE_THREAD_LIBS_INIT}
        ${PLATFORM_LIBRARIES})
target_compile_options(caracal_test_application_identity PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

# Universal Clipboard's rules, with the Win32 half replaced by the two handlers
# the broker takes. Who may use the clipboard, which item wins a race, what an
# echo looks like, and what a stream ending does to a waiting long poll are all
# decidable without a clipboard, a window, or a stream, so test.sh checks them.
add_executable(caracal_test_clipboard EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/unit/test_clipboard.cpp"
        "${CMAKE_SOURCE_DIR}/src/clipboard.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/clipboard_formats.cpp"
        "${CMAKE_SOURCE_DIR}/src/logging.cpp")
set_target_properties(caracal_test_clipboard PROPERTIES CXX_STANDARD 23)
target_include_directories(caracal_test_clipboard PRIVATE
        "${CMAKE_SOURCE_DIR}"
        "${CARACAL_GTEST_SOURCE_DIR}/googletest/include")
target_link_libraries(caracal_test_clipboard
        gtest
        gtest_main
        ${Boost_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        ${FFMPEG_LIBRARIES}  # this is included only for logging
        libdisplaydevice::display_device  # this is included only for logging
        ${OPENSSL_LIBRARIES}
        user32
        ${PLATFORM_LIBRARIES})
target_compile_options(caracal_test_clipboard PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

# Caracal Crate's rules, with the disk and the network left out. Filename
# sanitising, range bounds, hash verification, the rate ceiling, and who may
# transfer are all decidable without a stream, so test.sh checks them.
#
# Linked with the host's own resources, manifest included, because the manifest
# declares longPathAware and that changes what a path longer than MAX_PATH does.
# Without it this binary would be testing a process the host is not.
add_executable(caracal_test_crate EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/unit/test_crate.cpp"
        "${CMAKE_SOURCE_DIR}/src/crate.cpp"
        "${CMAKE_SOURCE_DIR}/src/logging.cpp"
        $<TARGET_OBJECTS:sunshine_rc_object>)
set_target_properties(caracal_test_crate PROPERTIES CXX_STANDARD 23)
target_include_directories(caracal_test_crate PRIVATE
        "${CMAKE_SOURCE_DIR}"
        "${CARACAL_GTEST_SOURCE_DIR}/googletest/include")
target_link_libraries(caracal_test_crate
        gtest
        gtest_main
        ${Boost_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        ${FFMPEG_LIBRARIES}  # this is included only for logging
        libdisplaydevice::display_device  # this is included only for logging
        ${OPENSSL_LIBRARIES}
        user32
        ${PLATFORM_LIBRARIES})
target_compile_options(caracal_test_crate PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

# The IPC pipes' overlapped reads and writes, against a real named pipe in this
# process. A read that finishes as its wait times out must keep its bytes, and
# only a pipe under load shows whether it does.
add_executable(caracal_test_pipes EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/unit/test_pipes.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/pipes.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ipc/misc_utils.cpp"
        "${CMAKE_SOURCE_DIR}/src/logging.cpp")
set_target_properties(caracal_test_pipes PROPERTIES CXX_STANDARD 23)
target_include_directories(caracal_test_pipes PRIVATE
        "${CMAKE_SOURCE_DIR}"
        "${CARACAL_GTEST_SOURCE_DIR}/googletest/include")
target_link_libraries(caracal_test_pipes
        gtest
        gtest_main
        ${Boost_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        ${FFMPEG_LIBRARIES}  # this is included only for logging
        libdisplaydevice::display_device  # this is included only for logging
        user32
        wtsapi32
        advapi32
        ole32
        ${PLATFORM_LIBRARIES})
target_compile_options(caracal_test_pipes PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

# Audio rules that can be decided without a device or a stream. The WASAPI code
# around them can't run here, so whatever it has to get right is kept apart from it.
add_executable(caracal_test_audio EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/unit/test_audio_mapping.cpp"
        "${CMAKE_SOURCE_DIR}/tests/unit/platform/windows/test_audio_timing.cpp"
        "${CMAKE_SOURCE_DIR}/tests/unit/platform/windows/test_capture_target.cpp"
        "${CMAKE_SOURCE_DIR}/tests/unit/platform/windows/test_default_roles.cpp"
        "${CMAKE_SOURCE_DIR}/tests/unit/platform/windows/test_mic_decoder.cpp"
        "${CMAKE_SOURCE_DIR}/tests/unit/platform/windows/test_mic_reopen.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/mic_decoder.cpp")
set_target_properties(caracal_test_audio PROPERTIES CXX_STANDARD 23)
target_include_directories(caracal_test_audio PRIVATE
        "${CMAKE_SOURCE_DIR}"
        "${CARACAL_GTEST_SOURCE_DIR}/googletest/include")
target_link_libraries(caracal_test_audio
        gtest
        gtest_main
        ${CMAKE_THREAD_LIBS_INIT}
        ${Opus_LIBRARY}
        ${PLATFORM_LIBRARIES})
target_compile_options(caracal_test_audio PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

# What the host does to a streamed display's color settings, with Windows' profile
# lists replaced by a map.
add_executable(caracal_test_display_color EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/unit/platform/windows/test_color_profile_recovery.cpp"
        "${CMAKE_SOURCE_DIR}/tests/unit/platform/windows/test_virtual_display_peak.cpp")
set_target_properties(caracal_test_display_color PROPERTIES CXX_STANDARD 23)
target_include_directories(caracal_test_display_color PRIVATE
        "${CMAKE_SOURCE_DIR}"
        "${CARACAL_GTEST_SOURCE_DIR}/googletest/include")
target_link_libraries(caracal_test_display_color
        gtest
        gtest_main
        ${CMAKE_THREAD_LIBS_INIT}
        libvirtualdisplay::driver
        ${PLATFORM_LIBRARIES})
target_compile_options(caracal_test_display_color PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

# config::parse() against a sunshine.conf that still names encoder keys this
# build no longer has. Configs from Sunshine and older Caracal builds carry
# them, and the host has to warn about each one and start anyway.
add_executable(caracal_test_config EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/unit/test_config.cpp"
        "${CMAKE_SOURCE_DIR}/src/config.cpp"
        "${CMAKE_SOURCE_DIR}/src/file_handler.cpp"
        "${CMAKE_SOURCE_DIR}/src/logging.cpp")
set_target_properties(caracal_test_config PROPERTIES CXX_STANDARD 23)
target_compile_definitions(caracal_test_config PRIVATE ${SUNSHINE_DEFINITIONS})
target_include_directories(caracal_test_config PRIVATE
        "${CMAKE_SOURCE_DIR}"
        "${CARACAL_GTEST_SOURCE_DIR}/googletest/include")
target_link_libraries(caracal_test_config
        gtest
        gtest_main
        nlohmann_json::nlohmann_json
        ${Boost_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        ${FFMPEG_LIBRARIES}  # this is included only for logging
        libdisplaydevice::display_device  # this is included only for logging
        ${OPENSSL_LIBRARIES}
        user32
        ${PLATFORM_LIBRARIES})
target_compile_options(caracal_test_config PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

add_custom_target(caracal_tests DEPENDS
        caracal_test_jumpstart
        caracal_test_legacy_pairing
        caracal_test_service_main
        caracal_test_application_identity
        caracal_test_audio
        caracal_test_clipboard
        caracal_test_config
        caracal_test_crate
        caracal_test_display_color
        caracal_test_pipes)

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
        "${CARACAL_APP_SOURCE_DIR}/*.csproj"
        "${CARACAL_APP_SOURCE_DIR}/*.manifest"
        "${CARACAL_APP_SOURCE_DIR}/*.ico")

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
