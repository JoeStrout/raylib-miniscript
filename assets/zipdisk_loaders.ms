// zipdisk_loaders.ms
// Test of raylib's file functions on a disk with no real files: a zip archive
// mounted as /usr.  raylib's loaders want real files, so these go through the
// host's LoadFileData/LoadFileText callbacks, a temporary staging file, or the
// fs layer directly (see "Step B notes" in notes/SANDBOXING.md).
//
// Start from an empty archive; the script fills it before latching the sandbox.
//
//   printf 'PK\005\006\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0' > /tmp/test.zip
//   ./build/mac-arm64/raylib-miniscript -usr /tmp/test.zip assets/zipdisk_loaders.ms
//
// The first part needs no window.  Pass any extra argument to skip the second
// part (textures, sounds, music, shaders, fonts), which opens one.

passes = 0
failures = 0
check = function(condition, what)
	if condition then
		globals.passes += 1
		print "ok   " + what
	else
		globals.failures += 1
		print "FAIL " + what
	end if
end function

src = env.MS_SCRIPT_DIR
if not file.exists("/usr") then
	print "No /usr disk: run with -usr pointing at a zip archive (see the comment at the top)."
	exit
end if

// Fill the disk while host paths still work.  file.copy reads the host file
// and writes it into the zip.
deleteTree = function(path)
	if file.info(path).isDirectory then
		for name in file.children(path)
			deleteTree path + "/" + name
		end for
	end if
	file.delete path
end function
for name in file.children("/usr")
	deleteTree "/usr/" + name
end for
file.makedir "/usr/art"
file.makedir "/usr/sub"
file.copy src + "/digits.png", "/usr/art/digits.png"
file.copy src + "/sounds/SoundCoin.wav", "/usr/coin.wav"
file.copy src + "/shaders/lambert.vs", "/usr/sub/lambert.vs"
file.copy src + "/shaders/lambert.fs", "/usr/sub/lambert.fs"
file.copy src + "/Merkin.ttf", "/usr/Merkin.ttf"
file.writeLines "/usr/note.txt", ["a note about notes"]
file.writeLines "/usr/.hidden", ["shh"]

file.enterSandbox

print "-- reads through LoadFileData / LoadFileText --"
text = raylib.LoadFileText("/usr/note.txt")
check text != null and text.indexOf("a note") == 0, "LoadFileText"
data = raylib.LoadFileData("/usr/note.txt")
check data != null and data.len == text.len, "LoadFileData"
file.setdir "/usr/art"
img = raylib.LoadImage("digits.png")
check img != null and img.width > 0, "LoadImage, relative to file.curdir"
file.setdir "/"
wave = raylib.LoadWave("/usr/coin.wav")
check wave != null and wave.frameCount > 0, "LoadWave"
check raylib.FileTextFindIndex("/usr/note.txt", "about") == 7, "FileTextFindIndex"

print "-- stat-like functions --"
check raylib.FileExists("/usr/note.txt"), "FileExists (file)"
check raylib.FileExists("/usr/art"), "FileExists (directory, as raylib's is)"
check not raylib.FileExists("/usr/nope.txt"), "FileExists (missing)"
check raylib.DirectoryExists("/usr/art"), "DirectoryExists"
check not raylib.DirectoryExists("/usr/note.txt"), "DirectoryExists (a file)"
check raylib.IsPathFile("/usr/note.txt"), "IsPathFile"
check raylib.IsPathDirectory("/usr/sub"), "IsPathDirectory"
check raylib.GetFileLength("/usr/note.txt") == data.len, "GetFileLength"
check raylib.GetFileModTime("/usr/note.txt") > 1000000000, "GetFileModTime"
check raylib.IsFileHidden("/usr/.hidden"), "IsFileHidden"
check not raylib.IsFileHidden("/usr/note.txt"), "IsFileHidden (not hidden)"
listing = raylib.LoadDirectoryFiles("/usr/sub")
check listing.len == 2 and listing.indexOf("/usr/sub/lambert.vs") != null, "LoadDirectoryFiles"
check raylib.GetDirectoryFileCount("/usr/sub") == 2, "GetDirectoryFileCount"

print "-- writes --"
check raylib.SaveFileText("/usr/out.txt", "written"), "SaveFileText"
check raylib.LoadFileText("/usr/out.txt") == "written", "...and read back"
check raylib.SaveFileData("/usr/out.bin", "bytes"), "SaveFileData"
check raylib.GetFileLength("/usr/out.bin") == 5, "...and its length"
check raylib.ExportImage(img, "/usr/art/copy.png"), "ExportImage"
img2 = raylib.LoadImage("/usr/art/copy.png")
check img2 != null and img2.width == img.width, "...and load it back"
check raylib.ExportImageAsCode(img, "/usr/art/copy.h"), "ExportImageAsCode"
code = raylib.LoadFileText("/usr/art/copy.h")
check code != null and code.indexOf("COPY_") != null, "...named after the destination"
check raylib.ExportWave(wave, "/usr/copy.wav"), "ExportWave"
check raylib.ExportDataAsCode("abc", 3, "/usr/abc.h"), "ExportDataAsCode"
check raylib.MakeDirectory("/usr/a/b/c") == 0, "MakeDirectory (with parents)"
check raylib.DirectoryExists("/usr/a/b/c"), "...exists"
check raylib.FileCopy("/usr/note.txt", "/usr/new/dir/note.txt") == 0, "FileCopy (creating dirs)"
check raylib.LoadFileText("/usr/new/dir/note.txt") == text, "...same contents"
check raylib.FileRename("/usr/out.txt", "/usr/renamed.txt") == 0, "FileRename"
check not raylib.FileExists("/usr/out.txt") and raylib.FileExists("/usr/renamed.txt"), "...moved"
check raylib.FileMove("/usr/renamed.txt", "/usr/a/moved.txt") == 0, "FileMove"
check raylib.FileExists("/usr/a/moved.txt"), "...moved"
check raylib.FileTextReplace("/usr/a/moved.txt", "written", "rewritten") == 0, "FileTextReplace"
check raylib.LoadFileText("/usr/a/moved.txt") == "rewritten", "...replaced"
check raylib.FileRemove("/usr/a/moved.txt") == 0, "FileRemove"
check not raylib.FileExists("/usr/a/moved.txt"), "...gone"

print "-- still sandboxed --"
check raylib.LoadFileText("/etc/hosts") == null, "a host path is not a disk"
check raylib.LoadFileText("/usr/../../etc/hosts") == null, "nor is climbing out of one"
check raylib.FileCopy("/usr/note.txt", "/nope/x.txt") != 0, "no copying off the disks"
heard = []
raylib.SetTraceLogCallback function(level, msg)
	heard.push msg
end function
raylib.LoadFileText("/usr/missing.txt")
check heard.len == 0, "SetTraceLogCallback is refused once sandboxed"

if shellArgs.len > 1 then
	print
	print passes + " passed, " + failures + " failed (window part skipped)"
	exit
end if

print "-- with a window --"
raylib.InitWindow 640, 360, "zip disk loaders"
tex = raylib.LoadTexture("/usr/art/digits.png")
check tex != null and tex.width == img.width, "LoadTexture"
font = raylib.LoadFont("/usr/Merkin.ttf")
check font != null and font.glyphCount > 0, "LoadFont"
fontEx = raylib.LoadFontEx("/usr/Merkin.ttf", 40)
check fontEx != null and fontEx.baseSize == 40, "LoadFontEx"
shader = raylib.LoadShader("/usr/sub/lambert.vs", "/usr/sub/lambert.fs")
check shader != null and raylib.IsShaderValid(shader), "LoadShader"
sound = raylib.LoadSound("/usr/coin.wav")
check sound != null and sound.frameCount > 0, "LoadSound"
music = raylib.LoadMusicStream("/usr/coin.wav")
check music != null and music.frameCount > 0, "LoadMusicStream (from bytes)"
if sound then raylib.PlaySound sound
if music then raylib.PlayMusicStream music

start = raylib.GetTime
while raylib.GetTime - start < 2 and not raylib.WindowShouldClose
	if music then raylib.UpdateMusicStream music
	raylib.BeginDrawing
	raylib.ClearBackground raylib.RAYWHITE
	if tex then raylib.DrawTexture tex, 20, 20, raylib.WHITE
	if fontEx then raylib.DrawTextEx fontEx, "Loaded from a zip disk", [20, 280], 40, 0, raylib.DARKGRAY
	raylib.EndDrawing
end while
if music then raylib.UnloadMusicStream music
raylib.CloseWindow

print
print passes + " passed, " + failures + " failed"
