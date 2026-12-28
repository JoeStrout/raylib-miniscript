# Sandboxing the File System

A plan for a virtual, sandboxed file system in **raylib-miniscript**, which
Mini Micro 2 needs and Soda can ignore.  (Eventually Summoner will use sandboxing
as well, with slightly different semantics we will address later.)

## The guarantee

In Mini Micro, code runs in a sandbox. Paths are virtual, always `/`-separated
(on every platform), and name one of:

| Mount   | Contents                          | Access    |
|---------|-----------------------------------|-----------|
| `/sys`  | the system disk, shipped with the app | read-only |
| `/usr`  | a user disk, mounted by the user  | read-write |
| `/usr2` | a second user disk                | read-write |

No runaway or malicious program can read or write anything else. Crucially,
**a program cannot choose what gets mounted** — only the user can, through a
GUI. Mini Micro 2 must keep this, and Mini Micro is usable with `/usr` and
`/usr2` unmounted, so there is no "default writable directory" to arrange.

Any of these disks may be either a part of the host file system (i.e. a specific host folder), or may be a Zip file (often with a ".minidisk" extension) acting as a complete disk.

## Why this has to be in the host

Shadowing the file intrinsics from MiniScript does not work: `intrinsics.file`
hands back the originals. Nor is there an in-language privilege boundary to
build on — Mini Micro's shell and the user's program share one interpreter, so
anything the shell can call, a runaway program can call.

The boundary has to be C++, and it has to be *below* the intrinsic bindings, so
that reaching the original function gains nothing.

## Architecture

### One chokepoint

A new `fs` layer owning the mount table and one resolution function. Every
path-taking intrinsic goes through it; nothing else in the host touches a
script-supplied path. The rest of this document is mostly about making sure
nothing bypasses it.

### A one-way latch

`fs.enterSandbox` sets a static flag that nothing can clear — there is
deliberately no intrinsic to leave sandbox mode. Before the flip, during boot,
the host is unrestricted and establishes its mounts; after it, every path
argument from script is virtual.

Off by default, so stock raylib-miniscript and Soda are unaffected.

### Mounts are backends, not path prefixes

A mount cannot be "a real directory to prepend," because several mounts are not
directories at all:

- a real directory (desktop `/sys`, `/hw`, and a folder mounted as `/usr`)
- a `.minidisk` file, which is a zip — mountable as `/usr` or `/usr2` on
  **desktop as well as web**, and **writable** on desktop
- IndexedDB-backed storage (web `/usr2`; persistent writable storage is a new
  Mini Micro 2 feature)

So a mount implements a small interface — read bytes, write bytes, list a
directory, stat, make directory, delete, rename, close — plus a **read-only
flag**.

That interface already exists and is proven: Mini Micro 1's `Disk` abstract
class, in `Assets/Scripts/Disk/Disk.cs`. Its subclasses are exactly the backends
we need — `RealFileDisk`, `ZipDisk` (writable, from a file), `ReadOnlyZipDisk`
(from a byte array), `WebURLZipDisk`. Mirror it rather than inventing one; the
method set has already survived contact with real Mini Micro use.

Writable zip mounts are a requirement, and `ZipDisk.cs` shows the approach:
**save on every mutation, immediately.** Each of `WriteText`, `WriteBinary`,
`MakeDir`, `Delete`, and `Rename` writes the archive out and then reopens it.
DotNetZip's `Save()` over the file it was read from goes through a temporary
file and replaces the original, so an interrupted save cannot destroy the disk;
whatever zip library we pick must do the same, or we do it ourselves.

There is no dirty-buffering or periodic-flush scheme, and we should not invent
one: saving per operation means no data-loss window, and Mini Micro has run this
way for years. The cost is rewriting the archive on each write, which is fine
for the small disks people actually use — revisit only if large `.minidisk`
files turn out to be common.

One interop detail from `ZipDisk.CreateImpliedFolders`: many zip utilities omit
entries for directories. Mini Micro synthesizes the missing ones when opening an
archive, and our backend needs to do the same or directory listings will be
wrong for any disk built by another tool.

Getting this right at the start matters more than anything else here. If
resolution returns a real path, zip and IndexedDB mounts can never work, and
finding that out after every call site is written means rewriting all of them.

### The real-path fast path

Raylib's loaders (`LoadTexture`, `LoadSound`, `LoadFont`, ...) want a real file
on disk. So a backend may *optionally* offer "here is a real path for this
file." The real-directory backend does; zip and IndexedDB decline, and those
loaders get their bytes from the backend instead. As built, that is mostly not
through raylib's `*FromMemory` variants but through raylib's own
`LoadFileData`/`LoadFileText` callbacks — see "Step B notes".

Desktop real-directory mounts thus stay as cheap as string translation, without
the interface assuming that case.

### Path resolution rules

Each of these has bitten somebody's sandbox before:

1. Reject `\` as a separator. The separator is `/`, always, on every platform.
2. Fold `.` and `..` **lexically, on the virtual path, before** touching the
   real file system. A `..` must never reach the host.
3. After mapping to a real path, `realpath()` it and confirm it is still under
   the `realpath()`'d mount root. Without this, a symlink inside `/usr` walks
   straight out. Canonicalize each mount root once, at mount time — which also
   handles the development `sys` symlink into the minimicro-sysdisk checkout.
4. Enforce the read-only flag on *every* mutating operation, not just opening
   for write: `delete`, `move`, `makedir`, `saveRaw`, and copy destinations.
5. Never let a real path back into script. `file.curdir`, `file.info().path`,
   and every error message must speak virtual paths, or the host layout leaks —
   including the user's home directory name.
6. A sandbox violation is indistinguishable from any other invalid path. There
   is no distinct "permission denied": `/etc/passwd` and `/nope` both simply do
   not exist, `file.exists` is false for both, and opening either fails the same
   way. A distinguishable error would let a program map the host file system by
   probing.

The current working directory is virtual too, owned by the `file` module.

## Mount points

`/sys` and `/hw` are mounted at boot, before the latch. `/usr` and `/usr2` are
whatever the user last had mounted (remembered in a prefs file), or nothing.

### `/hw` — the hardware disk

Mini Micro's own resources — the screen font, the bezel, the sticker, the boot
chime — are loaded through the same raylib loaders as everything else, but they
are not part of the virtual file system the user sees. Rather than carve out an
exception for them, mount them: a **hidden, read-only** mount at `/hw`, sourced
from the app payload.

Hidden means a `listed` flag on the mount, false here, so `file.children("/")`
returns exactly `/sys`, `/usr`, `/usr2` and Mini Micro 1 code that enumerates
the root sees what it expects. In every other respect `/hw` is an ordinary
read-only mount: script can read it, list it, and load from it. It is
undocumented, not secret; nothing breaks if a user finds it.

Each disk is a **named subdirectory** of the boot script's directory — `hw/`,
`sys/` — and never that directory itself. Mounting the script's own directory
would publish the boot script and the whole library tree on a disk any program
can read; a host application should choose what it exposes, one folder at a
time. Whatever sits directly beside those subdirectories is unreachable, and
cannot be reached by climbing out of one either, since `..` is folded before any
mount is consulted.

Keeping it separate from `/sys` is deliberate. `/sys` comes from the
minimicro-sysdisk repo, on its own release cycle; `/hw` versions with the
executable. Merging them means either putting host assets in minimicro-sysdisk
or building a union mount, which brings name-collision rules nobody wants.

Note that boot-time preloading would *mostly* work instead — resources loaded
before the latch become GPU handles, which survive it. It is not enough, and
should not be the mechanism: it holds only until something loads a hardware
resource lazily. `ScreenFontLarge.png` sits in the payload already, waiting to
break after lockdown in a path nobody tests.

### Mounting stays the user's

A `mount(name, realPath)` intrinsic would give the whole thing away — malicious
code just mounts `/`. The rule that preserves the guarantee is that **script may
request a mount but never names the target**.

- **Drag and drop**: a drop *is* the user naming a target, exactly as a picker
  is. Script mounts a dropped file by index and sees only its base name.
- **An app-data mount**: script names a subfolder of a root the *host* chose
  (this application's own data directory), never the root and never a path. The
  worst a runaway program can do with it is store data in a folder of the
  application's own.

Mount targets are restricted to `/usr` and `/usr2` throughout. `/sys` and `/hw`
are the host's, established at boot from the app payload, and nothing
script-reachable may replace or unmount them.

**Once sandboxed, a program has no say at all.**  `file.enterSandbox` removes
`mountAppData`, `unmount`, `mountDropped` and `clearDroppedFiles` from the
`file` module, for every VM.  Swapping or ejecting the user's disk cannot
escape the sandbox, but what is in the drive is the user's business, and a
program that could mount a drop into the slot of its choosing, or clear the
queue before the host's UI saw it (programs run earlier in the frame), would
be making the user's choice for them.  `droppedFiles` and `dropPosition` stay,
since they only report.  Boot code before the latch keeps all of them, and so
does an application that never latches (Soda).  The trusted interpreter gets
its own `env.unmount`, `env.mountDropped` and `env.clearDroppedFiles`, plus
`env.mountSource(mountName)`: the canonical host path a user disk came from
("" for none, or for a disk mounted from bytes).  A file browser needs that to
know when it is about to overwrite a disk file that is mounted -- a zip disk
works from its own copy of the archive, so the mount would otherwise go on
showing (and saving) the old contents.  And `env.diskActivity(mountName)`:
"write" or "read" if the disk has done that since last asked (asking clears
it), for disk activity lights.  Every backend notes each operation as it is
attempted, whoever attempts it.  And `env.droppedPath(index)`: the host path
of a dropped file, so a file dialog that is open can go to a drop.  And
`env.drives`: the drives a file browser should offer, as `{path, name}` maps,
the system disk first, asked fresh each call since drives come and go.  On
Windows every drive letter (`"C:/"`); on macOS `/` (named for its volume) and
the rest of `/Volumes`; on Linux `/` ("File System") and whatever is mounted
under `/media`, `/run/media` or `/mnt`, where automounters put removable
drives.  It lists what is mounted; mounting a newly inserted drive is the
system's job (udisks on a desktop), not the browser's.

## A trusted interpreter

An application that wants its own file browser for mounting a sandbox disk --
Mini Micro 2's disk slots, or a Soda-based tool with Open and Save dialogs --
needs some MiniScript that can see the host file system while the rest stays
sandboxed.  This section is how to have that without handing it to everyone.

### Why not "the host application's VM is exempt"

The obvious design is a per-interpreter sandbox: the application's own VM is
unrestricted and the user code it runs in a child `Interp` is not.  It does not
work, for two reasons.

**The application's VM runs code the child can replace.**  The child is seeded
with the application's library objects, so they are the same heap objects in
both VMs.  Mini Micro 2's frame loop calls `Display.RenderAll`, `mouse.update`
and `Sound.UpdateAll` every frame; a program that assigns
`Display.RenderAll = function ... end function` has its function run on the
application's VM, where its free variables resolve in the application's globals
(`HOSTING_MS.md`, "Free-variable lookup").  Any privilege that VM holds, the
child holds too.  This is a confused deputy, and the only way out is a
privileged VM that never calls a function the child could have reached.

**Host module maps are shared by every VM.**  `file`, `raylib`, `http` and the
rest are one process-wide map each.  A child that does `file.children = @evil`
replaces it for every VM in the process, privileged or not.  (The `string`,
`list` and `map` type maps are already copied per program, so they are not part
of this.)

### The rule

Privilege lives only in a VM that shares no mutable object with any other VM,
and whose code nothing can supply after the latch.  Everything below follows
from that.

### What the host provides

All four are inert unless a script asks for them, so stock raylib-miniscript
and Soda behave as before.

1. **Host module maps freeze at the latch.**  `file.enterSandbox` freezes
   `file`, `raylib` (with its constants and struct classes), `http`,
   `physicsCore`, `plugins`, every plugin module, and the `FileHandle` and
   `Interp` classes.  A module first built after the latch is frozen as it is
   built.  Freezing waits for the latch rather than happening at registration
   because an application's library extends these maps during boot -- Soda's
   adds `file.loadImage` and friends.

   Left unfrozen, deliberately: `Matrix` and `RawData`, which `/sys/lib` extends
   after the latch (`matrixUtil.ms`), the raylib struct classes, and `env`,
   which is data.  That is safe for the classes because every program has its
   own copy (`src/HostMap.h`): a program that changes its `RawData` changes
   only its own, and a `RawData` the trusted interpreter makes looks its
   methods up in the trusted interpreter's copy.  So trusted code may call
   methods on objects it made itself -- never on one another VM handed it, and
   never a function found in `env`.

   Freezing a map does not freeze the closures in it.  A script function stored
   in `file` before the latch still reads its `outer` scope, which may be a
   module map the child can reach.  Trusted code should call intrinsics only,
   not script functions that happen to live in a host module.

2. **`Interp.createTrusted(source)`**, before the latch only, at most once per
   process.  It starts with empty globals and can never be seeded.  After the
   latch its handle has no `load`, `replLine`, `setGlobal`, `getGlobal` or
   `globalMap`; what remains is `post(string)` to send it a message,
   `takeMessages` for its replies (strings only, so no reference crosses), and
   status.  Inside, the trusted VM reads its own messages with
   `env.takeMessages` and replies with `env.post`.

   The sandbox does not apply to it.  The latch becomes "latched, and not
   currently running trusted code": the host sets a flag for the duration of
   the trusted interpreter's slice.  That is safe only because the trusted VM
   cannot call into another VM -- it shares nothing.  An `Interp` it creates
   after the latch is sandboxed like any other.

   It also gets one call nobody else has: `file.mountHost(hostPath, name)`,
   restricted to `IsUserMountName` like every other script-reachable mount, and
   remembered in preferences like a drop.  Mounting through it is the user's act
   because only the user drives the trusted VM's UI.

3. **It draws last.**  If a trusted interpreter exists, the `EndDrawing` binding
   gives it its slice just before the real `EndDrawing`.  Its drawing is then on
   top of everything, whoever calls `EndDrawing`.  Without this, a program could
   ask for the real browser, cover it with a disguise, and lead the user into
   mounting the wrong folder.  Stepping it from the application's frame loop is
   not enough: code that runs earlier in the frame can call `EndDrawing` and
   `BeginDrawing` itself.

4. **It can take the input.**  While the trusted VM has `env.modal` set, the
   keyboard and mouse intrinsics report nothing to other VMs.  `GetKeyPressed`
   and `GetCharPressed` drain a queue, so otherwise a running program could
   swallow the dialog's keystrokes.  That would be a broken dialog, not an
   escape, but it is cheap to prevent.

Messages from other VMs may *ask* for the browser; that is "script may request
a mount" again.  (Mini Micro 2 does not offer even that: its handle on the
trusted interpreter is out of every program's reach.)  The trusted VM never sends a host path out -- only base names
-- though it may show host paths to the user.

### What stays in the application

Everything that knows what a disk is.  For Mini Micro 2 that is
`assets/mm/DiskBrowser.ms`, the trusted code: it draws the disk slots on the
bezel, hit-tests clicks on them, routes drops by `file.dropPosition`, browses,
decides what is mountable, mounts with `file.mountHost`, and replies with
`"mounted usr <basename>"`, `"modal on"` and `"modal off"`.  It draws with raw
`raylib` calls and resources it loads from `/hw` itself, never through the
library objects the user program shares.  The shell stops stepping the user
program while the browser is modal (Mini Micro 1 blocked on its dialog), plays
the insert sound on `mounted`, and fixes `env.curdir` if the program's disk was
replaced.

### Image disks

Mini Micro 1 also mounts a `.png` with a minidisk hidden in its pixels
(`ExtractMinidiskData` in `DiskManager.cs`): one byte per pixel, row-major from
the top-left, from the low two bits of A, R, G and B (A most significant); the
bytes start with `MiniDisk` and a 4-byte big-endian length, then the zip.  It
mounts read-only.

That decoding is Mini Micro's, and it can live in the trusted VM, in
MiniScript -- the trusted VM can read the file.  What the host needs is generic:
a read-only zip backend over bytes in memory (Mini Micro 1's `ReadOnlyZipDisk`;
the web build needs the same thing for step 7), mountable by the trusted VM.
If decoding a large image a pixel at a time in MiniScript proves too slow, the
decoder becomes a Mini Micro plugin; nothing else changes.

## Entry points

### Route through the resolver

- The `file` module: 32 intrinsics including the `FileHandle` methods.
- Raylib loaders taking a file name: `LoadTexture`, `LoadImage`, `LoadSound`,
  `LoadMusicStream`, `LoadFont`, `LoadFontEx`, `LoadShader`, `LoadFileText`,
  `LoadFileData`, `SaveFileText`, `SaveFileData`, `ExportImage`,
  `ExportImageAsCode`, `TakeScreenshot`.

`LoadFileText`/`LoadFileData` and `SaveFileText`/`SaveFileData` deserve
emphasis: today they are unrestricted read and write primitives over raw host
paths. Resolution happens in the binding layer, so raylib itself never sees a
virtual path.

### Reject when sandboxed

- `ChangeDirectory`, `GetWorkingDirectory` — the virtual cwd belongs to the
  `file` module; these leak real paths and desync it.
- `SetLoadFileDataCallback`, `SetSaveFileDataCallback`,
  `SetLoadFileTextCallback`, `SetSaveFileTextCallback` — these let script
  replace raylib's file I/O *beneath* the resolver.

### `import`

`import` already refuses a `/` in the library name, but `env` is a writable map,
so `env.MS_IMPORT_PATH = "/etc"` followed by `import "passwd"` reads any `*.ms`
on the disk. Narrow, but an escape. Freeze `MS_IMPORT_PATH`, `MS_EXE_DIR`, and
`MS_SCRIPT_DIR` at lockdown, or resolve import directories through the same
function.

(Both, in the end: the frozen host directories are the boot search path, and
once sandboxed `import` searches virtual paths through `fs` instead. See the
step 4 notes.)

### `http`

The `http` module must reject the `file:` protocol — otherwise it is a read
primitive over the whole disk. A protocol allow-list (`http`, `https`) is
better than a `file:` deny-list.

Note that HTTP remains an exfiltration channel regardless; Mini Micro 1 allows
it too, so this is accepted rather than solved. `OpenURL` hands a string to the
system browser and raylib's own documentation warns against passing it anything
untrusted — reject it under sandbox.

### Confirmed absent

`main.cpp` registers only the raylib, file, "more", and http intrinsics, so
MiniScript 2's `ShellIntrinsics` — with its `exec` — never reaches the VM.
Worth a comment there so it stays that way.

## Implementation order

1. **The `fs` layer**: mount table, backend interface, resolver, latch. Real
   directory backend only. No script-visible mounting.
2. **Mount `/hw` and `/sys` read-only at boot; in Mini Micro 2, we willlatch
   at the end of `main.ms`.**
   `/usr` and `/usr2` unmounted — a usable machine. Mini Micro's own resource
   paths move to `/hw/...`, which also fixes their current
   working-directory-relative form, already broken for a packaged app launched
   from the Finder.
3. **Route the `file` module** through the resolver; virtual cwd; read-only
   enforcement; make sure no real path escapes in a return value or an error.
4. **Route the raylib loaders**, and reject the entry points listed above.
   `import` and `http` hardening lands here too.
5. **User disks**: `/usr` and `/usr2` become mountable (to real directories) —
   remembered across runs in a prefs file, mountable by drag and drop, and
   mountable by script into this application's own data directory.
6. **Zip backend**, read and write, so a `.minidisk` can be mounted as `/usr`
   or `/usr2`.
7. **Web**: `/usr` from a `.minidisk` prepared next to the web build; `/usr2`
   backed by IndexedDB.
8. **The trusted interpreter** (see "A trusted interpreter"): freeze the host
   module maps at the latch; `Interp.createTrusted` and its narrowed handle;
   `file.mountHost`; stepping it inside `EndDrawing`; `env.modal`.  Then the
   in-memory read-only zip backend, for image disks.

   Freezing: `FreezeAtLatch` / `FreezeHostMaps` (now in `src/Sandbox.cpp`),
   called where each map is built and from `file.enterSandbox`.  One visible
   consequence: raylib's constants are frozen too, so `c = raylib.WHITE;
   c[3] = 128` now raises instead of quietly changing `WHITE` for everyone.
   The rest is described in "Step 8 notes".

Steps 1 and 2 are the ones that shake out path-translation bugs while escapes
are still cheap to fix.

### Status

All eight steps are done, including raylib's loaders and `File*` functions on
a zip disk (see "Step B notes"), the web build (see "Step 7 notes"), and the
trusted interpreter (see "Step 8 notes").

Steps 1 through 4 (`src/FileSystem.{h,cpp}`, `tests/fs_tests.cpp`,
`src/FileModule.cpp`, the raylib binding files, `src/MoreIntrinsics.cpp`,
`src/HttpModule.cpp`); step 5 (`src/HostPaths.{h,cpp}`, `src/UserDisks.{h,cpp}`,
`src/main.cpp`, `assets/diskdrop.ms`); step 6 (`fs::ZipBackend` in
`src/FileSystem.{h,cpp}`, `src/external/miniz/`, `src/UserDisks.cpp`); raylib
on disks with no real files (`fs::LoaderPath`, `fs::StagedFile` and friends in
`src/FileSystem.{h,cpp}`, `src/loadfile.{h,cpp}`, the raylib binding files,
`assets/zipdisk_loaders.ms`); step 7 (`src/HostPaths.{h,cpp}`,
`src/UserDisks.{h,cpp}`, `src/main.cpp`, `src/MoreIntrinsics.cpp`,
`src/loadfile.{h,cpp}`, the host write hook in `src/FileSystem.{h,cpp}`,
`CMakeLists.txt`); step 8 (`src/Sandbox.{h,cpp}`, `src/InterpModule.{h,cpp}`,
`src/RCore.cpp`, `src/FileModule.cpp`, `src/UserDisks.{h,cpp}`,
`src/MoreIntrinsics.cpp`, `tests/interp_tests.cpp`, `tests/trusted_tests.cpp`,
`assets/trusted_demo.ms`, `assets/trusted_browser.ms`).

Step 2 had to pull the *routing* half of step 4 forward: moving Mini Micro's
resource paths to `/hw/...` is impossible unless the raylib loaders understand
`/hw`. So these now resolve through `fs::HostPath`: `LoadImage`, `LoadTexture`,
`LoadImageAnim`, `LoadImageRaw`, `ExportImage`, `ExportImageAsCode`, `LoadWave`,
`LoadSound`, `LoadMusicStream`, `LoadFont`, `LoadFontEx`, `LoadShader`,
`LoadFileText`, `LoadFileData`, `SaveFileData`, `SaveFileText`,
`ExportDataAsCode`.

The host mounts `<boot script dir>/hw` and `<boot script dir>/sys`, each only if
present, and says nothing if neither is — so a plain raylib-miniscript or Soda
app never acquires a disk it did not ask for.

One design point changed along the way: **mounts resolve before the latch, not
only after it.** They have to — a host application loads its own resources from
`/hw` during boot, before it latches. So the latch's only effect is to remove
the fallback to the host file system for paths that name no mount. That is a
smaller and much easier thing to reason about than two resolution modes.

### Step 8 notes: the trusted interpreter

**Two questions, not one.**  Before this step "sandboxed" meant one thing.  Now
`src/Sandbox.{h,cpp}` (MiniScript-only, so `interp_tests` can link it) asks two:

- `IsLatched()` -- has the latch happened?  True forever, for everyone.
- `IsRestricted()` -- must the code running *now* stay on the disks?  Latched,
  and not inside the trusted interpreter's slice.  `fs::IsSandboxed()` is
  this, so every existing caller that resolves paths or refuses to hand out
  a real one now lets trusted code through.

The latch, not the restriction, governs anything whose danger is not the
caller but what runs later: script callbacks (`SetLoadFileDataCallback` and
the other four, and `SetTraceLogCallback`) are refused after the latch even to
trusted code, and a callback installed before it is never invoked after it --
a callback runs on whatever VM installed it, at whatever moment raylib
decides, which is exactly the shape of a confused deputy.  `FreezeAtLatch`
moved to `Sandbox.cpp` as well, which is also what fixed `interp_tests`'
link error: `InterpModule` no longer depends on `MoreIntrinsics`.

**The privilege flag is a scope, not a state.**  `sandbox::TrustScope` sets "trusted
code is running" and restores the previous value on the way out, exceptions
included.  Every child slice runs inside one (`ActiveChild` carries it, true
only for the trusted handle), and so does the raylib callback bridge (false).
So an `Interp` the trusted interpreter creates and drives runs sandboxed, and
the trusted interpreter gets its privilege back when that child's slice ends;
`interp_tests` checks both, and that a failing trusted slice leaks nothing.

**What the handle refuses** (`RefuseForTrusted` in `InterpModule.cpp`):
`setGlobal`, `getGlobal`, `globalMap`, `setGlobals`, `lastResult` and `dispose`
always -- each either moves a reference across or ends the interpreter, and
"never seedable" is simpler to reason about than "seedable until the latch".
`load`, `loadKeepingGlobals`, `replLine`, `runUntilDone` and `stop` after the
latch.  `stackTrace` hands back a copy.  What remains is `post`, `takeMessages`,
`takeOutput`, `error`, `stackTrace`, and the status methods.  Messages are
strings only, both ways, queued up to 1024 each way (`post` returns false when
full).  The handle is rooted for the life of the process, so the host's
pointer to it never dangles.

**Its `env` is private, and that turned out to matter.**  The process-wide
`env` map is left unfrozen (it is data), so a sandboxed program can put a
function in it.  If the trusted interpreter's `env.post` came from there, the
program's function would run with trusted privilege.  So the `env` intrinsic
answers the trusted interpreter with its own map (`TrustedEnvFor`, which knows
the trusted interpreter by its `hostData`) -- holding only `post`,
`takeMessages` and `modal`, with no environment variables.  `env.post` and
`env.takeMessages` also check that trusted code is what is running, so handing
one to an untrusted child gains it nothing.  `interp_tests`' confused-deputy
test replaces both in the shared map and checks the trusted interpreter never
runs them.

**It takes no code after the latch.**  `run` returns an error in the trusted
interpreter once latched -- otherwise it could be pointed at a file a
sandboxed program wrote.  `import` still works, searching the frozen boot-time
`MS_IMPORT_PATH` (host directories the host chose), since a trusted program
that imports its own helpers at the top would otherwise break on its first
slice, which is normally after the latch.  A host that puts a user-writable
directory on `MS_IMPORT_PATH` defeats this; don't.

**Mounting.**  `file.mountHost(hostPath, mountName)` and
`file.mountBytes(rawData, mountName)` return an error unless trusted code is
running -- before the latch too, since nobody else has a reason to call them.
Both go through `IsUserMountName`; `mountHost` is remembered in preferences,
like a drop; `mountBytes` mounts a zip archive read-only from memory
(`userdisks::MountBytes`), which is all an image-disk decoder needs.

**Drawing last.**  `EndFrame()` (in `RCore.cpp`, also used by `main.cpp`'s own
loading/error screens) is what the `EndDrawing` binding now calls.  If the
trusted interpreter has anything to run, it first puts the frame's rendering
state back the way `BeginDrawing` leaves it -- default shader, alpha blending,
color mask, no scissor, no wire/point mode, line width 1, no depth test, the
screen's framebuffer, viewport, projection and modelview -- then gives the
trusted interpreter a slice of up to 0.1 s (it normally ends sooner, at its
`yield`), then calls raylib's `EndDrawing`.  Without the reset a program could
leave a render texture bound and read the dialog back out of it, or a camera,
shader, blend mode or color mask that moves, disguises or hides it.  While the
slice runs, `BeginDrawing` and `EndDrawing` from any script are no-ops: the
frame is not theirs to end.  One visible consequence for programs: when a
trusted interpreter exists, state a program leaves set at `EndDrawing` (a
texture mode it forgot to end) is ended for it.

A program that never calls `EndDrawing` never presents a frame at all, so it
cannot show anything in place of the dialog either.  Presenting *without*
`EndDrawing` is closed off: `SwapScreenBuffer` is refused after the latch
whenever a trusted interpreter exists, as is `PollInputEvents`, which would
advance the input state mid-frame and make the dialog miss presses.

**Taking the input.**  After each slice the host reads `env.modal`; while it
is true (and the trusted interpreter has not stopped), every other VM sees
neutral input: no keys down or pressed, `GetKeyPressed`/`GetCharPressed` return
0 *without draining their queues*, no mouse buttons, wheel or delta, no
gamepad buttons or axes, no touch points or gestures, and no dropped files
(`file.droppedFiles` is empty and `mountDropped`/`clearDroppedFiles` do
nothing).  Pointer *position* still reports: it is not consumed, and a program
that cannot click can do nothing with it.  Also blocked while modal: moving,
hiding, offsetting or scaling the pointer, which would disrupt the dialog, and
reading the screen back (`TakeScreenshot`, `LoadImageFromScreen`,
`rlReadScreenPixels`), which would capture whatever the dialog shows.  These
are applied in one place, `AddTrustedInterpreterGuards`, by wrapping each
binding's native callback after the raylib module is built, rather than by
editing forty lambdas.

**Input injection was a real hole, found here.**  `PlayAutomationEvent` writes
input events into raylib's state, which is also the trusted interpreter's
input.  A program could have opened the dialog, navigated it, and mounted a
folder of its choosing -- no disguise needed.  It is refused after the latch
whenever a trusted interpreter exists, modal or not.

**Known limits**, none of them escapes:

- The trusted interpreter's own `print` output and errors reach whoever holds
  its handle (`takeOutput`, `error`).  Trusted code that wants to keep host
  paths to itself must not print them; showing them on screen is fine, and
  screen readback is blocked while modal (but not otherwise -- show host paths
  only while modal).
- `WindowShouldClose` is not blocked while modal, so with raylib's default exit
  key a press of Esc in the dialog also asks the program to quit.  A host that
  uses Esc in its dialog should `SetExitKey 0` before the latch.
- The confused-deputy rules for trusted code itself still apply: call
  intrinsics, its own code, and methods of objects it made itself (each
  program has its own `RawData` and `Matrix` classes; see step 1), never a
  script function stored in a host map before the latch; and never share an
  object with an untrusted child it is running.  The host enforces what it can
  -- frozen maps, a private `env`, string-only messages -- and these are the
  rest.
- Program-visible window controls (`SetWindowOpacity`, `MinimizeWindow`, ...)
  can still hide the window while the dialog is up.  That is a program being
  obnoxious, not one mounting a disk.

**Trusted code sees the host's `/usr`, not the disk.**  For trusted code,
`fs::GetMount` resolves only *hidden* mounts (`/hw`): the host's own
resources, which trusted code loads, and which name no real directory on any
platform.  A listed mount (`/usr`, `/usr2`, `/sys`) is skipped, so the path
falls through to the host as it would before the latch.  Otherwise a file
browser could not show the real `/usr` on macOS and Linux, or the real `/sys`
on Linux, and would show the user disk in its place.  Since trusted code can
therefore no longer learn what is mounted from `file.exists("/usr")`,
`file.isMounted(name)` answers that, for anyone; it tells an ordinary program
nothing `file.exists` did not.

**The user's folders.**  The trusted `env` has no environment variables, so a
file browser would not know where home is.  `SetTrustedEnvProvider` (in
`InterpModule.h`, a hook so that module stays free of `HostPaths`) lets the
host add keys as the env is built, before `post`, `takeMessages` and `modal`,
which therefore always win.  `main.cpp` adds `homeDir`, `documentsDir`,
`downloadsDir`, `desktopDir`, `volumesDir` (`/Volumes` on macOS, `/` on Linux,
empty on Windows; see also `env.drives`) and `appDataDir`, the last for a
browser that keeps its own settings, such as favorite folders.  None of them
on web, where there is no host to browse.  A folder the user does not have is an empty string.

`assets/trusted_demo.ms` (with `assets/trusted_browser.ms` as its trusted half)
is the manual test: it sandboxes itself, asks for a disk with U or I, counts
the keys it sees (which stops while the dialog is modal), and has a "disguise
mode" (D) that leaves a camera, scissor rectangle and blend mode set at the end
of every frame and draws a fake banner -- the dialog should be unaffected.

### Step 7 notes: the web build

**Everything disk-related now compiles on web.** The `file` module, `userdisks`
and `hostpaths` were `#ifndef PLATFORM_WEB` throughout; none of that was needed.
Emscripten's in-memory file system (MEMFS) answers `stat`, `realpath`,
`opendir`, `mkdir`, `rename` and `getcwd` like a POSIX one, so `RealDirBackend`,
the resolver and the zip backend run unchanged over it. The platform
differences are confined to `hostpaths` (where things live), a handful of lines
in `userdisks` (what may be written or remembered), and the boot sequence in
`main.cpp`. The web boot now does what the desktop one does: mount the payload,
read `hostopts.txt`, mount the user disks.

**The payload on web is `assets/` in the file package.** emscripten holds
`main()` until a preloaded package is in MEMFS, so `/hw` and `/sys` mount from
`assets/hw` and `assets/sys` exactly as on desktop. With no package (the
fetch-each-file development mode) there is no payload to mount, but
`hostopts.txt` and any disk image it names are still fetched.

**Disk images: `usrImage` and `usr2Image` in `hostopts.txt`.** Each names a zip
archive, relative to the payload directory, to mount read-only as `/usr` or
`/usr2` when nothing else is. They are read whole and mounted with
`ZipBackend::FromBytes`. On web the file comes from the package if it is there,
and otherwise is fetched from the server beside it (`FetchFile` in
`loadfile.cpp`), so a large disk need not be in the package. The fetch happens
at the start of the first `MainLoop` call, before the boot script runs, and
freezes the page until it is done (it is a synchronous request). These
keys work on desktop too, and that is where they are tested: a host that ships
a read-only disk wants the same thing on both. Precedence is
`-usr`, then preferences, then `usrImage`, then `defaultDisk`, so a shipped image
behaves like a default disk that the user's own choice replaces. A value that is
absolute, contains `..`, or has a `:` is ignored, with a log line.

To ship an image beside the package rather than in it, leave it out of the
folder given to `package-web.sh` and serve it at `assets/<name>` next to the
page.

**Persistent storage is the app data directory, in IndexedDB.** On web,
`hostpaths::AppDataDir()` is `/appdata/<appId>`, a MEMFS directory with
emscripten's IDBFS mounted on it (`-lidbfs.js`). IDBFS names its database after
the mount point, which is why the appId is in the path: two applications on one
origin get separate storage. The first call to
`hostpaths::StorageReady()` mounts it and starts `FS.syncfs(true)`, which loads
the last session's contents, and nothing reads the directory until that is done:
`MainLoop` holds the boot script if there is a `defaultDisk`, and
`file.mountAppData` returns a partial result until then. An application that never asks for its data
directory never opens IndexedDB. If the browser refuses storage (some private
modes do), the directory still exists for the session and the console says so.

That made a separate IndexedDB backend unnecessary. A disk in browser storage
is a `RealDirBackend` over a directory that happens to be IDBFS, so
`file.mountAppData("usr2", "saves")` is how a web application gets a persistent
disk, with nothing web-specific in the script.  (A sandboxed one calls it during
boot, before the latch removes it.) `defaultDisk` lives there too,
since `DocumentsDir()` on web is the app data directory. Which mount name gets
storage is the host's choice, made in its boot script or `hostopts.txt`, not a
new key.

**Saving to IndexedDB is per mutation, through a new fs hook.**
`fs::SetHostWriteHook` takes a function called after every successful change a
backend makes to the host file system: a file written, a directory made, an
entry deleted or renamed, an archive saved. On web the hook calls
`FS.syncfs(false)`; on desktop there is no hook. `fs_tests` covers when it
fires. `FS.syncfs` is asynchronous, and two at once is an error, so
`hostpaths_sync_storage` runs at most one. A request that arrives while one is
running marks a follow-up as pending, which the running one starts when it
finishes, so every change is followed by a sync that *starts after it*. Requests
during a sync share one follow-up, and there is no deliberate delay. A tab
closed mid-sync loses that sync's changes. IndexedDB itself stays consistent,
since each sync is a transaction.

One wrinkle: `HostPathForWrite` hands raylib a real path to write *later*
(`SaveFileText`, `ExportImage` and so on on a real disk), so it cannot note the
write when it happens. Instead it marks the hook pending, and the main loop
calls `fs::FlushDeferredHostWrite()` at the top of every tick, by which time the
write is done. That is the one case with up to a frame's delay.

**What a user disk means on web:**

- **No preferences.** Nothing a web user can mount outlives the page: a dropped
  file is gone on reload. So `PrefsPath()` is empty, `MountHostPath` never
  remembers, and nothing on web ever reads or writes a prefs file.
- **Drops** reach raylib the way they do on desktop: emscripten's GLFW copies
  the dropped files into MEMFS and reports those paths, and
  `userdisks::PollDroppedFiles` now runs on web. A dropped zip archive mounts
  **read-only**, since writes to the in-memory copy would vanish on reload
  without the user ever being told. A dropped folder arrives as nothing
  mountable. Emscripten's GLFW is not known to set the cursor position from the
  drop, so `file.dropPosition` may be the last place the mouse moved.
- **`mountAppData`** is the persistent route, as above.

**`import` and `run` once sandboxed go through `fs` on every platform.** The web
`import` was fetch over `MS_IMPORT_PATH` only. Now, once sandboxed, it searches
`env.importPaths` with `fs::ReadText`, the same function (`FindVirtualModule`)
the desktop uses, synchronously and with no request. Before the latch it
fetches as it always did. `run(path)` was the item left over from step B. Once
sandboxed it now resolves its argument as a virtual path and reads it through
`fs` on both platforms (`RunSandboxed`), supplying `.ms` if missing as the web
build always did. `MS_SCRIPT_DIR` becomes the script's virtual directory.
Unsandboxed, both platforms behave as before.

**And no network once sandboxed.** The web loader callbacks fall back to
`fetch` for a file that is not in MEMFS and not in a package. Once sandboxed
they no longer do: every disk is in MEMFS or in memory, so such a path is simply
absent, and turning it into a request would let a script probe the server with
paths of its choosing.

Verified (desktop): a payload with `usrImage` and `usr2Image` mounts both
read-only; `-usr` takes precedence; a `..` value is refused; once sandboxed,
`import` of a module on the image disk and on `/sys`, and `run` of a script on
the image (which itself sees the imported module), work. `fs_tests` 264/264,
`handle_tests` 32/32, `plugin_events_tests` 23/23, and the window-free part of
`zipdisk_loaders.ms` 44/44.

**Not verified: any of it on web.** There was no emsdk in this session, so the
web build was not compiled. Web-only code to check first:

- `hostpaths_mount_storage` / `hostpaths_sync_storage` (`EM_JS`
  in `src/HostPaths.cpp`), and whether IDBFS is reachable from them;
- `-lidbfs.js` in `CMakeLists.txt`;
- `FetchFile` in `src/loadfile.cpp`;
- `LoadHostOptions` reading through `LoadFileText` on web, and the boot order in
  `main.cpp` (the first `MainLoop` calls wait for browser storage);
- drops on web (that emscripten's GLFW delivers MEMFS paths, and the drop
  position);
- the sandboxed branches of the web `import` and `run`.

### Step B notes: raylib on a disk with no real files

The plan said "fall back to the `*FromMemory` loaders." Reading raylib showed
a cheaper route that covers more: nearly every loader we bind reads its file
through `LoadFileData` or `LoadFileText`, and raylib lets the host replace
those two with callbacks. So there is one mechanism, not one per loader.

**Marked paths.** `fs::LoaderPath` is `HostPath` for call sites whose raylib
function reads only through those two. Where there is a real file it returns
the real path, as before. Where there is not, it returns `"/\x01vfs"` plus the
canonical virtual path. The host's callbacks (`src/loadfile.cpp`, now on every
platform rather than only web) recognize the prefix and read through `fs`.

The prefix is shaped for raylib, not for us:

- it starts with `/`, so `GetDirectoryPath` and `TakeScreenshot` take it for an
  absolute path rather than prefixing `./` or the working directory;
- the control character means no real path begins with it;
- what follows is a virtual path, so a reference a loader builds from it is
  marked too. A glTF buffer, a glTF or BMFont image, or an IQM/m3d include all
  become `/\x01vfs/usr/models/../tex/a.png`. The callback folds that lexically,
  even before the latch, and resolves it like any other virtual path.

`HostPath` is unchanged and still real-only, deliberately. A call site that was
never audited fails closed, instead of handing a marked path to something that
will `fopen`, `stat`, `mkdir` or `rename` it on the host.

**Loaders that follow references were a hole on real disks too, and the
callbacks close it.** Sandboxed, a glTF in `/usr` with a buffer URI of
`../../../../etc/passwd` used to have raylib read that file, because raylib
joins the URI onto the real path it was given after the resolver is done. The
same goes for BMFont pages, OBJ textures and m3d includes. So once sandboxed,
the callbacks accept an unmarked path only if it canonicalizes to somewhere
inside a mounted real directory (`fs::IsContainedHostPath`, the same `realpath`
containment check `RealDirBackend` uses). Everything raylib loads through those
two functions is therefore on a disk, whoever built the path.

**Script callbacks are chained, not replaced.** `SetLoadFileDataCallback` and
`SetLoadFileTextCallback` from script now install behind the host's callback
(`SetScriptLoad*Hook`). The rules:

- a marked path never reaches the script's callback;
- once sandboxed, nothing does, since it would be handed a real path, and it
  can only have been installed before the latch;
- setting it to null, or `ResetRaylibCallbackBridge`, restores the host's
  callback, not raylib's default;
- with no script callback, an unmarked path gets raylib's own behavior: on
  desktop the host callback steps aside for one call, and on web it does the
  in-memory-package-then-`fetch` read it always did.

The save callbacks are untouched.

**Writes are staged, not marked.** Raylib's writers do not reliably go through
`SaveFileData`: BMP, TGA, JPG and QOA open the file themselves. A marked path
handed to `fopen("wb")` would name a host file relative to the process's real
working directory. So a destination with no real file gets
`fs::StagedFile::OpenForWrite` instead:

- raylib writes into a private temporary directory, under the destination's
  own file name, since formats and `*AsCode` identifiers are chosen from it;
- `Commit` copies the result into the mount through `fs`, then the temporary
  is removed.

This covers `SaveFileData`, `SaveFileText`, `ExportDataAsCode`, `ExportImage`,
`ExportImageAsCode`, `ExportWave`, `ExportMesh`, `ExportMeshAsCode`,
`ExportAutomationEventList` and `TakeScreenshot`. On a real disk it is the real
path and `Commit` is a no-op. The same class stages *reads* for the two
loaders that `fopen` by themselves and follow no references:
`LoadAutomationEventList` and `LoadMaterials`.

**Music is the one `*FromMemory` case.** raylib's music decoders open the file
themselves and keep reading while the music plays. On a disk with no real file
the binding therefore reads the bytes, calls `LoadMusicStreamFromMemory`, and
keeps the buffer alive. `KeepMusicMemory`/`ReleaseMusicMemory` in
`RaylibTypes.cpp`, keyed by `ctxData`, free it on both unload paths: the
explicit `UnloadMusicStream` and auto-unload. On a real disk, music still
streams from the file.

**The `File*`/`Directory*` family goes through `fs`** when a path has no real
file. These stat, rename and remove, so no kind of path trick helps them:

- `FileExists` (true for a directory, as raylib's is), `DirectoryExists`,
  `IsPathFile`, `IsPathDirectory`, `GetFileLength`, `GetFileModTime` (fs's
  local-time date, parsed back), `IsFileHidden` (leading dot);
- `FileRename`, `FileRemove`, `FileCopy` and `FileMove` (both creating missing
  destination directories, as raylib's do), `MakeDirectory` (with parents),
  `FileTextReplace`, `FileTextFindIndex` (a byte index, as raylib's is);
- unsandboxed `LoadDirectoryFiles`/`GetDirectoryFileCount` on such a disk list
  through `fs`, as they already did when sandboxed.

A rename or copy with one end on a real disk and one not also goes through
`fs::MoveOrCopy`. Each of these is reached only after `HostPath` has declined,
so behavior on real files is raylib's, unchanged.

**The trace log was a real-path leak, now closed.** raylib's messages name
files by the paths it was given. Through `SetTraceLogCallback` that put
canonical host paths, home directory and all, into script, which breaks rule 5
outright. So `SetTraceLogCallback` is refused once sandboxed, and a callback
installed earlier stops receiving messages at the latch; they go to stderr
instead. Before the latch, a marked path in a message is shown to the callback
as its virtual path.

Verified: `fs_tests` (now linking `loadfile.cpp`) covers marked-path reads,
folding, chaining and unchaining script callbacks, `LoadImage` and `LoadWave`
from a zip, sandboxed rejection of unmarked paths outside the mounts (including
a `..` climb and a symlink), and staging for read and write.
`assets/zipdisk_loaders.ms` runs the bindings end to end against a zip mounted
with `-usr`. Its window-free part passes 44/44. Its window part (`LoadTexture`,
`LoadFont`, `LoadFontEx`, `LoadShader`, `LoadSound`, `LoadMusicStream`) has not
been run yet.

Not covered, and documented rather than worked around:

- **OBJ materials from a zip disk.** raylib's OBJ loader `chdir`s to the
  model's directory, and tinyobj then `fopen`s the `.mtl` relative to it. With
  a marked path the `chdir` fails, so the model loads with default materials.
  The `.mtl` read itself bypasses the callbacks on any disk. Once sandboxed,
  textures named inside a `.mtl` are still checked by the callbacks, but the
  `.mtl` file is opened unchecked, relative to the process's real working
  directory. That is a narrow read whose contents only shape material
  parameters, but it is a read outside the resolver. Closing it means not
  loading `.mtl` files when sandboxed, or patching raylib.
- **Pre-latch script save callbacks** see the staging path, not the
  destination, for a write to a disk with no real file. The staged result is
  then whatever their callback wrote there.
- A glTF or BMFont reference with a backslash is refused on a disk with no real
  file, per rule 1, though it would work on a real one.

### Step 6 notes

**miniz** (3.0.2, vendored unmodified in `src/external/miniz/`) does the zip
work.  It is one C file, reads and writes archives, and compiles for the web
build as well.  raylib already carries `sinfl.h`/`sdefl.h`, but those are only
the deflate codec; the archive format around it is where the bugs would be, and
miniz has had years of other people finding them.

**`fs::ZipBackend`** comes two ways.  `Open(hostPath)` is writable and is what a
user disk uses; `FromBytes(data, length)` is read-only and copies the bytes, for
an archive that arrived some other way (fetched next to a web build, or decoded
out of another container).  `RealPath` always declines.

The whole archive is held in memory, with an index from path to entry built at
open.  **Every mutation saves immediately**, as planned: unchanged entries are
copied into a new archive still compressed (`mz_zip_writer_add_from_zip_reader`),
the change is applied, and the result goes to `<archive>.saving` beside the
original, is `fsync`ed, and is then `rename`d over it.  The original is not
touched until the new one is complete, so a failed save -- tested by putting a
folder where the temporary file must go -- leaves the old archive byte for byte
and the in-memory disk unchanged.  Saving through a temporary file in the
*same* directory is what makes the rename atomic; one in the system temp
directory could be on another volume.  The archive path is canonicalized at
open, so a save replaces the archive rather than a symlink to it.

**Implied folders are synthesized in the index, not written at open.**  Mini
Micro 1's `CreateImpliedFolders` rewrites the archive the moment it is mounted;
we leave a mounted disk alone until something actually writes to it.  The
first save then gives each implied folder a real entry.  It has to happen at
some point: otherwise deleting or moving the last file out of an implied folder
would make the folder itself vanish, which no real directory does.

**Entry names are untrusted.**  A name that is absolute, contains `.` or `..`
components, has empty components, or uses `\` is left out of the index, so no
path can reach it.  The resolver already guarantees that a mount-relative path
is clean, and the backend never builds a host path from an entry name, so this
is the zip form of rule 2 rather than a second line of defense.  Those entries
are still copied through a save unchanged: mounting a disk must never destroy
data in it, even data we will not show.

Semantics follow the real-directory backend rather than Mini Micro 1's
`ZipDisk` wherever the two differ, so that a program cannot tell which kind of
disk it is on:

- Deleting a non-empty folder fails.  (`ZipDisk` deleted recursively.)
- Writing a file or making a folder requires the parent folder to exist.
- Renaming onto an existing name fails; `MoveOrCopy` already deletes the
  destination first when asked to overwrite.  A folder cannot be moved into
  itself.

A folder rename has to decompress and re-add each entry under it, since miniz
cannot rename an entry while copying it.  Timestamps and comments come along.

**Mounting:** `userdisks::MountHostPath` now takes either a folder or a file.
A file is a disk if it starts with a zip signature -- `PK\3\4`, or `PK\5\6`
for an empty archive -- whatever its extension, so a `.minidisk`, a `.zip`, or
anything else works.  Preferences, drag and drop, and `-usr`/`-usr2` all go
through that function, so all of them accept disk files with no other change.
The default disk created on first run is still a folder.

**Tests** (`fs_tests`): implied folders, unreachable entries and their
survival across saves, write/overwrite/makedir/rename/delete and their refusals,
a cross-mount copy, a write through `OpenFile`, the failed save, an archive
built by Info-ZIP's `zip -D` (skipped if there is no `zip` command), and the
read-only in-memory variant.  `fs_tests` now puts its scratch directory under
`$TMPDIR` when set, so it also runs in a sandboxed shell.

Not yet tested: a Windows build (the save uses `MoveFileExA` with
`MOVEFILE_REPLACE_EXISTING` there), and the web build, which could not be
compiled in this session.

### Step 5 notes

The mechanism (mount table, backends, resolver) stayed in `fs`; everything about
*which* disk is in the drive and *why* went into a new `userdisks` module, with
`hostpaths` under it for the platform conventions raylib does not provide.

**Preferences** live in `<app data dir>/prefs.txt`, a key=value file with two
keys, `usr` and `usr2`, each the canonical host path of what is mounted there.
Written when the user mounts something, removed when they unmount it — Mini
Micro 1's behavior from `DiskManager.cs`, and what makes "unmount, quit,
relaunch" mean what a user expects. A remembered path that fails to mount is
*kept*: an ejected USB drive should come back next time.

The app data directory is per-*application*, not per-engine, so Mini Micro 2 and
a Soda game never share preferences. That means the engine has to be told who it
is, which is what **`hostopts.txt`** in the app payload is for:

```
appId=Mini Micro
defaultDisk=Mini Micro
```

`appId` names the app data directory; `defaultDisk` names a folder to create
under `~/Documents` and mount as `/usr` on first run. It ships beside `hw/` and
`sys/`, is read once at boot before any script runs, and is absent for stock
raylib-miniscript and Soda — which therefore get no app identity and no disk.
Such apps share one prefs file (under `raylib-miniscript`), so the host logs a
warning the first time it writes preferences without an `appId`.
(Step 7 added `usrImage` and `usr2Image`, read-only disk images shipped in the
payload; see "Step 7 notes".)

One deliberate divergence from Mini Micro 1: when the remembered `/usr` is gone,
MS1 creates a fresh disk at that path. We fall back to the default disk instead.
Recreating in place either fails confusingly or leaves a stray disk on a drive
the user is about to remount.

`-usr <path>`, `-usr2 <path>`, and `--ignore-prefs` are parsed by `main`; the
first argument that is not one of those is the script path, as before. Command
line mounts **are** written to preferences: some users (especially on Linux)
choose their disks that way every time, and expect the choice to stick, as a
drop does.  `--ignore-prefs` both skips reading preferences and keeps the
command line from writing them.

**`rememberDisks=0`** in `hostopts.txt` hands remembering to the application:
the host neither restores `/usr` and `/usr2` from preferences at boot nor
writes them on a mount or unmount.  The command line, `usrImage`/`usr2Image`
and `defaultDisk` still apply.  Mini Micro 2 uses it because some of its disks
(`.png` image disks, decoded by its trusted interpreter) are ones the host
cannot mount at boot, and one place should remember all of them.

**Drag and drop** turned out to be the cheapest of the three mounting routes and
the most useful, so it landed before the picker. The host drains raylib's
dropped-file state each tick into a queue; script sees base names and an
`isDirectory` flag through `file.droppedFiles`, and mounts by index with
`file.mountDropped`. A new drop replaces the queue, and `file.clearDroppedFiles`
empties it, so a path dropped ten minutes ago cannot still be mounted by a
program that has only just looked.

The name is `droppedFiles`, not `droppedDisks`: Mini Micro reads every entry as
a disk, but another raylib-miniscript game may want dropped files for importing
a model or a texture, and that will want a different handler over the same
queue.

There is **no drag-time accept/reject callback, and cannot be one** without
going below raylib. GLFW exposes only `glfwSetDropCallback`, which fires after
the drop completes, and its platform code accepts every drop unconditionally:
`NSDragOperationGeneric` on macOS, `DragAcceptFiles` + `WM_DROPFILES` on Windows
(the refusable path is `IDropTarget`, which GLFW does not implement), and XDND
on X11 answered internally without consulting the app. A file that turns out not
to be mountable is therefore reported *after* the drop, which is what Mini Micro
1 does anyway (`ShowFeedback("Not a mountable disk")`).

**Modifier keys are not available at drop time either**, which is worth knowing
before designing any UI around a drop. The first cut of `diskdrop.ms` used
shift-drop to choose `/usr2` and it silently always chose `/usr`: the drag comes
from another application, so this window has received no key events and GLFW's
key state is whatever it last saw. There is no portable fix — Win32's
`WM_DROPFILES` carries no modifiers at all, and X11's XDND modifier state is not
forwarded by GLFW.

**Drop position is available**, and is the thing to route on. Every GLFW backend
sets the cursor position from the drop before delivering the file list:
`performDragOperation` on macOS, `DragQueryPoint` on Windows, `XdndPosition` on
X11. `userdisks` captures it when it drains the queue and `file.dropPosition`
reports it as `{x, y}`, so `diskdrop.ms` now routes by which half of the window
received the drop. Mini Micro 2 will want the same thing against its disk-slot
UI.

**`file.mountAppData(mountName, folderName)`** is the third route, and the one
for a Soda game keeping save data. `folderName` must be a single path component
— the check in `MountAppData`, not the caller's good intentions, is what keeps
the mount inside our own app data directory. It was allowed after the latch at
first, on the grounds that it cannot escape the sandbox; step 8 removed it
there (with `unmount`, `mountDropped` and `clearDroppedFiles`), since what is
mounted is the user's choice -- see "Mounting stays the user's".

`userdisks::IsUserMountName` gates every script-reachable mount and unmount to
`usr`/`usr2`. Without it, `file.mountAppData("sys", ...)` would let a program
replace the system disk with a folder it controls, and `file.unmount("hw")`
would take Mini Micro's own resources away mid-run.

`Backend::SourcePath()` was added so preferences can record what a mount came
from. It is host-only and must stay that way: it returns a real host path, and
rule 5 says none of those reach script.

**Writing through the file module while sandboxed is now exercised** — it was
the outstanding item from steps 3 and 4, and it works: `writeLines`,
`readLines`, `file.open`/`write`/`close`, `makedir`, `delete`, and `children`
all round-trip against a mounted `/usr`, with `/usr/../../etc/passwd` still
rejected.

`assets/diskdrop.ms` is the manual test: drop a folder on the left half of the
window to mount it as `/usr`, on the right half for `/usr2`; `U` and `I`
unmount.

### Step 4 notes

**The reject list turned out to be much longer than this document assumed.**
Beyond the loaders, RCore exposes a whole `File*`/`Directory*` family —
`FileRename`, `FileRemove`, `FileCopy`, `FileMove`, `FileTextReplace`,
`FileTextFindIndex`, `FileExists`, `DirectoryExists`, `GetFileLength`,
`GetFileModTime`, `MakeDirectory`, `IsPathFile` — each an unrestricted host file
system call. All are routed now. The pure string helpers next to them
(`GetFileExtension`, `GetFileName`, `GetDirectoryPath`, `GetPrevDirectoryPath`,
`IsFileNameValid`) touch no file system and are left alone.

Refused when sandboxed, beyond the list above: `GetApplicationDirectory` and
`LoadDroppedFiles`, both of which hand real host paths straight to script, and
`LoadDirectoryFilesEx` / `GetDirectoryFileCountEx`, whose filter-and-recurse
semantics have no clean virtual answer. Plain `LoadDirectoryFiles` and
`GetDirectoryFileCount` do have one, so they list through `fs` and return
*virtual* paths rather than being refused.

**A resolver cannot tell reads from writes, and that was a real hole.**
`fs::HostPath` resolved a path and handed back a real one — including inside a
read-only mount, because it has no idea what the caller intends to do with it.
`raylib.FileRemove("/sys/a.txt")` therefore deleted a file on the read-only
system disk, and every `Save*`/`Export*` entry point had the same problem from
the moment step 2 routed them. Destinations now use `fs::HostPathForWrite`,
which additionally requires `IsWritable`. The lesson generalizes: **any future
binding that resolves a path it is about to modify must use the write-checked
variant**, and the read-only flag is only enforced if the call site asks for it.

`import` has two search paths, and the latch is the switch between them.

**Before the latch**, `MS_IMPORT_PATH` as always — real host directories, chosen
by the host during boot, and the only way the host application imports its own
library layer at all. They are frozen at the latch so a program cannot repoint
them afterwards; a library name may not contain a separator, so nothing outside
them is reachable either. The name check now rejects `\` and `..` as well as
`/`. Verified with a control: the same script without the latch *does* import
from a repointed `MS_IMPORT_PATH`, and with it does not.

**After the latch**, `env.importPaths`: a list of *virtual* paths, read from the
calling VM's globals, resolved through `fs::ReadText` like any other file. Mini
Micro 1's convention, whose default is `[".", "/usr/lib", "/sys/lib"]`. This is
what a program actually gets, and it is the answer to a question the frozen list
dodged: a sandboxed program that imports should reach the *system disk's*
library, not the host's payload directory, which is not on any disk and whose
path it cannot name.

Three things follow, all deliberate:

- **These are live, not frozen, and that is not a hole.** Freezing exists to
  stop a program naming a host directory, and a virtual path cannot name one —
  it resolves through the mount table like everything else, so rewriting
  `env.importPaths` at worst imports from a disk the program could already read.
  Verified: `/etc`, an absolute host path, and `/usr/../../lib` are all rejected
  by the resolver and logged, and `env.MS_IMPORT_PATH` is simply not consulted.
- **Nothing else is searched.** A sandboxed application that never sets
  `env.importPaths` cannot import; there is no fallback to the boot directories,
  because those are host paths that no longer exist as far as script is
  concerned, and silently reaching them again is exactly the confusion this
  replaced.
- **It comes from the calling VM.** A child interpreter with its own `env` map
  searches its own paths, which is what a shell running user code in a child
  needs. A VM whose `env` is still the host intrinsic rather than a map has no
  import paths at all.

Reading through `fs` also means a `.minidisk` mounted as `/usr` will be
importable the day the zip backend lands, with nothing here to change.

Only the desktop `import` was dual-pathed at first; the web one used fetch over
`MS_IMPORT_PATH`.  Step 7 gave it the same sandboxed branch (see "Step 7
notes").

`http.post` is restricted to `http` and `https` by allow-list, and this applies
whether or not the sandbox has latched — a network call is named for its
protocol, and there was never a reason for it to open a `file:` URL.

### Still outstanding

- The window part of `assets/zipdisk_loaders.ms` (textures, fonts, shaders,
  sounds, music from a zip disk) has not been run; see "Step B notes".
- OBJ `.mtl` files are opened by tinyobj directly, bypassing the resolver; see
  "Step B notes".
- Drag and drop is verified to compile and run, but the drop itself has only
  been exercised by hand — `assets/diskdrop.ms` is the way to do that.

### Step 3 notes

The `file` module now goes through the resolver for everything. Two behavior
changes came with it, both deliberate:

- **File handles buffer in memory and write back on `close`.** That is forced by
  the backend interface (a zip mount has no seekable stream to hand out), and it
  is what Mini Micro 1 has always done. The cost is that a handle which is never
  closed never persists. `file.open` with the default mode still creates a
  missing file, as it always has, by mapping onto fs's `rw+`.
- **`FileHandle.read` counts code points, not bytes**, and its parameter is now
  `codePointCount`. This follows Mini Micro; **MiniScript 2's own
  `ShellIntrinsics` counts bytes**, so the two `file` modules now disagree. That
  is a porting-friction item worth taking back to MS2 rather than leaving as a
  silent divergence — MS1 code that reads a fixed count from a UTF-8 file
  mis-slices under byte semantics.

`FileHandle.seek(pos)` was added; MS2's `ShellIntrinsics` already had it and we
did not. MiniScript 2 has no assignment hooks, so Mini Micro 1's assignable
`f.position` cannot be reproduced and `seek` is the replacement.

`name`, `parent`, and `child` are pure string operations, so they switch on the
latch: virtual `/`-separated paths when sandboxed, their previous
platform-specific behavior when not. Unsandboxed `file.info().path` likewise
still reports the canonical *real* path, because that is what it has always
done; sandboxed it reports the virtual path.

One real bug fixed in passing: `readLines` buffered the final line of a file
that did not end in a newline and then discarded it.

Not yet exercised end to end: **writing through the file module while
sandboxed.** Every mount today is read-only, so there is no writable disk to
test against until step 5 mounts one. The path is covered in `fs_tests` at the
fs layer, and unsandboxed writes are covered through the intrinsics, but the
combination is not.

## Reference

Mini Micro 1's disk layer, in
`~/svnrepo/stroutandsons/MiniScript/MiniMicro/Assets/Scripts/Disk/`:

- `Disk.cs` — the abstract backend interface to mirror
- `ZipDisk.cs` — writable zip, saving on every mutation; implied-folder repair
- `ReadOnlyZipDisk.cs` — the same from a byte array rather than a file
- `WebURLZipDisk.cs`, `TextAssetZipDisk.cs` — other read-only sources
- `RealFileDisk.cs` — the real-directory backend

It uses the Ionic DotNetZip library, which we obviously cannot; the behavior to
reproduce is documented above.

## Debugging

Because a violation is indistinguishable from a bad path, the sandbox will
sometimes be indistinguishable from a bug. The host should log rejected paths
and the reason to stderr — visible to whoever is running the build, never to
script — or the first mysterious "file not found" during the Mini Micro shell's
own development costs an afternoon.
