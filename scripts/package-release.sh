#!/bin/bash

# Package finished builds into the archives people download from the Releases page.
#
# Usage: scripts/package-release.sh [--preview N] all | mac|windows|linux|web ...
#
#   mac      build/mac-arm64       -> build/dist/raylib-miniscript-mac.zip
#   windows  build/windows-x86_64  -> build/dist/raylib-miniscript-win.zip
#   linux    build/linux-x86_64    -> build/dist/raylib-miniscript-linux.tar.gz
#   web      build/web             -> build/dist/raylib-miniscript-web.zip
#
# This builds nothing and publishes nothing.  Build first:
#   scripts/build-cross.sh clean all
#   scripts/build-web.sh clean
#
# --preview N labels this preview N of the coming version: in the README, and in
# the tag (v1.0-preview-N) and pre-release mark of the release command printed at
# the end.  The binaries themselves still report the plain version number.
#
# Each archive unpacks to one folder with the engine, a README, the licenses, the
# assets folder, and (except on web) the profile viewer.  Assets are taken from the files git tracks, not from the
# build folders, whose copies can hold files since deleted.
#
# The Mac executable is signed and notarized with the credentials in miniscript2's
# tools/signing.secret (see "Mac code signing" in its tools/build.sh for the
# format).  Set SIGNING_FILE to use another file.  Without one, the archive is
# still made, but macOS will block the download.

set -o pipefail

GREEN='\033[0;32m'
RED='\033[0;31m'
YELLOW='\033[1;33m'
NC='\033[0m'

cd -P "$(dirname "$0")/.."

NAME="raylib-miniscript"
DIST="build/dist"
STAGE="$DIST/stage"
SIGNING_FILE="${SIGNING_FILE:-MiniScript2/tools/signing.secret}"
SIGN_IDENTIFIER="org.miniscript.raylib-miniscript"

fail() { echo -e "${RED}Error: $1${NC}"; exit 1; }
warn() { echo -e "${YELLOW}Warning: $1${NC}"; WARNINGS=$((WARNINGS + 1)); }
WARNINGS=0

TARGETS=()
PREVIEW=""
while [ $# -gt 0 ]; do
    case "$1" in
        --preview)
            shift
            PREVIEW="${1:-}"
            if ! [[ "$PREVIEW" =~ ^[1-9][0-9]*$ ]]; then
                echo "--preview needs a number, such as: --preview 1"
                TARGETS=(); break
            fi ;;
        all) TARGETS+=(mac windows linux web) ;;
        mac|windows|linux|web) TARGETS+=("$1") ;;
        *) echo "Unknown argument: $1"; TARGETS=(); break ;;
    esac
    shift
done
if [ ${#TARGETS[@]} -eq 0 ]; then
    echo "Usage: scripts/package-release.sh [--preview N] all | mac|windows|linux|web ..."
    exit 1
fi

# The versions the binaries report.
VERSION=$(sed -n 's/.*MiniScript::hostVersion = "\([^"]*\)".*/\1/p' src/main.cpp)
MS_VERSION=$(sed -n 's/.*String CoreIntrinsics::MiniScriptVersion = "\([^"]*\)".*/\1/p' MiniScript2/generated/CoreIntrinsics.g.cpp)
RAYLIB_VERSION=$(sed -n 's/^#define RAYLIB_VERSION  *"\([^"]*\)".*/\1/p' raylib/src/raylib.h)
[ -n "$VERSION" ] || fail "can't find hostVersion in src/main.cpp"
[ -n "$MS_VERSION" ] || fail "can't find MiniScriptVersion in MiniScript2/generated/CoreIntrinsics.g.cpp"
[ -n "$RAYLIB_VERSION" ] || fail "can't find RAYLIB_VERSION in raylib/src/raylib.h"

# What to call this release: "1.0", or "1.0 preview 1".
LABEL_VERSION="$VERSION"
TAG="v$VERSION"
RELEASE_KIND="--latest"
if [ -n "$PREVIEW" ]; then
    LABEL_VERSION="$VERSION preview $PREVIEW"
    TAG="v$VERSION-preview-$PREVIEW"
    RELEASE_KIND="--prerelease"
fi
echo "$NAME $LABEL_VERSION (MiniScript $MS_VERSION, raylib $RAYLIB_VERSION)"

#-------------------------------------------------------------------------------
# Checks
#-------------------------------------------------------------------------------

[ -z "$(git status --porcelain)" ] || warn "there are uncommitted changes, so these archives won't match any commit."
[ -z "$(git -C MiniScript2 status --porcelain -- cs cpp generated)" ] || warn "MiniScript2 has uncommitted source changes."

# Stop if a build is missing, or older than any source file that goes into it.
check_build() {
    local BIN="$1" HOW="$2" NEWER
    [ -f "$BIN" ] || fail "$BIN not found.  Build it with: $HOW"
    NEWER=$(find src web raylib/src MiniScript2/cpp/core/ MiniScript2/generated/ \
        -type f \( -name '*.c' -o -name '*.cpp' -o -name '*.h' -o -name '*.html' -o -name '*.js' \) \
        -newer "$BIN" -print | head -1)
    [ -z "$NEWER" ] || fail "$BIN is older than $NEWER.  Rebuild it with: $HOW"
}

#-------------------------------------------------------------------------------
# Mac signing and notarization (after miniscript2's tools/build.sh)
#-------------------------------------------------------------------------------

# Read the signing file.  It is parsed rather than sourced: data, never code.
load_signing_config() {
    SIGN_ID="" APPLE_ID="" APP_PASSWORD="" TEAM_ID=""
    [ -f "$SIGNING_FILE" ] || return 0
    local key val
    while IFS='=' read -r key val || [ -n "$key" ]; do
        key="${key//[[:space:]]/}"
        val="${val%$'\r'}"
        val="${val#"${val%%[![:space:]]*}"}"   # trim leading space
        val="${val%"${val##*[![:space:]]}"}"   # trim trailing space
        val="${val#\"}"; val="${val%\"}"
        case "$key" in
            SIGN_ID)      SIGN_ID="$val" ;;
            APPLE_ID)     APPLE_ID="$val" ;;
            APP_PASSWORD) APP_PASSWORD="$val" ;;
        esac
    done < "$SIGNING_FILE"
    TEAM_ID=$(echo "$SIGN_ID" | sed -n 's/.*(\([A-Z0-9]*\))$/\1/p')
}

mac_sign() {
    load_signing_config
    if [ -z "$SIGN_ID" ]; then
        warn "no SIGN_ID in $SIGNING_FILE, so the Mac build is not signed; macOS will block the download."
        return
    fi
    echo "  Signing as $SIGN_ID..."
    # Notarization requires the hardened runtime and a secure timestamp.
    codesign --force --timestamp --options runtime --identifier "$SIGN_IDENTIFIER" \
        --sign "$SIGN_ID" "$1" || fail "signing failed"
    codesign --verify --strict "$1" || fail "the signature did not verify"
}

# A bare executable can't have its notarization ticket stapled to it, so macOS
# looks the ticket up online the first time it runs.
mac_notarize() {
    [ -n "$SIGN_ID" ] || return
    if [ -z "$APPLE_ID" ] || [ -z "$APP_PASSWORD" ] || [ -z "$TEAM_ID" ]; then
        warn "$SIGNING_FILE lacks APPLE_ID, APP_PASSWORD or a team ID, so the Mac build is signed but not notarized."
        return
    fi
    echo "  Notarizing (usually a few minutes)..."
    local OUT
    OUT=$(xcrun notarytool submit "$1" --apple-id "$APPLE_ID" --team-id "$TEAM_ID" \
        --password "$APP_PASSWORD" --wait 2>&1)
    echo "$OUT" | sed 's/^/    /'
    # Go by the verdict; notarytool's exit status hasn't always reflected it.
    echo "$OUT" | grep -q "status: Accepted" || fail "notarization failed; don't release $1"
}

#-------------------------------------------------------------------------------
# Package contents
#-------------------------------------------------------------------------------

write_readme() {
    local T="$1" LABEL RUN REQUIRES
    case "$T" in
        mac)
            LABEL="macOS"; RUN="./$NAME"
            REQUIRES="A Mac with Apple silicon, running macOS 13.6 or later." ;;
        windows)
            LABEL="Windows"; RUN=".\\$NAME"
            REQUIRES="64-bit Windows 10 or later, with OpenGL 3.3." ;;
        linux)
            LABEL="Linux"; RUN="./$NAME"
            REQUIRES="64-bit x86 Linux with glibc 2.31 or later (such as Debian 11 or
Ubuntu 20.04), X11 or XWayland, libcurl, and OpenGL 3.3." ;;
        web)
            LABEL="Web"
            REQUIRES="A current web browser, with WebGL 2." ;;
    esac
    cat <<EOF
$NAME $LABEL_VERSION for $LABEL
(with MiniScript $MS_VERSION and raylib $RAYLIB_VERSION)

Create video games in MiniScript, powered by raylib graphics.


Requirements
------------

$REQUIRES


EOF
    if [ "$T" = "web" ]; then
        cat <<EOF
Try the demos
-------------

Browsers won't load the game from a file on disk; it has to come from a web
server.  If you have Python, open a terminal in this folder and run:

    python3 -m http.server 8000

Then open http://localhost:8000 in your browser.


Make your own game
------------------

Replace the contents of the assets folder with your own files.  The game starts
with assets/main.ms.  Keep assets/lib if you want to \`import\` the handy modules
in it.  To publish your game, upload this whole folder to a web server.

Here each file is downloaded when the game first uses it.  Most published games
should bundle their files into a single package instead; see "Publishing to the
Web" in the documentation.
EOF
    else
        cat <<EOF
Try the demos
-------------

Open a terminal in this folder, and run:

    $RUN


Make your own game
------------------

The program runs assets/main.ms, so replace the contents of the assets folder
with your own files, starting with main.ms.  Keep assets/lib if you want to
\`import\` the handy modules in it.  Or give the program any script to run:

    $RUN path/to/game.ms

To share your game, share this folder: the program, plus your assets.


Find out what's slow
--------------------

    $RUN --profile myprofile path/to/game.ms
    $RUN tools/profview.ms myprofile.speedscope.json

The first command plays the game and saves a profile; the second displays it.
EOF
    fi
    cat <<EOF


More information
----------------

Documentation:     https://github.com/JoeStrout/raylib-miniscript/wiki
Source code:       https://github.com/JoeStrout/raylib-miniscript
About MiniScript:  https://miniscript.org

raylib-miniscript is free, under the MIT license; see LICENSE.txt.  The licenses
of the software it includes are in the licenses folder.
EOF
}

# fill_folder TARGET FOLDER: add everything but the engine itself.
fill_folder() {
    local T="$1" DIR="$2" f
    git ls-files -z assets | while IFS= read -r -d '' f; do
        case "/$f" in */.*) continue ;; esac
        mkdir -p "$DIR/$(dirname "$f")" && cp "$f" "$DIR/$f" || exit 1
    done || fail "couldn't copy the assets"
    [ -f "$DIR/assets/main.ms" ] || fail "assets/main.ms is missing"

    mkdir -p "$DIR/licenses"
    cp LICENSE "$DIR/LICENSE.txt" &&
    cp MiniScript2/LICENSE "$DIR/licenses/MiniScript.txt" &&
    cp raylib/LICENSE "$DIR/licenses/raylib.txt" &&
    cp src/external/miniz/LICENSE "$DIR/licenses/miniz.txt" || fail "couldn't copy the licenses"
    if [ "$T" != "web" ]; then
        cp raylib/src/external/glfw/LICENSE.md "$DIR/licenses/GLFW.txt" || fail "couldn't copy the licenses"
        # The profile viewer (profiling is desktop only).
        mkdir "$DIR/tools" && cp tools/profview.ms "$DIR/tools/" || fail "couldn't copy the profile viewer"
    fi

    write_readme "$T" > "$DIR/README.txt"
    if [ "$T" = "windows" ]; then
        # CRLF, for the sake of older versions of Notepad.
        sed -i.bak 's/$/'$'\r''/' "$DIR/README.txt" && rm "$DIR/README.txt.bak"
    fi
}

package() {
    local T="$1" DIR="$STAGE/$NAME" OUT
    echo ""
    echo -e "${YELLOW}=== $T ===${NC}"
    rm -rf "$STAGE"
    mkdir -p "$DIR"
    case "$T" in
        mac)
            OUT="$NAME-mac.zip"
            check_build "build/mac-arm64/$NAME" "scripts/build-cross.sh clean mac"
            cp "build/mac-arm64/$NAME" "$DIR/" && mac_sign "$DIR/$NAME"
            ;;
        windows)
            OUT="$NAME-win.zip"
            check_build "build/windows-x86_64/$NAME.exe" "scripts/build-cross.sh clean windows"
            cp "build/windows-x86_64/$NAME.exe" "$DIR/"
            ;;
        linux)
            OUT="$NAME-linux.tar.gz"
            check_build "build/linux-x86_64/$NAME" "scripts/build-cross.sh clean linux"
            cp "build/linux-x86_64/$NAME" "$DIR/"
            ;;
        web)
            OUT="$NAME-web.zip"
            check_build "build/web/$NAME.wasm" "scripts/build-web.sh clean"
            cp "build/web/index.html" "build/web/$NAME.html" "build/web/$NAME.js" "build/web/$NAME.wasm" "$DIR/" ||
                fail "the web build is incomplete"
            # Ship loose assets, so drop package-web.sh's loader if it was added.
            sed -i.bak 's#<script src="game.data.js"></script>##' "$DIR/$NAME.html" && rm "$DIR/$NAME.html.bak"
            ;;
    esac
    fill_folder "$T" "$DIR"

    # Leave out Mac extended attributes and, for tar, the name of whoever made it.
    rm -f "$DIST/$OUT"
    if [ "$T" = "linux" ]; then
        (cd "$STAGE" && COPYFILE_DISABLE=1 tar --uid 0 --gid 0 --uname root --gname root -czf "../$OUT" "$NAME") || fail "tar failed"
    else
        (cd "$STAGE" && zip -qrX "../$OUT" "$NAME") || fail "zip failed"
    fi
    [ "$T" = "mac" ] && mac_notarize "$DIST/$OUT"
    rm -rf "$STAGE"
    ARCHIVES+=("$DIST/$OUT")
    echo -e "${GREEN}Made $DIST/$OUT${NC} ($(du -h "$DIST/$OUT" | cut -f1 | tr -d ' '))"
}

ARCHIVES=()
for T in "${TARGETS[@]}"; do
    package "$T"
done

echo ""
if [ "$WARNINGS" -gt 0 ]; then
    echo -e "${YELLOW}Finished with $WARNINGS warning(s); see above before releasing these.${NC}"
else
    echo -e "${GREEN}All done.${NC}  Test the archives, push this commit, and then release them with:"
    echo ""
    echo "  gh release create $TAG ${ARCHIVES[*]} \\"
    echo "    --target $(git rev-parse HEAD) $RELEASE_KIND \\"
    echo "    --title \"$NAME $LABEL_VERSION\" --notes-file NOTES.md"
fi
