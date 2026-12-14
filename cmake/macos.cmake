# Keep the pinned submodule pristine. Patch just the POSIX source in the build
# tree and use macOS implementations of the Linux-only services.
get_target_property(sources rapport SOURCES)
list(REMOVE_ITEM sources src/sys.cpp src/watch.cpp src/image.cpp src/secrets.cpp)
set_property(TARGET rapport PROPERTY SOURCES "${sources}")
set(sys "${CMAKE_CURRENT_BINARY_DIR}/macos_sys.cpp")
set(original "${CMAKE_CURRENT_SOURCE_DIR}/rapport/core/src/sys.cpp")
set(patch "${CMAKE_CURRENT_SOURCE_DIR}/src/macos/sys.patch")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${original}" "${patch}")
execute_process(COMMAND /usr/bin/patch -s -f -i "${patch}" -o - "${original}"
                OUTPUT_FILE "${sys}.tmp" COMMAND_ERROR_IS_FATAL ANY)
configure_file("${sys}.tmp" "${sys}" COPYONLY)
target_sources(rapport PRIVATE "${sys}" src/macos/watch.cpp src/macos/image.cpp src/macos/secrets.mm)
target_include_directories(rapport PRIVATE rapport/core/src)
target_link_libraries(rapport PRIVATE Qt6::Gui "-framework CoreServices" "-framework Foundation" "-framework Security")
set_target_properties(rapport PROPERTIES OBJCXX_STANDARD 23)
set_source_files_properties(src/macos/secrets.mm TARGET_DIRECTORY rapport PROPERTIES COMPILE_OPTIONS -fobjc-arc)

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
    add_custom_command(OUTPUT "${icon}" COMMAND /usr/bin/iconutil -c icns -o "${icon}" "${iconset}"
                       DEPENDS ${icons} VERBATIM)
    target_sources(${target} PRIVATE "${icon}")
    set_source_files_properties("${icon}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    set_target_properties(${target} PROPERTIES
        MACOSX_BUNDLE ON OUTPUT_NAME Tortilla MACOSX_BUNDLE_BUNDLE_NAME Tortilla
        MACOSX_BUNDLE_GUI_IDENTIFIER org.tortilla.Tortilla
        MACOSX_BUNDLE_ICON_FILE Tortilla.icns
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}")

    set(finder "${CMAKE_CURRENT_SOURCE_DIR}/src/macos/finder")
    target_sources(tortilla_app PRIVATE "${finder}/settings.mm")
    set_target_properties(tortilla_app PROPERTIES OBJCXX_STANDARD 23)
    target_link_libraries(tortilla_app PRIVATE "-framework FinderSync")

    add_executable(TortillaShell "${finder}/service.mm")
    target_link_libraries(TortillaShell PRIVATE tortilla-shell_provider "-framework Foundation" "-framework Security")
    add_executable(TortillaFinder "${finder}/extension.mm")
    target_link_libraries(TortillaFinder PRIVATE "-framework FinderSync" "-framework AppKit")
    target_link_options(TortillaFinder PRIVATE -fapplication-extension -Wl,-e,_NSExtensionMain)
    target_compile_options(TortillaFinder PRIVATE -fapplication-extension)
    foreach(tool TortillaShell TortillaFinder)
        set_target_properties(${tool} PROPERTIES OBJCXX_STANDARD 23)
        target_compile_options(${tool} PRIVATE -fobjc-arc)
    endforeach()

    # Assemble and sign from the innermost bundle out. Re-sign the host
    # whenever either nested binary, its metadata or artwork changes.
    set(appex "$<TARGET_BUNDLE_DIR:${target}>/Contents/PlugIns/TortillaFinder.appex")
    set(xpc "${appex}/Contents/XPCServices/TortillaShell.xpc")
    set(icons "${CMAKE_CURRENT_SOURCE_DIR}/data/linux/icons/hicolor")
    file(GLOB images CONFIGURE_DEPENDS "${icons}/32x32/apps/tortilla-menu-*.png"
         "${icons}/256x256/emblems/tortilla-badge-*.png")
    list(APPEND images "${CMAKE_CURRENT_SOURCE_DIR}/data/icons/hicolor/32x32/apps/tortilla.png")
    set(TORTILLA_SIGN_IDENTITY "-" CACHE STRING "macOS signing identity (- for local ad hoc signing)")
    foreach(name Finder Shell)
        configure_file("${finder}/${name}.plist.in" "${name}.plist" @ONLY)
    endforeach()
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS
        "$<TARGET_FILE:TortillaShell>" "$<TARGET_FILE:TortillaFinder>" ${images}
        "${finder}/Finder.entitlements" "${CMAKE_CURRENT_BINARY_DIR}/Finder.plist"
        "${CMAKE_CURRENT_BINARY_DIR}/Shell.plist")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${appex}/Contents/MacOS"
                "${appex}/Contents/Resources" "${xpc}/Contents/MacOS"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:TortillaShell>" "${xpc}/Contents/MacOS/"
        COMMAND ${CMAKE_COMMAND} -E copy Shell.plist "${xpc}/Contents/Info.plist"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:TortillaFinder>" "${appex}/Contents/MacOS/"
        COMMAND ${CMAKE_COMMAND} -E copy Finder.plist "${appex}/Contents/Info.plist"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${images} "${appex}/Contents/Resources/"
        COMMAND /usr/bin/codesign --force --sign "${TORTILLA_SIGN_IDENTITY}" "${xpc}"
        COMMAND /usr/bin/codesign --force --sign "${TORTILLA_SIGN_IDENTITY}" --entitlements "${finder}/Finder.entitlements" "${appex}"
        COMMAND /usr/bin/codesign --force --sign "${TORTILLA_SIGN_IDENTITY}" "$<TARGET_BUNDLE_DIR:${target}>"
        COMMAND ${CMAKE_COMMAND} -E create_symlink Tortilla.app/Contents/MacOS/Tortilla
                "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/tortilla" VERBATIM)
endfunction()
