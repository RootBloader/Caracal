# Homebrew formulae, macOS Portfiles, .desktop entries, AppImage/Flatpak
# manifests and Arch PKGBUILDs all lived here. None of those platforms are
# built any more, and packaging/ went with them.

# return if configure only is set
if(${SUNSHINE_CONFIGURE_ONLY})
    # message
    message(STATUS "SUNSHINE_CONFIGURE_ONLY: ON, exiting...")
    set(END_BUILD ON)
else()
    set(END_BUILD OFF)
endif()
