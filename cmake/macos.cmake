function(tortilla_macos_bundle target)
    set(iconset "${CMAKE_CURRENT_BINARY_DIR}/Tortilla.iconset")
    set(icon "${CMAKE_CURRENT_BINARY_DIR}/Tortilla.icns")
    file(MAKE_DIRECTORY "${iconset}")
    foreach(n 16 32 128 256 512)
        configure_file(data/icons/hicolor/${n}x${n}/apps/tortilla.png "${iconset}/icon_${n}x${n}.png" COPYONLY)
        if(n LESS 512)
            math(EXPR retina "${n} * 2")
            configure_file(data/icons/hicolor/${retina}x${retina}/apps/tortilla.png
                           "${iconset}/icon_${n}x${n}@2x.png" COPYONLY)
        endif()
    endforeach()
    file(GLOB icons "${iconset}/*.png")
    if(CMAKE_CROSSCOMPILING)
        configure_file("${TORTILLA_ICNS}" "${icon}" COPYONLY)
    else()
        add_custom_command(OUTPUT "${icon}" COMMAND /usr/bin/iconutil -c icns -o "${icon}" "${iconset}"
                           DEPENDS ${icons} VERBATIM)
    endif()
    target_sources(${target} PRIVATE "${icon}")
    set_source_files_properties("${icon}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    set_target_properties(${target} PROPERTIES
        MACOSX_BUNDLE ON OUTPUT_NAME Tortilla MACOSX_BUNDLE_BUNDLE_NAME Tortilla
        MACOSX_BUNDLE_GUI_IDENTIFIER org.tortilla.Tortilla
        MACOSX_BUNDLE_ICON_FILE Tortilla.icns
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}")
    if(CMAKE_CROSSCOMPILING)
        set_target_properties(${target} PROPERTIES BUILD_WITH_INSTALL_RPATH ON
                              INSTALL_RPATH "@executable_path/../Frameworks")
        return()  # Sign after bundling Qt on the host.
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND /usr/bin/codesign --force --sign - "$<TARGET_BUNDLE_DIR:${target}>"
        COMMAND ${CMAKE_COMMAND} -E create_symlink Tortilla.app/Contents/MacOS/Tortilla
                "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/tortilla" VERBATIM)
endfunction()
