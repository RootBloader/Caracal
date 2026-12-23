# Checks what `dotnet publish` left in the Caracal app publish directory.
#
# Run as a script (cmake -P) from a POST_BUILD step on the caracal_app target.
# Requires PUBLISH_DIR on the command line.
#
# The app publishes as a library so the name Caracal.exe belongs to the C++ host
# binary. Two things can go wrong quietly. A publish that reverts to WinExe puts
# an apphost called Caracal.exe back in the same directory as the host, and
# whichever install rule runs last wins. A publish that stops being
# self-contained omits hostfxr.dll, and the host then has no runtime to load the
# UI with. Both produce a build that looks fine and a product that does not work,
# so fail here instead.

if(NOT DEFINED PUBLISH_DIR)
    message(FATAL_ERROR "verify_caracal_app_publish.cmake needs -DPUBLISH_DIR=<path>")
endif()

foreach(required
        "Caracal.dll"
        "Caracal.runtimeconfig.json"
        "Caracal.deps.json"
        "hostfxr.dll")
    if(NOT EXISTS "${PUBLISH_DIR}/${required}")
        message(FATAL_ERROR
                "The Caracal app publish is missing ${required}. Expected it in ${PUBLISH_DIR}. \
Publish the app with `dotnet publish caracal-app/Caracal.App.csproj -c Release -r win-x64 \
--self-contained true` and check that Caracal.App.csproj still sets OutputType=Library and \
EnableDynamicLoading=true.")
    endif()
endforeach()

if(EXISTS "${PUBLISH_DIR}/Caracal.exe")
    message(FATAL_ERROR
            "The Caracal app publish wrote an apphost called Caracal.exe into ${PUBLISH_DIR}. \
That name belongs to the host binary, and both are installed into the same directory. \
Set OutputType to Library in caracal-app/Caracal.App.csproj.")
endif()
