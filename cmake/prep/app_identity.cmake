# Name and identity of the application
#
# macOS builds are called Lumen Fusion. They keep the identity of earlier Lumen Fusion releases, so that settings,
# pairings and the login item carry over. Other platforms keep Sunshine's identity.

set(SUNSHINE_APP_NAME "${CMAKE_PROJECT_NAME}")

if(APPLE)
    option(SUNSHINE_MACOS_SIDE_BY_SIDE
            "Use a separate app identity and configuration directory, to run next to an installed Lumen Fusion." OFF)

    if(SUNSHINE_MACOS_SIDE_BY_SIDE)
        set(SUNSHINE_APP_NAME "Lumen Fusion Next")
        set(PROJECT_FQDN "org.ovlerfork.LumenFusion.next")
        set(SUNSHINE_MACOS_CONFIG_DIR ".config/lumen-fusion-next")
        set(SUNSHINE_MACOS_DISPLAY_NAME "Lumen Fusion Next Virtual Display")
        set(SUNSHINE_MACOS_DISPLAY_SERIAL "0x4C464E31")  # 'LFN1'
    else()
        set(SUNSHINE_APP_NAME "Lumen Fusion")
        set(PROJECT_FQDN "org.ovlerfork.LumenFusion")
        set(SUNSHINE_MACOS_CONFIG_DIR ".config/lumina")
        set(SUNSHINE_MACOS_DISPLAY_NAME "Sunshine Virtual Display")
        set(SUNSHINE_MACOS_DISPLAY_SERIAL "0x53554E31")  # 'SUN1'
    endif()

    # The bundle declares the version that its binaries target, which is the build host's version by default.
    set(SUNSHINE_MACOS_MINIMUM_VERSION "${CMAKE_OSX_DEPLOYMENT_TARGET}")
    if(NOT SUNSHINE_MACOS_MINIMUM_VERSION)
        execute_process(COMMAND /usr/bin/sw_vers -productVersion
                OUTPUT_VARIABLE SUNSHINE_MACOS_MINIMUM_VERSION
                OUTPUT_STRIP_TRAILING_WHITESPACE)
    endif()
endif()
