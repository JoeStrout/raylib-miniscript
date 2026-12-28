//
// loadfile.cpp
// raylib-miniscript
//
// The host's raylib LoadFileData/LoadFileText callbacks.  See loadfile.h.
//

// MiniScript before raylib: raylib.h #defines PI, which clobbers Math::PI.
#include "FileSystem.h"
#include "loadfile.h"
#include "raylib.h"
#include <cstring>

#ifdef PLATFORM_WEB

#include <emscripten.h>
#include <cstring>
#include <cstdlib>
#include <stdio.h>
#include <sys/stat.h>

// Get a file from the server, waiting for it.  Returns a malloc'd buffer with
// one extra NUL byte after the data, or 0.
//
// This is a synchronous request: the page is frozen until it is done.  The
// alternative, suspending the wasm stack with ASYNCIFY, instruments the
// interpreter's main loop, and optimizing the result took Safari over a
// gigabyte, which crashed the page on iOS (GitHub #18).  A page that loads a
// file package never gets here.
//
// A synchronous request may not ask for an ArrayBuffer, only text; so we ask
// for a charset that maps each byte to one character (0x80-0xFF to U+F780-F7FF).
EM_JS(unsigned char*, fetchSync, (const char* urlPtr, int* sizePtr), {
	const url = UTF8ToString(urlPtr);
	const xhr = new XMLHttpRequest();
	try {
		xhr.open('GET', url, false);
		xhr.overrideMimeType('text/plain; charset=x-user-defined');
		xhr.send();
	} catch (e) {
		console.warn(`Failed loading ${url} (${e})`);
		return 0;
	}
	if (xhr.status !== 200) {
		console.warn(`Failed loading ${url} (${xhr.status} ${xhr.statusText})`);
		return 0;
	}
	const text = xhr.responseText;
	let bytes = new Uint8Array(text.length);
	for (let i = 0; i < text.length; i++) {
		const c = text.charCodeAt(i);
		if (c > 0x7F && (c < 0xF780 || c > 0xF7FF)) {
			// A byte order mark overrides the charset we asked for: this is
			// UTF-8 text, already decoded (and without its mark).
			bytes = new TextEncoder().encode(text);
			break;
		}
		bytes[i] = c & 0xFF;
	}
	const ptr = _malloc(bytes.length + 1);
	if (!ptr) return 0;
	HEAPU8.set(bytes, ptr);
	HEAPU8[ptr + bytes.length] = 0;
	HEAP32[sizePtr >> 2] = bytes.length;
	return ptr;
});

bool WebPackageLoaded() {
	static int loaded = -1;
	if (loaded < 0) {
		struct stat st;
		loaded = (stat("assets", &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
	}
	return loaded == 1;
}

unsigned char* ReadMemFile(const char* path, int* size) {
	if (size) *size = 0;
	struct stat st;
	if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return nullptr;
	FILE* f = fopen(path, "rb");
	if (f == nullptr) return nullptr;
	unsigned char* data = (unsigned char*)malloc((size_t)st.st_size + 1);
	if (data == nullptr) { fclose(f); return nullptr; }
	size_t got = fread(data, 1, (size_t)st.st_size, f);
	fclose(f);
	data[got] = '\0';
	if (size) *size = (int)got;
	return data;
}

unsigned char* FetchFile(const char* url, int* size) {
	*size = 0;
	return fetchSync(url, size);
}

// The package first, then the network; with a package loaded, a missing file
// is just missing.
//
// Once sandboxed, never the network: every disk lives in the in-memory file
// system or in memory, so a path that reaches here and is not in it is simply
// not there -- and turning it into a request to the server would be a way to
// probe the server with paths of the script's choosing.
static unsigned char* DefaultLoadFileData(const char* path, int* size) {
	unsigned char* data = ReadMemFile(path, size);
	if (data != nullptr) return data;
	if (WebPackageLoaded() || fs::IsSandboxed()) { *size = 0; return nullptr; }
	return FetchFile(path, size);
}

static char* DefaultLoadFileText(const char* path) {
	unsigned char* data = ReadMemFile(path, nullptr);
	if (data != nullptr) return (char*)data;
	if (WebPackageLoaded() || fs::IsSandboxed()) return nullptr;
	int size;
	return (char*)FetchFile(path, &size);
}

#endif // PLATFORM_WEB

//--------------------------------------------------------------------------------
// Platform-independent part
//--------------------------------------------------------------------------------

static unsigned char* (*scriptDataHook)(const char*, int*) = nullptr;
static char* (*scriptTextHook)(const char*) = nullptr;

static unsigned char* HostLoadFileData(const char* path, int* size);
static char* HostLoadFileText(const char* path);

#ifndef PLATFORM_WEB
// raylib's own behavior, trace messages and all: step aside for one call.
static unsigned char* DefaultLoadFileData(const char* path, int* size) {
	SetLoadFileDataCallback(nullptr);
	unsigned char* data = LoadFileData(path, size);
	SetLoadFileDataCallback(HostLoadFileData);
	return data;
}

static char* DefaultLoadFileText(const char* path) {
	SetLoadFileTextCallback(nullptr);
	char* text = LoadFileText(path);
	SetLoadFileTextCallback(HostLoadFileText);
	return text;
}
#endif

// Once sandboxed, an unmarked path reaching here was either handed out by
// fs::HostPath (so it is inside a mount) or built by a loader from a file's
// contents (a glTF buffer, a BMFont page, an OBJ texture, an m3d include) --
// and the latter is where a disk could otherwise reach out of the sandbox.
static bool UnmarkedAllowed(const char* path) {
	if (!fs::IsSandboxed()) return true;
	if (fs::IsContainedHostPath(path)) return true;
	fs::LogRejection(MiniScript::String(path), "loader path is not on any disk");
	return false;
}

static unsigned char* HostLoadFileData(const char* path, int* size) {
	*size = 0;
	if (fs::IsMarkedPath(path)) {
		MiniScript::String target;
		if (!fs::MarkedPathTarget(path, target)) return nullptr;
		MiniScript::BinaryData* data = fs::ReadBinary(target);
		if (data == nullptr) return nullptr;
		unsigned char* result = nullptr;
		if (data->length > 0 && data->length <= 0x7FFFFFFF) {
			result = (unsigned char*)MemAlloc((unsigned int)data->length);
			if (result != nullptr) {
				memcpy(result, data->bytes, (size_t)data->length);
				*size = (int)data->length;
			}
		}
		delete data;
		return result;
	}
	if (!UnmarkedAllowed(path)) return nullptr;
	// A script's callback would see a real path; once sandboxed, it does not
	// get to (and could only have been installed before the latch).  The latch
	// itself, not IsSandboxed: a load made by trusted code must not run a
	// script function either, since the callback runs on whatever VM installed
	// it, with the trusted interpreter's privilege still in force.
	if (scriptDataHook != nullptr && !fs::IsLatched()) return scriptDataHook(path, size);
	return DefaultLoadFileData(path, size);
}

static char* HostLoadFileText(const char* path) {
	if (fs::IsMarkedPath(path)) {
		MiniScript::String target;
		if (!fs::MarkedPathTarget(path, target)) return nullptr;
		MiniScript::String text;
		if (!fs::ReadText(target, text)) return nullptr;
		size_t n = (size_t)text.LengthB();
		char* result = (char*)MemAlloc((unsigned int)(n + 1));
		if (result == nullptr) return nullptr;
		memcpy(result, text.c_str(), n);
		result[n] = '\0';
		return result;
	}
	if (!UnmarkedAllowed(path)) return nullptr;
	if (scriptTextHook != nullptr && !fs::IsLatched()) return scriptTextHook(path);
	return DefaultLoadFileText(path);
}

void InstallLoadFileHooks() {
	SetLoadFileDataCallback(HostLoadFileData);
	SetLoadFileTextCallback(HostLoadFileText);
}

void SetScriptLoadFileDataHook(unsigned char* (*callback)(const char*, int*)) {
	scriptDataHook = callback;
}

void SetScriptLoadFileTextHook(char* (*callback)(const char*)) {
	scriptTextHook = callback;
}
