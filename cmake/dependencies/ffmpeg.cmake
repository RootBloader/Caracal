#
# Loads FFmpeg pre-compiled binaries from GitHub releases or a user-specified path
#
include_guard(GLOBAL)

# ffmpeg pre-compiled binaries
if(NOT DEFINED FFMPEG_PREPARED_BINARIES)
    # A LizardByte/build-deps release, pinned by tag and checksum. Its license
    # is in third-party/licenses/build-deps.txt.
    set(FFMPEG_RELEASE_TAG "v2026.713.132551")
    set(FFMPEG_ARCHIVE_NAME "Windows-AMD64-ffmpeg.tar.gz")
    set(FFMPEG_SHA256 "6bf702af027d849f326823b9cfe058ddc3eff05d5e424624552bcb71c2415c68")

    set(FFMPEG_DIR "${CMAKE_BINARY_DIR}/_deps/ffmpeg-${FFMPEG_RELEASE_TAG}")
    set(FFMPEG_ARCHIVE_PATH "${FFMPEG_DIR}/${FFMPEG_ARCHIVE_NAME}")
    set(FFMPEG_PREPARED_BINARIES "${FFMPEG_DIR}/ffmpeg")
    file(DOWNLOAD
        "https://github.com/LizardByte/build-deps/releases/download/${FFMPEG_RELEASE_TAG}/${FFMPEG_ARCHIVE_NAME}"
        "${FFMPEG_ARCHIVE_PATH}"
        EXPECTED_HASH SHA256=${FFMPEG_SHA256}
        SHOW_PROGRESS
        TIMEOUT 300
    )
    if(NOT EXISTS "${FFMPEG_DIR}/${FFMPEG_SHA256}.ready" OR
       NOT EXISTS "${FFMPEG_PREPARED_BINARIES}/lib/libavcodec.a")
        file(ARCHIVE_EXTRACT INPUT "${FFMPEG_ARCHIVE_PATH}" DESTINATION "${FFMPEG_DIR}")
        if(NOT EXISTS "${FFMPEG_PREPARED_BINARIES}/lib/libavcodec.a")
            message(FATAL_ERROR "Missing libavcodec.a in ${FFMPEG_ARCHIVE_NAME}")
        endif()
        file(TOUCH "${FFMPEG_DIR}/${FFMPEG_SHA256}.ready")
    endif()
else()
    message(STATUS "Using user-specified FFmpeg binaries at ${FFMPEG_PREPARED_BINARIES}")
endif()

# The encoder libraries are absent from some builds, so link the ones present.
set(FFMPEG_LIBRARIES "")
foreach(lib avcodec swscale avutil cbs SvtAv1Enc x264 x265 hdr10plus)
    if(EXISTS "${FFMPEG_PREPARED_BINARIES}/lib/lib${lib}.a")
        list(APPEND FFMPEG_LIBRARIES "${FFMPEG_PREPARED_BINARIES}/lib/lib${lib}.a")
    endif()
endforeach()
list(APPEND FFMPEG_LIBRARIES mfplat ole32 strmiids mfuuid vpl)

set(FFMPEG_INCLUDE_DIRS "${FFMPEG_PREPARED_BINARIES}/include")
