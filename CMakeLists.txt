# Tortilla, and the rapport library it's built on (the rapport/ submodule).
#
# Packaging (see DESIGN.md): users install the package for their toolkit,
# which pulls in the rest:
#   tortilla-qt   -> tortilla-core + librapport-qt6  -> librapport
#   tortilla-gtk3 -> tortilla-core + librapport-gtk3 -> librapport
if(CMAKE_VERSION VERSION_LESS 3.25)
    message(FATAL_ERROR
        "Tortilla requires CMake 3.25 or newer.\n"
        "This configure ran CMake ${CMAKE_VERSION}: ${CMAKE_COMMAND}\n"
        "Visual Studio ships a newer CMake. Run build.ps1, open this folder in "
        "Visual Studio, or update the CMake on PATH.")
endif()
cmake_minimum_required(VERSION 3.25)
project(tortilla VERSION 0.1.0 LANGUAGES CXX)

# Executables and backend plugins land side by side so the loader finds
# them next to the executable without installing.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Windows builds are self-contained: rapport and its Win32 backend linked
# in, and with MSVC the static C runtime, so tortilla.exe needs no DLLs of
# ours (tortilla-shell.dll is separate only because Explorer loads it).
if((WIN32 OR APPLE) AND NOT DEFINED RAPPORT_STATIC)
    set(RAPPORT_STATIC ON CACHE BOOL "Link rapport and its backends into tortilla")
endif()
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# On Linux, Tortilla's rapport is its own, in <libdir>/tortilla (the core,
# and the backends in rapport/ under it): another app on another rapport
# version (IfritView) keeps its own the same way, so neither replaces the
# other's library. tortilla finds it through its RPATH (below).
if(UNIX AND NOT APPLE)
    include(GNUInstallDirs)
    set(RAPPORT_INSTALL_LIBDIR ${CMAKE_INSTALL_LIBDIR}/tortilla CACHE STRING
        "Where Tortilla's own rapport installs, under the prefix")
endif()

if(APPLE)
    enable_language(OBJCXX)
endif()
add_subdirectory(rapport)
if(APPLE)
    include(cmake/macos.cmake)
endif()

# Package: tortilla-core (the app; links no toolkit).
# The user-facing packages tortilla-gtk3 / tortilla-qt / ... depend on this and
# on the matching librapport backend.
# libgit2: pkg-config where there is one (distro packages; Debian's CMake
# package drags in its private dependencies, e.g. Kerberos, as link
# requirements), then libgit2's own CMake package (e.g. vcpkg), then a
# pinned source archive for a plain Visual Studio build.
option(TORTILLA_FETCH_LIBGIT2 "Download and build libgit2 if no installed package is found" ON)
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND AND NOT WIN32)
    pkg_check_modules(LIBGIT2 QUIET IMPORTED_TARGET libgit2)
endif()
if(NOT TARGET PkgConfig::LIBGIT2)
    find_package(libgit2 CONFIG QUIET)
endif()
if(TARGET PkgConfig::LIBGIT2)
    set(TORTILLA_LIBGIT2 PkgConfig::LIBGIT2)
elseif(TARGET libgit2::libgit2package)
    set(TORTILLA_LIBGIT2 libgit2::libgit2package)
elseif(TORTILLA_FETCH_LIBGIT2)
    enable_language(C)
    include(cmake/FetchLibgit2.cmake)
    tortilla_fetch_libgit2()
    set(TORTILLA_LIBGIT2 libgit2::libgit2package)
else()
    message(FATAL_ERROR "libgit2 not found: install the pkg-config libgit2 package, provide a CMake config package (e.g. vcpkg or libgit2_DIR), or enable TORTILLA_FETCH_LIBGIT2 to download and build it")
endif()

add_library(tortilla_git STATIC
    src/git/repo.cpp
    src/graph/lanes.cpp
    src/log/log_model.cpp
    src/log/ref_labels.cpp
    src/log/branch_filter.cpp
    src/settings.cpp
    src/util/settings_recovery.cpp
    src/rebase/rebase_model.cpp
    src/rebase/rebase_engine.cpp
    src/git/command.cpp
    src/git/status.cpp
    src/git/repo_worker.cpp
    src/git/diff_tool.cpp
    src/git/diff_sides.cpp
    src/git/ssh_client.cpp
    src/git/askpass_env.cpp
    src/git/remotes.cpp
    src/git/merge_tool.cpp
    src/git/temp_files.cpp
    src/git/pathspec_file.cpp
    src/git/tool_discovery.cpp
    src/git/repo_operation.cpp
    src/util/programs.cpp
    src/util/repo_path.cpp
    src/util/entry_path.cpp
    src/util/search_query.cpp
    src/util/sha256.cpp
    src/util/json.cpp
    src/forge/credential_helper.cpp
    src/forge/azure_credentials.cpp
    src/forge/azure.cpp
    src/forge/forge.cpp
    src/forge/pr_watch.cpp
    src/forge/remote_sign_in.cpp
    src/forge/pr_details.cpp
    src/forge/ci.cpp
    src/forge/ci_poll.cpp
    src/git/ignore_patterns.cpp
    src/git/ref_list.cpp
    src/git/reflog.cpp
    src/git/worktrees.cpp
    src/git/git_install.cpp
    src/git/patch_text.cpp
    src/git/diff_model.cpp
    src/git/lfs.cpp
    src/ui/modal_dialogs.cpp
    src/git/clean.cpp
    src/git/blame.cpp
    src/git/tree_list.cpp
    src/git/archive.cpp
    src/git/badges.cpp
    src/git/sync.cpp
    src/git/history_edit.cpp
    src/git/ref_journal.cpp
    src/git/history_writer.cpp
    src/util/notices.cpp
    src/util/single_instance.cpp
    src/ui/window_identities.cpp
    src/log/log_host.cpp
    src/cache/badge_cache.cpp
    src/cache/badge_changes.cpp
    src/cache/cache_main.cpp
    src/cache/channel.cpp
    src/git/submodule.cpp
    src/git/svn.cpp
    src/git/patch_serial.cpp
    src/changes/working_tree.cpp
    src/changes/revert.cpp)
target_include_directories(tortilla_git PUBLIC src)
target_link_libraries(tortilla_git PUBLIC ${TORTILLA_LIBGIT2} rapport::rapport)
target_compile_features(tortilla_git PUBLIC cxx_std_23)
if(WIN32)
    # The log windows' host's pipe: its owner checked, its access its user's only.
    target_link_libraries(tortilla_git PRIVATE advapi32 user32)
endif()

# The app but main(): its windows, which the tests build too (on the null
# backend).
add_library(tortilla_app STATIC
    src/log/log_window.cpp
    src/log/log_tab.cpp
    src/log/log_tab_page.cpp
    src/log/log_actions.cpp
    src/log/log_sync.cpp
    src/log/forge_panel.cpp
    src/log/reflog_window.cpp
    src/log/worktree_window.cpp
    src/log/bisect_dialog.cpp
    src/log/show_dialogs.cpp
    src/log/history_actions.cpp
    src/log/history_dialogs.cpp
    src/log/open_repository_dialog.cpp
    src/ui/export_dialog.cpp
    src/changes/changes_view.cpp
    src/changes/changes_window.cpp
    src/changes/commit_window.cpp
    src/changes/file_action_window.cpp
    src/changes/conflict_editor.cpp
    src/ui/stash_dialog.cpp
    src/ui/submodule_dialogs.cpp
    src/ui/svn_dialogs.cpp
    src/ui/patch_serial_dialogs.cpp
    src/ui/review_patch.cpp
    src/ui/reset_dialog.cpp
    src/ui/remotes_page.cpp
    src/ui/accounts_page.cpp
    src/ui/pull_request_dialog.cpp
    src/ui/merge_pr_dialog.cpp
    src/blame/blame_window.cpp
    src/ui/repo_browser.cpp
    src/rebase/rebase_window.cpp
    src/ui/compare.cpp
    src/ui/busy_pointer.cpp
    src/ui/progress_dialog.cpp
    src/ui/diff_window.cpp
    src/ui/diff_view.cpp
    src/ui/settings_dialog.cpp
    src/shell/menu_icons.cpp
    src/forge/avatars.cpp
    src/ui/repo_icon.cpp
    src/util/restart_explorer.cpp
    src/ui/welcome_window.cpp
    src/changes/remove.cpp
    src/changes/cleanup_dialog.cpp
    src/changes/changed_files_window.cpp
    src/changes/ignore_dialog.cpp
    src/i18n.cpp
    src/ui/askpass.cpp
    src/ui/windows.cpp
    src/remote/pull_fetch_dialog.cpp
    src/remote/push_dialog.cpp
    src/remote/clone_dialog.cpp
    src/branch/ref_chooser.cpp
    src/branch/create_ref_dialog.cpp
    src/branch/switch_dialog.cpp
    src/branch/merge_dialog.cpp
    src/branch/browse_refs.cpp
    src/ui/create_repo_dialog.cpp
    src/ui/git_missing.cpp
    src/ui/trust_repository.cpp
    src/changes/rename_dialog.cpp)
target_link_libraries(tortilla_app PUBLIC rapport::rapport tortilla_git)

add_executable(tortilla src/main.cpp)
target_link_libraries(tortilla PRIVATE rapport::rapport tortilla_app)
if(APPLE)
    target_link_libraries(tortilla_app PUBLIC rapport::shell_finder)
    tortilla_macos_bundle(tortilla)
endif()
if(WIN32)
    enable_language(RC)
    target_sources(tortilla PRIVATE data/windows/tortilla.rc)
    set_target_properties(tortilla PROPERTIES WIN32_EXECUTABLE ON)  # no console window
    if(MSVC)
        # main(), not WinMain; and tortilla.rc carries the manifest.
        target_link_options(tortilla PRIVATE /ENTRY:mainCRTStartup /MANIFEST:NO)
    endif()
endif()

# A static rapport registers the backends linked in, from a generated source
# (a registration inside a static library would be dropped by the linker).
if(RAPPORT_STATIC)
    set(builtins "#include <rapport/rapport.h>\n")
    foreach(backend cocoa win32 qt6 gtk4 gtk3)
        if(TARGET rapport::backend_${backend})
            string(APPEND builtins "RAPPORT_BUILTIN_BACKEND(${backend});\n")
            target_link_libraries(tortilla PRIVATE rapport::backend_${backend})
        endif()
    endforeach()
    file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/builtin_backends.cpp CONTENT "${builtins}")
    target_sources(tortilla PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/builtin_backends.cpp)
endif()

# The file manager's context menu: TortoiseGit's Explorer menu, launching
# tortilla [spec 4]. On Windows built beside tortilla, which registers it
# (tortilla --register-shell); on Linux one extension per file manager, each
# its own install component (tortilla-shell-nautilus, ...), which packages
# put in the file manager's extension directory.
rapport_add_shell_extension(tortilla-shell
    NAME "Tortilla" ID org.tortilla.Tortilla
    WINDOWS_CLSID {D73E7C0C-F88B-4DD5-AC56-9AABAB52E4EB}
    MACOS_BUNDLE tortilla MACOS_SIGN_IDENTITY "${TORTILLA_SIGN_IDENTITY}"
    MACOS_TOOLBAR_SYMBOL arrow.triangle.branch
    MACOS_TOOLBAR_TIP "Git commands for this folder or selection"
    MACOS_RESOURCES ${TORTILLA_FINDER_ICONS}
    SOURCES src/shell/shell_provider.cpp src/cache/channel.cpp src/cache/badge_changes.cpp)
target_include_directories(tortilla-shell_provider PRIVATE src)
target_sources(tortilla-shell_provider PRIVATE src/util/settings_recovery.cpp src/util/sha256.cpp)
if(WIN32)
    target_link_libraries(tortilla-shell_provider PRIVATE advapi32)
endif()
if(UNIX)
    include(GNUInstallDirs)
    target_compile_definitions(tortilla-shell_provider PRIVATE
        TORTILLA_INSTALL_BINDIR="${CMAKE_INSTALL_FULL_BINDIR}")
endif()
# Its icons, beside it as installed (tools/make_menu_icons.cpp draws them,
# the badges' too).
add_custom_command(TARGET tortilla-shell-probe POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/data/windows/tortilla.ico
            $<TARGET_FILE_DIR:tortilla-shell-probe>/tortilla.ico
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/data/windows/menu
            $<TARGET_FILE_DIR:tortilla-shell-probe>/menu
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/data/windows/badges
            $<TARGET_FILE_DIR:tortilla-shell-probe>/badges)
if(APPLE)
    tortilla_sign_macos_bundle(tortilla)
else()
    target_link_libraries(tortilla PRIVATE rapport::shell)
endif()

# The welcome window's mascot, built in: nothing to install or lose.
set(TORTILLA_MASCOT_PNG ${CMAKE_CURRENT_SOURCE_DIR}/data/icons/hicolor/256x256/apps/tortilla.png)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${TORTILLA_MASCOT_PNG})
file(READ ${TORTILLA_MASCOT_PNG} TORTILLA_MASCOT HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," TORTILLA_MASCOT "${TORTILLA_MASCOT}")
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/mascot.cpp CONTENT
     "#include <cstddef>\n#include <cstdint>\nnamespace tortilla\n{\nextern const uint8_t k_mascot_png[] = {${TORTILLA_MASCOT}};\nextern const size_t k_mascot_png_size = sizeof k_mascot_png;\n}\n")
target_sources(tortilla_app PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/mascot.cpp)

# The icon at each size, whole and split into its shell and the rest,
# built in too: windows tint the shell per repository, and carry the icon
# itself otherwise (src/ui/repo_icon.cpp).
set(TORTILLA_ICON_LAYERS "")
set(TORTILLA_ICON_TABLE "")
foreach(n 16 20 24 32 40 48 64 256)
    foreach(part icon body shell)
        set(png ${CMAKE_CURRENT_SOURCE_DIR}/data/icons/layers/${part}-${n}.png)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${png})
        file(READ ${png} bytes HEX)
        string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${bytes}")
        string(APPEND TORTILLA_ICON_LAYERS "const uint8_t ${part}_${n}[] = {${bytes}};\n")
    endforeach()
    string(APPEND TORTILLA_ICON_TABLE
           "    {${n}, {icon_${n}, sizeof icon_${n}}, {body_${n}, sizeof body_${n}}, {shell_${n}, sizeof shell_${n}}},\n")
endforeach()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/icon_layers.cpp CONTENT
     "#include \"ui/repo_icon.h\"\nnamespace tortilla\n{\nnamespace\n{\n${TORTILLA_ICON_LAYERS}}\nextern const std::vector<icon_layers> k_icon_layers = {\n${TORTILLA_ICON_TABLE}};\n}\n")
target_sources(tortilla_app PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/icon_layers.cpp)
# The one version: the About box's, the packages' and the installer's
# (.github/ci reads it from the project() line above), and tortilla.exe's
# version resource, which wants it as four numbers.
target_compile_definitions(tortilla_app PUBLIC TORTILLA_VERSION="${PROJECT_VERSION}")
if(WIN32)
    target_compile_definitions(tortilla PRIVATE
        TORTILLA_VERSION_NUMBERS=${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0)
endif()

# Translations: Tortilla's and rapport's .po files, read as they are
# (data/translations; rapport/i18n). Copied beside the build's programs on
# every build (a changed translation relinks nothing), so a built tortilla
# finds them as an installed one does.
file(GLOB TORTILLA_TRANSLATIONS CONFIGURE_DEPENDS
     ${CMAKE_CURRENT_SOURCE_DIR}/data/translations/*.po ${CMAKE_CURRENT_SOURCE_DIR}/rapport/i18n/*.po)
if(APPLE)
    target_sources(tortilla PRIVATE ${TORTILLA_TRANSLATIONS})
    set_source_files_properties(${TORTILLA_TRANSLATIONS} PROPERTIES MACOSX_PACKAGE_LOCATION Resources/translations)
elseif(TORTILLA_TRANSLATIONS)
    add_custom_target(tortilla-translations ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:tortilla>/translations
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${TORTILLA_TRANSLATIONS}
                $<TARGET_FILE_DIR:tortilla>/translations
        COMMAND_EXPAND_LISTS)
    add_dependencies(tortilla-translations tortilla)
endif()

if(UNIX AND NOT APPLE)
    include(GNUInstallDirs)
    install(TARGETS tortilla RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT tortilla)
    cmake_path(ABSOLUTE_PATH RAPPORT_INSTALL_LIBDIR BASE_DIRECTORY ${CMAKE_INSTALL_PREFIX}
               OUTPUT_VARIABLE rapport_libdir)
    file(RELATIVE_PATH rapport_from_bin ${CMAKE_INSTALL_FULL_BINDIR} ${rapport_libdir})
    set_target_properties(tortilla PROPERTIES INSTALL_RPATH "$ORIGIN/${rapport_from_bin}")
    install(DIRECTORY data/icons/hicolor DESTINATION ${CMAKE_INSTALL_DATADIR}/icons
            COMPONENT tortilla)
    # The file managers' menu icons and the badges' emblems, from the icon
    # theme (hicolor/<n>x<n>/emblems/tortilla-badge-<kind>.png).
    install(DIRECTORY data/linux/icons/hicolor DESTINATION ${CMAKE_INSTALL_DATADIR}/icons
            COMPONENT tortilla)
    install(FILES ${TORTILLA_TRANSLATIONS} DESTINATION ${CMAKE_INSTALL_DATADIR}/tortilla/translations
            COMPONENT tortilla)
    # The welcome window's Licence and Third-party notices links open these.
    install(FILES LICENSE NOTICES.md DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/tortilla
            COMPONENT tortilla)
    install(FILES data/linux/tortilla.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications
            COMPONENT tortilla)

    # PCManFM's and PCManFM-Qt's menu: file manager actions, written from the
    # shell menu's labels and the catalogues (tools/make_fm_actions.cpp), and
    # the script their conditions run.
    # Settings writes the user's own set when its choices differ
    # (src/shell/fm_actions.h), from the names file packaged beside it.
    set(fm_condition ${CMAKE_INSTALL_FULL_LIBEXECDIR}/tortilla/fm-condition)
    set(fm_defines TORTILLA_FM_CONDITION="${fm_condition}"
                   TORTILLA_FM_PROGRAM="${CMAKE_INSTALL_FULL_BINDIR}/tortilla")
    target_sources(tortilla_app PRIVATE src/shell/fm_actions.cpp)
    target_compile_definitions(tortilla_app PUBLIC ${fm_defines})
    add_executable(tortilla-fm-actions tools/make_fm_actions.cpp src/shell/fm_actions.cpp)
    target_include_directories(tortilla-fm-actions PRIVATE src)
    target_link_libraries(tortilla-fm-actions PRIVATE rapport::rapport)
    target_compile_definitions(tortilla-fm-actions PRIVATE ${fm_defines})
    set(fm_actions ${CMAKE_CURRENT_BINARY_DIR}/file-manager/actions)
    set(fm_names ${CMAKE_CURRENT_BINARY_DIR}/fm-names/fm-names)
    add_custom_command(OUTPUT ${fm_actions}/tortilla.desktop ${fm_names}
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${fm_actions}
        COMMAND tortilla-fm-actions ${fm_actions} ${fm_names}
                ${CMAKE_CURRENT_SOURCE_DIR}/data/translations
                ${fm_condition} ${CMAKE_INSTALL_FULL_BINDIR}/tortilla
        DEPENDS tortilla-fm-actions ${TORTILLA_TRANSLATIONS})
    add_custom_target(tortilla-fm-actions-files ALL DEPENDS ${fm_actions}/tortilla.desktop)
    install(DIRECTORY ${fm_actions} DESTINATION ${CMAKE_INSTALL_DATADIR}/file-manager
            COMPONENT tortilla-shell-pcmanfm)
    install(FILES ${fm_names} DESTINATION ${CMAKE_INSTALL_DATADIR}/tortilla
            COMPONENT tortilla-shell-pcmanfm)
    install(PROGRAMS data/linux/fm-condition DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/tortilla
            COMPONENT tortilla-shell-pcmanfm)

    include(cmake/packaging.cmake)
endif()

add_executable(tortilla-graphdump tools/graphdump.cpp)
target_link_libraries(tortilla-graphdump PRIVATE tortilla_git)
if(NOT MSVC)
    target_compile_options(tortilla_git PUBLIC -Wno-missing-field-initializers)
endif()

add_executable(tortilla-tests tests/azure_credential_tests.cpp tests/azure_process_tests.cpp
               tests/azure_tests.cpp tests/azure_actions_tests.cpp tests/log_model_test.cpp
               tests/diff_tests.cpp tests/journal_tests.cpp
               tests/raw_client.cpp tests/log_page_tests.cpp tests/log_host_tests.cpp)
target_link_libraries(tortilla-tests PRIVATE tortilla_app rapport::rapport)

add_executable(tortilla-icon-preview tools/icon_preview.cpp)
target_link_libraries(tortilla-icon-preview PRIVATE tortilla_git rapport::rapport)

add_executable(tortilla-pr-marks-preview tools/pr_marks_preview.cpp)
target_link_libraries(tortilla-pr-marks-preview PRIVATE tortilla_git rapport::rapport)

add_executable(tortilla-show-dialogs-preview tools/show_dialogs_preview.cpp src/log/show_dialogs.cpp)
target_link_libraries(tortilla-show-dialogs-preview PRIVATE tortilla_git rapport::rapport)

add_executable(tortilla-history-dialogs-preview tools/history_dialogs_preview.cpp
               src/log/history_dialogs.cpp)
target_link_libraries(tortilla-history-dialogs-preview PRIVATE tortilla_git rapport::rapport)

add_executable(tortilla-rebase-tests tests/rebase_test.cpp)
target_link_libraries(tortilla-rebase-tests PRIVATE tortilla_git rapport::rapport)

# The tests run on the headless null backend: linked in, in a static build.
if(RAPPORT_STATIC AND TARGET rapport::backend_null)
    file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/null_backend.cpp
         CONTENT "#include <rapport/rapport.h>\nRAPPORT_BUILTIN_BACKEND(null);\n")
    foreach(test tortilla-tests tortilla-rebase-tests)
        target_sources(${test} PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/null_backend.cpp)
        target_link_libraries(${test} PRIVATE rapport::backend_null)
    endforeach()
endif()

if(APPLE AND RAPPORT_STATIC)
    foreach(test welcome log windows remote)
        add_executable(tortilla-${test}-test tests/macos_${test}.mm
                       ${CMAKE_CURRENT_BINARY_DIR}/builtin_backends.cpp)
        set_target_properties(tortilla-${test}-test PROPERTIES OBJCXX_STANDARD 23)
        target_link_libraries(tortilla-${test}-test PRIVATE tortilla_app rapport::backend_cocoa)
    endforeach()
endif()
