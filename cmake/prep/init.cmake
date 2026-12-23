# Caracal is a Windows host. Vibeshine and Sunshine build for Linux, macOS and
# FreeBSD as well; none of that came with the fork, and what remained of it was a
# second set of capture, input, audio and packaging backends that nothing built,
# nothing tested and nothing shipped.
#
# Fail here rather than somewhere further in, where the first symptom would be a
# missing platform header a few hundred lines of configure later.
if(NOT WIN32)
    message(FATAL_ERROR
            "Caracal builds for Windows only.\n"
            "The Linux, macOS and FreeBSD backends this project inherited from Sunshine "
            "have been removed: the capture, input and audio platform layers, their CMake "
            "modules, their packaging and their CI. Building for ${CMAKE_SYSTEM_NAME} would "
            "need them written again.")
endif()
