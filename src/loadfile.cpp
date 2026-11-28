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
#include <emscripten/fetch.h>
#include <cstring>
#include <cstdlib>
#include <stdio.h>
#include <sys/stat.h>

EM_ASYNC_JS(unsigned char*, fetchData, (const char *_url, int *_size), {
	const url = UTF8ToString(_url);
	return await fetch(url).then(async (response)=>{
		if (response.status!==200) {
			console.warn(`LoadFileData: Failed loading ${url} (${response.status} ${response.statusText})`);
			return 0; // nullptr
		}
		const buffer = await response.arrayBuffer();
		let size = buffer.byteLength;
		// set the size variable
		(new Int32Array(HEAP8.buffer, _size))[0] = size;
		// allocate a buffer and copy the response into it
		let ptr = Module._malloc(size);
		(new Uint8Array(HEAP8.buffer, ptr, size)).set(new Uint8Array(buffer, 0, size));
		return ptr;
	});
});

EM_ASYNC_JS(char*, fetchText, (const char *_url), {
	const url = UTF8ToString(_url);
	return await fetch(url).then(async (response)=>{
		if (response.status!==200) {
			console.warn(`LoadFileText: Failed loading ${url} (${response.status} ${response.statusText})`);
			return 0; // nullptr
		}
		const text = await response.text();
		let size = lengthBytesUTF8(text)+1; // null terminator
		// allocate a buffer and copy the response into it
		let ptr = Module._malloc(size);
		stringToUTF8(text, ptr, size);
		return ptr;
	});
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
	unsigned char* fetched = fetchData(url, size);
	if (fetched == nullptr) return nullptr;
	// fetchData's buffer is exactly *size bytes; callers expect a NUL after it.
	unsigned char* data = (unsigned char*)realloc(fetched, (size_t)*size + 1);
	if (data == nullptr) { free(fetched); *size = 0; return nullptr; }
	data[*size] = '\0';
	return data;
}

// The package first, then the network; with a package loaded, a missing file
// is just missing.  (Plain C++, so a packaged read never unwinds asyncify.)
//
// Once sandboxed, never the network: every disk lives in the in-memory file
// system or in memory, so a path that reaches here and is not in it is simply
// not there -- and turning it into a request to the server would be a way to
// probe the server with paths of the script's choosing.
static unsigned char* DefaultLoadFileData(const char* path, int* size) {
	unsigned char* data = ReadMemFile(path, size);
	if (data != nullptr) return data;
	if (WebPackageLoaded() || fs::IsSandboxed()) { *size = 0; return nullptr; }
	return fetchData(path, size);
}

static char* DefaultLoadFileText(const char* path) {
	unsigned char* data = ReadMemFile(path, nullptr);
	if (data != nullptr) return (char*)data;
	if (WebPackageLoaded() || fs::IsSandboxed()) return nullptr;
	return fetchText(path);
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
