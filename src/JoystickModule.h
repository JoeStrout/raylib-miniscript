//
//  JoystickModule.h
//  raylib-miniscript
//
//  The `joystick` module: raw (unmapped) joystick and gamepad input, the same
//  on desktop and web.  Not part of raylib; see JoystickModule.cpp.
//

#ifndef JOYSTICKMODULE_H
#define JOYSTICKMODULE_H

/// Register the `joystick` intrinsic and its methods into the MiniScript environment.
void AddJoystickIntrinsics();

/// Take this frame's snapshot of every joystick (if any script has used the
/// module).  Called wherever raylib polls its own input: after EndDrawing,
/// and after an explicit PollInputEvents.
void UpdateJoysticks();

/// Forget all joystick state, for tearing down a run (notes/RESTART.md).
void ResetJoystickState();

#endif // JOYSTICKMODULE_H
