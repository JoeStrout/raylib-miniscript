//
//  InterpModule.h
//  raylib-miniscript
//
//  The `Interp` class: a MiniScript-visible handle on a second Interpreter,
//  which a script can seed, feed source to, run in time slices, and stop.
//  See notes/HOSTING_MS.md.
//

#ifndef INTERPMODULE_H
#define INTERPMODULE_H

#include "miniscript.h"

/// Register the `Interp` class into the MiniScript environment.  A host that
/// does not call this sees no new globals, so an embedder with no use for child
/// interpreters simply leaves it out.  raylib-miniscript itself calls it unless
/// the build sets MS_ENABLE_INTERP=OFF, so that an application written entirely
/// in MiniScript (a shell running user programs, say) can be built on `Interp`
/// with the stock binary.
///
/// Note that this module needs no cooperation from the rest of the host.  In
/// particular `exit` needs no special case: the request is recorded on the VM
/// that made it (VM::RequestExit), so a child's `exit` ends the child and is
/// visible to its driver as `p.exitRequested`, while the process only shuts
/// down when the root interpreter's own VM asks for it.
void AddInterpIntrinsics();

/// The trusted interpreter (Interp.createTrusted; see "A trusted interpreter"
/// in notes/SANDBOXING.md).  True once one exists.
bool HasTrustedInterpreter();

/// Give the trusted interpreter its time slice, with its privilege in force.
/// The host calls this just before each frame is presented, so that whatever
/// the trusted interpreter draws is on top of everything else -- whoever calls
/// EndDrawing.  A no-op without one, and when re-entered (its own EndDrawing,
/// or a child it drives, calling back here).
void StepTrustedInterpreter();

/// True when StepTrustedInterpreter would run something: there is a trusted
/// interpreter, it has not finished, and it is not already mid-slice.
bool TrustedWantsSlice();

/// True while the trusted interpreter's slice is running, at any depth --
/// including inside an untrusted child it is driving.
bool TrustedSliceInProgress();

/// The trusted interpreter's private `env` map if `context` is running on the
/// trusted interpreter; null otherwise.  The `env` intrinsic answers with this,
/// so the trusted interpreter never sees the process-wide env map, which every
/// other VM can write.
MiniScript::Value TrustedEnvFor(MiniScript::Context& context);

/// Called once, as the trusted interpreter's `env` is built, to add whatever
/// else the host wants it to know -- the user's folders, say.  A hook rather
/// than a call into HostPaths, so this module stays free of it (interp_tests
/// links it without one).  Values must be data: nothing another VM can reach.
void SetTrustedEnvProvider(void (*provider)(MiniScript::ValueDict& env));

namespace MiniScript {
// `restart` records its request here, keyed by the calling VM (its storage
// pointer, as `(void*)&context.vm` or `(void*)interp.vm()` gives it); `exit`
// clears it.  RestartRequested: whether interp has stopped because of one.
void NoteRestartRequest(void* vm);
void ForgetRestartRequest(void* vm);
bool RestartRequested(Interpreter& interp);
}

// Drop the trusted interpreter, and forget every restart request.  For tearing
// down a run (notes/RESTART.md), once nothing is running.
void TeardownInterpreters();

#endif // INTERPMODULE_H
