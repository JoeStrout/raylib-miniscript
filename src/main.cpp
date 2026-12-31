// raylib-miniscript - MiniScript + Raylib
// A MiniScript-driven application with Raylib graphics

// Include MiniScript before raylib: raylib.h #defines PI as a macro, which
// otherwise clobbers MiniScript's Math::PI constant when its headers are parsed.
#include "miniscript.h"
#include "raylib.h"
#include "RaylibIntrinsics.h"
#include "FileModule.h"
#include "MoreIntrinsics.h"
#include "HttpModule.h"
#include "JoystickModule.h"
#include "PhysicsCore.h"
#include "InterpModule.h"
#include "Plugin.h"
#include "FileSystem.h"
#include "UserDisks.h"
#include "HostPaths.h"
#include "loadfile.h"
#include "RaylibTypes.h"
#include "Profiler.h"
#include <stdio.h>
#include <cstring>

#ifdef PLATFORM_WEB
#include <emscripten/emscripten.h>
#include <emscripten/fetch.h>
#else
#include <cstdlib>
#endif

using namespace MiniScript;

//--------------------------------------------------------------------------------
// Global state
//--------------------------------------------------------------------------------

enum ScriptState {
	LOADING,
	RUNNING,
	ERRORED,
	COMPLETE
};

static Interpreter interpreter;   // value type; default-constructed with null storage until InitMiniScript
static ScriptState scriptState = LOADING;
static String scriptSource;
static String loadError;
static String runtimeError;
static Value stackTrace;           // stack trace list Value, captured on error
static String bootScriptPath;      // the boot script, run again by `restart`

//--------------------------------------------------------------------------------
// Output callbacks for MiniScript
//--------------------------------------------------------------------------------

// Script output goes straight out, never sitting in stdio's buffer.  With
// stdout a pipe or file it is block-buffered by default, and this process keeps
// running after the script ends for as long as a window is open -- so anything
// short of a full block would be lost whenever the app was killed rather than
// closed, which reads as a script that stopped partway through.  main() also
// asks for line buffering; the explicit flush additionally covers a partial
// line, as from `print x, ""`.
static void Print(String s, Boolean lineBreak = true) {
	printf("%s%s", s.c_str(), lineBreak ? "\n" : "");
	fflush(stdout);
}

static void PrintErr(String s, Boolean lineBreak = true) {
	runtimeError = s;
	scriptState = ERRORED;
	// Capture a stack trace if the VM exists (it won't for compile-time errors).
	if (!IsNull(interpreter.vm())) stackTrace = interpreter.vm().BuildStackTrace();
	ResetRaylibCallbackBridge();
	printf("%s%s", s.c_str(), lineBreak ? "\n" : "");

	// Echo the stack trace to the console too.  The error screen can only show
	// it when the script happened to have a window open; the console always can,
	// and for a headless script it's the only place it would ever appear.
	if (stackTrace.IsList()) {
		for (int i = 0; i < stackTrace.ListCount(); i++) {
			printf("\t%s\n", stackTrace.ListGet(i).ToString().c_str());
		}
	}
	fflush(stdout);
}

//--------------------------------------------------------------------------------
// Script loading
//--------------------------------------------------------------------------------

#ifdef PLATFORM_WEB

void onScriptFetched(emscripten_fetch_t *fetch) {
	if (fetch->status == 200) {
		printf("Downloaded %llu bytes from URL %s\n", fetch->numBytes, fetch->url);

		char* scriptData = (char*)malloc(fetch->numBytes + 1);
		if (scriptData) {
			memcpy(scriptData, fetch->data, fetch->numBytes);
			scriptData[fetch->numBytes] = '\0';
			scriptSource = String(scriptData);
			free(scriptData);
			printf("Successfully loaded script from %s\n", fetch->url);
		} else {
			loadError = "Memory allocation failed";
			scriptState = ERRORED;
			printf("Failed to allocate memory for script\n");
		}
	} else {
		loadError = String("HTTP error: ") + String::Format(fetch->status);
		scriptState = ERRORED;
		printf("Failed to download %s: HTTP %d\n", fetch->url, fetch->status);
	}

	emscripten_fetch_close(fetch);
}

void fetchScript(const char *url) {
	printf("Fetching script from %s...\n", url);

	emscripten_fetch_attr_t attr;
	emscripten_fetch_attr_init(&attr);
	strcpy(attr.requestMethod, "GET");
	attr.attributes = EMSCRIPTEN_FETCH_LOAD_TO_MEMORY;
	attr.onsuccess = onScriptFetched;
	attr.onerror = onScriptFetched;

	emscripten_fetch(&attr, url);
}

// The main script: from the file package if one is loaded, else over HTTP.
void loadMainScript(const char *path) {
	int size = 0;
	unsigned char* data = ReadMemFile(path, &size);
	if (data != nullptr) {
		scriptSource = String((char*)data);
		free(data);
		return;
	}
	if (WebPackageLoaded()) {
		loadError = String("Not found in the file package: ") + path;
		scriptState = ERRORED;
		printf("%s\n", loadError.c_str());
		return;
	}
	fetchScript(path);
}

#else // PLATFORM_DESKTOP

void loadScriptFromFile(const char *path) {
	printf("Loading script from %s...\n", path);

	char* text = LoadFileText(path);
	if (text != nullptr) {
		scriptSource = String(text);
		UnloadFileText(text);
		printf("Successfully loaded script from %s\n", path);
	} else {
		loadError = String("Failed to load file: ") + path;
		scriptState = ERRORED;
		printf("Failed to load %s\n", path);
	}
}

#endif

//--------------------------------------------------------------------------------
// Mounting the app payload
//--------------------------------------------------------------------------------

// The boot script's directory: the app payload, holding hw/, sys/, and the
// optional hostopts.txt that names the application.  On web that is "assets",
// in the file package; with no package loaded there is no payload to mount,
// though hostopts.txt and any disk image it names are still fetched.
static String PayloadDir(const char* scriptPath) {
	const char* lastSlash = strrchr(scriptPath, '/');
#ifdef _WIN32
	const char* lastBackslash = strrchr(scriptPath, '\\');
	if (lastBackslash && (!lastSlash || lastBackslash > lastSlash)) lastSlash = lastBackslash;
#endif
	return lastSlash ? String(scriptPath, (size_t)(lastSlash - scriptPath)) : String(".");
}

static void MountAppPayload(const char* scriptPath) {
	String dir = PayloadDir(scriptPath);

	// Each disk is a *named subdirectory* of the boot script's directory, never
	// that directory itself.  Mounting the script's own directory would put the
	// boot script and the whole library tree on a disk any program can read;
	// a host application should decide what it publishes, one folder at a time.
	fs::Backend* hw = fs::RealDirBackend::Open(dir + "/hw", false);
	if (hw != nullptr) {
		// Hidden: file.children("/") returns exactly the disks the user knows
		// about.  /hw is undocumented, not secret -- script can read it, list
		// it, and load from it.
		fs::Mount(String("hw"), hw, /*listed*/ false);
	}

	// /sys may ship on its own release cycle, while /hw versions with the
	// executable.  Keeping them separate avoids building a union mount.
	fs::Backend* sys = fs::RealDirBackend::Open(dir + "/sys", false);
	if (sys != nullptr) fs::Mount(String("sys"), sys);

	if (hw == nullptr && sys == nullptr) return;   // not a disk-based app; say nothing
	printf("Mounted%s%s\n", hw != nullptr ? " /hw" : "", sys != nullptr ? " /sys" : "");
}

// The disks, as the host and the user left them: /hw and /sys from the
// payload, then /usr and /usr2.  hostopts.txt (part of the payload, chosen by
// whoever built this application) names the app and its default disks, and
// must be read before anything consults preferences, since the app name is
// what decides *which* preferences.  An application that ships no payload
// disks, no hostopts.txt, and has no saved preferences gets no disks at all,
// which is what a plain raylib-miniscript program wants.
//
// These mounts exist from boot, before any latch, so a host application can
// address its own resources as /hw/... from its very first line.  Nothing here
// restricts anything: until a script calls file.enterSandbox, paths that name
// no mount still reach the host file system as before.
//
// A restart mounts them all again, as at launch, but does not read
// hostopts.txt again: it is part of the payload, which has not changed.
static void MountDisksAtBoot(const char* scriptPath, bool readHostOptions = true) {
	MountAppPayload(scriptPath);
	if (readHostOptions) userdisks::LoadHostOptions(PayloadDir(scriptPath));
	userdisks::MountAtBoot();
}

//--------------------------------------------------------------------------------
// Initialize MiniScript
//--------------------------------------------------------------------------------

void InitMiniScript() {
	MiniScript::hostVersion = "1.0";
	MiniScript::hostName = "raylib-miniscript";
	MiniScript::hostInfo = "https://github.com/JoeStrout/raylib-miniscript";
#ifdef PLATFORM_WEB
	SetVersionPlatform("Web");
#endif
	ResetRaylibCallbackBridge();

	// Add Raylib intrinsics
	AddRaylibIntrinsics();

	// Add physicsCore (native hot spots for assets/physics.ms)
	AddPhysicsCoreIntrinsics();

	// Add file module
	AddFileModuleIntrinsics();

	// Add import and exit intrinsics
	AddMoreIntrinsics();

	// Add HTTP module
	AddHttpIntrinsics();

	// Add joystick module (raw joystick input)
	AddJoystickIntrinsics();

#ifdef MS_ENABLE_INTERP
	// Add the Interp class (child interpreters -- see notes/HOSTING_MS.md).
	// On unless the build turns it off: a host application may run on this
	// stock binary with its shell built on Interp.
	AddInterpIntrinsics();
#ifndef PLATFORM_WEB
	// The trusted interpreter has no environment variables, so tell it where
	// the user's folders are, for a file browser to start from and offer.
	// (Not on web: there is no host to browse, and AppDataDir would open
	// browser storage for an application that may never want it.)
	SetTrustedEnvProvider([](MiniScript::ValueDict& env) {
		using MiniScript::Value;
		env.SetValue(Value("homeDir"), Value(hostpaths::HomeDir()));
		env.SetValue(Value("documentsDir"), Value(hostpaths::DocumentsDir()));
		env.SetValue(Value("downloadsDir"), Value(hostpaths::DownloadsDir()));
		env.SetValue(Value("desktopDir"), Value(hostpaths::DesktopDir()));
		env.SetValue(Value("volumesDir"), Value(hostpaths::VolumesDir()));
		env.SetValue(Value("appDataDir"), Value(hostpaths::AppDataDir()));
		AddTrustedFileFunctions(env);
	});
#endif
#endif

	// Add intrinsics from plugins/ (compiled in; see plugins/README.md)
	PluginsInit();

	printf("MiniScript interpreter initialized with Raylib intrinsics\n");
}

// The interpreter for one run of the boot script.  The intrinsics, registered
// once by InitMiniScript, outlast it; everything it builds does not.
static void NewInterpreter() {
	interpreter = Interpreter::New();
	interpreter.set_standardOutput(&Print);
	interpreter.set_errorOutput(&PrintErr);
	interpreter.set_implicitOutput(&Print);
}

//--------------------------------------------------------------------------------
// Run the loaded script
//--------------------------------------------------------------------------------

void RunScript() {
	if (scriptSource.empty()) {
		PrintErr("No script to run");
		return;
	}

	printf("Compiling script...\n");
	PluginsReset();
	interpreter.Reset(scriptSource);
	interpreter.Compile();
	if (scriptState == ERRORED) return;		// compile error, already reported by PrintErr

	printf("Starting script execution...\n");
	scriptState = RUNNING;
}

//--------------------------------------------------------------------------------
// Main loop
//--------------------------------------------------------------------------------

static void Restart();   // see "Teardown and restart" below

#ifdef PLATFORM_WEB
static bool bootDisksMounted = false;
#endif

void MainLoop() {
#ifdef PLATFORM_WEB
	// The browser calls this at the display's refresh rate, whatever that is.
	if (!StartWebTick()) return;	// the next frame isn't due yet

	// The boot script never runs before its disks exist, and those may have to
	// wait for browser storage, which loads only between calls.
	if (!bootDisksMounted) {
		if (!userdisks::ReadyToMountAtBoot()) return;
		userdisks::MountAtBoot();
		bootDisksMounted = true;
	}
#endif

	// Writes the last slice made through a real path raylib was handed
	// (SaveFileText and friends) are done by now; tell the host file system.
	fs::FlushDeferredHostWrite();

	// Collect any files the user dropped on the window.  raylib holds a dropped
	// path until someone takes it, so draining here (rather than only when
	// script asks) keeps a drop from sitting in raylib's state across frames --
	// and the queue is what script sees, by base name, never by path.
	userdisks::PollDroppedFiles();

	PluginsUpdate();

	// Start the script when it's loaded but not yet started
	if (scriptState == LOADING && !scriptSource.empty()) {
		RunScript();
	}

	if (scriptState == RUNNING) {
		if (!interpreter.Done()) {
			// MS2 does not throw for runtime errors; they are delivered to the
			// errorOutput delegate (PrintErr), which sets the ERRORED state.
			// In profile mode, the profiler runs the slice instead, sampling
			// the call stack as it goes (see Profiler.h).
			if (profiler::Enabled()) profiler::RunUntilDone(interpreter, 0.1, true);
			else interpreter.RunUntilDone(0.1, true);
			// One GC tick per frame.  This is a safe point -- RunUntilDone has
			// returned, so the VM is between steps with no intrinsic in flight.
			// MaybeCollect decides whether it is actually worth collecting (see
			// GCManager); a script that yields will usually have collected
			// already through the lower "encouraged" thresholds, and this call
			// is the guarantee for one that never yields.
			MiniScript::GCManager::MaybeCollect();
			// Resources the script flagged with autoUnload and has dropped.
			// (A no-op if the slice ended mid-frame; EndDrawing gets them.)
			ProcessPendingUnloads();
			if (RestartRequested(interpreter)) Restart();
		} else {
			scriptState = COMPLETE;
			printf("Script finished\n");
		}
	} else if (IsWindowReady()) {
		// Show loading, error, or completion screen.  Opening a window is the
		// script's job, so there may not be one -- drawing regardless would
		// crash in BeginDrawing.  Without a window these states are reported on
		// the console only, and the main loop below exits.
		BeginDrawing();
		ClearBackground(RAYWHITE);

		if (scriptState == LOADING) {
			DrawText("raylib-miniscript", 10, 10, 30, DARKBLUE);
			DrawText("Loading assets/main.ms...", 10, 50, 20, GRAY);

			int dots = ((int)(GetTime() * 2)) % 4;
			const char* dotStr[] = {"", ".", "..", "..."};
			DrawText(dotStr[dots], 250, 50, 20, GRAY);
		} else if (scriptState == ERRORED) {
			DrawText("raylib-miniscript", 10, 10, 30, DARKBLUE);
			if (!loadError.empty()) {
				DrawText("Error loading script:", 10, 50, 20, RED);
				DrawText(loadError.c_str(), 10, 80, 16, RED);
				DrawText("Make sure assets/main.ms exists", 10, 110, 10, GRAY);
			} else if (!runtimeError.empty()) {
				DrawText("The game has halted due to an error:", 10, 50, 20, RED);
				DrawText(runtimeError.c_str(), 10, 80, 20, RED);
				int y = 110;
				if (stackTrace.IsList()) {
					for (int i = 0; i < stackTrace.ListCount(); i++) {
						String entry = stackTrace.ListGet(i).ToString();
						DrawText(entry.c_str(), 30, y, 20, GRAY);
						y += 20;
					}
				}
			}
		} else if (scriptState == COMPLETE) {
			DrawText("Script Completed", 10, 10, 20, DARKGREEN);
			DrawText("Check console for output", 10, 50, 10, GRAY);
		}

		EndFrame();   // the trusted interpreter, if any, draws on top
	}
}

//--------------------------------------------------------------------------------
// Teardown and restart (see notes/RESTART.md)
//--------------------------------------------------------------------------------

// Everything a run built, gone: every VM, every resource, the mounts, and the
// settings it changed.  A warm teardown keeps the window and the audio device
// open, for `restart` to boot into; otherwise they close too, as the process
// ends.  Every way out of a run comes through here, so the teardown a restart
// depends on is the one that runs on every exit.
static void Teardown(bool warm) {
	// Whatever drawing the script left open, closed, so that unloading starts
	// from a clean GL state.
	CloseOpenFrame();

	// Every VM.  After this no script code runs, so nothing below can be
	// watched or interrupted by one.
	interpreter = nullptr;   // releases the shared InterpreterStorage
	stackTrace = Value::Null;
	TeardownInterpreters();
	ResetRCoreState();       // its callbacks hold an Interpreter
	ResetRLglState();

	// Every resource nobody unloaded, before the collector can delete its box.
	UnloadAllResources();

	// What the run left behind in the host.
	ResetMoreIntrinsicsState();
	ResetHttpState();
	ResetJoystickState();
	userdisks::ClearDroppedFiles();
	sandbox::ResetForRestart();
	if (warm) ResetRaylibSettings();

	// Everything the run held is unreachable now.  Collecting it closes any
	// file a script left open, flushing its writes -- so before unmounting.
	GCManager::FullCollectGarbage();

	fs::FlushDeferredHostWrite();
	fs::CloseAllMounts();    // a writable backend may have buffered state to flush

	if (warm) {
		PluginsReset();
		return;
	}
	PluginsShutdown();
	if (IsAudioDeviceReady()) CloseAudioDevice();
	if (IsWindowReady()) CloseWindow();
}

// Start a run of the boot script: its disks, a fresh interpreter, its source.
static void Boot(bool firstBoot) {
	const char* path = bootScriptPath.c_str();
	if (!firstBoot) {
#ifdef PLATFORM_WEB
		MountDisksAtBoot("assets/main.ms", false);
#else
		MountDisksAtBoot(path, false);
#endif
		UpdateScriptDir(path);
	}
	NewInterpreter();
	scriptState = LOADING;
	loadError = "";
	runtimeError = "";
#ifdef PLATFORM_WEB
	// The source fetched at launch: the server's copy has not changed.
	if (firstBoot) loadMainScript(path);
#else
	loadScriptFromFile(path);
#endif
}

static void Restart() {
	printf("Restarting\n");
	Teardown(true);
	Boot(false);
}

//--------------------------------------------------------------------------------
// Main
//--------------------------------------------------------------------------------

int main(int argc, char *argv[]) {
	// Line-buffer stdout, so our own progress messages (and anything else that
	// printf's here) appear as they happen rather than a block at a time.  A
	// terminal gives us this anyway; a pipe or file does not, and this process
	// outlives the script whenever a window is open, so buffered output would
	// be lost if the app is killed instead of closed.  Must come before the
	// first printf.
#if !(_WIN32 || _WIN64)
	setvbuf(stdout, nullptr, _IOLBF, 0);
#else
	// Windows doesn't let us line-buffer stdout, so turn off buffering instead.
	// (We still have to pass it a valid buffer size, but it won't affect anything.)
	setvbuf(stdout, nullptr, _IONBF, BUFSIZ);
#endif

	// Bring up the MiniScript runtime before ANY Value/String/GC operation
	// (including the env-var setup below and InitMiniScript).  In MS1 strings
	// were refcounted so this was implicit; in MS2 strings are GC-allocated, so
	// the GC and value constants must be initialized first, mirroring the
	// startup sequence in MiniScript's own App entry point.
	MiniScript::GCManager::Init();       // create the GC sets
	MiniScript::value_init_constants();  // Value::magicIsA, selfString, etc.
	MiniScript::ErrorTypes::Init();      // error type prototypes

	SetFrameRateTarget(kDefaultTargetFPS);
	InitAudioDevice();

	// On every platform: these are what let raylib's loaders read a disk with
	// no real files, and what keep them on the disks once sandboxed.
	InstallLoadFileHooks();

	// Whatever this platform must do when a disk changes the host file system
	// (on web, save browser storage); nothing on desktop.
	fs::SetHostWriteHook(hostpaths::HostWriteHook());

	// Set up path environment variables (desktop only)
#ifndef PLATFORM_WEB
	// MS_EXE_DIR: directory containing the executable
	const char* appDir = GetApplicationDirectory();
	String exeDir(appDir);
	// Strip trailing path separator if present
	if (exeDir.LengthB() > 1 && (exeDir[exeDir.LengthB()-1] == '/' || exeDir[exeDir.LengthB()-1] == '\\')) {
		exeDir = exeDir.SubstringB(0, exeDir.LengthB()-1);
	}
#if defined(_WIN32)
	_putenv_s("MS_EXE_DIR", exeDir.c_str());
#else
	setenv("MS_EXE_DIR", exeDir.c_str(), 1);
#endif

	// With no script argument, run assets/main.ms -- from the working directory
	// if it's there (the development case: `./build/mac-arm64/raylib-miniscript` run from
	// a repo whose assets/ are live, not the post-build copy), otherwise from
	// beside the executable.  That second path is what a packaged app needs: its
	// payload ships next to the binary, and launched from the Finder or a
	// desktop shortcut the working directory is somewhere else entirely.
	// -usr / -usr2 / --ignore-prefs are ours; the first argument that is not
	// takes the place argv[1] used to have.
	userdisks::Args args = userdisks::ParseArgs(argc, argv);
	userdisks::SetArgs(args);

	// --profile <name>: sample the script as it runs, and write a report when
	// it ends (including on Ctrl-C).
	if (!args.profileBase.empty()) {
		profiler::Start(args.profileBase.c_str(),
			args.profileInterval > 0 ? (unsigned int)args.profileInterval : 0);
		profiler::InstallInterruptHandler();
	}

	String defaultScript = "assets/main.ms";
	if (!FileExists(defaultScript.c_str())) defaultScript = exeDir + "/assets/main.ms";
	const char* scriptPath = args.scriptPath.empty() ? defaultScript.c_str() : args.scriptPath.c_str();

	// shellArgs: the script path, then the script's own arguments, as in MS1.
	std::vector<String> shellArgs;
	shellArgs.push_back(String(scriptPath));
	shellArgs.insert(shellArgs.end(), args.scriptArgs.begin(), args.scriptArgs.end());
	SetShellArgs(shellArgs);

	// MS_SCRIPT_DIR: directory containing the script being run
	UpdateScriptDir(scriptPath);

	// The boot script's own directory is the payload: its hw/ becomes /hw, the
	// hardware disk, holding whatever resources the host application ships
	// with; its sys/ becomes /sys, the system disk.  Both are read-only.  That
	// also gives those resources a path that does not depend on the working
	// directory, which a packaged app launched from the Finder needs.
	MountDisksAtBoot(scriptPath);
#else
	// The file package, if any, is already loaded: emscripten holds main()
	// until it is.  The user disks are left to MainLoop, which can wait for
	// browser storage.
	MountAppPayload("assets/main.ms");
	userdisks::LoadHostOptions(PayloadDir("assets/main.ms"));
#endif

	// Initialize MiniScript
	InitMiniScript();
	SnapshotLaunchEnvironment();

	// Load the main script
#ifdef PLATFORM_WEB
	SetShellArgs({ String("assets/main.ms") });
	bootScriptPath = "assets/main.ms";
#else
	bootScriptPath = scriptPath;
#endif
	Boot(true);

	// Main loop
#ifdef PLATFORM_WEB
	emscripten_set_main_loop(MainLoop, 0, 1);
#else
	// Closing the window (the X button, or ESC) need not cut a script off
	// mid-run: one that polls WindowShouldClose() ends its own loop and runs its
	// cleanup afterwards.  So on a close request we keep stepping such a script
	// until it finishes -- but only for a grace period, in case it never does.
	// A script that never polls (a bare `while true`) is ended at once.
	//
	// raylib drops a close request at the next frame.  If the script saw it, and
	// is still drawing frames, then it chose to carry on (say, the user answered
	// Cancel to "Save changes?"), so the next request gets a grace period of its
	// own.  But if it didn't see it, then the deadline stands, so that the user
	// can still close a script stuck somewhere that doesn't poll.
	const double kCloseGraceSeconds = 2.0;
	double closeDeadline = -1;
	while (true) {
		MainLoop();
		if (interpreter.ExitRequested()) break;
		if (profiler::Interrupted()) break;
		if (IsWindowReady()) {
			if (WindowShouldClose()) {
				if (scriptState != RUNNING || !scriptPollsWindowClose) break;
				if (closeDeadline < 0) closeDeadline = GetTime() + kCloseGraceSeconds;
				else if (GetTime() > closeDeadline) break;
			} else if (scriptSawWindowClose) {
				closeDeadline = -1;
				scriptSawWindowClose = false;
			}
		} else if (scriptState == ERRORED || scriptState == COMPLETE) {
			// Headless script: nothing to keep on screen, so we're done.
			break;
		}
	}
#endif

	// Write the profile, if we were making one.
	if (profiler::Enabled()) profiler::Finish();

	// The `exit` state lives on the interpreter's VM, so read it before cleanup
	// releases the interpreter.
	bool exitRequested = interpreter.ExitRequested();
	int exitCode = interpreter.ExitCode();

	Teardown(false);

	// A script that failed should not report success, unless it chose its own
	// result code by calling `exit`.
	if (scriptState == ERRORED && !exitRequested) return 1;
	return exitCode;
}
