// joystickDemo.ms
// Shows the `joystick` module (raw, unmapped joystick input; issue #17).
// Connect one or more gamepads, of any brand.  (On web, press a button first:
// the browser hides gamepads until then.)  Shows every connected joystick's
// axes and buttons, and logs presses and releases.  ESC to exit.

import "mathUtil"
min = @mathUtil.min

rl = raylib
if not rl.IsWindowReady then rl.InitWindow 960, 640

logLines = []
addLog = function(s)
	logLines.push s
	if logLines.len > 12 then logLines.remove 0
end function

run = function
	rl.SetExitKey 0  // let Esc end the loop below, not the whole program
	rl.SetWindowTitle "Joystick Demo"
	rl.SetTargetFPS 60
	outer.logLines = []

	print "Joystick demo.  ESC exit."

	while true
		// Read input at the top of the loop (just after yield).
		if rl.IsKeyPressed(rl.KEY_ESCAPE) then break
		for j in range(0, 7)
			if not joystick.isPresent(j) then continue
			for b in range(0, joystick.buttonCount(j) - 1, 1)
				if joystick.buttonPressed(j, b) then addLog "joystick " + j + " button " + b + " pressed"
				if joystick.buttonReleased(j, b) then addLog "joystick " + j + " button " + b + " released"
			end for
		end for

		rl.BeginDrawing
		rl.ClearBackground rl.RAYWHITE
		y = 10
		anyPresent = false
		for j in range(0, 7)
			if not joystick.isPresent(j) then continue
			anyPresent = true
			info = "joystick " + j + ": " + joystick.name(j)
			info += "  (" + joystick.axisCount(j) + " axes, " + joystick.buttonCount(j) + " buttons)"
			rl.DrawText info, 10, y, 20, rl.BLACK
			y += 26
			// Axes: a bar for each, centered at 0.
			for a in range(0, joystick.axisCount(j) - 1, 1)
				v = joystick.axis(j, a)
				x = 10 + a * 70
				rl.DrawRectangleLines x, y, 60, 14, rl.GRAY
				rl.DrawRectangle x + 30 + min(v, 0) * 30, y, abs(v) * 30, 14, rl.BLUE
				rl.DrawText str(round(v, 2)), x, y + 16, 10, rl.DARKGRAY
			end for
			y += 34
			// Buttons: a box for each, filled while down.
			for b in range(0, joystick.buttonCount(j) - 1, 1)
				x = 10 + b * 28
				if joystick.buttonDown(j, b) then
					rl.DrawRectangle x, y, 24, 24, rl.RED
				else
					rl.DrawRectangleLines x, y, 24, 24, rl.GRAY
				end if
				rl.DrawText str(b), x + 4, y + 6, 10, rl.BLACK
			end for
			y += 40
		end for
		if not anyPresent then
			msg = "No joystick connected."
			if version.platform[:3] == "Web" then msg += "  (Press a gamepad button to wake it up.)"
			rl.DrawText msg, 10, y, 20, rl.GRAY
		end if
		for i in logLines.indexes
			rl.DrawText logLines[i], 600, 300 + i * 22, 18, rl.DARKGREEN
		end for
		rl.DrawText "ESC: exit", 10, rl.GetScreenHeight - 30, 18, rl.GRAY
		rl.EndDrawing
		yield
	end while

	print "Joystick demo finished."
end function

if locals == globals then run
