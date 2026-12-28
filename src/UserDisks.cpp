//
//  UserDisks.cpp
//  raylib-miniscript
//
//  See UserDisks.h.
//

#include "UserDisks.h"
#include "HostPaths.h"
#include "FileSystem.h"
#include "loadfile.h"
#include "raylib.h"

#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#if _WIN32 || _WIN64
	#define PATHSEP '\\'
#else
	#define PATHSEP '/'
#endif

namespace userdisks {

//--------------------------------------------------------------------------------
// Module state
//--------------------------------------------------------------------------------

// Function-local statics: a String cannot safely be constructed at static-init
// time, before the runtime's string machinery exists.

static Args& args() { static Args a; return a; }
static String& defaultDiskName() { static String s; return s; }
static String& usrImage() { static String s; return s; }
static String& usr2Image() { static String s; return s; }
static bool rememberDisks = true;
static String& payloadDirStorage() { static String s; return s; }
static std::vector<DroppedFile>& dropQueue() { static std::vector<DroppedFile> q; return q; }
static float dropX = 0.0f;
static float dropY = 0.0f;

static void Log(const char* fmt, ...) {
	// Mount activity goes to the host log, like every other fs diagnostic: it
	// names host paths, which script must never see.
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "[disks] ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
}

//--------------------------------------------------------------------------------
// key=value files (preferences, and the host options file)
//--------------------------------------------------------------------------------

struct KeyValue {
	std::string key;
	std::string value;
};

static void TrimAscii(std::string& s) {
	size_t start = s.find_first_not_of(" \t\r\n");
	if (start == std::string::npos) { s.clear(); return; }
	size_t end = s.find_last_not_of(" \t\r\n");
	s = s.substr(start, end - start + 1);
}

// Deliberately minimal: one key=value per line, '#' comments, no escaping, no
// quoting.  Values are host paths, which may contain anything except a newline
// -- and a path with a newline in it is not worth a format for.
static void ParseKeyValues(const char* text, std::vector<KeyValue>& out) {
	const char* p = text;
	while (*p) {
		const char* eol = strchr(p, '\n');
		std::string s = eol ? std::string(p, (size_t)(eol - p)) : std::string(p);
		p = eol ? eol + 1 : p + s.size();
		if (!s.empty() && s[0] == '#') continue;
		size_t eq = s.find('=');
		if (eq == std::string::npos) continue;
		KeyValue kv;
		kv.key = s.substr(0, eq);
		kv.value = s.substr(eq + 1);
		TrimAscii(kv.key);
		TrimAscii(kv.value);
		if (kv.key.empty()) continue;
		out.push_back(kv);
	}
}

// The whole of a host file, malloc'd with a NUL after it; null if unreadable.
static unsigned char* ReadWholeFile(const char* path, long* outLength) {
	*outLength = 0;
	FILE* f = fopen(path, "rb");
	if (f == nullptr) return nullptr;
	std::vector<unsigned char> buf;
	unsigned char chunk[8192];
	size_t n;
	while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) buf.insert(buf.end(), chunk, chunk + n);
	fclose(f);
	unsigned char* data = (unsigned char*)malloc(buf.size() + 1);
	if (data == nullptr) return nullptr;
	if (!buf.empty()) memcpy(data, buf.data(), buf.size());
	data[buf.size()] = '\0';
	*outLength = (long)buf.size();
	return data;
}

static bool ReadKeyValueFile(const String& path, std::vector<KeyValue>& out) {
	long length;
	unsigned char* text = ReadWholeFile(path.c_str(), &length);
	if (text == nullptr) return false;
	ParseKeyValues((const char*)text, out);
	free(text);
	return true;
}

// A file from the app payload, malloc'd with a NUL after it; null if absent.
// On desktop the payload is a host directory.  On web it is the file package
// in the in-memory file system if one is loaded, and otherwise -- or for a
// file deliberately left out of the package, like a large disk image -- the
// server the page came from.
static unsigned char* ReadPayloadFile(const String& path, long* outLength) {
#ifdef PLATFORM_WEB
	int size = 0;
	unsigned char* data = ReadMemFile(path.c_str(), &size);
	if (data == nullptr) data = FetchFile(path.c_str(), &size);
	*outLength = size;
	return data;
#else
	return ReadWholeFile(path.c_str(), outLength);
#endif
}

static std::string Lookup(const std::vector<KeyValue>& kvs, const char* key) {
	for (size_t i = 0; i < kvs.size(); i++) {
		if (kvs[i].key == key) return kvs[i].value;
	}
	return std::string();
}

//--------------------------------------------------------------------------------
// Preferences
//--------------------------------------------------------------------------------
//
// Two keys, "usr" and "usr2", each the host path of what is mounted there.
// Written when the user mounts something and removed when they unmount it, so
// the file is a record of the user's standing choice rather than a log of every
// disk that was ever in the drive.  That is what makes "unmount, quit,
// relaunch" mean what a user expects.

static std::vector<KeyValue>& prefs() {
	static std::vector<KeyValue> p;
	static bool loaded = false;
	if (!loaded) {
		loaded = true;
		String path = hostpaths::PrefsPath();
		if (!path.empty()) ReadKeyValueFile(path, p);
	}
	return p;
}

static bool WritePrefs() {
	String dir = hostpaths::AppDataDir();
	String path = hostpaths::PrefsPath();
	if (dir.empty() || path.empty()) return false;
	if (!hostpaths::EnsureDir(dir)) {
		Log("could not create %s; preferences not saved", dir.c_str());
		return false;
	}
	// Without an appId of its own, an app's preferences are every such app's:
	// one game's remembered disk turns up in the next.  Say so, once.
	static bool warned = false;
	if (!hostpaths::HasAppId() && !warned) {
		warned = true;
		Log("warning: no appId in hostopts.txt, so these preferences (%s) are shared"
			" with every other app that has none", path.c_str());
	}
	FILE* f = fopen(path.c_str(), "w");
	if (f == nullptr) {
		Log("could not write %s", path.c_str());
		return false;
	}
	fprintf(f, "# raylib-miniscript preferences for %s.  Edited by the app; safe to delete.\n",
		hostpaths::AppId().c_str());
	std::vector<KeyValue>& p = prefs();
	for (size_t i = 0; i < p.size(); i++) {
		fprintf(f, "%s=%s\n", p[i].key.c_str(), p[i].value.c_str());
	}
	fclose(f);
	return true;
}

static void SetPref(const char* key, const String& value) {
	std::vector<KeyValue>& p = prefs();
	for (size_t i = 0; i < p.size(); i++) {
		if (p[i].key == key) {
			p[i].value = value.c_str();
			WritePrefs();
			return;
		}
	}
	KeyValue kv;
	kv.key = key;
	kv.value = value.c_str();
	p.push_back(kv);
	WritePrefs();
}

static void RemovePref(const char* key) {
	std::vector<KeyValue>& p = prefs();
	for (size_t i = 0; i < p.size(); i++) {
		if (p[i].key == key) {
			p.erase(p.begin() + i);
			WritePrefs();
			return;
		}
	}
}

static String GetPref(const char* key) {
	if (args().ignorePrefs) return String();
	return String(Lookup(prefs(), key).c_str());
}

//--------------------------------------------------------------------------------
// Command line and host options
//--------------------------------------------------------------------------------

Args ParseArgs(int argc, char* argv[]) {
	Args result;
	for (int i = 1; i < argc; i++) {
		const char* a = argv[i];
		if (strcmp(a, "-usr") == 0 && i + 1 < argc) {
			result.usrPath = String(argv[++i]);
		} else if (strcmp(a, "-usr2") == 0 && i + 1 < argc) {
			result.usr2Path = String(argv[++i]);
		} else if (strcmp(a, "--ignore-prefs") == 0) {
			result.ignorePrefs = true;
		} else if (strcmp(a, "--profile") == 0 && i + 1 < argc) {
			result.profileBase = String(argv[++i]);
		} else if (strcmp(a, "--profile-interval") == 0 && i + 1 < argc) {
			result.profileInterval = atoi(argv[++i]);
		} else if (result.scriptPath.empty()) {
			result.scriptPath = String(a);
		} else {
			result.scriptArgs.push_back(String(a));
		}
	}
	return result;
}

void SetArgs(const Args& a) { args() = a; }

// An image path from hostopts.txt: relative to the payload directory, and
// inside it.  This comes from the payload, not from script, so it is a typo
// check rather than a security boundary.
static bool IsPayloadRelative(const std::string& p) {
	if (p.empty() || p[0] == '/' || p[0] == '\\') return false;
	if (p.find(':') != std::string::npos) return false;     // a drive letter or a URL
	if (p == ".." || p.compare(0, 3, "../") == 0 || p.find("/../") != std::string::npos
			|| (p.size() >= 3 && p.compare(p.size() - 3, 3, "/..") == 0)) return false;
	return true;
}

static void SetImageOption(const std::vector<KeyValue>& opts, const char* key, String& out) {
	std::string v = Lookup(opts, key);
	if (v.empty()) return;
	if (!IsPayloadRelative(v)) {
		Log("ignoring %s=%s: must be a path inside the payload directory", key, v.c_str());
		return;
	}
	out = String(v.c_str());
}

void LoadHostOptions(const String& payloadDir) {
	if (payloadDir.empty()) return;
	payloadDirStorage() = payloadDir;
	std::string path = std::string(payloadDir.c_str()) + PATHSEP + "hostopts.txt";
	std::vector<KeyValue> opts;
#ifdef PLATFORM_WEB
	// From the file package if there is one, else fetched.  raylib's loader
	// rather than ReadPayloadFile: it already knows not to fetch when a package
	// is loaded, and a missing hostopts.txt is the normal case.
	char* text = LoadFileText(path.c_str());
	if (text == nullptr) return;   // no file: nothing to say
	ParseKeyValues(text, opts);
	UnloadFileText(text);
#else
	if (!ReadKeyValueFile(String(path.c_str()), opts)) return;   // no file: nothing to say
#endif

	std::string appId = Lookup(opts, "appId");
	if (!appId.empty()) hostpaths::SetAppId(String(appId.c_str()));

	std::string disk = Lookup(opts, "defaultDisk");
	if (!disk.empty()) defaultDiskName() = String(disk.c_str());

	SetImageOption(opts, "usrImage", usrImage());
	SetImageOption(opts, "usr2Image", usr2Image());

	std::string remember = Lookup(opts, "rememberDisks");
	if (remember == "0" || remember == "false" || remember == "no") rememberDisks = false;

	Log("host options: appId=%s defaultDisk=%s usrImage=%s usr2Image=%s%s",
		hostpaths::AppId().c_str(), disk.empty() ? "(none)" : disk.c_str(),
		usrImage().empty() ? "(none)" : usrImage().c_str(),
		usr2Image().empty() ? "(none)" : usr2Image().c_str(),
		rememberDisks ? "" : " rememberDisks=0");
}

//--------------------------------------------------------------------------------
// Mounting
//--------------------------------------------------------------------------------

bool IsUserMountName(const String& name) {
	return name == "usr" || name == "usr2";
}

static const char* PrefKeyFor(const String& mountName) {
	if (mountName == "usr") return "usr";
	if (mountName == "usr2") return "usr2";
	return nullptr;
}

bool MountHostPath(const String& mountName, const String& hostPath, bool remember) {
	if (!IsUserMountName(mountName)) {
		Log("refusing to mount /%s: only /usr and /usr2 are user disks", mountName.c_str());
		return false;
	}
	if (hostPath.empty()) return false;

	if (!hostpaths::Exists(hostPath)) {
		Log("nothing at %s", hostPath.c_str());
		return false;
	}

	// A folder is a disk; so is a zip archive, recognized by its signature
	// rather than its extension, so a disk file may be named anything.  Both
	// are writable -- except an archive on web, which can only be a dropped
	// file's in-memory copy: saving to that would look like it worked and be
	// gone on reload.  Anything else is simply not a disk.
#ifdef PLATFORM_WEB
	const bool archiveWritable = false;
	remember = false;    // nothing here outlives the page; see HostPaths.h
#else
	const bool archiveWritable = true;
#endif
	fs::Backend* backend = nullptr;
	if (hostpaths::IsDirectory(hostPath)) {
		backend = fs::RealDirBackend::Open(hostPath, /*writable*/ true);
	} else if (fs::ZipBackend::LooksLikeZip(hostPath)) {
		backend = fs::ZipBackend::Open(hostPath, archiveWritable);
	} else {
		Log("%s is neither a folder nor a zip archive", hostPath.c_str());
		return false;
	}
	if (backend == nullptr) {
		Log("could not open %s", hostPath.c_str());
		return false;
	}

	fs::Mount(mountName, backend);
	Log("mounted /%s from %s", mountName.c_str(), hostPath.c_str());

	// Remember the canonical path rather than the one we were handed: a relative
	// path or one full of symlinks would not survive a change of working
	// directory, and preferences outlive the process that wrote them.
	if (remember && rememberDisks) {
		String canonical = backend->SourcePath();
		SetPref(PrefKeyFor(mountName), canonical.empty() ? hostPath : canonical);
	}
	return true;
}

bool MountBytes(const String& mountName, const unsigned char* data, long length) {
	if (!IsUserMountName(mountName)) {
		Log("refusing to mount /%s: only /usr and /usr2 are user disks", mountName.c_str());
		return false;
	}
	if (data == nullptr || length <= 0) return false;
	fs::Backend* backend = fs::ZipBackend::FromBytes(data, length);   // keeps its own copy
	if (backend == nullptr) {
		Log("those bytes are not a zip archive");
		return false;
	}
	fs::Mount(mountName, backend);
	Log("mounted /%s from %ld bytes in memory (read-only)", mountName.c_str(), length);
	return true;
}

bool MountAppData(const String& mountName, const String& subfolder) {
	if (!IsUserMountName(mountName)) {
		Log("refusing to mount /%s: only /usr and /usr2 are user disks", mountName.c_str());
		return false;
	}

	// A single path component, and nothing clever.  This value can come from
	// script, so this check -- not the caller's good intentions -- is what keeps
	// the mount inside our own application data directory.
	std::string sub(subfolder.c_str());
	if (sub.empty() || sub == "." || sub == ".."
			|| sub.find('/') != std::string::npos
			|| sub.find('\\') != std::string::npos
			|| sub[0] == '.') {
		Log("invalid app data folder name");
		return false;
	}

	String base = hostpaths::AppDataDir();
	if (base.empty()) {
		Log("no application data directory on this system");
		return false;
	}
	std::string full = std::string(base.c_str()) + PATHSEP + sub;
	if (!hostpaths::EnsureDir(String(full.c_str()))) {
		Log("could not create %s", full.c_str());
		return false;
	}

	// Not remembered: this is the application's own decision, made afresh every
	// run, and writing it to preferences would make a program's temporary mount
	// outlive the program.
	return MountHostPath(mountName, String(full.c_str()), /*remember*/ false);
}

bool UnmountUserDisk(const String& mountName) {
	if (!IsUserMountName(mountName)) {
		Log("refusing to unmount /%s", mountName.c_str());
		return false;
	}
	bool wasMounted = fs::Unmount(mountName);
	if (rememberDisks) RemovePref(PrefKeyFor(mountName));
	if (wasMounted) Log("unmounted /%s", mountName.c_str());
	return wasMounted;
}

//--------------------------------------------------------------------------------
// Boot
//--------------------------------------------------------------------------------

// A disk image the host ships in its payload, mounted read-only.  Read whole
// and mounted from memory, which is what lets the same code serve the web,
// where it may have come over the network.  Not remembered: it is the host's
// default, not the user's choice.
static bool MountPayloadImage(const String& mountName, const String& relPath) {
	if (relPath.empty()) return false;
	std::string path = std::string(payloadDirStorage().c_str()) + PATHSEP + relPath.c_str();
	long length = 0;
	unsigned char* data = ReadPayloadFile(String(path.c_str()), &length);
	if (data == nullptr) {
		Log("disk image %s not found", path.c_str());
		return false;
	}
	fs::Backend* backend = fs::ZipBackend::FromBytes(data, length);   // keeps its own copy
	free(data);
	if (backend == nullptr) {
		Log("%s is not a zip archive", path.c_str());
		return false;
	}
	fs::Mount(mountName, backend);
	Log("mounted /%s from disk image %s (read-only)", mountName.c_str(), path.c_str());
	return true;
}

static bool MountDefaultDisk() {
	const String& name = defaultDiskName();
	if (name.empty()) return false;    // host did not ask for one

	String docs = hostpaths::DocumentsDir();
	if (docs.empty()) return false;
	std::string full = std::string(docs.c_str()) + PATHSEP + std::string(name.c_str());

	bool existed = hostpaths::Exists(String(full.c_str()));
	if (!hostpaths::EnsureDir(String(full.c_str()))) {
		Log("could not create default disk at %s", full.c_str());
		return false;
	}
	if (!existed) Log("created a new user disk at %s", full.c_str());

	// Always a folder.  MountHostPath would accept an archive here just as
	// well, should a host ever want its default disk to be a single file.
	return MountHostPath("usr", String(full.c_str()), /*remember*/ false);
}

bool ReadyToMountAtBoot() {
	// Only a default disk lives there; without one, leave the storage alone.
	return defaultDiskName().empty() || hostpaths::StorageReady();
}

void MountAtBoot() {
	// A disk named on the command line is the user's choice like any other, so
	// it is remembered -- unless this run was told to leave preferences alone.
	const bool rememberArgs = !args().ignorePrefs;

	// /usr: command line wins over preferences, which win over the default disk.
	if (!args().usrPath.empty()) {
		if (!MountHostPath("usr", args().usrPath, rememberArgs)) {
			Log("-usr %s could not be mounted", args().usrPath.c_str());
		}
	} else {
		String remembered = rememberDisks ? GetPref("usr") : String();
		if (!remembered.empty() && !MountHostPath("usr", remembered, /*remember*/ false)) {
			// The remembered disk is gone: an ejected volume, a deleted folder,
			// a renamed one.  We deliberately do not create a fresh disk at that
			// path, because doing so either fails confusingly or leaves a stray
			// disk on a drive the user will remount later.  Falling back to the
			// default disk keeps the machine usable.
			Log("remembered /usr (%s) is gone; falling back to the default disk",
				remembered.c_str());
		}
		if (fs::MountedBackend("usr") == nullptr) MountPayloadImage("usr", usrImage());
		if (fs::MountedBackend("usr") == nullptr) MountDefaultDisk();
	}

	// /usr2: no default disk.  A second disk is something the user asked for,
	// or the host shipped, and an empty second drive is the normal state.
	if (!args().usr2Path.empty()) {
		if (!MountHostPath("usr2", args().usr2Path, rememberArgs)) {
			Log("-usr2 %s could not be mounted", args().usr2Path.c_str());
		}
	} else {
		String remembered = rememberDisks ? GetPref("usr2") : String();
		if (!remembered.empty() && !MountHostPath("usr2", remembered, /*remember*/ false)) {
			Log("remembered /usr2 (%s) could not be mounted", remembered.c_str());
		}
	}
	if (fs::MountedBackend("usr2") == nullptr) MountPayloadImage("usr2", usr2Image());
}

//--------------------------------------------------------------------------------
// Dropped files
//--------------------------------------------------------------------------------

void PollDroppedFiles() {
	// IsFileDropped touches raylib's window state, which does not exist until
	// the script opens a window.
	if (!IsWindowReady() || !IsFileDropped()) return;

	// Every desktop GLFW backend sets the cursor position from the drop before
	// delivering the file list -- performDragOperation on macOS, DragQueryPoint
	// under WM_DROPFILES on Windows, XdndPosition on X11 -- so this is the drop
	// point, not wherever the mouse happened to be last.  (Emscripten's GLFW
	// is not known to, so on web this may be the last position the page saw
	// the mouse move to, which during a drag can be stale.)  It is also all the context
	// a drop carries: no modifier state reaches a window that has not been
	// receiving key events, which is the case throughout a drag from another
	// application.
	Vector2 pos = GetMousePosition();
	dropX = pos.x;
	dropY = pos.y;

	FilePathList files = LoadDroppedFiles();
	std::vector<DroppedFile>& q = dropQueue();
	q.clear();     // a new drop replaces the old one; see ClearDroppedFiles
	for (unsigned int n = 0; n < files.count; n++) {
		DroppedFile f;
		f.hostPath = String(files.paths[n]);
		const char* base = GetFileName(files.paths[n]);
		f.name = String(base != nullptr ? base : files.paths[n]);
		f.isDirectory = hostpaths::IsDirectory(f.hostPath);
		q.push_back(f);
	}
	UnloadDroppedFiles(files);
}

const std::vector<DroppedFile>& DroppedFiles() { return dropQueue(); }

void DropPosition(float& outX, float& outY) { outX = dropX; outY = dropY; }

void ClearDroppedFiles() { dropQueue().clear(); }

bool MountDropped(int index, const String& mountName) {
	std::vector<DroppedFile>& q = dropQueue();
	if (index < 0 || index >= (int)q.size()) {
		// Almost always a handler that cleared the queue before mounting from
		// it, which otherwise looks exactly like an unmountable disk.
		Log("no dropped file at index %d (%d in the queue)", index, (int)q.size());
		return false;
	}
	// A drop is the user naming this target, so it is remembered, exactly as a
	// choice made through a file picker would be.
	return MountHostPath(mountName, q[index].hostPath, /*remember*/ true);
}

} // namespace userdisks
