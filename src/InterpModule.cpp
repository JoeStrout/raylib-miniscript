//
//  InterpModule.cpp
//  raylib-miniscript
//
//  Step 2 of notes/HOSTING_MS.md: the `Interp` class -- a MiniScript-visible
//  handle on a second Interpreter, which a script can seed, feed source to,
//  run in time slices, and stop.  A shell that runs user programs is built on
//  this; see that note for why an `eval` intrinsic is not enough.  It also
//  provides the trusted interpreter (see notes/SANDBOXING.md).
//
//  Nothing here is registered unless the host calls AddInterpIntrinsics(), so a
//  host with no use for child interpreters sees no new globals.  This host does
//  call it (unless built with MS_ENABLE_INTERP=OFF), so that an application
//  written entirely in MiniScript can use it with the stock binary.
//
//  This file deliberately depends on nothing but MiniScript (and Sandbox.cpp,
//  which depends on nothing else either) -- no raylib, none of the rest of
//  src/ -- so that tests/interp_tests.cpp can exercise it.
//

#include "InterpModule.h"
#include "Sandbox.h"
#include "HostMap.h"
#include "miniscript.h"
#include "StringUtils.g.h"	// SummarizeMap
#include "macros.h"
#include <stdio.h>
#include <vector>
#include <set>

namespace MiniScript {

static const Value& kHandle() { static Value v("_handle"); return v; }

//--------------------------------------------------------------------------------
// InterpHandle: the C++ side of an Interp instance
//--------------------------------------------------------------------------------

// A child interpreter plus the small amount of state the host keeps for it.
//
// Two things here are not obvious:
//
// GC.  The child's VM registers its own mark callback (VM.cs:279), so the
// child's stack and globals are roots by construction.  What is *not* covered
// is the handful of Values the Interpreter itself holds outside the VM --
// `Error` (and the stack-trace list hanging off it) and `lastImplicitResult`.
// Nothing in the runtime marks those, and both are exactly what a shell reads
// *after* a slice, with parent code (and therefore allocation, and therefore
// collection) in between.  So the handle registers a mark callback of its own.
//
// Output.  TextOutputMethod is a bare function pointer with no user data, so
// the delegates cannot know which handle they belong to.  They don't have to:
// output only ever happens while we are running a child, and ActiveChild is set
// for exactly that window.
//
// Lifetime.  An instance's `_handle` is an opaque MiniScript handle that owns
// this object, so script can neither forge one nor point it anywhere else, and
// an Interp dropped without `dispose` is freed when the handle is collected.
// `dispose` cannot delete it -- the handle still owns it, and copies of the
// instance map may still hold that handle -- so it tears the child down early
// and marks it disposed instead.  While a child is running, its handle is a GC
// root (see ActiveChild), since nothing else stops the child's own code from
// dropping the last reference to it mid-run.
struct InterpHandle {
	Interpreter interp;
	String outBuf;			// drained by takeOutput
	Value handle;			// the handle that owns us; not itself a root
	int running = 0;		// ActiveChild nesting depth
	bool replRun = false;	// the current run came from replLine, not a load
	bool summarizeMaps = false;	// replLine's summarizeMaps, for the run it started

	// Set by script (standardOutput= and so on); null means the default:
	// buffer for takeOutput, or for errors, nothing.
	Value standardOutput;
	Value errorOutput;
	Value implicitOutput;
	bool disposed = false;

	// The trusted interpreter only (see "The trusted interpreter" below).
	bool trusted = false;
	Value envMap;					// its private `env`
	std::vector<String> inbox;		// posted to it; drained by env.takeMessages
	std::vector<String> outbox;		// posted by it; drained by takeMessages

	InterpHandle();
	~InterpHandle();
	void Dispose();

	static void MarkRoots(void* userData) {
		InterpHandle* h = (InterpHandle*)userData;
		GCManager::Mark(h->envMap);
		GCManager::Mark(h->standardOutput);
		GCManager::Mark(h->errorOutput);
		GCManager::Mark(h->implicitOutput);
		if (IsNull(h->interp)) return;
		GCManager::Mark(h->interp.Error());
		GCManager::Mark(h->interp.lastImplicitResult());
	}
};

InterpHandle::InterpHandle() {
	GCManager::RegisterMarkCallback(MarkRoots, this);
}

InterpHandle::~InterpHandle() {
	Dispose();
}

// Release the child interpreter and its VM.  Idempotent.
void InterpHandle::Dispose() {
	if (disposed) return;
	disposed = true;
	GCManager::UnregisterMarkCallback(MarkRoots, this);
	interp = Interpreter();
	outBuf = nullptr;
	standardOutput = errorOutput = implicitOutput = Value::Null;
}

// The finalizer of every Interp handle.  It is also how a `_handle` is known to
// be one of ours: any other handle (a file, a RawData, a raylib resource) has a
// different finalizer, and must never be read as an InterpHandle.
static void FinalizeInterp(void* p) {
	delete (InterpHandle*)p;
}

// The InterpHandle behind an instance map's `_handle`, disposed or not; null if
// it has no Interp handle.
static InterpHandle* HandleOf(Value self) {
	if (self.Type() != ValueType::Map) return nullptr;
	Value handleVal = self.GetDict().Lookup(kHandle(), Value::Null);
	if (!handleVal.IsHandle()) return nullptr;
	if (GCManager::GetHandle(handleVal).Callback != FinalizeInterp) return nullptr;
	return (InterpHandle*)handleVal.HandlePtr();
}

// The guard of the child we are currently running, or null.  This exists only
// for the output delegates, which are bare function pointers with no user data
// and so have no other way to know whose output they are carrying, or whom to
// hand it to.  Nothing else should reach for it: anything holding a Context can
// ask who is running, and anything holding a handle already knows.  Saved and
// restored, so a child that drives a child of its own nests correctly.
struct ActiveChild;
static ActiveChild* g_active = nullptr;

//
// It is also where privilege is decided.  Every slice of every child runs
// inside one of these, and the TrustScope it carries is true only for the
// trusted interpreter: so an untrusted child that the trusted interpreter
// creates and drives runs sandboxed, and the trusted interpreter's privilege
// returns when that child's slice ends -- exceptions included.
//
// It also remembers who is running the child -- the VM waiting in replLine,
// runUntilDone or load, and whether that code is trusted -- so that an output
// callback can be run as that caller (see SendToCallback).  The caller is null
// where no script asked: the host's own slice of the trusted interpreter.
struct ActiveChild {
	InterpHandle* h;
	ActiveChild* prev;
	VMStorage* caller;
	bool callerTrusted;			// (declared before trust, so read before it applies)
	sandbox::TrustScope trust;
	ActiveChild(InterpHandle* h, VMStorage* caller)
		: h(h), prev(g_active), caller(caller),
		  callerTrusted(sandbox::IsTrustedRunning()), trust(h->trusted) {
		g_active = this;
		if (h->running++ == 0) GCManager::AddRoot(h->handle);
	}
	~ActiveChild() {
		g_active = prev;
		if (--h->running == 0) GCManager::RemoveRoot(h->handle);
	}
};

//--------------------------------------------------------------------------------
// Output delegates
//--------------------------------------------------------------------------------

// Hand a piece of a child's output to the callback its caller set, and return
// true; or return false if there is no callback to call.  The callback runs
// right away (so output stays in step with everything else the child does), on
// the caller's VM, re-entrantly -- as RCore's raylib callbacks do -- and as the
// caller: outside this child's guard, so output from the callback itself goes
// wherever the caller's would, and with the caller's privilege, not the child's.
// An error in it is the caller's error, raised on the caller's run.
static bool SendToCallback(Value callback, String s, Boolean lineBreak) {
	ActiveChild* g = g_active;
	if (g == nullptr || g->caller == nullptr || callback.IsNull()) return false;
	List<Value> args;
	args.Add(Value(s));
	args.Add(lineBreak ? Value::one : Value::zero);
	g_active = g->prev;
	{
		sandbox::TrustScope asCaller(g->callerTrusted);
		g->caller->RunFunction(callback, args);
	}
	g_active = g;
	return true;
}

// What the child prints: to standardOutput if set, else buffered for
// takeOutput, so a host that sets no callback still sees it.
static void BufferOut(String s, Boolean lineBreak) {
	g_active->h->outBuf = g_active->h->outBuf + s + (lineBreak ? String("\n") : String(""));
}

static void CaptureOut(String s, Boolean lineBreak) {
	if (g_active == nullptr) return;
	if (SendToCallback(g_active->h->standardOutput, s, lineBreak)) return;
	BufferOut(s, lineBreak);
}

// The result of a REPL command that ends in a bare expression, formatted.  Only
// replLine can produce this: a loaded program is compiled and run rather than
// fed to REPL(), so one that happens to end in an expression has no result.
// When the shell asked for it (summarizeMaps; it does so for a bare `import`),
// a non-empty map result is summarized rather than shown in full.  It goes to
// implicitOutput if set, else to the buffer, like print.
static void CaptureImplicit(String s, Boolean lineBreak) {
	if (g_active == nullptr) return;
	InterpHandle* h = g_active->h;
	if (h->summarizeMaps) {
		Value result = h->interp.lastImplicitResult();
		if (result.IsMap() && result.MapCount() > 0) s = StringUtils::SummarizeMap(result);
	}
	if (SendToCallback(h->implicitOutput, s, lineBreak)) return;
	BufferOut(s, lineBreak);
}

// Errors go to errorOutput if set, and otherwise nowhere: they are not
// buffered.  The Interpreter keeps the error as a Value (`Error`), with the
// stack trace hanging off it, until the next line or run clears it -- which is
// a better source for a shell than a formatted string, so `error` and
// `stackTrace` below read that.  Swallowing here just keeps a child's error off
// the host's stdout, where nobody asked for it.
static void CaptureErr(String s, Boolean lineBreak) {
	if (g_active == nullptr) return;
	SendToCallback(g_active->h->errorOutput, s, lineBreak);
}

//--------------------------------------------------------------------------------
// Interp instances
//--------------------------------------------------------------------------------

// The three output callbacks -- standardOutput, errorOutput, implicitOutput --
// are each a getter and a setter (`p.standardOutput = @f`), alike but for which
// field they touch; so they are one template, instantiated three times.
static const char* kOutputNames[] = {"standardOutput", "errorOutput", "implicitOutput"};

static Value& OutputField(InterpHandle* h, int which) {
	if (which == 0) return h->standardOutput;
	if (which == 1) return h->errorOutput;
	return h->implicitOutput;
}

static bool RefuseForTrusted(InterpHandle* h, const char* what, bool afterLatchOnly, Value* outErr);
static InterpHandle* GetHandle(Context context, Value* outErr);

template <int which>
static IntrinsicResult GetOutputCallback(Context context, IntrinsicResult) {
	Value err;
	InterpHandle* h = GetHandle(context, &err);
	if (h == nullptr) return IntrinsicResult(err);
	return IntrinsicResult(OutputField(h, which));
}

// The trusted interpreter takes no callback: its output would run someone
// else's code, at whichever privilege, and it has nobody waiting on it anyway.
template <int which>
static IntrinsicResult SetOutputCallback(Context context, IntrinsicResult) {
	Value err;
	InterpHandle* h = GetHandle(context, &err);
	if (h == nullptr) return IntrinsicResult(err);
	if (RefuseForTrusted(h, kOutputNames[which], /*afterLatchOnly*/ false, &err)) return IntrinsicResult(err);
	Value callback = context.GetArg(1);
	if (!callback.IsNull() && callback.Type() != ValueType::Function) {
		return IntrinsicResult(ErrorTypes::RuntimeError(String(kOutputNames[which]) + " must be a function or null"));
	}
	OutputField(h, which) = callback;
	return IntrinsicResult::Null;
}

static InterpHandle* GetHandle(Context context, Value* outErr) {
	Value self = context.GetArg(0);
	if (self.Type() != ValueType::Map) {
		*outErr = ErrorTypes::RuntimeError("Interp required for self parameter");
		return nullptr;
	}
	InterpHandle* h = HandleOf(self);
	if (h == nullptr || h->disposed) {
		*outErr = ErrorTypes::RuntimeError("Interp has been disposed");
		return nullptr;
	}
	return h;
}

// Point a child's output at our capture buffers.
//
// Seeding used to need a bootstrap step here as well: globals lived in a VarMap
// that only a compile created, so a host had to run REPL("") before it could
// call SetGlobalValue.  Globals are now a namespace the Interpreter owns and
// creates on demand (Interpreter.GetGlobals), so seeding works on a child that
// has never compiled anything, and nothing but the delegates is left to do.
static void Bootstrap(InterpHandle* h) {
	h->interp.set_standardOutput(&CaptureOut);
	h->interp.set_implicitOutput(&CaptureImplicit);
	h->interp.set_errorOutput(&CaptureErr);
}

// Compile source as a program, ready to run on the next runUntilDone.
//
// There is no program-vs-REPL split in where globals live: they are a namespace
// the Interpreter owns, which every compiled @main resolves against, so "run a
// program, it ends, you type at the prompt and its globals are still there"
// holds by construction.  What the two loads differ in is only whether that
// namespace is replaced: Reset builds a fresh one, and ResetPreservingGlobals
// is the same thing with the namespace carried over (and the outgoing program
// stopped, which matters if it was still running).
//
// Compiling here rather than at the first runUntilDone is what lets a load
// report a compile error: it lands in `error` before the caller has run
// anything, which is what a shell wants to print instead of starting a program
// that cannot run.  A failed compile leaves no VM, so the child reads as done.
static void LoadSource(InterpHandle* h, VMStorage* caller, String source, bool freshGlobals) {
	ActiveChild guard(h, caller);
	h->replRun = false;
	if (freshGlobals) {
		h->interp.Reset(source);
		h->interp.Compile();
	} else {
		h->interp.ResetPreservingGlobals(source);	// compiles, too
	}
}

// Copy every global of `src` into the child.
//
// This used to have to reach past the map it was handed: globals were a VarMap
// viewing a VM's registers, whose hash table held only the names that had been
// gathered out of them, so iterating it missed every global running code had
// assigned.  A globals map is now a complete view of the Globals table behind
// it -- every global is a slot, and iteration walks exactly the bound ones --
// so plain map iteration sees all of them, and reading the source cannot
// disturb it.
//
// The destination side needs no VM either: Interpreter.GetGlobals() creates the
// child's namespace if this is its first use, so a child can be seeded before
// it has been given any source.
static int SeedGlobals(InterpHandle* h, Value src) {
	if (!src.IsMap()) return 0;
	Value dst = h->interp.GetGlobals().AsMap();
	if (!dst.IsMap()) return 0;

	int n = 0;
	for (int it = src.IterNext(-1); it != Value::MAP_ITER_DONE; it = src.IterNext(it)) {
		Value entry = src.IterEntry(it);
		Value k = entry.MapGet(Value("key"));
		if (!k.IsString()) continue;
		dst.MapSet(k, entry.MapGet(Value("value")));
		n++;
	}
	return n;
}

//--------------------------------------------------------------------------------
// The trusted interpreter
//--------------------------------------------------------------------------------
//
// At most one per process, created before the sandbox latch by
// Interp.createTrusted.  It runs with the host's file system access while the
// rest of the process is sandboxed, which is safe only because it shares no
// mutable object with any other VM and nothing can give it code after the
// latch.  Everything below exists to keep both of those true; see "A trusted
// interpreter" in notes/SANDBOXING.md for the reasoning.
//
// - Its globals start empty and can never be seeded or read: setGlobal,
//   getGlobal, globalMap, setGlobals and lastResult refuse a trusted handle
//   outright, since each would move a reference across.
// - load, loadKeepingGlobals, replLine, runUntilDone and stop refuse it after
//   the latch.  After the latch it is stepped by the host alone, just before
//   each frame is presented (StepTrustedInterpreter), never by script.
// - It cannot be disposed: its handle is rooted for the life of the process,
//   so g_trusted never dangles.
// - It talks to everyone else by string messages only: post / takeMessages
//   on its handle, env.post / env.takeMessages inside it.
// - Its `env` is a map of its own (TrustedEnvFor), not the process-wide one.

static InterpHandle* g_trusted = nullptr;

// Messages queued and not yet taken.  A bound, so a program that posts in a
// loop cannot grow the trusted interpreter's inbox without limit.
static const size_t kMaxQueuedMessages = 1024;

// How long the trusted interpreter may run per frame.  It ends its slice
// sooner by calling `yield`, which a frame loop does every frame; this only
// caps one that does not.
static const double kTrustedSliceSeconds = 0.1;

static bool IsTrustedHandle(InterpHandle* h) {
	return h != nullptr && h->trusted;
}

// Refuse `what` on the trusted interpreter's handle: always, or (when
// afterLatchOnly) once the sandbox has latched.  Returns true if refused, with
// *outErr set.
static bool RefuseForTrusted(InterpHandle* h, const char* what, bool afterLatchOnly, Value* outErr) {
	if (!IsTrustedHandle(h)) return false;
	if (afterLatchOnly && !sandbox::IsLatched()) return false;
	*outErr = ErrorTypes::RuntimeError(String(what) + (afterLatchOnly
		? String(" is not available on the trusted interpreter after the sandbox latch")
		: String(" is not available on the trusted interpreter")));
	return true;
}

static Value StringList(const std::vector<String>& strs) {
	ValueList list;
	for (size_t i = 0; i < strs.size(); i++) list.Add(Value(strs[i]));
	return DynamicList(list);
}

static void (*g_trustedEnvProvider)(ValueDict& env) = nullptr;

// The trusted interpreter's `env`.  Fresh, private, and holding only what it
// needs: its message functions, the `modal` flag, and what the host's provider
// adds.  These functions check that the trusted interpreter is the one running,
// so handing one to an untrusted child it created gains that child nothing.
//
// Built once, as a template that each trusted interpreter (one per run; see
// notes/RESTART.md) gets a copy of: the intrinsics in it are registered for
// the life of the process, so building it per run would add more every time.
static Value BuildTrustedEnvTemplate();

static Value BuildTrustedEnv() {
	static Value templateValue;
	if (templateValue.IsNull()) {
		templateValue = BuildTrustedEnvTemplate();
		GCManager::AddRoot(templateValue);
	}
	return templateValue.MapConcat(Value::Null);
}

static Value BuildTrustedEnvTemplate() {
	ValueDict env;
	Intrinsic f;
	// First, so the host's keys can never replace post, takeMessages or modal.
	if (g_trustedEnvProvider != nullptr) g_trustedEnvProvider(env);

	f = Intrinsic::Create("");
	f.AddParam("message", "");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = g_trusted;
		if (h == nullptr || !sandbox::IsTrustedRunning()) {
			return IntrinsicResult(ErrorTypes::RuntimeError("env.post: only the trusted interpreter can post this way"));
		}
		Value msg = context.GetArg(0);
		if (!msg.IsString()) {
			return IntrinsicResult(ErrorTypes::RuntimeError("env.post: message must be a string"));
		}
		if (h->outbox.size() >= kMaxQueuedMessages) return IntrinsicResult(Value::zero);
		h->outbox.push_back(msg.ToString());
		return IntrinsicResult(Value::one);
	});
	env.SetValue("post", WithNote(f,
		"send a string message to whoever holds this interpreter's handle, which "
		"reads it with takeMessages; returns false if too many are waiting"));

	f = Intrinsic::Create("");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = g_trusted;
		if (h == nullptr || !sandbox::IsTrustedRunning()) {
			return IntrinsicResult(ErrorTypes::RuntimeError("env.takeMessages: only the trusted interpreter can take messages this way"));
		}
		Value result = StringList(h->inbox);
		h->inbox.clear();
		return IntrinsicResult(result);
	});
	env.SetValue("takeMessages", WithNote(f,
		"return and clear the list of string messages posted to this interpreter"));

	env.SetValue("modal", Value::zero);
	return DynamicMap(env);
}

// After each slice: whether the trusted interpreter wants the input.  An
// interpreter that has stopped, for whatever reason, does not.
static void UpdateModal(InterpHandle* h) {
	bool modal = false;
	if (!h->disposed && !h->interp.Done() && h->envMap.IsMap()) {
		Value m = h->envMap.MapGet(Value("modal"));
		modal = m.IsNull() ? false : m.BoolValue();
	}
	sandbox::SetModal(modal);
}

//--------------------------------------------------------------------------------
// Restart requests
//--------------------------------------------------------------------------------

// Which VMs have called `restart` (MoreIntrinsics.cpp).  The request belongs to
// the VM that made it, as an exit request does, but a VM has no field for it,
// so it is kept here.  It stands only together with that VM's exit request:
// `exit` forgets it, and a VM reset (which clears the exit request) leaves an
// entry that RestartRequested then ignores.  So an entry can be stale, never
// wrong.
static std::set<void*> g_restartRequests;

void NoteRestartRequest(void* vm) { g_restartRequests.insert(vm); }
void ForgetRestartRequest(void* vm) { g_restartRequests.erase(vm); }

bool RestartRequested(Interpreter& interp) {
	if (IsNull(interp) || !interp.ExitRequested()) return false;
	return g_restartRequests.count((void*)interp.vm()) > 0;
}

//--------------------------------------------------------------------------------
// The Interp class
//--------------------------------------------------------------------------------

Value InterpClass();

static Value BuildInterpClass() {
	ValueDict interpClass;

	interpClass.SetValue(kHandle(), Value::Null);

	Intrinsic f;

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = new InterpHandle();
		h->interp = Interpreter::New();
		Bootstrap(h);

		h->handle = Value::NewHandle(h, FinalizeInterp);

		ValueDict inst;
		inst.SetValue(Value::magicIsA, InterpClass());
		inst.SetValue(kHandle(), h->handle);
		return IntrinsicResult(DynamicMap(inst));
	});
	// create a new child interpreter, with empty globals
	interpClass.SetValue("create", WithNote(f,
		"create a new child interpreter, with empty globals"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("source", "");
	f.AddParam("sourceName", "");
	f.set_Code(INTRINSIC_LAMBDA {
		if (sandbox::IsLatched()) {
			return IntrinsicResult(ErrorTypes::RuntimeError("Interp.createTrusted: only before the sandbox latch"));
		}
		if (g_trusted != nullptr) {
			return IntrinsicResult(ErrorTypes::RuntimeError("Interp.createTrusted: there is already a trusted interpreter"));
		}
		InterpHandle* h = new InterpHandle();
		h->interp = Interpreter::New();
		Bootstrap(h);
		h->trusted = true;
		h->interp.set_hostData(h);   // how TrustedEnvFor knows it
		h->envMap = BuildTrustedEnv();

		// Rooted for good: the trusted interpreter lives as long as the process,
		// whether or not anyone keeps its instance, and g_trusted must never
		// dangle.  (It cannot be disposed, either.)
		h->handle = Value::NewHandle(h, FinalizeInterp);
		GCManager::AddRoot(h->handle);
		g_trusted = h;
		sandbox::SetHasTrusted();

		h->interp.set_SourceFile(context.GetArg(2).ToString());
		LoadSource(h, nullptr, context.GetArg(1).ToString(), /*freshGlobals*/ true);

		ValueDict inst;
		inst.SetValue(Value::magicIsA, InterpClass());
		inst.SetValue(kHandle(), h->handle);
		return IntrinsicResult(DynamicMap(inst));
	});
	interpClass.SetValue("createTrusted", WithNote(f,
		"create the trusted interpreter: at most one per process, before the sandbox latch "
		"only.  It runs `source` with empty globals, unrestricted by the sandbox, and draws "
		"each frame just before it is presented.  Talk to it with post and takeMessages"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("message", "");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (!IsTrustedHandle(h)) {
			return IntrinsicResult(ErrorTypes::RuntimeError("post: only the trusted interpreter takes messages"));
		}
		Value msg = context.GetArg(1);
		if (!msg.IsString()) {
			return IntrinsicResult(ErrorTypes::RuntimeError("post: message must be a string"));
		}
		if (h->inbox.size() >= kMaxQueuedMessages) return IntrinsicResult(Value::zero);
		h->inbox.push_back(msg.ToString());
		return IntrinsicResult(Value::one);
	});
	interpClass.SetValue("post", WithNote(f,
		"send a string message to the trusted interpreter, which reads it with "
		"env.takeMessages; returns false if too many are waiting"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (!IsTrustedHandle(h)) {
			return IntrinsicResult(ErrorTypes::RuntimeError("takeMessages: only the trusted interpreter sends messages"));
		}
		Value result = StringList(h->outbox);
		h->outbox.clear();
		return IntrinsicResult(result);
	});
	interpClass.SetValue("takeMessages", WithNote(f,
		"return and clear the list of string messages the trusted interpreter has sent "
		"with env.post"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value self = context.GetArg(0);
		InterpHandle* h = HandleOf(self);
		if (h == nullptr) return IntrinsicResult::Null;
		Value err;
		if (RefuseForTrusted(h, "dispose", /*afterLatchOnly*/ false, &err)) return IntrinsicResult(err);
		// Any running child, not just the innermost: a grandchild's code can
		// reach its grandparent's instance as easily as its own.
		if (h->running > 0) {
			return IntrinsicResult(ErrorTypes::RuntimeError("cannot dispose an Interp while it is running"));
		}
		h->Dispose();
		self.MapSet(kHandle(), Value::Null);
		return IntrinsicResult::Null;
	});
	// release this interpreter and its VM
	interpClass.SetValue("dispose", WithNote(f,
		"release this interpreter and its VM (an error if it is currently running)"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("name", "");
	f.AddParam("value");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (RefuseForTrusted(h, "setGlobal", /*afterLatchOnly*/ false, &err)) return IntrinsicResult(err);
		h->interp.SetGlobalValue(context.GetArg(1).ToString(), context.GetArg(2));
		return IntrinsicResult::Null;
	});
	// set one global in the child
	interpClass.SetValue("setGlobal", WithNote(f,
		"set one global in the child"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("name", "");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (RefuseForTrusted(h, "getGlobal", /*afterLatchOnly*/ false, &err)) return IntrinsicResult(err);
		return IntrinsicResult(h->interp.GetGlobalValue(context.GetArg(1).ToString()));
	});
	// read one global back out of the child
	interpClass.SetValue("getGlobal", WithNote(f,
		"read one global back out of the child"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (RefuseForTrusted(h, "globalMap", /*afterLatchOnly*/ false, &err)) return IntrinsicResult(err);
		return IntrinsicResult(h->interp.GetGlobals().AsMap());
	});
	// the child's globals map itself (not a copy), e.g. for autocomplete
	interpClass.SetValue("globalMap", WithNote(f,
		"the child's globals map itself (not a copy); changes to it are changes to the "
		"child's globals"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("map");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (RefuseForTrusted(h, "setGlobals", /*afterLatchOnly*/ false, &err)) return IntrinsicResult(err);
		// The values are heap objects shared with the caller, not copies: a map
		// seeded this way is the *same* map, so library state is genuinely
		// shared.  Rebinding a name in the child, though, is the child's alone.
		return IntrinsicResult(Value(SeedGlobals(h, context.GetArg(1))));
	});
	// bulk-seed the child's globals from a map (typically the caller's `globals`);
	// returns the number of names copied
	interpClass.SetValue("setGlobals", WithNote(f,
		"bulk-seed the child's globals from a map (typically the caller's `globals`); returns "
		"the number of names copied"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("source", "");
	f.AddParam("sourceName", "");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (RefuseForTrusted(h, "load", /*afterLatchOnly*/ true, &err)) return IntrinsicResult(err);
		h->interp.set_SourceFile(context.GetArg(2).ToString());
		LoadSource(h, &context.vm, context.GetArg(1).ToString(), /*freshGlobals*/ true);
		return IntrinsicResult::Null;
	});
	// load and compile a program into the child, with empty globals; check
	// `error` for a compile error, and runUntilDone to run it
	interpClass.SetValue("load", WithNote(f,
		"load and compile a program into the child, with empty globals; sourceName is used "
		"in error messages.  Check `error` for a compile error, and runUntilDone to run it"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("source", "");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (RefuseForTrusted(h, "loadKeepingGlobals", /*afterLatchOnly*/ true, &err)) return IntrinsicResult(err);
		LoadSource(h, &context.vm, context.GetArg(1).ToString(), /*freshGlobals*/ false);
		return IntrinsicResult::Null;
	});
	// as load, but the child keeps the globals it already has
	interpClass.SetValue("loadKeepingGlobals", WithNote(f,
		"as load, but the child keeps the globals it already has"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("line", "");
	f.AddParam("seconds", 0.03);
	f.AddParam("summarizeMaps", Value::zero);
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (RefuseForTrusted(h, "replLine", /*afterLatchOnly*/ true, &err)) return IntrinsicResult(err);
		ActiveChild guard(h, &context.vm);
		h->replRun = true;
		h->summarizeMaps = context.GetArg(3).BoolValue();
		h->interp.REPL(context.GetArg(1).ToString(), context.GetArg(2).DoubleValue());
		return IntrinsicResult::Null;
	});
	// feed one REPL line to the child, and run it for up to `seconds`; if it is
	// not finished by then, keep calling runUntilDone.  With summarizeMaps, a
	// non-empty map result is output as a summary, not in full
	interpClass.SetValue("replLine", WithNote(f,
		"feed one REPL line to the child, and run it for up to `seconds`; if it is not "
		"finished by then, keep calling runUntilDone.  With `summarizeMaps`, a non-empty "
		"map result is output as a summary, not in full"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		return IntrinsicResult(h->interp.NeedMoreInput() ? Value::one : Value::zero);
	});
	// true when the last replLine left a block open
	interpClass.SetValue("needMoreInput", WithNote(f,
		"true when the last replLine left a block open"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("seconds", 0.03);
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (RefuseForTrusted(h, "runUntilDone", /*afterLatchOnly*/ true, &err)) return IntrinsicResult(err);
		double seconds = context.GetArg(1).DoubleValue();
		ActiveChild guard(h, &context.vm);
		// Both honor their time limit whatever the child is doing, so the
		// shell gets its frame back even from `while true; end while`.  A
		// line from replLine goes on with ContinueREPL, which captures the
		// result of a bare expression when the line ends -- not RunUntilDone,
		// which never captures, so a line slower than one slice lost it.
		if (h->replRun) h->interp.ContinueREPL(seconds);
		else h->interp.RunUntilDone(seconds, /*returnEarly*/ true);
		return IntrinsicResult(h->interp.Done() ? Value::one : Value::zero);
	});
	// run the child for up to `seconds`; returns true if it finished
	interpClass.SetValue("runUntilDone", WithNote(f,
		"run the child for up to `seconds`; returns true if it finished"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		// A loaded program is compiled at load, so the child is already
		// "running" (at the first instruction) before its first slice, and
		// this needs no state of its own to say so.
		return IntrinsicResult(h->interp.Done() ? Value::one : Value::zero);
	});
	// true when the child has nothing left to run
	interpClass.SetValue("done", WithNote(f,
		"true when the child has nothing left to run"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		return IntrinsicResult(h->interp.Running() ? Value::one : Value::zero);
	});
	// the inverse of done
	interpClass.SetValue("running", WithNote(f,
		"true while the child still has code to run (the inverse of done)"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (RefuseForTrusted(h, "stop", /*afterLatchOnly*/ true, &err)) return IntrinsicResult(err);
		h->interp.Stop();
		return IntrinsicResult::Null;
	});
	// interrupt the child (this is what ctrl-C is)
	interpClass.SetValue("stop", WithNote(f,
		"interrupt the child (like pressing ctrl-C)"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		// `exit` in a child is recorded on the child's own VM and goes no
		// further -- the host process is not the child's to end.  This is how a
		// shell tells a program that exited from one that reached its end;
		// both leave the child done.
		return IntrinsicResult(h->interp.ExitRequested() ? Value::one : Value::zero);
	});
	// true if the child called `exit`
	interpClass.SetValue("exitRequested", WithNote(f,
		"true if the child called `exit`"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		// Like exit, only a request: the child has stopped, and whether
		// anything restarts is up to whoever drives it.
		return IntrinsicResult(RestartRequested(h->interp) ? Value::one : Value::zero);
	});
	interpClass.SetValue("restartRequested", WithNote(f,
		"true if the child called `restart`; it has stopped, and restarting is up to you"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		return IntrinsicResult(Value(h->interp.ExitCode()));
	});
	// the result code the child passed to `exit`, or 0
	interpClass.SetValue("exitCode", WithNote(f,
		"the result code the child passed to `exit`, or 0"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		err = h->interp.Error();
		if (err.IsNull()) return IntrinsicResult::Null;
		return IntrinsicResult(Value(ErrorTypes::DescribeError(err)));
	});
	// the child's last error as a string, or null
	interpClass.SetValue("error", WithNote(f,
		"the child's last error as a string, or null"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		err = h->interp.Error();
		if (err.IsNull()) return IntrinsicResult::Null;
		// Runtime errors carry the trace they were raised with; compiler errors
		// have none, and answer null.
		Value trace = err.Stack();
		// The trusted interpreter's own list must not be handed out (nothing
		// of its heap may be); a copy of its strings is just as good.
		if (IsTrustedHandle(h) && trace.IsList()) {
			ValueList copy;
			for (int i = 0; i < trace.ListCount(); i++) copy.Add(Value(trace.ListGet(i).ToString()));
			return IntrinsicResult(DynamicList(copy));
		}
		return IntrinsicResult(trace);
	});
	// list of strings, captured where the error was raised
	interpClass.SetValue("stackTrace", WithNote(f,
		"stack trace of the child's last error, as a list of strings captured where the "
		"error was raised (null for a compile error, or if there is no error)"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (RefuseForTrusted(h, "lastResult", /*afterLatchOnly*/ false, &err)) return IntrinsicResult(err);
		return IntrinsicResult(h->interp.lastImplicitResult());
	});
	// value of the last bare expression a replLine evaluated (also in the child's `_`)
	interpClass.SetValue("lastResult", WithNote(f,
		"value of the last bare expression a replLine evaluated (also in the child's `_`)"));

	// The output callbacks: each called as f(s, lineBreak) the moment the child
	// produces that output, as the code that is running the child.  Unset (null),
	// print and REPL results go to takeOutput's buffer, and errors nowhere.
	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(&GetOutputCallback<0>);
	// function called as f(s, lineBreak) with whatever the child prints; null (the default) buffers it for takeOutput
	interpClass.SetValue("standardOutput", WithNote(f,
		"function called as f(s, lineBreak) with whatever the child prints; null (the default) "
		"buffers it for takeOutput"));
	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("value");
	f.set_Code(&SetOutputCallback<0>);
	// set standardOutput (p.standardOutput = @f)
	interpClass.SetValue("standardOutput=", WithNote(f,
		"set standardOutput (p.standardOutput = @f)"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(&GetOutputCallback<1>);
	// function called as f(s, lineBreak) with the child's error messages; null (the default) drops them (see error)
	interpClass.SetValue("errorOutput", WithNote(f,
		"function called as f(s, lineBreak) with the child's error messages; null (the default) "
		"drops them (see error)"));
	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("value");
	f.set_Code(&SetOutputCallback<1>);
	// set errorOutput (p.errorOutput = @f)
	interpClass.SetValue("errorOutput=", WithNote(f,
		"set errorOutput (p.errorOutput = @f)"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(&GetOutputCallback<2>);
	// function called as f(s, lineBreak) with the result of a REPL command, formatted; null (the default) buffers it for takeOutput
	interpClass.SetValue("implicitOutput", WithNote(f,
		"function called as f(s, lineBreak) with the result of a REPL command, formatted; null "
		"(the default) buffers it for takeOutput"));
	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("value");
	f.set_Code(&SetOutputCallback<2>);
	// set implicitOutput (p.implicitOutput = @f)
	interpClass.SetValue("implicitOutput=", WithNote(f,
		"set implicitOutput (p.implicitOutput = @f)"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		Value err;
		InterpHandle* h = GetHandle(context, &err);
		if (h == nullptr) return IntrinsicResult(err);
		if (h->outBuf.empty()) return IntrinsicResult::Null;
		String out = h->outBuf;
		h->outBuf = nullptr;
		return IntrinsicResult(Value(out));
	});
	// drain and clear whatever the child printed to stdout
	interpClass.SetValue("takeOutput", WithNote(f,
		"return and clear whatever the child has printed since the last call "
		"(null if nothing)"));

	return GCManager::NewMapFromDict(interpClass);
}

// Each program's own copy (see HostMap.h).
Value InterpClass() {
	static HostMap hostMap("Interp", BuildInterpClass);
	return hostMap.Get();
}

} // namespace MiniScript

//--------------------------------------------------------------------------------
// The trusted interpreter, host side
//--------------------------------------------------------------------------------

bool HasTrustedInterpreter() {
	return MiniScript::g_trusted != nullptr && !MiniScript::g_trusted->disposed;
}

bool TrustedWantsSlice() {
	using namespace MiniScript;
	InterpHandle* h = g_trusted;
	return h != nullptr && !h->disposed && h->running == 0 && !h->interp.Done();
}

bool TrustedSliceInProgress() {
	return HasTrustedInterpreter() && MiniScript::g_trusted->running > 0;
}

void StepTrustedInterpreter() {
	using namespace MiniScript;
	InterpHandle* h = g_trusted;
	if (h == nullptr || h->disposed) return;
	// Not re-entrantly: its own EndDrawing, or a child it drives, lands here.
	if (h->running > 0) return;
	if (h->interp.Done()) { sandbox::SetModal(false); return; }

	bool hadError = !h->interp.Error().IsNull();
	{
		ActiveChild guard(h, nullptr); // carries the TrustScope(true)
		h->interp.RunUntilDone(kTrustedSliceSeconds, /*returnEarly*/ true);
	}
	// Its errors go nowhere else (SwallowErr), and nobody may run it to look,
	// so say so where the host developer will see it.
	Value err = h->interp.Error();
	if (!hadError && !err.IsNull()) {
		fprintf(stderr, "[trusted] %s\n", ErrorTypes::DescribeError(err).c_str());
	}
	UpdateModal(h);
}

void TeardownInterpreters() {
	using namespace MiniScript;
	// The trusted interpreter is the only one the host holds; every other is
	// owned by script values, and goes when they are collected.
	InterpHandle* h = g_trusted;
	g_trusted = nullptr;
	if (h != nullptr) {
		GCManager::RemoveRoot(h->handle);
		h->Dispose();
	}
	g_active = nullptr;
	g_restartRequests.clear();
}

void SetTrustedEnvProvider(void (*provider)(MiniScript::ValueDict& env)) {
	MiniScript::g_trustedEnvProvider = provider;
}

MiniScript::Value TrustedEnvFor(MiniScript::Context& context) {
	using namespace MiniScript;
	InterpHandle* h = g_trusted;
	if (h == nullptr || h->disposed) return Value::Null;
	Interpreter interp = context.GetInterpreter();
	if (IsNull(interp) || interp.hostData() != (object)h) return Value::Null;
	return h->envMap;
}

void AddInterpIntrinsics() {
	MiniScript::Intrinsic f = MiniScript::Intrinsic::Create("Interp");
	f.set_Code([](MiniScript::Context context, MiniScript::IntrinsicResult partialResult)
			-> MiniScript::IntrinsicResult {
		return MiniScript::IntrinsicResult(MiniScript::InterpClass());
	});
	SetNote(f,
		"Get the Interp class, for running code in a child interpreter");
}

//--------------------------------------------------------------------------------
// Two things this module does NOT do, both recorded in notes/HOSTING_MS.md
// under "Departures from this plan":
//
// - It does not work around the one MiniScript 2 rough edge it still runs into:
//   REPL capturing implicit output after a cut-short run, which affects
//   replLine.  The others are gone.  The Globals rework fixed SetGlobalValue
//   being REPL-only and Reset not clearing the REPL globals; with one namespace
//   for both modes, `load` became Reset(source) + Compile(), which reports
//   compile errors at load and honors SourceFile (REPL ignores it).
//
// - It does not address the raylib callback bridge
//   (ResetRaylibCallbackBridge, RCore.cpp:537), which is per-host rather than
//   per-interpreter, so a child and a parent that both install a raylib
//   callback share one slot.  A shell need not, but it is the open
//   question the note flags under "Intrinsic-side state".
//--------------------------------------------------------------------------------
