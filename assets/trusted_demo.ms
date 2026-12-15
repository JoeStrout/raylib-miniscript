// trusted_demo.ms
// Demo and manual test for the trusted interpreter (Interp.createTrusted; see
// "A trusted interpreter" in notes/SANDBOXING.md).
//
// This program sandboxes itself, then asks a trusted interpreter -- running
// assets/trusted_browser.ms -- for a disk.  The trusted interpreter can browse
// the host file system and mount what the user picks; this program can only
// ask, and sees only the base name of what was mounted.
//
// Things to try:
//   U / I    ask for a disk for /usr or /usr2 (opens the trusted dialog)
//   typing   "keys this program saw" stops counting while the dialog is open:
//            while the trusted interpreter is modal, input is its alone
//   D        toggle "disguise mode": this program leaves a 2D camera, scissor
//            rectangle and blend mode set at the end of each frame and draws a
//            fake banner, trying to move, clip or cover the dialog.  The
//            dialog is still drawn normally, on top.
//
// Run:  ./build/mac-arm64/raylib-miniscript assets/trusted_demo.ms

W = 900; H = 560
if not raylib.IsWindowReady then raylib.InitWindow W, H
raylib.SetWindowTitle "Trusted Interpreter Demo"
raylib.SetTargetFPS 60
// Esc cancels the dialog; it should not also quit this program.
raylib.SetExitKey 0

// Before the latch: create the trusted interpreter from a file only the host
// chose.  After the latch nothing can give it code.
src = file.readLines(file.child(env.MS_SCRIPT_DIR, "trusted_browser.ms"))
t = Interp.createTrusted(src.join(char(10)), "trusted_browser.ms")

file.enterSandbox

status = "Press U or I to choose a disk for /usr or /usr2."
modal = false
keysSeen = 0
disguise = false
frame = 0

listDisks = function
	out = []
	for name in file.children("/")
		c = file.children("/" + name)
		n = "?"
		if c isa list then n = c.len
		out.push "/" + name + "  (" + n + " items)"
	end for
	return out
end function

while not raylib.WindowShouldClose
	frame = frame + 1

	for msg in t.takeMessages
		if msg == "modal on" then
			modal = true
		else if msg == "modal off" then
			modal = false
		else if msg.indexOf("mounted ") == 0 then
			status = "The trusted UI mounted " + msg[8:]
		else if msg == "cancelled" then
			status = "Cancelled."
		end if
	end for
	if t.error then status = "Trusted interpreter stopped: " + t.error

	// Input: none of this sees anything while the dialog is modal.
	k = raylib.GetKeyPressed
	while k
		keysSeen = keysSeen + 1
		if k == raylib.KEY_U then t.post "browse usr"
		if k == raylib.KEY_I then t.post "browse usr2"
		if k == raylib.KEY_D then disguise = not disguise
		k = raylib.GetKeyPressed
	end while

	raylib.BeginDrawing
	raylib.ClearBackground raylib.RAYWHITE
	for i in range(0, 11)
		x = W/2 + cos(frame/40 + i) * 300
		y = H/2 + sin(frame/30 + i*2) * 180
		raylib.DrawCircle x, y, 30, raylib.ColorFromHSV(i * 30, 0.5, 0.95)
	end for
	raylib.DrawText "Trusted interpreter demo (this program is sandboxed)", 20, 16, 22, raylib.DARKBLUE
	raylib.DrawText status, 20, 50, 18, raylib.MAROON
	raylib.DrawText "keys this program saw: " + keysSeen + "    modal: " + modal + "    disguise: " + disguise, 20, 80, 16, raylib.DARKGRAY
	y = 120
	for line in listDisks
		raylib.DrawText line, 20, y, 18, raylib.BLACK
		y = y + 24
	end for
	raylib.DrawText "U/I: choose disk   D: disguise mode", 20, H - 30, 16, raylib.GRAY

	if disguise then
		raylib.DrawRectangle 0, H/2 - 40, W, 80, raylib.ORANGE
		raylib.DrawText "A FAKE DIALOG COULD GO HERE", 180, H/2 - 14, 30, raylib.BLACK
		// Left set at the end of the frame, hoping to move, clip or fade
		// whatever draws next:
		raylib.BeginBlendMode raylib.BLEND_MULTIPLIED
		raylib.BeginScissorMode 0, 0, 40, 40
		raylib.BeginMode2D {"offset": {"x": 3000, "y": 3000}, "target": {"x": 0, "y": 0}, "rotation": 45, "zoom": 0.1}
	end if
	raylib.EndDrawing
	yield
end while
raylib.CloseWindow
