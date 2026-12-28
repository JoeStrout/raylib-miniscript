//
//  HostPaths.h
//  raylib-miniscript
//
//  Where this application keeps things on the host: its preferences, its
//  application-support directory, and the user's Documents folder.  raylib
//  offers nothing here, so these are the platform conventions spelled out.
//
//  Host-only, except that the trusted interpreter is told the user's folders
//  (see SetTrustedEnvProvider in InterpModule.h).  Nothing else in here is
//  reachable from script, and none of these paths is ever mounted as-is -- the prefs file lives *outside* every mount,
//  which is what keeps a sandboxed program from rewriting its own mount table
//  by editing preferences.
//
//  On web there is no host file system to speak of, only emscripten's
//  in-memory one; there the application's data directory is browser storage
//  (IndexedDB, through emscripten's IDBFS), and there are no preferences.
//

#ifndef HOSTPATHS_H
#define HOSTPATHS_H

#include "miniscript.h"

namespace hostpaths {

using MiniScript::String;

// The application's identity, which names its application-support directory and
// therefore its preferences.  Two applications built on this engine must not
// share either, so this is per-application rather than per-engine.  On web it
// also names the browser storage, which every page on one origin would
// otherwise share.
//
// Defaults to "raylib-miniscript", shared by every app that keeps it (the
// host warns when it writes preferences then); a host application overrides it by
// setting `appId` in its hostopts file (see UserDisks.h).  Setting it after
// anything has read a preference would silently split the prefs file in two, so
// it is set once, during boot, before the first PrefsPath() call.
void SetAppId(const String& appId);
const String& AppId();
bool HasAppId();    // true once SetAppId has accepted one (not the default)

// The user's home directory.  Empty if the platform will not say.
String HomeDir();

// Per-user, per-application storage for data the user does not manage directly:
//   macOS    ~/Library/Application Support/<appId>
//   Linux    $XDG_DATA_HOME/<appId>, or ~/.local/share/<appId>
//   Windows  %APPDATA%\<appId>
//   Web      /appdata/<appId>, a directory backed by IndexedDB (IDBFS)
// Not created by this call on desktop; see EnsureDir.
//
// On web the browser storage must be loaded first, so that nothing reads the
// directory before it holds what the last session left: call this only once
// StorageReady() returns true (until then it is empty).  An application that
// never asks for its data directory never touches IndexedDB at all.  If the
// browser refuses storage (some private-browsing modes do), the directory is
// still there but lasts only for this session, and the host log says so.
String AppDataDir();

// Whether AppDataDir (and DocumentsDir) can be used yet.  On web, the first call
// starts loading the browser storage, which finishes only after control returns
// to the browser; so poll this once per frame, never in a loop.  Always true on
// desktop.
bool StorageReady();

// Where preferences live: prefs.txt inside AppDataDir.  Putting it there rather
// than in ~/Library/Preferences avoids the macOS plist machinery (and its
// caching daemon, which does not expect a file edited behind its back).
// Empty on web: nothing a web user can mount outlives the page (a dropped file
// is gone on reload), so there is nothing to remember.
String PrefsPath();

// The user's documents folder -- a place they *do* manage directly, which is
// why the default user disk goes here rather than into application support.
//   macOS/Windows  ~/Documents
//   Linux          XDG_DOCUMENTS_DIR from ~/.config/user-dirs.dirs, else ~/Documents
// Falls back to the home directory if there is no Documents folder at all.
// On web, the application data directory: the only place a disk persists.
String DocumentsDir();

// The user's Downloads and Desktop folders (XDG_DOWNLOAD_DIR and
// XDG_DESKTOP_DIR on Linux), or empty if they have none.  Empty on web.
String DownloadsDir();
String DesktopDir();

// Where the mounted volumes are listed: /Volumes on macOS, / on Linux.  Empty
// on Windows, where the drives are not under any one folder, and on web.
String VolumesDir();

// mkdir -p.  True if the directory exists when we are done, whether or not we
// were the ones who made it.
bool EnsureDir(const String& path);

// True if path names an existing directory.
bool IsDirectory(const String& path);

// True if path names something that exists (file or directory).
bool Exists(const String& path);

// The fs host-write hook (fs::SetHostWriteHook) for this platform, or null if
// it needs none.  On web it copies the in-memory file system out to IndexedDB;
// see the definition for how overlapping requests are handled.
void (*HostWriteHook())();

} // namespace hostpaths

#endif // HOSTPATHS_H
