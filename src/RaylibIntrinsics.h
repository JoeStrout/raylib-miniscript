//
//  RaylibIntrinsics.h
//  raylib-miniscript
//
//  Raylib intrinsics for MiniScript
//

#ifndef RAYLIBINTRINSICS_H
#define RAYLIBINTRINSICS_H

namespace MiniScript {
	struct Interpreter;
}

// Add Raylib intrinsics to the global state
void AddRaylibIntrinsics();

// raylib's EndDrawing, with the trusted interpreter (if any) given its slice
// first, so that it draws on top of the frame.  Every place the host ends a
// frame must use this rather than EndDrawing.
void EndFrame();

// Clear native callback hooks and callback bridge state.
void ResetRaylibCallbackBridge();

// For tearing down a run (notes/RESTART.md).  CloseOpenFrame ends whatever
// drawing mode the script left open; ResetRCoreState drops the script's
// callbacks, automation event list and pending config flags; ResetRLglState
// drops its render batch; ResetRaylibSettings puts back what raylib (and the
// host) gives a fresh script, leaving the window's size and position alone.
void CloseOpenFrame();
void ResetRCoreState();
void ResetRLglState();
void ResetRaylibSettings();

// Set the target frame rate (0 for no limit).  Use this, not raylib's
// SetTargetFPS, which makes EndDrawing wait in a busy loop on web; there, the
// main loop must call StartWebTick, and do nothing if it returns false
// (see FramePacer.h).
const int kDefaultTargetFPS = 60;	// what a fresh script gets, on every platform
void SetFrameRateTarget(int fps);
#ifdef PLATFORM_WEB
bool StartWebTick();
#endif

// Set once the script has called WindowShouldClose: it watches for a close
// request itself, so the host lets it finish rather than cutting it off.
extern bool scriptPollsWindowClose;

// Set when WindowShouldClose returns true to the script, so that the host can
// tell a script that chose to ignore a close request (perhaps because the user
// cancelled it) from one that never noticed.  The host clears this once the
// request is over.
extern bool scriptSawWindowClose;

#endif // RAYLIBINTRINSICS_H
