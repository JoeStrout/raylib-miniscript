# Restart

A design note for one new intrinsic: `restart`, which tears down everything a
script has built and runs the boot script again from the top, in the same
window.

Status: implemented (desktop).  `Teardown` and `Restart` are in `main.cpp`;
`tests/restart_window.ms` is the end-to-end test.  Not yet tried on web.

## What it is for

The end credits have rolled and the player clicks "Play Again".  The game wants
to be exactly as it was at launch -- every global, module, texture and sound
gone, `main.ms` running from its first line -- without the window jumping back
to its default size and position, which the player may have changed and would
want kept.

Relaunching the process does the first part and fails the second.  Undoing the
game's state item by item from script is fragile: every new subsystem is one
more thing to remember to undo, and a script cannot undo changes to shared
library objects at all.  So the host does it, by throwing away the whole
MiniScript world and building a new one.  The window and the audio device are
the only things that carry over.

Mini Micro's `reboot` is the first client: the shell calls `restart`, and
`main.ms` boots Mini Micro again, chime and all.  Soda can expose it the same way.

## Script-visible behavior

```
restart
```

No arguments, no return.  Like `exit`, it stops the VM that called it, and
records the request on that VM; whoever drives the VM decides what it means.

- **Called by the main interpreter** (the one running `main.ms`): the host
  restarts, at the end of the current frame.
- **Called by a child `Interp`**: the child stops, and `p.restartRequested` is
  true.  The parent decides.  The Mini Micro shell forwards it by calling
  `restart` itself; a host that does not want user programs restarting it
  simply ignores the flag.  This mirrors `p.exitRequested` exactly, and is
  why a program running in Mini Micro can reboot it without the shell having
  to hand out anything.
- **Called by the trusted interpreter**: ignored.  It has no use for it, and
  nothing should be able to make the host's own UI do this.

What survives a restart:

- the window: its size, position, monitor and fullscreen state (see
  "Decided" for the other window settings)
- the audio device, though everything playing on it is stopped and unloaded
- the command line: `shellArgs`, and the `-usr`/`-usr2` mounts it asked for
- the launch environment (see `env` below)
- anything written to a disk -- that is what disks are for

Everything else is as it was at launch.

## Why the host, and why now

`main.cpp` already manages one script's lifetime: `InitMiniScript`, load,
`MainLoop` until it ends, `CleanupMiniScript`, then close the audio device and
the window.  Restart is that cycle without its last two steps, run again.  The
work is in making "as it was at launch" true, which means finding every piece
of process-wide state a script can affect.  That inventory is below, and it is
the part of this design most likely to be wrong; additions welcome.

## Teardown, shared with exit

Restart is two steps: a **warm teardown**, then boot.  The teardown is one host
function, `Teardown(bool warm)`, and it is also how the host leaves on every
other path: the script calling `exit`, finishing, failing, or the window
closing.  A full teardown (`warm` false) is the same sequence plus closing the
audio device and the window.  So:

- every exit is a clean one -- every resource unloaded, every mount flushed --
  which some developers will want as a matter of hygiene, and which they get
  without asking;
- restart's teardown is not a rarely-run path.  It runs, in all but its last
  two steps, every time anything exits, so it is tested constantly; and a
  debug build can check `resourceCounts` is all zeros after every teardown,
  which catches a hole in the resource registry the first time it appears.

`main()` already ends with a small version of this (`CleanupMiniScript`, then
`CloseAudioDevice` and `CloseWindow`); `Teardown` replaces it.

There is no `teardown` intrinsic.  A script cannot call one and go on running,
since teardown ends the VM that called it, so a full one would be `exit` and a
warm one would leave an empty window with nothing to run.  Scripts see `exit`
and `restart`, and both lead here.

## The restart sequence

Steps 1-6 are `Teardown(true)`, the warm one; `Teardown(false)` does them and
then closes the audio device and the window.  Steps 7 and 8 are the boot.

1. **Close the frame.**  The script may have stopped anywhere: inside
   `BeginDrawing`, a texture mode, a scissor, shader or blend mode, a 2D/3D
   camera.  End whatever is open (rlgl knows; `drawingActive` in
   `RaylibTypes.cpp` tracks the outermost) and flush the batch, so teardown
   starts from a clean GL state.
2. **Drop every VM.**  The main interpreter, every child (`g_activeChild` and
   any handle still rooted in `InterpModule.cpp`), and the trusted interpreter
   (`g_trusted`).  After this, no script code runs until step 8.
3. **Unload every resource.**  See "Resources" below.  Before the collector
   runs, so no finalizer touches a live GPU object.
4. **Reset host-side state**, per the inventory below.
5. **Collect.**  A full GC.  Everything the old world held is unreachable now.
   Before unmounting: an `OpenFile` the script never closed flushes its
   writes in its destructor, which needs the disk still mounted.
6. **Unmount.**  `fs::CloseAllMounts`, which flushes writable disks.
7. **Remount.**  `MountDisksAtBoot` as at launch: `/hw`, `/sys`, and the user
   disks from prefs and the command line.  A mount the old script made itself
   (`file.mountAppData`) is gone; the new run makes it again if it wants it.
8. **Boot.**  A new `Interpreter`, `scriptState = LOADING`, `main.ms` read
   again from its path (on web, the fetched source is reused), and the loop
   carries on as at launch.

## Resources

Every raylib resource a script holds is a `ResourceHeader` box
(`RaylibTypes.cpp`).  Today the host finds a box only through its finalizer,
so a box the script never unloaded and never flagged `autoUnload` is simply
deleted when collected: its GPU or audio object leaks.  Harmless at exit, when
the process goes with it; not after a restart, which would leak a game's worth
of textures every round.

So: **a registry of live boxes.**  An intrusive doubly linked list through
`ResourceHeader`, joined in `WrapResourceBox`, left wherever a box stops being
live (an explicit `Unload*`, `UnloadPending`, `DeleteResourceBox`).  Restart
walks it and unloads every box still live, as `UnloadPending` does, then marks
it dead, so its later finalizer only frees the box.  `MarkBorrowed` resources
(raylib's own, such as the default font) are not ours and are skipped.

A box collected while still loaded, and not flagged `autoUnload`, cannot be
unloaded by its finalizer (raylib may still be using what it holds), so it is
marked `orphaned` and kept in the list rather than deleted; restart unloads it
and then frees the box.  Without this, an intermediate such as the image in
`LoadTextureFromImage(GenImageColor(...))` would leak on every restart.

The resource counters (`rcTexture` and the rest, which `resourceCounts`
reports) should read zero after this, which makes them the natural test.

The generation counters (`graphicsGeneration`, `audioGeneration`) do not change:
the GL context and audio device are the same ones, and everything from the old
generation has been unloaded explicitly.

Also in this step: `musicMemory()` buffers (freed with their Music), the
active `rlRenderBatch` (`RLgl.cpp`, `activeRenderBatch`), and an automation
event list being recorded (`RCore.cpp`).

## Host maps

The host hands scripts a number of maps: the `raylib`, `file`, `http`,
`physicsCore` and plugin modules, the file handle class, the `Interp` class,
the resource classes in `RaylibTypes.cpp` (`raylib.Image` and the rest),
`RawData` and `Matrix`.  Today each is built once, wrapped, made a permanent GC
root, and shared by every VM in the process.  So a script can change them for
everyone -- before the latch, anything; after it, the ones not frozen
(`RawData` and `Matrix` deliberately) -- and the latch itself changes `file`,
removing `mountAppData`, `unmount`, `mountDropped` and `clearDroppedFiles`.

Restart does not try to put them back.  They become **per-program values**,
so they are thrown out with the program and built new for the next one, and
restart has nothing to do for them at all.

MiniScript2 already has the mechanism, and already uses it for exactly this
problem: `PerProgram` (`MiniScript2/cs/PerProgram.cs`).  A `PerProgram` is
declared once with a builder; the first time a program asks for its value, the
builder runs and the result is stored in that program's `Globals`, where it
lives and dies with the program.  The core type maps (`list`, `string`, `map`,
...) work this way (`CoreIntrinsics.cs`, "Each program's own type maps"): a
template built once and never handed to a script, and a shallow copy of it
per program.

The host maps follow the same pattern:

- **Intrinsics are created once**, at init, as now.  An intrinsic is code: a
  native function, its parameter list, its funcref.  No script can change
  one, so keeping them across a restart keeps nothing a script did.  (Creating
  them again would not work anyway: MiniScript2's intrinsic registry is
  process-wide, and every `Intrinsic::Create` adds one more for good.)
- **Each map's contents are built once into a template**: a `ValueDict` the
  host keeps and never wraps or returns, so no script can reach it.
- **The intrinsic that returns the map** (`raylib`, `file`, `RawData`, ...)
  returns `pp.Get(ctx)`, whose builder makes a fresh map from the template,
  and registers it with `FreezeAtLatch`.
- **Code with no `Context`** -- the helpers that set `__isa` on a new
  resource handle, say -- uses `pp.Get()`, which finds the running VM.  An
  intrinsic always has one.
- **Nested maps:** the `raylib` module holds the resource classes.  Its
  builder must put the *same program's* class maps in, so `img isa
  raylib.Image` holds for an image that program loaded.  The resource classes
  are `PerProgram`s too, and the module's builder asks for them through
  `GetFor` on the same `Globals` it is building for -- not through `Get()`,
  since the program being built for need not be the one running.

What that buys besides restart:

- **VMs stop sharing host maps.**  A program that adds a method to `RawData`
  changes its own `RawData`, not the shell's or another child's.  In
  particular the trusted interpreter gets maps no other VM can reach, which
  lifts Mini Micro's rule that trusted code must never call a method on
  `RawData` or `Matrix` (they were off-limits because they were shared and
  unfrozen).
- **Short names come free.**  The `AddShortName` registry is process-wide and
  holds its maps forever; per-program maps would pile up in it.  `PerProgram`
  takes a display name and reports it through `Globals.PerProgramName`, so
  these maps stop using `AddShortName`.

Costs and edges:

- **A value that crosses VMs keeps its own program's class.**  A `Matrix`
  made in the parent fails `isa Matrix` in a child, whose `Matrix` is a
  different map.  The `list` and `string` maps already behave this way.  In
  Mini Micro's `lib/`, the checks that could see this are `isa Matrix` in
  `matrixUtil.ms` and `isa RawData` in `json.ms` and `grfon.ms`; none is
  known to receive a value from another VM, but this is the thing to watch
  for.
- **Building a map costs a copy per program**, and `raylib` has over a
  thousand entries.  It is built only for a program that asks, and a
  chained program (`loadKeepingGlobals`, as Mini Micro's shell runs things)
  keeps its parent's.
- **The freeze list must not dangle.**  `FreezeAtLatch` keeps maps built
  before the latch, to freeze them when it comes, and the list is not a GC
  root, because today every map on it is.  Per-program maps are not, so the
  list has to be marked (a mark callback, as `Intrinsic` does), or a VM
  disposed before the latch leaves a dead map on it.

## Inventory of process-wide state

Grouped by what restart does with it.  File references are to `src/`.

**Rebuilt** (a fresh one, as at launch)

| State | Where | Note |
|---|---|---|
| Main interpreter | `main.cpp` `interpreter` | |
| Script state, error, stack trace | `main.cpp` statics | back to `LOADING` |
| Child and trusted interpreters | `InterpModule.cpp` `g_activeChild`, `g_trusted` | |
| Host maps | see above | dropped with the program |
| `env` | `MoreIntrinsics.cpp` `envMapRef` | see below |
| `version` map | `MoreIntrinsics.cpp` `versionMapValue` | built from constants; rebuild for uniformity |
| Live resources | `RaylibTypes.cpp` | see above |
| Mounts | `FileSystem.cpp`, `UserDisks.cpp` | steps 5 and 7 |

**Reset** (cleared or set back to its initial value)

| State | Where |
|---|---|
| Sandbox latch and trusted flags: `latched`, `trustedRunning`, `hasTrusted`, `modal`; the freeze list | `Sandbox.cpp` |
| `importPathFrozen` | `MoreIntrinsics.cpp` |
| Import source caches, `importSourceCache` and `importMissingCache` | `MoreIntrinsics.cpp` |
| In-flight fetches: HTTP, import, run (abort, then clear) | `HttpModule.cpp`, `MoreIntrinsics.cpp` |
| Dropped-file queue and drop position | `UserDisks.cpp` |
| Deferred host write (flush first) | `FileSystem.cpp` |
| raylib callback bridge | `RCore.cpp`, `ResetRaylibCallbackBridge` (exists) |
| `scriptPollsWindowClose` | `RCore.cpp` |
| Plugins | `PluginsShutdown` / `PluginsInit`, or `PluginsReset` (exists) |
| `MS_SCRIPT_DIR` | `UpdateScriptDir(scriptPath)` |

**Kept**

| State | Why |
|---|---|
| Window and GL context | the point |
| Audio device | reopening it is slow and audible |
| `shellArgs` | the command line has not changed |
| Intrinsic registry | code, which no script can change; see "Host maps" |
| Profiler | it profiles the process |
| `PhysicsCore.cpp` `scratch` | a buffer; no script-visible state |

### env

`env` writes go to the process environment too (`setEnvVar` calls `setenv`),
so after one run the environment holds whatever the script set -- `main.ms`
sets `MS_IMPORT_PATH`, for one.  Rebuilding `env` from `environ` would carry
that into the next run.  So snapshot the environment at launch, before any
script runs, and restore it: both the process environment and the map.

### raylib's own settings

Things a script can set through raylib that outlive it, back to what the host
gives a fresh script:

- frame pacing: `SetFrameRateTarget(kDefaultTargetFPS)` (as `main()` does)
- input: `SetExitKey(KEY_ESCAPE)`, `ShowCursor`, `EnableCursor`,
  `SetMouseCursor(MOUSE_CURSOR_DEFAULT)`, `SetMouseOffset(0, 0)`,
  `SetMouseScale(1, 1)`, `SetGesturesEnabled` (all)
- audio: `SetMasterVolume(1)`, `SetAudioStreamBufferSizeDefault` (raylib's)
- logging: `SetTraceLogLevel` (raylib's default)
- drawing: `SetShapesTexture` (raylib's default), `SetTextLineSpacing`,
  rlgl state -- blend mode, culling, depth test, line width
- window: title, icon, opacity and state flags; see "Decided"

This is the one hand-kept list in the design.  It belongs beside the bindings,
so that adding a binding for a new setter is the moment to add its reset.

### Booting into an open window

`main.ms` will call `InitWindow` and `InitAudioDevice` again.  The bindings
should check rather than rely on raylib: with a window already open,
`InitWindow` changes nothing about the window (size and position included)
except to set the title and apply any `SetConfigFlags` the script made before
it (held as pending flags while the window is open); likewise
`InitAudioDevice` returns if the device is already ready.

A script's own `CloseWindow` stays real.  A script that closes the window and
then restarts opens a new one, at the default position, as at launch.

## Testing

A boot script that, on its first run, does one of everything: loads textures
(some unloaded, some `autoUnload`, some neither), a render texture left bound,
a playing sound and music stream, a child `Interp`, a trusted interpreter,
`file.mountAppData`, an added key on `RawData`, `SetTargetFPS(10)`,
`SetExitKey(0)`, `HideCursor`, `env.FOO = "bar"`, a pending `http.post` --
then moves and resizes the window, writes a marker file, and calls `restart`.
The second run checks the resource counters are zero, the window kept its
place, and each of the rest is back to its launch value; then it exits.
Run it under the address sanitizer once, and in a loop of a hundred restarts
watching memory.  (Done: `tests/restart_window.ms`, four runs, 78 checks.
Not yet done: the sanitizer and the hundred-restart soak; music, http and
`mountAppData` are not in the test.)

## Details the implementation added

- `Interp.restartRequested`: true after a child calls `restart` (as well as
  `exitRequested`), so a host program like Mini Micro can restart on its
  behalf.  A child's `restart` restarts nothing by itself.
- The trusted interpreter's `env` is a copy of a template built once, so a
  trusted interpreter per run does not register new intrinsics each time.
- `file`'s latch-time removals (`unmount` and the rest) are the file
  HostMap's `beforeFreeze`, so each program's copy loses them at its own
  freeze and the template keeps them.
- Values made by one VM carry that program's classes: a `RawData` a child
  hands its parent `isa` the child's `RawData`, not the parent's.  Short
  names (`RawData`, `file`) display per program, through `PerProgram`.

## Decided

- **The name is `restart`.**  A program that defines its own `restart` can
  still reach this one as `intrinsics.restart`.
- **Window settings.**  Keep what the *user* controls: size, position,
  monitor, fullscreen, minimized or maximized.  Reset what only the script
  controls -- title, icon, opacity, and the state flags (resizable,
  undecorated, topmost, always-run, hidden) -- so the new run sets them
  again as it did the first time.
- **A restart while a trusted dialog is up** drops the dialog with the rest
  of the trusted interpreter.
- **Between runs the last frame stays up.**  Nothing draws until the new
  `main.ms` does, so the screen holds still rather than flashing.
