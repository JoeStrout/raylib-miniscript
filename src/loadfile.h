//
// loadfile.h
// raylib-miniscript
//
// The host's raylib LoadFileData/LoadFileText callbacks, on every platform.
//
// They are the reason a loader can read from a mount that has no real file
// (see fs::LoaderPath), and, once sandboxed, the check that keeps a loader
// which follows references inside the mounted disks (fs::IsContainedHostPath).
// On web they also read the in-memory file system first, and request the file
// from the server (freezing the page meanwhile) only when no file package is
// loaded.
//

#ifndef LOADFILE_H
#define LOADFILE_H

// Install the callbacks.  Call once at startup, before any script runs.
void InstallLoadFileHooks();

// A script's own LoadFileData / LoadFileText callback (raylib's
// SetLoad*Callback, as exposed to script) does not replace the host's: it is
// chained behind it, and consulted only for unmarked paths while unsandboxed.
// Pass null to remove it.
// (Signatures are raylib's LoadFileDataCallback and LoadFileTextCallback,
// spelled out so this header need not include raylib.h.)
void SetScriptLoadFileDataHook(unsigned char* (*callback)(const char* fileName, int* dataSize));
void SetScriptLoadFileTextHook(char* (*callback)(const char* fileName));

#ifdef PLATFORM_WEB
// True when a file package is loaded, i.e. the in-memory file system has an
// "assets" directory.  Decided once; after that, a file missing from the
// package is simply missing and costs no network request.
bool WebPackageLoaded();

// Read a file from the in-memory file system.  Returns a malloc'd buffer (one
// extra NUL byte after the data, so it also serves as a C string) and sets
// *size, or returns nullptr if there is no such regular file.
unsigned char* ReadMemFile(const char* path, int* size);

// Fetch a file from the server the page came from, whether or not a file
// package is loaded.  The page is frozen until it arrives.  Returns a malloc'd
// buffer (with one extra NUL byte, as ReadMemFile) and sets *size, or nullptr.
// For host use at boot -- a disk image too large to want in the package --
// never for a script-supplied path.
unsigned char* FetchFile(const char* url, int* size);
#endif

#endif
