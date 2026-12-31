//
//  FileSystem.cpp
//  raylib-miniscript
//
//  See FileSystem.h.  Path manipulation in here is done in std::string rather
//  than MiniScript::String: the byte-vs-codepoint indexing rules differ between
//  the two, and path folding is one place where getting that wrong is a
//  security bug rather than a display glitch.  Conversion happens at the API
//  boundary only.
//

#include "FileSystem.h"
#include "Sandbox.h"
#include "external/miniz/miniz.h"

#include <stdio.h>
#include <string.h>
#include <string>
#include <map>
#include <time.h>
#include "unicodeUtil.h"

#if _WIN32 || _WIN64
	#define WINDOWS 1
	#include <windows.h>
	#include <direct.h>
	#include <sys/stat.h>
	#define PATHSEP '\\'
	#define getcwd _getcwd
	#define chdir _chdir
	#ifndef PATH_MAX
		#define PATH_MAX MAX_PATH  // MinGW defines PATH_MAX, but MSVC doesn't
	#endif
#else
	#include <dirent.h>
	#include <limits.h>
	#include <stdlib.h>
	#include <sys/stat.h>
	#include <unistd.h>
	#define PATHSEP '/'
#endif

namespace fs {

//--------------------------------------------------------------------------------
// Module state
//--------------------------------------------------------------------------------

// Function-local statics: a String cannot safely be constructed at static-init
// time, before the runtime's string machinery exists.

struct MountEntry {
	String name;
	Backend* backend;
	bool listed;
};

static std::vector<MountEntry>& mounts() {
	static std::vector<MountEntry> m;
	return m;
}

static std::string& virtualCwd() {
	static std::string cwd = "/";
	return cwd;
}

// Whether the code running right now is confined to the mounts: latched, and
// not the trusted interpreter's slice.  Everything in this file that changes
// behavior "once sandboxed" asks this, so trusted code sees the host file
// system exactly as the host did before the latch.  See Sandbox.h.
static bool Restricted() { return sandbox::IsRestricted(); }

//--------------------------------------------------------------------------------
// Diagnostics
//--------------------------------------------------------------------------------

void LogRejection(const String& path, const char* reason) {
	fprintf(stderr, "[fs] rejected \"%s\": %s\n", path.c_str(), reason);
}

bool RefuseWhenSandboxed(const char* what) {
	if (!Restricted()) return false;
	fprintf(stderr, "[fs] refused %s: not available in sandbox mode\n", what);
	return true;
}

bool RefuseWhenLatched(const char* what) {
	if (!sandbox::IsLatched()) return false;
	fprintf(stderr, "[fs] refused %s: not available after the sandbox latch\n", what);
	return true;
}

//--------------------------------------------------------------------------------
// Host path helpers (native separators)
//--------------------------------------------------------------------------------

// Canonicalize an existing host path.  Fails if it does not exist (on POSIX;
// _fullpath is purely lexical, so on Windows it succeeds either way).
static bool RealPathOfExisting(const std::string& path, std::string& out) {
#if WINDOWS
	char buf[MAX_PATH];
	// _fullpath canonicalizes but does not resolve symlinks or junctions.  A
	// Windows build that must resist reparse-point escapes needs
	// GetFinalPathNameByHandle here instead.
	if (_fullpath(buf, path.c_str(), sizeof(buf)) == NULL) return false;
	out = buf;
	return true;
#else
	char buf[PATH_MAX];
	if (realpath(path.c_str(), buf) == NULL) return false;
	out = buf;
	return true;
#endif
}

// Canonicalize a host path that may not exist yet, by canonicalizing its parent
// and re-appending the final component.  Creating a file needs this: the target
// is not there to resolve, but its directory is, and that is the part a symlink
// could use to escape.
static bool CanonicalizeHostPath(const std::string& path, std::string& out) {
	if (RealPathOfExisting(path, out)) return true;

	size_t slash = path.find_last_of(PATHSEP);
	if (slash == std::string::npos) return false;
	std::string parent = path.substr(0, slash);
	std::string name = path.substr(slash + 1);
	if (parent.empty()) parent = std::string(1, PATHSEP);
	if (name.empty() || name == "." || name == "..") return false;

	std::string canonParent;
	if (!RealPathOfExisting(parent, canonParent)) return false;
	if (!canonParent.empty() && canonParent[canonParent.size() - 1] == PATHSEP) out = canonParent + name;
	else out = canonParent + PATHSEP + name;
	return true;
}

// Is `path` the root itself, or inside it?  The component-boundary check is what
// keeps a mount at /Users/joe/usr from also matching /Users/joe/usr2.
static bool IsUnderRoot(const std::string& path, const std::string& root) {
	if (root.empty()) return true;
	if (path.size() < root.size()) return false;
	if (path.compare(0, root.size(), root) != 0) return false;
	if (path.size() == root.size()) return true;
	if (root[root.size() - 1] == PATHSEP) return true;   // root is "/" or similar
	return path[root.size()] == PATHSEP;
}

static String TimestampToString(const struct tm& t) {
	char buf[32];
	snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
		1900 + t.tm_year, 1 + t.tm_mon, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
	return String(buf);
}

//--------------------------------------------------------------------------------
// Backend defaults
//--------------------------------------------------------------------------------

bool Backend::ReadText(const String& path, String& outText) {
	BinaryData* data = ReadBinary(path);
	if (data == nullptr) return false;
	outText = String((const char*)data->bytes, (size_t)data->length);
	delete data;
	return true;
}

static const char* kReadOnly = "disk is read-only";

bool Backend::WriteBinary(const String& path, const unsigned char* data, long length, String& outErr) {
	(void)path; (void)data; (void)length;
	outErr = kReadOnly;
	return false;
}

bool Backend::WriteText(const String& path, const String& text, String& outErr) {
	return WriteBinary(path, (const unsigned char*)text.c_str(), (long)text.sizeB(), outErr);
}

bool Backend::MakeDir(const String& path, String& outErr) {
	(void)path;
	outErr = kReadOnly;
	return false;
}

bool Backend::Delete(const String& path, String& outErr) {
	(void)path;
	outErr = kReadOnly;
	return false;
}

bool Backend::Rename(const String& oldPath, const String& newPath, String& outErr) {
	(void)oldPath; (void)newPath;
	outErr = kReadOnly;
	return false;
}

//--------------------------------------------------------------------------------
// RealDirBackend
//--------------------------------------------------------------------------------

RealDirBackend* RealDirBackend::Open(const String& basePath, bool writable) {
	std::string canon;
	if (!RealPathOfExisting(std::string(basePath.c_str()), canon)) return nullptr;
	// Strip a trailing separator so the component-boundary test below is exact.
	// "/" itself has nothing to strip, and IsUnderRoot handles it separately.
	while (canon.size() > 1 && canon[canon.size() - 1] == PATHSEP) canon.erase(canon.size() - 1);
	return new RealDirBackend(String(canon.c_str()), writable, true);
}

bool RealDirBackend::NativePath(const String& relPath, String& outNative) const {
	if (!contained) {
		// Passthrough: hand the host exactly what it would have received before
		// this layer existed, native separators and all.
		outNative = relPath;
		return true;
	}

	std::string rel(relPath.c_str());
#if WINDOWS
	for (size_t i = 0; i < rel.size(); i++) if (rel[i] == '/') rel[i] = PATHSEP;
#endif
	std::string root(base.c_str());
	std::string full = root;
	if (!rel.empty()) {
		if (full.empty() || full[full.size() - 1] != PATHSEP) full += PATHSEP;
		full += rel;
	}

	std::string canon;
	// A path we cannot canonicalize is simply one that is not there -- an
	// ordinary miss, not worth logging.
	if (!CanonicalizeHostPath(full, canon)) return false;

	if (!IsUnderRoot(canon, root)) {
		// This one is worth logging: a symlink (or something stranger) inside
		// the mount points back out of it.
		LogRejection(relPath, "resolves outside its mount root");
		return false;
	}
	outNative = String(canon.c_str());
	return true;
}

bool RealDirBackend::RealPath(const String& path, String& outRealPath) {
	NoteActivity(kActivityRead);
	return NativePath(path, outRealPath);
}

bool RealDirBackend::GetFileNames(const String& dirPath, std::vector<String>& outNames) {
	NoteActivity(kActivityRead);
	String native;
	if (!NativePath(dirPath, native)) return false;
#if WINDOWS
	std::string pattern = std::string(native.c_str()) + "\\*";
	WIN32_FIND_DATA data;
	HANDLE hFind = FindFirstFile(pattern.c_str(), &data);
	if (hFind == INVALID_HANDLE_VALUE) return false;
	do {
		if (strcmp(data.cFileName, ".") == 0 || strcmp(data.cFileName, "..") == 0) continue;
		outNames.push_back(String(data.cFileName));
	} while (FindNextFile(hFind, &data) != 0);
	FindClose(hFind);
	return true;
#else
	DIR* dir = opendir(native.c_str());
	if (dir == NULL) return false;
	while (struct dirent* entry = readdir(dir)) {
		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
		outNames.push_back(String(entry->d_name));
	}
	closedir(dir);
	return true;
#endif
}

bool RealDirBackend::GetFileInfo(const String& path, FileInfo& outInfo) {
	NoteActivity(kActivityRead);
	String native;
	if (!NativePath(path, native)) return false;
#if WINDOWS
	struct _stati64 stats;
	if (_stati64(native.c_str(), &stats) != 0) return false;
	outInfo.isDirectory = (stats.st_mode & _S_IFDIR) != 0;
	outInfo.size = (long)stats.st_size;
	struct tm t;
	localtime_s(&t, &stats.st_mtime);
#else
	struct stat stats;
	if (stat(native.c_str(), &stats) < 0) return false;
	outInfo.isDirectory = S_ISDIR(stats.st_mode);
	outInfo.size = (long)stats.st_size;
	struct tm t;
	tzset();
	#if defined(__APPLE__) || defined(__FreeBSD__)
		localtime_r(&(stats.st_mtimespec.tv_sec), &t);
	#else
		localtime_r(&stats.st_mtime, &t);
	#endif
#endif
	outInfo.date = TimestampToString(t);
	return true;
}

BinaryData* RealDirBackend::ReadBinary(const String& path) {
	NoteActivity(kActivityRead);
	String native;
	if (!NativePath(path, native)) return nullptr;
	FILE* f = fopen(native.c_str(), "rb");
	if (f == NULL) return nullptr;

	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size < 0) { fclose(f); return nullptr; }

	BinaryData* data = BinaryData::New((int)size);
	if (data == nullptr) { fclose(f); return nullptr; }
	if (size > 0 && fread(data->bytes, 1, (size_t)size, f) != (size_t)size) {
		fclose(f);
		delete data;
		return nullptr;
	}
	fclose(f);
	return data;
}

bool RealDirBackend::WriteBinary(const String& path, const unsigned char* data, long length, String& outErr) {
	NoteActivity(kActivityWrite);
	if (!writable) { outErr = kReadOnly; return false; }
	String native;
	if (!NativePath(path, native)) { outErr = "invalid path"; return false; }
	FILE* f = fopen(native.c_str(), "wb");
	if (f == NULL) { outErr = "could not open file for writing"; return false; }
	size_t written = (length > 0) ? fwrite(data, 1, (size_t)length, f) : 0;
	fclose(f);
	if ((long)written != length) { outErr = "write error"; NoteHostWrite(); return false; }
	NoteHostWrite();
	return true;
}

bool RealDirBackend::MakeDir(const String& path, String& outErr) {
	NoteActivity(kActivityWrite);
	if (!writable) { outErr = kReadOnly; return false; }
	String native;
	if (!NativePath(path, native)) { outErr = "invalid path"; return false; }
#if WINDOWS
	bool ok = CreateDirectory(native.c_str(), NULL) != 0;
#else
	bool ok = (mkdir(native.c_str(), 0755) == 0);
#endif
	if (!ok) { outErr = "could not create directory"; return false; }
	NoteHostWrite();
	return true;
}

bool RealDirBackend::Delete(const String& path, String& outErr) {
	NoteActivity(kActivityWrite);
	if (!writable) { outErr = kReadOnly; return false; }
	FileInfo info;
	if (!GetFileInfo(path, info)) { outErr = "file not found"; return false; }
	String native;
	if (!NativePath(path, native)) { outErr = "invalid path"; return false; }
#if WINDOWS
	bool ok = info.isDirectory ? (RemoveDirectory(native.c_str()) != 0)
	                           : (DeleteFile(native.c_str()) != 0);
#else
	bool ok = (remove(native.c_str()) == 0);
#endif
	if (!ok) { outErr = "could not delete"; return false; }
	NoteHostWrite();
	return true;
}

bool RealDirBackend::Rename(const String& oldPath, const String& newPath, String& outErr) {
	NoteActivity(kActivityWrite);
	if (!writable) { outErr = kReadOnly; return false; }
	String oldNative, newNative;
	if (!NativePath(oldPath, oldNative) || !NativePath(newPath, newNative)) {
		outErr = "invalid path";
		return false;
	}
#if WINDOWS
	bool ok = MoveFileExA(oldNative.c_str(), newNative.c_str(),
		MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) != 0;
#else
	bool ok = (rename(oldNative.c_str(), newNative.c_str()) == 0);
#endif
	if (!ok) { outErr = "could not rename"; return false; }
	NoteHostWrite();
	return true;
}

Backend* PassthroughBackend() {
	// Unsandboxed mode still goes through a Backend, so that every call site is
	// written exactly once.  An "if (IsSandboxed())" branch at each of the
	// several dozen path-taking intrinsics would be precisely the bypass
	// surface this layer exists to remove.
	static RealDirBackend* passthrough = new RealDirBackend(String(""), true, false);
	return passthrough;
}

//--------------------------------------------------------------------------------
// ZipBackend
//--------------------------------------------------------------------------------

// The in-memory state behind a ZipBackend: the whole archive's bytes, a miniz
// reader over them, and an index from mount-relative path to entry.  Kept out of
// the header so that only this file sees miniz.
struct ZipBackend::Impl {
	struct Node {
		bool isDir = false;
		int entry = -1;          // index in the archive; -1 for an implied folder
		time_t mtime = 0;        // for an implied folder, its newest descendant's
	};

	std::vector<unsigned char> bytes;
	// On the heap, and never copied: miniz's memory reader keeps a pointer to
	// its own mz_zip_archive, so a copy of the struct reads through a dangling
	// pointer.  Null when closed.
	mz_zip_archive* reader = nullptr;
	std::map<std::string, Node> index;    // key: mount-relative path, no trailing '/'
	std::vector<std::string> entryPaths;  // per archive entry; "" if unreachable
	time_t archiveTime = 0;

	~Impl() { CloseReader(); }

	void CloseReader() {
		if (reader != nullptr) {
			mz_zip_reader_end(reader);
			delete reader;
		}
		reader = nullptr;
	}

	// Take ownership of an archive's bytes and index them.  On failure the
	// previous state is untouched.
	bool Load(std::vector<unsigned char>& newBytes);

	const Node* Find(const std::string& path) const {
		std::map<std::string, Node>::const_iterator it = index.find(path);
		return it == index.end() ? nullptr : &it->second;
	}

	bool IsDir(const std::string& path) const {
		if (path.empty()) return true;   // the root
		const Node* n = Find(path);
		return n != nullptr && n->isDir;
	}

	bool HasChildren(const std::string& dir) const {
		std::string prefix = dir + "/";
		std::map<std::string, Node>::const_iterator it = index.lower_bound(prefix);
		return it != index.end() && it->first.compare(0, prefix.size(), prefix) == 0;
	}
};

// Turn an archive entry name into a mount-relative path, or fail if it is not
// a clean relative path.  The trailing '/' that marks a directory entry is
// stripped here; the caller learns directory-ness from miniz.
static bool ZipEntryPath(const char* name, std::string& out) {
	std::string n(name);
	if (n.empty() || n[0] == '/' || n.find('\\') != std::string::npos) return false;
	if (n[n.size() - 1] == '/') n.erase(n.size() - 1);
	if (n.empty()) return false;
	size_t start = 0;
	while (start <= n.size()) {
		size_t slash = n.find('/', start);
		if (slash == std::string::npos) slash = n.size();
		std::string part = n.substr(start, slash - start);
		if (part.empty() || part == "." || part == "..") return false;
		start = slash + 1;
	}
	out = n;
	return true;
}

static std::string ParentOf(const std::string& path) {
	size_t slash = path.find_last_of('/');
	return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

bool ZipBackend::Impl::Load(std::vector<unsigned char>& newBytes) {
	mz_zip_archive* newReader = new mz_zip_archive();
	memset(newReader, 0, sizeof(*newReader));
	if (!mz_zip_reader_init_mem(newReader, newBytes.data(), newBytes.size(), 0)) {
		delete newReader;
		return false;
	}

	std::map<std::string, Node> newIndex;
	std::vector<std::string> newPaths;
	mz_uint count = mz_zip_reader_get_num_files(newReader);
	for (mz_uint i = 0; i < count; i++) {
		mz_zip_archive_file_stat st;
		std::string path;
		if (!mz_zip_reader_file_stat(newReader, i, &st) || !ZipEntryPath(st.m_filename, path)) {
			newPaths.push_back(std::string());
			continue;
		}
		newPaths.push_back(path);
		// A duplicated name keeps its first entry.
		if (newIndex.find(path) == newIndex.end() || newIndex[path].entry < 0) {
			Node& node = newIndex[path];
			node.isDir = st.m_is_directory != 0;
			node.entry = (int)i;
			node.mtime = st.m_time;
		}
		// Every ancestor is a folder, whether or not the archive says so.
		for (std::string dir = ParentOf(path); !dir.empty(); dir = ParentOf(dir)) {
			Node& anc = newIndex[dir];
			anc.isDir = true;
			if (anc.entry < 0 && st.m_time > anc.mtime) anc.mtime = st.m_time;
		}
	}

	// An entry that is a file in one place and an implied folder in another
	// (both "a" and "a/b") is a malformed archive; the folder wins, since
	// otherwise its contents would be unreachable.  Nothing to do here: the
	// ancestor loop above already set isDir on it.

	CloseReader();
	bytes.swap(newBytes);
	// The reader points into the vector's storage, which swap() moves intact.
	reader = newReader;
	index.swap(newIndex);
	entryPaths.swap(newPaths);
	return true;
}

static bool ReadHostFile(const std::string& path, std::vector<unsigned char>& out) {
	FILE* f = fopen(path.c_str(), "rb");
	if (f == NULL) return false;
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size < 0) { fclose(f); return false; }
	out.resize((size_t)size);
	bool ok = size == 0 || fread(out.data(), 1, (size_t)size, f) == (size_t)size;
	fclose(f);
	return ok;
}

static time_t HostFileTime(const std::string& path) {
	struct stat stats;
	if (stat(path.c_str(), &stats) != 0) return 0;
	return stats.st_mtime;
}

bool ZipBackend::LooksLikeZip(const String& hostPath) {
	FILE* f = fopen(hostPath.c_str(), "rb");
	if (f == NULL) return false;
	unsigned char sig[4] = {0, 0, 0, 0};
	size_t n = fread(sig, 1, 4, f);
	fclose(f);
	if (n != 4 || sig[0] != 'P' || sig[1] != 'K') return false;
	return (sig[2] == 3 && sig[3] == 4)      // a local file header: the usual case
	    || (sig[2] == 5 && sig[3] == 6);     // end of central directory: an empty archive
}

ZipBackend* ZipBackend::Open(const String& archivePath, bool writable) {
	std::string canon;
	// Canonicalized so that a save replaces the archive itself, not a symlink
	// to it.
	if (!RealPathOfExisting(std::string(archivePath.c_str()), canon)) return nullptr;
	std::vector<unsigned char> bytes;
	if (!ReadHostFile(canon, bytes)) return nullptr;

	ZipBackend* zb = new ZipBackend();
	zb->impl = new Impl();
	if (!zb->impl->Load(bytes)) { delete zb; return nullptr; }
	zb->archivePath = String(canon.c_str());
	zb->writable = writable;
	zb->impl->archiveTime = HostFileTime(canon);
	return zb;
}

ZipBackend* ZipBackend::FromBytes(const unsigned char* data, long length) {
	if (data == nullptr || length <= 0) return nullptr;
	std::vector<unsigned char> bytes(data, data + length);
	ZipBackend* zb = new ZipBackend();
	zb->impl = new Impl();
	if (!zb->impl->Load(bytes)) { delete zb; return nullptr; }
	zb->writable = false;
	zb->impl->archiveTime = time(NULL);
	return zb;
}

ZipBackend::~ZipBackend() {
	delete impl;
}

void ZipBackend::Close() {
	// Nothing is pending -- every mutation has already been saved -- so closing
	// only lets go of the memory.
	if (impl != nullptr) {
		impl->CloseReader();
		impl->index.clear();
		impl->entryPaths.clear();
		std::vector<unsigned char>().swap(impl->bytes);
	}
}

static String ZipTimeString(time_t t) {
	struct tm tmv;
#if WINDOWS
	localtime_s(&tmv, &t);
#else
	localtime_r(&t, &tmv);
#endif
	return TimestampToString(tmv);
}

bool ZipBackend::GetFileNames(const String& dirPath, std::vector<String>& outNames) {
	NoteActivity(kActivityRead);
	std::string dir(dirPath.c_str());
	if (!impl->IsDir(dir)) return false;
	std::string prefix = dir.empty() ? std::string() : dir + "/";
	std::map<std::string, Impl::Node>::const_iterator it = impl->index.lower_bound(prefix);
	for (; it != impl->index.end(); ++it) {
		const std::string& p = it->first;
		if (p.compare(0, prefix.size(), prefix) != 0) break;
		std::string rest = p.substr(prefix.size());
		if (rest.empty() || rest.find('/') != std::string::npos) continue;
		outNames.push_back(String(rest.c_str()));
	}
	return true;
}

bool ZipBackend::GetFileInfo(const String& path, FileInfo& outInfo) {
	NoteActivity(kActivityRead);
	std::string p(path.c_str());
	if (p.empty()) {
		outInfo.isDirectory = true;
		outInfo.size = 0;
		outInfo.date = ZipTimeString(impl->archiveTime);
		return true;
	}
	const Impl::Node* node = impl->Find(p);
	if (node == nullptr) return false;
	outInfo.isDirectory = node->isDir;
	outInfo.size = 0;
	outInfo.date = ZipTimeString(node->mtime);
	outInfo.comment = String();
	if (node->entry >= 0) {
		mz_zip_archive_file_stat st;
		if (mz_zip_reader_file_stat(impl->reader, (mz_uint)node->entry, &st)) {
			if (!node->isDir) outInfo.size = (long)st.m_uncomp_size;
			outInfo.comment = String(st.m_comment);
		}
	}
	return true;
}

BinaryData* ZipBackend::ReadBinary(const String& path) {
	NoteActivity(kActivityRead);
	const Impl::Node* node = impl->Find(std::string(path.c_str()));
	if (node == nullptr || node->isDir || node->entry < 0) return nullptr;
	mz_zip_archive_file_stat st;
	if (!mz_zip_reader_file_stat(impl->reader, (mz_uint)node->entry, &st)) return nullptr;
	if (st.m_uncomp_size > 0x7FFFFFFF) return nullptr;
	BinaryData* data = BinaryData::New((int)st.m_uncomp_size);
	if (data == nullptr) return nullptr;
	if (st.m_uncomp_size > 0 &&
	    !mz_zip_reader_extract_to_mem(impl->reader, (mz_uint)node->entry, data->bytes, (size_t)st.m_uncomp_size, 0)) {
		delete data;
		return nullptr;
	}
	return data;
}

// One mutation, applied while copying the archive.  Each of the public
// mutating methods validates its arguments against the index and then
// describes itself as one of these.
struct ZipBackend::Edit {
	enum Kind { Write, MakeDir, Delete, Rename } kind;
	std::string path;      // the target; for Rename, the old path
	std::string newPath;   // Rename only
	const unsigned char* data = nullptr;
	long length = 0;
};

static bool IsSameOrUnder(const std::string& path, const std::string& dir) {
	if (path.compare(0, dir.size(), dir) != 0) return false;
	return path.size() == dir.size() || path[dir.size()] == '/';
}

// Write a complete archive to a temporary file beside the original, then rename
// it into place.  The original is not touched until the new one is complete
// on disk, so a failure at any point leaves it exactly as it was.
static bool ReplaceHostFile(const std::string& path, const void* data, size_t size, String& outErr) {
	std::string tmp = path + ".saving";
	FILE* f = fopen(tmp.c_str(), "wb");
	if (f == NULL) { outErr = "could not write disk"; return false; }
	bool ok = (size == 0 || fwrite(data, 1, size, f) == size);
	if (fflush(f) != 0) ok = false;
#if !WINDOWS
	if (ok && fsync(fileno(f)) != 0) ok = false;
#endif
	if (fclose(f) != 0) ok = false;
	if (!ok) { remove(tmp.c_str()); outErr = "could not write disk"; return false; }
#if WINDOWS
	ok = MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
	ok = rename(tmp.c_str(), path.c_str()) == 0;
#endif
	if (!ok) { remove(tmp.c_str()); outErr = "could not replace disk"; return false; }
	NoteHostWrite();
	return true;
}

bool ZipBackend::Save(const Edit& edit, String& outErr) {
	mz_zip_archive writer;
	memset(&writer, 0, sizeof(writer));
	if (!mz_zip_writer_init_heap(&writer, 0, impl->bytes.size() + (size_t)edit.length + 1024)) {
		outErr = "out of memory";
		return false;
	}
	bool ok = true;
	time_t now = time(NULL);

	mz_uint count = mz_zip_reader_get_num_files(impl->reader);
	for (mz_uint i = 0; ok && i < count; i++) {
		const std::string& p = impl->entryPaths[i];
		bool reachable = !p.empty();

		if (reachable && (edit.kind == Edit::Write || edit.kind == Edit::Delete) && p == edit.path) {
			continue;   // dropped (and, for a write, re-added below)
		}
		if (reachable && edit.kind == Edit::Rename && p == edit.newPath) continue;
		if (reachable && edit.kind == Edit::Rename && IsSameOrUnder(p, edit.path)) {
			// miniz cannot rename an entry in passing, so this one is
			// decompressed and added again under its new name.  Its timestamp
			// and comment come along.
			mz_zip_archive_file_stat st;
			if (!mz_zip_reader_file_stat(impl->reader, i, &st)) { ok = false; break; }
			std::string name = edit.newPath + p.substr(edit.path.size());
			if (st.m_is_directory) name += "/";
			size_t size = 0;
			void* buf = nullptr;
			if (!st.m_is_directory) {
				buf = mz_zip_reader_extract_to_heap(impl->reader, i, &size, 0);
				if (buf == nullptr && st.m_uncomp_size > 0) { ok = false; break; }
			}
			MZ_TIME_T t = st.m_time;
			ok = mz_zip_writer_add_mem_ex_v2(&writer, name.c_str(), buf, size,
				st.m_comment, (mz_uint16)st.m_comment_size, MZ_DEFAULT_LEVEL,
				0, 0, &t, nullptr, 0, nullptr, 0) != 0;
			mz_free(buf);
			continue;
		}
		// Everything else is copied across still compressed, byte for byte --
		// including entries this backend cannot reach.
		ok = mz_zip_writer_add_from_zip_reader(&writer, impl->reader, i) != 0;
	}

	// Folders the archive only implied get real entries now that it is being
	// written anyway.  Otherwise deleting or moving the last file out of one
	// would make the folder itself vanish, which a real directory never does.
	std::map<std::string, Impl::Node>::const_iterator it = impl->index.begin();
	for (; ok && it != impl->index.end(); ++it) {
		if (it->second.entry >= 0) continue;
		std::string name = it->first;
		if (edit.kind == Edit::Rename && IsSameOrUnder(name, edit.path)) {
			name = edit.newPath + name.substr(edit.path.size());
		}
		name += "/";
		MZ_TIME_T t = it->second.mtime;
		ok = mz_zip_writer_add_mem_ex_v2(&writer, name.c_str(), nullptr, 0,
			nullptr, 0, MZ_DEFAULT_LEVEL, 0, 0, &t, nullptr, 0, nullptr, 0) != 0;
	}

	if (ok && edit.kind == Edit::Write) {
		MZ_TIME_T t = now;
		ok = mz_zip_writer_add_mem_ex_v2(&writer, edit.path.c_str(), edit.data, (size_t)edit.length,
			nullptr, 0, MZ_DEFAULT_LEVEL, 0, 0, &t, nullptr, 0, nullptr, 0) != 0;
	} else if (ok && edit.kind == Edit::MakeDir) {
		MZ_TIME_T t = now;
		std::string name = edit.path + "/";
		ok = mz_zip_writer_add_mem_ex_v2(&writer, name.c_str(), nullptr, 0,
			nullptr, 0, MZ_DEFAULT_LEVEL, 0, 0, &t, nullptr, 0, nullptr, 0) != 0;
	}

	void* outBuf = nullptr;
	size_t outSize = 0;
	if (ok) ok = mz_zip_writer_finalize_heap_archive(&writer, &outBuf, &outSize) != 0;
	mz_zip_writer_end(&writer);   // frees the writer's state, not outBuf
	if (!ok) {
		mz_free(outBuf);
		outErr = "could not build disk";
		return false;
	}

	std::string hostPath(archivePath.c_str());
	ok = ReplaceHostFile(hostPath, outBuf, outSize, outErr);
	if (ok) {
		std::vector<unsigned char> newBytes((unsigned char*)outBuf, (unsigned char*)outBuf + outSize);
		ok = impl->Load(newBytes);
		if (!ok) outErr = "could not reopen disk";
		impl->archiveTime = HostFileTime(hostPath);
	}
	mz_free(outBuf);
	return ok;
}

bool ZipBackend::WriteBinary(const String& path, const unsigned char* data, long length, String& outErr) {
	NoteActivity(kActivityWrite);
	if (!writable) { outErr = kReadOnly; return false; }
	std::string p(path.c_str());
	if (p.empty()) { outErr = "invalid path"; return false; }
	if (impl->IsDir(p)) { outErr = "is a directory"; return false; }
	if (!impl->IsDir(ParentOf(p))) { outErr = "directory not found"; return false; }
	Edit e;
	e.kind = Edit::Write;
	e.path = p;
	e.data = data;
	e.length = length;
	return Save(e, outErr);
}

bool ZipBackend::MakeDir(const String& path, String& outErr) {
	NoteActivity(kActivityWrite);
	if (!writable) { outErr = kReadOnly; return false; }
	std::string p(path.c_str());
	if (p.empty() || impl->Find(p) != nullptr) { outErr = "already exists"; return false; }
	if (!impl->IsDir(ParentOf(p))) { outErr = "directory not found"; return false; }
	Edit e;
	e.kind = Edit::MakeDir;
	e.path = p;
	return Save(e, outErr);
}

bool ZipBackend::Delete(const String& path, String& outErr) {
	NoteActivity(kActivityWrite);
	if (!writable) { outErr = kReadOnly; return false; }
	std::string p(path.c_str());
	const Impl::Node* node = impl->Find(p);
	if (p.empty() || node == nullptr) { outErr = "file not found"; return false; }
	// Same rule as a real directory: only an empty folder may be deleted.
	if (node->isDir && impl->HasChildren(p)) { outErr = "directory not empty"; return false; }
	Edit e;
	e.kind = Edit::Delete;
	e.path = p;
	return Save(e, outErr);
}

bool ZipBackend::Rename(const String& oldPath, const String& newPath, String& outErr) {
	NoteActivity(kActivityWrite);
	if (!writable) { outErr = kReadOnly; return false; }
	std::string from(oldPath.c_str()), to(newPath.c_str());
	const Impl::Node* source = impl->Find(from);
	if (from.empty() || source == nullptr) { outErr = "file not found"; return false; }
	if (to.empty()) { outErr = "invalid path"; return false; }
	if (!impl->IsDir(ParentOf(to))) { outErr = "directory not found"; return false; }
	if (IsSameOrUnder(to, from)) { outErr = "cannot move a folder into itself"; return false; }
	const Impl::Node* target = impl->Find(to);
	if (target != nullptr) {
		if (target->isDir != source->isDir) { outErr = "target already exists"; return false; }
		if (target->isDir && impl->HasChildren(to)) { outErr = "directory not empty"; return false; }
	}
	Edit e;
	e.kind = Edit::Rename;
	e.path = from;
	e.newPath = to;
	return Save(e, outErr);
}

//--------------------------------------------------------------------------------
// Mount table
//--------------------------------------------------------------------------------

void Mount(const String& name, Backend* backend, bool listed) {
	std::string n(name.c_str());
	if (n.empty() || n.find('/') != std::string::npos || n.find('\\') != std::string::npos) {
		LogRejection(name, "invalid mount name");
		delete backend;
		return;
	}
	std::vector<MountEntry>& m = mounts();
	for (size_t i = 0; i < m.size(); i++) {
		if (n == m[i].name.c_str()) {
			if (m[i].backend != backend && m[i].backend != nullptr) {
				m[i].backend->Close();
				delete m[i].backend;
			}
			m[i].backend = backend;
			m[i].listed = listed;
			return;
		}
	}
	MountEntry entry;
	entry.name = name;
	entry.backend = backend;
	entry.listed = listed;
	m.push_back(entry);
}

bool Unmount(const String& name) {
	std::string n(name.c_str());
	std::vector<MountEntry>& m = mounts();
	for (size_t i = 0; i < m.size(); i++) {
		if (n == m[i].name.c_str()) {
			if (m[i].backend != nullptr) {
				m[i].backend->Close();
				delete m[i].backend;
			}
			m.erase(m.begin() + i);
			return true;
		}
	}
	return false;
}

Backend* MountedBackend(const String& name) {
	std::string n(name.c_str());
	std::vector<MountEntry>& m = mounts();
	for (size_t i = 0; i < m.size(); i++) {
		if (n == m[i].name.c_str()) return m[i].backend;
	}
	return nullptr;
}

void ListedMountNames(std::vector<String>& outNames) {
	std::vector<MountEntry>& m = mounts();
	for (size_t i = 0; i < m.size(); i++) {
		if (m[i].listed) outNames.push_back(m[i].name);
	}
}

void CloseAllMounts() {
	std::vector<MountEntry>& m = mounts();
	for (size_t i = 0; i < m.size(); i++) {
		if (m[i].backend != nullptr) {
			m[i].backend->Close();
			delete m[i].backend;
		}
	}
	m.clear();
}

//--------------------------------------------------------------------------------
// The latch
//--------------------------------------------------------------------------------

void EnterSandbox() { sandbox::Latch(); }
bool IsSandboxed() { return Restricted(); }
bool IsLatched() { return sandbox::IsLatched(); }

//--------------------------------------------------------------------------------
// Path string helpers
//--------------------------------------------------------------------------------

String PathCombine(const String& basePath, const String& partialPath) {
	std::string base(basePath.c_str());
	std::string partial(partialPath.c_str());
	if (base == "/" && !partial.empty() && partial[0] == '/') return partialPath;
	if (base.empty() || base[base.size() - 1] != '/') base += '/';
	return String((base + partial).c_str());
}

String GetFileName(const String& path) {
	std::string p(path.c_str());
	size_t pos = p.find_last_of('/');
	if (pos == std::string::npos) return path;
	return String(p.substr(pos + 1).c_str());
}

String StripFileName(const String& path) {
	std::string p(path.c_str());
	size_t pos = p.find_last_of('/');
	if (pos == std::string::npos) return path;
	if (pos == 0) return String("/");
	return String(p.substr(0, pos).c_str());
}

//--------------------------------------------------------------------------------
// Resolution
//--------------------------------------------------------------------------------

// Fold "." and ".." lexically in an absolute, '/'-separated virtual path.
// `original` is only for the log.  This is what guarantees a ".." never
// reaches the file system.
static bool FoldAbsolute(const std::string& p, const String& original, std::string& out) {
	std::vector<std::string> stack;
	size_t i = 0;
	while (i < p.size()) {
		size_t next = p.find('/', i);
		if (next == std::string::npos) next = p.size();
		std::string part = p.substr(i, next - i);
		i = next + 1;
		if (part.empty() || part == ".") continue;
		if (part == "..") {
			if (stack.empty()) {
				// Above the root: an invalid path, indistinguishable from any
				// other invalid path -- which is the point.
				LogRejection(original, "path goes above the root");
				return false;
			}
			stack.pop_back();
			continue;
		}
		stack.push_back(part);
	}

	out.clear();
	for (size_t k = 0; k < stack.size(); k++) {
		out += '/';
		out += stack[k];
	}
	if (out.empty()) out = "/";
	return true;
}

bool ResolvePath(const String& path, String& outVirtualPath) {
	if (!Restricted()) {
		// Host paths pass through untouched: normalizing here would mangle
		// native separators and Windows drive letters, changing behavior for
		// every host that does not sandbox.
		outVirtualPath = path;
		return true;
	}

	std::string p(path.c_str());

	// The separator is '/', always, on every platform.  A backslash is not a
	// separator we translate; it is a path we refuse.
	if (p.find('\\') != std::string::npos) {
		LogRejection(path, "backslash is not a path separator");
		return false;
	}

	if (p.empty() || p[0] != '/') {
		std::string base = virtualCwd();
		if (base.empty() || base[base.size() - 1] != '/') base += '/';
		p = base + p;
	}

	std::string result;
	if (!FoldAbsolute(p, path, result)) return false;
	outVirtualPath = String(result.c_str());
	return true;
}

Backend* GetMount(const String& virtualPath, String& outRelPath) {
	std::string p(virtualPath.c_str());

	// Mounts resolve whether or not we are sandboxed.  They have to: the host
	// establishes them during boot, and the boot script loads its own resources
	// through them before it latches.
	//
	// Except the listed ones, for trusted code.  It browses the host, where a
	// real /usr (or /sys, on Linux) would otherwise be shadowed by the disk of
	// that name.  Hidden mounts (/hw) are the host's own resources, which
	// trusted code loads, and name no real directory on any platform.
	bool trusted = sandbox::IsTrustedRunning();
	if (!p.empty() && p[0] == '/') {
		size_t slash = p.find('/', 1);
		std::string name = (slash == std::string::npos) ? p.substr(1) : p.substr(1, slash - 1);
		std::string rel = (slash == std::string::npos) ? std::string() : p.substr(slash + 1);
		if (!name.empty()) {   // the virtual root is not itself a mount
			std::vector<MountEntry>& m = mounts();
			for (size_t k = 0; k < m.size(); k++) {
				if (name == m[k].name.c_str()) {
					if (trusted && m[k].listed) break;
					outRelPath = String(rel.c_str());
					return m[k].backend;
				}
			}
		}
	}

	if (!Restricted()) {
		// Before the latch the host is unrestricted, so a path naming no mount
		// is simply a host path.  Removing this fallback is the *only* thing
		// the latch does -- which is what makes the latch easy to reason about.
		outRelPath = virtualPath;
		return PassthroughBackend();
	}
	return nullptr;
}

bool Resolve(const String& path, Resolved& out) {
	String virtualPath;
	if (!ResolvePath(path, virtualPath)) return false;
	String relPath;
	Backend* backend = GetMount(virtualPath, relPath);
	if (backend == nullptr) {
		LogRejection(virtualPath, "no such mount");
		return false;
	}
	out.backend = backend;
	out.virtualPath = virtualPath;
	out.relPath = relPath;
	return true;
}

//--------------------------------------------------------------------------------
// Virtual working directory
//--------------------------------------------------------------------------------

String Cwd() {
	if (!Restricted()) {
		char buf[PATH_MAX];
		if (getcwd(buf, sizeof(buf)) == NULL) return String("");
		return String(buf);
	}
	return String(virtualCwd().c_str());
}

bool SetCwd(const String& path) {
	if (!Restricted()) {
		if (path.empty()) return false;
		return chdir(path.c_str()) == 0;
	}
	String virtualPath;
	if (!ResolvePath(path, virtualPath)) return false;
	// Only an existing directory may become the cwd -- otherwise a later
	// relative path would resolve against somewhere that is not there.
	FileInfo info;
	if (!GetInfo(virtualPath, info) || !info.isDirectory) return false;
	virtualCwd() = std::string(virtualPath.c_str());
	return true;
}

//--------------------------------------------------------------------------------
// Operations over the mount table
//--------------------------------------------------------------------------------

static bool IsVirtualRoot(const String& virtualPath) {
	return Restricted() && strcmp(virtualPath.c_str(), "/") == 0;
}

bool GetInfo(const String& path, FileInfo& outInfo) {
	String virtualPath;
	if (!ResolvePath(path, virtualPath)) return false;
	if (IsVirtualRoot(virtualPath)) {
		// The root is not backed by any mount; it is the table itself.
		outInfo.isDirectory = true;
		outInfo.size = 0;
		return true;
	}
	String relPath;
	Backend* backend = GetMount(virtualPath, relPath);
	if (backend == nullptr) return false;
	return backend->GetFileInfo(relPath, outInfo);
}

bool Exists(const String& path, bool& outIsDirectory) {
	FileInfo info;
	outIsDirectory = false;
	if (!GetInfo(path, info)) return false;
	outIsDirectory = info.isDirectory;
	return true;
}

bool Exists(const String& path) {
	bool ignored;
	return Exists(path, ignored);
}

bool ListDir(const String& path, std::vector<String>& outNames) {
	String virtualPath;
	if (!ResolvePath(path, virtualPath)) return false;
	if (IsVirtualRoot(virtualPath)) {
		// Hidden mounts (/hw) are absent here, so that code enumerating "/"
		// sees exactly the disks Mini Micro documents.
		ListedMountNames(outNames);
		return true;
	}
	String relPath;
	Backend* backend = GetMount(virtualPath, relPath);
	if (backend == nullptr) return false;
	return backend->GetFileNames(relPath, outNames);
}

BinaryData* ReadBinary(const String& path) {
	Resolved r;
	if (!Resolve(path, r)) return nullptr;
	return r.backend->ReadBinary(r.relPath);
}

bool ReadText(const String& path, String& outText) {
	Resolved r;
	if (!Resolve(path, r)) return false;
	return r.backend->ReadText(r.relPath, outText);
}

String WriteBinary(const String& path, const unsigned char* data, long length) {
	Resolved r;
	if (!Resolve(path, r)) return String("invalid path");
	String err;
	if (!r.backend->WriteBinary(r.relPath, data, length, err)) return err;
	return String();
}

String WriteText(const String& path, const String& text) {
	Resolved r;
	if (!Resolve(path, r)) return String("invalid path");
	String err;
	if (!r.backend->WriteText(r.relPath, text, err)) return err;
	return String();
}

String MakeDir(const String& path) {
	Resolved r;
	if (!Resolve(path, r)) return String("invalid path");
	String err;
	if (!r.backend->MakeDir(r.relPath, err)) return err;
	return String();
}

String Delete(const String& path) {
	Resolved r;
	if (!Resolve(path, r)) return String("invalid path");
	String err;
	if (!r.backend->Delete(r.relPath, err)) return err;
	return String();
}

String MoveOrCopy(const String& oldPath, const String& newPath, bool deleteSource, bool overwriteDest) {
	Resolved src, dst;
	if (!Resolve(oldPath, src)) return String("source not found");
	if (!Resolve(newPath, dst)) return String("target disk not found");
	if (strcmp(src.virtualPath.c_str(), dst.virtualPath.c_str()) == 0) return String();  // nothing to do
	if (!dst.backend->IsWritable()) return String("target disk is not writeable");

	// If the destination names a directory, move into it under the source name.
	FileInfo dstInfo;
	if (dst.backend->GetFileInfo(dst.relPath, dstInfo)) {
		if (dstInfo.isDirectory) {
			dst.relPath = PathCombine(dst.relPath, GetFileName(src.virtualPath));
			dst.virtualPath = PathCombine(dst.virtualPath, GetFileName(src.virtualPath));
			if (strcmp(src.virtualPath.c_str(), dst.virtualPath.c_str()) == 0) return String();
			if (dst.backend->GetFileInfo(dst.relPath, dstInfo) && !overwriteDest) {
				return String("target file already exists");
			}
		} else if (!overwriteDest) {
			return String("target file already exists");
		}
	}

	if (src.backend == dst.backend && deleteSource) {
		// Same mount: a rename is both cheaper and atomic.
		String err;
		if (!src.backend->Rename(src.relPath, dst.relPath, err)) return err;
		return String();
	}

	// Different mounts, or a copy was asked for: move the bytes.
	BinaryData* data = src.backend->ReadBinary(src.relPath);
	if (data == nullptr) return String("could not read source");
	String err;
	bool ok = dst.backend->WriteBinary(dst.relPath, data->bytes, data->length, err);
	delete data;
	if (!ok) return err;
	if (deleteSource) {
		String ignored;
		src.backend->Delete(src.relPath, ignored);   // it is OK if this fails
	}
	return String();
}

//--------------------------------------------------------------------------------
// Host write notification
//--------------------------------------------------------------------------------

static void (*hostWriteHook)() = nullptr;
static bool deferredHostWrite = false;

void SetHostWriteHook(void (*hook)()) { hostWriteHook = hook; }

void NoteHostWrite() {
	if (hostWriteHook != nullptr) hostWriteHook();
}

void FlushDeferredHostWrite() {
	if (!deferredHostWrite) return;
	deferredHostWrite = false;
	NoteHostWrite();
}

static bool HostPathImpl(const String& path, String& outHostPath, bool forWrite) {
	Resolved r;
	if (!Resolve(path, r)) return false;
	if (forWrite && !r.backend->IsWritable()) {
		LogRejection(r.virtualPath, "disk is read-only");
		return false;
	}
	if (!r.backend->RealPath(r.relPath, outHostPath)) return false;
	// The caller writes after we return; see FlushDeferredHostWrite.
	if (forWrite) deferredHostWrite = true;
	return true;
}

bool HostPath(const String& path, String& outHostPath) {
	return HostPathImpl(path, outHostPath, false);
}

bool HostPath(const MiniScript::Value& path, String& outHostPath) {
	return HostPath(path.ToString(), outHostPath);
}

bool HostPath(const char* path, String& outHostPath) {
	return HostPath(String(path), outHostPath);
}

bool HostPathForWrite(const String& path, String& outHostPath) {
	return HostPathImpl(path, outHostPath, true);
}

bool HostPathForWrite(const MiniScript::Value& path, String& outHostPath) {
	return HostPathForWrite(path.ToString(), outHostPath);
}

bool HostPathForWrite(const char* path, String& outHostPath) {
	return HostPathForWrite(String(path), outHostPath);
}

//--------------------------------------------------------------------------------
// Loader paths: raylib's loaders over mounts that have no real file
//--------------------------------------------------------------------------------

// The marker is a leading "/" and a control character, so that raylib takes the
// whole thing for an absolute path -- GetDirectoryPath and TakeScreenshot would
// otherwise prefix it with "./" or the working directory -- while no real path
// can begin with it.  What follows is the canonical virtual path, so a relative
// reference a loader builds from it (a glTF buffer, a BMFont page image) is a
// marked path too, and goes through the resolver like any other.
static const char kMarker[] = "/\x01vfs";
static const size_t kMarkerLen = sizeof(kMarker) - 1;

bool IsMarkedPath(const char* hostPath) {
	return hostPath != nullptr && strncmp(hostPath, kMarker, kMarkerLen) == 0
		&& hostPath[kMarkerLen] == '/';
}

bool MarkedPathTarget(const char* hostPath, String& outVirtualPath) {
	if (!IsMarkedPath(hostPath)) return false;
	std::string p(hostPath + kMarkerLen);
	if (p.find('\\') != std::string::npos) {
		LogRejection(String(p.c_str()), "backslash is not a path separator");
		return false;
	}
	// Fold here, whether or not we are sandboxed: a loader joins references
	// onto the marked path without folding them, and before the latch the
	// resolver would otherwise hand the ".." straight to the backend.
	std::string folded;
	if (!FoldAbsolute(p, String(p.c_str()), folded)) return false;
	outVirtualPath = String(folded.c_str());
	return true;
}

bool LoaderPath(const String& path, String& outPath) {
	Resolved r;
	if (!Resolve(path, r)) return false;
	if (r.backend->RealPath(r.relPath, outPath)) return true;
	std::string vp(r.virtualPath.c_str());
	if (vp.empty() || vp[0] != '/') return false;   // only a mount can lack a real path
	outPath = String((std::string(kMarker) + vp).c_str());
	return true;
}

bool LoaderPath(const MiniScript::Value& path, String& outPath) {
	return LoaderPath(path.ToString(), outPath);
}

bool LoaderPath(const char* path, String& outPath) {
	return LoaderPath(String(path), outPath);
}

bool VirtualOnly(const String& path, Resolved& out, bool forWrite) {
	if (!Resolve(path, out)) return false;
	String ignored;
	if (out.backend->RealPath(out.relPath, ignored)) return false;
	if (forWrite && !out.backend->IsWritable()) {
		LogRejection(out.virtualPath, "disk is read-only");
		return false;
	}
	return true;
}

bool IsContainedHostPath(const char* hostPath) {
	if (hostPath == nullptr || hostPath[0] == '\0') return false;
	std::string canon;
	if (!RealPathOfExisting(std::string(hostPath), canon)) return false;
	std::vector<MountEntry>& m = mounts();
	for (size_t k = 0; k < m.size(); k++) {
		RealDirBackend* rd = dynamic_cast<RealDirBackend*>(m[k].backend);
		if (rd == nullptr || rd->SourcePath().empty()) continue;   // passthrough is never "contained"
		if (IsUnderRoot(canon, std::string(rd->BasePath().c_str()))) return true;
	}
	return false;
}

//--------------------------------------------------------------------------------
// StagedFile
//--------------------------------------------------------------------------------

static bool MakeStagingDir(std::string& outDir) {
	const char* t = getenv("TMPDIR");
	if (t == nullptr || *t == '\0') t = getenv("TEMP");
	if (t == nullptr || *t == '\0') t = getenv("TMP");
	std::string base = (t != nullptr && *t != '\0') ? std::string(t) : std::string("/tmp");
	while (base.size() > 1 && (base[base.size() - 1] == '/' || base[base.size() - 1] == PATHSEP)) {
		base.erase(base.size() - 1);
	}
	static unsigned long counter = 0;
#if WINDOWS
	unsigned long pid = (unsigned long)GetCurrentProcessId();
#else
	unsigned long pid = (unsigned long)getpid();
#endif
	for (int attempt = 0; attempt < 100; attempt++) {
		char name[64];
		snprintf(name, sizeof(name), "rlms-stage-%lu-%lu-%lu", pid, (unsigned long)time(nullptr), counter++);
		std::string dir = base + PATHSEP + name;
#if WINDOWS
		if (_mkdir(dir.c_str()) == 0) { outDir = dir; return true; }
#else
		if (mkdir(dir.c_str(), 0700) == 0) { outDir = dir; return true; }
#endif
	}
	return false;
}

StagedFile::~StagedFile() {
	if (!stagedFile.empty()) remove(stagedFile.c_str());
#if WINDOWS
	if (!stagedDir.empty()) _rmdir(stagedDir.c_str());
#else
	if (!stagedDir.empty()) rmdir(stagedDir.c_str());
#endif
}

bool StagedFile::Stage(const String& virtualPath) {
	if (!MakeStagingDir(stagedDir)) {
		LogRejection(virtualPath, "could not create a staging directory");
		return false;
	}
	// Keep the destination's file name: raylib picks a format by extension,
	// and the *AsCode exporters name their C identifiers after the file.
	std::string name(GetFileName(virtualPath).c_str());
	if (name.empty()) name = "file";
	stagedFile = stagedDir + PATHSEP + name;
	path = String(stagedFile.c_str());
	return true;
}

bool StagedFile::OpenForRead(const MiniScript::Value& pathArg) {
	Resolved r;
	if (!Resolve(pathArg.ToString(), r)) return false;
	if (r.backend->RealPath(r.relPath, path)) return true;

	BinaryData* data = r.backend->ReadBinary(r.relPath);
	if (data == nullptr) return false;
	bool ok = Stage(r.virtualPath);
	if (ok) {
		FILE* f = fopen(stagedFile.c_str(), "wb");
		ok = (f != nullptr);
		if (ok) {
			if (data->length > 0) ok = fwrite(data->bytes, 1, (size_t)data->length, f) == (size_t)data->length;
			if (fclose(f) != 0) ok = false;
		}
	}
	delete data;
	return ok;
}

bool StagedFile::OpenForWrite(const MiniScript::Value& pathArg) {
	Resolved r;
	if (!Resolve(pathArg.ToString(), r)) return false;
	if (!r.backend->IsWritable()) {
		LogRejection(r.virtualPath, "disk is read-only");
		return false;
	}
	if (r.backend->RealPath(r.relPath, path)) return true;

	if (!Stage(r.virtualPath)) return false;
	commitTo = r.virtualPath;
	return true;
}

bool StagedFile::Commit(bool writerSucceeded) {
	if (commitTo.empty()) return writerSucceeded;   // wrote the real file directly
	String dest = commitTo;
	commitTo = String();
	if (!writerSucceeded) return false;

	FILE* f = fopen(stagedFile.c_str(), "rb");
	if (f == nullptr) return false;
	std::vector<unsigned char> bytes;
	unsigned char buf[16384];
	size_t got;
	while ((got = fread(buf, 1, sizeof(buf), f)) > 0) bytes.insert(bytes.end(), buf, buf + got);
	fclose(f);

	String err = WriteBinary(dest, bytes.empty() ? nullptr : bytes.data(), (long)bytes.size());
	if (!err.empty()) {
		LogRejection(dest, err.c_str());
		return false;
	}
	return true;
}

//--------------------------------------------------------------------------------
// OpenFile
//--------------------------------------------------------------------------------

OpenFile::OpenFile(const Resolved& res, const String& mode) {
	backend = res.backend;
	relPath = res.relPath;
	if (backend == nullptr) { error = "file not found"; return; }

	std::string m(mode.c_str());
	for (size_t i = 0; i < m.size(); i++) {
		if (m[i] >= 'A' && m[i] <= 'Z') m[i] = (char)(m[i] - 'A' + 'a');
	}
	if (m.find('b') != std::string::npos) { error = "binary mode not supported"; return; }

	// Load whatever is already there, for the modes that keep it.
	bool loaded = false;
	if (m == "r" || m == "r+" || m == "rw+" || m == "a" || m == "a+") {
		BinaryData* data = backend->ReadBinary(relPath);
		if (data != nullptr) {
			buf.assign(data->bytes, data->bytes + data->length);
			delete data;
			loaded = true;
		}
	}

	if (m == "r") {
		if (!loaded) { error = "file not found"; return; }
		readable = true;
	} else if (m == "r+") {
		if (!loaded) { error = "file not found"; return; }
		readable = writable = true;
	} else if (m == "w") {
		writable = needSave = true;
	} else if (m == "w+") {
		readable = writable = needSave = true;
	} else if (m == "rw+") {
		// Like "a+", but positioned at the start rather than the end.
		readable = writable = true;
	} else if (m == "a") {
		writable = true;
		pos = buf.size();
	} else if (m == "a+") {
		readable = writable = true;
		pos = buf.size();
	} else {
		error = String("invalid file mode (") + mode + ")";
		return;
	}

	if (writable && !loaded) {
		if (!backend->IsWritable()) { error = "disk is not writeable"; return; }
		FileInfo info;
		if (backend->GetFileInfo(relPath, info)) {
			if (info.isDirectory) { error = "is a directory"; return; }
			if (!needSave) { error = "could not read file"; return; }
		} else {
			if (!backend->WriteBinary(relPath, (const unsigned char*)"", 0, error)) return;
			needSave = false;
		}
	}
	appending = (m == "a" || m == "a+");
	open = true;
}

void OpenFile::SetPosition(long p) {
	if (!open) return;
	if (p < 0) p = 0;
	pos = (size_t)p;
}

void OpenFile::Write(const String& text) {
	if (text.empty()) return;
	if (!open) { error = "file is not open"; return; }
	if (!writable) { error = "stream is not writeable"; return; }
	if (!backend->IsWritable()) { error = "disk is not writeable"; return; }

	const unsigned char* bytes = (const unsigned char*)text.c_str();
	size_t length = (size_t)text.sizeB();
	if (appending) pos = buf.size();
	if (pos + length > 0x7FFFFFFF) { error = "file too large"; return; }
	if (pos + length > buf.size()) buf.resize(pos + length);
	memcpy(&buf[pos], bytes, length);
	pos += length;
	needSave = true;
}

static String SanitizedText(const unsigned char* bytes, size_t length) {
	std::string text((const char*)bytes, length);
	MiniScript::UTF8Sanitize(text);
	return String(text.data(), text.size());
}

bool OpenFile::ReadToEnd(String& out) {
	if (!open) { error = "file is not open"; return false; }
	if (!readable) { error = "stream is not readable"; return false; }
	if (pos >= buf.size()) {
		out = String("");
		return true;
	}
	out = SanitizedText(&buf[pos], buf.size() - pos);
	pos = buf.size();
	return true;
}

bool OpenFile::ReadLine(String& out) {
	if (!open) { error = "file is not open"; return false; }
	if (!readable) { error = "stream is not readable"; return false; }
	if (pos >= buf.size()) return false;

	// Accept 10, 13, or 13,10 as the terminator.
	size_t eol = pos;
	while (eol < buf.size() && buf[eol] != 10 && buf[eol] != 13) eol++;
	out = SanitizedText(&buf[pos], eol - pos);
	if (eol < buf.size() && buf[eol] == 13 && eol + 1 < buf.size() && buf[eol + 1] == 10) eol++;
	pos = (eol < buf.size()) ? eol + 1 : buf.size();
	return true;
}

bool OpenFile::ReadChars(int codePointCount, String& out) {
	if (!open) { error = "file is not open"; return false; }
	if (!readable) { error = "stream is not readable"; return false; }
	if (pos >= buf.size()) {
		out = String("");
		return true;
	}

	// Count code points, not bytes: in UTF-8 a character starts with the high
	// bit clear or the top two bits set, and continuation bytes are 0b10xxxxxx.
	size_t end = pos;
	int count = 0;
	while (end < buf.size() && count < codePointCount) {
		int remaining = MiniScript::UTF8SequenceLength(buf[end]) - 1;
		end++;
		count++;
		while (remaining-- > 0 && end < buf.size() && MiniScript::IsUTF8IntraChar(buf[end])) end++;
	}
	out = SanitizedText(&buf[pos], end - pos);
	pos = end;
	return true;
}

// A file handle's writes live in `buf` until Close writes them back, so a script
// that drops its last reference without calling close would silently lose them.
// The GC handle finalizer deletes us, which makes this destructor the backstop:
// dropping a handle now saves, rather than discarding, the work.
//
// This is a correctness net, not the expected path -- close is still how a
// script should finish with a file, because that is where it can see an error.
// Here there is no caller left to report to: Close records failure in `error`,
// which nobody will read, and a destructor must not throw regardless.  The
// alternative was silent data loss, which is the worse of the two.
//
// Close is idempotent (it returns immediately when !open), so an explicit close
// followed by destruction does no second write.
OpenFile::~OpenFile() {
	Close();
}

void OpenFile::Close() {
	if (!open) return;
	if (writable && needSave) {
		String err;
		const unsigned char* bytes = buf.empty() ? (const unsigned char*)"" : &buf[0];
		if (!backend->WriteBinary(relPath, bytes, (long)buf.size(), err)) error = err;
	}
	open = false;
	buf.clear();
	pos = 0;
}

} // namespace fs
