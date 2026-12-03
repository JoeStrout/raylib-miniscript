#!/bin/bash

# Build raylib-miniscript for several platforms from one Mac (see notes/BUILDING.md).
# Windows and Linux are cross-compiled with Zig; Mac builds use Apple's clang.
#
# Usage: scripts/build-cross.sh [clean] TARGET...
#   TARGET   mac-arm64        Apple Silicon Mac      -> build/mac-arm64/raylib-miniscript
#            mac-x86_64       Intel Mac              -> build/mac-x86_64/raylib-miniscript
#            windows-x86_64   Windows                -> build/windows-x86_64/raylib-miniscript.exe
#            linux-x86_64     Linux, glibc 2.31+     -> build/linux-x86_64/raylib-miniscript
#            linux-arm64      Linux on ARM           -> build/linux-arm64/raylib-miniscript
#            mac, windows, linux   short for mac-arm64, windows-x86_64, linux-x86_64
#            all              mac-arm64, windows-x86_64 and linux-x86_64 (what we ship)
#   clean    delete each target's build folder first
#
# Needs CMake, plus zig (brew install zig) for Windows and Linux.  The first
# build for a Linux architecture downloads the X11 and curl headers it needs
# into build/sysroot/ (see scripts/make-linux-sysroot.sh).

GREEN='\033[0;32m'
RED='\033[0;31m'
YELLOW='\033[1;33m'
NC='\033[0m'

# -P: see build-desktop.sh (keeps the recorded project path stable).
cd -P "$(dirname "$0")/.."

# Oldest glibc the Linux builds run on: 2.31 is Debian 11 / Ubuntu 20.04.
LINUX_GLIBC="2.31"

USAGE="Usage: scripts/build-cross.sh [clean] mac-arm64|mac-x86_64|windows-x86_64|linux-x86_64|linux-arm64|all ..."
CLEAN=0
TARGETS=()
for arg in "$@"; do
    case "$arg" in
        clean) CLEAN=1 ;;
        all) TARGETS+=(mac-arm64 windows-x86_64 linux-x86_64) ;;
        mac) TARGETS+=(mac-arm64) ;;
        windows) TARGETS+=(windows-x86_64) ;;
        linux) TARGETS+=(linux-x86_64) ;;
        mac-arm64|mac-x86_64|windows-x86_64|linux-x86_64|linux-arm64) TARGETS+=("$arg") ;;
        *) echo -e "${RED}Unknown argument: $arg${NC}"; echo "$USAGE"; exit 1 ;;
    esac
done
if [ ${#TARGETS[@]} -eq 0 ]; then
    echo "$USAGE"
    exit 1
fi

if [ ! -f "MiniScript2/generated/App.g.cpp" ]; then
    echo -e "${RED}Error: MiniScript2 generated sources not found!${NC}"
    echo "Run scripts/build-desktop.sh once for setup help."
    exit 1
fi

find_zig() {
    ZIG="${ZIG:-$(command -v zig || echo /opt/homebrew/bin/zig)}"
    if [ ! -x "$ZIG" ]; then
        echo -e "${RED}Error: zig not found.${NC}  Install it with: brew install zig"
        return 1
    fi
    export ZIG
}

# configure_and_build DIR [cmake args...]
configure_and_build() {
    local DIR="$1"
    shift
    [ "$CLEAN" = "1" ] && rm -rf "$DIR"
    cmake -S . -B "$DIR" -DCMAKE_BUILD_TYPE=Release "$@" || return 1
    cmake --build "$DIR" --parallel || return 1
}

# build_target TARGET  (TARGET is <os>-<arch>; output in build/TARGET)
build_target() {
    local T="$1" DIR="build/$1"
    local OS="${T%%-*}" ARCH="${T#*-}"
    # zig spells arm64 "aarch64".
    local ZIG_ARCH="$ARCH"
    [ "$ARCH" = "arm64" ] && ZIG_ARCH="aarch64"
    echo -e "${YELLOW}=== $T -> $DIR ===${NC}"
    case "$OS" in
        mac)
            if [ "$(uname)" != "Darwin" ]; then
                echo -e "${RED}Mac builds use Apple's SDK, so they need a Mac.${NC}"
                return 1
            fi
            configure_and_build "$DIR" -DCMAKE_OSX_ARCHITECTURES="$ARCH"
            ;;
        windows)
            find_zig || return 1
            configure_and_build "$DIR" \
                -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/zig-toolchain.cmake" \
                -DZIG_TARGET="$ZIG_ARCH-windows-gnu"
            ;;
        linux)
            find_zig || return 1
            local SYSROOT="build/sysroot/linux-$ARCH"
            if [ ! -f "$SYSROOT/.complete" ]; then
                scripts/make-linux-sysroot.sh "$ARCH" || return 1
            fi
            configure_and_build "$DIR" \
                -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/zig-toolchain.cmake" \
                -DZIG_TARGET="$ZIG_ARCH-linux-gnu.$LINUX_GLIBC" \
                -DZIG_SYSROOT="$PWD/$SYSROOT"
            ;;
    esac
}

FAILED=()
for T in "${TARGETS[@]}"; do
    build_target "$T" || FAILED+=("$T")
done

echo ""
for T in "${TARGETS[@]}"; do
    OUT="build/$T/raylib-miniscript"
    [ "${T%%-*}" = "windows" ] && OUT="$OUT.exe"
    if [[ " ${FAILED[*]} " == *" $T "* ]]; then
        echo -e "${RED}FAILED${NC}  $T"
    else
        echo -e "${GREEN}ok${NC}      $T: $OUT ($(du -h "$OUT" | cut -f1 | tr -d ' '))"
    fi
done
[ ${#FAILED[@]} -eq 0 ]
