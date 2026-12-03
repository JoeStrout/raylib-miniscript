# CMake toolchain file for cross-compiling with Zig (zig cc / zig c++).
#
# Zig bundles clang plus the C/C++ runtime and system import libraries for many
# targets, so one Mac can build Windows and Linux executables.  Normally used
# through scripts/build-cross.sh; by hand:
#
#   cmake -S . -B build/windows-x86_64 -DCMAKE_TOOLCHAIN_FILE=cmake/zig-toolchain.cmake \
#         -DZIG_TARGET=x86_64-windows-gnu -DCMAKE_BUILD_TYPE=Release
#
# ZIG_TARGET   a zig target triple: x86_64-windows-gnu, x86_64-linux-gnu.2.31, ...
# ZIG_SYSROOT  (Linux) folder of extra headers and libraries the target needs
#              (X11, curl); see scripts/make-linux-sysroot.sh.
# See notes/BUILDING.md.

# try_compile projects re-read this file in a fresh scope; pass these along.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES ZIG_TARGET ZIG_SYSROOT)

if(NOT ZIG_TARGET)
    message(FATAL_ERROR "zig-toolchain.cmake: set ZIG_TARGET, e.g. -DZIG_TARGET=x86_64-windows-gnu")
endif()

find_program(ZIG_EXE zig HINTS /opt/homebrew/bin /usr/local/bin REQUIRED)

if(ZIG_TARGET MATCHES "-windows")
    set(CMAKE_SYSTEM_NAME Windows)
elseif(ZIG_TARGET MATCHES "-linux")
    set(CMAKE_SYSTEM_NAME Linux)
elseif(ZIG_TARGET MATCHES "-macos")
    set(CMAKE_SYSTEM_NAME Darwin)
else()
    message(FATAL_ERROR "zig-toolchain.cmake: unrecognized ZIG_TARGET '${ZIG_TARGET}'")
endif()
string(REGEX MATCH "^[^-]+" CMAKE_SYSTEM_PROCESSOR "${ZIG_TARGET}")

# A compiler given as a list: the program, then arguments CMake always passes.
set(CMAKE_C_COMPILER   "${ZIG_EXE}" cc  -target ${ZIG_TARGET})
set(CMAKE_CXX_COMPILER "${ZIG_EXE}" c++ -target ${ZIG_TARGET})
set(CMAKE_AR     "${CMAKE_CURRENT_LIST_DIR}/zig/ar"     CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${CMAKE_CURRENT_LIST_DIR}/zig/ranlib" CACHE FILEPATH "" FORCE)

# Zig warns about __DATE__/__TIME__ (not reproducible) as an error by default;
# MiniScript2 uses them for its version info.
string(APPEND CMAKE_C_FLAGS_INIT   " -Wno-date-time")
string(APPEND CMAKE_CXX_FLAGS_INIT " -Wno-date-time")

# Strip release executables: otherwise zig's libc++ brings along its debug
# info (tens of MB).
string(APPEND CMAKE_EXE_LINKER_FLAGS_RELEASE_INIT " -s")

if(ZIG_SYSROOT)
    # Not CMAKE_SYSROOT: zig supplies the C library and its headers itself, and
    # the sysroot holds only the extra libraries.  -idirafter keeps zig's libc
    # headers ahead of anything in the sysroot.
    set(_zig_libdir "${ZIG_SYSROOT}/usr/lib/${CMAKE_SYSTEM_PROCESSOR}-linux-gnu")
    set(_zig_inc "-idirafter ${ZIG_SYSROOT}/usr/include -idirafter ${ZIG_SYSROOT}/usr/include/${CMAKE_SYSTEM_PROCESSOR}-linux-gnu")
    string(APPEND CMAKE_C_FLAGS_INIT   " ${_zig_inc}")
    string(APPEND CMAKE_CXX_FLAGS_INIT " ${_zig_inc}")
    string(APPEND CMAKE_EXE_LINKER_FLAGS_INIT " -L${ZIG_SYSROOT}/stubs -L${_zig_libdir}")
endif()

# Find target libraries and headers only in the sysroot, never on this Mac.
set(CMAKE_FIND_ROOT_PATH ${ZIG_SYSROOT})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
