//
//  HostMap.h
//  raylib-miniscript
//
//  A map the host hands to scripts -- a module (`file`, `raylib`, `http`) or a
//  class (`RawData`, `Matrix`, `raylib.Image`) -- of which every program gets
//  its own copy.
//
//  These used to be one Value per process, built once and shared by every VM,
//  so whatever one script did to them (and the latch did to `file`) every
//  other script saw, for the life of the process.  Now each is a template,
//  built once and never handed to a script, plus a shallow copy per program,
//  made the first time that program asks and dropped with it.  So:
//
//    - a program that adds a method to RawData changes its own RawData only;
//    - the trusted interpreter has maps no other VM can reach;
//    - `restart` (notes/RESTART.md) has nothing to undo: the next program
//      simply gets fresh copies.
//
//  This is MiniScript2's PerProgram, which already does the same for the core
//  type maps (list, string, map...); HostMap adds the template, freezing at
//  the sandbox latch, and a hook for filling in per-program parts.
//
//  Depends only on MiniScript and Sandbox, so the test builds can use it.
//

#ifndef HOSTMAP_H
#define HOSTMAP_H

#include "miniscript.h"
#include "PerProgram.g.h"

class HostMap {
public:
	// buildTemplate: makes the template map, once, on first use.  It is then
	// frozen (deeply), so no script can reach it to change it, even through a
	// value nested inside it.
	//
	// complete: optional; called on each new copy, for the parts that must be
	// the same program's own rather than shared through the template (the
	// raylib module's class maps).
	//
	// freezeAtLatch: freeze each copy when the sandbox latches, or at once if
	// it already has.  beforeFreeze, if given, runs on the copy just before.
	typedef MiniScript::Value (*BuildFn)();
	typedef void (*CopyFn)(MiniScript::Value copy);

	HostMap(const char* displayName, BuildFn buildTemplate, CopyFn complete = nullptr,
		bool freezeAtLatch = true, CopyFn beforeFreeze = nullptr);

	// The running program's copy, made if it has none yet.  With no program
	// running, a fresh copy that nobody keeps.
	MiniScript::Value Get();

	// Build the template now, rather than on first use.  For a template built
	// from a host ValueDict filled at startup: the GC cannot see into one
	// until it is wrapped, so its contents must not wait for a script.
	void Prepare() { Template(); }

private:
	MiniScript::Value Template();
	MiniScript::Value MakeCopy();

	BuildFn buildTemplate;
	CopyFn complete;
	CopyFn beforeFreeze;
	bool freezeAtLatch;
	MiniScript::Value templateValue;
	MiniScript::PerProgram perProgram;
};

#endif // HOSTMAP_H
