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
