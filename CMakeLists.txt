# libdisplaydevice and libvirtualdisplay require 3.24, and so does the
# OVERRIDE_FIND_PACKAGE option in the Boost fallback.
cmake_minimum_required(VERSION 3.24)

project(Caracal VERSION 0.0.0
        DESCRIPTION "Game streaming host for Serval"
        HOMEPAGE_URL "https://github.com/RootBloader/Caracal")

# __FILE__ and debug info get paths relative to the source folder, so a build
# does not carry the location it was built in. Set before any subdirectory.
add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-ffile-prefix-map=${CMAKE_SOURCE_DIR}/=>")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PROJECT_LICENSE "GPL-3.0-only")

set(PROJECT_FQDN "com.RootBloader.Caracal")

set(PROJECT_BRIEF_DESCRIPTION "Game streaming host for Serval")  # must be <= 35 characters

set(PROJECT_LONG_DESCRIPTION "Low latency game streaming to Serval on a Mac, with hardware encoding on AMD, \
Intel and Nvidia GPUs and software encoding as a fallback. Settings and device pairing live in the Caracal app, \
which the host runs itself.")

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    message(STATUS "Setting build type to 'Release' as none was specified.")
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Choose the type of build." FORCE)
endif()

# set the module path, used for includes
set(CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")

# export compile_commands.json
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# set version info for this build
include(${CMAKE_MODULE_PATH}/prep/build_version.cmake)

# cmake build flags
include(${CMAKE_MODULE_PATH}/prep/options.cmake)

# initial prep
include(${CMAKE_MODULE_PATH}/prep/init.cmake)

# project constants
include(${CMAKE_MODULE_PATH}/prep/constants.cmake)

# load macros
include(${CMAKE_MODULE_PATH}/macros/common.cmake)

# load dependencies
include(${CMAKE_MODULE_PATH}/dependencies/common.cmake)

# setup compile definitions
include(${CMAKE_MODULE_PATH}/compile_definitions/common.cmake)

# target definitions
include(${CMAKE_MODULE_PATH}/targets/common.cmake)

# packaging
include(${CMAKE_MODULE_PATH}/packaging/common.cmake)
