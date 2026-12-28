// FramePacer.h
//
// Holds frames to a target rate on web, without raylib's wait in EndDrawing,
// which there is a busy loop on the browser's main thread.  Instead, the main
// loop (called by the browser once per display refresh) skips the calls that
// come before the next frame is due.  So a script runs at the same rate on a
// 60, 120 or 144 Hz display, as it does on desktop.
//
// Frames fall on display refreshes, so when the display's rate is not a multiple
// of the target, single frames come a little early or late; but each due time is
// set from the last one, not from when the frame ran, so the average is right.
//
// All times are in seconds.  Pure arithmetic, with no raylib or browser calls.

#ifndef FRAMEPACER_H
#define FRAMEPACER_H

class FramePacer {
public:
	// Set the target frame rate; 0 (or less) for no limit.
	void SetTargetFPS(int fps) { period = fps < 1 ? 0 : 1.0 / fps; }

	// Call at the top of the main loop.  Returns whether to run it this time.
	// Only a drawn frame is ever waited for, just as raylib waits only in
	// EndDrawing: a script that yields without drawing is not held back.
	bool StartTick(double now) {
		// Refreshes jitter, so one slightly early must still count, or a 60 Hz
		// display would miss every other frame.
		if (framesThisTick > 0 && period > 0 && now < nextDue - period * 0.25) return false;
		tickTime = now;
		framesThisTick = 0;
		return true;
	}

	// How long to wait before ending a frame.  This is 0 for the first frame of
	// a tick; more than that come only from a script that doesn't yield between
	// frames, which there is no way to pace except by waiting.
	double WaitBeforeFrameEnd(double now) const {
		if (framesThisTick == 0 || period <= 0 || now >= nextDue) return 0;
		return nextDue - now;
	}

	// Call when a frame ends (after any wait).
	void FrameEnded(double now) {
		double start = framesThisTick == 0 ? tickTime : now;
		framesThisTick++;
		nextDue += period;
		// Start the schedule afresh if this is the first frame, or we have fallen
		// behind (don't rush to catch up), or a higher target was just set (don't
		// wait out the old one).
		if (nextDue < start || nextDue > start + period * 1.25) nextDue = start + period;
	}

private:
	double period = 0;
	double tickTime = 0;
	double nextDue = 0;		// when the next frame should start
	int framesThisTick = 0;
};

#endif // FRAMEPACER_H
