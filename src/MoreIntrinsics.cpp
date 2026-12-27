//
//  MoreIntrinsics.cpp
//  raylib-miniscript
//
//  Additional intrinsics (import, exit, env, shellArgs, date/time) for the MiniScript environment.
//

#include "MoreIntrinsics.h"
#include "FileSystem.h"
#include "RaylibTypes.h"
#include "raylib.h"
#include "miniscript.h"
#include "macros.h"
#include "loadfile.h"
#include "InterpModule.h"
#include "ShellIntrinsics.g.h"
#include <map>
#include <set>
#include <string>
#include <cstring>

#ifdef PLATFORM_WEB
#include <emscripten/emscripten.h>
#include <emscripten/fetch.h>
#else
#include <cstdlib>
#ifdef __APPLE__
#include <mach-o/dyld.h>	// (for _NSGetExecutablePath)
#endif
#ifndef _WIN32
extern "C" {
	// list of environment variables provided by C standard library:
	extern char **environ;
}
#endif
// (On Windows, <cstdlib> declares environ itself, as a macro.)
#endif

// Host (malloc) heap introspection, for leak diagnostics.  Every platform we
// ship on can report how many bytes are currently handed out by the allocator;
// there is just no single standard spelling for it.
#if defined(__APPLE__)
	#include <malloc/malloc.h>
#elif defined(__EMSCRIPTEN__) || defined(__linux__)
	#include <malloc.h>
#endif

// Separator between entries in MS_IMPORT_PATH.  We write ':' on all platforms,
// matching MiniScript 1.x and command-line MiniScript 2; ';' is also accepted
// when parsing (see FindPathSep).
#define PATH_SEP_STR ":"

using namespace MiniScript;

//--------------------------------------------------------------------------------
// Environment variable support
//--------------------------------------------------------------------------------

// The `env` map as a Value: wrapped and GC-rooted once, at the moment the
// dictionary below is built.  A host ValueDict is NOT reachable by the GC on
// its own, so a dictionary filled at startup but not wrapped until script first
// names `env` is unreachable in between, and a collection in that window frees
// its keys and values.  (The symptom is an `env` whose longer keys have turned
// into empty strings and fragments of unrelated strings.)  Wrapping and rooting
// at build time closes that window; GCManager::Init runs at the top of main, so
// this is safe even though it happens before InitMiniScript.
//
// The map shares the dictionary's storage, so later setEnvVar writes show
// through it, and the env intrinsic can return it directly.
static Value envMapValue;

// Get a reference to the shared environment map.
// On desktop, initialized from the OS environment on first call.
// On web, starts empty (populated via setEnvVar).
static ValueDict& envMapRef() {
	// New(), not a default-constructed dict: that has no storage until the first
	// write, so on web (nothing to read from the OS) the wrapped map would not
	// share storage with the later setEnvVar writes and `env` would stay empty.
	static ValueDict envMap = ValueDict::New();
	static bool initialized = false;
	if (!initialized) {
		initialized = true;
#ifndef PLATFORM_WEB
		// Read all current environment variables from the OS
		for (char **current = environ; *current; current++) {
			char* eqPos = strchr(*current, '=');
			if (!eqPos) continue;
			String varName(*current, eqPos - *current);
			String valueStr(eqPos+1);
			envMap.SetValue(varName, valueStr);
		}
#endif
		envMapValue = GCManager::NewMapFromDict(envMap);  // shares envMap's storage
		GCManager::AddRoot(envMapValue);
	}
	return envMap;
}

static void setEnvVar(const char* key, const char* value) {
#ifndef PLATFORM_WEB
	#if defined(_WIN32)
		_putenv_s(key, value);
	#else
		setenv(key, value, 1);
	#endif
#endif
	// Always update the in-memory map (essential for web; keeps desktop in sync)
	envMapRef().SetValue(String(key), String(value));
}

static ValueDict getEnvMap() {
	return envMapRef();
}

// Expand any occurrences of $VAR, $(VAR) or ${VAR} on all platforms,
// and also of %VAR% under Windows only, using variables from getEnvMap().
static String ExpandVariables(String path) {
	int p0, p1;
	int len = path.LengthB();
	ValueDict envMap = getEnvMap();
	while (true) {
		p0 = path.IndexOfB("${");
		if (p0 >= 0) {
			for (p1=p0+1; p1<len && path[p1] != '}'; p1++) {}
			if (p1 < len) {
				String varName = path.SubstringB(p0 + 2, p1 - p0 - 2);
				path = path.Substring(0, p0) + envMap.Lookup(varName, Value::emptyString).ToString() + path.SubstringB(p1 + 1);
				len = path.LengthB();
				continue;
			}
		}
		p0 = path.IndexOfB("$(");
		if (p0 >= 0) {
			for (p1=p0+1; p1<len && path[p1] != ')'; p1++) {}
			if (p1 < len) {
				String varName = path.SubstringB(p0 + 2, p1 - p0 - 2);
				path = path.Substring(0, p0) + envMap.Lookup(varName, Value::emptyString).ToString() + path.SubstringB(p1 + 1);
				len = path.LengthB();
				continue;
			}
		}
#if defined(_WIN32)
		p0 = path.IndexOfB("%");
		if (p0 >= 0) {
			for (p1=p0+1; p1<len && path[p1] != '%'; p1++) {}
			if (p1 < len) {
				String varName = path.SubstringB(p0 + 1, p1 - p0 - 1);
				path = path.Substring(0, p0) + envMap.Lookup(varName, Value::emptyString).ToString() + path.SubstringB(p1 + 1);
				len = path.LengthB();
				continue;
			}
		}
#endif
		p0 = path.IndexOfB("$");
		if (p0 >= 0) {
			// variable continues until non-alphanumeric char
			p1 = p0+1;
			while (p1 < len) {
				char c = path[p1];
				if (c < '0' || (c > '9' && c < 'A') || (c > 'Z' && c < '_') || c == '`' || c > 'z') break;
				p1++;
			}
			String varName = path.SubstringB(p0 + 1, p1 - p0 - 1);
			path = path.Substring(0, p0) + envMap.Lookup(varName, Value::emptyString).ToString() + path.SubstringB(p1);
			len = path.LengthB();
			continue;
		}
		break;
	}
	return path;
}

//--------------------------------------------------------------------------------
// Shell arguments
//--------------------------------------------------------------------------------

// The script path and the command-line arguments after it, as plain strings until
// script first asks for them.  The list Value is then built, frozen (as in
// command-line MiniScript 2), and rooted in one step, so there is no window in
// which it exists but is unreachable -- the same trap envMapValue avoids.
static std::vector<String> shellArgStrings;
static Value shellArgsValue;

void SetShellArgs(const std::vector<String>& args) {
	shellArgStrings = args;
}

static IntrinsicResult intrinsic_shellArgs(Context context, IntrinsicResult partialResult) {
	if (shellArgsValue.IsNull()) {
		ValueList list;
		for (size_t i = 0; i < shellArgStrings.size(); i++) list.Add(Value(shellArgStrings[i]));
		shellArgsValue = DynamicList(list);
		shellArgsValue.Freeze();
		GCManager::AddRoot(shellArgsValue);
	}
	return IntrinsicResult(shellArgsValue);
}

static IntrinsicResult intrinsic_env(Context context, IntrinsicResult partialResult) {
	// One map with stable identity (scripts may hold onto it), built and rooted
	// by envMapRef; calling it here is what guarantees that has happened.  Note:
	// unlike MS1, assigning to a member of this map from script does NOT
	// propagate to the OS environment (MS2 dropped the map assign-override
	// hook); host code changes the OS env via setEnvVar().
	// The trusted interpreter gets a map of its own instead.  This map is
	// shared by every other VM and deliberately left unfrozen, so anything in
	// it may have been put there by a sandboxed program -- and a function
	// found here and called by trusted code would run with its privilege.
	Value trustedEnv = TrustedEnvFor(context);
	if (!trustedEnv.IsNull()) return IntrinsicResult(trustedEnv);
	envMapRef();
	return IntrinsicResult(envMapValue);
}

static bool IsAlpha(char c) {
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

// Find the separator ending the MS_IMPORT_PATH entry that starts at `entry`,
// or null if that entry runs to the end of the string.  Both ';' and ':'
// separate entries on all platforms, except that a ':' forming a Windows drive
// letter (the second character of an entry, as in "C:\lib") is part of the
// path rather than a separator.
static const char* FindPathSep(const char* entry) {
	for (const char* p = entry; *p; p++) {
		if (*p == ';') return p;
		if (*p != ':') continue;
		bool driveLetter = (p == entry + 1) && IsAlpha(entry[0])
			&& (p[1] == '/' || p[1] == '\\');
		if (!driveLetter) return p;
	}
	return nullptr;
}

// If we were launched through a symlink to the executable, get the directory
// containing the real one; otherwise, return an empty string.
//
// This matters only on macOS, where MS_EXE_DIR is then the directory of the
// symlink.  On Linux, it comes from /proc/self/exe, which is already resolved.
static String GetSymlinkedExeDir() {
#ifdef __APPLE__
	uint32_t size = 0;
	_NSGetExecutablePath(nullptr, &size);	// (just gets the needed size)
	std::string path(size, '\0');
	if (_NSGetExecutablePath(&path[0], &size) != 0) return String();
	path.resize(strlen(path.c_str()));
	size_t slash = path.rfind('/');
	if (slash == std::string::npos) return String();

	// Compare the directory of the resolved executable to the resolved directory
	// of the path as given.  These differ only if the last step is a symlink to
	// somewhere else; symlinks earlier in the path don't matter.
	char* realExe = realpath(path.c_str(), nullptr);
	char* givenDir = realpath(path.substr(0, slash + 1).c_str(), nullptr);
	std::string result;
	if (realExe && givenDir) {
		std::string realDir(realExe);
		realDir.resize(realDir.rfind('/'));
		if (realDir != givenDir) result = realDir;
	}
	free(realExe);
	free(givenDir);
	return String(result.c_str());
#else
	return String();
#endif
}

// Import directories, frozen at the moment the sandbox latches.
//
// These are the *boot* search path: real host directories, chosen by the host,
// and the only ones there are until the latch.  `env` is a writable map, so
// without freezing them a program could set env.MS_IMPORT_PATH = "/etc" and
// then `import "passwd"` to read any .ms file on the disk.  Narrow, but an
// escape.  Freezing also covers MS_EXE_DIR and MS_SCRIPT_DIR, which the path is
// written in terms of.
//
// After the latch these are not used at all; see GetVirtualImportDirs.
static std::vector<String>& frozenImportDirs() {
	static std::vector<String> dirs;
	return dirs;
}
static bool importPathFrozen = false;

static String GetImportDirFromEnv(int index) {
	String importPath = ExpandVariables(String("$MS_IMPORT_PATH"));
	const char* start = importPath.c_str();
	int current = 0;
	while (true) {
		const char* sep = FindPathSep(start);
		long dirLen = sep ? (long)(sep - start) : (long)strlen(start);
		if (dirLen > 0) {
			if (current == index) return String(start, dirLen);
			current++;
		}
		if (!sep) break;
		start = sep + 1;
	}
	return String();
}

// Get the import search directory at the given index.  Returns empty string if
// the index is out of range.
static String GetImportDir(int index) {
	if (importPathFrozen) {
		std::vector<String>& dirs = frozenImportDirs();
		if (index < 0 || index >= (int)dirs.size()) return String();
		return dirs[index];
	}
	return GetImportDirFromEnv(index);
}

// Import directories once sandboxed: the virtual paths in env.importPaths,
// read from the *calling* VM's globals so that a child interpreter with its own
// `env` map searches its own paths.  A typical setting is
// [".", "/usr/lib", "/sys/lib"]; "." is the virtual working directory.
//
// Deliberately live, not frozen.  Freezing exists to stop a program naming a
// host directory, and these cannot name one: they resolve through the mount
// table like every other path, so the worst a program can do by rewriting them
// is import from a disk it could already read.  A program may set
// env.importPaths for exactly that reason.
//
// Nothing else is searched.  A sandboxed host that never sets env.importPaths
// therefore cannot import at all -- which is the honest answer, since the boot
// directories it would otherwise fall back to are host paths that no longer
// exist as far as script is concerned.
static void GetVirtualImportDirs(Context& context, std::vector<String>& out) {
	Value envVal;
	if (!context.vm.GetGlobals().TryGet(Value("env"), &envVal)) return;
	if (envVal.Type() != ValueType::Map) return;
	Value pathsVal = envVal.GetDict().Lookup(Value("importPaths"), Value::null);
	if (pathsVal.Type() != ValueType::List) return;
	ValueList paths = pathsVal.GetList();
	for (int i = 0; i < paths.Count(); i++) {
		String dir = paths[i].ToString();
		if (!dir.empty()) out.push_back(dir);
	}
}

void FreezeImportPath() {
	if (importPathFrozen) return;
	std::vector<String>& dirs = frozenImportDirs();
	for (int i = 0; ; i++) {
		String dir = GetImportDirFromEnv(i);
		if (dir.empty()) break;
		dirs.push_back(dir);
	}
	importPathFrozen = true;
}

//--------------------------------------------------------------------------------
// Import intrinsic
//--------------------------------------------------------------------------------

// Wrap a compiler error from an imported module so it names where in the module
// it happened (the inner error carries that as its stack, e.g. "foo.ms line 7";
// the message alone has no location), keeping the original as the inner error
// and attaching the stack trace of the import call site.  Returned as import's
// result value: discarded by a bare `import "foo"` statement, ERRCHK then halts
// the program, while `x = import("foo")` lets the caller inspect it.
static Value ImportCompileError(String libname, Value compileErr) {
	String where = ErrorTypes::ErrorLocation(compileErr);
	if (where.empty()) where = libname + ".ms";
	String msg = String("in ") + where + ": " + compileErr.Message().ToString();
	return ErrorTypes::CompilerError(msg, compileErr);
}

// The sandboxed search, the same on every platform: env.importPaths, read
// through fs.  Every disk is synchronous to read (a host directory, the
// in-memory file system on web, or a zip archive held in memory), so there is
// nothing to wait for and no network involved even on web.
static bool FindVirtualModule(Context& context, const String& libname, String& outSource) {
	std::vector<String> dirs;
	GetVirtualImportDirs(context, dirs);
	for (size_t i = 0; i < dirs.size(); i++) {
		String path = dirs[i] + "/" + libname + ".ms";
		if (fs::ReadText(path, outSource)) return true;
	}
	return false;
}

#ifdef PLATFORM_WEB

// Track import fetches
struct ImportFetchData {
	emscripten_fetch_t* fetch;
	bool completed;
	int status;
	String libname;
	String path;
	int searchPathIndex;
	ImportFetchData() : fetch(nullptr), completed(false), status(0), searchPathIndex(0) {}
};

static std::map<long, ImportFetchData> activeImportFetches;
static long nextImportFetchId = 1;

static void import_fetch_completed(emscripten_fetch_t *fetch) {
	for (auto& pair : activeImportFetches) {
		if (pair.second.fetch == fetch) {
			pair.second.completed = true;
			pair.second.status = fetch->status;
			// 404 is the normal outcome of probing an import dir without the file.
			if (fetch->status != 200 && fetch->status != 404) {
				printf("import: fetch of %s failed with status %d\n", fetch->url, fetch->status);
			}
			break;
		}
	}
}

// What every import fetch so far has found, by URL: the module source for a
// 200, and the URL alone for a 404.  A repeat import (most modules import
// importUtil, for one) then walks the search path without a single request.
// Keyed by URL rather than library name so that a change of search path (`run`
// of a script in another directory changes MS_SCRIPT_DIR) finds the right file.
// The files on the server don't change during a session, so neither goes
// stale.  Kept as std::string: a host String is not reachable by the GC and
// would be swept.
static std::map<std::string, std::string> importSourceCache;
static std::set<std::string> importMissingCache;

// Compile a fetched module and push it to run inline; the same hand-off the
// desktop import makes.  Returns the intrinsic's pending result (the library
// name, for State 3) or the compile error.
static IntrinsicResult StartImportedModule(Context& context, const String& libname, const String& moduleSource) {
	Value compileErr;
	FuncDef moduleMain = Interpreter::CompileToFunc(moduleSource, libname + ".ms", &compileErr);
	if (IsNull(moduleMain)) {
		if (!compileErr.IsNull()) return IntrinsicResult(ImportCompileError(libname, compileErr));
		return IntrinsicResult::Null;
	}
	context.vm.ManuallyPushCall(context.baseIndex, moduleMain);
	return IntrinsicResult(libname, false);
}

// Search the import directories from the given index on.  Answers from a file
// package, or else from the caches where it can, and otherwise starts a fetch of the first unknown URL
// and returns its pending result (the fetch id, for State 2).
static IntrinsicResult SearchImportDirs(Context& context, const String& libname, int startIndex) {
	for (int index = startIndex; ; index++) {
		String dir = GetImportDir(index);
		if (dir.empty()) {
			if (index == 0) return IntrinsicResult(ErrorTypes::FileError("import: no import paths configured"));
			return IntrinsicResult(ErrorTypes::FileError("import: library not found: " + libname));
		}
		String path = dir + "/" + libname + ".ms";

		// With a file package loaded, the in-memory file system is the whole
		// story: a module that is not in it does not exist, and costs no request.
		if (WebPackageLoaded()) {
			unsigned char* data = ReadMemFile(path.c_str(), nullptr);
			if (data == nullptr) continue;
			String moduleSource((char*)data);
			free(data);
			return StartImportedModule(context, libname, moduleSource);
		}

		std::string key(path.c_str());
		auto cached = importSourceCache.find(key);
		if (cached != importSourceCache.end()) {
			return StartImportedModule(context, libname, String(cached->second.c_str()));
		}
		if (importMissingCache.count(key)) continue;

		long fetchId = nextImportFetchId++;
		ImportFetchData& data = activeImportFetches[fetchId];
		data.libname = libname;
		data.path = path;
		data.searchPathIndex = index;

		emscripten_fetch_attr_t attr;
		emscripten_fetch_attr_init(&attr);
		strcpy(attr.requestMethod, "GET");
		attr.attributes = EMSCRIPTEN_FETCH_LOAD_TO_MEMORY;
		attr.onsuccess = import_fetch_completed;
		attr.onerror = import_fetch_completed;

		data.fetch = emscripten_fetch(&attr, path.c_str());

		// Yield while the fetch is in flight: the host loop otherwise spins in
		// its time slice, and the browser can't deliver the response meanwhile.
		context.vm.yielding = true;
		return IntrinsicResult(Value((double)fetchId), false);
	}
}

static IntrinsicResult intrinsic_import(Context context, IntrinsicResult partialResult) {
	// State 3: the imported module finished running; store its locals map
	// (the manual-call result) under the library name in the caller's scope,
	// and also return it (for the `foo = import("foo")` form), as MS2 does.
	if (!partialResult.Done() && partialResult.result.Type() == ValueType::String) {
		Value importedValues = context.vm.ManualCallResult;
		String libname = partialResult.result.ToString();
		context.vm.SetVar(libname, importedValues);
		return IntrinsicResult(importedValues);
	}

	// State 2: File has been fetched, parse and create import
	if (!partialResult.Done() && partialResult.result.Type() == ValueType::Number) {
		long fetchId = (long)partialResult.result.DoubleValue();
		auto it = activeImportFetches.find(fetchId);
		if (it == activeImportFetches.end()) {
			context.vm.RaiseRuntimeError("import: internal error (fetch not found)");
			return IntrinsicResult::Null;
		}

		ImportFetchData& data = it->second;

		if (!data.completed) {
			context.vm.yielding = true;
			return partialResult;
		}

		emscripten_fetch_t* fetch = data.fetch;
		String libname = data.libname;
		std::string key(data.path.c_str());

		if (data.status == 200) {
			std::string source(fetch->data, fetch->numBytes);
			importSourceCache[key] = source;
			emscripten_fetch_close(fetch);
			activeImportFetches.erase(it);

			return StartImportedModule(context, libname, String(source.c_str()));
		} else {
			// Only a 404 is a definite answer; anything else may succeed next time.
			if (data.status == 404) importMissingCache.insert(key);
			emscripten_fetch_close(fetch);
			int nextPathIndex = data.searchPathIndex + 1;
			activeImportFetches.erase(it);

			return SearchImportDirs(context, libname, nextPathIndex);
		}
	}

	// State 1: Start the import - search the import directories
	String libname = context.GetVar("libname").ToString();
	if (libname.empty()) {
		return IntrinsicResult(ErrorTypes::FileError("import: no library name given"));
	}
	// A library name is a bare name, never a path.  Backslash and ".." matter as
	// much as "/": with the search directories frozen, this check is the only
	// thing keeping an import inside them.
	if (libname.IndexOfB('/') >= 0 || libname.IndexOfB('\\') >= 0
	    || libname.IndexOfB(String("..")) >= 0) {
		return IntrinsicResult(ErrorTypes::FileError("import: argument must be library name, not path"));
	}

	// Once sandboxed, the disks and nothing else -- never a fetch.
	if (fs::IsSandboxed()) {
		String moduleSource;
		if (!FindVirtualModule(context, libname, moduleSource)) {
			return IntrinsicResult(ErrorTypes::FileError("import: library not found: " + libname));
		}
		return StartImportedModule(context, libname, moduleSource);
	}

	return SearchImportDirs(context, libname, 0);
}

#else // PLATFORM_DESKTOP

static IntrinsicResult intrinsic_import(Context context, IntrinsicResult partialResult) {
	// State 2: the imported module finished running; store its locals map
	// (the manual-call result) under the library name in the caller's scope,
	// and also return it (for the `foo = import("foo")` form), as MS2 does.
	if (!partialResult.Done() && partialResult.result.Type() == ValueType::String) {
		Value importedValues = context.vm.ManualCallResult;
		String libname = partialResult.result.ToString();
		context.vm.SetVar(libname, importedValues);
		return IntrinsicResult(importedValues);
	}

	// State 1: Load and parse the file synchronously
	String libname = context.GetVar("libname").ToString();
	if (libname.empty()) {
		return IntrinsicResult(ErrorTypes::FileError("import: no library name given"));
	}
	// A library name is a bare name, never a path.  Backslash and ".." matter as
	// much as "/": with the search directories frozen, this check is the only
	// thing keeping an import inside them.
	if (libname.IndexOfB('/') >= 0 || libname.IndexOfB('\\') >= 0
	    || libname.IndexOfB(String("..")) >= 0) {
		return IntrinsicResult(ErrorTypes::FileError("import: argument must be library name, not path"));
	}

	// Search env.importPaths once sandboxed, MS_IMPORT_PATH before that.  The
	// sandboxed side reads through fs rather than raylib, so it sees virtual
	// paths, on any kind of disk.
	String moduleSource;
	bool found = false;
	if (fs::IsSandboxed()) {
		found = FindVirtualModule(context, libname, moduleSource);
	} else {
		for (int i = 0; ; i++) {
			String dir = GetImportDir(i);
			if (dir.empty()) break;
			String path = dir + "/" + libname + ".ms";
			// Probe first: LoadFileText logs a FILEIO warning on every miss,
			// and most search dirs are expected to miss.
			if (!FileExists(path.c_str())) continue;
			char* text = LoadFileText(path.c_str());
			if (text != nullptr) {
				moduleSource = String(text);
				UnloadFileText(text);
				found = true;
				break;
			}
		}
	}

	if (!found) {
		return IntrinsicResult(ErrorTypes::FileError("import: library not found: " + libname));
	}

	// Compile the module and push it as a manual call; we'll be re-invoked
	// (State 2) when it finishes.  moduleMain is the module's @main; nested
	// functions are reachable from its constant pool.
	Value compileErr;
	FuncDef moduleMain = Interpreter::CompileToFunc(moduleSource, libname + ".ms", &compileErr);
	if (IsNull(moduleMain)) {
		if (!compileErr.IsNull()) return IntrinsicResult(ImportCompileError(libname, compileErr));
		return IntrinsicResult::Null;
	}
	context.vm.ManuallyPushCall(context.baseIndex, moduleMain);

	return IntrinsicResult(libname, false);
}

#endif

//--------------------------------------------------------------------------------
// Exit intrinsic
//--------------------------------------------------------------------------------

static IntrinsicResult intrinsic_exit(Context context, IntrinsicResult partialResult) {
	// The request is recorded on the VM that made it, so `exit` needs to know
	// nothing about who is running: our main loop polls the root interpreter
	// and shuts the process down, while a child interpreter's `exit` simply
	// ends that child (see Interp.exitRequested in InterpModule.cpp).
	Value resultCode = context.GetVar("resultCode");
	int code = resultCode.IsNull() ? 0 : (int)resultCode.IntValue();
	context.vm.RequestExit(code);
	ForgetRestartRequest((void*)&context.vm);	// an exit, not a restart
	return IntrinsicResult::Null;
}

static IntrinsicResult intrinsic_restart(Context context, IntrinsicResult partialResult) {
	// The trusted interpreter is the host's own UI: it has no use for this,
	// and nothing should be able to make it restart the host.
	if (sandbox::IsTrustedRunning()) return IntrinsicResult::Null;
	// Recorded like `exit`: it stops the calling VM, and whoever drives that
	// VM decides what it means.  For the main interpreter, our main loop tears
	// the run down and boots again (notes/RESTART.md); for a child, the
	// parent reads Interp.restartRequested.
	context.vm.RequestExit(0);
	NoteRestartRequest((void*)&context.vm);
	return IntrinsicResult::Null;
}

//--------------------------------------------------------------------------------
// Script loading helpers (shared by main.cpp and the run intrinsic)
//--------------------------------------------------------------------------------

void UpdateScriptDir(const char* path) {
	const char* lastSlash = strrchr(path, '/');
#ifdef _WIN32
	const char* lastBackslash = strrchr(path, '\\');
	if (lastBackslash && (!lastSlash || lastBackslash > lastSlash)) lastSlash = lastBackslash;
#endif
	if (lastSlash) {
		String scriptDir(path, (long)(lastSlash - path));
		setEnvVar("MS_SCRIPT_DIR", scriptDir.c_str());
	} else {
		setEnvVar("MS_SCRIPT_DIR", ".");
	}
}

void RunScriptSource(Interpreter interpreter, String source) {
	// Recompile, carrying the old program's globals over into the new one (as MS1
	// did by snapshotting the globals ValueDict).  This also stops the outgoing
	// VM, which matters because we're called from the `run` intrinsic, i.e. from
	// inside that VM's own Run loop.  The cached type maps MS1 also had to save
	// and restore now live in CoreIntrinsics and survive a reset on their own, so
	// they need no handling here.
	interpreter.ResetPreservingGlobals(source);
}

//--------------------------------------------------------------------------------
// Run intrinsic
//--------------------------------------------------------------------------------

// Once sandboxed, `run` takes a virtual path, like every other path from
// script, and reads it through fs; MS_SCRIPT_DIR becomes the script's virtual
// directory.  (Nothing consults MS_SCRIPT_DIR for imports after the latch, but
// it should not name a host directory either.)  The same on every platform,
// and synchronous, so the web build needs no fetch for it -- including the
// ".ms" the web build has always supplied when the path lacks one.
static IntrinsicResult RunSandboxed(Context& context, String path) {
	if (!path.EndsWith(".ms")) path += ".ms";
	String virtualPath, source;
	if (!fs::ResolvePath(path, virtualPath) || !fs::ReadText(virtualPath, source)) {
		context.vm.RaiseRuntimeError("run: failed to load file: " + path);
		return IntrinsicResult::Null;
	}
	UpdateScriptDir(virtualPath.c_str());
	RunScriptSource(context.vm.GetInterpreter(), source);
	return IntrinsicResult::Null;
}

#ifdef PLATFORM_WEB

struct RunFetchData {
	emscripten_fetch_t* fetch;
	bool completed;
	int status;
	String path;
	RunFetchData() : fetch(nullptr), completed(false), status(0) {}
};

static std::map<long, RunFetchData> activeRunFetches;
static long nextRunFetchId = 1;

static void run_fetch_completed(emscripten_fetch_t *fetch) {
	for (auto& pair : activeRunFetches) {
		if (pair.second.fetch == fetch) {
			pair.second.completed = true;
			pair.second.status = fetch->status;
			break;
		}
	}
}

static IntrinsicResult intrinsic_run(Context context, IntrinsicResult partialResult) {
	// State 2: File has been fetched, run it
	if (!partialResult.Done() && partialResult.result.Type() == ValueType::Number) {
		long fetchId = (long)partialResult.result.DoubleValue();
		auto it = activeRunFetches.find(fetchId);
		if (it == activeRunFetches.end()) {
			context.vm.RaiseRuntimeError("run: internal error (fetch not found)");
			return IntrinsicResult::Null;
		}

		RunFetchData& data = it->second;

		if (!data.completed) {
			return partialResult;
		}

		emscripten_fetch_t* fetch = data.fetch;
		String path = data.path;

		if (data.status == 200) {
			char* fileData = (char*)malloc(fetch->numBytes + 1);
			if (!fileData) {
				emscripten_fetch_close(fetch);
				activeRunFetches.erase(it);
				context.vm.RaiseRuntimeError("run: memory allocation failed");
				return IntrinsicResult::Null;
			}
			memcpy(fileData, fetch->data, fetch->numBytes);
			fileData[fetch->numBytes] = '\0';
			String source(fileData);
			free(fileData);

			emscripten_fetch_close(fetch);
			activeRunFetches.erase(it);

			UpdateScriptDir(path.c_str());
			RunScriptSource(context.vm.GetInterpreter(), source);
			return IntrinsicResult::Null;
		} else {
			emscripten_fetch_close(fetch);
			activeRunFetches.erase(it);
			context.vm.RaiseRuntimeError("run: failed to load file: " + path);
			return IntrinsicResult::Null;
		}
	}

	// State 1: Start the fetch
	String path = context.GetVar("path").ToString();
	if (path.empty()) {
		context.vm.RaiseRuntimeError("run: path required");
		return IntrinsicResult::Null;
	}
	if (!path.EndsWith(".ms")) path += ".ms";
	// The trusted interpreter's code is whatever it was given before the latch,
	// and nothing after: `run` would replace it with a file, which (being read
	// with the trusted interpreter's privilege) could be one a sandboxed
	// program wrote.
	if (sandbox::IsLatched() && sandbox::IsTrustedRunning()) {
		context.vm.RaiseRuntimeError("run: not available to trusted code after the sandbox latch");
		return IntrinsicResult::Null;
	}
	if (fs::IsSandboxed()) return RunSandboxed(context, path);

	long fetchId = nextRunFetchId++;
	RunFetchData& data = activeRunFetches[fetchId];
	data.path = path;

	emscripten_fetch_attr_t attr;
	emscripten_fetch_attr_init(&attr);
	strcpy(attr.requestMethod, "GET");
	attr.attributes = EMSCRIPTEN_FETCH_LOAD_TO_MEMORY;
	attr.onsuccess = run_fetch_completed;
	attr.onerror = run_fetch_completed;

	data.fetch = emscripten_fetch(&attr, path.c_str());

	return IntrinsicResult(Value((double)fetchId), false);
}

#else // PLATFORM_DESKTOP

static IntrinsicResult intrinsic_run(Context context, IntrinsicResult partialResult) {
	String path = context.GetVar("path").ToString();
	if (path.empty()) {
		context.vm.RaiseRuntimeError("run: path required");
		return IntrinsicResult::Null;
	}
	// The trusted interpreter's code is whatever it was given before the latch,
	// and nothing after: `run` would replace it with a file, which (being read
	// with the trusted interpreter's privilege) could be one a sandboxed
	// program wrote.
	if (sandbox::IsLatched() && sandbox::IsTrustedRunning()) {
		context.vm.RaiseRuntimeError("run: not available to trusted code after the sandbox latch");
		return IntrinsicResult::Null;
	}
	if (fs::IsSandboxed()) return RunSandboxed(context, path);

	char* text = LoadFileText(path.c_str());
	if (text == nullptr) {
		context.vm.RaiseRuntimeError("run: failed to load file: " + path);
		return IntrinsicResult::Null;
	}
	String source(text);
	UnloadFileText(text);

	UpdateScriptDir(path.c_str());
	RunScriptSource(context.vm.GetInterpreter(), source);
	return IntrinsicResult::Null;
}

#endif

//--------------------------------------------------------------------------------
// Public API
//--------------------------------------------------------------------------------

//--------------------------------------------------------------------------------
// Host heap introspection
//--------------------------------------------------------------------------------
//
// Bytes currently allocated from the C heap and not yet freed, or -1 where the
// platform gives us no way to ask.  This counts *everything* malloc'd in the
// process, including raylib's own buffers and the C++ runtime -- so it is noisy
// in absolute terms and only meaningful as a difference between two readings.
//
// Its purpose is to catch host-side memory that the MiniScript GC cannot see.
// A block reached only through a raw pointer stored in a map (as RawData and
// the raylib types do today) is invisible to gc.stats; it shows up here.

static long long HostBytesInUse() {
#if defined(__APPLE__)
	// malloc_zone_statistics() on the default zone reports a constant on modern
	// macOS -- real allocations land in the nano/scalable zones -- so ask for
	// the all-zones total instead.
	struct mstats m = mstats();
	return (long long)m.bytes_used;
#elif defined(__EMSCRIPTEN__)
	// Present for both dlmalloc and emmalloc.  Documented as slow; fine for a
	// diagnostic that a script calls a handful of times.
	struct mallinfo mi = mallinfo();
	return (long long)(unsigned)mi.uordblks;
#elif defined(__linux__) && defined(__GLIBC__) \
      && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
	// mallinfo2 uses size_t fields; the older mallinfo wraps past 4GB.
	struct mallinfo2 mi = mallinfo2();
	return (long long)mi.uordblks;
#elif defined(__linux__)
	struct mallinfo mi = mallinfo();
	return (long long)(unsigned)mi.uordblks;
#else
	// Windows: the CRT exposes this only through the debug heap (_CrtMemState)
	// or a HeapWalk of every heap, neither of which is worth it here.
	return -1;
#endif
}

// The core `version` map names the platform from the compile target, and knows
// only macOS, Windows and Linux; anything else (such as the web build) gets
// "Unknown".  SetVersionPlatform wraps the core intrinsic so its map carries
// the given name instead.  The copy is built on first call, as the core map
// is, and rooted in the same step.
// ToDo: remove this workaround once MS2 itself offers a hostPlatform setting
// (alongside hostName etc.), or recognizes the web platform on its own.
static String versionPlatform;
static Value versionMapValue;

void SetVersionPlatform(String platform) {
	versionPlatform = platform;
	Intrinsic::Count();		// make sure the core intrinsics exist
	Intrinsic versionFunc = Intrinsic::GetByName("version");
	if (IsNull(versionFunc)) return;
	NativeCallbackDelegate coreCode = versionFunc.Code();
	versionFunc.set_Code([coreCode](Context context, IntrinsicResult partialResult) {
		if (versionMapValue.IsNull()) {
			Value coreMap = coreCode(context, partialResult).result;
			versionMapValue = coreMap.MapConcat(Value::make_empty_map());
			versionMapValue.MapSet("platform", Value(versionPlatform));
			versionMapValue.Freeze();
			GCManager::AddRoot(versionMapValue);
		}
		return IntrinsicResult(versionMapValue);
	});
}

//--------------------------------------------------------------------------------
// Restart support (notes/RESTART.md)
//--------------------------------------------------------------------------------

// The environment as it was before any script ran.  Host code writes through to
// the process environment (setEnvVar), and a script's writes to `env` stay in
// the map, so both have to go back to this for the next run.
static std::vector<std::pair<std::string, std::string>> launchEnv;

void SnapshotLaunchEnvironment() {
	launchEnv.clear();
	ValueDict env = envMapRef();
	for (Value key : env.Keys()) {
		Value value = env.Lookup(key, Value::Null);
		launchEnv.push_back({ key.ToString().c_str(), value.ToString().c_str() });
	}
}

static void RestoreLaunchEnvironment() {
	ValueDict env = envMapRef();
#ifndef PLATFORM_WEB
	std::set<std::string> launchKeys;
	for (auto& kv : launchEnv) launchKeys.insert(kv.first);
	std::vector<std::string> added;
	for (Value key : env.Keys()) {
		if (!key.IsString()) continue;
		std::string k = key.ToString().c_str();
		if (!launchKeys.count(k)) added.push_back(k);
	}
	for (const std::string& k : added) {
	#if defined(_WIN32)
		_putenv_s(k.c_str(), "");
	#else
		unsetenv(k.c_str());
	#endif
	}
#endif
	env.Clear();	// (and so the map, which shares its storage)
	for (auto& kv : launchEnv) setEnvVar(kv.first.c_str(), kv.second.c_str());
}

#ifdef PLATFORM_WEB
template<typename T> static void CloseFetches(std::map<long, T>& fetches) {
	for (auto& pair : fetches) {
		if (pair.second.fetch != nullptr) emscripten_fetch_close(pair.second.fetch);
	}
	fetches.clear();
}
#endif

void ResetMoreIntrinsicsState() {
	RestoreLaunchEnvironment();
	frozenImportDirs().clear();
	importPathFrozen = false;
#ifdef PLATFORM_WEB
	// Nobody is left to collect these.  (The import caches stay: the files on
	// the server have not changed.)
	CloseFetches(activeImportFetches);
	CloseFetches(activeRunFetches);
#endif
}

void AddMoreIntrinsics() {
	// Import a MiniScript library by name, searching MS_IMPORT_PATH; stores the module under that name and returns it
	Intrinsic importFunc = Intrinsic::Create("import");
	importFunc.AddParam("libname", "");
	importFunc.set_Code(&intrinsic_import);
	SetNote(importFunc,
		"Import a MiniScript library by name, searching MS_IMPORT_PATH; stores the module under "
		"that name and returns it");

	// Exit the program with the given result code
	Intrinsic exitFunc = Intrinsic::Create("exit");
	exitFunc.AddParam("resultCode");
	exitFunc.set_Code(&intrinsic_exit);
	SetNote(exitFunc,
		"Exit the program with the given result code (default 0)");

	Intrinsic restartFunc = Intrinsic::Create("restart");
	restartFunc.set_Code(&intrinsic_restart);
	SetNote(restartFunc,
		"Start the program over: tear down everything it made and run the boot script again "
		"from the top, keeping only the window (its size and position) and the audio device");

	// Get a map of all environment variables
	Intrinsic envFunc = Intrinsic::Create("env");
	envFunc.set_Code(&intrinsic_env);
	SetNote(envFunc,
		"Get a map of all environment variables");

	// Get the script path and the command-line arguments following it
	Intrinsic shellArgsFunc = Intrinsic::Create("shellArgs");
	shellArgsFunc.set_Code(&intrinsic_shellArgs);
	SetNote(shellArgsFunc,
		"Get a list of the script path and the command-line arguments following it");

	// Date/time conversion (_dateVal, _dateStr), used by lib/dateTime.ms
	ShellIntrinsics::InitDateIntrinsics();

	// Load and run a MiniScript file in the current interpreter context
	Intrinsic runFunc = Intrinsic::Create("run");
	runFunc.AddParam("path", "");
	runFunc.set_Code(&intrinsic_run);
	SetNote(runFunc,
		"Load and run a MiniScript file, replacing the current program but keeping its globals");

#ifdef PLATFORM_WEB
	// On web, set default path variables (on desktop, these are set in main.cpp)
	setEnvVar("MS_EXE_DIR", ".");
	setEnvVar("MS_SCRIPT_DIR", "assets");
#endif

	// Opt a raylib resource in to being unloaded automatically, once nothing
	// refers to it any more, instead of by an explicit Unload* call.  Meant for
	// wrapper classes in a host library that own what they load; plain raylib
	// code unloads by hand, as in C.  Returns the resource, so it can wrap the
	// load call; or an error if it is not a loaded resource that can be flagged
	// (supported: Image, Texture, Font, Wave, Music, Sound, AudioStream,
	// RenderTexture, Shader; not one owned by another, like a Font's texture).
	// Flag a raylib resource to be unloaded automatically when no longer referenced; returns the resource
	Intrinsic autoUnloadFunc = Intrinsic::Create("autoUnload");
	autoUnloadFunc.AddParam("resource");
	autoUnloadFunc.set_Code([](Context context, IntrinsicResult partialResult) -> IntrinsicResult {
		Value resource = context.GetArg(0);
		ResourceHeader* box = AnyResourceBoxOf(resource);
		if (box == nullptr) {
			return IntrinsicResult(ErrorTypes::RuntimeError("autoUnload: argument is not a raylib resource"));
		}
		String kind = ResourceKindName(box->kind);
		if (!ResourceKindSupportsAutoUnload(box->kind)) {
			return IntrinsicResult(ErrorTypes::RuntimeError("autoUnload: not supported for " + kind));
		}
		if (!box->live) {
			return IntrinsicResult(ErrorTypes::RuntimeError("autoUnload: " + kind + " has already been unloaded"));
		}
		if (box->borrowed) {
			return IntrinsicResult(ErrorTypes::RuntimeError("autoUnload: this " + kind
				+ " is owned by another resource, which unloads it"));
		}
		box->autoUnload = true;
		return IntrinsicResult(resource);
	});
	SetNote(autoUnloadFunc,
		"Flag a raylib resource to be unloaded automatically when no longer referenced; returns "
		"the resource");

	// Get a map of currently loaded resource counts by type (Image, Texture, Font, etc.)
	Intrinsic rcFunc = Intrinsic::Create("resourceCounts");
	rcFunc.set_Code([](Context context, IntrinsicResult partialResult) -> IntrinsicResult {
		ValueDict map;
		int total = 0;
		auto add = [&](const char* name, int count) {
			map.SetValue(String(name), Value(count));
			total += count;
		};
		add("Image", rcImage);
		add("Texture", rcTexture);
		add("Font", rcFont);
		add("Wave", rcWave);
		add("Music", rcMusic);
		add("Sound", rcSound);
		add("AudioStream", rcAudioStream);
		add("RenderTexture", rcRenderTexture);
		add("Shader", rcShader);
		add("Mesh", rcMesh);
		add("Material", rcMaterial);
		add("Model", rcModel);
		add("ModelAnimation", rcModelAnimation);
		map.SetValue(CACHED_KEY("total"), Value(total));
		return IntrinsicResult(DynamicMap(map));
	});
	SetNote(rcFunc,
		"Get a map of currently loaded resource counts by type (Image, Texture, Font, etc.), "
		"plus a total");

	// Bytes currently allocated from the host (malloc) heap, or null if this
	// platform cannot report it.  Meaningful only as a delta between readings;
	// see HostBytesInUse above.
	Intrinsic hmFunc = Intrinsic::Create("hostMemory");
	hmFunc.set_Code([](Context context, IntrinsicResult partialResult) -> IntrinsicResult {
		long long bytes = HostBytesInUse();
		if (bytes < 0) return IntrinsicResult::Null;
		return IntrinsicResult(Value((double)bytes));
	});
	SetNote(hmFunc,
		"Bytes of memory currently allocated by the host program (including raylib, outside "
		"the MiniScript GC), or null if this platform cannot report it.  Meaningful only as "
		"a difference between readings.");

	// Set the default import search path (variables are expanded at import time),
	// unless the user already set MS_IMPORT_PATH in the environment.
	if (envMapRef().Lookup(String("MS_IMPORT_PATH"), Value::emptyString).ToString().empty()) {
		String importPath(
			"$MS_SCRIPT_DIR" PATH_SEP_STR
			"$MS_SCRIPT_DIR/lib" PATH_SEP_STR
			"$MS_EXE_DIR/assets/lib");
		// When launched through a symlink, also search beside the real executable,
		// where the standard libraries are.  This goes last, so that a project's
		// own libraries (beside the symlink) are still found first.
		String realExeDir = GetSymlinkedExeDir();
		if (!realExeDir.empty()) {
			importPath = importPath + PATH_SEP_STR + realExeDir + "/assets/lib";
		}
		setEnvVar("MS_IMPORT_PATH", importPath.c_str());
	}
}

