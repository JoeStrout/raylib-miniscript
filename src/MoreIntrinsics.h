//
//  MoreIntrinsics.h
//  raylib-miniscript
//
//  Additional intrinsics (import, exit, env, shellArgs, run) for the MiniScript environment.
//

#ifndef MOREINTRINSICS_H
#define MOREINTRINSICS_H

#include "miniscript.h"
#include <vector>

namespace MiniScript { struct Interpreter; }

/// Add the import, exit, env, shellArgs, and run intrinsics to the MiniScript environment.
/// Call after the interpreter is created.
void AddMoreIntrinsics();

/// Remember the list for the shellArgs intrinsic: the script path, then the
/// arguments following it on the command line (as in MiniScript 1).  Call
/// before the script runs; if never called, shellArgs is an empty list.
void SetShellArgs(const std::vector<MiniScript::String>& args);

/// Make version.platform report the given name, for a host running somewhere
/// the core can't identify (it says "Unknown").  Call before any script runs:
/// a VM takes its copy of the intrinsics when it loads its first program.
void SetVersionPlatform(MiniScript::String platform);

/// Update the MS_SCRIPT_DIR environment variable to the directory containing
/// the given file path.
void UpdateScriptDir(const char* path);

// Snapshot the import search directories, so that later writes to
// env.MS_IMPORT_PATH (or MS_EXE_DIR / MS_SCRIPT_DIR) cannot redirect `import`.
// Called when the sandbox latches; harmless and idempotent otherwise.
void FreezeImportPath();

// A host module or class map (`file`, `raylib`, `FileHandle`...) is one Value
// shared by every VM in the process, so a script that replaces a member
// replaces it for all of them -- including a trusted interpreter, which must
// not run code a sandboxed one supplied.  Register each such map as it is
// built: it is frozen when the sandbox latches, or at once if it already has.
// Not at registration, because a host's boot script may extend these maps
// (Soda adds file.loadImage).  Freezing is deep.  See SANDBOXING.md.
void FreezeAtLatch(const MiniScript::Value& map);

// Freeze everything registered so far.  Called when the sandbox latches.
void FreezeHostMaps();

/// Load new source code into the interpreter and run it: stops the current
/// program, then recompiles, preserving the current global variables.
void RunScriptSource(MiniScript::Interpreter interpreter, MiniScript::String source);

#endif // MOREINTRINSICS_H
