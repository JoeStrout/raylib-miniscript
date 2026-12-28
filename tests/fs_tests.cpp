//
//  fs_tests.cpp
//  raylib-miniscript
//
//  Tests for the virtual file system layer (src/FileSystem.cpp).
//
//  Step 1 of the sandboxing plan has no script-visible surface, so this is the
//  only way to exercise it until the file module is routed through it.  The
//  cases that matter most are the path-translation ones: each of them is an
//  escape that has bitten somebody's sandbox before.
//
//  Build:  cmake --build build/mac-arm64 --target fs_tests
//  Run:    ./build/mac-arm64/fs_tests
//

#include "FileSystem.h"
#include "loadfile.h"
#include "external/miniz/miniz.h"
#include "raylib.h"   // after MiniScript: raylib.h #defines PI

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unistd.h>
#include <sys/stat.h>
#include <algorithm>
#include <vector>

using MiniScript::String;

static int failures = 0;
static int checks = 0;

static void ok(bool condition, const char* what) {
	checks++;
	if (condition) {
		printf("ok   %s\n", what);
	} else {
		printf("FAIL %s\n", what);
		failures++;
	}
}

static void eq(const String& actual, const char* expected, const char* what) {
	checks++;
	if (strcmp(actual.c_str(), expected) == 0) {
		printf("ok   %s\n", what);
	} else {
		printf("FAIL %s (got \"%s\", expected \"%s\")\n", what, actual.c_str(), expected);
		failures++;
	}
}

//--------------------------------------------------------------------------------
// A scratch directory tree to mount
//--------------------------------------------------------------------------------

static std::string scratch;

static void writeFile(const std::string& path, const char* contents) {
	FILE* f = fopen(path.c_str(), "wb");
	if (f == NULL) { printf("FAIL could not create %s\n", path.c_str()); failures++; return; }
	fwrite(contents, 1, strlen(contents), f);
	fclose(f);
}

static void buildScratch() {
	// $TMPDIR when set (a sandboxed shell may allow nothing else), /tmp if not.
	const char* tmpdir = getenv("TMPDIR");
	std::string tmpl = std::string(tmpdir && *tmpdir ? tmpdir : "/tmp");
	if (tmpl[tmpl.size() - 1] != '/') tmpl += '/';
	tmpl += "fs_tests_XXXXXX";
	std::vector<char> buf(tmpl.begin(), tmpl.end());
	buf.push_back('\0');
	if (mkdtemp(buf.data()) == NULL) {
		printf("FAIL could not create a scratch directory under %s\n", tmpl.c_str());
		exit(1);
	}
	scratch = buf.data();

	mkdir((scratch + "/usr").c_str(), 0755);
	mkdir((scratch + "/usr/sub").c_str(), 0755);
	mkdir((scratch + "/usr2").c_str(), 0755);
	mkdir((scratch + "/sys").c_str(), 0755);
	mkdir((scratch + "/outside").c_str(), 0755);

	writeFile(scratch + "/usr/hello.txt", "hello\nworld\n");
	writeFile(scratch + "/usr/sub/deep.txt", "deep");
	writeFile(scratch + "/usr2/other.txt", "other");
	writeFile(scratch + "/sys/lib.ms", "// system");
	writeFile(scratch + "/outside/secret.txt", "SECRET");
	// Stands in for the boot script: it lives beside the disks, not on one.
	writeFile(scratch + "/boot.ms", "// the shell's own source");

	// A symlink inside /usr pointing back out of it.  Without the realpath
	// containment check, this is a straight walk out of the sandbox.
	symlink((scratch + "/outside").c_str(), (scratch + "/usr/escape").c_str());
}

//--------------------------------------------------------------------------------
// Tests
//--------------------------------------------------------------------------------

static void testPathHelpers() {
	printf("\n-- path helpers --\n");
	eq(fs::PathCombine(String("/usr"), String("a.txt")), "/usr/a.txt", "PathCombine adds a separator");
	eq(fs::PathCombine(String("/usr/"), String("a.txt")), "/usr/a.txt", "PathCombine does not double a separator");
	eq(fs::PathCombine(String("/"), String("/usr")), "/usr", "PathCombine of root with an absolute path");
	eq(fs::GetFileName(String("/usr/sub/deep.txt")), "deep.txt", "GetFileName");
	eq(fs::StripFileName(String("/usr/sub/deep.txt")), "/usr/sub", "StripFileName");
	eq(fs::StripFileName(String("/usr")), "/", "StripFileName at the root");
}

static void testPassthroughBeforeLatch() {
	printf("\n-- unsandboxed passthrough --\n");
	ok(!fs::IsSandboxed(), "starts unsandboxed");

	// Host paths must survive untouched, or every non-Mini-Micro host breaks.
	String out;
	ok(fs::ResolvePath(String("assets/main.ms"), out), "relative host path resolves");
	eq(out, "assets/main.ms", "relative host path is unchanged");
	ok(fs::ResolvePath(String("C:\\Windows\\x.txt"), out), "backslash path is allowed when unsandboxed");

	// And a real read through the layer works with no mounts at all.
	String text;
	ok(fs::ReadText(String((scratch + "/usr/hello.txt").c_str()), text), "reads a host path with no mounts");
	eq(text, "hello\nworld\n", "contents of the host read");
}

// Mounts must work before the latch, or a host application could not load its
// own resources from /hw during boot -- which is the whole point of step 2.
static void testMountsWorkBeforeLatch() {
	printf("\n-- mounts before the latch --\n");
	ok(!fs::IsSandboxed(), "still unsandboxed");

	String text;
	ok(fs::ReadText(String("/sys/lib.ms"), text), "a mount resolves before the latch");
	eq(text, "// system", "contents came from the mount");

	// ...and host paths still work alongside them.
	ok(fs::ReadText(String((scratch + "/outside/secret.txt").c_str()), text),
		"host paths still reachable before the latch");

	// Read-only is a property of the mount, not of the latch.
	ok(!fs::WriteText(String("/sys/nope.txt"), String("x")).empty(),
		"a read-only mount refuses writes before the latch too");

	// The real path handed to raylib's loaders resolves through the mount.
	String host;
	ok(fs::HostPath(String("/sys/lib.ms"), host), "HostPath resolves a mount");
	ok(strstr(host.c_str(), "/sys/lib.ms") != NULL, "HostPath returned a real path");
	ok(fs::HostPath(String("assets/main.ms"), host), "HostPath passes a host path through");
	eq(host, "assets/main.ms", "unchanged for a non-mount path");

	// All three overloads, including a bare literal -- which would be ambiguous
	// between the String and Value forms without the const char* one.  This call
	// is here to fail at compile time if that overload ever goes away.
	ok(fs::HostPath("/sys/lib.ms", host), "HostPath accepts a literal");
	ok(fs::HostPath(MiniScript::Value(String("/sys/lib.ms")), host), "HostPath accepts a Value");
}

static void testNormalization() {
	printf("\n-- path normalization --\n");
	String out;

	ok(!fs::ResolvePath(String("/usr/a\\b.txt"), out), "backslash separator rejected");

	ok(fs::ResolvePath(String("/usr/./sub/../hello.txt"), out), "'.' and '..' fold");
	eq(out, "/usr/hello.txt", "folded to /usr/hello.txt");

	ok(fs::ResolvePath(String("/usr//sub///deep.txt"), out), "empty components collapse");
	eq(out, "/usr/sub/deep.txt", "collapsed to /usr/sub/deep.txt");

	ok(!fs::ResolvePath(String("/usr/../../etc/passwd"), out), "'..' above the root rejected");
	ok(!fs::ResolvePath(String("/../etc/passwd"), out), "leading '..' rejected");

	ok(fs::ResolvePath(String("/usr/.."), out), "'..' back to the root is fine");
	eq(out, "/", "resolved to /");

	// Folding is lexical, so this never touches the host -- it just names a
	// mount that is not there.
	ok(fs::ResolvePath(String("/usr/../etc/passwd"), out), "folds to a non-mount path");
	eq(out, "/etc/passwd", "folded to /etc/passwd");
	String rel;
	ok(fs::GetMount(out, rel) == nullptr, "/etc has no mount");
}

static void testCwd() {
	printf("\n-- virtual cwd --\n");
	eq(fs::Cwd(), "/", "cwd starts at the root");
	ok(fs::SetCwd(String("/usr/sub")), "setdir to an existing directory");
	eq(fs::Cwd(), "/usr/sub", "cwd updated");

	String out;
	ok(fs::ResolvePath(String("deep.txt"), out), "relative path resolves against cwd");
	eq(out, "/usr/sub/deep.txt", "resolved against cwd");

	ok(fs::ResolvePath(String("../hello.txt"), out), "relative path with '..'");
	eq(out, "/usr/hello.txt", "resolved above cwd but inside the mount");

	ok(!fs::SetCwd(String("/usr/hello.txt")), "setdir to a file fails");
	ok(!fs::SetCwd(String("/nope")), "setdir to a missing directory fails");
	ok(fs::SetCwd(String("/")), "setdir back to the root");
}

static void testMountBoundaries() {
	printf("\n-- mount boundaries --\n");
	String rel;

	ok(fs::GetMount(String("/usr/hello.txt"), rel) != nullptr, "/usr resolves to a mount");
	eq(rel, "hello.txt", "mount-relative path has no leading slash");

	ok(fs::GetMount(String("/usr"), rel) != nullptr, "bare /usr resolves");
	eq(rel, "", "bare mount has an empty relative path");

	// /usr2 is its own mount, and its real directory sits beside /usr's.  A
	// prefix test without a component boundary would confuse the two.
	fs::Backend* usr = fs::GetMount(String("/usr/x"), rel);
	fs::Backend* usr2 = fs::GetMount(String("/usr2/x"), rel);
	ok(usr != usr2, "/usr root does not match /usr2");

	ok(fs::GetMount(String("/"), rel) == nullptr, "the virtual root is not itself a mount");
	ok(fs::GetMount(String("/nope/x"), rel) == nullptr, "unknown mount");
}

static void testSymlinkContainment() {
	printf("\n-- symlink containment --\n");

	// The lexical folding cannot catch this one: /usr/escape is a legitimate
	// path component, and only realpath() reveals where it lands.
	String text;
	ok(!fs::ReadText(String("/usr/escape/secret.txt"), text), "symlink out of /usr rejected");
	ok(!fs::Exists(String("/usr/escape/secret.txt")), "escaped path does not exist");

	// The same file by its real host path is equally invisible: there is no
	// mount there, and no way to name one.
	ok(!fs::Exists(String((scratch + "/outside/secret.txt").c_str())), "host path to the same file does not exist");
	ok(!fs::Exists(String("/etc/passwd")), "/etc/passwd does not exist");

	// A disk is a named subdirectory, never the directory holding them.  The
	// boot script and the shell's own source sit beside the disks, and nothing
	// on any disk can name its way up to them.
	ok(!fs::Exists(String("/boot.ms")), "a sibling of the mounts is unreachable");
	ok(!fs::Exists(String("/sys/../boot.ms")), "and cannot be reached by climbing out of one");
	ok(!fs::Exists(String("/hw/../boot.ms")), "nor out of the hidden disk");
}

static void testReadOnlyEnforcement() {
	printf("\n-- read-only enforcement --\n");

	// Every mutating operation, not just opening for write.
	ok(!fs::WriteText(String("/sys/new.txt"), String("x")).empty(), "writeText to /sys refused");
	ok(!fs::MakeDir(String("/sys/newdir")).empty(), "makedir in /sys refused");
	ok(!fs::Delete(String("/sys/lib.ms")).empty(), "delete in /sys refused");
	ok(!fs::MoveOrCopy(String("/usr/hello.txt"), String("/sys/hello.txt"), false, false).empty(),
		"copy into /sys refused");
	ok(fs::Exists(String("/sys/lib.ms")), "/sys/lib.ms survived");

	// ...but /sys is still perfectly readable.
	String text;
	ok(fs::ReadText(String("/sys/lib.ms"), text), "/sys is readable");
	eq(text, "// system", "contents of /sys/lib.ms");

	// Resolving for raylib's loaders needs the same enforcement.  HostPath has
	// no idea what its caller will do with the path, so a destination must ask
	// for HostPathForWrite -- otherwise raylib writes into a read-only mount
	// with the resolver's blessing.
	String host;
	ok(fs::HostPath(String("/sys/lib.ms"), host), "HostPath reads from a read-only mount");
	ok(!fs::HostPathForWrite(String("/sys/lib.ms"), host), "HostPathForWrite refuses a read-only mount");
	ok(!fs::HostPathForWrite(String("/sys/new.txt"), host), "...for a new file there too");
	ok(fs::HostPathForWrite(String("/usr/new.txt"), host), "HostPathForWrite allows a writable mount");
	ok(!fs::HostPathForWrite(String("/etc/passwd"), host), "HostPathForWrite refuses a non-mount");
}

static void testListing() {
	printf("\n-- listing --\n");
	std::vector<String> names;
	ok(fs::ListDir(String("/"), names), "listing the root works");

	bool sawUsr = false, sawUsr2 = false, sawSys = false, sawHw = false;
	for (size_t i = 0; i < names.size(); i++) {
		const char* n = names[i].c_str();
		if (strcmp(n, "usr") == 0) sawUsr = true;
		if (strcmp(n, "usr2") == 0) sawUsr2 = true;
		if (strcmp(n, "sys") == 0) sawSys = true;
		if (strcmp(n, "hw") == 0) sawHw = true;
	}
	ok(sawUsr && sawUsr2 && sawSys, "root lists the visible mounts");
	ok(!sawHw, "hidden /hw is absent from the root listing");

	// Hidden does not mean inaccessible -- /hw is undocumented, not secret.
	ok(fs::Exists(String("/hw/bezel.png")), "/hw is readable even though it is unlisted");

	fs::FileInfo info;
	ok(fs::GetInfo(String("/"), info) && info.isDirectory, "the root reports as a directory");
}

static void testOpenFileModes() {
	printf("\n-- OpenFile modes --\n");
	fs::Resolved r;

	ok(fs::Resolve(String("/usr/hello.txt"), r), "resolve /usr/hello.txt");
	{
		fs::OpenFile f(r, String("r"));
		ok(f.error.empty() && f.IsOpen(), "open \"r\" on an existing file");
		String line;
		ok(f.ReadLine(line), "readLine");
		eq(line, "hello", "first line");
		ok(f.ReadLine(line) && strcmp(line.c_str(), "world") == 0, "second line");
		ok(!f.ReadLine(line), "readLine at end returns nothing");
		ok(f.IsAtEnd(), "atEnd after reading everything");
		f.Close();
		ok(!f.IsOpen(), "closed");
	}

	{
		fs::Resolved missing;
		ok(fs::Resolve(String("/usr/nope.txt"), missing), "resolve a missing file");
		fs::OpenFile f(missing, String("r"));
		ok(!f.error.empty(), "open \"r\" on a missing file is an error");
	}

	{
		fs::Resolved missing;
		fs::Resolve(String("/usr/created.txt"), missing);
		fs::OpenFile f(missing, String("w"));
		ok(f.error.empty(), "open \"w\" on a missing file succeeds");
	}

	{
		fs::Resolved bin;
		fs::Resolve(String("/usr/hello.txt"), bin);
		fs::OpenFile f(bin, String("rb"));
		ok(!f.error.empty(), "binary mode rejected");
	}

	{
		fs::Resolved bad;
		fs::Resolve(String("/usr/hello.txt"), bad);
		fs::OpenFile f(bad, String("q"));
		ok(!f.error.empty(), "invalid mode rejected");
	}

	// Read-only disk: the handle opens, but writing through it does not.
	{
		fs::Resolved sys;
		fs::Resolve(String("/sys/lib.ms"), sys);
		fs::OpenFile f(sys, String("r+"));
		f.Write(String("clobber"));
		ok(!f.error.empty(), "write to a handle on a read-only disk refused");
		f.Close();
		String text;
		fs::ReadText(String("/sys/lib.ms"), text);
		eq(text, "// system", "/sys/lib.ms unchanged");
	}
}

static void testOpenFilePersistence() {
	printf("\n-- OpenFile persistence --\n");
	fs::Resolved r;
	fs::Resolve(String("/usr/written.txt"), r);

	{
		fs::OpenFile f(r, String("w"));
		f.Write(String("alpha\n"));
		f.Write(String("beta\n"));
		ok(f.error.empty(), "wrote two lines");
		// Created on open, but the buffer flushes on close, not on write.
		fs::FileInfo info;
		ok(fs::GetInfo(String("/usr/written.txt"), info) && info.size == 0, "no contents persisted before close");
		f.Close();
	}
	ok(fs::Exists(String("/usr/written.txt")), "persisted on close");

	String text;
	fs::ReadText(String("/usr/written.txt"), text);
	eq(text, "alpha\nbeta\n", "contents round-tripped");

	// A handle destroyed without close still saves, because ~OpenFile calls
	// Close.  This is a deliberate divergence from Mini Micro 1, whose OpenFile
	// (Assets/Scripts/FileUtils.cs) has only an explicit Close -- no finalizer,
	// no IDisposable -- so a dropped handle there loses its writes.
	//
	// We diverge because a script's RawData/FileHandle now lives in a GCHandle,
	// so dropping the last reference runs a finalizer that can flush; losing the
	// data instead would be silent.  The cost, accepted knowingly: the save
	// happens when the sweep runs, not at a point the script chooses, so a
	// write-drop-read sequence depends on GC timing.  close() remains the
	// supported way to finish with a file -- it is the only one that is
	// deterministic and the only one where the script can see a write error.
	{
		fs::Resolved r2;
		fs::Resolve(String("/usr/dropped.txt"), r2);
		fs::OpenFile f(r2, String("w"));
		f.Write(String("saved anyway"));
	}
	ok(fs::Exists(String("/usr/dropped.txt")), "a dropped handle persists via the destructor");
	String dropped;
	fs::ReadText(String("/usr/dropped.txt"), dropped);
	eq(dropped, "saved anyway", "...with its contents intact");

	// Position and seeking, over the in-memory buffer.
	{
		fs::Resolved r3;
		fs::Resolve(String("/usr/written.txt"), r3);
		fs::OpenFile f(r3, String("r+"));
		ok(f.Position() == 0, "position starts at 0");
		String chars;
		ok(f.ReadChars(5, chars), "readChars");
		eq(chars, "alpha", "read 5 code points");
		ok(f.Position() == 5, "position advanced");
		f.SetPosition(0);
		ok(f.Position() == 0, "position is settable");
		String all;
		ok(f.ReadToEnd(all), "readToEnd");
		eq(all, "alpha\nbeta\n", "read everything back");
		f.Close();
	}
}

static void testOpenFileWriting() {
	printf("\n-- OpenFile creation, appending, and seeking --\n");
	fs::Resolved r;
	String text;
	{
		fs::Resolve(String("/usr/nodir/x.txt"), r);
		fs::OpenFile f(r, String("w"));
		ok(!f.error.empty() && !f.IsOpen(), "open \"w\" in a missing folder is an error");
	}
	{
		fs::Resolve(String("/sys/new.txt"), r);
		fs::OpenFile f(r, String("a"));
		ok(!f.error.empty(), "creating a file on a read-only disk is an error");
	}
	ok(fs::MakeDir(String("/usr/opendir")).empty(), "make a folder");
	{
		fs::Resolve(String("/usr/opendir"), r);
		fs::OpenFile f(r, String("w"));
		ok(!f.error.empty(), "open \"w\" on a folder is an error");
	}
	fs::Resolve(String("/usr/append.txt"), r);
	{ fs::OpenFile f(r, String("a")); }
	ok(fs::Exists(String("/usr/append.txt")), "open \"a\" creates the file");
	{
		fs::OpenFile f(r, String("a"));
		f.Write(String("one"));
		f.SetPosition(0);
		f.Write(String("two"));
	}
	fs::ReadText(String("/usr/append.txt"), text);
	eq(text, "onetwo", "append mode always writes at the end");
	{
		fs::OpenFile f(r, String("rw+"));
		f.SetPosition(8);
		ok(f.Position() == 8 && f.IsAtEnd(), "seek past the end");
		String s;
		ok(f.ReadToEnd(s) && s.empty(), "nothing to read there");
		f.Write(String("X"));
	}
	fs::ReadText(String("/usr/append.txt"), text);
	ok(text.sizeB() == 9 && memcmp(text.c_str(), "onetwo\0\0X", 9) == 0, "writing there fills the gap with zeros");
	{
		const unsigned char bad[] = { 'A', 0xFF, 'B', 0xBF };
		fs::WriteBinary(String("/usr/bad.txt"), bad, 4);
		fs::Resolve(String("/usr/bad.txt"), r);
		fs::OpenFile f(r, String("r"));
		String s;
		ok(f.ReadChars(1, s) && strcmp(s.c_str(), "A") == 0, "read one character");
		ok(f.ReadChars(2, s) && strcmp(s.c_str(), "\xEF\xBF\xBD" "B") == 0, "invalid UTF-8 becomes U+FFFD");
		ok(f.ReadChars(5, s) && strcmp(s.c_str(), "\xEF\xBF\xBD") == 0, "stray continuation byte too");
		ok(f.ReadChars(5, s) && s.empty(), "readChars at the end gives an empty string");
	}
}

static void testUtf8Reads() {
	printf("\n-- UTF-8 code point reads --\n");
	fs::Resolved r;
	fs::Resolve(String("/usr/utf8.txt"), r);
	{
		fs::OpenFile f(r, String("w"));
		f.Write(String("aéπ𝄞z"));   // 1, 2, 3, and 4 byte encodings
		f.Close();
	}
	fs::Resolved r2;
	fs::Resolve(String("/usr/utf8.txt"), r2);
	fs::OpenFile f(r2, String("r"));
	String s;
	ok(f.ReadChars(4, s), "readChars across mixed encodings");
	eq(s, "aéπ𝄞", "read 4 code points, not 4 bytes");
	ok(f.ReadToEnd(s) && strcmp(s.c_str(), "z") == 0, "the rest follows");
	f.Close();
}

static void testMoveAndCopy() {
	printf("\n-- move and copy --\n");

	// Within one mount: a rename.
	ok(fs::MoveOrCopy(String("/usr/written.txt"), String("/usr/moved.txt"), true, false).empty(),
		"move within a mount");
	ok(!fs::Exists(String("/usr/written.txt")), "source is gone");
	ok(fs::Exists(String("/usr/moved.txt")), "destination is there");

	// Across mounts: the bytes are copied.
	ok(fs::MoveOrCopy(String("/usr/moved.txt"), String("/usr2/copied.txt"), false, false).empty(),
		"copy across mounts");
	ok(fs::Exists(String("/usr/moved.txt")), "source survives a copy");
	String text;
	ok(fs::ReadText(String("/usr2/copied.txt"), text), "destination readable");
	eq(text, "alpha\nbeta\n", "bytes arrived intact");

	ok(!fs::MoveOrCopy(String("/usr/moved.txt"), String("/usr2/copied.txt"), false, false).empty(),
		"copy over an existing file refused without overwrite");
	ok(fs::MoveOrCopy(String("/usr/moved.txt"), String("/usr2/copied.txt"), false, true).empty(),
		"copy over an existing file allowed with overwrite");
}

//--------------------------------------------------------------------------------
// Zip disks
//--------------------------------------------------------------------------------

static bool hasName(const std::vector<String>& names, const char* name) {
	for (size_t i = 0; i < names.size(); i++) if (strcmp(names[i].c_str(), name) == 0) return true;
	return false;
}

static std::vector<unsigned char> readHostBytes(const std::string& path) {
	std::vector<unsigned char> out;
	FILE* f = fopen(path.c_str(), "rb");
	if (f == NULL) return out;
	int c;
	while ((c = fgetc(f)) != EOF) out.push_back((unsigned char)c);
	fclose(f);
	return out;
}

// An archive the way many zip tools write one: file entries only, with every
// folder merely implied by the paths under it.  Also two entries no disk should
// ever expose: one climbing out with "..", one using a backslash separator.
// (miniz will not write an absolute name at all, so that case is covered only
// by the resolver: a mount-relative path never starts with '/'.)
static std::string buildImpliedArchive() {
	std::string path = scratch + "/implied.zip";
	mz_zip_archive z;
	memset(&z, 0, sizeof(z));
	bool ok = mz_zip_writer_init_file(&z, path.c_str(), 0) != 0;
	const char* files[][2] = {
		{"top.txt", "top"},
		{"a/b/c.txt", "deep in an implied folder"},
		{"a/d.txt", "d"},
		{"../evil.txt", "climbed out"},
		{"sub\\win.txt", "backslash"},
	};
	for (size_t i = 0; ok && i < sizeof(files) / sizeof(files[0]); i++) {
		ok = mz_zip_writer_add_mem(&z, files[i][0], files[i][1], strlen(files[i][1]), MZ_DEFAULT_LEVEL) != 0;
	}
	ok = ok && mz_zip_writer_finalize_archive(&z);
	mz_zip_writer_end(&z);
	if (!ok) { printf("FAIL could not build %s\n", path.c_str()); failures++; }
	return path;
}

// Does the archive on disk still contain an entry of exactly this name?
static bool archiveHasEntry(const std::string& archive, const char* name) {
	mz_zip_archive z;
	memset(&z, 0, sizeof(z));
	if (!mz_zip_reader_init_file(&z, archive.c_str(), 0)) return false;
	bool found = mz_zip_reader_locate_file(&z, name, nullptr, 0) >= 0;
	mz_zip_reader_end(&z);
	return found;
}

static void testZipDisk() {
	printf("\n-- zip disk --\n");
	std::string archive = buildImpliedArchive();

	ok(fs::ZipBackend::LooksLikeZip(String(archive.c_str())), "an archive is recognized by its signature");
	ok(!fs::ZipBackend::LooksLikeZip(String((scratch + "/usr/hello.txt").c_str())), "a text file is not");
	ok(fs::ZipBackend::Open(String((scratch + "/usr/hello.txt").c_str())) == nullptr, "opening a non-archive fails");

	fs::ZipBackend* zb = fs::ZipBackend::Open(String(archive.c_str()));
	ok(zb != nullptr, "open an archive as a writable disk");
	if (zb == nullptr) return;
	ok(zb->IsWritable(), "a disk opened from a file is writable");
	String host;
	ok(!zb->RealPath(String("top.txt"), host), "RealPath declines");
	fs::Mount(String("zip"), zb);

	// Implied folders.
	std::vector<String> names;
	ok(fs::ListDir(String("/zip"), names), "list the archive root");
	ok(names.size() == 2 && hasName(names, "top.txt") && hasName(names, "a"),
		"root lists exactly top.txt and the implied folder a");
	fs::FileInfo info;
	ok(fs::GetInfo(String("/zip/a"), info) && info.isDirectory, "implied folder a is a directory");
	ok(fs::GetInfo(String("/zip/a/b"), info) && info.isDirectory, "nested implied folder a/b too");
	names.clear();
	ok(fs::ListDir(String("/zip/a"), names) && names.size() == 2 && hasName(names, "b") && hasName(names, "d.txt"),
		"implied folder lists its contents");
	ok(fs::GetInfo(String("/zip/a/d.txt"), info) && !info.isDirectory && info.size == 1, "file info has the size");
	ok(fs::GetInfo(String("/zip"), info) && info.isDirectory, "the archive root is a directory");

	String text;
	ok(fs::ReadText(String("/zip/a/b/c.txt"), text), "read a file in an implied folder");
	eq(text, "deep in an implied folder", "its contents");

	// Unclean entry names are unreachable, and HostPath has nothing to give.
	ok(!fs::Exists(String("/zip/../evil.txt")), "a .. entry is unreachable");
	ok(!fs::Exists(String("/zip/sub")), "a backslash entry implies no folder");
	names.clear();
	ok(fs::ListDir(String("/zip"), names) && !hasName(names, "sub\\win.txt"), "nor appears as a file");
	ok(!fs::HostPath(String("/zip/top.txt"), host), "HostPath declines for a zip disk");

	// Writes save the archive.
	ok(fs::WriteText(String("/zip/a/new.txt"), String("fresh")).empty(), "write a new file");
	ok(fs::ReadText(String("/zip/a/new.txt"), text), "read it back");
	eq(text, "fresh", "contents of the new file");
	ok(fs::WriteText(String("/zip/a/new.txt"), String("replaced")).empty(), "overwrite it");
	ok(fs::ReadText(String("/zip/a/new.txt"), text) && strcmp(text.c_str(), "replaced") == 0, "overwrite took");
	ok(!fs::WriteText(String("/zip/nope/x.txt"), String("x")).empty(), "write into a missing folder refused");
	ok(!fs::WriteText(String("/zip/a"), String("x")).empty(), "write over a folder refused");
	ok(fs::MakeDir(String("/zip/empty")).empty(), "makedir");
	ok(!fs::MakeDir(String("/zip/empty")).empty(), "makedir of an existing folder refused");
	ok(!fs::MakeDir(String("/zip/x/y")).empty(), "makedir under a missing folder refused");

	// Everything above was saved: a fresh open sees it.
	{
		fs::ZipBackend* again = fs::ZipBackend::Open(String(archive.c_str()));
		ok(again != nullptr, "reopen the archive");
		if (again != nullptr) {
			String t;
			ok(again->ReadText(String("a/new.txt"), t) && strcmp(t.c_str(), "replaced") == 0, "the write persisted");
			fs::FileInfo fi;
			ok(again->GetFileInfo(String("empty"), fi) && fi.isDirectory, "the new folder persisted");
			delete again;
		}
	}
	ok(archiveHasEntry(archive, "../evil.txt") && archiveHasEntry(archive, "sub\\win.txt"),
		"unreachable entries survive a save");
	ok(archiveHasEntry(archive, "a/") && archiveHasEntry(archive, "a/b/"),
		"implied folders get real entries once the archive is saved");

	// Rename, including a folder and everything in it.
	ok(fs::MoveOrCopy(String("/zip/top.txt"), String("/zip/renamed.txt"), true, false).empty(), "rename a file");
	ok(!fs::Exists(String("/zip/top.txt")) && fs::Exists(String("/zip/renamed.txt")), "the file moved");
	ok(fs::MoveOrCopy(String("/zip/a"), String("/zip/moved"), true, false).empty(), "rename a folder");
	ok(!fs::Exists(String("/zip/a")), "the old folder is gone");
	ok(fs::ReadText(String("/zip/moved/b/c.txt"), text), "its contents came along");
	eq(text, "deep in an implied folder", "intact after the move");
	ok(fs::MoveOrCopy(String("/zip/moved"), String("/zip/empty"), true, false).empty(),
		"move a folder into another (destination is a folder)");
	ok(fs::Exists(String("/zip/empty/moved/d.txt")), "it landed inside");
	String err;
	ok(!zb->Rename(String("empty"), String("empty/moved/inside"), err), "a folder cannot move into itself");

	// Overwriting moves.
	const char* disks[] = { "/usr", "/zip" };
	for (int i = 0; i < 2; i++) {
		String base = String(disks[i]) + "/mv";
		fs::MakeDir(base);
		String src = base + "/src.txt", dst = base + "/dst.txt";
		fs::WriteText(dst, String("precious"));
		ok(!fs::MoveOrCopy(src, dst, true, true).empty(), "move of a missing file fails");
		ok(fs::ReadText(dst, text) && strcmp(text.c_str(), "precious") == 0, "...and leaves the target alone");
		fs::WriteText(src, String("new"));
		ok(fs::MoveOrCopy(src, base, true, true).empty(), "move into the folder it is already in");
		ok(fs::Exists(src), "...leaves the file there");
		ok(fs::MoveOrCopy(src, dst, true, true).empty(), "move onto an existing file");
		ok(fs::ReadText(dst, text) && strcmp(text.c_str(), "new") == 0 && !fs::Exists(src), "...replaces it");
		ok(fs::Delete(dst).empty() && fs::Delete(base).empty(), "clean up");
	}

	// Delete.
	ok(!fs::Delete(String("/zip/empty/moved/b")).empty(), "deleting a non-empty folder refused");
	ok(fs::Delete(String("/zip/empty/moved/b/c.txt")).empty(), "delete the last file in a folder");
	ok(fs::GetInfo(String("/zip/empty/moved/b"), info) && info.isDirectory, "the folder itself remains");
	ok(fs::Delete(String("/zip/empty/moved/b")).empty(), "now it is empty, and deletes");
	ok(!fs::Exists(String("/zip/empty/moved/b")), "and is gone");
	ok(!fs::Delete(String("/zip/nothing")).empty(), "delete of a missing file refused");

	// Across mounts, and through a file handle.
	ok(fs::MoveOrCopy(String("/usr/hello.txt"), String("/zip/hello.txt"), false, false).empty(),
		"copy from a folder disk to a zip disk");
	ok(fs::ReadText(String("/zip/hello.txt"), text), "read the copy");
	eq(text, "hello\nworld\n", "bytes intact");
	{
		fs::Resolved r;
		ok(fs::Resolve(String("/zip/handle.txt"), r), "resolve a new file");
		fs::OpenFile f(r, String("w"));
		ok(f.error.empty(), "open for writing on a zip disk");
		f.Write(String("via a handle\n"));
		f.Close();
	}
	ok(fs::ReadText(String("/zip/handle.txt"), text) && strcmp(text.c_str(), "via a handle\n") == 0,
		"a handle's writes land on close");

	// A save that cannot complete leaves the archive exactly as it was.  The
	// temporary file is written beside the archive; a folder in its place makes
	// that impossible.
	std::vector<unsigned char> before = readHostBytes(archive);
	std::string blocker = archive + ".saving";
	mkdir(blocker.c_str(), 0755);
	ok(!fs::WriteText(String("/zip/blocked.txt"), String("x")).empty(), "a save that cannot write fails");
	ok(readHostBytes(archive) == before, "the archive on disk is untouched");
	ok(!fs::Exists(String("/zip/blocked.txt")), "and the disk does not claim the file");
	ok(fs::ReadText(String("/zip/hello.txt"), text), "the disk still reads");
	rmdir(blocker.c_str());
	ok(fs::WriteText(String("/zip/blocked.txt"), String("x")).empty(), "and writes again once it can");

	fs::Unmount(String("zip"));
}

static void testZipFromOtherTool() {
	printf("\n-- zip disk built by another tool --\n");
	// Info-ZIP's `zip -D` writes no folder entries, the case implied-folder
	// synthesis exists for.  Skipped where there is no zip command.
	std::string src = scratch + "/ziptool";
	std::string archive = scratch + "/ziptool.zip";
	mkdir(src.c_str(), 0755);
	mkdir((src + "/lib").c_str(), 0755);
	writeFile(src + "/lib/util.ms", "// util");
	std::string cmd = "cd '" + src + "' && zip -q -r -D '" + archive + "' . >/dev/null 2>&1";
	if (system(cmd.c_str()) != 0) {
		printf("skip no zip command available\n");
		return;
	}
	ok(!archiveHasEntry(archive, "lib/"), "the archive really has no folder entry");
	fs::ZipBackend* zb = fs::ZipBackend::Open(String(archive.c_str()));
	ok(zb != nullptr, "open it");
	if (zb == nullptr) return;
	fs::Mount(String("tool"), zb);
	std::vector<String> names;
	ok(fs::ListDir(String("/tool"), names) && names.size() == 1 && hasName(names, "lib"), "the root lists the folder");
	String text;
	ok(fs::ReadText(String("/tool/lib/util.ms"), text) && strcmp(text.c_str(), "// util") == 0, "read through it");
	fs::Unmount(String("tool"));
}

static void testReadOnlyZipFromBytes() {
	printf("\n-- read-only zip from memory --\n");
	std::vector<unsigned char> bytes = readHostBytes(scratch + "/implied.zip");
	ok(!bytes.empty(), "have archive bytes");
	ok(fs::ZipBackend::FromBytes(nullptr, 0) == nullptr, "no bytes, no disk");
	const unsigned char junk[] = "not a zip at all";
	ok(fs::ZipBackend::FromBytes(junk, sizeof(junk)) == nullptr, "junk bytes, no disk");

	fs::ZipBackend* zb = fs::ZipBackend::FromBytes(bytes.data(), (long)bytes.size());
	ok(zb != nullptr, "open from bytes");
	if (zb == nullptr) return;
	ok(!zb->IsWritable(), "a disk from bytes is read-only");
	ok(zb->SourcePath().empty(), "and has no host source path");
	// The backend keeps its own copy; the caller's buffer may go away.
	std::fill(bytes.begin(), bytes.end(), 0);
	fs::Mount(String("mem"), zb);

	String text;
	ok(fs::ReadText(String("/mem/hello.txt"), text), "read from it");
	eq(text, "hello\nworld\n", "contents");
	ok(!fs::WriteText(String("/mem/x.txt"), String("x")).empty(), "write refused");
	ok(!fs::MakeDir(String("/mem/newdir")).empty(), "makedir refused");
	ok(!fs::Delete(String("/mem/hello.txt")).empty(), "delete refused");
	ok(!fs::MoveOrCopy(String("/mem/hello.txt"), String("/mem/y.txt"), true, false).empty(), "rename refused");
	ok(!fs::MoveOrCopy(String("/usr/hello.txt"), String("/mem/z.txt"), false, false).empty(), "copy onto it refused");
	String host;
	ok(!fs::HostPathForWrite(String("/mem/hello.txt"), host), "HostPathForWrite refused");
	ok(fs::Exists(String("/mem/hello.txt")), "and nothing was harmed");

	fs::Unmount(String("mem"));
}

//--------------------------------------------------------------------------------
// raylib loaders over a disk with no real files (loadfile.cpp, fs::LoaderPath)
//--------------------------------------------------------------------------------

// A tiny 16-bit mono WAV, built by hand so the test needs no audio device.
static std::vector<unsigned char> tinyWav() {
	const int samples = 8;
	std::vector<unsigned char> w;
	auto put32 = [&](unsigned v) { for (int i = 0; i < 4; i++) w.push_back((unsigned char)(v >> (8 * i))); };
	auto put16 = [&](unsigned v) { w.push_back((unsigned char)v); w.push_back((unsigned char)(v >> 8)); };
	auto tag = [&](const char* t) { w.insert(w.end(), t, t + 4); };
	tag("RIFF"); put32(36 + samples * 2); tag("WAVE");
	tag("fmt "); put32(16); put16(1); put16(1); put32(22050); put32(44100); put16(2); put16(16);
	tag("data"); put32(samples * 2);
	for (int i = 0; i < samples; i++) put16((unsigned)(i * 1000));
	return w;
}

static std::string buildLoaderArchive() {
	std::string path = scratch + "/loaders.zip";
	Image img = GenImageColor(3, 2, RED);
	int pngSize = 0;
	unsigned char* png = ExportImageToMemory(img, ".png", &pngSize);
	UnloadImage(img);
	std::vector<unsigned char> wav = tinyWav();

	mz_zip_archive z;
	memset(&z, 0, sizeof(z));
	bool good = png != nullptr && mz_zip_writer_init_file(&z, path.c_str(), 0) != 0;
	const char* note = "a note";
	good = good && mz_zip_writer_add_mem(&z, "note.txt", note, strlen(note), MZ_DEFAULT_LEVEL);
	good = good && mz_zip_writer_add_mem(&z, "art/red.png", png, (size_t)pngSize, MZ_DEFAULT_LEVEL);
	good = good && mz_zip_writer_add_mem(&z, "tone.wav", wav.data(), wav.size(), MZ_DEFAULT_LEVEL);
	good = good && mz_zip_writer_finalize_archive(&z);
	mz_zip_writer_end(&z);
	if (png != nullptr) MemFree(png);
	if (!good) { printf("FAIL could not build %s\n", path.c_str()); failures++; }
	return path;
}

static int scriptHookCalls = 0;
static unsigned char* countingDataHook(const char* fileName, int* dataSize) {
	(void)fileName;
	scriptHookCalls++;
	*dataSize = 0;
	return nullptr;
}

static bool fileExists(const std::string& path) {
	struct stat st;
	return stat(path.c_str(), &st) == 0;
}

static void testLoaderHooksBeforeLatch() {
	printf("\n-- raylib loaders on a zip disk, before the latch --\n");
	InstallLoadFileHooks();
	fs::ZipBackend* zb = fs::ZipBackend::Open(String(buildLoaderArchive().c_str()));
	ok(zb != nullptr, "mount the loader archive");
	if (zb == nullptr) return;
	fs::Mount(String("zd"), zb);

	String host;
	ok(!fs::HostPath(String("/zd/note.txt"), host), "HostPath still declines a zip disk");
	String marked;
	ok(fs::LoaderPath(String("/zd/note.txt"), marked), "LoaderPath accepts it");
	ok(fs::IsMarkedPath(marked.c_str()), "with a marked path");
	ok(marked.c_str()[0] == '/', "that raylib takes for absolute");
	String real;
	ok(fs::LoaderPath(String("/usr/hello.txt"), real) && !fs::IsMarkedPath(real.c_str()), "a real disk still gets its real path");

	char* text = LoadFileText(marked.c_str());
	ok(text != nullptr && strcmp(text, "a note") == 0, "LoadFileText reads through fs");
	if (text) UnloadFileText(text);
	int size = 0;
	unsigned char* data = LoadFileData(marked.c_str(), &size);
	ok(data != nullptr && size == 6, "LoadFileData reads through fs");
	if (data) UnloadFileData(data);

	String target;
	ok(fs::MarkedPathTarget("/\x01vfs/zd/art/../note.txt", target), "a loader-joined \"..\" is folded");
	eq(target, "/zd/note.txt", "to the canonical path");
	ok(!fs::MarkedPathTarget("/\x01vfs/zd/../../x", target), "but not above the root");
	ok(!fs::MarkedPathTarget("/usr/hello.txt", target), "an unmarked path is not a target");

	// A script's callback is chained behind the host's, not in place of it.
	SetScriptLoadFileDataHook(countingDataHook);
	scriptHookCalls = 0;
	data = LoadFileData(marked.c_str(), &size);
	ok(data != nullptr && scriptHookCalls == 0, "a marked path never reaches the script's callback");
	if (data) UnloadFileData(data);
	data = LoadFileData((scratch + "/usr/hello.txt").c_str(), &size);
	ok(data == nullptr && scriptHookCalls == 1, "an unmarked one does");
	SetScriptLoadFileDataHook(nullptr);
	data = LoadFileData((scratch + "/usr/hello.txt").c_str(), &size);
	ok(data != nullptr && size == 12, "removing it restores the default, not a dead loader");
	if (data) UnloadFileData(data);
	data = LoadFileData(marked.c_str(), &size);
	ok(data != nullptr, "and marked paths still work");
	if (data) UnloadFileData(data);
}

static void testLoaderHooksSandboxed() {
	printf("\n-- raylib loaders on a zip disk, sandboxed --\n");
	String marked;
	ok(fs::LoaderPath(String("/zd/art/red.png"), marked), "LoaderPath for an image");
	Image img = LoadImage(marked.c_str());
	ok(img.data != nullptr && img.width == 3 && img.height == 2, "LoadImage from a zip disk");
	UnloadImage(img);

	ok(fs::LoaderPath(String("/zd/tone.wav"), marked), "LoaderPath for a sound");
	Wave wave = LoadWave(marked.c_str());
	ok(wave.data != nullptr && wave.frameCount == 8, "LoadWave from a zip disk");
	UnloadWave(wave);

	// What a loader that follows references does: join onto the marked path.
	char* text = LoadFileText("/\x01vfs/zd/art/../note.txt");
	ok(text != nullptr, "a reference joined onto a marked path resolves");
	if (text) UnloadFileText(text);
	text = LoadFileText("/\x01vfs/zd/../../outside/secret.txt");
	ok(text == nullptr, "one that climbs out does not");
	if (text) UnloadFileText(text);
	text = LoadFileText("/\x01vfs/usr/sub/../hello.txt");
	ok(text != nullptr, "a marked path may name a real disk too");
	if (text) UnloadFileText(text);

	// Unmarked paths: what a loader builds from a file's contents on a real
	// disk.  Only those inside a mount are let through.
	text = LoadFileText((scratch + "/usr/hello.txt").c_str());
	ok(text != nullptr, "an unmarked path inside a mount loads");
	if (text) UnloadFileText(text);
	text = LoadFileText((scratch + "/usr/sub/../../outside/secret.txt").c_str());
	ok(text == nullptr, "one that climbs out of the mount does not");
	if (text) UnloadFileText(text);
	text = LoadFileText((scratch + "/usr/escape/secret.txt").c_str());
	ok(text == nullptr, "nor one through a symlink out of it");
	if (text) UnloadFileText(text);
	text = LoadFileText((scratch + "/boot.ms").c_str());
	ok(text == nullptr, "nor the host files beside the disks");
	if (text) UnloadFileText(text);
	int size = 0;
	unsigned char* data = LoadFileData("/etc/hosts", &size);
	ok(data == nullptr, "nor anything else on the host");
	if (data) UnloadFileData(data);

	// A script callback installed before the latch would see real paths.
	SetScriptLoadFileDataHook(countingDataHook);
	scriptHookCalls = 0;
	data = LoadFileData((scratch + "/usr/hello.txt").c_str(), &size);
	ok(data != nullptr && scriptHookCalls == 0, "once sandboxed, the script's callback is bypassed");
	if (data) UnloadFileData(data);
	SetScriptLoadFileDataHook(nullptr);

	// StagedFile: for raylib functions that must have a real file.
	std::string stagedPath;
	{
		fs::StagedFile in;
		ok(in.OpenForRead(MiniScript::Value(String("/zd/note.txt"))), "stage a zip file for reading");
		stagedPath = in.Path();
		ok(!fs::IsMarkedPath(in.Path()) && fileExists(stagedPath), "as a real temporary file");
		ok(fs::GetFileName(String(in.Path())) == String("note.txt"), "keeping its name");
		std::vector<unsigned char> b = readHostBytes(stagedPath);
		ok(b.size() == 6 && memcmp(b.data(), "a note", 6) == 0, "with its contents");
	}
	ok(!fileExists(stagedPath), "removed when done");
	{
		fs::StagedFile out;
		ok(out.OpenForWrite(MiniScript::Value(String("/zd/art/written.txt"))), "stage a zip file for writing");
		stagedPath = out.Path();
		writeFile(stagedPath, "written by raylib");
		ok(out.Commit(true), "commit it");
	}
	ok(!fileExists(stagedPath), "staging removed after commit");
	String readBack;
	ok(fs::ReadText(String("/zd/art/written.txt"), readBack) && readBack == String("written by raylib"),
		"the write landed on the zip disk");
	{
		fs::StagedFile out;
		ok(out.OpenForWrite(MiniScript::Value(String("/zd/never.txt"))), "stage another");
		writeFile(out.Path(), "nope");
		ok(!out.Commit(false), "a failed writer commits nothing");
	}
	ok(!fs::Exists(String("/zd/never.txt")), "and nothing appears");
	{
		fs::StagedFile out;
		ok(out.OpenForWrite(MiniScript::Value(String("/usr/direct.txt"))), "a real disk is not staged");
		ok(strstr(out.Path(), "rlms-stage") == nullptr, "it gets the real path");
		writeFile(out.Path(), "direct");
		ok(out.Commit(true), "and commit is a no-op that reports success");
	}
	ok(fs::Exists(String("/usr/direct.txt")), "the direct write is there");
	{
		fs::StagedFile out;
		ok(!out.OpenForWrite(MiniScript::Value(String("/sys/nope.txt"))), "a read-only disk refuses");
	}
	{
		fs::StagedFile in;
		ok(!in.OpenForRead(MiniScript::Value(String("/zd/missing.txt"))), "staging a missing file fails");
	}

	fs::Unmount(String("zd"));
}

static void testLatchIsOneWay() {
	printf("\n-- the latch --\n");
	ok(fs::IsSandboxed(), "still sandboxed");
	// There is deliberately no way to test leaving: no such function exists.
	// If one is ever added, this comment is the thing that should have stopped it.
}

//--------------------------------------------------------------------------------

//--------------------------------------------------------------------------------
// Host write hook (what the web build uses to save browser storage)
//--------------------------------------------------------------------------------

static int hostWrites = 0;
static void countHostWrite() { hostWrites++; }

static void testHostWriteHook() {
	printf("\n-- host write hook\n");
	fs::SetHostWriteHook(countHostWrite);

	hostWrites = 0;
	ok(fs::WriteText(String("/usr/hook.txt"), String("x")).empty(), "write a file");
	ok(hostWrites == 1, "a file write is noted");
	ok(fs::MakeDir(String("/usr/hookdir")).empty(), "make a directory");
	ok(hostWrites == 2, "a new directory is noted");
	ok(fs::MoveOrCopy(String("/usr/hook.txt"), String("/usr/hookdir/hook.txt"), true, false).empty(), "rename");
	ok(hostWrites == 3, "a rename is noted");
	ok(fs::Delete(String("/usr/hookdir/hook.txt")).empty() && fs::Delete(String("/usr/hookdir")).empty(), "delete both");
	ok(hostWrites == 5, "each delete is noted");

	hostWrites = 0;
	ok(!fs::WriteText(String("/sys/nope.txt"), String("x")).empty(), "a read-only write fails");
	String text;
	ok(fs::ReadText(String("/usr/hello.txt"), text), "a read");
	ok(hostWrites == 0, "neither a failed write nor a read is noted");

	// HostPathForWrite: the caller writes later, so the note waits for the flush.
	String real;
	ok(fs::HostPathForWrite(String("/usr/later.txt"), real), "a write path");
	ok(hostWrites == 0, "handing out a write path notes nothing yet");
	fs::FlushDeferredHostWrite();
	ok(hostWrites == 1, "the flush notes it");
	fs::FlushDeferredHostWrite();
	ok(hostWrites == 1, "once");
	ok(fs::HostPath(String("/usr/hello.txt"), real), "a read path");
	fs::FlushDeferredHostWrite();
	ok(hostWrites == 1, "a read path defers nothing");

	// A zip disk notes the save of its archive.
	std::string zpath = scratch + "/hook.zip";
	static const unsigned char emptyZip[22] = { 'P', 'K', 5, 6 };
	FILE* f = fopen(zpath.c_str(), "wb");
	fwrite(emptyZip, 1, sizeof(emptyZip), f);
	fclose(f);
	fs::Backend* zip = fs::ZipBackend::Open(String(zpath.c_str()), true);
	ok(zip != nullptr, "open an empty archive");
	if (zip != nullptr) {
		fs::Mount(String("hookzip"), zip);
		hostWrites = 0;
		ok(fs::WriteText(String("/hookzip/a.txt"), String("a")).empty(), "write into the archive");
		ok(hostWrites == 1, "the archive save is noted");
		fs::Unmount(String("hookzip"));
	}

	fs::SetHostWriteHook(nullptr);
	hostWrites = 0;
	ok(fs::WriteText(String("/usr/hook2.txt"), String("x")).empty() && hostWrites == 0, "no hook, no call");
	fs::Delete(String("/usr/hook2.txt"));
}

int main() {
	MiniScript::GCManager::Init();
	MiniScript::value_init_constants();
	MiniScript::ErrorTypes::Init();
	SetTraceLogLevel(LOG_WARNING);

	buildScratch();
	printf("scratch: %s\n", scratch.c_str());

	testPathHelpers();
	testPassthroughBeforeLatch();

	// Everything past here runs sandboxed.
	fs::Mount(String("sys"), fs::RealDirBackend::Open(String((scratch + "/sys").c_str()), false));
	fs::Mount(String("usr"), fs::RealDirBackend::Open(String((scratch + "/usr").c_str()), true));
	fs::Mount(String("usr2"), fs::RealDirBackend::Open(String((scratch + "/usr2").c_str()), true));
	fs::Mount(String("hw"), fs::RealDirBackend::Open(String((scratch + "/sys").c_str()), false), /*listed*/ false);
	// /hw shares the sys directory here purely so there is something to read.
	writeFile(scratch + "/sys/bezel.png", "PNG");

	testMountsWorkBeforeLatch();
	testLoaderHooksBeforeLatch();

	fs::EnterSandbox();

	testNormalization();
	testCwd();
	testMountBoundaries();
	testSymlinkContainment();
	testReadOnlyEnforcement();
	testListing();
	testOpenFileModes();
	testOpenFilePersistence();
	testOpenFileWriting();
	testUtf8Reads();
	testMoveAndCopy();
	testZipDisk();
	testZipFromOtherTool();
	testReadOnlyZipFromBytes();
	testLoaderHooksSandboxed();
	testHostWriteHook();
	testLatchIsOneWay();

	fs::CloseAllMounts();

	printf("\n%d checks, %d failures\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
