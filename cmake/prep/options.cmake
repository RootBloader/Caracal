# Publisher Metadata
set(SUNSHINE_PUBLISHER_NAME "RootBloader"
        CACHE STRING "The name of the publisher (not developer) of the application.")
set(SUNSHINE_PUBLISHER_WEBSITE ""
        CACHE STRING "The URL of the publisher's website.")
set(SUNSHINE_PUBLISHER_ISSUE_URL "https://github.com/RootBloader/Caracal/issues"
        CACHE STRING "The URL of the publisher's support site or issue tracker.
        If you provide a modified version of Sunshine, we kindly request that you use your own url.")

option(BUILD_TESTS "Build tests" ON)

option(BUILD_WERROR "Enable -Werror flag." OFF)

option(SUNSHINE_ENABLE_TRAY "Enable system tray icon." ON)

option(BOOST_USE_STATIC "Use static boost libraries." ON)

