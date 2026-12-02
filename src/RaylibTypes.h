#pragma once

// Include MiniScript before raylib: raylib.h #defines PI as a macro, which
// otherwise clobbers MiniScript's Math::PI constant when its headers are parsed.
#include "miniscript.h"
#include "raylib.h"

using namespace MiniScript;

// MiniScript classes (maps) that represent various Raylib structs.
//
// Each returns the class prototype as a Value: built, wrapped and GC-rooted on
// first use, then handed back unchanged.  Returning the Value rather than the
// ValueDict is what keeps the per-instance `__isa` assignments below a plain
// read -- StaticMap would cost a hashtable lookup per object created -- and it
// gives each class the single stable identity `isa` compares against.
//
// Each is registered under the short name `raylib.Image`, `raylib.Sound`, and
// so on -- qualified, because that is how script names them now that they live
// in the raylib module rather than in globals.  An unqualified short name would
// print `{"__isa": Image, ...}` for both a raylib image and a script's own
// class of the same name (soda's Image, asteroids' Sound), which is exactly the
// confusion that moving them into the module was meant to end.
Value ImageClass();
Value TextureClass();
Value FontClass();
Value WaveClass();
Value MusicClass();
Value SoundClass();
Value AudioStreamClass();
Value RenderTextureClass();
Value ShaderClass();
Value MeshClass();
Value MaterialClass();
Value ModelClass();
Value ModelAnimationClass();
Value Camera3DClass();

// Install the above classes into the given (raylib) module map
void AddTypeClasses(Value raylibModule);

// Convert a Raylib Texture to a MiniScript map
// Keeps the Texture in a resource handle in _handle
Value TextureToValue(Texture texture);

// Extract a Raylib Texture from a MiniScript map
// Returns a copy of the Texture in its resource handle
Texture ValueToTexture(Value value);

// Convert a Raylib Image to a MiniScript map
// Keeps the Image in a resource handle in _handle
Value ImageToValue(Image image);

// Extract a Raylib Image from a MiniScript map (read-only reference)
const Image& ValueToImage(Value value);

// Extract a mutable pointer to a Raylib Image from a MiniScript map
Image* ValueToImagePtr(Value value);

// After mutating an Image, sync its properties back to the MiniScript map
void UpdateImageValue(Value value);

// After mutating a Texture or Wave in place (through its handle), sync its
// properties back to the MiniScript map
void UpdateTextureValue(Value value);
void UpdateWaveValue(Value value);

// Convert a Raylib Font to a MiniScript map
Value FontToValue(Font font);

// Extract a Raylib Font from a MiniScript map
Font ValueToFont(Value value);

// Convert a Raylib Wave to a MiniScript map
Value WaveToValue(Wave wave);

// Extract a Raylib Wave from a MiniScript map
Wave ValueToWave(Value value);

// Convert a Raylib Music to a MiniScript map
Value MusicToValue(Music music);

// Extract a Raylib Music from a MiniScript map
Music ValueToMusic(Value value);

// Music loaded from bytes (LoadMusicStreamFromMemory) decodes from them for as
// long as it plays.  KeepMusicMemory takes ownership of a MemAlloc'd buffer for
// a music's lifetime; ReleaseMusicMemory frees it, and must follow every
// UnloadMusicStream (it does nothing for music loaded from a file).
void KeepMusicMemory(const Music& music, unsigned char* bytes);
void ReleaseMusicMemory(const Music& music);

// Convert a Raylib Sound to a MiniScript map
Value SoundToValue(Sound sound);

// Extract a Raylib Sound from a MiniScript map
Sound ValueToSound(Value value);

// Convert a Raylib AudioStream to a MiniScript map
Value AudioStreamToValue(AudioStream stream);

// Extract a Raylib AudioStream from a MiniScript map
AudioStream ValueToAudioStream(Value value);

// Convert a Raylib RenderTexture2D to a MiniScript map
// Keeps the RenderTexture2D in a resource handle in _handle
Value RenderTextureToValue(RenderTexture2D renderTexture);

// Extract a Raylib RenderTexture2D from a MiniScript map
// Returns a copy of the RenderTexture2D in its resource handle
RenderTexture2D ValueToRenderTexture(Value value);

// Convert a Raylib Shader to a MiniScript map
Value ShaderToValue(Shader shader);

// Extract a Raylib Shader from a MiniScript map
Shader ValueToShader(Value value);

// Convert a Raylib Mesh to a MiniScript map
Value MeshToValue(Mesh mesh);

// Extract a Raylib Mesh from a MiniScript map
Mesh ValueToMesh(Value value);

// Convert a Raylib Material to a MiniScript map
Value MaterialToValue(Material material);

// Extract a Raylib Material from a MiniScript map
Material ValueToMaterial(Value value);

// Convert a Raylib Model to a MiniScript map
Value ModelToValue(Model model);

// Extract a Raylib Model from a MiniScript map
Model ValueToModel(Value value);

// Convert a Raylib ModelAnimation to a MiniScript map
Value ModelAnimationToValue(ModelAnimation anim);

// Extract a Raylib ModelAnimation from a MiniScript map
ModelAnimation ValueToModelAnimation(Value value);

// Convert a MiniScript map to a Raylib Color
// Expects a map with "r", "g", "b", and optionally "a" keys (0-255);
// or, a 3- or 4-element list in the order [r, g, b, a].
Color ValueToColor(Value value);

// Convert a Raylib Color to a MiniScript map
Value ColorToValue(Color color);

// Convert a MiniScript value to a Raylib Rectangle
// Accepts either a map with "x", "y", "width", "height" keys OR a list with 4 elements
Rectangle ValueToRectangle(Value value);

// Convert a Raylib Rectangle to a MiniScript map
Value RectangleToValue(Rectangle rect);

// Convert a MiniScript value to a Raylib Vector2
// Accepts either a map with "x", "y" keys OR a list with 2 elements
Vector2 ValueToVector2(Value value);

// Convert a Raylib Vector2 to a MiniScript map
Value Vector2ToValue(Vector2 vec);

// Convert a MiniScript value to a Raylib Vector3
// Accepts either a map with "x", "y", "z" keys OR a list with 3 elements
Vector3 ValueToVector3(Value value);

// Convert a Raylib Vector3 to a MiniScript map
Value Vector3ToValue(Vector3 vec);

// Convert a MiniScript value to a Raylib Camera3D
// Accepts a map with {position,target,up,fovy,projection}
Camera3D ValueToCamera3D(Value value);

// Convert a Raylib Camera3D to a MiniScript map
Value Camera3DToValue(Camera3D camera);

// Convert a MiniScript value to a Raylib Vector4
// Accepts either a map with "x", "y", "z", "w" keys OR a list with 4 elements
Vector4 ValueToVector4(Value value);

// Convert a Raylib Vector4 to a MiniScript map
Value Vector4ToValue(Vector4 vec);

// Convert a MiniScript value to a Raylib Quaternion
// Accepts either a map with "x", "y", "z", "w" keys OR a list with 4 elements
Quaternion ValueToQuaternion(Value value);

// Convert a Raylib Quaternion to a MiniScript map
Value QuaternionToValue(Quaternion q);


// Convert a MiniScript value to a Raylib Matrix
// Accepts a matrixUtil-compatible map with {rows,columns,elem},
// a legacy map with "m0".."m15" keys, or list forms.
Matrix ValueToMatrix(Value value);

// Convert a Raylib Matrix to a MiniScript matrixUtil-compatible map
Value MatrixToValue(Matrix mat);

// Convert a Raylib Transform (a bone pose) to a map:
// {"translation": Vector3, "rotation": Quaternion, "scale": Vector3}
Value TransformToValue(const Transform& t);

// Convert a MiniScript value to a Raylib BoundingBox
// Accepts map form with "min" and "max" Vector3 values
BoundingBox ValueToBoundingBox(Value value);

// Convert a Raylib BoundingBox to a MiniScript map
Value BoundingBoxToValue(BoundingBox box);

// Convert a MiniScript value to a Raylib Ray
// Accepts map form with "position" and "direction" Vector3 values
Ray ValueToRay(Value value);

// Convert a Raylib Ray to a MiniScript map
Value RayToValue(Ray ray);

// Convert a Raylib RayCollision to a MiniScript map
Value RayCollisionToValue(RayCollision collision);

//--------------------------------------------------------------------------------
// Resource handles
//
// Every raylib resource map (Image, Texture, Sound, ...) keeps its C struct in
// `_handle`, as an opaque MiniScript handle that script can neither forge nor
// look inside.  The handle owns a ResourceBox: the struct plus a tag naming its
// type, so that moving one map's `_handle` into a map of another type (an
// Image's into a Texture) is refused rather than reinterpreting the struct.
//
// The box is freed when its handle is collected.  The raylib resource itself
// (GPU texture, audio buffer, ...) is not: by default that still takes an
// explicit Unload*, as in the C API.  Unloading empties the box (TakeResource),
// so any other map sharing the same handle reads as an empty resource, never a
// stale one.
//
// Auto-unloading is opt-in, per resource, through the `autoUnload` intrinsic;
// it is meant for wrapper libraries (Soda, Mini Micro) whose own classes free
// what they load.  A flagged resource that is collected while still loaded is
// queued, and unloaded by ProcessPendingUnloads at a point where raylib can
// take it: never mid-frame, where the draw batch may still refer to it.
//--------------------------------------------------------------------------------

struct rlRenderBatch;	// rlgl.h

enum class ResourceKind : int {
	Image = 1, Texture, Font, Wave, Music, Sound, AudioStream, RenderTexture,
	Shader, Mesh, Material, Model, ModelAnimation, ModelAnimationArray,
	AutomationEventList, RenderBatch
};

// The array LoadModelAnimations returns.  Each ModelAnimation map it produces
// holds the whole array's handle, plus its own `_arrayIndex` into it.
struct ModelAnimationArray {
	ModelAnimation* animations;
	int count;
};

template<typename T> struct ResourceKindOf;
#define RESOURCE_KIND(T, K) \
	template<> struct ResourceKindOf<T> { static const ResourceKind kind = ResourceKind::K; };
RESOURCE_KIND(Image, Image)
RESOURCE_KIND(Texture, Texture)
RESOURCE_KIND(Font, Font)
RESOURCE_KIND(Wave, Wave)
RESOURCE_KIND(Music, Music)
RESOURCE_KIND(Sound, Sound)
RESOURCE_KIND(AudioStream, AudioStream)
RESOURCE_KIND(RenderTexture, RenderTexture)
RESOURCE_KIND(Shader, Shader)
RESOURCE_KIND(Mesh, Mesh)
RESOURCE_KIND(Material, Material)
RESOURCE_KIND(Model, Model)
RESOURCE_KIND(ModelAnimation, ModelAnimation)
RESOURCE_KIND(ModelAnimationArray, ModelAnimationArray)
RESOURCE_KIND(AutomationEventList, AutomationEventList)
RESOURCE_KIND(rlRenderBatch, RenderBatch)
#undef RESOURCE_KIND

// Whether an owner resource (a Model, Font, Material, ...) is still loaded,
// shared by the owner's box and the boxes of its views (MarkBorrowed), so a
// view can tell when its owner has been unloaded.  Reference counted, since
// either side's box may be collected first.
struct OwnerLife {
	bool live = true;
	int refs = 0;
};

struct ResourceHeader {
	ResourceKind kind;
	bool live;			// false once unloaded (or, for a view, once its owner is)
	bool autoUnload;	// unload when collected (see autoUnload)
	bool borrowed;		// a view of a resource something else owns and unloads
	bool soundAlias;	// a Sound from LoadSoundAlias (unloaded differently)
	int generation;		// graphics or audio generation it was loaded under
	OwnerLife* life;		// this resource's own, once it has a view; else null
	OwnerLife* ownerLife;	// for a view: its owner's; else null
	bool orphaned;		// collected while loaded, kept for UnloadAllResources
	ResourceHeader* prev;	// every box that exists, for UnloadAllResources
	ResourceHeader* next;
};

// Mark an owner's life as over (it has been unloaded), so its views lapse.
inline void EndOwnerLife(ResourceHeader* box) {
	if (box->life) box->life->live = false;
}

template<typename T> struct ResourceBox : ResourceHeader {
	T res;
};

// Wrap a freshly allocated box in a handle Value.
Value WrapResourceBox(ResourceHeader* box);

// The box behind a map's `_handle`, if that is a resource handle of the given
// kind (live or not); otherwise null.
ResourceHeader* ResourceBoxOf(Value map, ResourceKind kind);

// The box behind a map's `_handle`, of whatever kind; null if none.
ResourceHeader* AnyResourceBoxOf(Value map);

// The raw `_handle` Value of a map (null if it is not a map, or has none).
Value ResourceHandleOf(Value map);

// The raylib type name of a kind, e.g. "Texture".
const char* ResourceKindName(ResourceKind kind);

// Whether a kind may be flagged for auto-unloading.  For now, only the kinds
// whose ownership is simple: not Model, Mesh, Material and the like, which hand
// their parts to one another.
bool ResourceKindSupportsAutoUnload(ResourceKind kind);

// Mark a map's resource as a view of one that `owner` owns: it can never be
// flagged for auto-unloading, and the map keeps its owner alive (in `_owner`),
// so the owner cannot be auto-unloaded while the view is still in use.  Once
// the owner is unloaded, the view reads as unloaded too, so it can't reach the
// data its owner freed.  `owner` may be null, for a resource raylib itself owns
// (the default font).
void MarkBorrowed(Value map, Value owner);

// Ownership of a map's resource has passed to something else (a texture given
// to a material, which unloads it): stop it ever being auto-unloaded.
void TransferOwnership(Value map);

// Unload the resources queued by the collector.  Does nothing while the script
// is between BeginDrawing and EndDrawing.  Resources from a graphics context or
// audio device that has since been closed are dropped without unloading.
void ProcessPendingUnloads();

// Unload every resource still loaded that nothing else owns, whatever its
// autoUnload flag, as if the script had called each Unload function; its maps
// then read as unloaded.  For tearing down a run (notes/RESTART.md), when no
// VM is left to use them.  Call ResetRLglState and ResetRCoreState first, so
// no render batch or automation event list is still in raylib's hands.
void UnloadAllResources();
void SetDrawingActive(bool active);
void BumpGraphicsGeneration();		// at InitWindow
void BumpAudioGeneration();			// at InitAudioDevice

// Make a handle owning a copy of the given raylib struct.
template<typename T> Value NewResourceHandle(const T& res) {
	ResourceBox<T>* box = new ResourceBox<T>();
	box->kind = ResourceKindOf<T>::kind;
	box->live = true;
	box->res = res;
	return WrapResourceBox(box);
}

// The resource behind a map's `_handle`, or null if the map has none, holds
// some other kind of handle, or has been unloaded.  Writes through the pointer
// are seen by every map sharing the handle.
template<typename T> T* ResourcePtr(Value map) {
	ResourceHeader* box = ResourceBoxOf(map, ResourceKindOf<T>::kind);
	if (box == nullptr || !box->live) return nullptr;
	return &static_cast<ResourceBox<T>*>(box)->res;
}

// For Unload*: copy the resource out and empty its box, so that the caller can
// unload it exactly once.  Returns false, leaving *out alone, if there is no
// live resource to unload.
template<typename T> bool TakeResource(Value map, T* out) {
	ResourceHeader* box = ResourceBoxOf(map, ResourceKindOf<T>::kind);
	if (box == nullptr || !box->live) return false;
	T& res = static_cast<ResourceBox<T>*>(box)->res;
	*out = res;
	res = T{};
	box->live = false;
	EndOwnerLife(box);
	return true;
}

// Keeps one resource handle alive while raylib holds a pointer into its box
// (the active render batch, the active automation event list): the handle is
// a GC root until cleared or replaced.
class PinnedResource {
public:
	void Set(Value map);	// pin map's `_handle`; a non-resource pins nothing
	void Clear();
private:
	Value handle;
};

// Resource allocation counters (for leak detection by MiniScript users)
extern int rcImage;
extern int rcTexture;
extern int rcFont;
extern int rcWave;
extern int rcMusic;
extern int rcSound;
extern int rcAudioStream;
extern int rcRenderTexture;
extern int rcShader;
extern int rcMesh;
extern int rcMaterial;
extern int rcModel;
extern int rcModelAnimation;



// A map key built once per call site.  Lookup(String("r"), ...) makes a String and
// converts it to a Value on every call (and keys of 6+ characters then allocate on
// the GC heap); this caches the Value, rooted so a collection can't free it.
// Use only where the GC already exists (i.e. at run time, not during static init).
#define CACHED_KEY(lit) ([]() -> const Value& { \
	static const Value k = [] { Value v(lit); GCManager::AddRoot(v); return v; }(); \
	return k; }())

