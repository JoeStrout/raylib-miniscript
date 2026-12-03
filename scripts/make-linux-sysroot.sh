#!/bin/bash

# Build the small "sysroot" the Linux cross-compile needs (see notes/BUILDING.md).
#
# Usage: scripts/make-linux-sysroot.sh [ARCH]    ARCH: x86_64 (default) or arm64
#
# Makes build/sysroot/linux-ARCH.
#
# Zig supplies glibc and libc++ for Linux, but not X11 or curl.  This downloads
# their headers (and libX11, to link against) from Debian's package archive and
# unpacks them there.  Nothing is installed on this Mac.  scripts/build-cross.sh
# runs this on its own the first time; run it again to refresh.
#
# curl is linked against a stub, not Debian's libcurl: Debian's library tags its
# symbols with a version (CURL_OPENSSL_4) that other distributions' libcurl.so.4
# lacks.  Linking against an untagged stub of the same name leaves the binary
# happy with any libcurl.so.4.

GREEN='\033[0;32m'
RED='\033[0;31m'
YELLOW='\033[1;33m'
NC='\033[0m'

cd -P "$(dirname "$0")/.."

ARCH="${1:-x86_64}"
case "$ARCH" in
    # Debian's architecture name, and the GNU triple its library folders use.
    x86_64) DEB_ARCH=amd64; TRIPLE=x86_64-linux-gnu ;;
    arm64)  DEB_ARCH=arm64; TRIPLE=aarch64-linux-gnu ;;
    *) echo -e "${RED}Unknown architecture: $ARCH (use x86_64 or arm64)${NC}"; exit 1 ;;
esac
DEST="build/sysroot/linux-$ARCH"
DEBIAN_RELEASE="bookworm"
MIRROR="https://deb.debian.org/debian"
PACKAGES=(
    libx11-dev libx11-6 x11proto-dev
    libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev
    libxext-dev libxrender-dev libxfixes-dev
    libcurl4-openssl-dev
)

ZIG="${ZIG:-$(command -v zig || echo /opt/homebrew/bin/zig)}"
if [ ! -x "$ZIG" ]; then
    echo -e "${RED}Error: zig not found.${NC}  Install it with: brew install zig"
    exit 1
fi

echo -e "${YELLOW}Making Linux sysroot in $DEST (Debian $DEBIAN_RELEASE $DEB_ARCH packages)...${NC}"
rm -rf "$DEST"
mkdir -p "$DEST/debs" "$DEST/stubs"

# The package index says where each package's .deb lives.
INDEX="$DEST/debs/Packages"
curl -fsSL "$MIRROR/dists/$DEBIAN_RELEASE/main/binary-$DEB_ARCH/Packages.gz" | gunzip > "$INDEX" \
    || { echo -e "${RED}Couldn't download the Debian package index.${NC}"; exit 1; }

for PKG in "${PACKAGES[@]}"; do
    FILE=$(awk -v p="$PKG" '
        /^Package: / { name = $2 }
        /^Filename: / && name == p { print $2; exit }' "$INDEX")
    if [ -z "$FILE" ]; then
        echo -e "${RED}Package $PKG not found in the index.${NC}"; exit 1
    fi
    echo "  $PKG"
    DEB="$DEST/debs/$(basename "$FILE")"
    curl -fsSL "$MIRROR/$FILE" -o "$DEB" \
        || { echo -e "${RED}Couldn't download $FILE.${NC}"; exit 1; }
    # A .deb is an ar archive holding data.tar.*; bsdtar reads both layers.
    DATA=$(tar -tf "$DEB" | grep '^data\.tar')
    tar -xOf "$DEB" "$DATA" | tar -x -C "$DEST" -f - ./usr \
        || { echo -e "${RED}Couldn't unpack $DEB.${NC}"; exit 1; }
done
rm -rf "$DEST/debs"
# Debian's own libcurl link (to a library we didn't download) would only
# compete with the stub below.
rm -f "$DEST"/usr/lib/$TRIPLE/libcurl.*

# The curl stub: an empty function for every function curl.h declares, in a
# library named libcurl.so.4 like the real one.
STUB_C="$DEST/stubs/curl_stub.c"
cat "$DEST"/usr/include/*/curl/*.h "$DEST"/usr/include/curl/*.h 2>/dev/null \
    | tr '\n' ' ' | grep -oE 'CURL_EXTERN[^;]*\(' | grep -oE '\bcurl_[A-Za-z0-9_]+ *\($' \
    | tr -d ' (' | sort -u | sed 's/.*/void &(void) {}/' > "$STUB_C"
if [ ! -s "$STUB_C" ]; then
    echo -e "${RED}Found no curl functions to stub.${NC}"; exit 1
fi
"$ZIG" cc -target $TRIPLE -shared -fPIC -Wl,-soname,libcurl.so.4 \
    -o "$DEST/stubs/libcurl.so" "$STUB_C" \
    || { echo -e "${RED}Couldn't build the curl stub.${NC}"; exit 1; }

touch "$DEST/.complete"
echo -e "${GREEN}Linux sysroot ready: $DEST${NC}"
