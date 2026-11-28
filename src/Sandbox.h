//
//  Sandbox.h
//  raylib-miniscript
//
//  The sandbox latch and the trusted interpreter's privilege, in one place that
//  depends on nothing but MiniScript -- so the file system layer, the bindings,
//  and the Interp class (which must build without raylib, for interp_tests) can
//  all ask the same questions.  See notes/SANDBOXING.md.
//
//  Two different questions, and callers must pick the right one:
//
//    IsLatched()     Has the host latched the sandbox?  True forever after
//                    file.enterSandbox.  Use it for things that happen *at*
//                    the latch, or that nobody may do after it -- trusted code
//                    included: freezing host maps, refusing script callbacks
//                    that raylib would later call from anywhere.
//
//    IsRestricted()  Must the code running *right now* stay inside the
//                    mounted disks?  Latched, and not inside the trusted
//                    interpreter's time slice.  Use it for path resolution and
//                    for anything that would hand out a real host path.
//
//  When in doubt, IsLatched: refusing trusted code something is a missing
//  feature, while granting untrusted code something is an escape.
//

#ifndef SANDBOX_H
#define SANDBOX_H

#include "miniscript.h"

namespace sandbox {

// One-way.  There is deliberately no way to clear it.
void Latch();
bool IsLatched();

// Latched, and not running trusted code.
bool IsRestricted();

// True only for the duration of the trusted interpreter's time slice (and not
// inside anything it runs on another VM's behalf).
bool IsTrustedRunning();

// Sets "trusted code is running" to `trusted` for the scope, restoring the
// previous value on the way out -- including on an exception -- so nested
// slices (a trusted VM driving an untrusted child, a raylib callback into some
// other VM) each see the right answer.  Every place that starts running script
// code must be inside one of these, with `false` unless it is the trusted
// interpreter's own slice.
class TrustScope {
public:
	explicit TrustScope(bool trusted);
	~TrustScope();
	TrustScope(const TrustScope&) = delete;
	TrustScope& operator=(const TrustScope&) = delete;
private:
	bool prev;
};

// Whether a trusted interpreter has been created.  Several refusals (custom
// frame control, automation-event playback) exist only to protect it, and
// apply only when there is one.
void SetHasTrusted();
bool HasTrusted();

// The trusted interpreter's `env.modal`, as of the end of its last slice.
void SetModal(bool modal);
bool IsModal();

// While the trusted interpreter is modal, input belongs to it: every other VM
// sees no keys, buttons, wheel, gestures, or drops.
bool InputBlocked();

// Host module and class maps (`file`, `raylib`, `FileHandle`...) are one Value
// shared by every VM in the process, so a script that replaces a member
// replaces it for all of them -- including a trusted interpreter, which must
// not run code a sandboxed one supplied.  Register each such map as it is
// built: it is frozen when the sandbox latches, or at once if it already has.
// Not at registration, because a host's boot script may extend these maps.
// Freezing is deep.
void FreezeAtLatch(const MiniScript::Value& map);

// Freeze everything registered so far.  Called when the sandbox latches.
void FreezeHostMaps();

} // namespace sandbox

#endif // SANDBOX_H
