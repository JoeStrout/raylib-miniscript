#include "RaylibTypes.h"
#include "HostMap.h"
#include "rlgl.h"
#include <unordered_map>
#include <vector>

// Resource allocation counters
int rcImage = 0;
int rcTexture = 0;
int rcFont = 0;
int rcWave = 0;
int rcMusic = 0;
int rcSound = 0;
int rcAudioStream = 0;
int rcRenderTexture = 0;
int rcShader = 0;
int rcMesh = 0;
int rcMaterial = 0;
int rcModel = 0;
int rcModelAnimation = 0;

//--------------------------------------------------------------------------------
// Resource handles (see RaylibTypes.h)
//--------------------------------------------------------------------------------

static const Value& HandleKey() { static Value k("_handle"); return k; }

static void ReleaseOwnerLife(OwnerLife* life) {
	if (life != nullptr && --life->refs == 0) delete life;
}

// Every box from WrapResourceBox until it is deleted, so that teardown can
// find the resources nobody unloaded.
static ResourceHeader* allBoxes = nullptr;

static void LinkBox(ResourceHeader* box) {
	box->prev = nullptr;
	box->next = allBoxes;
	if (allBoxes != nullptr) allBoxes->prev = box;
	allBoxes = box;
}

static void UnlinkBox(ResourceHeader* box) {
	if (box->prev != nullptr) box->prev->next = box->next;
	else if (allBoxes == box) allBoxes = box->next;
	if (box->next != nullptr) box->next->prev = box->prev;
	box->prev = box->next = nullptr;
}

static void DeleteResourceBox(ResourceHeader* box) {
	UnlinkBox(box);
	ReleaseOwnerLife(box->life);
	ReleaseOwnerLife(box->ownerLife);
	switch (box->kind) {
		#define CASE(T, K) case ResourceKind::K: delete static_cast<ResourceBox<T>*>(box); break;
		CASE(Image, Image)
		CASE(Texture, Texture)
		CASE(Font, Font)
		CASE(Wave, Wave)
		CASE(Music, Music)
		CASE(Sound, Sound)
		CASE(AudioStream, AudioStream)
		CASE(RenderTexture, RenderTexture)
		CASE(Shader, Shader)
		CASE(Mesh, Mesh)
		CASE(Material, Material)
		CASE(Model, Model)
		CASE(ModelAnimation, ModelAnimation)
		CASE(ModelAnimationArray, ModelAnimationArray)
		CASE(AutomationEventList, AutomationEventList)
		CASE(rlRenderBatch, RenderBatch)
		#undef CASE
	}
}

// Boxes collected while still loaded and flagged autoUnload, waiting for
// ProcessPendingUnloads.  The collector cannot unload them itself: it may run
// mid-frame (a script's `yield`), while the draw batch still refers to them.
static std::vector<ResourceHeader*> pendingUnloads;

// The one finalizer for every resource box.  Besides freeing the box, it is how
// ResourceBoxOf recognizes a handle as ours: other handle types (files, RawData,
// matrices) have other finalizers, and their pointers must never be read as a
// ResourceHeader.  (The deferral also keeps this code distinct from any other
// finalizer, so a linker's identical-code folding cannot merge it with one.)
//
// A box collected while still loaded, and not flagged, cannot be unloaded now:
// raylib may still be using what it holds (a texture given to SetShapesTexture,
// with the script's map then dropped).  But nothing else will ever unload it
// either, so it is kept, orphaned, for UnloadAllResources at the end of the run.
static void FinalizeResource(void* p) {
	ResourceHeader* box = (ResourceHeader*)p;
	if (box->live && box->autoUnload) pendingUnloads.push_back(box);
	else if (box->live && !box->borrowed) box->orphaned = true;
	else DeleteResourceBox(box);
}

// Bumped whenever a window or audio device is (re)opened.  A resource remembers
// the generation it was loaded under, so that one outliving its context is
// never unloaded into a newer one, where its GL id may name something else.
static int graphicsGeneration = 0;
static int audioGeneration = 0;
static bool drawingActive = false;

void BumpGraphicsGeneration() { graphicsGeneration++; }
void BumpAudioGeneration() { audioGeneration++; }
void SetDrawingActive(bool active) { drawingActive = active; }

static bool IsAudioKind(ResourceKind kind) {
	return kind == ResourceKind::Sound || kind == ResourceKind::Music
		|| kind == ResourceKind::AudioStream;
}

static bool IsCpuOnlyKind(ResourceKind kind) {
	return kind == ResourceKind::Image || kind == ResourceKind::Wave;
}

Value WrapResourceBox(ResourceHeader* box) {
	box->generation = IsAudioKind(box->kind) ? audioGeneration : graphicsGeneration;
	LinkBox(box);
	return Value::NewHandle(box, FinalizeResource);
}

const char* ResourceKindName(ResourceKind kind) {
	switch (kind) {
		case ResourceKind::Image: return "Image";
		case ResourceKind::Texture: return "Texture";
		case ResourceKind::Font: return "Font";
		case ResourceKind::Wave: return "Wave";
		case ResourceKind::Music: return "Music";
		case ResourceKind::Sound: return "Sound";
		case ResourceKind::AudioStream: return "AudioStream";
		case ResourceKind::RenderTexture: return "RenderTexture";
		case ResourceKind::Shader: return "Shader";
		case ResourceKind::Mesh: return "Mesh";
		case ResourceKind::Material: return "Material";
		case ResourceKind::Model: return "Model";
		case ResourceKind::ModelAnimation: return "ModelAnimation";
		case ResourceKind::ModelAnimationArray: return "ModelAnimation";
		case ResourceKind::AutomationEventList: return "AutomationEventList";
		case ResourceKind::RenderBatch: return "rlRenderBatch";
	}
	return "resource";
}

bool ResourceKindSupportsAutoUnload(ResourceKind kind) {
	switch (kind) {
		case ResourceKind::Image:
		case ResourceKind::Texture:
		case ResourceKind::Font:
		case ResourceKind::Wave:
		case ResourceKind::Music:
		case ResourceKind::Sound:
		case ResourceKind::AudioStream:
		case ResourceKind::RenderTexture:
		case ResourceKind::Shader:
			return true;
		default:
			return false;
	}
}

//--------------------------------------------------------------------------------
// Memory behind music loaded from bytes
//--------------------------------------------------------------------------------

// Music loaded with LoadMusicStreamFromMemory decodes from the caller's buffer
// for as long as it plays, so the buffer must outlive it.  Keyed by ctxData,
// which is unique to each loaded Music.
static std::unordered_map<void*, unsigned char*>& musicMemory() {
	static std::unordered_map<void*, unsigned char*> m;
	return m;
}

void KeepMusicMemory(const Music& music, unsigned char* bytes) {
	musicMemory()[music.ctxData] = bytes;
}

void ReleaseMusicMemory(const Music& music) {
	auto it = musicMemory().find(music.ctxData);
	if (it == musicMemory().end()) return;
	MemFree(it->second);
	musicMemory().erase(it);
}

// Whether a box's resource belongs to the graphics context or audio device that
// is open now.  One from a context since closed is gone already; unloading it
// into a newer one could free something else that reuses its id.
static bool ContextCurrent(ResourceHeader* box) {
	if (IsCpuOnlyKind(box->kind)) return true;
	if (IsAudioKind(box->kind)) return IsAudioDeviceReady() && box->generation == audioGeneration;
	return IsWindowReady() && box->generation == graphicsGeneration;
}

// Unload a box's resource, as the matching Unload binding does, and count it
// gone.  The caller has checked it is live, owned, and from the current context.
static void UnloadBoxResource(ResourceHeader* box) {
	#define RES(T) (static_cast<ResourceBox<T>*>(box)->res)
	switch (box->kind) {
		case ResourceKind::Image: UnloadImage(RES(Image)); rcImage--; break;
		case ResourceKind::Texture: UnloadTexture(RES(Texture)); rcTexture--; break;
		case ResourceKind::Font: UnloadFont(RES(Font)); rcFont--; break;
		case ResourceKind::Wave: UnloadWave(RES(Wave)); rcWave--; break;
		case ResourceKind::Music: UnloadMusicStream(RES(Music)); ReleaseMusicMemory(RES(Music)); rcMusic--; break;
		case ResourceKind::Sound:
			if (box->soundAlias) UnloadSoundAlias(RES(Sound));
			else UnloadSound(RES(Sound));
			rcSound--;
			break;
		case ResourceKind::AudioStream: UnloadAudioStream(RES(AudioStream)); rcAudioStream--; break;
		case ResourceKind::RenderTexture: UnloadRenderTexture(RES(RenderTexture)); rcRenderTexture--; break;
		case ResourceKind::Shader: UnloadShader(RES(Shader)); rcShader--; break;
		case ResourceKind::Mesh: UnloadMesh(RES(Mesh)); rcMesh--; break;
		case ResourceKind::Material: UnloadMaterial(RES(Material)); rcMaterial--; break;
		case ResourceKind::Model: UnloadModel(RES(Model)); rcModel--; break;
		case ResourceKind::ModelAnimationArray: {
			ModelAnimationArray& array = RES(ModelAnimationArray);
			UnloadModelAnimations(array.animations, array.count);
			rcModelAnimation -= array.count;
			break;
		}
#ifndef PLATFORM_WEB
		case ResourceKind::AutomationEventList: UnloadAutomationEventList(RES(AutomationEventList)); break;
#endif
		case ResourceKind::RenderBatch: rlUnloadRenderBatch(RES(rlRenderBatch)); break;
		default: break;		// ModelAnimation: a view into its array, never made on its own
	}
	#undef RES
}

// Unload one queued resource, if the context it came from is still the current
// one, and free its box.
static void UnloadPending(ResourceHeader* box) {
	if (ContextCurrent(box)) UnloadBoxResource(box);
	EndOwnerLife(box);
	DeleteResourceBox(box);
}

void ProcessPendingUnloads() {
	if (drawingActive || pendingUnloads.empty()) return;
	// Swap the queue out first: nothing here allocates GC objects, but a queue
	// that cannot change underneath the loop needs no argument to be safe.
	std::vector<ResourceHeader*> batch;
	batch.swap(pendingUnloads);

	// These unloads happen at a moment the script didn't choose, so they must
	// leave GL state as they found it.  The script may be between draws with a
	// texture mode still open: finish its queued draws (which may use a texture
	// we're about to unload) into the framebuffer they were meant for, and
	// rebind that framebuffer afterward, since unloading a RenderTexture binds
	// framebuffer 0.  (The bound one is never among those unloaded: the script
	// still refers to it, or it couldn't still be drawing to it.)
	bool haveGL = IsWindowReady();
	unsigned int fbo = 0;
	if (haveGL) {
		rlDrawRenderBatchActive();
		fbo = rlGetActiveFramebuffer();
	}
	for (ResourceHeader* box : batch) UnloadPending(box);
	if (haveGL && fbo != 0) rlEnableFramebuffer(fbo);
}

void UnloadAllResources() {
	// The queued ones first: they are already ours to unload.
	std::vector<ResourceHeader*> queued;
	queued.swap(pendingUnloads);
	for (ResourceHeader* box : queued) UnloadPending(box);

	if (IsWindowReady()) rlDrawRenderBatchActive();
	ResourceHeader* next;
	for (ResourceHeader* box = allBoxes; box != nullptr; box = next) {
		next = box->next;
		bool owned = box->live && !box->borrowed
			&& (box->ownerLife == nullptr || box->ownerLife->live);
		if (owned) {
			if (ContextCurrent(box)) UnloadBoxResource(box);
			box->live = false;
			EndOwnerLife(box);
		}
		// An orphan's handle is gone already, so nothing else will free it.
		if (box->orphaned) DeleteResourceBox(box);
	}
}

Value ResourceHandleOf(Value map) {
	if (map.Type() != ValueType::Map) return Value::Null;
	return map.GetDict().Lookup(HandleKey(), Value::Null);
}

ResourceHeader* AnyResourceBoxOf(Value map) {
	Value handle = ResourceHandleOf(map);
	if (!handle.IsHandle()) return nullptr;
	if (GCManager::GetHandle(handle).Callback != FinalizeResource) return nullptr;
	ResourceHeader* box = (ResourceHeader*)handle.HandlePtr();
	// A view whose owner has been unloaded lapses: its copy of the struct
	// points at freed data.
	if (box->live && box->ownerLife != nullptr && !box->ownerLife->live) box->live = false;
	return box;
}

ResourceHeader* ResourceBoxOf(Value map, ResourceKind kind) {
	ResourceHeader* box = AnyResourceBoxOf(map);
	if (box == nullptr || box->kind != kind) return nullptr;
	return box;
}

void MarkBorrowed(Value map, Value owner) {
	ResourceHeader* box = AnyResourceBoxOf(map);
	if (box == nullptr) return;
	box->borrowed = true;
	box->autoUnload = false;
	if (owner.IsNull()) return;
	map.GetDict().SetValue(CACHED_KEY("_owner"), owner);

	ResourceHeader* ownerBox = AnyResourceBoxOf(owner);
	if (ownerBox == nullptr || ownerBox == box) return;
	if (ownerBox->life == nullptr) {
		ownerBox->life = new OwnerLife();
		ownerBox->life->live = ownerBox->live;
		ownerBox->life->refs = 1;
	}
	ReleaseOwnerLife(box->ownerLife);
	box->ownerLife = ownerBox->life;
	box->ownerLife->refs++;
}

void TransferOwnership(Value map) {
	ResourceHeader* box = AnyResourceBoxOf(map);
	if (box == nullptr) return;
	box->borrowed = true;
	box->autoUnload = false;
}

void PinnedResource::Set(Value map) {
	Clear();
	Value h = ResourceHandleOf(map);
	if (!h.IsHandle()) return;
	handle = h;
	GCManager::AddRoot(handle);
}

void PinnedResource::Clear() {
	if (handle.IsNull()) return;
	GCManager::RemoveRoot(handle);
	handle = Value::Null;
}

static Value BuildImageClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("width"), Value::zero);
	map.SetValue(String("height"), Value::zero);
	map.SetValue(String("mipmaps"), Value::zero);
	map.SetValue(String("format"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value ImageClass() {
	static HostMap hostMap("raylib.Image", BuildImageClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildTextureClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("id"), Value::zero);
	map.SetValue(String("width"), Value::zero);
	map.SetValue(String("height"), Value::zero);
	map.SetValue(String("mipmaps"), Value::zero);
	map.SetValue(String("format"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value TextureClass() {
	static HostMap hostMap("raylib.Texture", BuildTextureClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildFontClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("texture"), Value::Null);
	map.SetValue(String("baseSize"), Value::zero);
	map.SetValue(String("glyphCount"), Value::zero);
	map.SetValue(String("glyphPadding"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value FontClass() {
	static HostMap hostMap("raylib.Font", BuildFontClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildWaveClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("frameCount"), Value::zero);
	map.SetValue(String("sampleRate"), Value::zero);
	map.SetValue(String("sampleSize"), Value::zero);
	map.SetValue(String("channels"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value WaveClass() {
	static HostMap hostMap("raylib.Wave", BuildWaveClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildMusicClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("frameCount"), Value::zero);
	map.SetValue(String("looping"), Value::zero);
	map.SetValue(String("sampleRate"), Value::zero);
	map.SetValue(String("sampleSize"), Value::zero);
	map.SetValue(String("channels"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value MusicClass() {
	static HostMap hostMap("raylib.Music", BuildMusicClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildSoundClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("frameCount"), Value::zero);
	map.SetValue(String("sampleRate"), Value::zero);
	map.SetValue(String("sampleSize"), Value::zero);
	map.SetValue(String("channels"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value SoundClass() {
	static HostMap hostMap("raylib.Sound", BuildSoundClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildAudioStreamClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("sampleRate"), Value::zero);
	map.SetValue(String("sampleSize"), Value::zero);
	map.SetValue(String("channels"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value AudioStreamClass() {
	static HostMap hostMap("raylib.AudioStream", BuildAudioStreamClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildRenderTextureClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("id"), Value::zero);
	map.SetValue(String("texture"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value RenderTextureClass() {
	static HostMap hostMap("raylib.RenderTexture", BuildRenderTextureClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildShaderClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("id"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value ShaderClass() {
	static HostMap hostMap("raylib.Shader", BuildShaderClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildMeshClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("vertexCount"), Value::zero);
	map.SetValue(String("triangleCount"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value MeshClass() {
	static HostMap hostMap("raylib.Mesh", BuildMeshClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildMaterialClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("shaderId"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value MaterialClass() {
	static HostMap hostMap("raylib.Material", BuildMaterialClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildModelClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("meshCount"), Value::zero);
	map.SetValue(String("materialCount"), Value::zero);
	map.SetValue(String("bones"), Value::Null);		// set on models with a skeleton
	map.SetValue(String("bindPose"), Value::Null);
	return GCManager::NewMapFromDict(map);
}

Value ModelClass() {
	static HostMap hostMap("raylib.Model", BuildModelClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

static Value BuildModelAnimationClass() {
	ValueDict map;
	map.SetValue(String("_handle"), Value::Null);
	map.SetValue(String("name"), Value::Null);
	map.SetValue(String("boneCount"), Value::zero);
	map.SetValue(String("keyframeCount"), Value::zero);
	map.SetValue(String("_arrayIndex"), Value::zero);
	return GCManager::NewMapFromDict(map);
}

Value ModelAnimationClass() {
	static HostMap hostMap("raylib.ModelAnimation", BuildModelAnimationClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

// A frozen Vector3 map, for a class default.  Instances inherit these maps
// rather than copying them, so without freezing, `cam.position.y = 5` on a new
// camera would change the default for every camera.
static Value FrozenVector3(Vector3 v) {
	Value result = Vector3ToValue(v);
	result.Freeze();
	return result;
}

static Value BuildCamera3DClass() {
	ValueDict map;
	map.SetValue(String("position"), FrozenVector3(Vector3{0, 10, 10}));
	map.SetValue(String("target"), FrozenVector3(Vector3{0, 0, 0}));
	map.SetValue(String("up"), FrozenVector3(Vector3{0, 1, 0}));
	map.SetValue(String("fovy"), Value(45.0));
	map.SetValue(String("projection"), Value(CAMERA_PERSPECTIVE));
	return GCManager::NewMapFromDict(map);
}

Value Camera3DClass() {
	static HostMap hostMap("raylib.Camera3D", BuildCamera3DClass, nullptr, /*freezeAtLatch*/ false);
	return hostMap.Get();
}

// Each program's raylib module holds that program's own class maps, so that
// `x isa raylib.Image` holds for an image it loaded.  So these are not in the
// module's template; they go into each copy (see RaylibIntrinsics.cpp).
void AddTypeClasses(Value raylibModule) {
	raylibModule.MapSet("Image", ImageClass());
	raylibModule.MapSet("Texture", TextureClass());
	raylibModule.MapSet("Font", FontClass());
	raylibModule.MapSet("Wave", WaveClass());
	raylibModule.MapSet("Music", MusicClass());
	raylibModule.MapSet("Sound", SoundClass());
	raylibModule.MapSet("AudioStream", AudioStreamClass());
	raylibModule.MapSet("RenderTexture", RenderTextureClass());
	raylibModule.MapSet("Shader", ShaderClass());
	raylibModule.MapSet("Mesh", MeshClass());
	raylibModule.MapSet("Material", MaterialClass());
	raylibModule.MapSet("Model", ModelClass());
	raylibModule.MapSet("ModelAnimation", ModelAnimationClass());
	raylibModule.MapSet("Camera3D", Camera3DClass());
}

// Convert a Raylib Texture to a MiniScript map
// Keeps the Texture in a resource handle in _handle
Value TextureToValue(Texture texture) {
	ValueDict map;
	map.SetValue(Value::magicIsA, TextureClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(texture));
	map.SetValue(CACHED_KEY("id"), Value((int)texture.id));
	map.SetValue(CACHED_KEY("width"), Value(texture.width));
	map.SetValue(CACHED_KEY("height"), Value(texture.height));
	map.SetValue(CACHED_KEY("mipmaps"), Value(texture.mipmaps));
	map.SetValue(CACHED_KEY("format"), Value(texture.format));
	return DynamicMap(map);
}

// Extract a Raylib Texture from a MiniScript map
// Returns a copy of the Texture in its resource handle
Texture ValueToTexture(Value value) {
	if (value.Type() != ValueType::Map) {
		// Return empty texture if not a map
		return Texture{0, 0, 0, 0, 0};
	}
	Texture* texPtr = ResourcePtr<Texture>(value);
	if (texPtr == nullptr) {
		return Texture{0, 0, 0, 0, 0};
	}
	return *texPtr;
}

// Convert a Raylib Image to a MiniScript map
// Keeps the Image in a resource handle in _handle
Value ImageToValue(Image image) {
	ValueDict map;
	map.SetValue(Value::magicIsA, ImageClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(image));
	map.SetValue(CACHED_KEY("width"), Value(image.width));
	map.SetValue(CACHED_KEY("height"), Value(image.height));
	map.SetValue(CACHED_KEY("mipmaps"), Value(image.mipmaps));
	map.SetValue(CACHED_KEY("format"), Value(image.format));
	return DynamicMap(map);
}

// Extract a Raylib Image from a MiniScript map (read-only reference)
const Image& ValueToImage(Value value) {
	static const Image empty = {nullptr, 0, 0, 0, 0};
	if (value.Type() != ValueType::Map) return empty;
	Image* imgPtr = ResourcePtr<Image>(value);
	if (imgPtr == nullptr) return empty;
	return *imgPtr;
}

// Extract a mutable pointer to a Raylib Image from a MiniScript map
Image* ValueToImagePtr(Value value) {
	return ResourcePtr<Image>(value);
}

// After mutating an Image, sync its properties back to the MiniScript map
void UpdateImageValue(Value value) {
	if (value.Type() != ValueType::Map) return;
	Image* imgPtr = ValueToImagePtr(value);
	if (!imgPtr) return;
	ValueDict map = value.GetDict();
	map.SetValue(CACHED_KEY("width"), Value(imgPtr->width));
	map.SetValue(CACHED_KEY("height"), Value(imgPtr->height));
	map.SetValue(CACHED_KEY("mipmaps"), Value(imgPtr->mipmaps));
	map.SetValue(CACHED_KEY("format"), Value(imgPtr->format));
}

// After mutating a Texture in place, sync its properties back to the map
void UpdateTextureValue(Value value) {
	if (value.Type() != ValueType::Map) return;
	Texture* texPtr = ResourcePtr<Texture>(value);
	if (!texPtr) return;
	ValueDict map = value.GetDict();
	map.SetValue(CACHED_KEY("id"), Value((int)texPtr->id));
	map.SetValue(CACHED_KEY("width"), Value(texPtr->width));
	map.SetValue(CACHED_KEY("height"), Value(texPtr->height));
	map.SetValue(CACHED_KEY("mipmaps"), Value(texPtr->mipmaps));
	map.SetValue(CACHED_KEY("format"), Value(texPtr->format));
}

// After mutating a Wave in place, sync its properties back to the map
void UpdateWaveValue(Value value) {
	if (value.Type() != ValueType::Map) return;
	Wave* wavePtr = ResourcePtr<Wave>(value);
	if (!wavePtr) return;
	ValueDict map = value.GetDict();
	map.SetValue(CACHED_KEY("frameCount"), Value((int)wavePtr->frameCount));
	map.SetValue(CACHED_KEY("sampleRate"), Value((int)wavePtr->sampleRate));
	map.SetValue(CACHED_KEY("sampleSize"), Value((int)wavePtr->sampleSize));
	map.SetValue(CACHED_KEY("channels"), Value((int)wavePtr->channels));
}

// Convert a Raylib Font to a MiniScript map
Value FontToValue(Font font) {
	ValueDict map;
	map.SetValue(Value::magicIsA, FontClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(font));
	Value texture = TextureToValue(font.texture);
	map.SetValue(CACHED_KEY("texture"), texture);
	map.SetValue(CACHED_KEY("baseSize"), Value(font.baseSize));
	map.SetValue(CACHED_KEY("glyphCount"), Value(font.glyphCount));
	map.SetValue(CACHED_KEY("glyphPadding"), Value(font.glyphPadding));
	Value result = DynamicMap(map);
	MarkBorrowed(texture, result);		// UnloadFont unloads it
	return result;
}

// Extract a Raylib Font from a MiniScript map
Font ValueToFont(Value value) {
	if (value.Type() != ValueType::Map) {
		// Return default font if not a map
		printf("ValueToFont: value is not a map, returning default font\n");
		return GetFontDefault();
	}
	Font* fontPtr = ResourcePtr<Font>(value);
	if (fontPtr == nullptr) {
		// No font handle (or an unloaded one): use the default font
		printf("ValueToFont: no font handle, returning default font\n");
		return GetFontDefault();
	}
	return *fontPtr;
}

// Convert a Raylib Wave to a MiniScript map
Value WaveToValue(Wave wave) {
	ValueDict map;
	map.SetValue(Value::magicIsA, WaveClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(wave));
	map.SetValue(CACHED_KEY("frameCount"), Value((int)wave.frameCount));
	map.SetValue(CACHED_KEY("sampleRate"), Value((int)wave.sampleRate));
	map.SetValue(CACHED_KEY("sampleSize"), Value((int)wave.sampleSize));
	map.SetValue(CACHED_KEY("channels"), Value((int)wave.channels));
	return DynamicMap(map);
}

// Extract a Raylib Wave from a MiniScript map
Wave ValueToWave(Value value) {
	if (value.Type() != ValueType::Map) {
		return Wave{0, 0, 0, 0, NULL};
	}
	Wave* wavePtr = ResourcePtr<Wave>(value);
	if (wavePtr == nullptr) {
		return Wave{0, 0, 0, 0, NULL};
	}
	return *wavePtr;
}

// Convert a Raylib Music to a MiniScript map
Value MusicToValue(Music music) {
	ValueDict map;
	map.SetValue(Value::magicIsA, MusicClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(music));
	map.SetValue(CACHED_KEY("frameCount"), Value((int)music.frameCount));
	map.SetValue(CACHED_KEY("looping"), Value(music.looping ? 1 : 0));
	map.SetValue(CACHED_KEY("sampleRate"), Value((int)music.stream.sampleRate));
	map.SetValue(CACHED_KEY("sampleSize"), Value((int)music.stream.sampleSize));
	map.SetValue(CACHED_KEY("channels"), Value((int)music.stream.channels));
	return DynamicMap(map);
}

// Extract a Raylib Music from a MiniScript map
Music ValueToMusic(Value value) {
	if (value.Type() != ValueType::Map) {
		return Music{};
	}
	Music* musicPtr = ResourcePtr<Music>(value);
	if (musicPtr == nullptr) {
		return Music{};
	}
	// raylib reads looping from the Music passed in (e.g. to UpdateMusicStream),
	// so apply the script-visible flag to the copy we return.
	Music music = *musicPtr;
	Value loopVal = value.GetDict().Lookup(CACHED_KEY("looping"), Value(music.looping ? 1 : 0));
	music.looping = (loopVal.FloatValue() != 0);
	return music;
}

// Convert a Raylib Sound to a MiniScript map
Value SoundToValue(Sound sound) {
	ValueDict map;
	map.SetValue(Value::magicIsA, SoundClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(sound));
	map.SetValue(CACHED_KEY("frameCount"), Value((int)sound.frameCount));
	map.SetValue(CACHED_KEY("sampleRate"), Value((int)sound.stream.sampleRate));
	map.SetValue(CACHED_KEY("sampleSize"), Value((int)sound.stream.sampleSize));
	map.SetValue(CACHED_KEY("channels"), Value((int)sound.stream.channels));
	return DynamicMap(map);
}

// Extract a Raylib Sound from a MiniScript map
Sound ValueToSound(Value value) {
	if (value.Type() != ValueType::Map) {
		return Sound{};
	}
	Sound* soundPtr = ResourcePtr<Sound>(value);
	if (soundPtr == nullptr) {
		return Sound{};
	}
	return *soundPtr;
}

// Convert a Raylib AudioStream to a MiniScript map
Value AudioStreamToValue(AudioStream stream) {
	ValueDict map;
	map.SetValue(Value::magicIsA, AudioStreamClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(stream));
	map.SetValue(CACHED_KEY("sampleRate"), Value((int)stream.sampleRate));
	map.SetValue(CACHED_KEY("sampleSize"), Value((int)stream.sampleSize));
	map.SetValue(CACHED_KEY("channels"), Value((int)stream.channels));
	return DynamicMap(map);
}

// Extract a Raylib AudioStream from a MiniScript map
AudioStream ValueToAudioStream(Value value) {
	if (value.Type() != ValueType::Map) {
		return AudioStream{};
	}
	AudioStream* streamPtr = ResourcePtr<AudioStream>(value);
	if (streamPtr == nullptr) {
		return AudioStream{};
	}
	return *streamPtr;
}

// Convert a Raylib RenderTexture2D to a MiniScript map
// Keeps the RenderTexture2D in a resource handle in _handle
Value RenderTextureToValue(RenderTexture2D renderTexture) {
	ValueDict map;
	map.SetValue(Value::magicIsA, RenderTextureClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(renderTexture));
	map.SetValue(CACHED_KEY("id"), Value((int)renderTexture.id));
	Value texture = TextureToValue(renderTexture.texture);
	map.SetValue(CACHED_KEY("texture"), texture);
	Value result = DynamicMap(map);
	MarkBorrowed(texture, result);		// UnloadRenderTexture unloads it
	return result;
}

// Extract a Raylib RenderTexture2D from a MiniScript map
// Returns a copy of the RenderTexture2D in its resource handle
RenderTexture2D ValueToRenderTexture(Value value) {
	if (value.Type() != ValueType::Map) {
		return RenderTexture2D{};
	}
	RenderTexture2D* rtPtr = ResourcePtr<RenderTexture2D>(value);
	if (rtPtr == nullptr) {
		return RenderTexture2D{};
	}
	return *rtPtr;
}

// Convert a Raylib Shader to a MiniScript map
Value ShaderToValue(Shader shader) {
	ValueDict map;
	map.SetValue(Value::magicIsA, ShaderClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(shader));
	map.SetValue(CACHED_KEY("id"), Value((int)shader.id));
	return DynamicMap(map);
}

// Extract a Raylib Shader from a MiniScript map
Shader ValueToShader(Value value) {
	if (value.Type() != ValueType::Map) return Shader{0, NULL};
	Shader* shaderPtr = ResourcePtr<Shader>(value);
	if (shaderPtr == nullptr) return Shader{0, NULL};
	return *shaderPtr;
}

// Convert a MiniScript map to a Raylib Color
// Expects a map with "r", "g", "b", and optionally "a" keys (0-255);
// or, a 3- or 4-element list in the order [r, g, b, a].
Color ValueToColor(Value value) {
	Color result;

	// Handle HTML-style color string: "#RRGGBB" or "#RRGGBBAA"
	// (Read the bytes in place via AsCString: ToString would copy the string
	// into a new allocation, which was most of the cost of a string tint.)
	if (value.IsString()) {
		const char* s = value.AsCString();
		int len = 0;
		while (len < 9 && s[len]) len++;	// byte length, capped at 9 ("#RRGGBBAA")
		if (len >= 7 && s[0] == '#') {
			unsigned int hex = 0;
			for (int i = 1; i < len; i++) {
				char c = s[i];
				int digit;
				if (c >= '0' && c <= '9') digit = c - '0';
				else if (c >= 'a' && c <= 'f') digit = 10 + c - 'a';
				else if (c >= 'A' && c <= 'F') digit = 10 + c - 'A';
				else break;
				hex = (hex << 4) | digit;
			}
			if (len >= 9) {
				// #RRGGBBAA
				result.r = (hex >> 24) & 0xFF;
				result.g = (hex >> 16) & 0xFF;
				result.b = (hex >> 8) & 0xFF;
				result.a = hex & 0xFF;
			} else {
				// #RRGGBB
				result.r = (hex >> 16) & 0xFF;
				result.g = (hex >> 8) & 0xFF;
				result.b = hex & 0xFF;
				result.a = 255;
			}
			return result;
		}
	}

	// Handle list format: [r, g, b, a] or [r, g, b]
	if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		if (list.Count() >= 3) {
			result.r = (unsigned char)(list[0].IntValue());
			result.g = (unsigned char)(list[1].IntValue());
			result.b = (unsigned char)(list[2].IntValue());
			result.a = list.Count() >= 4 ? (unsigned char)(list[3].IntValue()) : 255;
			return result;
		}
		// If list has fewer than 3 elements, fall through to default
	}

	// Handle map format: {"r": r, "g": g, "b": b, "a": a}
	if (value.Type() == ValueType::Map) {
		ValueDict map = value.GetDict();

		Value rVal = map.Lookup(CACHED_KEY("r"), Value::zero);
		Value gVal = map.Lookup(CACHED_KEY("g"), Value::zero);
		Value bVal = map.Lookup(CACHED_KEY("b"), Value::zero);
		Value aVal = map.Lookup(CACHED_KEY("a"), Value::Null);

		result.r = (unsigned char)(rVal.IntValue());
		result.g = (unsigned char)(gVal.IntValue());
		result.b = (unsigned char)(bVal.IntValue());
		result.a = aVal.IsNull() ? 255 : (unsigned char)(aVal.IntValue());

		return result;
	}

	// Default to white if neither list nor map
	return WHITE;
}

// Convert a Raylib Color to a MiniScript map
Value ColorToValue(Color color) {
	ValueDict map;
	map.SetValue(CACHED_KEY("r"), Value((int)color.r));
	map.SetValue(CACHED_KEY("g"), Value((int)color.g));
	map.SetValue(CACHED_KEY("b"), Value((int)color.b));
	map.SetValue(CACHED_KEY("a"), Value((int)color.a));
	return DynamicMap(map);
}

// Convert a MiniScript value to a Raylib Rectangle
// Accepts either a map with "x", "y", "width", "height" keys OR a list with 4 elements
Rectangle ValueToRectangle(Value value) {
	if (value.Type() == ValueType::List) {
		// List format: [x, y, width, height]
		ValueList list = value.GetList();
		float x = (list.Count() > 0) ? list[0].FloatValue() : 0;
		float y = (list.Count() > 1) ? list[1].FloatValue() : 0;
		float width = (list.Count() > 2) ? list[2].FloatValue() : 0;
		float height = (list.Count() > 3) ? list[3].FloatValue() : 0;
		return Rectangle{x, y, width, height};
	} else if (value.Type() == ValueType::Map) {
		// Map format: {x: ..., y: ..., width: ..., height: ...}
		ValueDict map = value.GetDict();
		Value xVal = map.Lookup(CACHED_KEY("x"), Value::zero);
		Value yVal = map.Lookup(CACHED_KEY("y"), Value::zero);
		Value widthVal = map.Lookup(CACHED_KEY("width"), Value::zero);
		Value heightVal = map.Lookup(CACHED_KEY("height"), Value::zero);

		Rectangle result;
		result.x = xVal.FloatValue();
		result.y = yVal.FloatValue();
		result.width = widthVal.FloatValue();
		result.height = heightVal.FloatValue();

		return result;
	} else {
		// Default to empty rectangle if not a map or list
		return Rectangle{0, 0, 0, 0};
	}
}

// Convert a Raylib Rectangle to a MiniScript map
Value RectangleToValue(Rectangle rect) {
	ValueDict map;
	map.SetValue(CACHED_KEY("x"), Value(rect.x));
	map.SetValue(CACHED_KEY("y"), Value(rect.y));
	map.SetValue(CACHED_KEY("width"), Value(rect.width));
	map.SetValue(CACHED_KEY("height"), Value(rect.height));
	return DynamicMap(map);
}

// Convert a MiniScript value to a Raylib Vector2
// Accepts either a map with "x", "y" keys OR a list with 2 elements
Vector2 ValueToVector2(Value value) {
	if (value.Type() == ValueType::List) {
		// List format: [x, y]
		ValueList list = value.GetList();
		float x = (list.Count() > 0) ? list[0].FloatValue() : 0;
		float y = (list.Count() > 1) ? list[1].FloatValue() : 0;
		return Vector2{x, y};
	} else if (value.Type() == ValueType::Map) {
		// Map format: {x: ..., y: ...}
		ValueDict map = value.GetDict();
		Value xVal = map.Lookup(CACHED_KEY("x"), Value::zero);
		Value yVal = map.Lookup(CACHED_KEY("y"), Value::zero);
		return Vector2{xVal.FloatValue(), yVal.FloatValue()};
	} else {
		// Default to zero vector if not a map or list
		return Vector2{0, 0};
	}
}

// Convert a Raylib Vector2 to a MiniScript map
Value Vector2ToValue(Vector2 vec) {
	ValueDict map;
	map.SetValue(CACHED_KEY("x"), Value(vec.x));
	map.SetValue(CACHED_KEY("y"), Value(vec.y));
	return DynamicMap(map);
}

Value MeshToValue(Mesh mesh) {
	ValueDict map;
	map.SetValue(Value::magicIsA, MeshClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(mesh));
	map.SetValue(CACHED_KEY("vertexCount"), Value(mesh.vertexCount));
	map.SetValue(CACHED_KEY("triangleCount"), Value(mesh.triangleCount));
	return DynamicMap(map);
}

Mesh ValueToMesh(Value value) {
	if (value.Type() != ValueType::Map) return Mesh{};
	Mesh* meshPtr = ResourcePtr<Mesh>(value);
	if (meshPtr == nullptr) return Mesh{};
	return *meshPtr;
}

Value MaterialToValue(Material material) {
	ValueDict map;
	map.SetValue(Value::magicIsA, MaterialClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(material));
	map.SetValue(CACHED_KEY("shaderId"), Value((int)material.shader.id));
	return DynamicMap(map);
}

Material ValueToMaterial(Value value) {
	if (value.Type() != ValueType::Map) return Material{};
	Material* materialPtr = ResourcePtr<Material>(value);
	if (materialPtr == nullptr) return Material{};
	return *materialPtr;
}

Value TransformToValue(const Transform& t) {
	ValueDict map;
	map.SetValue(CACHED_KEY("translation"), Vector3ToValue(t.translation));
	map.SetValue(CACHED_KEY("rotation"), QuaternionToValue(t.rotation));
	map.SetValue(CACHED_KEY("scale"), Vector3ToValue(t.scale));
	return DynamicMap(map);
}

Value ModelToValue(Model model) {
	ValueDict map;
	map.SetValue(Value::magicIsA, ModelClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(model));
	map.SetValue(CACHED_KEY("meshCount"), Value(model.meshCount));
	map.SetValue(CACHED_KEY("materialCount"), Value(model.materialCount));

	// The skeleton never changes after loading, so copy it into plain fields:
	// bones (a list of {name, parent}) and bindPose (a list of Transforms).
	if (model.skeleton.boneCount > 0 && model.skeleton.bones != nullptr) {
		ValueList bones;
		for (unsigned int b = 0; b < model.skeleton.boneCount; b++) {
			ValueDict bone;
			bone.SetValue(CACHED_KEY("name"), Value(String(model.skeleton.bones[b].name)));
			bone.SetValue(CACHED_KEY("parent"), Value(model.skeleton.bones[b].parent));
			bones.Add(DynamicMap(bone));
		}
		map.SetValue(CACHED_KEY("bones"), DynamicList(bones));

		if (model.skeleton.bindPose != nullptr) {
			ValueList pose;
			for (unsigned int b = 0; b < model.skeleton.boneCount; b++) {
				pose.Add(TransformToValue(model.skeleton.bindPose[b]));
			}
			map.SetValue(CACHED_KEY("bindPose"), DynamicList(pose));
		}
	}
	return DynamicMap(map);
}

Model ValueToModel(Value value) {
	if (value.Type() != ValueType::Map) return Model{};
	Model* modelPtr = ResourcePtr<Model>(value);
	if (modelPtr == nullptr) return Model{};
	return *modelPtr;
}

Value ModelAnimationToValue(ModelAnimation anim) {
	ValueDict map;
	map.SetValue(Value::magicIsA, ModelAnimationClass());
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(anim));
	map.SetValue(CACHED_KEY("name"), Value(String(anim.name)));
	map.SetValue(CACHED_KEY("boneCount"), Value(anim.boneCount));
	map.SetValue(CACHED_KEY("keyframeCount"), Value(anim.keyframeCount));
	return DynamicMap(map);
}

ModelAnimation ValueToModelAnimation(Value value) {
	if (value.Type() != ValueType::Map) return ModelAnimation{};
	ModelAnimation* animPtr = ResourcePtr<ModelAnimation>(value);
	if (animPtr != nullptr) return *animPtr;

	// One entry of the array LoadModelAnimations returned
	ModelAnimationArray* array = ResourcePtr<ModelAnimationArray>(value);
	if (array == nullptr) return ModelAnimation{};
	int index = value.GetDict().Lookup(CACHED_KEY("_arrayIndex"), Value::zero).IntValue();
	if (index < 0 || index >= array->count) return ModelAnimation{};
	return array->animations[index];
}

Vector3 ValueToVector3(Value value) {
	if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		float x = (list.Count() > 0) ? list[0].FloatValue() : 0;
		float y = (list.Count() > 1) ? list[1].FloatValue() : 0;
		float z = (list.Count() > 2) ? list[2].FloatValue() : 0;
		return Vector3{x, y, z};
	} else if (value.Type() == ValueType::Map) {
		ValueDict map = value.GetDict();
		float x = map.Lookup(CACHED_KEY("x"), Value::zero).FloatValue();
		float y = map.Lookup(CACHED_KEY("y"), Value::zero).FloatValue();
		float z = map.Lookup(CACHED_KEY("z"), Value::zero).FloatValue();
		return Vector3{x, y, z};
	}
	return Vector3{0, 0, 0};
}

Value Vector3ToValue(Vector3 vec) {
	ValueDict map;
	map.SetValue(CACHED_KEY("x"), Value(vec.x));
	map.SetValue(CACHED_KEY("y"), Value(vec.y));
	map.SetValue(CACHED_KEY("z"), Value(vec.z));
	return DynamicMap(map);
}

Camera3D ValueToCamera3D(Value value) {
	Camera3D camera;
	camera.position = Vector3{0, 10, 10};
	camera.target = Vector3{0, 0, 0};
	camera.up = Vector3{0, 1, 0};
	camera.fovy = 45.0f;
	camera.projection = CAMERA_PERSPECTIVE;

	if (value.Type() != ValueType::Map) return camera;

	ValueDict map = value.GetDict();

	Value positionVal = map.Lookup(CACHED_KEY("position"), Value::Null);
	if (positionVal.Type() == ValueType::Map || positionVal.Type() == ValueType::List) {
		camera.position = ValueToVector3(positionVal);
	} else {
		camera.position.x = map.Lookup(CACHED_KEY("positionX"), Value(camera.position.x)).FloatValue();
		camera.position.y = map.Lookup(CACHED_KEY("positionY"), Value(camera.position.y)).FloatValue();
		camera.position.z = map.Lookup(CACHED_KEY("positionZ"), Value(camera.position.z)).FloatValue();
	}

	Value targetVal = map.Lookup(CACHED_KEY("target"), Value::Null);
	if (targetVal.Type() == ValueType::Map || targetVal.Type() == ValueType::List) {
		camera.target = ValueToVector3(targetVal);
	} else {
		camera.target.x = map.Lookup(CACHED_KEY("targetX"), Value(camera.target.x)).FloatValue();
		camera.target.y = map.Lookup(CACHED_KEY("targetY"), Value(camera.target.y)).FloatValue();
		camera.target.z = map.Lookup(CACHED_KEY("targetZ"), Value(camera.target.z)).FloatValue();
	}

	Value upVal = map.Lookup(CACHED_KEY("up"), Value::Null);
	if (upVal.Type() == ValueType::Map || upVal.Type() == ValueType::List) {
		camera.up = ValueToVector3(upVal);
	} else {
		camera.up.x = map.Lookup(CACHED_KEY("upX"), Value(camera.up.x)).FloatValue();
		camera.up.y = map.Lookup(CACHED_KEY("upY"), Value(camera.up.y)).FloatValue();
		camera.up.z = map.Lookup(CACHED_KEY("upZ"), Value(camera.up.z)).FloatValue();
	}

	camera.fovy = map.Lookup(CACHED_KEY("fovy"), Value(camera.fovy)).FloatValue();
	camera.projection = map.Lookup(CACHED_KEY("projection"), Value(camera.projection)).IntValue();

	return camera;
}

Value Camera3DToValue(Camera3D camera) {
	ValueDict map;
	map.SetValue(Value::magicIsA, Camera3DClass());
	map.SetValue(CACHED_KEY("position"), Vector3ToValue(camera.position));
	map.SetValue(CACHED_KEY("target"), Vector3ToValue(camera.target));
	map.SetValue(CACHED_KEY("up"), Vector3ToValue(camera.up));
	map.SetValue(CACHED_KEY("fovy"), Value(camera.fovy));
	map.SetValue(CACHED_KEY("projection"), Value(camera.projection));

	// Convenience flattened fields for scripts that prefer direct scalars.
	map.SetValue(CACHED_KEY("positionX"), Value(camera.position.x));
	map.SetValue(CACHED_KEY("positionY"), Value(camera.position.y));
	map.SetValue(CACHED_KEY("positionZ"), Value(camera.position.z));
	map.SetValue(CACHED_KEY("targetX"), Value(camera.target.x));
	map.SetValue(CACHED_KEY("targetY"), Value(camera.target.y));
	map.SetValue(CACHED_KEY("targetZ"), Value(camera.target.z));
	map.SetValue(CACHED_KEY("upX"), Value(camera.up.x));
	map.SetValue(CACHED_KEY("upY"), Value(camera.up.y));
	map.SetValue(CACHED_KEY("upZ"), Value(camera.up.z));

	return DynamicMap(map);
}

Vector4 ValueToVector4(Value value) {
	if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		float x = (list.Count() > 0) ? list[0].FloatValue() : 0;
		float y = (list.Count() > 1) ? list[1].FloatValue() : 0;
		float z = (list.Count() > 2) ? list[2].FloatValue() : 0;
		float w = (list.Count() > 3) ? list[3].FloatValue() : 0;
		return Vector4{x, y, z, w};
	} else if (value.Type() == ValueType::Map) {
		ValueDict map = value.GetDict();
		float x = map.Lookup(CACHED_KEY("x"), Value::zero).FloatValue();
		float y = map.Lookup(CACHED_KEY("y"), Value::zero).FloatValue();
		float z = map.Lookup(CACHED_KEY("z"), Value::zero).FloatValue();
		float w = map.Lookup(CACHED_KEY("w"), Value::zero).FloatValue();
		return Vector4{x, y, z, w};
	}
	return Vector4{0, 0, 0, 0};
}

Value Vector4ToValue(Vector4 vec) {
	ValueDict map;
	map.SetValue(CACHED_KEY("x"), Value(vec.x));
	map.SetValue(CACHED_KEY("y"), Value(vec.y));
	map.SetValue(CACHED_KEY("z"), Value(vec.z));
	map.SetValue(CACHED_KEY("w"), Value(vec.w));
	return DynamicMap(map);
}

Quaternion ValueToQuaternion(Value value) {
	Vector4 v = ValueToVector4(value);
	return Quaternion{v.x, v.y, v.z, v.w};
}

Value QuaternionToValue(Quaternion q) {
	return Vector4ToValue(Vector4{q.x, q.y, q.z, q.w});
}

Matrix ValueToMatrix(Value value) {
	Matrix identity = Matrix{1, 0, 0, 0,
		0, 1, 0, 0,
		0, 0, 1, 0,
		0, 0, 0, 1};

	auto assignFromFlatList = [&](const ValueList &list) {
		Matrix m = identity;
		if (list.Count() > 0) m.m0 = list[0].FloatValue();
		if (list.Count() > 1) m.m1 = list[1].FloatValue();
		if (list.Count() > 2) m.m2 = list[2].FloatValue();
		if (list.Count() > 3) m.m3 = list[3].FloatValue();
		if (list.Count() > 4) m.m4 = list[4].FloatValue();
		if (list.Count() > 5) m.m5 = list[5].FloatValue();
		if (list.Count() > 6) m.m6 = list[6].FloatValue();
		if (list.Count() > 7) m.m7 = list[7].FloatValue();
		if (list.Count() > 8) m.m8 = list[8].FloatValue();
		if (list.Count() > 9) m.m9 = list[9].FloatValue();
		if (list.Count() > 10) m.m10 = list[10].FloatValue();
		if (list.Count() > 11) m.m11 = list[11].FloatValue();
		if (list.Count() > 12) m.m12 = list[12].FloatValue();
		if (list.Count() > 13) m.m13 = list[13].FloatValue();
		if (list.Count() > 14) m.m14 = list[14].FloatValue();
		if (list.Count() > 15) m.m15 = list[15].FloatValue();
		return m;
	};

	auto assignFromNestedList = [&](const ValueList &rows) {
		Matrix m = identity;
		if (rows.Count() > 0 && rows[0].Type() == ValueType::List) {
			ValueList row = rows[0].GetList();
			if (row.Count() > 0) m.m0 = row[0].FloatValue();
			if (row.Count() > 1) m.m4 = row[1].FloatValue();
			if (row.Count() > 2) m.m8 = row[2].FloatValue();
			if (row.Count() > 3) m.m12 = row[3].FloatValue();
		}
		if (rows.Count() > 1 && rows[1].Type() == ValueType::List) {
			ValueList row = rows[1].GetList();
			if (row.Count() > 0) m.m1 = row[0].FloatValue();
			if (row.Count() > 1) m.m5 = row[1].FloatValue();
			if (row.Count() > 2) m.m9 = row[2].FloatValue();
			if (row.Count() > 3) m.m13 = row[3].FloatValue();
		}
		if (rows.Count() > 2 && rows[2].Type() == ValueType::List) {
			ValueList row = rows[2].GetList();
			if (row.Count() > 0) m.m2 = row[0].FloatValue();
			if (row.Count() > 1) m.m6 = row[1].FloatValue();
			if (row.Count() > 2) m.m10 = row[2].FloatValue();
			if (row.Count() > 3) m.m14 = row[3].FloatValue();
		}
		if (rows.Count() > 3 && rows[3].Type() == ValueType::List) {
			ValueList row = rows[3].GetList();
			if (row.Count() > 0) m.m3 = row[0].FloatValue();
			if (row.Count() > 1) m.m7 = row[1].FloatValue();
			if (row.Count() > 2) m.m11 = row[2].FloatValue();
			if (row.Count() > 3) m.m15 = row[3].FloatValue();
		}
		return m;
	};

	if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		if (list.Count() > 0 && list[0].Type() == ValueType::List) {
			return assignFromNestedList(list);
		}
		return assignFromFlatList(list);
	}

	if (value.Type() == ValueType::Map) {
		ValueDict map = value.GetDict();
		bool hasLegacyFields =
			map.Lookup(CACHED_KEY("m0"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m1"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m2"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m3"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m4"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m5"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m6"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m7"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m8"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m9"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m10"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m11"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m12"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m13"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m14"), Value::Null).Type() != ValueType::Null ||
			map.Lookup(CACHED_KEY("m15"), Value::Null).Type() != ValueType::Null;

		if (hasLegacyFields) {
			Matrix m;
			m.m0 = map.Lookup(CACHED_KEY("m0"), Value::zero).FloatValue();
			m.m1 = map.Lookup(CACHED_KEY("m1"), Value::zero).FloatValue();
			m.m2 = map.Lookup(CACHED_KEY("m2"), Value::zero).FloatValue();
			m.m3 = map.Lookup(CACHED_KEY("m3"), Value::zero).FloatValue();
			m.m4 = map.Lookup(CACHED_KEY("m4"), Value::zero).FloatValue();
			m.m5 = map.Lookup(CACHED_KEY("m5"), Value::zero).FloatValue();
			m.m6 = map.Lookup(CACHED_KEY("m6"), Value::zero).FloatValue();
			m.m7 = map.Lookup(CACHED_KEY("m7"), Value::zero).FloatValue();
			m.m8 = map.Lookup(CACHED_KEY("m8"), Value::zero).FloatValue();
			m.m9 = map.Lookup(CACHED_KEY("m9"), Value::zero).FloatValue();
			m.m10 = map.Lookup(CACHED_KEY("m10"), Value::zero).FloatValue();
			m.m11 = map.Lookup(CACHED_KEY("m11"), Value::zero).FloatValue();
			m.m12 = map.Lookup(CACHED_KEY("m12"), Value::zero).FloatValue();
			m.m13 = map.Lookup(CACHED_KEY("m13"), Value::zero).FloatValue();
			m.m14 = map.Lookup(CACHED_KEY("m14"), Value::zero).FloatValue();
			m.m15 = map.Lookup(CACHED_KEY("m15"), Value::zero).FloatValue();
			return m;
		}

		Value elemValue = map.Lookup(CACHED_KEY("elem"), Value::Null);
		if (elemValue.Type() == ValueType::List) {
			return assignFromNestedList(elemValue.GetList());
		}
	}

	return identity;
}

Value MatrixToValue(Matrix mat) {
	ValueDict result;

	ValueList row0;
	row0.Add(Value(mat.m0));
	row0.Add(Value(mat.m4));
	row0.Add(Value(mat.m8));
	row0.Add(Value(mat.m12));

	ValueList row1;
	row1.Add(Value(mat.m1));
	row1.Add(Value(mat.m5));
	row1.Add(Value(mat.m9));
	row1.Add(Value(mat.m13));

	ValueList row2;
	row2.Add(Value(mat.m2));
	row2.Add(Value(mat.m6));
	row2.Add(Value(mat.m10));
	row2.Add(Value(mat.m14));

	ValueList row3;
	row3.Add(Value(mat.m3));
	row3.Add(Value(mat.m7));
	row3.Add(Value(mat.m11));
	row3.Add(Value(mat.m15));

	ValueList elem;
	elem.Add(DynamicList(row0));
	elem.Add(DynamicList(row1));
	elem.Add(DynamicList(row2));
	elem.Add(DynamicList(row3));

	result.SetValue(CACHED_KEY("rows"), Value(4));
	result.SetValue(CACHED_KEY("columns"), Value(4));
	result.SetValue(CACHED_KEY("elem"), DynamicList(elem));
	return DynamicMap(result);
}

BoundingBox ValueToBoundingBox(Value value) {
	if (value.Type() != ValueType::Map) return BoundingBox{};
	ValueDict map = value.GetDict();
	BoundingBox box;
	box.min = ValueToVector3(map.Lookup(CACHED_KEY("min"), Value::Null));
	box.max = ValueToVector3(map.Lookup(CACHED_KEY("max"), Value::Null));
	return box;
}

Value BoundingBoxToValue(BoundingBox box) {
	ValueDict map;
	map.SetValue(CACHED_KEY("min"), Vector3ToValue(box.min));
	map.SetValue(CACHED_KEY("max"), Vector3ToValue(box.max));
	return DynamicMap(map);
}

Ray ValueToRay(Value value) {
	if (value.Type() != ValueType::Map) return Ray{};
	ValueDict map = value.GetDict();
	Ray ray;
	ray.position = ValueToVector3(map.Lookup(CACHED_KEY("position"), map.Lookup(CACHED_KEY("origin"), Value::Null)));
	ray.direction = ValueToVector3(map.Lookup(CACHED_KEY("direction"), Value::Null));
	return ray;
}

Value RayToValue(Ray ray) {
	ValueDict map;
	map.SetValue(CACHED_KEY("position"), Vector3ToValue(ray.position));
	map.SetValue(CACHED_KEY("direction"), Vector3ToValue(ray.direction));
	return DynamicMap(map);
}

Value RayCollisionToValue(RayCollision collision) {
	ValueDict map;
	map.SetValue(CACHED_KEY("hit"), Value(collision.hit));
	map.SetValue(CACHED_KEY("distance"), Value(collision.distance));
	map.SetValue(CACHED_KEY("point"), Vector3ToValue(collision.point));
	map.SetValue(CACHED_KEY("normal"), Vector3ToValue(collision.normal));
	return DynamicMap(map);
}
