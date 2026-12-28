cmake_minimum_required(VERSION 3.12)

# Oldest macOS the desktop build supports. Must be set before project().
# Override with -DCMAKE_OSX_DEPLOYMENT_TARGET=...
set(CMAKE_OSX_DEPLOYMENT_TARGET "13.6" CACHE STRING "Minimum macOS version to target")

project(raylib-miniscript VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Build folders are build/<os>-<arch> (build/mac-arm64, build/windows-x86_64,
# build/linux-x86_64, ...) and build/web.  Each compiles its own copy of raylib
# (cmake/raylib.cmake), so they never conflict.  See notes/BUILDING.md.

# Emit compile_commands.json in the build folder, which clangd (and other
# LSP/tooling) reads to learn the include paths and defines for each source
# file. The repo root has a symlink pointing at the desktop build's copy.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# MiniScript 2 source files.
#
# MiniScript2 is a sibling repo reached through the MiniScript2 symlink
# (-> ../miniscript2). We compile it from source rather than linking a
# prebuilt static library, because the same sources must also compile into
# the Emscripten/wasm web build, where a native .a cannot be linked.
#
# It has two source trees:
#   cpp/core   - hand-written core runtime (.cpp and .c)
#   generated  - C++ transpiled from the C# reference implementation (*.g.cpp).
#                This set changes when MiniScript2 is re-transpiled, so we glob
#                it (CONFIGURE_DEPENDS re-globs when the folder contents change).
# The editline REPL sources are intentionally excluded; this is a GUI host.
set(MS2_DIR ${CMAKE_SOURCE_DIR}/MiniScript2)

file(GLOB MS2_CORE_SOURCES CONFIGURE_DEPENDS
    ${MS2_DIR}/cpp/core/*.cpp
    ${MS2_DIR}/cpp/core/*.c
)
list(FILTER MS2_CORE_SOURCES EXCLUDE REGEX "core/test_.*")
list(FILTER MS2_CORE_SOURCES EXCLUDE REGEX "core/debug_.*")

file(GLOB MS2_GEN_SOURCES CONFIGURE_DEPENDS
    ${MS2_DIR}/generated/*.g.cpp
)
# App.g.cpp is MS2's standalone command-line app entry point (defines main());
# exclude it since raylib-miniscript provides its own main (src/main.cpp).
list(FILTER MS2_GEN_SOURCES EXCLUDE REGEX "generated/App\\.g\\.cpp$")

set(MINISCRIPT_SOURCES ${MS2_CORE_SOURCES} ${MS2_GEN_SOURCES})

# Application source files
set(APP_SOURCES
    src/main.cpp
    src/loadfile.cpp
    src/RaylibIntrinsics.cpp
    src/RaylibTypes.cpp
    src/RawData.cpp
    src/MatrixCore.cpp
    src/MatrixClass.cpp
    src/PhysicsCore.cpp
    src/RAudio.cpp
    src/RCore.cpp
    src/RLgl.cpp
    src/RMath.cpp
    src/RModels.cpp
    src/RShapes.cpp
    src/RText.cpp
    src/RTextures.cpp
    src/RaylibConstants.cpp
    src/FileModule.cpp
    src/MoreIntrinsics.cpp
    src/HttpModule.cpp
    src/JoystickModule.cpp
    src/InterpModule.cpp
    src/Sandbox.cpp
    src/HostMap.cpp
    src/FileSystem.cpp
    src/HostPaths.cpp
    src/UserDisks.cpp
    src/Profiler.cpp
    src/external/miniz/miniz.c   # zip archives as disks (fs::ZipBackend)
)

# Create executable
add_executable(raylib-miniscript
    ${APP_SOURCES}
    ${MINISCRIPT_SOURCES}
)

# raylib, compiled into this build directory (target `raylib`).
include(${CMAKE_SOURCE_DIR}/cmake/raylib.cmake)
target_link_libraries(raylib-miniscript raylib)

# The Interp class (child interpreters; see notes/HOSTING_MS.md).  On by
# default: Mini Micro 2 is meant to be this stock binary plus a tree of
# MiniScript, and its shell cannot exist without Interp.  Turn it off for a
# build that should expose no way to spawn a second interpreter.
option(MS_ENABLE_INTERP "Expose the Interp class (child interpreters) to script" ON)
if(MS_ENABLE_INTERP)
    target_compile_definitions(raylib-miniscript PRIVATE MS_ENABLE_INTERP)
endif()

# Include directories (common to all platforms)
target_include_directories(raylib-miniscript PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${MS2_DIR}/cpp/core
    ${MS2_DIR}/cpp
    ${MS2_DIR}/generated
)

if(EMSCRIPTEN)
    # On web, build/web/assets is a symlink to assets/, so the page always
    # serves the live files: edit, then reload, with no rebuild.  (A local
    # server follows the link; to upload the loose files, copy with cp -RL or
    # rsync -L, or use a file package -- see package-web.sh.)  A real directory
    # left there by an older build, which copied the files, is replaced.
    set(WEB_ASSETS_LINK ${CMAKE_BINARY_DIR}/assets)
    if(NOT IS_SYMLINK ${WEB_ASSETS_LINK})
        file(REMOVE_RECURSE ${WEB_ASSETS_LINK})
        file(RELATIVE_PATH WEB_ASSETS_TARGET ${CMAKE_BINARY_DIR} ${CMAKE_SOURCE_DIR}/assets)
        execute_process(COMMAND ${CMAKE_COMMAND} -E create_symlink
            ${WEB_ASSETS_TARGET} ${WEB_ASSETS_LINK})
    endif()
else()
    # Copy assets to the build directory.  This is its own target, with no
    # outputs, so it runs on every build -- not only when the binary relinks, as
    # a POST_BUILD step would -- and the build folder's assets/ never lags behind edits to
    # assets/.
    add_custom_target(copy_assets ALL
        COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_SOURCE_DIR}/assets
        ${CMAKE_BINARY_DIR}/assets
        COMMENT "Copying assets to build directory"
    )
    add_dependencies(raylib-miniscript copy_assets)
endif()

if(EMSCRIPTEN)
    #---------------------------------------------------------------------------
    # Web build (Emscripten)
    #---------------------------------------------------------------------------
    # -O2, and no -fexceptions: with it, Emscripten implements C++ exceptions
    # in JavaScript, wrapping every call that might throw -- the dominant cost
    # of running a bytecode VM.  Without exceptions a throw aborts, so nothing
    # on web may rely on catching one.
    #
    # And no -sASYNCIFY, for a similar reason.  It rewrites everything that can
    # be on the stack during a wait, including the VM's main loop, which made
    # scripts over twice as slow in Safari, and took its optimizer more than a
    # gigabyte, crashing the page on iOS.  So C++ here can't wait for JavaScript
    # (EM_ASYNC_JS, emscripten_sleep): an intrinsic that must wait returns a
    # partial result and is called again, as `import` and `http` do.
    target_compile_options(raylib-miniscript PRIVATE
        -O2
        -Wall
        -DPLATFORM_WEB
    )

    target_link_options(raylib-miniscript PRIVATE
        -sUSE_GLFW=3
        # raylib is built for GRAPHICS_API_OPENGL_ES3 (see cmake/raylib.cmake)
        -sUSE_WEBGL2=1
        -sMIN_WEBGL_VERSION=2
        -sFETCH=1
        -sALLOW_MEMORY_GROWTH=1
        # Keep the heap an ordinary ArrayBuffer.  Emscripten 6.0.2 makes it a
        # resizable one by default, which WebGL rejects (texture uploads fail);
        # it is off by default in other releases.
        -sGROWABLE_ARRAYBUFFERS=0
        -sTOTAL_MEMORY=67108864
        -sSTACK_SIZE=5242880
        -sFORCE_FILESYSTEM=1
        # IDBFS: emscripten's IndexedDB-backed file system, for the app data
        # directory -- the only storage on web that survives a reload (see
        # src/HostPaths.cpp).  Mounted only when a script first asks for it.
        -lidbfs.js
        -sEXPORTED_RUNTIME_METHODS=FS_createPath,FS_createDataFile,addRunDependency,removeRunDependency
        -sEXPORTED_FUNCTIONS=['_main','_malloc']
        --pre-js ${CMAKE_SOURCE_DIR}/web/prevent-defaults.js
    )

    set_target_properties(raylib-miniscript PROPERTIES SUFFIX ".html")

    if(EXISTS ${CMAKE_SOURCE_DIR}/web/shell.html)
        target_link_options(raylib-miniscript PRIVATE --shell-file ${CMAKE_SOURCE_DIR}/web/shell.html)
    endif()

    # The --pre-js and --shell-file inputs go into the linked output, but as
    # link flags CMake doesn't know that; without this, editing only one of
    # them leaves the build thinking it's up to date, and nothing relinks.
    set(WEB_LINK_DEPENDS ${CMAKE_SOURCE_DIR}/web/prevent-defaults.js)
    if(EXISTS ${CMAKE_SOURCE_DIR}/web/shell.html)
        list(APPEND WEB_LINK_DEPENDS ${CMAKE_SOURCE_DIR}/web/shell.html)
    endif()
    set_target_properties(raylib-miniscript PROPERTIES LINK_DEPENDS "${WEB_LINK_DEPENDS}")

    # Copy index.html to build directory
    if(EXISTS ${CMAKE_SOURCE_DIR}/web/index.html)
        add_custom_command(TARGET raylib-miniscript POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy
            ${CMAKE_SOURCE_DIR}/web/index.html
            ${CMAKE_BINARY_DIR}/index.html
            COMMENT "Copying index.html to build directory"
        )
    endif()

    message(STATUS "raylib-miniscript Configuration: Web (Emscripten)")
    message(STATUS "  Raylib library: ${RAYLIB_WEB_LIB}")
    message(STATUS "  Output: raylib-miniscript.html, .js, .wasm")

else()
    #---------------------------------------------------------------------------
    # Desktop build (Mac/Win/Linux)
    #---------------------------------------------------------------------------
    target_compile_options(raylib-miniscript PRIVATE
        -O2
        -Wall
        -DPLATFORM_DESKTOP
        -fexceptions
    )

    # Platform-specific libraries
    if(APPLE)
        target_link_libraries(raylib-miniscript
            "-framework IOKit"
            "-framework Cocoa"
            "-framework OpenGL"
            "-framework QuartzCore"   # GLFW (raylib 6.2+) references CAMetalLayer
        )
        # libcurl is a macOS system library — no download, zero binary bloat.
        find_package(CURL REQUIRED)
        target_link_libraries(raylib-miniscript CURL::libcurl)
    elseif(UNIX AND CMAKE_CROSSCOMPILING)
        # Cross-compiled with zig (see notes/BUILDING.md).  X11 and curl come
        # from ZIG_SYSROOT; curl links against a stub (see make-linux-sysroot.sh)
        # so the binary works with any distribution's libcurl.so.4.  No GL: GLFW
        # loads libGL at run time.
        target_link_libraries(raylib-miniscript
            curl
            X11
            m
            pthread
            dl
            rt
        )
    elseif(UNIX)
        find_package(CURL REQUIRED)
        target_link_libraries(raylib-miniscript
            CURL::libcurl
            GL
            m
            pthread
            dl
            rt
            X11
        )
    elseif(WIN32)
        target_link_libraries(raylib-miniscript
            opengl32
            gdi32
            winmm
            winhttp  # WinHTTP is built into Windows; SChannel provides TLS
        )
    endif()

    message(STATUS "raylib-miniscript Configuration: Desktop")
    message(STATUS "  Platform: ${CMAKE_SYSTEM_NAME}")

    #---------------------------------------------------------------------------
    # fs_tests - tests for the virtual file system layer (src/FileSystem.cpp)
    #
    # Not part of the default build; build it explicitly:
    #   cmake --build build/mac-arm64 --target fs_tests && ./build/mac-arm64/fs_tests
    # It links raylib because RawData.cpp (which owns BinaryData) includes
    # RaylibTypes.h, and because it tests the host's raylib LoadFileData /
    # LoadFileText callbacks (loadfile.cpp); FileSystem.cpp itself has no
    # raylib dependency.
    #---------------------------------------------------------------------------
    add_executable(fs_tests EXCLUDE_FROM_ALL
        tests/fs_tests.cpp
        src/FileSystem.cpp
        src/Sandbox.cpp
        src/HostMap.cpp
        src/loadfile.cpp
        src/external/miniz/miniz.c
        src/RawData.cpp
        src/RaylibTypes.cpp
        ${MINISCRIPT_SOURCES}
    )

    target_include_directories(fs_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${MS2_DIR}/cpp/core
        ${MS2_DIR}/cpp
        ${MS2_DIR}/generated
    )

    target_compile_options(fs_tests PRIVATE -O0 -g -Wall -DPLATFORM_DESKTOP -fexceptions)
    target_link_libraries(fs_tests raylib)

    if(APPLE)
        target_link_libraries(fs_tests
            "-framework IOKit"
            "-framework Cocoa"
            "-framework OpenGL"
            "-framework QuartzCore"   # GLFW (raylib 6.2+) references CAMetalLayer
        )
    elseif(UNIX)
        target_link_libraries(fs_tests GL m pthread dl rt X11)
    endif()

    #---------------------------------------------------------------------------
    # interp_tests - the seeding spike, and the Interp class built on it
    #
    # Exercises the MiniScript runtime directly (two Interpreters, seeded
    # globals, shared library code) plus src/InterpModule.cpp, which depends on
    # nothing but MiniScript and src/Sandbox.cpp -- so this needs no raylib.
    #
    #   cmake --build build/mac-arm64 --target interp_tests && ./build/mac-arm64/interp_tests
    #---------------------------------------------------------------------------
    add_executable(interp_tests EXCLUDE_FROM_ALL
        tests/interp_tests.cpp
        src/InterpModule.cpp
        src/Sandbox.cpp
        src/HostMap.cpp
        ${MINISCRIPT_SOURCES}
    )

    target_include_directories(interp_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${MS2_DIR}/cpp/core
        ${MS2_DIR}/cpp
        ${MS2_DIR}/generated
    )

    target_compile_options(interp_tests PRIVATE -O0 -g -Wall -DPLATFORM_DESKTOP -fexceptions)

    #---------------------------------------------------------------------------
    # plugin_events_tests - src/PluginEvents.h (the plugin event queue)
    #
    # Needs only the MiniScript runtime.
    #
    #   cmake --build build/mac-arm64 --target plugin_events_tests && ./build/mac-arm64/plugin_events_tests
    #---------------------------------------------------------------------------
    add_executable(plugin_events_tests EXCLUDE_FROM_ALL
        tests/plugin_events_tests.cpp
        ${MINISCRIPT_SOURCES}
    )

    target_include_directories(plugin_events_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${MS2_DIR}/cpp/core
        ${MS2_DIR}/cpp
        ${MS2_DIR}/generated
    )

    target_compile_options(plugin_events_tests PRIVATE -O0 -g -Wall -DPLATFORM_DESKTOP -fexceptions -pthread)
    target_link_libraries(plugin_events_tests pthread)

    #---------------------------------------------------------------------------
    # handle_tests - the native _handle fields of the raylib types
    #
    # Runs hostile scripts (forged numeric handles, wrong-type handles, use after
    # Unload) through the real raylib intrinsics.  It is the whole app minus
    # main.cpp, so it takes its include paths, defines and libraries from the
    # raylib-miniscript target rather than repeating them.  No window is opened.
    #
    #   cmake --build build/mac-arm64 --target handle_tests && ./build/mac-arm64/handle_tests
    #---------------------------------------------------------------------------
    set(HANDLE_TEST_APP_SOURCES ${APP_SOURCES})
    list(REMOVE_ITEM HANDLE_TEST_APP_SOURCES src/main.cpp)

    add_executable(handle_tests EXCLUDE_FROM_ALL
        tests/handle_tests.cpp
        ${HANDLE_TEST_APP_SOURCES}
        ${MINISCRIPT_SOURCES}
    )

    target_include_directories(handle_tests PRIVATE
        $<TARGET_PROPERTY:raylib-miniscript,INCLUDE_DIRECTORIES>
    )
    target_compile_definitions(handle_tests PRIVATE
        $<TARGET_PROPERTY:raylib-miniscript,COMPILE_DEFINITIONS>
    )
    target_compile_options(handle_tests PRIVATE -O0 -g -Wall -DPLATFORM_DESKTOP -fexceptions)
    target_link_libraries(handle_tests
        $<TARGET_PROPERTY:raylib-miniscript,LINK_LIBRARIES>
    )

    #---------------------------------------------------------------------------
    # trusted_tests - the trusted interpreter against the real file module
    #
    # What Interp.createTrusted's privilege buys (host file access, mountHost,
    # mountBytes) and that nobody else gets it.  Built like handle_tests; no
    # window.  The Interp-side rules are in interp_tests.
    #
    #   cmake --build build/mac-arm64 --target trusted_tests && ./build/mac-arm64/trusted_tests
    #---------------------------------------------------------------------------
    add_executable(trusted_tests EXCLUDE_FROM_ALL
        tests/trusted_tests.cpp
        ${HANDLE_TEST_APP_SOURCES}
        ${MINISCRIPT_SOURCES}
    )

    target_include_directories(trusted_tests PRIVATE
        $<TARGET_PROPERTY:raylib-miniscript,INCLUDE_DIRECTORIES>
    )
    target_compile_definitions(trusted_tests PRIVATE
        $<TARGET_PROPERTY:raylib-miniscript,COMPILE_DEFINITIONS>
    )
    target_compile_options(trusted_tests PRIVATE -O0 -g -Wall -DPLATFORM_DESKTOP -fexceptions)
    target_link_libraries(trusted_tests
        $<TARGET_PROPERTY:raylib-miniscript,LINK_LIBRARIES>
    )

    #---------------------------------------------------------------------------
    # known_issues_tests - one test per bug in notes/KNOWN_ISSUES.md
    #
    # Each test checks the fixed behavior, so it fails until its bug is fixed.
    # Built like handle_tests (the whole app minus main.cpp, no window); each
    # test runs in a forked child so a crash fails only that test.
    #
    #   cmake --build build/mac-arm64 --target known_issues_tests && ./build/mac-arm64/known_issues_tests
    #---------------------------------------------------------------------------
    add_executable(known_issues_tests EXCLUDE_FROM_ALL
        tests/known_issues_tests.cpp
        ${HANDLE_TEST_APP_SOURCES}
        ${MINISCRIPT_SOURCES}
    )

    target_include_directories(known_issues_tests PRIVATE
        $<TARGET_PROPERTY:raylib-miniscript,INCLUDE_DIRECTORIES>
    )
    target_compile_definitions(known_issues_tests PRIVATE
        $<TARGET_PROPERTY:raylib-miniscript,COMPILE_DEFINITIONS>
    )
    target_compile_options(known_issues_tests PRIVATE -O0 -g -Wall -DPLATFORM_DESKTOP -fexceptions)
    target_link_libraries(known_issues_tests
        $<TARGET_PROPERTY:raylib-miniscript,LINK_LIBRARIES>
    )
endif()

#-------------------------------------------------------------------------------
# Plugins (see plugins/README.md)
#
# Every folder under plugins/ (except plugins/examples) is compiled into the
# engine: its *.cpp files are added to the build, and a table of the plugins is
# generated for src/Plugin.cpp.
# A plugin may have a plugin.cmake to add include dirs, defines, or libraries
# (use the plain target_link_libraries(raylib-miniscript ...) form, with no
# PRIVATE/PUBLIC, to match the rest of this file); set MS_PLUGIN_SKIP there to
# leave the plugin out on a platform where it doesn't apply.  Plugins can also
# be left out from the command line: -DMS_DISABLE_PLUGINS="steam;ads"
#
# Plugins that can't live in this repo (an SDK whose licence forbids
# redistribution) go in another directory laid out like plugins/ -- a folder per
# plugin -- named by -DMS_EXTRA_PLUGIN_DIRS="/path/one;/path/two" (or an
# environment variable of the same name).  Relative paths are taken from here.
# The example plugins are built that way too: -DMS_EXTRA_PLUGIN_DIRS=plugins/examples
# This block must stay after the platform sections above.
#-------------------------------------------------------------------------------
set(MS_DISABLE_PLUGINS "" CACHE STRING "Semicolon-separated names of plugin folders to leave out")
set(MS_EXTRA_PLUGIN_DIRS "" CACHE STRING "Semicolon-separated directories of extra plugins, laid out like plugins/")
set(MS_PLUGIN_DECLS "")
set(MS_PLUGIN_ROWS "")
set(MS_PLUGIN_NAMES "")

set(MS_PLUGIN_ROOTS ${CMAKE_SOURCE_DIR}/plugins)
set(MS_EXTRA_DIRS ${MS_EXTRA_PLUGIN_DIRS})
if(NOT MS_EXTRA_DIRS AND DEFINED ENV{MS_EXTRA_PLUGIN_DIRS})
    set(MS_EXTRA_DIRS $ENV{MS_EXTRA_PLUGIN_DIRS})
endif()
foreach(EXTRA_DIR ${MS_EXTRA_DIRS})
    get_filename_component(EXTRA_DIR_ABS ${EXTRA_DIR} ABSOLUTE BASE_DIR ${CMAKE_SOURCE_DIR})
    if(IS_DIRECTORY ${EXTRA_DIR_ABS})
        list(APPEND MS_PLUGIN_ROOTS ${EXTRA_DIR_ABS})
    else()
        message(WARNING "MS_EXTRA_PLUGIN_DIRS: '${EXTRA_DIR}' is not a directory, ignoring")
    endif()
endforeach()

set(MS_PLUGIN_DIRS "")
foreach(PLUGIN_ROOT ${MS_PLUGIN_ROOTS})
    file(GLOB ROOT_ENTRIES CONFIGURE_DEPENDS LIST_DIRECTORIES true ${PLUGIN_ROOT}/*)
    list(SORT ROOT_ENTRIES)
    list(APPEND MS_PLUGIN_DIRS ${ROOT_ENTRIES})
endforeach()
foreach(PLUGIN_DIR ${MS_PLUGIN_DIRS})
    if(NOT IS_DIRECTORY ${PLUGIN_DIR})
        continue()
    endif()
    if(PLUGIN_DIR STREQUAL "${CMAKE_SOURCE_DIR}/plugins/examples")
        continue()   # opt-in only, through MS_EXTRA_PLUGIN_DIRS
    endif()
    get_filename_component(PLUGIN_NAME ${PLUGIN_DIR} NAME)
    if(NOT PLUGIN_NAME MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
        message(FATAL_ERROR "Plugin folder '${PLUGIN_NAME}' must be a valid C identifier")
    endif()
    if(NOT EXISTS ${PLUGIN_DIR}/plugin.cpp)
        message(STATUS "Plugin '${PLUGIN_NAME}': no plugin.cpp, skipping")
        continue()
    endif()
    if(PLUGIN_NAME STREQUAL "plugins")
        message(FATAL_ERROR "Plugin folder '${PLUGIN_DIR}': 'plugins' is reserved for the script-visible plugin list")
    endif()
    if(PLUGIN_NAME IN_LIST MS_PLUGIN_NAMES OR PLUGIN_NAME IN_LIST MS_PLUGIN_SKIPPED_NAMES)
        message(FATAL_ERROR "Plugin '${PLUGIN_NAME}' is found twice (second copy: ${PLUGIN_DIR}); plugin names must be unique")
    endif()
    if(PLUGIN_NAME IN_LIST MS_DISABLE_PLUGINS)
        message(STATUS "Plugin '${PLUGIN_NAME}': disabled by MS_DISABLE_PLUGINS")
        list(APPEND MS_PLUGIN_SKIPPED_NAMES ${PLUGIN_NAME})
        continue()
    endif()

    set(MS_PLUGIN_SKIP FALSE)
    if(EXISTS ${PLUGIN_DIR}/plugin.cmake)
        include(${PLUGIN_DIR}/plugin.cmake)   # sees PLUGIN_NAME and PLUGIN_DIR
    endif()
    if(MS_PLUGIN_SKIP)
        message(STATUS "Plugin '${PLUGIN_NAME}': skipped on this platform")
        list(APPEND MS_PLUGIN_SKIPPED_NAMES ${PLUGIN_NAME})
        continue()
    endif()

    file(READ ${PLUGIN_DIR}/plugin.cpp PLUGIN_TEXT)
    if(NOT PLUGIN_TEXT MATCHES "MS_PLUGIN\\(${PLUGIN_NAME}[ \t]*,")
        message(FATAL_ERROR "Plugin '${PLUGIN_NAME}': plugin.cpp must contain MS_PLUGIN(${PLUGIN_NAME}, ...). "
            "(To leave a plugin out on some platforms, set MS_PLUGIN_SKIP in its plugin.cmake.)")
    endif()

    file(GLOB PLUGIN_SOURCES CONFIGURE_DEPENDS ${PLUGIN_DIR}/*.cpp ${PLUGIN_DIR}/*.c)
    target_sources(raylib-miniscript PRIVATE ${PLUGIN_SOURCES})
    target_include_directories(raylib-miniscript PRIVATE ${PLUGIN_DIR})

    string(APPEND MS_PLUGIN_DECLS "const MSPluginHooks* MSPlugin_${PLUGIN_NAME}();\n")
    string(APPEND MS_PLUGIN_ROWS "    { \"${PLUGIN_NAME}\", MSPlugin_${PLUGIN_NAME} },\n")
    list(APPEND MS_PLUGIN_NAMES ${PLUGIN_NAME})
endforeach()

configure_file(${CMAKE_SOURCE_DIR}/cmake/plugin_registry.cpp.in
               ${CMAKE_BINARY_DIR}/plugin_registry.cpp @ONLY)
target_sources(raylib-miniscript PRIVATE src/Plugin.cpp ${CMAKE_BINARY_DIR}/plugin_registry.cpp)
target_include_directories(raylib-miniscript PRIVATE ${CMAKE_SOURCE_DIR}/src)
message(STATUS "Plugins: ${MS_PLUGIN_NAMES}")
