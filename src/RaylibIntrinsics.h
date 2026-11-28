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

// Set once the script has called WindowShouldClose: it watches for a close
// request itself, so the host lets it finish rather than cutting it off.
extern bool scriptPollsWindowClose;

#endif // RAYLIBINTRINSICS_H
