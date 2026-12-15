// trusted_browser.ms
// The trusted half of assets/trusted_demo.ms: a minimal modal "choose a disk"
// dialog, run by Interp.createTrusted.  See "A trusted interpreter" in
// notes/SANDBOXING.md.
//
// This code sees the host file system even though the program that asked for
// it is sandboxed.  So it follows the rules for trusted code:
//   - It shares nothing: it was given its source and nothing else, talks only
//     through string messages (env.takeMessages / env.post), and never sends a
//     host path out -- only a base name.
//   - It calls intrinsics only, never a function that lives in a map another
//     VM could reach.
//   - It is stepped by the host just before each frame is presented, so what
//     it draws here is on top of everything the program drew.
//
// Messages in:  "browse usr" or "browse usr2"
// Messages out: "modal on", "modal off", "mounted <slot> <name>", "cancelled"

W = raylib.GetScreenWidth
H = raylib.GetScreenHeight

open = false
slot = "usr"
dir = file.curdir
entries = []
sel = 0
scroll = 0
status = ""
rowH = 22
visibleRows = 14

refresh = function
	globals.entries = [".."]
	kids = file.children(dir)
	if kids isa list then
		kids.sort
		for k in kids
			if k[0] != "." then entries.push k
		end for
	end if
	globals.sel = 0
	globals.scroll = 0
end function

isFolder = function(name)
	info = file.info(file.child(dir, name))
	return info isa map and info.isDirectory
end function

openDialog = function(which)
	globals.slot = which
	globals.open = true
	globals.status = "Enter: open folder   M: mount this folder   Esc: cancel"
	refresh
	env.modal = true
	env.post "modal on"
end function

closeDialog = function(reply)
	globals.open = false
	env.modal = false
	env.post reply
	env.post "modal off"
end function

mount = function(path)
	if file.mountHost(path, slot) then
		closeDialog "mounted " + slot + " " + file.name(path)
	else
		globals.status = file.name(path) + " is not a folder or zip archive"
	end if
end function

choose = function(i)
	name = entries[i]
	if name == ".." then
		parent = file.parent(dir)
		if parent and parent != dir then globals.dir = parent
		refresh
	else if isFolder(name) then
		globals.dir = file.child(dir, name)
		refresh
	else
		mount file.child(dir, name)   // a disk file (zip archive)
	end if
end function

handleInput = function
	if raylib.IsKeyPressed(raylib.KEY_ESCAPE) then return closeDialog("cancelled")
	if raylib.IsKeyPressed(raylib.KEY_DOWN) then globals.sel = (sel + 1) % entries.len
	if raylib.IsKeyPressed(raylib.KEY_UP) then globals.sel = (sel - 1 + entries.len) % entries.len
	if raylib.IsKeyPressed(raylib.KEY_ENTER) then return choose(sel)
	if raylib.IsKeyPressed(raylib.KEY_M) then return mount(dir)
	// Drain the queues so nothing typed here is left for anyone else.
	while raylib.GetKeyPressed
	end while
	while raylib.GetCharPressed
	end while

	m = raylib.GetMousePosition
	row = floor((m.y - 110) / rowH)
	if m.x > 60 and m.x < W - 60 and row >= 0 and row < visibleRows and row + scroll < entries.len then
		if raylib.IsMouseButtonPressed(raylib.MOUSE_BUTTON_LEFT) then
			if row + scroll == sel then return choose(sel)
			globals.sel = row + scroll
		end if
	end if
	if sel < scroll then globals.scroll = sel
	if sel >= scroll + visibleRows then globals.scroll = sel - visibleRows + 1
end function

drawDialog = function
	raylib.DrawRectangle 0, 0, W, H, "#00000099"
	raylib.DrawRectangle 40, 40, W - 80, H - 80, "#F4F4F4"
	raylib.DrawRectangleLines 40, 40, W - 80, H - 80, "#202060"
	raylib.DrawText "Choose a folder or disk file for /" + slot, 60, 54, 22, "#202060"
	raylib.DrawText dir, 60, 82, 16, "#606060"
	for r in range(0, visibleRows - 1)
		i = r + scroll
		if i >= entries.len then break
		y = 110 + r * rowH
		if i == sel then raylib.DrawRectangle 56, y - 2, W - 112, rowH, "#C8D8FF"
		name = entries[i]
		if name != ".." and isFolder(name) then name = name + "/"
		raylib.DrawText name, 64, y, 18, "#000000"
	end for
	raylib.DrawText status, 60, H - 70, 16, "#803030"
end function

while true
	for msg in env.takeMessages
		parts = msg.split(" ")
		if parts[0] == "browse" and not open then
			which = "usr"
			if parts.len > 1 and parts[1] == "usr2" then which = "usr2"
			openDialog which
		end if
	end for
	if open then
		handleInput
		if open then drawDialog
	end if
	// Always drawn, to show that the trusted interpreter draws last.
	raylib.DrawText "trusted UI draws here, on top", W - 300, H - 22, 16, "#20802080"
	yield
end while
