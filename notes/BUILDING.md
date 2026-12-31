# Building raylib-miniscript

There are two ways to build:

1. **For your own machine**, with that platform's usual compiler.  This is the
   everyday development build.
2. **Cross-compiling with Zig** to make Windows and Linux executables from a
   Mac, alongside the Mac's own build.  This is how the release binaries are
   made.

Both need the same source setup (see the README's "Setup & Build"):

- the raylib submodule (`git submodule update --init`)
- the `MiniScript2` symlink to a miniscript2 checkout, with its C++
  already generated (`./tools/build.sh transpile` in that repo)
- CMake 3.12 or later

## Build folders

All build output goes under `build/` (git ignores the whole folder), with a
folder for each target, named `<os>-<arch>`.  Nothing is shared between them:

| Folder                  | What                                         | Made by                                   |
|-------------------------|----------------------------------------------|-------------------------------------------|
| `build/mac-arm64/`      | Apple Silicon Mac                            | `build-desktop.sh` on a Mac, or `build-cross.sh mac-arm64` |
| `build/mac-x86_64/`     | Intel Mac                                    | `build-cross.sh mac-x86_64`               |
| `build/windows-x86_64/` | Windows (`raylib-miniscript.exe`)            | `build-cross.sh windows-x86_64`           |
| `build/linux-x86_64/`   | Linux on a PC                                | `build-cross.sh linux-x86_64`, or `build-desktop.sh` on that Linux |
| `build/linux-arm64/`    | Linux on ARM (Raspberry Pi, ARM VMs)         | `build-cross.sh linux-arm64`              |
| `build/web/`            | WebAssembly (`.html`, `.js`, `.wasm`)        | `build-web.sh`                            |
| `build/sysroot/linux-<arch>/` | Linux headers and libraries downloaded for cross-compiling (not a build) | `make-linux-sysroot.sh` |

The architecture names are `x86_64` and `arm64`, whatever a tool calls them
(zig says `aarch64`, Debian says `amd64`).  `build-desktop.sh` builds for the
machine it runs on, so its folder depends on the machine.

What we ship today is `mac-arm64`, `windows-x86_64` and `linux-x86_64`
(`build-cross.sh all`).  The other targets build, but are untested.  Possible
later additions:

- **Universal Mac binary**: `-DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"` builds
  both into one executable, in one build.  It would go in `build/mac-universal/`
  and replace the two Mac builds for shipping.
- **`windows-arm64`**: zig target `aarch64-windows-gnu`; should need no other
  changes.

raylib is compiled by CMake (`cmake/raylib.cmake`) into each build folder along
with everything else.  Nothing is built inside the `raylib/` submodule, so
builds for different platforms can't overwrite each other's objects, and
moving the submodule to a new commit rebuilds raylib automatically.  To start a
build over, delete its folder, or pass `clean` to its script (which deletes
only that target's folder).

Each build folder gets a copy of `assets/` on every build, except `build/web/`,
whose `assets` is a symlink to the real folder.

---

## 1. Building for your own machine

### macOS

You need Apple's command-line tools (`xcode-select --install`) and CMake.
Then:

```
scripts/build-desktop.sh          # add "clean" to start from scratch
build/mac-arm64/raylib-miniscript   # runs assets/main.ms
```

This makes an arm64 binary (`build/mac-x86_64` on an Intel Mac) for macOS 13.6 or later.  The minimum version is
`CMAKE_OSX_DEPLOYMENT_TARGET` in `CMakeLists.txt`.  HTTP uses the system
libcurl and graphics use the system OpenGL framework, so there is nothing else
to install.

### Linux

Install a compiler, CMake, and the X11, OpenGL and curl development packages.
On Debian or Ubuntu:

```
sudo apt install build-essential cmake \
    libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev \
    libgl-dev libcurl4-openssl-dev
```

(Fedora: `gcc-c++ cmake libX11-devel libXrandr-devel libXinerama-devel
libXcursor-devel libXi-devel mesa-libGL-devel libcurl-devel`.)  Then run
`scripts/build-desktop.sh`, the same as on a Mac.  The output goes to
`build/linux-x86_64/` (or `build/linux-arm64/`).

### Windows

**Zig is the supported way to build for Windows.**  It is how the release
executable is made and tested:

```
scripts/build-cross.sh windows    # makes build/windows-x86_64/raylib-miniscript.exe
```

We run this on a Mac; see section 2 for setup and details.  The script needs a
Unix-style shell, so on a Windows PC the likely route is
[WSL](https://learn.microsoft.com/windows/wsl/), with Zig and CMake installed
inside it.  We haven't tried that yet.

**MSVC may work, but is not officially supported.**  We don't build or test with
it, so a change may break it without our noticing.  If you want to try:

1. Do the source setup listed at the top of this file.  In place of the
   `MiniScript2` symlink, you can make a directory junction from a Command
   Prompt: `mklink /J MiniScript2 ..\miniscript2`.
2. From a Visual Studio developer prompt in the project folder, configure and
   build in a folder of its own:

   ```
   cmake -S . -B build/windows-msvc -A x64
   cmake --build build/windows-msvc --config Release
   ```

   Visual Studio puts the executable in a `Release` subfolder, but `assets` is
   copied to `build/windows-msvc` itself.  Run it from the project folder, or
   move the two together before you share the build.

3. Expect some warnings about unknown options.  `CMakeLists.txt` and
   `cmake/raylib.cmake` pass a few GCC/Clang flags, which MSVC ignores.
4. An error is most likely to be a POSIX function or constant that MinGW
   provides and MSVC doesn't.  The fix usually belongs in the
   `#if _WIN32 || _WIN64` block near the top of the source file.

Reports and small fixes for MSVC are welcome, as long as the Zig build still
works.

### Web

Install [Emscripten](https://emscripten.org/), or put an `emsdk` checkout (or
a symlink to one) in the project root, and run `scripts/build-web.sh`.  See
"Web build" in the README and "Publishing to the Web" in the wiki.

---

## 2. Cross-compiling for all three platforms

We cross-compile with [Zig](https://ziglang.org/), as miniscript2 does
(see its `notes/adr/0006-zig-build-system.md` in the miniscript2 repo).
`zig cc` and `zig c++` are clang, with the C runtime, C++ standard 
library and system import libraries
for many targets built in.  Because of that, one Mac can build every desktop
executable.  We use only Zig's compiler, not its build system: CMake still
runs the build, through the toolchain file `cmake/zig-toolchain.cmake`.

### Setup

```
brew install zig
```

That's all.  The first Linux build also downloads a few megabytes of headers
from Debian (see below).

### Building

```
scripts/build-cross.sh all              # mac-arm64, windows-x86_64, linux-x86_64
scripts/build-cross.sh windows linux    # any subset
scripts/build-cross.sh linux-arm64      # a target outside "all"
scripts/build-cross.sh clean all        # from scratch
```

Each target builds into `build/<target>/`.  `mac`, `windows` and `linux` are
short for `mac-arm64`, `windows-x86_64` and `linux-x86_64`.

| Target           | Compiler                                       |
|------------------|------------------------------------------------|
| `mac-arm64`      | Apple clang, `-DCMAKE_OSX_ARCHITECTURES=arm64`  |
| `mac-x86_64`     | Apple clang, `-DCMAKE_OSX_ARCHITECTURES=x86_64` |
| `windows-x86_64` | zig, `x86_64-windows-gnu`                      |
| `linux-x86_64`   | zig, `x86_64-linux-gnu.2.31`                   |
| `linux-arm64`    | zig, `aarch64-linux-gnu.2.31`                  |

Release executables are stripped (`-s`).  Without that, the debug info in
zig's libc++ adds tens of megabytes.

Mac builds use Apple's toolchain rather than zig.  They link against the real
macOS SDK, which covers both Mac architectures, so neither needs zig.

### Windows details

- Zig ships MinGW-w64's import libraries, so the exe links `opengl32`,
  `gdi32`, `winmm` and `winhttp` with nothing else installed.
- libc++ is linked in statically.  The exe needs only DLLs that come with
  Windows 10 and later: KERNEL32, USER32, GDI32, SHELL32, WINMM, WINHTTP and the
  Universal C Runtime (`api-ms-win-crt-*`).  OpenGL is loaded at run time.
- HTTP uses WinHTTP, with TLS from Windows itself (SChannel); no curl.
- It is a console-subsystem program, so launching it from Explorer also opens
  a console window.  Linking with `-mwindows` would prevent that, but `print`
  output would then go nowhere.

### Linux details

Linux builds need a few things zig doesn't provide:

- **X11 headers, and libX11 to link against.**  GLFW and raylib call Xlib
  directly.  GLFW loads the other X11 extension libraries, and libGL, itself
  at run time, so only their headers are needed.
- **curl's headers, and a library to link against.**

`scripts/make-linux-sysroot.sh` gets these from Debian (bookworm) packages and
unpacks them into `build/sysroot/linux-<arch>/` (`make-linux-sysroot.sh x86_64`
or `arm64`).  No package manager is involved, and nothing is installed on the
Mac.  `build-cross.sh` runs it on its own the first time.  To refresh it, run it
again.  The toolchain file
adds the sysroot with `-idirafter` and `-L`, not as a real `--sysroot`.  That
way zig's own glibc headers and libraries are still used, and the sysroot only
adds to them.

**curl is linked against a stub library.**  Debian's libcurl tags each symbol
with a version (`CURL_OPENSSL_4`).  A binary linked against it would refuse to
start on distributions whose libcurl.so.4 lacks that tag, such as Fedora, or
Debian's own GnuTLS build.  So the sysroot script makes `stubs/libcurl.so`: one
empty function for each function `curl.h` declares, with the soname
`libcurl.so.4`.  The binary then asks only for untagged symbols, which any
libcurl.so.4 provides.  The stub exists only at link time; the real libcurl is
used when the program runs.

**glibc 2.31** is the oldest version the binary works with.  That covers Debian
11, Ubuntu 20.04, the Steam Linux Runtime, and anything newer.  Change
`LINUX_GLIBC` in `build-cross.sh` to move it.  On Linux, raylib is compiled with
`_DEFAULT_SOURCE` instead of `_GNU_SOURCE`.  This keeps glibc 2.38+'s
`__isoc23_*` symbol redirects out, as raylib's own Makefile does.

At run time, the Linux binary needs `libc.so.6`, `libX11.so.6`,
`libcurl.so.4`, and an OpenGL 3.3 driver (`libGL.so.1` / `libGLX`).  Desktop
distributions have all of these; a minimal or server install may lack
libcurl or X11.  GLFW is built with its X11 backend, which also runs on
Wayland desktops through XWayland.

### Using the toolchain file by hand

```
cmake -S . -B build/windows-x86_64 -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE=cmake/zig-toolchain.cmake -DZIG_TARGET=x86_64-windows-gnu
cmake --build build/windows-x86_64 --parallel
```

For Linux, also pass `-DZIG_SYSROOT=$PWD/build/sysroot/linux-x86_64`.

### Troubleshooting

- **`failed to create output directory ".../.cache/zig/..."`**: zig can't
  write its cache (in a sandbox, for example).  Set `ZIG_GLOBAL_CACHE_DIR` to a
  writable folder.
- **`expansion of date or time macro is not reproducible`**: zig treats
  `__DATE__`/`__TIME__` as an error by default.  The toolchain file turns that
  off with `-Wno-date-time`.  If you see it, the build isn't using the
  toolchain file.
- **Linux link errors about X11 or curl**: the sysroot is incomplete.  Run
  `scripts/make-linux-sysroot.sh <arch>` again.

---

## 3. Packaging a release

```
scripts/build-cross.sh clean all
scripts/build-web.sh clean
scripts/package-release.sh all
```

The last script packs what the first two built into `build/dist/`:

| Archive                          | Contents                    |
|----------------------------------|-----------------------------|
| `raylib-miniscript-mac.zip`      | `mac-arm64` build, signed and notarized |
| `raylib-miniscript-win.zip`      | `windows-x86_64` build      |
| `raylib-miniscript-linux.tar.gz` | `linux-x86_64` build        |
| `raylib-miniscript-web.zip`      | web build, with loose assets |

Each also holds a README, the licenses, and the files git tracks in `assets/`.
The script stops if a build is older than the source, and warns about uncommitted
changes.  It doesn't publish anything; if all is well, it prints the
`gh release create` command to use.

For a preview release, use `scripts/package-release.sh --preview 1 all` (then 2,
and so on).  The READMEs say "preview 1", and the release command uses the tag
`v1.0-preview-1` and marks it as a pre-release.  The binaries still report the
plain version number.

Signing uses the credentials in miniscript2's `tools/signing.secret` (its
`tools/build.sh` explains the format), or in the file named by the `SIGNING_FILE`
environment variable.  Without them you still get a Mac archive, but macOS will
block it when downloaded.

The version number is in two places: `hostVersion` in `src/main.cpp`, which is
what scripts see and what names the release, and `project()` in `CMakeLists.txt`.
