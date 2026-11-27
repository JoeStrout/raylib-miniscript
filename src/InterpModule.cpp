//
//  InterpModule.cpp
//  raylib-miniscript
//
//  Step 2 of notes/HOSTING_MS.md: the `Interp` class -- a MiniScript-visible
//  handle on a second Interpreter, which a script can seed, feed source to,
//  run in time slices, and stop.  Mini Micro 2's shell is built on this; see
//  that note for why an `eval` intrinsic is not enough.
//
//  Nothing here is registered unless the host calls AddInterpIntrinsics(), so a
//  host with no use for child interpreters sees no new globals.  This host does
//  call it (unless built with MS_ENABLE_INTERP=OFF): Mini Micro 2 is the stock
//  binary plus a tree of MiniScript, and its shell needs Interp.
//
//  This file deliberately depends on nothing but MiniScript -- no raylib, none
//  of the rest of src/ -- so that tests/interp_tests.cpp can exercise it.
//

#include "InterpModule.h"
#include "MoreIntrinsics.h"
#include "miniscript.h"
#include "macros.h"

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
	bool disposed = false;

	InterpHandle();
	~InterpHandle();
	void Dispose();

	static void MarkRoots(void* userData) {
		InterpHandle* h = (InterpHandle*)userData;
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

// The child we are currently running, or null.  This exists only for the output
// delegates, which are bare function pointers with no user data and so have no
// other way to know whose output they are carrying.  Nothing else should reach
// for it: anything holding a Context can ask who is running, and anything
// holding a handle already knows.  Saved and restored, so a child that drives a
// child of its own nests correctly.
static InterpHandle* g_activeChild = nullptr;

struct ActiveChild {
	InterpHandle* h;
	InterpHandle* prev;
	ActiveChild(InterpHandle* h) : h(h), prev(g_activeChild) {
		g_activeChild = h;
		if (h->running++ == 0) GCManager::AddRoot(h->handle);
	}
	~ActiveChild() {
		g_activeChild = prev;
		if (--h->running == 0) GCManager::RemoveRoot(h->handle);
	}
};

//--------------------------------------------------------------------------------
// Output delegates
//--------------------------------------------------------------------------------

// Ordinary printing from a child usually never reaches here: the shell seeds
// the child with a MiniScript `print` that draws to the text display, and
// globals are consulted before the intrinsics table, so the shadow wins.  This
// buffer is for output from a program that did *not* shadow print -- visible
// via takeOutput rather than lost.
static void CaptureOut(String s, Boolean lineBreak) {
	if (g_activeChild == nullptr) return;
	g_activeChild->outBuf = g_activeChild->outBuf + s + (lineBreak ? String("\n") : String(""));
}

// REPL echo of a bare expression.  Only replLine can produce this: a loaded
// program is compiled and run rather than fed to REPL(), so one that happens to
// end in an expression does not echo it.
static void CaptureImplicit(String s, Boolean lineBreak) {
	if (g_activeChild == nullptr) return;
	CaptureOut(s, lineBreak);
}

// Errors are not buffered.  The Interpreter keeps the error as a Value
// (`Error`), with the stack trace hanging off it, until the next line or run
// clears it -- which is a better source for the shell than a formatted string,
// so `error` and `stackTrace` below read that instead.  Swallowing here just
// keeps a child's error off the host's stdout, where nobody asked for it.
static void SwallowErr(String, Boolean) {
}

//--------------------------------------------------------------------------------
// Interp instances
//--------------------------------------------------------------------------------

static InterpHandle* GetHandle(Context context) {
	Value self = context.GetArg(0);
	if (self.Type() != ValueType::Map) {
		context.vm.RaiseRuntimeError("Interp required for self parameter");
		return nullptr;
	}
	InterpHandle* h = HandleOf(self);
	if (h == nullptr || h->disposed) {
		context.vm.RaiseRuntimeError("Interp has been disposed");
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
	h->interp.set_errorOutput(&SwallowErr);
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
static void LoadSource(InterpHandle* h, String source, bool freshGlobals) {
	ActiveChild guard(h);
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
// The Interp class
//--------------------------------------------------------------------------------

const Value& InterpClass() {
	static ValueDict interpClass;
	static Value classValue;   // wrapped and GC-rooted at the end of the build
	if (!classValue.IsNull()) return classValue;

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
	f.set_Code(INTRINSIC_LAMBDA {
		Value self = context.GetArg(0);
		InterpHandle* h = HandleOf(self);
		if (h == nullptr) return IntrinsicResult::Null;
		// Any running child, not just the innermost: a grandchild's code can
		// reach its grandparent's instance as easily as its own.
		if (h->running > 0) {
			context.vm.RaiseRuntimeError("cannot dispose an Interp while it is running");
			return IntrinsicResult::Null;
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
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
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
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		return IntrinsicResult(h->interp.GetGlobalValue(context.GetArg(1).ToString()));
	});
	// read one global back out of the child
	interpClass.SetValue("getGlobal", WithNote(f,
		"read one global back out of the child"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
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
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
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
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		h->interp.set_SourceFile(context.GetArg(2).ToString());
		LoadSource(h, context.GetArg(1).ToString(), /*freshGlobals*/ true);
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
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		LoadSource(h, context.GetArg(1).ToString(), /*freshGlobals*/ false);
		return IntrinsicResult::Null;
	});
	// as load, but the child keeps the globals it already has
	interpClass.SetValue("loadKeepingGlobals", WithNote(f,
		"as load, but the child keeps the globals it already has"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("line", "");
	f.AddParam("seconds", 0.03);
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		ActiveChild guard(h);
		h->interp.REPL(context.GetArg(1).ToString(), context.GetArg(2).DoubleValue());
		return IntrinsicResult::Null;
	});
	// feed one REPL line to the child, and run it for up to `seconds`; if it is
	// not finished by then, keep calling runUntilDone
	interpClass.SetValue("replLine", WithNote(f,
		"feed one REPL line to the child, and run it for up to `seconds`; if it is not "
		"finished by then, keep calling runUntilDone"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		return IntrinsicResult(h->interp.NeedMoreInput() ? Value::one : Value::zero);
	});
	// true when the last replLine left a block open
	interpClass.SetValue("needMoreInput", WithNote(f,
		"true when the last replLine left a block open"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.AddParam("seconds", 0.03);
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		double seconds = context.GetArg(1).DoubleValue();
		ActiveChild guard(h);
		// RunUntilDone honors its time limit whatever the child is doing, so
		// the shell gets its frame back even from `while true; end while`.
		h->interp.RunUntilDone(seconds, /*returnEarly*/ true);
		return IntrinsicResult(h->interp.Done() ? Value::one : Value::zero);
	});
	// run the child for up to `seconds`; returns true if it finished
	interpClass.SetValue("runUntilDone", WithNote(f,
		"run the child for up to `seconds`; returns true if it finished"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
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
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		return IntrinsicResult(h->interp.Running() ? Value::one : Value::zero);
	});
	// the inverse of done
	interpClass.SetValue("running", WithNote(f,
		"true while the child still has code to run (the inverse of done)"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		h->interp.Stop();
		return IntrinsicResult::Null;
	});
	// interrupt the child (this is what ctrl-C is)
	interpClass.SetValue("stop", WithNote(f,
		"interrupt the child (like pressing ctrl-C)"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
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
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		return IntrinsicResult(Value(h->interp.ExitCode()));
	});
	// the result code the child passed to `exit`, or 0
	interpClass.SetValue("exitCode", WithNote(f,
		"the result code the child passed to `exit`, or 0"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		Value err = h->interp.Error();
		if (err.IsNull()) return IntrinsicResult::Null;
		return IntrinsicResult(Value(ErrorTypes::DescribeError(err)));
	});
	// the child's last error as a string, or null
	interpClass.SetValue("error", WithNote(f,
		"the child's last error as a string, or null"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		Value err = h->interp.Error();
		if (err.IsNull()) return IntrinsicResult::Null;
		// Runtime errors carry the trace they were raised with; compiler errors
		// have none, and answer null.
		return IntrinsicResult(err.Stack());
	});
	// list of strings, captured where the error was raised
	interpClass.SetValue("stackTrace", WithNote(f,
		"stack trace of the child's last error, as a list of strings captured where the "
		"error was raised (null for a compile error, or if there is no error)"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		return IntrinsicResult(h->interp.lastImplicitResult());
	});
	// value of the last bare expression a replLine evaluated, for REPL echo
	interpClass.SetValue("lastResult", WithNote(f,
		"value of the last bare expression a replLine evaluated, for REPL echo"));

	f = Intrinsic::Create("");
	f.AddParam("self");
	f.set_Code(INTRINSIC_LAMBDA {
		InterpHandle* h = GetHandle(context);
		if (h == nullptr) return IntrinsicResult::Null;
		if (h->outBuf.empty()) return IntrinsicResult::Null;
		String out = h->outBuf;
		h->outBuf = nullptr;
		return IntrinsicResult(Value(out));
	});
	// drain and clear whatever the child printed to stdout
	interpClass.SetValue("takeOutput", WithNote(f,
		"return and clear whatever the child has printed since the last call "
		"(null if nothing)"));

	classValue = GCManager::NewMapFromDict(interpClass);   // shares interpClass's storage
	GCManager::AddRoot(classValue);
	FreezeAtLatch(classValue);
	Intrinsic::AddShortName(classValue, String("Interp"));

	return classValue;
}

} // namespace MiniScript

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
//   callback share one slot.  Mini Micro 2's shell doesn't, but it is the open
//   question the note flags under "Intrinsic-side state".
//--------------------------------------------------------------------------------
