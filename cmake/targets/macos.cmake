# macos specific target definitions

if (SUNSHINE_BUILD_HOMEBREW)
    target_link_options(sunshine PRIVATE LINKER:-sectcreate,__TEXT,__info_plist,${APPLE_PLIST_FILE})
else()
    # .app build
    set_target_properties(sunshine PROPERTIES
            OUTPUT_NAME "${CMAKE_PROJECT_NAME}"
            MACOSX_BUNDLE_BUNDLE_NAME "${CMAKE_PROJECT_NAME}"
            MACOSX_BUNDLE_GUI_IDENTIFIER "${PROJECT_FQDN}"
            MACOSX_BUNDLE_INFO_PLIST "${APPLE_PLIST_FILE}"
            MACOSX_BUNDLE_ICON_FILE "sunshine.icns"
            MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
            MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}")

    # Stage resources after Vite finishes, including on builds that do not relink Sunshine.
    set(_bundle_resources_dir "$<TARGET_BUNDLE_CONTENT_DIR:sunshine>/Resources")
    add_custom_target(sunshine_bundle_resources
            COMMENT "Copying bundle resources to build tree"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${_bundle_resources_dir}"
            COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_BINARY_DIR}/assets" "${_bundle_resources_dir}/assets"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${PROJECT_SOURCE_DIR}/src_assets/macos/build/sunshine.icns"
                    "${_bundle_resources_dir}/sunshine.icns"
            VERBATIM)
    add_dependencies(sunshine_bundle_resources web-ui)
    add_dependencies(sunshine sunshine_bundle_resources)
endif()

# Tell linker to dynamically load these symbols at runtime, in case they're unavailable:
target_link_options(sunshine PRIVATE -Wl,-U,_CGPreflightScreenCaptureAccess -Wl,-U,_CGRequestScreenCaptureAccess)

# Live check for injected gestures and pen strokes. Build it on request: cmake --build <dir> --target macos-input-probe
add_executable(macos-input-probe EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tools/macos_input_probe.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/gesture_events.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/input_action.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/native_input.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/scroll_synthesizer.cpp")
target_include_directories(macos-input-probe BEFORE PRIVATE "${CMAKE_SOURCE_DIR}")
target_link_libraries(macos-input-probe
        ${Boost_LIBRARIES}
        ${APP_SERVICES_LIBRARY}
        ${CMAKE_THREAD_LIBS_INIT})
set_target_properties(macos-input-probe PROPERTIES CXX_STANDARD 23)
target_compile_options(macos-input-probe PRIVATE ${SUNSHINE_COMPILE_OPTIONS})
