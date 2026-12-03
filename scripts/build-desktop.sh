#!/bin/bash

# Build script for raylib-miniscript (desktop, for this machine; see notes/BUILDING.md).
# Output goes to build/<os>-<arch>, e.g. build/mac-arm64 or build/linux-x86_64.
# For Windows/Linux executables from a Mac, see scripts/build-cross.sh.
#
# Usage: scripts/build-desktop.sh [clean]

GREEN='\033[0;32m'
RED='\033[0;31m'
YELLOW='\033[1;33m'
NC='\033[0m'

# -P resolves symlinks, so the project path CMake records (in every include
# flag) is the same however the script was reached; a different spelling
# would change the flags and force a full rebuild.
cd -P "$(dirname "$0")/.."

# This machine's build folder: build/<os>-<arch>, named as in build-cross.sh.
case "$(uname -s)" in
    Darwin) OS=mac ;;
    Linux) OS=linux ;;
    MINGW*|MSYS*|CYGWIN*) OS=windows ;;
    *) OS=$(uname -s | tr '[:upper:]' '[:lower:]') ;;
esac
case "$(uname -m)" in
    arm64|aarch64) ARCH=arm64 ;;
    x86_64|amd64) ARCH=x86_64 ;;
    *) ARCH=$(uname -m) ;;
esac
BUILD_DIR="build/$OS-$ARCH"

if [ "$1" == "clean" ]; then
    echo -e "${YELLOW}Cleaning $BUILD_DIR...${NC}"
    rm -rf "$BUILD_DIR"
    echo -e "${GREEN}Build directory cleaned!${NC}"
fi

echo "Building raylib-miniscript (desktop) in $BUILD_DIR..."

# Check for symlinks
if [ ! -e "MiniScript2" ]; then
    echo -e "${RED}Error: MiniScript2 symlink not found!${NC}"
    echo "Create a symlink to the miniscript2 repo:"
    echo "  ln -s /path/to/miniscript2 MiniScript2"
    exit 1
fi

# The generated/ tree is produced by MiniScript2's own transpile step, not here.
if [ ! -f "MiniScript2/generated/App.g.cpp" ]; then
    echo -e "${RED}Error: MiniScript2 generated sources not found!${NC}"
    echo "Transpile the C# reference implementation in the miniscript2 repo first:"
    echo "  (cd MiniScript2 && ./tools/build.sh transpile)"
    exit 1
fi

if [ ! -e "raylib/src" ]; then
    echo -e "${YELLOW}Initializing raylib submodule...${NC}"
    git submodule update --init raylib
    if [ $? -ne 0 ]; then
        echo -e "${RED}Failed to initialize raylib submodule!${NC}"
        exit 1
    fi
fi

# raylib is compiled by CMake into $BUILD_DIR along with everything else (see
# cmake/raylib.cmake), so there is no separate raylib step.

echo -e "${YELLOW}Configuring with CMake...${NC}"
cmake -S . -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release

if [ $? -ne 0 ]; then
    echo -e "${RED}CMake configuration failed!${NC}"
    exit 1
fi

echo -e "${YELLOW}Building...${NC}"
cmake --build "$BUILD_DIR" --config Release

if [ $? -eq 0 ]; then
    echo -e "${GREEN}Build successful!${NC}"
    echo "Run: ./$BUILD_DIR/raylib-miniscript [script.ms]"
    echo "Default script: assets/main.ms"
else
    echo -e "${RED}Build failed!${NC}"
    exit 1
fi
