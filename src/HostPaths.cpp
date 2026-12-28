//
//  HostPaths.cpp
//  raylib-miniscript
//
//  See HostPaths.h.  Like FileSystem.cpp, path work here is done in std::string
//  rather than MiniScript::String: byte-vs-codepoint indexing differs between
//  them, and paths are bytes.
//

#include "HostPaths.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/stat.h>

#if _WIN32 || _WIN64
	#define WINDOWS 1
	#include <windows.h>
	#include <direct.h>
	#define PATHSEP '\\'
	#define mkdir(p, m) _mkdir(p)
#elif defined(PLATFORM_WEB)
	#include <emscripten.h>
	#include <unistd.h>
	#define PATHSEP '/'
#else
	#include <pwd.h>
	#include <unistd.h>
	#define PATHSEP '/'
#endif

namespace hostpaths {

//--------------------------------------------------------------------------------
// App identity
//--------------------------------------------------------------------------------

// Function-local static: a String cannot safely be constructed at static-init
// time, before the runtime's string machinery exists.
static String& appIdStorage() {
	static String id("raylib-miniscript");
	return id;
}

static bool hasAppId = false;

void SetAppId(const String& appId) {
	if (appId.empty()) return;
	// A path component, not a path: an appId with a separator in it would put
	// preferences somewhere nobody expects, and "../.." would put them anywhere
	// at all.  This value comes from the app payload rather than from script, so
	// this is a typo check rather than a security boundary -- but it is cheap.
	std::string id(appId.c_str());
	if (id.find('/') != std::string::npos || id.find('\\') != std::string::npos
			|| id == "." || id == "..") {
		fprintf(stderr, "[hostpaths] ignoring invalid appId \"%s\"\n", id.c_str());
		return;
	}
	appIdStorage() = appId;
	hasAppId = true;
}

const String& AppId() { return appIdStorage(); }
bool HasAppId() { return hasAppId; }

//--------------------------------------------------------------------------------
// Helpers
//--------------------------------------------------------------------------------

#ifndef PLATFORM_WEB    // the web build names its directories outright

static std::string Join(const std::string& base, const std::string& leaf) {
	if (base.empty()) return leaf;
	if (leaf.empty()) return base;
	if (base[base.size() - 1] == PATHSEP) return base + leaf;
	return base + std::string(1, PATHSEP) + leaf;
}

static std::string EnvOrEmpty(const char* name) {
	const char* v = getenv(name);
	return (v != nullptr && *v != '\0') ? std::string(v) : std::string();
}

#endif

bool IsDirectory(const String& path) {
	struct stat st;
	if (stat(path.c_str(), &st) != 0) return false;
	return (st.st_mode & S_IFMT) == S_IFDIR;
}

bool Exists(const String& path) {
	struct stat st;
	return stat(path.c_str(), &st) == 0;
}

bool EnsureDir(const String& path) {
	std::string p(path.c_str());
	if (p.empty()) return false;

	// Walk the path making each missing component in turn.  Start past the root
	// so we never try to create "/" (or "C:\") itself.
	size_t i = 0;
	while (i < p.size() && p[i] == PATHSEP) i++;
#if WINDOWS
	if (p.size() >= 2 && p[1] == ':') i = 2;
	while (i < p.size() && p[i] == PATHSEP) i++;
#endif
	for (; i <= p.size(); i++) {
		if (i < p.size() && p[i] != PATHSEP) continue;
		std::string sofar = p.substr(0, i == 0 ? 1 : i);
		if (sofar.empty()) continue;
		struct stat st;
		if (stat(sofar.c_str(), &st) == 0) {
			if ((st.st_mode & S_IFMT) != S_IFDIR) return false;   // a file is in the way
		} else if (mkdir(sofar.c_str(), 0755) != 0) {
			return false;
		} else if (HostWriteHook() != nullptr) {
			HostWriteHook()();
		}
	}
	return true;
}

//--------------------------------------------------------------------------------
// Web: browser storage
//--------------------------------------------------------------------------------

#ifdef PLATFORM_WEB

// Make `path` in the in-memory file system, mount IDBFS on it, and start
// loading IndexedDB's copy into it.  hostpaths_storage_state then gives -1
// while that is under way, and after it 2 if the directory is backed by browser
// storage, 1 if it exists but will last only this session (IDBFS not linked in,
// or the browser refused storage), 0 if it could not be made.
// IDBFS names its database after the mount point, which is why the appId is
// in the path: two applications on one origin get two databases.
EM_JS(void, hostpaths_mount_storage, (const char* pathPtr), {
	const done = (state) => { Module.hostpathsStorageState = state; };
	Module.hostpathsStorageState = -1;
	const path = UTF8ToString(pathPtr);
	try { FS.mkdirTree(path); }
	catch (e) { console.warn(`[hostpaths] could not create ${path}: ${e}`); return done(0); }
	const idbfs = (typeof IDBFS !== 'undefined') ? IDBFS
	            : (FS.filesystems ? FS.filesystems.IDBFS : undefined);
	if (!idbfs) {
		console.warn('[hostpaths] IDBFS is not linked in; app data lasts only this session');
		return done(1);
	}
	try { FS.mount(idbfs, {}, path); }
	catch (e) { console.warn(`[hostpaths] could not mount browser storage: ${e}`); return done(1); }
	FS.syncfs(true, (err) => {
		if (err) {
			console.warn(`[hostpaths] browser storage unavailable (${err}); app data lasts only this session`);
			try { FS.unmount(path); FS.mkdirTree(path); } catch (e) {}
			return done(1);
		}
		Module.hostpathsStorageMounted = true;
		done(2);
	});
});

EM_JS(int, hostpaths_storage_state, (), { return Module.hostpathsStorageState; });

// Copy the in-memory file system out to IndexedDB.
//
// FS.syncfs is asynchronous, and two at once is an error (emscripten warns,
// and they can interleave), so at most one runs at a time.  A request that
// arrives while one is running marks another as pending, and the running one
// starts it when it finishes; any number of requests in that window share the
// one follow-up.  Every change is therefore followed by a sync that *starts*
// after it, which is the guarantee that matters -- and there is no deliberate
// delay: the first request after a quiet spell syncs at once.
//
// What this cannot do is finish before the page goes away.  A tab closed in
// the middle of a sync loses that sync's changes; IndexedDB itself stays
// consistent, since each sync is a transaction.
EM_JS(void, hostpaths_sync_storage, (), {
	if (!Module.hostpathsStorageMounted) return;
	if (Module.hostpathsSyncBusy) { Module.hostpathsSyncPending = true; return; }
	const run = () => {
		Module.hostpathsSyncBusy = true;
		Module.hostpathsSyncPending = false;
		FS.syncfs(false, (err) => {
			if (err) console.warn(`[hostpaths] could not save to browser storage: ${err}`);
			Module.hostpathsSyncBusy = false;
			if (Module.hostpathsSyncPending) run();
		});
	};
	run();
});

static void SyncStorage() { hostpaths_sync_storage(); }

void (*HostWriteHook())() { return &SyncStorage; }

String HomeDir() { return String(); }

static int storageState = -1;    // hostpaths_storage_state's answer, once settled

static std::string StorageDir() { return std::string("/appdata/") + AppId().c_str(); }

bool StorageReady() {
	if (storageState >= 0) return true;
	static bool started = false;
	std::string dir = StorageDir();
	if (!started) {
		started = true;
		hostpaths_mount_storage(dir.c_str());
	}
	storageState = hostpaths_storage_state();
	if (storageState == 2) fprintf(stderr, "[hostpaths] app data in browser storage at %s\n", dir.c_str());
	return storageState >= 0;
}

String AppDataDir() {
	if (!StorageReady()) {
		fprintf(stderr, "[hostpaths] app data asked for before browser storage was ready\n");
		return String();
	}
	if (storageState == 0) return String();
	return String(StorageDir().c_str());
}

String PrefsPath() { return String(); }

String DocumentsDir() { return AppDataDir(); }

String DownloadsDir() { return String(); }
String DesktopDir() { return String(); }
String VolumesDir() { return String(); }

#else // desktop

void (*HostWriteHook())() { return nullptr; }

bool StorageReady() { return true; }

//--------------------------------------------------------------------------------
// The directories themselves
//--------------------------------------------------------------------------------

String HomeDir() {
#if WINDOWS
	std::string h = EnvOrEmpty("USERPROFILE");
	if (h.empty()) {
		std::string drive = EnvOrEmpty("HOMEDRIVE");
		std::string path = EnvOrEmpty("HOMEPATH");
		if (!drive.empty() && !path.empty()) h = drive + path;
	}
	return String(h.c_str());
#else
	std::string h = EnvOrEmpty("HOME");
	if (h.empty()) {
		// HOME can be unset under launchd, cron, and some app bundles.
		struct passwd* pw = getpwuid(getuid());
		if (pw != nullptr && pw->pw_dir != nullptr) h = pw->pw_dir;
	}
	return String(h.c_str());
#endif
}

String AppDataDir() {
	std::string home(HomeDir().c_str());
	std::string id(AppId().c_str());
#if WINDOWS
	std::string base = EnvOrEmpty("APPDATA");
	if (base.empty()) base = Join(home, "AppData\\Roaming");
#elif defined(__APPLE__)
	std::string base = Join(home, "Library/Application Support");
#else
	std::string base = EnvOrEmpty("XDG_DATA_HOME");
	if (base.empty()) base = Join(home, ".local/share");
#endif
	if (base.empty()) return String();
	return String(Join(base, id).c_str());
}

String PrefsPath() {
	String dir = AppDataDir();
	if (dir.empty()) return String();
	return String(Join(std::string(dir.c_str()), "prefs.txt").c_str());
}

#if !WINDOWS && !defined(__APPLE__)
// Linux: honor the user's chosen folders, which the desktop environment
// records as shell-style assignments in user-dirs.dirs, e.g.
//   XDG_DOCUMENTS_DIR="$HOME/Documents"
static std::string XdgUserDir(const std::string& home, const char* name) {
	std::string configHome = EnvOrEmpty("XDG_CONFIG_HOME");
	if (configHome.empty()) configHome = Join(home, ".config");
	std::string path = Join(configHome, "user-dirs.dirs");

	FILE* f = fopen(path.c_str(), "r");
	if (f == nullptr) return std::string();

	std::string result;
	char line[1024];
	while (fgets(line, sizeof(line), f) != nullptr) {
		std::string s(line);
		size_t start = s.find_first_not_of(" \t");
		if (start == std::string::npos || s[start] == '#') continue;
		const std::string key = std::string(name) + "=";
		if (s.compare(start, key.size(), key) != 0) continue;
		std::string value = s.substr(start + key.size());
		while (!value.empty() && (value[value.size()-1] == '\n' || value[value.size()-1] == '\r'
				|| value[value.size()-1] == ' ' || value[value.size()-1] == '\t')) {
			value.erase(value.size() - 1);
		}
		if (value.size() >= 2 && value[0] == '"' && value[value.size()-1] == '"') {
			value = value.substr(1, value.size() - 2);
		}
		if (value.compare(0, 5, "$HOME") == 0) value = home + value.substr(5);
		result = value;
		break;
	}
	fclose(f);
	return result;
}
#endif

String DocumentsDir() {
	std::string home(HomeDir().c_str());
	if (home.empty()) return String();

#if !WINDOWS && !defined(__APPLE__)
	std::string xdg = XdgUserDir(home, "XDG_DOCUMENTS_DIR");
	if (!xdg.empty() && IsDirectory(String(xdg.c_str()))) return String(xdg.c_str());
#endif

	std::string docs = Join(home, "Documents");
	if (IsDirectory(String(docs.c_str()))) return String(docs.c_str());

	// No Documents folder at all (a headless account, or a locale where the
	// folder has another name we did not find).  The home directory is a poorer
	// place for a user disk, but it is a real one, and it always exists.
	return String(home.c_str());
}

// A well-known folder under home, or empty if this user has none.
static String UserFolder(const char* xdgName, const char* leaf) {
	std::string home(HomeDir().c_str());
	if (home.empty()) return String();
#if !WINDOWS && !defined(__APPLE__)
	std::string xdg = XdgUserDir(home, xdgName);
	if (!xdg.empty() && IsDirectory(String(xdg.c_str()))) return String(xdg.c_str());
#else
	(void)xdgName;
#endif
	std::string dir = Join(home, leaf);
	if (IsDirectory(String(dir.c_str()))) return String(dir.c_str());
	return String();
}

String DownloadsDir() { return UserFolder("XDG_DOWNLOAD_DIR", "Downloads"); }

String DesktopDir() { return UserFolder("XDG_DESKTOP_DIR", "Desktop"); }

String VolumesDir() {
#if WINDOWS
	return String();
#elif defined(__APPLE__)
	return String("/Volumes");
#else
	return String("/");
#endif
}

#endif // PLATFORM_WEB

} // namespace hostpaths
