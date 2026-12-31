# raylib, compiled from the raylib submodule into the current build directory.
#
# Every build directory (build/mac-arm64, build/web, build/windows-x86_64, ...)
# gets its own raylib objects, so builds for different platforms never share or
# overwrite each other's files, and nothing is written into the submodule.
# CMake tracks raylib's sources like our own, so moving the submodule to a new
# commit rebuilds it with no stamp files needed.
#
# This follows what raylib/src/Makefile does for PLATFORM_DESKTOP_GLFW and
# PLATFORM_WEB (sources, defines, C standard, optimization level).  Defines the
# static library target `raylib`; its include directory is public.

set(RAYLIB_SRC ${CMAKE_SOURCE_DIR}/raylib/src)

set(RAYLIB_SOURCES
    ${RAYLIB_SRC}/rcore.c
    ${RAYLIB_SRC}/rshapes.c
    ${RAYLIB_SRC}/rtextures.c
    ${RAYLIB_SRC}/rtext.c
    ${RAYLIB_SRC}/rmodels.c
    ${RAYLIB_SRC}/raudio.c
)
if(NOT EMSCRIPTEN)
    # All of GLFW, in one file.  (On web, Emscripten supplies GLFW: -sUSE_GLFW=3.)
    list(APPEND RAYLIB_SOURCES ${RAYLIB_SRC}/rglfw.c)
endif()

add_library(raylib STATIC ${RAYLIB_SOURCES})
target_include_directories(raylib PUBLIC ${RAYLIB_SRC})
if(EMSCRIPTEN)
    target_include_directories(raylib PRIVATE ${RAYLIB_SRC}/external/glfw/include)
else()
    # Public on the desktop, where the host calls GLFW itself (RCore.cpp).
    target_include_directories(raylib PUBLIC ${RAYLIB_SRC}/external/glfw/include)
endif()

# raylib leaves JPG (and TGA) loading off by default; file.loadImage needs JPG.
target_compile_definitions(raylib PRIVATE SUPPORT_FILEFORMAT_JPG=1)

# -fno-strict-aliasing: jar_xm.h breaks strict aliasing (per raylib's Makefile).
# -w: raylib is third-party code; keep its warnings out of our build output.
target_compile_options(raylib PRIVATE -fno-strict-aliasing -w)

if(EMSCRIPTEN)
    # OpenGL ES 3 (WebGL2), whose GLSL ES 3.00 is close enough to desktop GLSL
    # 3.30 that one shader source can serve both (see AdaptShaderCode in
    # src/RCore.cpp).  Keep this in sync with the WebGL link options in
    # CMakeLists.txt.
    target_compile_definitions(raylib PRIVATE
        PLATFORM_WEB GRAPHICS_API_OPENGL_ES3 _GNU_SOURCE)
    target_compile_options(raylib PRIVATE -std=gnu99 -Os)
else()
    target_compile_definitions(raylib PRIVATE
        PLATFORM_DESKTOP_GLFW GRAPHICS_API_OPENGL_33)
    target_compile_options(raylib PRIVATE
        -std=c99 $<$<CONFIG:Release>:-O1> $<$<CONFIG:MinSizeRel>:-O1>)

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # Not _GNU_SOURCE: on glibc 2.38+ it redirects sscanf, strtol, ... to
        # __isoc23_* symbols, and the binary then won't run on older glibc.
        target_compile_definitions(raylib PRIVATE _DEFAULT_SOURCE)
        # GLFW's X11 backend.  It also runs under Wayland desktops, through
        # XWayland.  (GLFW's native Wayland backend would need wayland-scanner
        # at build time; raylib's Makefile leaves it off by default too.)
        target_compile_definitions(raylib PRIVATE _GLFW_X11)
    else()
        target_compile_definitions(raylib PRIVATE _GNU_SOURCE)
    endif()

    if(WIN32)
        target_compile_definitions(raylib PRIVATE UNICODE)
    endif()

    if(APPLE)
        # GLFW's Cocoa backend is Objective-C.
        set_source_files_properties(${RAYLIB_SRC}/rglfw.c PROPERTIES
            COMPILE_OPTIONS "-x;objective-c")
    endif()
endif()
