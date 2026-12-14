# Qt's macOS distribution includes Mac-only host tools. This backend just
# needs the framework headers and libraries, with no moc, rcc or uic steps.
if(TARGET Qt6::Core)
    return()
endif()
foreach(module Core Gui Widgets PrintSupport)
    add_library(Qt6::${module} INTERFACE IMPORTED GLOBAL)
    target_include_directories(Qt6::${module} SYSTEM INTERFACE
        "${QT_ROOT}/lib/Qt${module}.framework/Headers")
    target_link_libraries(Qt6::${module} INTERFACE "-framework Qt${module}")
    set(Qt6${module}_FOUND TRUE)
endforeach()
target_link_libraries(Qt6::Gui INTERFACE Qt6::Core)
target_link_libraries(Qt6::Widgets INTERFACE Qt6::Gui)
target_link_libraries(Qt6::PrintSupport INTERFACE Qt6::Widgets)
set(Qt6_FOUND TRUE)
