//
//  RCore.cpp
//  raylib-miniscript
//
//  Raylib Core module intrinsics
//

#include "RaylibIntrinsics.h"
#include "RaylibTypes.h"
#include "FileSystem.h"
#include "loadfile.h"
#include "RawData.h"
#include "raylib.h"
#include "rcamera.h"
#include "miniscript.h"
#include "macros.h"
#include "Profiler.h"
#include "FramePacer.h"
#include "Sandbox.h"
#include "InterpModule.h"
#include "JoystickModule.h"
#include "rlgl.h"
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifndef PLATFORM_WEB
#define GLFW_INCLUDE_NONE
#include "GLFW/glfw3.h"
#endif

#ifdef PLATFORM_WEB
#include <emscripten.h>

// Helper: Set window title (web version updates document title and h1)
EM_JS(void, _SetWindowTitle_Web, (const char *title), {
	const _title = UTF8ToString(title);
	document.title = _title;
	document.querySelector("h1").textContent = _title;
});

// Helper: Set window icon (web version updates favicon)
EM_JS(void, _SetWindowIcon_Web, (unsigned char *data, long size), {
	// (Blob copies the data, so the caller may free it.)
	const blob = new Blob([new Uint8Array(HEAP8.buffer, data, size)], {type:"image/png"});
	const reader = new FileReader();
	reader.onloadend = () => {
		let link = document.querySelector('link[rel="icon"]');
		if (link===null) {
			link = document.createElement("link");
			link.setAttribute("rel", "icon");
			document.head.appendChild(link);
		}
		link.href = reader.result;
	};
	reader.readAsDataURL(blob);
});

// Reading the clipboard takes the browser a while (it may ask the user first),
// so: start a read, which returns its id; poll until it is done; then take the
// text, malloc'd, or 0 if there is none or the browser refused.
EM_JS(int, clipboardStartRead, (), {
	const reads = Module.clipboardReads = Module.clipboardReads || {next: 1};
	const id = reads.next++;
	reads[id] = {done: false, text: ""};
	const finish = (text) => { reads[id] = {done: true, text: text}; };
	if (!navigator.clipboard || !navigator.clipboard.readText) {
		console.warn("Reading the clipboard requires HTTPS or localhost");
		finish("");
	} else {
		navigator.clipboard.readText().then(finish, (e) => {
			console.warn(`Could not read the clipboard (${e})`);
			finish("");
		});
	}
	return id;
});
EM_JS(int, clipboardReadDone, (int id), { return Module.clipboardReads[id].done ? 1 : 0; });
EM_JS(char*, clipboardTakeText, (int id), {
	const text = Module.clipboardReads[id].text;
	delete Module.clipboardReads[id];
	if (!text) return 0;
	const size = lengthBytesUTF8(text) + 1;
	const ptr = _malloc(size);
	if (ptr) stringToUTF8(text, ptr, size);
	return ptr;
});
#endif

using namespace MiniScript;

// Size of every Shader's locs table (set in rlgl.h, not included here).
#ifndef RL_MAX_SHADER_LOCATIONS
#define RL_MAX_SHADER_LOCATIONS 32
#endif

static void SyncCamera3DValue(Value cameraValue, Camera3D camera) {
	if (cameraValue.Type() != ValueType::Map) return;
	ValueDict map = cameraValue.GetDict();

	map.SetValue(CACHED_KEY("position"), Vector3ToValue(camera.position));
	map.SetValue(CACHED_KEY("target"), Vector3ToValue(camera.target));
	map.SetValue(CACHED_KEY("up"), Vector3ToValue(camera.up));
	map.SetValue(CACHED_KEY("fovy"), Value(camera.fovy));
	map.SetValue(CACHED_KEY("projection"), Value(camera.projection));

	map.SetValue(CACHED_KEY("positionX"), Value(camera.position.x));
	map.SetValue(CACHED_KEY("positionY"), Value(camera.position.y));
	map.SetValue(CACHED_KEY("positionZ"), Value(camera.position.z));
	map.SetValue(CACHED_KEY("targetX"), Value(camera.target.x));
	map.SetValue(CACHED_KEY("targetY"), Value(camera.target.y));
	map.SetValue(CACHED_KEY("targetZ"), Value(camera.target.z));
	map.SetValue(CACHED_KEY("upX"), Value(camera.up.x));
	map.SetValue(CACHED_KEY("upY"), Value(camera.up.y));
	map.SetValue(CACHED_KEY("upZ"), Value(camera.up.z));
}

#ifdef PLATFORM_WEB
static void PrintWebNotSupported(const char* functionName) {
	TraceLog(LOG_ERROR, "%s: Web not supported.", functionName);
}
#endif

static void SyncShaderValue(Value shaderValue, Shader shader) {
	if (shaderValue.Type() != ValueType::Map) return;
	ValueDict map = shaderValue.GetDict();
	map.SetValue(CACHED_KEY("id"), Value((int)shader.id));
}

static bool GetBytesFromValue(Value value, int requestedSize, std::vector<unsigned char>& scratch,
		const unsigned char** outBytes, int* outSize) {
	if (outBytes == nullptr || outSize == nullptr) return false;

	*outBytes = nullptr;
	*outSize = 0;
	scratch.clear();

	if (value.Type() == ValueType::Map) {
		BinaryData* rawData = ValueToRawData(value);
		if (rawData == nullptr || rawData->bytes == nullptr || rawData->length <= 0) return false;

		*outBytes = rawData->bytes;
		*outSize = rawData->length;
	} else if (value.Type() == ValueType::String) {
		String text = value.ToString();
		int len = text.LengthB();
		if (len <= 0) return false;

		scratch.resize(len);
		memcpy(scratch.data(), text.c_str(), (size_t)len);
		*outBytes = scratch.data();
		*outSize = len;
	} else if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		int count = list.Count();
		if (count <= 0) return false;

		scratch.resize(count);
		for (int n = 0; n < count; n++) {
			int component = list[n].IntValue();
			if (component < 0) component = 0;
			if (component > 255) component = 255;
			scratch[(size_t)n] = (unsigned char)component;
		}

		*outBytes = scratch.data();
		*outSize = count;
	} else {
		return false;
	}

	if (requestedSize > 0 && requestedSize < *outSize) *outSize = requestedSize;
	return *outBytes != nullptr && *outSize > 0;
}

static Value BytesToRawDataValue(const unsigned char* bytes, int length) {
	if (bytes == nullptr || length <= 0) return Value::Null;

	BinaryData* raw = BinaryData::New(length);
	if (raw == nullptr) return Value::Null;
	memcpy(raw->bytes, bytes, (size_t)length);
	return RawDataToValue(raw);
}

static VrDeviceInfo ValueToVrDeviceInfo(Value value) {
	VrDeviceInfo result = {0};
	if (value.Type() != ValueType::Map) return result;

	ValueDict map = value.GetDict();
	result.hResolution = map.Lookup(CACHED_KEY("hResolution"), Value::zero).IntValue();
	result.vResolution = map.Lookup(CACHED_KEY("vResolution"), Value::zero).IntValue();
	result.hScreenSize = map.Lookup(CACHED_KEY("hScreenSize"), Value::zero).FloatValue();
	result.vScreenSize = map.Lookup(CACHED_KEY("vScreenSize"), Value::zero).FloatValue();
	result.eyeToScreenDistance = map.Lookup(CACHED_KEY("eyeToScreenDistance"), Value::zero).FloatValue();
	result.lensSeparationDistance = map.Lookup(CACHED_KEY("lensSeparationDistance"), Value::zero).FloatValue();
	result.interpupillaryDistance = map.Lookup(CACHED_KEY("interpupillaryDistance"), Value::zero).FloatValue();

	Value lensValue = map.Lookup(CACHED_KEY("lensDistortionValues"), Value::Null);
	if (lensValue.Type() == ValueType::List) {
		ValueList lens = lensValue.GetList();
		for (int i = 0; i < 4 && i < lens.Count(); i++) result.lensDistortionValues[i] = lens[i].FloatValue();
	}

	Value chromaValue = map.Lookup(CACHED_KEY("chromaAbCorrection"), Value::Null);
	if (chromaValue.Type() == ValueType::List) {
		ValueList chroma = chromaValue.GetList();
		for (int i = 0; i < 4 && i < chroma.Count(); i++) result.chromaAbCorrection[i] = chroma[i].FloatValue();
	}

	return result;
}

static VrStereoConfig ValueToVrStereoConfig(Value value) {
	VrStereoConfig result{};
	if (value.Type() != ValueType::Map) return result;

	ValueDict map = value.GetDict();

	Value projectionValue = map.Lookup(CACHED_KEY("projection"), Value::Null);
	if (projectionValue.Type() == ValueType::List) {
		ValueList projection = projectionValue.GetList();
		if (projection.Count() > 0) result.projection[0] = ValueToMatrix(projection[0]);
		if (projection.Count() > 1) result.projection[1] = ValueToMatrix(projection[1]);
	}

	Value viewOffsetValue = map.Lookup(CACHED_KEY("viewOffset"), Value::Null);
	if (viewOffsetValue.Type() == ValueType::List) {
		ValueList viewOffset = viewOffsetValue.GetList();
		if (viewOffset.Count() > 0) result.viewOffset[0] = ValueToMatrix(viewOffset[0]);
		if (viewOffset.Count() > 1) result.viewOffset[1] = ValueToMatrix(viewOffset[1]);
	}

	auto ReadFloatPair = [](Value value, float out[2]) {
		if (value.Type() != ValueType::List) return;
		ValueList list = value.GetList();
		if (list.Count() > 0) out[0] = list[0].FloatValue();
		if (list.Count() > 1) out[1] = list[1].FloatValue();
	};

	ReadFloatPair(map.Lookup(CACHED_KEY("leftLensCenter"), Value::Null), result.leftLensCenter);
	ReadFloatPair(map.Lookup(CACHED_KEY("rightLensCenter"), Value::Null), result.rightLensCenter);
	ReadFloatPair(map.Lookup(CACHED_KEY("leftScreenCenter"), Value::Null), result.leftScreenCenter);
	ReadFloatPair(map.Lookup(CACHED_KEY("rightScreenCenter"), Value::Null), result.rightScreenCenter);
	ReadFloatPair(map.Lookup(CACHED_KEY("scale"), Value::Null), result.scale);
	ReadFloatPair(map.Lookup(CACHED_KEY("scaleIn"), Value::Null), result.scaleIn);

	return result;
}

static Value VrStereoConfigToValue(const VrStereoConfig& config) {
	ValueDict map;

	ValueList projection;
	projection.Add(MatrixToValue(config.projection[0]));
	projection.Add(MatrixToValue(config.projection[1]));
	map.SetValue(CACHED_KEY("projection"), DynamicList(projection));

	ValueList viewOffset;
	viewOffset.Add(MatrixToValue(config.viewOffset[0]));
	viewOffset.Add(MatrixToValue(config.viewOffset[1]));
	map.SetValue(CACHED_KEY("viewOffset"), DynamicList(viewOffset));

	ValueList leftLensCenter;
	leftLensCenter.Add(Value(config.leftLensCenter[0]));
	leftLensCenter.Add(Value(config.leftLensCenter[1]));
	map.SetValue(CACHED_KEY("leftLensCenter"), DynamicList(leftLensCenter));

	ValueList rightLensCenter;
	rightLensCenter.Add(Value(config.rightLensCenter[0]));
	rightLensCenter.Add(Value(config.rightLensCenter[1]));
	map.SetValue(CACHED_KEY("rightLensCenter"), DynamicList(rightLensCenter));

	ValueList leftScreenCenter;
	leftScreenCenter.Add(Value(config.leftScreenCenter[0]));
	leftScreenCenter.Add(Value(config.leftScreenCenter[1]));
	map.SetValue(CACHED_KEY("leftScreenCenter"), DynamicList(leftScreenCenter));

	ValueList rightScreenCenter;
	rightScreenCenter.Add(Value(config.rightScreenCenter[0]));
	rightScreenCenter.Add(Value(config.rightScreenCenter[1]));
	map.SetValue(CACHED_KEY("rightScreenCenter"), DynamicList(rightScreenCenter));

	ValueList scale;
	scale.Add(Value(config.scale[0]));
	scale.Add(Value(config.scale[1]));
	map.SetValue(CACHED_KEY("scale"), DynamicList(scale));

	ValueList scaleIn;
	scaleIn.Add(Value(config.scaleIn[0]));
	scaleIn.Add(Value(config.scaleIn[1]));
	map.SetValue(CACHED_KEY("scaleIn"), DynamicList(scaleIn));

	return DynamicMap(map);
}

static AutomationEvent ValueToAutomationEvent(Value value) {
	AutomationEvent result = {0};
	if (value.Type() != ValueType::Map) return result;

	ValueDict map = value.GetDict();
	result.frame = (unsigned int)map.Lookup(CACHED_KEY("frame"), Value::zero).IntValue();
	result.type = (unsigned int)map.Lookup(CACHED_KEY("type"), Value::zero).IntValue();

	Value paramsValue = map.Lookup(CACHED_KEY("params"), Value::Null);
	if (paramsValue.Type() == ValueType::List) {
		ValueList params = paramsValue.GetList();
		for (int i = 0; i < 4 && i < params.Count(); i++) result.params[i] = params[i].IntValue();
	} else {
		result.params[0] = map.Lookup(CACHED_KEY("p0"), Value::zero).IntValue();
		result.params[1] = map.Lookup(CACHED_KEY("p1"), Value::zero).IntValue();
		result.params[2] = map.Lookup(CACHED_KEY("p2"), Value::zero).IntValue();
		result.params[3] = map.Lookup(CACHED_KEY("p3"), Value::zero).IntValue();
	}

	return result;
}

static Value AutomationEventToValue(const AutomationEvent& event) {
	ValueDict map;
	map.SetValue(CACHED_KEY("frame"), Value((double)event.frame));
	map.SetValue(CACHED_KEY("type"), Value((double)event.type));

	ValueList params;
	for (int i = 0; i < 4; i++) params.Add(Value(event.params[i]));
	map.SetValue(CACHED_KEY("params"), DynamicList(params));

	return DynamicMap(map);
}

static AutomationEventList* GetAutomationEventListPtr(Value value) {
	return ResourcePtr<AutomationEventList>(value);
}

// raylib records into the list SetAutomationEventList was given, through a
// pointer into its resource box; this keeps that box alive meanwhile.
bool scriptPollsWindowClose = false;
bool scriptSawWindowClose = false;

// SetConfigFlags made with the window already open, which only happens after a
// restart (a script's InitWindow normally comes after its SetConfigFlags).
// InitWindow applies those that can change at runtime.
static unsigned int pendingConfigFlags = 0;

// The window state flags only a script decides.  A restart clears them, and
// the next run sets them again as it did the first time; the ones the user
// controls -- fullscreen, minimized, maximized, borderless -- stay as they are.
static const unsigned int kScriptWindowFlags = FLAG_WINDOW_RESIZABLE | FLAG_WINDOW_UNDECORATED
	| FLAG_WINDOW_HIDDEN | FLAG_WINDOW_UNFOCUSED | FLAG_WINDOW_TOPMOST | FLAG_WINDOW_ALWAYS_RUN
	| FLAG_WINDOW_MOUSE_PASSTHROUGH | FLAG_VSYNC_HINT;

static void ApplyPendingConfigFlags() {
	unsigned int flags = pendingConfigFlags & kScriptWindowFlags;
	pendingConfigFlags = 0;
#ifndef PLATFORM_WEB
	if (flags != 0) SetWindowState(flags);
#endif
}

static PinnedResource activeAutomationEventList;
static AutomationEventList* activeAutomationEventListPtr = nullptr;
// The script's map for that list (a GC root while set), so the events raylib
// records into the list can be copied into the map's `count` and `events`.
static Value activeAutomationEventListMap;
static bool automationEventRecording = false;

static Value AutomationEventListToValue(const AutomationEventList& list) {
	ValueDict map;
	map.SetValue(CACHED_KEY("_handle"), NewResourceHandle(list));
	map.SetValue(CACHED_KEY("capacity"), Value((double)list.capacity));
	map.SetValue(CACHED_KEY("count"), Value((double)list.count));

	ValueList events;
	for (unsigned int i = 0; i < list.count; i++) events.Add(AutomationEventToValue(list.events[i]));
	map.SetValue(CACHED_KEY("events"), DynamicList(events));

	return DynamicMap(map);
}

// Bring a list map's `capacity`, `count` and `events` up to date with the list
// behind its handle, which raylib appends to while recording.  New events are
// appended to the existing `events` list; it is rebuilt only if it is longer
// than the list (which raylib never shrinks while it is set).
static void SyncAutomationEventListValue(Value listValue) {
	if (listValue.Type() != ValueType::Map) return;
	AutomationEventList* listPtr = GetAutomationEventListPtr(listValue);
	if (listPtr == nullptr) return;

	ValueDict map = listValue.GetDict();
	map.SetValue(CACHED_KEY("capacity"), Value((double)listPtr->capacity));
	map.SetValue(CACHED_KEY("count"), Value((double)listPtr->count));

	Value eventsValue = map.Lookup(CACHED_KEY("events"), Value::Null);
	if (eventsValue.Type() != ValueType::List || eventsValue.GetList().Count() > (int)listPtr->count) {
		ValueList fresh;
		eventsValue = DynamicList(fresh);
		map.SetValue(CACHED_KEY("events"), eventsValue);
	}
	ValueList events = eventsValue.GetList();
	for (unsigned int i = (unsigned int)events.Count(); i < listPtr->count; i++) {
		events.Add(AutomationEventToValue(listPtr->events[i]));
	}
}

// Make listValue (a list map, or null) the list raylib records into.
static void SetActiveAutomationEventList(Value listValue, AutomationEventList* listPtr) {
	// Catch the old list's map up before letting go of it.
	SyncAutomationEventListValue(activeAutomationEventListMap);
	if (!activeAutomationEventListMap.IsNull()) GCManager::RemoveRoot(activeAutomationEventListMap);
	activeAutomationEventListMap = Value::Null;

	SetAutomationEventList(listPtr);
	activeAutomationEventListPtr = listPtr;
	if (listPtr == nullptr) {
		activeAutomationEventList.Clear();
		return;
	}
	activeAutomationEventList.Set(listValue);
	activeAutomationEventListMap = listValue;
	GCManager::AddRoot(activeAutomationEventListMap);
}

static int ShaderUniformComponentCount(int uniformType) {
	switch (uniformType) {
		case SHADER_UNIFORM_VEC2:
		case SHADER_UNIFORM_IVEC2:
		case SHADER_UNIFORM_UIVEC2: return 2;
		case SHADER_UNIFORM_VEC3:
		case SHADER_UNIFORM_IVEC3:
		case SHADER_UNIFORM_UIVEC3: return 3;
		case SHADER_UNIFORM_VEC4:
		case SHADER_UNIFORM_IVEC4:
		case SHADER_UNIFORM_UIVEC4: return 4;
		default: return 1;
	}
}

static bool IsShaderUniformFloatType(int uniformType) {
	return uniformType == SHADER_UNIFORM_FLOAT
		|| uniformType == SHADER_UNIFORM_VEC2
		|| uniformType == SHADER_UNIFORM_VEC3
		|| uniformType == SHADER_UNIFORM_VEC4;
}

static bool IsShaderUniformIntType(int uniformType) {
	return uniformType == SHADER_UNIFORM_INT
		|| uniformType == SHADER_UNIFORM_IVEC2
		|| uniformType == SHADER_UNIFORM_IVEC3
		|| uniformType == SHADER_UNIFORM_IVEC4
		|| uniformType == SHADER_UNIFORM_SAMPLER2D;
}

static bool IsShaderUniformUIntType(int uniformType) {
	return uniformType == SHADER_UNIFORM_UINT
		|| uniformType == SHADER_UNIFORM_UIVEC2
		|| uniformType == SHADER_UNIFORM_UIVEC3
		|| uniformType == SHADER_UNIFORM_UIVEC4;
}

static void FillFloatComponentsFromValue(Value value, float* out, int components) {
	for (int i = 0; i < components; i++) out[i] = 0.0f;

	if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		int n = list.Count();
		if (n > components) n = components;
		for (int i = 0; i < n; i++) out[i] = list[i].FloatValue();
		return;
	}

	if (value.Type() == ValueType::Map) {
		ValueDict map = value.GetDict();
		if (components > 0) out[0] = map.Lookup(CACHED_KEY("x"), map.Lookup(CACHED_KEY("r"), Value::zero)).FloatValue();
		if (components > 1) out[1] = map.Lookup(CACHED_KEY("y"), map.Lookup(CACHED_KEY("g"), Value::zero)).FloatValue();
		if (components > 2) out[2] = map.Lookup(CACHED_KEY("z"), map.Lookup(CACHED_KEY("b"), Value::zero)).FloatValue();
		if (components > 3) out[3] = map.Lookup(CACHED_KEY("w"), map.Lookup(CACHED_KEY("a"), Value::zero)).FloatValue();
		return;
	}

	if (components > 0) out[0] = value.FloatValue();
}

static void FillIntComponentsFromValue(Value value, int* out, int components) {
	for (int i = 0; i < components; i++) out[i] = 0;

	if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		int n = list.Count();
		if (n > components) n = components;
		for (int i = 0; i < n; i++) out[i] = list[i].IntValue();
		return;
	}

	if (value.Type() == ValueType::Map) {
		ValueDict map = value.GetDict();
		if (components > 0) out[0] = map.Lookup(CACHED_KEY("x"), map.Lookup(CACHED_KEY("r"), Value::zero)).IntValue();
		if (components > 1) out[1] = map.Lookup(CACHED_KEY("y"), map.Lookup(CACHED_KEY("g"), Value::zero)).IntValue();
		if (components > 2) out[2] = map.Lookup(CACHED_KEY("z"), map.Lookup(CACHED_KEY("b"), Value::zero)).IntValue();
		if (components > 3) out[3] = map.Lookup(CACHED_KEY("w"), map.Lookup(CACHED_KEY("a"), Value::zero)).IntValue();
		return;
	}

	if (components > 0) out[0] = value.IntValue();
}

static void FillUIntComponentsFromValue(Value value, unsigned int* out, int components) {
	for (int i = 0; i < components; i++) out[i] = 0;

	if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		int n = list.Count();
		if (n > components) n = components;
		for (int i = 0; i < n; i++) {
			int v = list[i].IntValue();
			out[i] = (unsigned int)(v < 0 ? 0 : v);
		}
		return;
	}

	if (value.Type() == ValueType::Map) {
		ValueDict map = value.GetDict();
		if (components > 0) { int v = map.Lookup(CACHED_KEY("x"), map.Lookup(CACHED_KEY("r"), Value::zero)).IntValue(); out[0] = (unsigned int)(v < 0 ? 0 : v); }
		if (components > 1) { int v = map.Lookup(CACHED_KEY("y"), map.Lookup(CACHED_KEY("g"), Value::zero)).IntValue(); out[1] = (unsigned int)(v < 0 ? 0 : v); }
		if (components > 2) { int v = map.Lookup(CACHED_KEY("z"), map.Lookup(CACHED_KEY("b"), Value::zero)).IntValue(); out[2] = (unsigned int)(v < 0 ? 0 : v); }
		if (components > 3) { int v = map.Lookup(CACHED_KEY("w"), map.Lookup(CACHED_KEY("a"), Value::zero)).IntValue(); out[3] = (unsigned int)(v < 0 ? 0 : v); }
		return;
	}

	if (components > 0) {
		int v = value.IntValue();
		out[0] = (unsigned int)(v < 0 ? 0 : v);
	}
}

static void PackFloatUniformData(Value value, int components, int& count, std::vector<float>& out) {
	out.clear();

	if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		bool nested = list.Count() > 0 && (list[0].Type() == ValueType::List || list[0].Type() == ValueType::Map);

		if (nested) {
			for (int n = 0; n < list.Count(); n++) {
				float tmp[4] = {0, 0, 0, 0};
				FillFloatComponentsFromValue(list[n], tmp, components);
				for (int c = 0; c < components; c++) out.push_back(tmp[c]);
			}
			if (count <= 0) count = list.Count();
		} else {
			for (int n = 0; n < list.Count(); n++) out.push_back(list[n].FloatValue());
			if (count <= 0) count = (list.Count() + components - 1) / components;
		}
	} else {
		float tmp[4] = {0, 0, 0, 0};
		FillFloatComponentsFromValue(value, tmp, components);
		for (int c = 0; c < components; c++) out.push_back(tmp[c]);
		if (count <= 0) count = 1;
	}

	if (count <= 0) count = 1;
	int needed = count * components;
	if ((int)out.size() < needed) out.resize(needed, 0.0f);
	if ((int)out.size() > needed) out.resize(needed);
}

static void PackIntUniformData(Value value, int components, int& count, std::vector<int>& out) {
	out.clear();

	if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		bool nested = list.Count() > 0 && (list[0].Type() == ValueType::List || list[0].Type() == ValueType::Map);

		if (nested) {
			for (int n = 0; n < list.Count(); n++) {
				int tmp[4] = {0, 0, 0, 0};
				FillIntComponentsFromValue(list[n], tmp, components);
				for (int c = 0; c < components; c++) out.push_back(tmp[c]);
			}
			if (count <= 0) count = list.Count();
		} else {
			for (int n = 0; n < list.Count(); n++) out.push_back(list[n].IntValue());
			if (count <= 0) count = (list.Count() + components - 1) / components;
		}
	} else {
		int tmp[4] = {0, 0, 0, 0};
		FillIntComponentsFromValue(value, tmp, components);
		for (int c = 0; c < components; c++) out.push_back(tmp[c]);
		if (count <= 0) count = 1;
	}

	if (count <= 0) count = 1;
	int needed = count * components;
	if ((int)out.size() < needed) out.resize(needed, 0);
	if ((int)out.size() > needed) out.resize(needed);
}

static void PackUIntUniformData(Value value, int components, int& count, std::vector<unsigned int>& out) {
	out.clear();

	if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		bool nested = list.Count() > 0 && (list[0].Type() == ValueType::List || list[0].Type() == ValueType::Map);

		if (nested) {
			for (int n = 0; n < list.Count(); n++) {
				unsigned int tmp[4] = {0, 0, 0, 0};
				FillUIntComponentsFromValue(list[n], tmp, components);
				for (int c = 0; c < components; c++) out.push_back(tmp[c]);
			}
			if (count <= 0) count = list.Count();
		} else {
			for (int n = 0; n < list.Count(); n++) {
				int v = list[n].IntValue();
				out.push_back((unsigned int)(v < 0 ? 0 : v));
			}
			if (count <= 0) count = (list.Count() + components - 1) / components;
		}
	} else {
		unsigned int tmp[4] = {0, 0, 0, 0};
		FillUIntComponentsFromValue(value, tmp, components);
		for (int c = 0; c < components; c++) out.push_back(tmp[c]);
		if (count <= 0) count = 1;
	}

	if (count <= 0) count = 1;
	int needed = count * components;
	if ((int)out.size() < needed) out.resize(needed, 0);
	if ((int)out.size() > needed) out.resize(needed);
}

// Make shader source written for desktop GL work on the web build too.  Web
// runs WebGL2 (GLSL ES 3.00), which is nearly the same language as desktop
// GLSL 3.30, but it insists on "#version 300 es" as the very first line and on
// an explicit float precision in fragment shaders.  So on web, a desktop
// "#version 330" (or later, non-"es") directive is replaced by that header;
// anything else passes through unchanged.  On desktop this is a no-op.
// (Also used by rlLoadShader and rlLoadShaderProgram, in RLgl.cpp.)
String AdaptShaderCode(String code) {
#ifdef PLATFORM_WEB
	const char* src = code.c_str();
	// Find the first token, skipping whitespace and comments.
	const char* p = src;
	while (*p) {
		if (isspace((unsigned char)*p)) p++;
		else if (p[0] == '/' && p[1] == '/') { while (*p && *p != '\n') p++; }
		else if (p[0] == '/' && p[1] == '*') {
			const char* end = strstr(p + 2, "*/");
			p = end ? end + 2 : p + strlen(p);
		}
		else break;
	}
	if (strncmp(p, "#version", 8) != 0) return code;
	const char* lineEnd = strchr(p, '\n');
	if (!lineEnd) lineEnd = p + strlen(p);
	int version = 0;
	char profile[16] = "";
	sscanf(p + 8, "%d %15s", &version, profile);
	if (version < 330 || strcmp(profile, "es") == 0) return code;
	// Keep the comments before the directive, and put the precision statements
	// where the directive was, so line numbers in errors are off by just one.
	std::string result = "#version 300 es\n";
	result.append(src, p - src);
	result += "precision highp float; precision highp int;";
	result += lineEnd;
	return String(result.c_str());
#else
	return code;
#endif
}

// Get the bytes for `count` uniforms of the given type from a script value:
// RawData is used as-is; a number, vector map, or (nested) list is packed into
// `storage`.  If count <= 0 it is inferred.  Returns null for an unknown type.
// (Also used by rlSetUniform, in RLgl.cpp.)
const void* PackUniformValue(Value value, int uniformType, int& count, std::vector<unsigned char>& storage) {
	BinaryData* rawData = nullptr;
	if (value.Type() == ValueType::Map) rawData = ValueToRawData(value);
	if (rawData != nullptr && rawData->bytes != nullptr && rawData->length > 0) {
		if (count <= 0) count = 1;
		return rawData->bytes;
	}

	int components = ShaderUniformComponentCount(uniformType);
	if (IsShaderUniformFloatType(uniformType)) {
		std::vector<float> packed;
		PackFloatUniformData(value, components, count, packed);
		storage.assign((unsigned char*)packed.data(), (unsigned char*)(packed.data() + packed.size()));
		return storage.data();
	}
	if (IsShaderUniformIntType(uniformType)) {
		std::vector<int> packed;
		PackIntUniformData(value, components, count, packed);
		storage.assign((unsigned char*)packed.data(), (unsigned char*)(packed.data() + packed.size()));
		return storage.data();
	}
	if (IsShaderUniformUIntType(uniformType)) {
		std::vector<unsigned int> packed;
		PackUIntUniformData(value, components, count, packed);
		storage.assign((unsigned char*)packed.data(), (unsigned char*)(packed.data() + packed.size()));
		return storage.data();
	}
	return nullptr;
}

struct RaylibCallbackBridgeState {
	Interpreter interpreter;
	Value traceLogCallback = Value::Null;
	Value loadFileDataCallback = Value::Null;
	Value saveFileDataCallback = Value::Null;
	Value loadFileTextCallback = Value::Null;
	Value saveFileTextCallback = Value::Null;
	bool invokingTraceLogCallback = false;
};

static RaylibCallbackBridgeState g_callbackBridgeState;

void ResetRaylibCallbackBridge() {
	// The load callbacks belong to the host (loadfile.cpp); a script's are
	// chained behind them, so removing the script's leaves the host's in place.
	SetScriptLoadFileDataHook(nullptr);
	SetScriptLoadFileTextHook(nullptr);
#ifndef PLATFORM_WEB
	SetSaveFileDataCallback(nullptr);
	SetSaveFileTextCallback(nullptr);
	SetTraceLogCallback(nullptr);
#endif
	g_callbackBridgeState.interpreter = Interpreter();
	g_callbackBridgeState.traceLogCallback = Value::Null;
	g_callbackBridgeState.loadFileDataCallback = Value::Null;
	g_callbackBridgeState.saveFileDataCallback = Value::Null;
	g_callbackBridgeState.loadFileTextCallback = Value::Null;
	g_callbackBridgeState.saveFileTextCallback = Value::Null;
	g_callbackBridgeState.invokingTraceLogCallback = false;
}

void ResetRCoreState() {
	ResetRaylibCallbackBridge();
	scriptPollsWindowClose = false;
	scriptSawWindowClose = false;
	pendingConfigFlags = 0;
	if (automationEventRecording) StopAutomationEventRecording();
	automationEventRecording = false;
	SetActiveAutomationEventList(Value::Null, nullptr);
}

void CloseOpenFrame() {
	if (!IsWindowReady()) return;
	// Whatever the script had open, in the order it would have closed it.
	// EndTextureMode also resets the viewport and both matrices, which undoes
	// a 2D or 3D camera (and a script's own rlPushMatrix) as well.
	rlDrawRenderBatchActive();
	EndScissorMode();
	EndShaderMode();
	EndBlendMode();
	EndTextureMode();
	rlDisableDepthTest();
	rlEnableBackfaceCulling();
	rlDisableWireMode();
	rlDisablePointMode();
	rlSetLineWidth(1.0f);
	rlEnableColorBlend();
	SetDrawingActive(false);
}

#ifdef PLATFORM_WEB
static FramePacer framePacer;

static double PacerTime() { return emscripten_get_now() / 1000.0; }

bool StartWebTick() { return framePacer.StartTick(PacerTime()); }
#endif

void SetFrameRateTarget(int fps) {
#ifdef PLATFORM_WEB
	// raylib itself is left with no target, so that EndDrawing doesn't wait.
	framePacer.SetTargetFPS(fps);
#else
	SetTargetFPS(fps);
#endif
}

void ResetRaylibSettings() {
	SetFrameRateTarget(kDefaultTargetFPS);
	SetExitKey(KEY_ESCAPE);
	SetTraceLogLevel(LOG_INFO);
	SetShapesTexture(Texture2D{}, Rectangle{});
	SetTextLineSpacing(2);
	SetGesturesEnabled(0x3FF);	// all of them, raylib's default
	if (IsAudioDeviceReady()) {
		SetMasterVolume(1.0f);
		SetAudioStreamBufferSizeDefault(0);
	}
	if (IsWindowReady()) {
		// EnableCursor moves the mouse to the center, so only if it is needed.
		if (IsCursorHidden()) EnableCursor();
		SetMouseCursor(MOUSE_CURSOR_DEFAULT);
		SetMouseOffset(0, 0);
		SetMouseScale(1.0f, 1.0f);
#ifndef PLATFORM_WEB
		ClearWindowState(kScriptWindowFlags);
		SetWindowOpacity(1.0f);
#if !defined(__APPLE__)	// macOS windows have no icon; GLFW only complains
		SetWindowIcon(Image{});		// no data: the default icon
#endif
		SetWindowMinSize(0, 0);
		SetWindowMaxSize(0, 0);
#endif
	}
}

static bool IsFunctionOrNull(Value callback) {
	return callback.IsNull() || callback.Type() == ValueType::Function;
}

static bool InvokeMiniScriptCallback(Value callback, ValueList args, Value* outResult) {
	if (outResult != nullptr) *outResult = Value::Null;
	if (callback.Type() != ValueType::Function) return false;
	if (IsNull(g_callbackBridgeState.interpreter)) return false;

	// Synchronously call the MiniScript funcref with `args` and run it to
	// completion, re-entrantly from inside this C callback.  MS2's
	// Interpreter::RunFunction (-> VM::RunFunction) pushes a frame for the
	// callee above the active native frame and drives the VM until it returns,
	// then restores the interrupted outer execution state.  If the callback
	// raises a runtime error, RunFunction surfaces it on the outer run (which
	// then stops and reports it); we still return true here, having handled the
	// call, so raylib does not also run its C fallback path.
	// Whatever VM the callback belongs to, it is not the trusted interpreter's
	// slice -- even if raylib happens to call back while that slice is running.
	sandbox::TrustScope untrusted(false);
	Value result = g_callbackBridgeState.interpreter.RunFunction(callback, args);
	if (outResult != nullptr) *outResult = result;
	return true;
}

static unsigned char* MiniScriptLoadFileDataBridge(const char* fileName, int* dataSize) {
	if (dataSize != nullptr) *dataSize = 0;

	ValueList args;
	args.Add(Value(String(fileName == nullptr ? "" : fileName)));

	Value callbackResult;
	if (!InvokeMiniScriptCallback(g_callbackBridgeState.loadFileDataCallback, args, &callbackResult)) return nullptr;

	std::vector<unsigned char> scratch;
	const unsigned char* bytes = nullptr;
	int byteCount = 0;
	if (!GetBytesFromValue(callbackResult, 0, scratch, &bytes, &byteCount)) return nullptr;

	unsigned char* result = (unsigned char*)MemAlloc((unsigned int)byteCount);
	if (result == nullptr) return nullptr;

	memcpy(result, bytes, (size_t)byteCount);
	if (dataSize != nullptr) *dataSize = byteCount;
	return result;
}

static bool MiniScriptSaveFileDataBridge(const char* fileName, const void* data, int dataSize) {
	ValueList args;
	args.Add(Value(String(fileName == nullptr ? "" : fileName)));
	args.Add(BytesToRawDataValue((const unsigned char*)data, dataSize));
	args.Add(Value(dataSize));

	Value callbackResult;
	if (!InvokeMiniScriptCallback(g_callbackBridgeState.saveFileDataCallback, args, &callbackResult)) return false;
	return callbackResult.BoolValue();
}

static char* MiniScriptLoadFileTextBridge(const char* fileName) {
	ValueList args;
	args.Add(Value(String(fileName == nullptr ? "" : fileName)));

	Value callbackResult;
	if (!InvokeMiniScriptCallback(g_callbackBridgeState.loadFileTextCallback, args, &callbackResult)) return nullptr;
	if (callbackResult.IsNull()) return nullptr;

	String text = callbackResult.ToString();
	size_t size = text.LengthB() + 1;
	char* result = (char*)MemAlloc((unsigned int)size);
	if (result == nullptr) return nullptr;

	memcpy(result, text.c_str(), size);
	return result;
}

static bool MiniScriptSaveFileTextBridge(const char* fileName, const char* text) {
	ValueList args;
	args.Add(Value(String(fileName == nullptr ? "" : fileName)));
	args.Add(Value(String(text == nullptr ? "" : text)));

	Value callbackResult;
	if (!InvokeMiniScriptCallback(g_callbackBridgeState.saveFileTextCallback, args, &callbackResult)) return false;
	return callbackResult.BoolValue();
}

static void MiniScriptTraceLogBridge(int logLevel, const char* text, va_list args) {
	if (g_callbackBridgeState.invokingTraceLogCallback) return;

	std::string message;
	if (text != nullptr) {
		char stackBuffer[2048];
		va_list argsCopy;
		va_copy(argsCopy, args);
		int written = vsnprintf(stackBuffer, sizeof(stackBuffer), text, argsCopy);
		va_end(argsCopy);
		if (written >= 0 && (size_t)written < sizeof(stackBuffer)) {
			message = stackBuffer;
		} else if (written >= 0) {
			std::vector<char> dynamicBuffer((size_t)written + 1);
			va_list argsCopy2;
			va_copy(argsCopy2, args);
			vsnprintf(dynamicBuffer.data(), dynamicBuffer.size(), text, argsCopy2);
			va_end(argsCopy2);
			message = dynamicBuffer.data();
		}
	}

	// raylib's messages name the files it touches by the paths it was given,
	// which are real host paths (or fs's marked paths).  Once sandboxed, none
	// of those may reach script, so the messages go to stderr instead -- the
	// same place fs logs its rejections.
	// (The latch, not IsSandboxed: a message raised during the trusted
	// interpreter's slice must not run a script callback either.)
	if (fs::IsLatched()) {
		fprintf(stderr, "[raylib:%d] %s\n", logLevel, message.c_str());
		return;
	}

	// Before the latch, the only host-side token worth tidying is a marked
	// path: show the script the virtual path it asked for.
	for (size_t pos = message.find("/\x01vfs/"); pos != std::string::npos; pos = message.find("/\x01vfs/", pos)) {
		message.erase(pos, 5);
	}

	ValueList argsList;
	argsList.Add(Value(logLevel));
	argsList.Add(Value(String(message.c_str())));

	g_callbackBridgeState.invokingTraceLogCallback = true;
	Value ignored;
	bool ok = InvokeMiniScriptCallback(g_callbackBridgeState.traceLogCallback, argsList, &ignored);
	g_callbackBridgeState.invokingTraceLogCallback = false;

	if (!ok) fprintf(stderr, "[raylib:%d] %s\n", logLevel, message.c_str());
}

//--------------------------------------------------------------------------------
// File* functions on disks with no real file
//--------------------------------------------------------------------------------
//
// raylib's File*/Directory* functions stat, rename and remove real files, so a
// path on a disk with no real file (a zip disk) cannot be handed to them -- not
// even as fs's marked path.  These do the same jobs through fs instead.  Each is
// reached only when fs::HostPath (or HostPathForWrite) has already declined, so
// raylib's own behavior on real files is untouched.

// Info for a path on a disk with no real file; false otherwise, or if absent.
static bool VirtualFileInfo(Value path, fs::FileInfo& info) {
	fs::Resolved r;
	if (!fs::VirtualOnly(path.ToString(), r)) return false;
	return fs::GetInfo(r.virtualPath, info);
}

// Create a virtual directory and any missing parents, as raylib's
// MakeDirectory does.  Returns 0 on success, like raylib.
static int VirtualMakeDirs(const String& virtualPath) {
	bool isDir = false;
	if (fs::Exists(virtualPath, isDir)) return isDir ? 0 : -1;
	String parent = fs::StripFileName(virtualPath);
	if (parent != virtualPath && !parent.empty() && VirtualMakeDirs(parent) != 0) return -1;
	return fs::MakeDir(virtualPath).empty() ? 0 : -1;
}

// Both ends of a rename/copy/move, when at least one has no real file.  The
// destination (and, for a move, the source) must be on a writable disk.
static bool VirtualPair(Value src, Value dst, bool srcWritable, fs::Resolved& rs, fs::Resolved& rd) {
	if (!fs::Resolve(src.ToString(), rs) || !fs::Resolve(dst.ToString(), rd)) return false;
	if (!rd.backend->IsWritable() || (srcWritable && !rs.backend->IsWritable())) return false;
	bool isDir = false;
	return fs::Exists(rs.virtualPath, isDir) && !isDir;
}

//--------------------------------------------------------------------------------
// The trusted interpreter's frame
//--------------------------------------------------------------------------------
//
// The trusted interpreter (Interp.createTrusted) draws last, just before the
// frame is presented, so nothing a sandboxed program draws can cover it.  This
// is done here, under EndDrawing, rather than from any frame loop, because a
// program can call EndDrawing itself; and all the frame's rendering state is
// put back to BeginDrawing's first, because a program could otherwise leave a
// render texture bound (and read the trusted interpreter's drawing back out of
// it), a 2D camera that moves it off screen, a shader that disguises it, or a
// color mask that hides it.

static void ResetDrawStateForTrusted() {
	rlDrawRenderBatchActive();       // the program's drawing goes out as it was
	EndShaderMode();
	EndBlendMode();
	rlEnableColorBlend();
	rlColorMask(true, true, true, true);
	EndScissorMode();
	rlDisableWireMode();
	rlDisablePointMode();
	rlSetLineWidth(1.0f);
	rlDisableDepthTest();
	rlEnableDepthMask();
	rlEnableBackfaceCulling();
	// Back to the screen's framebuffer, with its viewport, projection and
	// modelview -- harmless when no texture mode is active.
	EndTextureMode();
}

void EndFrame() {
	if (TrustedSliceInProgress()) return;
	if (TrustedWantsSlice()) {
		ResetDrawStateForTrusted();
		StepTrustedInterpreter();
		rlDrawRenderBatchActive();
	} else if (HasTrustedInterpreter()) {
		StepTrustedInterpreter();   // nothing to run; clears a stale env.modal
	}
#ifdef PLATFORM_WEB
	double wait = framePacer.WaitBeforeFrameEnd(PacerTime());
	if (wait > 0) WaitTime(wait);
	framePacer.FrameEnded(PacerTime());
#endif
	EndDrawing();
	UpdateJoysticks();   // EndDrawing polled raylib's input; the joystick module's too
}

//--------------------------------------------------------------------------------
// Guards for the trusted interpreter
//--------------------------------------------------------------------------------
//
// Applied to the finished raylib module by AddTrustedInterpreterGuards, by
// wrapping each binding's native code rather than editing every lambda, so the
// whole list is in one place.  All of them are inert unless the host created a
// trusted interpreter.

// While the trusted interpreter is modal, input belongs to it.  Every other VM
// sees nothing pressed, nothing typed, and nothing moved -- and in particular
// does not drain GetKeyPressed / GetCharPressed, which would swallow the
// dialog's keystrokes.  Pointer *position* is left alone: it is not consumed,
// and a program that cannot click cannot do anything with it.
//
// Also blocked while modal: moving, hiding or rescaling the pointer, which
// would disrupt the dialog, and reading the screen back, which would capture
// whatever the dialog is showing (it may show host paths to the user).
enum class Neutral { False, True, Zero, ZeroVector, EmptyList, Null };

static Value NeutralValue(Neutral n) {
	switch (n) {
		case Neutral::False: return Value::zero;
		case Neutral::True: return Value::one;
		case Neutral::Zero: return Value::zero;
		case Neutral::ZeroVector: {
			ValueDict v;
			v.SetValue(CACHED_KEY("x"), Value::zero);
			v.SetValue(CACHED_KEY("y"), Value::zero);
			return DynamicMap(v);
		}
		case Neutral::EmptyList: return Value::make_list(0);
		case Neutral::Null: break;
	}
	return Value::Null;
}

static void WrapBinding(ValueDict& raylibModule, const char* name,
		std::function<bool()> blocked, Neutral neutral, const char* logWhat) {
	Value f = raylibModule.Lookup(Value(name), Value::Null);
	if (f.Type() != ValueType::Function) {
		fprintf(stderr, "AddTrustedInterpreterGuards: no binding %s\n", name);
		return;
	}
	FuncDef def = f.FunctionDef();
	NativeCallbackDelegate original = def.NativeCallback();
	def.set_NativeCallback([original, blocked, neutral, logWhat](Context context, IntrinsicResult partialResult) {
		if (partialResult.Done() && blocked()) {
			if (logWhat != nullptr) fprintf(stderr, "[sandbox] refused %s: a trusted interpreter is protected\n", logWhat);
			return IntrinsicResult(NeutralValue(neutral));
		}
		return original(context, partialResult);
	});
}

void AddTrustedInterpreterGuards(ValueDict& raylibModule) {
	auto modal = []() { return sandbox::InputBlocked(); };
	struct { const char* name; Neutral neutral; } inputs[] = {
		{"IsKeyPressed", Neutral::False}, {"IsKeyPressedRepeat", Neutral::False},
		{"IsKeyDown", Neutral::False}, {"IsKeyReleased", Neutral::False},
		{"IsKeyUp", Neutral::True},
		{"GetKeyPressed", Neutral::Zero}, {"GetCharPressed", Neutral::Zero},
		{"IsGamepadButtonPressed", Neutral::False}, {"IsGamepadButtonDown", Neutral::False},
		{"IsGamepadButtonReleased", Neutral::False}, {"IsGamepadButtonUp", Neutral::True},
		{"GetGamepadButtonPressed", Neutral::Zero}, {"GetGamepadAxisMovement", Neutral::Zero},
		{"IsMouseButtonPressed", Neutral::False}, {"IsMouseButtonDown", Neutral::False},
		{"IsMouseButtonReleased", Neutral::False}, {"IsMouseButtonUp", Neutral::True},
		{"GetMouseDelta", Neutral::ZeroVector}, {"GetMouseWheelMove", Neutral::Zero},
		{"GetMouseWheelMoveV", Neutral::ZeroVector},
		{"GetTouchPointCount", Neutral::Zero},
		{"IsGestureDetected", Neutral::False}, {"GetGestureDetected", Neutral::Zero},
		{"GetGestureHoldDuration", Neutral::Zero}, {"GetGestureDragVector", Neutral::ZeroVector},
		{"GetGestureDragAngle", Neutral::Zero}, {"GetGesturePinchVector", Neutral::ZeroVector},
		{"GetGesturePinchAngle", Neutral::Zero},
		{"IsFileDropped", Neutral::False}, {"LoadDroppedFiles", Neutral::EmptyList},
		{"SetMousePosition", Neutral::Null}, {"SetMouseOffset", Neutral::Null},
		{"SetMouseScale", Neutral::Null}, {"DisableCursor", Neutral::Null},
		{"HideCursor", Neutral::Null},
		{"TakeScreenshot", Neutral::Null}, {"LoadImageFromScreen", Neutral::Null},
		{"rlReadScreenPixels", Neutral::Null},
	};
	for (auto& in : inputs) WrapBinding(raylibModule, in.name, modal, in.neutral, nullptr);

	// Refused outright once latched (to all but the trusted interpreter),
	// whenever there is one -- modal or not:
	// - PlayAutomationEvent injects input events, and the trusted
	//   interpreter's UI reads the same input state, so a program could
	//   drive it: open it, browse, and mount a folder of its own choosing.
	// - SwapScreenBuffer presents a frame without going through EndDrawing,
	//   so without the trusted interpreter on top: a program could show a
	//   disguise most of the time while the real dialog took the clicks.
	// - PollInputEvents mid-frame advances the input state, so the trusted
	//   interpreter would miss presses.
	auto protectedTrusted = []() { return sandbox::IsRestricted() && sandbox::HasTrusted(); };
	WrapBinding(raylibModule, "PlayAutomationEvent", protectedTrusted, Neutral::Null, "PlayAutomationEvent");
	WrapBinding(raylibModule, "SwapScreenBuffer", protectedTrusted, Neutral::Null, "SwapScreenBuffer");
	WrapBinding(raylibModule, "PollInputEvents", protectedTrusted, Neutral::Null, "PollInputEvents");
}

void AddRCoreMethods(ValueDict& raylibModule) {
	Intrinsic i;

	// Drawing-related functions

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		// The trusted interpreter draws inside a frame someone else began; see
		// EndFrame.
		if (TrustedSliceInProgress()) return IntrinsicResult::Null;
		BeginDrawing();
		SetDrawingActive(true);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("BeginDrawing", WithNote(i,
		"Begin canvas (framebuffer) drawing"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		// Inside the trusted interpreter's slice the frame is not its to end:
		// the EndFrame that is running it presents the frame when it returns.
		if (TrustedSliceInProgress()) return IntrinsicResult::Null;
		{
			// EndDrawing also waits out the frame for SetTargetFPS; in profile
			// mode, charge that to this call rather than to the code after it.
			profiler::TimedScope timed("raylib.EndDrawing");
			EndFrame();
		}
		// The batch is flushed, so nothing refers to a collected resource now:
		// the best moment to unload any the collector has queued.
		SetDrawingActive(false);
		ProcessPendingUnloads();
		// EndDrawing is where raylib records input events into the active list.
		if (automationEventRecording) SyncAutomationEventListValue(activeAutomationEventListMap);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("EndDrawing", WithNote(i,
		"End canvas (framebuffer) drawing and swap buffers (double buffering)"));

	i = Intrinsic::Create("");
	i.AddParam("color", ColorToValue(BLACK));
	i.set_Code(INTRINSIC_LAMBDA {
		Value colorVal = context.GetArg(0);
		Color color = ValueToColor(colorVal);
		ClearBackground(color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("ClearBackground", WithNote(i,
		"Clear background (framebuffer) to color (default BLACK)"));

	// 3D camera and projection functions

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		Camera3D camera = ValueToCamera3D(context.GetArg(0));
		profiler::TimedScope timed("raylib.BeginMode3D");
		BeginMode3D(camera);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("BeginMode3D", WithNote(i,
		"Begin 3D mode with a custom camera (Camera3D map)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		profiler::TimedScope timed("raylib.EndMode3D");
		EndMode3D();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("EndMode3D", WithNote(i,
		"End 3D mode and return to default 2D orthographic mode"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		Vector2 position = ValueToVector2(context.GetArg(0));
		Camera3D camera = ValueToCamera3D(context.GetArg(1));
		Ray ray = GetScreenToWorldRay(position, camera);
		return IntrinsicResult(RayToValue(ray));
	});
	raylibModule.SetValue("GetScreenToWorldRay", WithNote(i,
		"Get a ray trace from a screen position (e.g. mouse)"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("camera");
	i.AddParam("width", Value::zero);
	i.AddParam("height", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Vector2 position = ValueToVector2(context.GetArg(0));
		Camera3D camera = ValueToCamera3D(context.GetArg(1));
		int width = context.GetArg(2).IntValue();
		int height = context.GetArg(3).IntValue();
		if (width <= 0) width = GetScreenWidth();
		if (height <= 0) height = GetScreenHeight();
		Ray ray = GetScreenToWorldRayEx(position, camera, width, height);
		return IntrinsicResult(RayToValue(ray));
	});
	raylibModule.SetValue("GetScreenToWorldRayEx", WithNote(i,
		"Get a ray trace from a screen position (e.g. mouse) within a viewport of the given width "
		"and height (0 means the screen width/height)"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 position = ValueToVector3(context.GetArg(0));
		Camera3D camera = ValueToCamera3D(context.GetArg(1));
		Vector2 result = GetWorldToScreen(position, camera);
		return IntrinsicResult(Vector2ToValue(result));
	});
	raylibModule.SetValue("GetWorldToScreen", WithNote(i,
		"Get screen space position from a 3D world space position"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("camera");
	i.AddParam("width", Value::zero);
	i.AddParam("height", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 position = ValueToVector3(context.GetArg(0));
		Camera3D camera = ValueToCamera3D(context.GetArg(1));
		int width = context.GetArg(2).IntValue();
		int height = context.GetArg(3).IntValue();
		if (width <= 0) width = GetScreenWidth();
		if (height <= 0) height = GetScreenHeight();
		Vector2 result = GetWorldToScreenEx(position, camera, width, height);
		return IntrinsicResult(Vector2ToValue(result));
	});
	raylibModule.SetValue("GetWorldToScreenEx", WithNote(i,
		"Get screen space position for a 3D world space position, within a viewport of the given "
		"width and height (0 means the screen width/height); useful for texture drawing"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		Camera3D camera = ValueToCamera3D(context.GetArg(0));
		return IntrinsicResult(MatrixToValue(GetCameraMatrix(camera)));
	});
	raylibModule.SetValue("GetCameraMatrix", WithNote(i,
		"Get transform matrix for camera"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("mode", Value(CAMERA_CUSTOM));
	i.set_Code(INTRINSIC_LAMBDA {
		Value cameraValue = context.GetArg(0);
		Camera3D camera = ValueToCamera3D(cameraValue);
		int mode = context.GetArg(1).IntValue();
		UpdateCamera((Camera*)&camera, mode);
		SyncCamera3DValue(cameraValue, camera);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UpdateCamera", WithNote(i,
		"Update camera position for the selected mode: CAMERA_FREE, CAMERA_FIRST_PERSON, "
		"CAMERA_THIRD_PERSON, CAMERA_ORBITAL or CAMERA_CUSTOM (default). Updates the camera map "
		"in place"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("movement", Vector3ToValue(Vector3{0, 0, 0}));
	i.AddParam("rotation", Vector3ToValue(Vector3{0, 0, 0}));
	i.AddParam("zoom", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Value cameraValue = context.GetArg(0);
		Camera3D camera = ValueToCamera3D(cameraValue);
		Vector3 movement = ValueToVector3(context.GetArg(1));
		Vector3 rotation = ValueToVector3(context.GetArg(2));
		float zoom = context.GetArg(3).FloatValue();
		UpdateCameraPro((Camera*)&camera, movement, rotation, zoom);
		SyncCamera3DValue(cameraValue, camera);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UpdateCameraPro", WithNote(i,
		"Update camera by the given movement and rotation (Vector3s) and zoom, all provided by the "
		"caller. Updates the camera map in place"));

	// rcamera: camera vectors, movement and rotation.  Functions that modify
	// the camera update the given camera map in place.

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		Camera3D camera = ValueToCamera3D(context.GetArg(0));
		return IntrinsicResult(Vector3ToValue(GetCameraForward(&camera)));
	});
	raylibModule.SetValue("GetCameraForward", WithNote(i,
		"Returns the camera's forward vector (normalized)"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		Camera3D camera = ValueToCamera3D(context.GetArg(0));
		return IntrinsicResult(Vector3ToValue(GetCameraUp(&camera)));
	});
	raylibModule.SetValue("GetCameraUp", WithNote(i,
		"Returns the camera's up vector (normalized). Note: the up vector might not be "
		"perpendicular to the forward vector"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		Camera3D camera = ValueToCamera3D(context.GetArg(0));
		return IntrinsicResult(Vector3ToValue(GetCameraRight(&camera)));
	});
	raylibModule.SetValue("GetCameraRight", WithNote(i,
		"Returns the camera's right vector (normalized)"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("distance");
	i.AddParam("moveInWorldPlane", Value::one);
	i.set_Code(INTRINSIC_LAMBDA {
		Value cameraValue = context.GetArg(0);
		Camera3D camera = ValueToCamera3D(cameraValue);
		float distance = context.GetArg(1).FloatValue();
		bool moveInWorldPlane = context.GetArg(2).IntValue() != 0;
		CameraMoveForward(&camera, distance, moveInWorldPlane);
		SyncCamera3DValue(cameraValue, camera);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("CameraMoveForward", WithNote(i,
		"Moves the camera in its forward direction (in the world plane if moveInWorldPlane is "
		"true). Updates the camera map in place"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("distance");
	i.set_Code(INTRINSIC_LAMBDA {
		Value cameraValue = context.GetArg(0);
		Camera3D camera = ValueToCamera3D(cameraValue);
		float distance = context.GetArg(1).FloatValue();
		CameraMoveUp(&camera, distance);
		SyncCamera3DValue(cameraValue, camera);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("CameraMoveUp", WithNote(i,
		"Moves the camera in its up direction. Updates the camera map in place"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("distance");
	i.AddParam("moveInWorldPlane", Value::one);
	i.set_Code(INTRINSIC_LAMBDA {
		Value cameraValue = context.GetArg(0);
		Camera3D camera = ValueToCamera3D(cameraValue);
		float distance = context.GetArg(1).FloatValue();
		bool moveInWorldPlane = context.GetArg(2).IntValue() != 0;
		CameraMoveRight(&camera, distance, moveInWorldPlane);
		SyncCamera3DValue(cameraValue, camera);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("CameraMoveRight", WithNote(i,
		"Moves the camera in its current right direction (in the world plane if moveInWorldPlane "
		"is true). Updates the camera map in place"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("delta");
	i.set_Code(INTRINSIC_LAMBDA {
		Value cameraValue = context.GetArg(0);
		Camera3D camera = ValueToCamera3D(cameraValue);
		float delta = context.GetArg(1).FloatValue();
		CameraMoveToTarget(&camera, delta);
		SyncCamera3DValue(cameraValue, camera);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("CameraMoveToTarget", WithNote(i,
		"Moves the camera position closer to/farther from the camera target. Updates the camera "
		"map in place"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("angle");
	i.AddParam("rotateAroundTarget", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Value cameraValue = context.GetArg(0);
		Camera3D camera = ValueToCamera3D(cameraValue);
		float angle = context.GetArg(1).FloatValue();
		bool rotateAroundTarget = context.GetArg(2).IntValue() != 0;
		CameraYaw(&camera, angle, rotateAroundTarget);
		SyncCamera3DValue(cameraValue, camera);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("CameraYaw", WithNote(i,
		"Rotates the camera around its up vector. Yaw is \"looking left and right\". If "
		"rotateAroundTarget is false, the camera rotates around its position. Angle is in "
		"radians. Updates the camera map in place"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("angle");
	i.AddParam("lockView", Value::one);
	i.AddParam("rotateAroundTarget", Value::zero);
	i.AddParam("rotateUp", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Value cameraValue = context.GetArg(0);
		Camera3D camera = ValueToCamera3D(cameraValue);
		float angle = context.GetArg(1).FloatValue();
		bool lockView = context.GetArg(2).IntValue() != 0;
		bool rotateAroundTarget = context.GetArg(3).IntValue() != 0;
		bool rotateUp = context.GetArg(4).IntValue() != 0;
		CameraPitch(&camera, angle, lockView, rotateAroundTarget, rotateUp);
		SyncCamera3DValue(cameraValue, camera);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("CameraPitch", WithNote(i,
		"Rotates the camera around its right vector; pitch is \"looking up and down\". lockView "
		"prevents camera overrotation (aka \"somersaults\"); rotateAroundTarget defines if "
		"rotation is around target or around its position; rotateUp rotates the up direction as "
		"well (typically only useful in CAMERA_FREE). Angle is in radians. Updates the camera map "
		"in place"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("angle");
	i.set_Code(INTRINSIC_LAMBDA {
		Value cameraValue = context.GetArg(0);
		Camera3D camera = ValueToCamera3D(cameraValue);
		float angle = context.GetArg(1).FloatValue();
		CameraRoll(&camera, angle);
		SyncCamera3DValue(cameraValue, camera);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("CameraRoll", WithNote(i,
		"Rotates the camera around its forward vector. Roll is \"turning your head sideways to the "
		"left or right\". Angle is in radians. Updates the camera map in place"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		Camera3D camera = ValueToCamera3D(context.GetArg(0));
		return IntrinsicResult(MatrixToValue(GetCameraViewMatrix(&camera)));
	});
	raylibModule.SetValue("GetCameraViewMatrix", WithNote(i,
		"Returns the camera view matrix"));

	// aspect <= 0 means use the screen's aspect ratio
	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("aspect", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Camera3D camera = ValueToCamera3D(context.GetArg(0));
		float aspect = context.GetArg(1).FloatValue();
		if (aspect <= 0) aspect = (float)GetScreenWidth() / (float)GetScreenHeight();
		return IntrinsicResult(MatrixToValue(GetCameraProjectionMatrix(&camera, aspect)));
	});
	raylibModule.SetValue("GetCameraProjectionMatrix", WithNote(i,
		"Returns the camera projection matrix for the given aspect ratio (0 means the screen's "
		"aspect ratio)"));

	// Shader functions

	i = Intrinsic::Create("");
	i.AddParam("vsFileName", String());
	i.AddParam("fsFileName", String());
	i.set_Code(INTRINSIC_LAMBDA {
		// Either name may be empty, meaning "use raylib's default shader"; only
		// the ones actually given are resolved.
		String vsArg = context.GetArg(0).ToString();
		String fsArg = context.GetArg(1).ToString();
		String vsFileName, fsFileName;
		if (vsArg.LengthB() > 0 && !fs::LoaderPath(vsArg, vsFileName)) return IntrinsicResult::Null;
		if (fsArg.LengthB() > 0 && !fs::LoaderPath(fsArg, fsFileName)) return IntrinsicResult::Null;
#ifdef PLATFORM_WEB
		// Load the text ourselves, so it can go through AdaptShaderCode.
		String vsCode, fsCode;
		if (vsFileName.LengthB() > 0) {
			char* text = LoadFileText(vsFileName.c_str());
			if (!text) return IntrinsicResult::Null;
			vsCode = AdaptShaderCode(String(text));
			UnloadFileText(text);
		}
		if (fsFileName.LengthB() > 0) {
			char* text = LoadFileText(fsFileName.c_str());
			if (!text) return IntrinsicResult::Null;
			fsCode = AdaptShaderCode(String(text));
			UnloadFileText(text);
		}
		const char* vsPtr = vsCode.LengthB() > 0 ? vsCode.c_str() : nullptr;
		const char* fsPtr = fsCode.LengthB() > 0 ? fsCode.c_str() : nullptr;
		Shader shader = LoadShaderFromMemory(vsPtr, fsPtr);
#else
		const char* vsPtr = vsFileName.LengthB() > 0 ? vsFileName.c_str() : nullptr;
		const char* fsPtr = fsFileName.LengthB() > 0 ? fsFileName.c_str() : nullptr;
		Shader shader = LoadShader(vsPtr, fsPtr);
#endif
		if (!IsShaderValid(shader)) return IntrinsicResult::Null;
		rcShader++;
		return IntrinsicResult(ShaderToValue(shader));
	});
	raylibModule.SetValue("LoadShader", WithNote(i,
		"Load shader from files and bind default locations. If a filename is empty, the default "
		"vertex/fragment shader is used. Returns null on failure"));

	i = Intrinsic::Create("");
	i.AddParam("vsCode", String());
	i.AddParam("fsCode", String());
	i.set_Code(INTRINSIC_LAMBDA {
		String vsCode = AdaptShaderCode(context.GetArg(0).ToString());
		String fsCode = AdaptShaderCode(context.GetArg(1).ToString());
		const char* vsPtr = vsCode.LengthB() > 0 ? vsCode.c_str() : nullptr;
		const char* fsPtr = fsCode.LengthB() > 0 ? fsCode.c_str() : nullptr;
		Shader shader = LoadShaderFromMemory(vsPtr, fsPtr);
		if (!IsShaderValid(shader)) return IntrinsicResult::Null;
		rcShader++;
		return IntrinsicResult(ShaderToValue(shader));
	});
	raylibModule.SetValue("LoadShaderFromMemory", WithNote(i,
		"Load shader from code strings and bind default locations. If a code string is empty, "
		"the default vertex/fragment shader is used. Returns null on failure"));

	i = Intrinsic::Create("");
	i.AddParam("shader");
	i.set_Code(INTRINSIC_LAMBDA {
		Shader shader = ValueToShader(context.GetArg(0));
		return IntrinsicResult(IsShaderValid(shader));
	});
	raylibModule.SetValue("IsShaderValid", WithNote(i,
		"Check if shader is valid (loaded on GPU)"));

	i = Intrinsic::Create("");
	i.AddParam("shader");
	i.set_Code(INTRINSIC_LAMBDA {
		Shader shader = ValueToShader(context.GetArg(0));
		profiler::TimedScope timed("raylib.BeginShaderMode");
		BeginShaderMode(shader);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("BeginShaderMode", WithNote(i,
		"Begin custom shader mode"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		profiler::TimedScope timed("raylib.EndShaderMode");
		EndShaderMode();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("EndShaderMode", WithNote(i,
		"End custom shader mode (returns to default shader)"));

	i = Intrinsic::Create("");
	i.AddParam("shader");
	i.AddParam("uniformName");
	i.set_Code(INTRINSIC_LAMBDA {
		Shader shader = ValueToShader(context.GetArg(0));
		String uniformName = context.GetArg(1).ToString();
		return IntrinsicResult(GetShaderLocation(shader, uniformName.c_str()));
	});
	raylibModule.SetValue("GetShaderLocation", WithNote(i,
		"Get shader uniform location"));

	i = Intrinsic::Create("");
	i.AddParam("shader");
	i.AddParam("attribName");
	i.set_Code(INTRINSIC_LAMBDA {
		Shader shader = ValueToShader(context.GetArg(0));
		String attribName = context.GetArg(1).ToString();
		return IntrinsicResult(GetShaderLocationAttrib(shader, attribName.c_str()));
	});
	raylibModule.SetValue("GetShaderLocationAttrib", WithNote(i,
		"Get shader attribute location"));

	i = Intrinsic::Create("");
	i.AddParam("shader");
	i.AddParam("locIndex");
	i.set_Code(INTRINSIC_LAMBDA {
		Shader shader = ValueToShader(context.GetArg(0));
		int locIndex = context.GetArg(1).IntValue();
		if (shader.locs == nullptr || locIndex < 0 || locIndex >= RL_MAX_SHADER_LOCATIONS) return IntrinsicResult(-1);
		return IntrinsicResult(shader.locs[locIndex]);
	});
	raylibModule.SetValue("GetShaderLoc", WithNote(i,
		"Get one entry of a shader's location table (SHADER_LOC_MATRIX_MODEL, "
		"SHADER_LOC_VECTOR_VIEW...): the uniform or attribute location raylib uses for it, or -1 "
		"if none"));

	i = Intrinsic::Create("");
	i.AddParam("shader");
	i.AddParam("locIndex");
	i.AddParam("location");
	i.set_Code(INTRINSIC_LAMBDA {
		Shader shader = ValueToShader(context.GetArg(0));
		int locIndex = context.GetArg(1).IntValue();
		if (shader.locs == nullptr || locIndex < 0 || locIndex >= RL_MAX_SHADER_LOCATIONS) return IntrinsicResult::Null;
		shader.locs[locIndex] = context.GetArg(2).IntValue();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetShaderLoc", WithNote(i,
		"Set one entry of a shader's location table (SHADER_LOC_MATRIX_MODEL, "
		"SHADER_LOC_VECTOR_VIEW...), usually to a location from GetShaderLocation, so raylib feeds "
		"that uniform or attribute when drawing. Every copy of the shader shares the table"));

	i = Intrinsic::Create("");
	i.AddParam("shader");
	i.AddParam("locIndex");
	i.AddParam("mat");
	i.set_Code(INTRINSIC_LAMBDA {
		Shader shader = ValueToShader(context.GetArg(0));
		int locIndex = context.GetArg(1).IntValue();
		Matrix mat = ValueToMatrix(context.GetArg(2));
		SetShaderValueMatrix(shader, locIndex, mat);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetShaderValueMatrix", WithNote(i,
		"Set shader uniform value (matrix 4x4)"));

	i = Intrinsic::Create("");
	i.AddParam("shader");
	i.AddParam("locIndex");
	i.AddParam("texture");
	i.set_Code(INTRINSIC_LAMBDA {
		Shader shader = ValueToShader(context.GetArg(0));
		int locIndex = context.GetArg(1).IntValue();
		Texture2D texture = ValueToTexture(context.GetArg(2));
		SetShaderValueTexture(shader, locIndex, texture);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetShaderValueTexture", WithNote(i,
		"Set shader uniform value for texture"));

	i = Intrinsic::Create("");
	i.AddParam("shader");
	i.AddParam("locIndex");
	i.AddParam("value");
	i.AddParam("uniformType", Value(SHADER_UNIFORM_FLOAT));
	i.set_Code(INTRINSIC_LAMBDA {
		Shader shader = ValueToShader(context.GetArg(0));
		int locIndex = context.GetArg(1).IntValue();
		Value value = context.GetArg(2);
		int uniformType = context.GetArg(3).IntValue();

		BinaryData* rawData = nullptr;
		if (value.Type() == ValueType::Map) rawData = ValueToRawData(value);
		if (rawData != nullptr && rawData->bytes != nullptr && rawData->length > 0) {
			SetShaderValue(shader, locIndex, rawData->bytes, uniformType);
			return IntrinsicResult::Null;
		}

		int components = ShaderUniformComponentCount(uniformType);
		if (IsShaderUniformFloatType(uniformType)) {
			std::vector<float> packed;
			int count = 1;
			PackFloatUniformData(value, components, count, packed);
			SetShaderValue(shader, locIndex, packed.data(), uniformType);
			return IntrinsicResult::Null;
		}

		if (IsShaderUniformIntType(uniformType)) {
			std::vector<int> packed;
			int count = 1;
			PackIntUniformData(value, components, count, packed);
			SetShaderValue(shader, locIndex, packed.data(), uniformType);
			return IntrinsicResult::Null;
		}

		if (IsShaderUniformUIntType(uniformType)) {
			std::vector<unsigned int> packed;
			int count = 1;
			PackUIntUniformData(value, components, count, packed);
			SetShaderValue(shader, locIndex, packed.data(), uniformType);
			return IntrinsicResult::Null;
		}

		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetShaderValue", WithNote(i,
		"Set shader uniform value. value may be a number, a list of numbers, a vector/color map, "
		"or RawData; uniformType is a SHADER_UNIFORM_* constant (default SHADER_UNIFORM_FLOAT)"));

	i = Intrinsic::Create("");
	i.AddParam("shader");
	i.AddParam("locIndex");
	i.AddParam("value");
	i.AddParam("uniformType", Value(SHADER_UNIFORM_FLOAT));
	i.AddParam("count", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Shader shader = ValueToShader(context.GetArg(0));
		int locIndex = context.GetArg(1).IntValue();
		Value value = context.GetArg(2);
		int uniformType = context.GetArg(3).IntValue();
		int count = context.GetArg(4).IntValue();

		BinaryData* rawData = nullptr;
		if (value.Type() == ValueType::Map) rawData = ValueToRawData(value);
		if (rawData != nullptr && rawData->bytes != nullptr && rawData->length > 0) {
			if (count <= 0) count = 1;
			SetShaderValueV(shader, locIndex, rawData->bytes, uniformType, count);
			return IntrinsicResult::Null;
		}

		int components = ShaderUniformComponentCount(uniformType);
		if (IsShaderUniformFloatType(uniformType)) {
			std::vector<float> packed;
			PackFloatUniformData(value, components, count, packed);
			SetShaderValueV(shader, locIndex, packed.data(), uniformType, count);
			return IntrinsicResult::Null;
		}

		if (IsShaderUniformIntType(uniformType)) {
			std::vector<int> packed;
			PackIntUniformData(value, components, count, packed);
			SetShaderValueV(shader, locIndex, packed.data(), uniformType, count);
			return IntrinsicResult::Null;
		}

		if (IsShaderUniformUIntType(uniformType)) {
			std::vector<unsigned int> packed;
			PackUIntUniformData(value, components, count, packed);
			SetShaderValueV(shader, locIndex, packed.data(), uniformType, count);
			return IntrinsicResult::Null;
		}

		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetShaderValueV", WithNote(i,
		"Set shader uniform array value: value is a list of numbers, a list of vectors/colors, or "
		"RawData. count is the number of elements (0 means infer from the list)"));

	i = Intrinsic::Create("");
	i.AddParam("shader");
	i.set_Code(INTRINSIC_LAMBDA {
		Value shaderValue = context.GetArg(0);
		Shader shader;
		if (TakeResource(shaderValue, &shader)) {
			UnloadShader(shader);
			rcShader--;
		}

		SyncShaderValue(shaderValue, Shader{0, NULL});
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadShader", WithNote(i,
		"Unload shader from GPU memory (VRAM)"));

	// Timing functions

	i = Intrinsic::Create("");
	i.AddParam("fps");
	i.set_Code(INTRINSIC_LAMBDA {
		SetFrameRateTarget(context.GetArg(0).IntValue());
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetTargetFPS", WithNote(i,
		"Set target FPS (maximum); default 60.  Use 0 for no limit (on web, the display's refresh rate)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetFrameTime());
	});
	raylibModule.SetValue("GetFrameTime", WithNote(i,
		"Get time in seconds for last frame drawn (delta time)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetTime());
	});
	raylibModule.SetValue("GetTime", WithNote(i,
		"Get elapsed time in seconds since InitWindow()"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetFPS());
	});
	raylibModule.SetValue("GetFPS", WithNote(i,
		"Get current FPS (averaged over recent frames)"));

	// Input-related functions: keyboard

	i = Intrinsic::Create("");
	i.AddParam("key");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsKeyPressed(context.GetArg(0).IntValue()));
	});
	raylibModule.SetValue("IsKeyPressed", WithNote(i,
		"Check if key has been pressed once"));

	i = Intrinsic::Create("");
	i.AddParam("key");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsKeyPressedRepeat(context.GetArg(0).IntValue()));
	});
	raylibModule.SetValue("IsKeyPressedRepeat", WithNote(i,
		"Check if key has been pressed again (key repeat while held down)"));

	i = Intrinsic::Create("");
	i.AddParam("key");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsKeyDown(context.GetArg(0).IntValue()));
	});
	raylibModule.SetValue("IsKeyDown", WithNote(i,
		"Check if key is being pressed (key held down)"));

	i = Intrinsic::Create("");
	i.AddParam("key");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsKeyReleased(context.GetArg(0).IntValue()));
	});
	raylibModule.SetValue("IsKeyReleased", WithNote(i,
		"Check if key has been released once"));

	i = Intrinsic::Create("");
	i.AddParam("key");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsKeyUp(context.GetArg(0).IntValue()));
	});
	raylibModule.SetValue("IsKeyUp", WithNote(i,
		"Check if key is NOT being pressed (key not held down)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetKeyPressed());
	});
	raylibModule.SetValue("GetKeyPressed", WithNote(i,
		"Get key pressed (keycode); call it multiple times for keys queued. Returns 0 when the "
		"queue is empty"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetCharPressed());
	});
	raylibModule.SetValue("GetCharPressed", WithNote(i,
		"Get char pressed (Unicode codepoint); call it multiple times for chars queued. Returns 0 "
		"when the queue is empty"));

	i = Intrinsic::Create("");
	i.AddParam("key");
	i.set_Code(INTRINSIC_LAMBDA {
		const char* keyName = GetKeyName(context.GetArg(0).IntValue());
		if (keyName == nullptr) return IntrinsicResult(String());
		return IntrinsicResult(String(keyName));
	});
	raylibModule.SetValue("GetKeyName", WithNote(i,
		"Get the character a key types on the current keyboard layout (e.g. \"q\" for KEY_A on an "
		"AZERTY keyboard), or \"\" if none"));

	i = Intrinsic::Create("");
	i.AddParam("key");
	i.set_Code(INTRINSIC_LAMBDA {
		SetExitKey(context.GetArg(0).IntValue());
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetExitKey", WithNote(i,
		"Set a custom key to exit program (default is KEY_ESCAPE; KEY_NULL disables it)"));

	// Input-related functions: gamepad

	i = Intrinsic::Create("");
	i.AddParam("gamepad", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsGamepadAvailable(context.GetArg(0).IntValue()));
	});
	raylibModule.SetValue("IsGamepadAvailable", WithNote(i,
		"Check if gamepad is available"));

	i = Intrinsic::Create("");
	i.AddParam("gamepad", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		const char* name = GetGamepadName(context.GetArg(0).IntValue());
		if (name == nullptr) return IntrinsicResult(String());
		return IntrinsicResult(String(name));
	});
	raylibModule.SetValue("GetGamepadName", WithNote(i,
		"Get the internal name of a gamepad, or \"\" if there is none"));

	i = Intrinsic::Create("");
	i.AddParam("gamepad", 0);
	i.AddParam("button");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsGamepadButtonPressed(
			context.GetArg(0).IntValue(),
			context.GetArg(1).IntValue()));
	});
	raylibModule.SetValue("IsGamepadButtonPressed", WithNote(i,
		"Check if gamepad button has been pressed once"));

	i = Intrinsic::Create("");
	i.AddParam("gamepad", 0);
	i.AddParam("button");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsGamepadButtonDown(
			context.GetArg(0).IntValue(),
			context.GetArg(1).IntValue()));
	});
	raylibModule.SetValue("IsGamepadButtonDown", WithNote(i,
		"Check if gamepad button is being pressed"));

	i = Intrinsic::Create("");
	i.AddParam("gamepad", 0);
	i.AddParam("button");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsGamepadButtonReleased(
			context.GetArg(0).IntValue(),
			context.GetArg(1).IntValue()));
	});
	raylibModule.SetValue("IsGamepadButtonReleased", WithNote(i,
		"Check if gamepad button has been released once"));

	i = Intrinsic::Create("");
	i.AddParam("gamepad", 0);
	i.AddParam("button");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsGamepadButtonUp(
			context.GetArg(0).IntValue(),
			context.GetArg(1).IntValue()));
	});
	raylibModule.SetValue("IsGamepadButtonUp", WithNote(i,
		"Check if gamepad button is NOT being pressed"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetGamepadButtonPressed());
	});
	raylibModule.SetValue("GetGamepadButtonPressed", WithNote(i,
		"Get the last gamepad button pressed. Note: returns the last button that went down; "
		"releases are not considered"));

	i = Intrinsic::Create("");
	i.AddParam("gamepad", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetGamepadAxisCount(context.GetArg(0).IntValue()));
	});
	raylibModule.SetValue("GetGamepadAxisCount", WithNote(i,
		"Get gamepad axis count"));

	i = Intrinsic::Create("");
	i.AddParam("gamepad", 0);
	i.AddParam("axis");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetGamepadAxisMovement(
			context.GetArg(0).IntValue(),
			context.GetArg(1).IntValue()));
	});
	raylibModule.SetValue("GetGamepadAxisMovement", WithNote(i,
		"Get movement value (-1 to 1) for a gamepad axis"));

	i = Intrinsic::Create("");
	i.AddParam("mappings");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(SetGamepadMappings(context.GetArg(0).ToString().c_str()));
	});
	raylibModule.SetValue("SetGamepadMappings", WithNote(i,
		"Set internal gamepad mappings from a string in SDL_GameControllerDB format"));

	i = Intrinsic::Create("");
	i.AddParam("gamepad", 0);
	i.AddParam("leftMotor", 0.0);
	i.AddParam("rightMotor", 0.0);
	i.AddParam("duration", 0.0);
	i.set_Code(INTRINSIC_LAMBDA {
		SetGamepadVibration(
			context.GetArg(0).IntValue(),
			context.GetArg(1).FloatValue(),
			context.GetArg(2).FloatValue(),
			context.GetArg(3).FloatValue());
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetGamepadVibration", WithNote(i,
		"Set gamepad vibration: motor strengths (0 to 1) for the given duration in seconds"));

	// Input-related functions: mouse

	i = Intrinsic::Create("");
	i.AddParam("button");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsMouseButtonPressed(context.GetArg(0).IntValue()));
	});
	raylibModule.SetValue("IsMouseButtonPressed", WithNote(i,
		"Check if mouse button has been pressed once"));

	i = Intrinsic::Create("");
	i.AddParam("button");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsMouseButtonDown(context.GetArg(0).IntValue()));
	});
	raylibModule.SetValue("IsMouseButtonDown", WithNote(i,
		"Check if mouse button is being pressed"));

	i = Intrinsic::Create("");
	i.AddParam("button");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsMouseButtonReleased(context.GetArg(0).IntValue()));
	});
	raylibModule.SetValue("IsMouseButtonReleased", WithNote(i,
		"Check if mouse button has been released once"));

	i = Intrinsic::Create("");
	i.AddParam("button");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsMouseButtonUp(context.GetArg(0).IntValue()));
	});
	raylibModule.SetValue("IsMouseButtonUp", WithNote(i,
		"Check if mouse button is NOT being pressed"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetMouseX());
	});
	raylibModule.SetValue("GetMouseX", WithNote(i,
		"Get mouse position X"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetMouseY());
	});
	raylibModule.SetValue("GetMouseY", WithNote(i,
		"Get mouse position Y"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		Vector2 pos = GetMousePosition();
		ValueDict posMap;
		posMap.SetValue(CACHED_KEY("x"), Value(pos.x));
		posMap.SetValue(CACHED_KEY("y"), Value(pos.y));
		return IntrinsicResult(DynamicMap(posMap));
	});
	raylibModule.SetValue("GetMousePosition", WithNote(i,
		"Get mouse position as a map with x and y"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		Vector2 delta = GetMouseDelta();
		ValueDict deltaMap;
		deltaMap.SetValue(CACHED_KEY("x"), Value(delta.x));
		deltaMap.SetValue(CACHED_KEY("y"), Value(delta.y));
		return IntrinsicResult(DynamicMap(deltaMap));
	});
	raylibModule.SetValue("GetMouseDelta", WithNote(i,
		"Get mouse delta between frames, as a map with x and y"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetMouseWheelMove());
	});
	raylibModule.SetValue("GetMouseWheelMove", WithNote(i,
		"Get mouse wheel movement for X or Y, whichever is larger"));

	i = Intrinsic::Create("");
	i.AddParam("cursor");
	i.set_Code(INTRINSIC_LAMBDA {
		SetMouseCursor(context.GetArg(0).IntValue());
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetMouseCursor", WithNote(i,
		"Set mouse cursor shape (a MOUSE_CURSOR_* constant)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		ShowCursor();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("ShowCursor", WithNote(i,
		"Show mouse cursor"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		HideCursor();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("HideCursor", WithNote(i,
		"Hide mouse cursor"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsCursorHidden());
	});
	raylibModule.SetValue("IsCursorHidden", WithNote(i,
		"Check if cursor is not visible"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsCursorOnScreen());
	});
	raylibModule.SetValue("IsCursorOnScreen", WithNote(i,
		"Check if cursor is on the current screen"));

	// Set window title/icon (platform-gated)
	i = Intrinsic::Create("");
	i.AddParam("caption", "raylib-miniscript");
	i.set_Code(INTRINSIC_LAMBDA {
		String caption = context.GetArg(0).ToString();
#ifdef PLATFORM_WEB
		_SetWindowTitle_Web(caption.c_str());
#else
		SetWindowTitle(caption.c_str());
#endif
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetWindowTitle", WithNote(i,
		"Set title for window"));

	i = Intrinsic::Create("");
	i.AddParam("image");
	i.set_Code(INTRINSIC_LAMBDA {
		Image image = ValueToImage(context.GetArg(0));
#ifdef PLATFORM_WEB
		int size;
		unsigned char *data = ExportImageToMemory(image, ".png", &size);
		_SetWindowIcon_Web(data, size);
		free(data);
#else
		SetWindowIcon(image);
#endif
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetWindowIcon", WithNote(i,
		"Set icon for window. Image must be in RGBA format, 8 bits per channel; it is scaled by "
		"the OS for all required sizes"));

	i = Intrinsic::Create("");
	i.AddParam("images");
	i.AddParam("count", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetWindowIcons");
		return IntrinsicResult::Null;
	#endif
		Value imagesValue = context.GetArg(0);
		int count = context.GetArg(1).IntValue();

		if (imagesValue.Type() != ValueType::List) {
			Image image = ValueToImage(imagesValue);
			SetWindowIcon(image);
			return IntrinsicResult::Null;
		}

		ValueList imageList = imagesValue.GetList();
		if (imageList.Count() <= 0) return IntrinsicResult::Null;
		if (count <= 0 || count > imageList.Count()) count = imageList.Count();

		std::vector<Image> images;
		images.reserve(count);
		for (int i = 0; i < count; i++) images.push_back(ValueToImage(imageList[i]));

		SetWindowIcons(images.data(), count);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetWindowIcons", WithNote(i,
		"Set icon for window from a list of images (count limits how many are used; 0 means "
		"all). Images must be in RGBA format, 8 bits per channel; the OS picks among them by size. "
		"Standard Windows icon sizes: 256, 128, 96, 64, 48, 32, 24, 16. Not supported on web"));

	// Screen dimension functions

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetScreenWidth());
	});
	raylibModule.SetValue("GetScreenWidth", WithNote(i,
		"Get current screen width"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetScreenHeight());
	});
	raylibModule.SetValue("GetScreenHeight", WithNote(i,
		"Get current screen height"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetRenderWidth());
	});
	raylibModule.SetValue("GetRenderWidth", WithNote(i,
		"Get current render width, which is equal to screen width * DPI scale"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetRenderHeight());
	});
	raylibModule.SetValue("GetRenderHeight", WithNote(i,
		"Get current render height, which is equal to screen height * DPI scale"));

	i = Intrinsic::Create("");
	i.AddParam("width", Value(960));
	i.AddParam("height", Value(640));
	i.AddParam("title", Value("raylib-miniscript"));
	i.set_Code(INTRINSIC_LAMBDA {
		int width = context.GetArg(0).IntValue();
		int height = context.GetArg(1).IntValue();
		String title = context.GetArg(2).ToString();
		// After a restart the window is still open, and the user's size and
		// position for it stand (notes/RESTART.md).  What the script decides
		// is applied again: its title, and the flags it set up beforehand.
		if (IsWindowReady()) {
			SetWindowTitle(title.c_str());
			ApplyPendingConfigFlags();
			return IntrinsicResult::Null;
		}
		InitWindow(width, height, title.c_str());
		if (IsWindowReady()) BumpGraphicsGeneration();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("InitWindow", WithNote(i,
		"Initialize window and OpenGL context"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		CloseWindow();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("CloseWindow", WithNote(i,
		"Close window and unload OpenGL context"));

	// Window state functions

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		scriptPollsWindowClose = true;
#ifdef PLATFORM_WEB
		// An exception to our rule of doing exactly what raylib does.  raylib's
		// web WindowShouldClose is just emscripten_sleep(12) followed by "return
		// false": the sleep hands control to the browser, so that a program
		// written as one endless loop still gets its frames shown and its input
		// delivered.  We never need that -- the host runs scripts from
		// emscripten_set_main_loop, and a script's `yield` already returns to
		// the browser every frame -- so the sleep only takes 12+ ms out of each
		// 16.7 ms frame, and opens a second point mid-frame where input arrives
		// (which the next EndDrawing then marks as old, so presses get missed).
		// The answer is the same without it: there's no window to close.
		return IntrinsicResult(false);
#else
		bool shouldClose = WindowShouldClose();
		if (shouldClose) scriptSawWindowClose = true;
		return IntrinsicResult(shouldClose);
#endif
	});
	raylibModule.SetValue("WindowShouldClose", WithNote(i,
		"Check if application should close (by default, KEY_ESCAPE pressed or window close icon "
		"clicked). Always false on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsWindowFullscreen());
	});
	raylibModule.SetValue("IsWindowFullscreen", WithNote(i,
		"Check if window is currently fullscreen"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
#ifdef PLATFORM_WEB
		PrintWebNotSupported("IsWindowHidden");
		return IntrinsicResult::Zero;
#endif
		return IntrinsicResult(IsWindowHidden());
	});
	raylibModule.SetValue("IsWindowHidden", WithNote(i,
		"Check if window is currently hidden. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
#ifdef PLATFORM_WEB
		PrintWebNotSupported("IsWindowMinimized");
		return IntrinsicResult::Zero;
#endif
		return IntrinsicResult(IsWindowMinimized());
	});
	raylibModule.SetValue("IsWindowMinimized", WithNote(i,
		"Check if window has been minimized. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
#ifdef PLATFORM_WEB
		PrintWebNotSupported("IsWindowMaximized");
		return IntrinsicResult::Zero;
#endif
		return IntrinsicResult(IsWindowMaximized());
	});
	raylibModule.SetValue("IsWindowMaximized", WithNote(i,
		"Check if window has been maximized. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
#ifdef PLATFORM_WEB
		PrintWebNotSupported("IsWindowResized");
		return IntrinsicResult::Zero;
#endif
		return IntrinsicResult(IsWindowResized());
	});
	raylibModule.SetValue("IsWindowResized", WithNote(i,
		"Check if window has been resized last frame. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("flags");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("IsWindowState");
		return IntrinsicResult::Zero;
	#endif
		unsigned int flags = (unsigned int)context.GetArg(0).IntValue();
		return IntrinsicResult(IsWindowState(flags));
	});
	raylibModule.SetValue("IsWindowState", WithNote(i,
		"Check if one specific window flag (FLAG_*) is enabled. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("flags");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetWindowState");
		return IntrinsicResult::Null;
	#endif
		unsigned int flags = (unsigned int)context.GetArg(0).IntValue();
		SetWindowState(flags);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetWindowState", WithNote(i,
		"Set window configuration state using flags (FLAG_*). Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("flags");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("ClearWindowState");
		return IntrinsicResult::Null;
	#endif
		unsigned int flags = (unsigned int)context.GetArg(0).IntValue();
		ClearWindowState(flags);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("ClearWindowState", WithNote(i,
		"Clear window configuration state flags (FLAG_*). Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		ToggleFullscreen();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("ToggleFullscreen", WithNote(i,
		"Toggle fullscreen mode"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("ToggleBorderlessWindowed");
		return IntrinsicResult::Null;
	#endif
		ToggleBorderlessWindowed();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("ToggleBorderlessWindowed", WithNote(i,
		"Toggle borderless windowed mode. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("MaximizeWindow");
		return IntrinsicResult::Null;
	#endif
		MaximizeWindow();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("MaximizeWindow", WithNote(i,
		"Set window state: maximized, if resizable. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("MinimizeWindow");
		return IntrinsicResult::Null;
	#endif
		MinimizeWindow();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("MinimizeWindow", WithNote(i,
		"Set window state: minimized. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("RestoreWindow");
		return IntrinsicResult::Null;
	#endif
		RestoreWindow();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("RestoreWindow", WithNote(i,
		"Restore window from being minimized/maximized. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("x");
	i.AddParam("y");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetWindowPosition");
		return IntrinsicResult::Null;
	#endif
		int x = context.GetArg(0).IntValue();
		int y = context.GetArg(1).IntValue();
		SetWindowPosition(x, y);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetWindowPosition", WithNote(i,
		"Set window position on screen (windowed mode). Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("monitor");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetWindowMonitor");
		return IntrinsicResult::Null;
	#endif
		int monitor = context.GetArg(0).IntValue();
		SetWindowMonitor(monitor);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetWindowMonitor", WithNote(i,
		"Set monitor for the current window. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("width");
	i.AddParam("height");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetWindowMinSize");
		return IntrinsicResult::Null;
	#endif
		int width = context.GetArg(0).IntValue();
		int height = context.GetArg(1).IntValue();
		SetWindowMinSize(width, height);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetWindowMinSize", WithNote(i,
		"Set window minimum dimensions (for FLAG_WINDOW_RESIZABLE). Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("width");
	i.AddParam("height");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetWindowMaxSize");
		return IntrinsicResult::Null;
	#endif
		int width = context.GetArg(0).IntValue();
		int height = context.GetArg(1).IntValue();
		SetWindowMaxSize(width, height);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetWindowMaxSize", WithNote(i,
		"Set window maximum dimensions (for FLAG_WINDOW_RESIZABLE). Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("width");
	i.AddParam("height");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetWindowSize");
		return IntrinsicResult::Null;
	#endif
		int width = context.GetArg(0).IntValue();
		int height = context.GetArg(1).IntValue();
		SetWindowSize(width, height);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetWindowSize", WithNote(i,
		"Set window dimensions. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("opacity");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetWindowOpacity");
		return IntrinsicResult::Null;
	#endif
		float opacity = context.GetArg(0).FloatValue();
		SetWindowOpacity(opacity);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetWindowOpacity", WithNote(i,
		"Set window opacity, from 0.0 to 1.0. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetWindowFocused");
		return IntrinsicResult::Null;
	#endif
		SetWindowFocused();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetWindowFocused", WithNote(i,
		"Set window focused. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetWindowHandle");
		return IntrinsicResult::Zero;
	#endif
		// Only for display: nothing takes this number back as a pointer
		return IntrinsicResult(Value((double)(intptr_t)GetWindowHandle()));
	});
	raylibModule.SetValue("GetWindowHandle", WithNote(i,
		"Get native window handle, as a number (for display/identification only). Not supported "
		"on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetMonitorCount");
		return IntrinsicResult::Zero;
	#endif
		return IntrinsicResult(GetMonitorCount());
	});
	raylibModule.SetValue("GetMonitorCount", WithNote(i,
		"Get number of monitors. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetCurrentMonitor");
		return IntrinsicResult::Zero;
	#endif
		return IntrinsicResult(GetCurrentMonitor());
	});
	raylibModule.SetValue("GetCurrentMonitor", WithNote(i,
		"Get current monitor where window is placed. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("monitor", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetMonitorPosition");
		return IntrinsicResult(Vector2ToValue(Vector2{0, 0}));
	#endif
		int monitor = context.GetArg(0).IntValue();
		return IntrinsicResult(Vector2ToValue(GetMonitorPosition(monitor)));
	});
	raylibModule.SetValue("GetMonitorPosition", WithNote(i,
		"Get selected monitor position, as a map with x and y. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("monitor", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetMonitorWidth");
		return IntrinsicResult::Zero;
	#endif
		int monitor = context.GetArg(0).IntValue();
		return IntrinsicResult(GetMonitorWidth(monitor));
	});
	raylibModule.SetValue("GetMonitorWidth", WithNote(i,
		"Get selected monitor's current video mode width. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("monitor", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetMonitorHeight");
		return IntrinsicResult::Zero;
	#endif
		int monitor = context.GetArg(0).IntValue();
		return IntrinsicResult(GetMonitorHeight(monitor));
	});
	raylibModule.SetValue("GetMonitorHeight", WithNote(i,
		"Get selected monitor's current video mode height. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("monitor", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetMonitorPhysicalWidth");
		return IntrinsicResult::Zero;
	#endif
		int monitor = context.GetArg(0).IntValue();
		return IntrinsicResult(GetMonitorPhysicalWidth(monitor));
	});
	raylibModule.SetValue("GetMonitorPhysicalWidth", WithNote(i,
		"Get selected monitor physical width in millimetres. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("monitor", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetMonitorPhysicalHeight");
		return IntrinsicResult::Zero;
	#endif
		int monitor = context.GetArg(0).IntValue();
		return IntrinsicResult(GetMonitorPhysicalHeight(monitor));
	});
	raylibModule.SetValue("GetMonitorPhysicalHeight", WithNote(i,
		"Get selected monitor physical height in millimetres. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("monitor", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetMonitorRefreshRate");
		return IntrinsicResult::Zero;
	#endif
		int monitor = context.GetArg(0).IntValue();
		return IntrinsicResult(GetMonitorRefreshRate(monitor));
	});
	raylibModule.SetValue("GetMonitorRefreshRate", WithNote(i,
		"Get selected monitor refresh rate. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("monitor", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetMonitorName");
		return IntrinsicResult(String());
	#endif
		int monitor = context.GetArg(0).IntValue();
		String name = GetMonitorName(monitor);
		return IntrinsicResult(name);
	});
	raylibModule.SetValue("GetMonitorName", WithNote(i,
		"Get the human-readable name of a monitor (\"\" on web)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetWindowPosition");
		return IntrinsicResult(Vector2ToValue(Vector2{0, 0}));
	#endif
		return IntrinsicResult(Vector2ToValue(GetWindowPosition()));
	});
	raylibModule.SetValue("GetWindowPosition", WithNote(i,
		"Get window position on monitor, as a map with x and y. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetWindowScaleDPI");
		return IntrinsicResult(Vector2ToValue(Vector2{0, 0}));
	#endif
		return IntrinsicResult(Vector2ToValue(GetWindowScaleDPI()));
	});
	raylibModule.SetValue("GetWindowScaleDPI", WithNote(i,
		"Get window scale DPI factor for current monitor, as a map with x and y. Not supported on "
		"web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsWindowFocused());
	});
	raylibModule.SetValue("IsWindowFocused", WithNote(i,
		"Check if window has the focus"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(IsWindowReady());
	});
	raylibModule.SetValue("IsWindowReady", WithNote(i,
		"Check if window has been initialized successfully"));

	// Additional mouse functions

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		Vector2 wheelMove = GetMouseWheelMoveV();
		ValueDict wheelMap;
		wheelMap.SetValue(CACHED_KEY("x"), Value(wheelMove.x));
		wheelMap.SetValue(CACHED_KEY("y"), Value(wheelMove.y));
		return IntrinsicResult(DynamicMap(wheelMap));
	});
	raylibModule.SetValue("GetMouseWheelMoveV", WithNote(i,
		"Get mouse wheel movement X/Y, as a map with x and y"));

	i = Intrinsic::Create("");
	i.AddParam("x");
	i.AddParam("y");
	i.set_Code(INTRINSIC_LAMBDA {
		int x = context.GetArg(0).IntValue();
		int y = context.GetArg(1).IntValue();
		SetMousePosition(x, y);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetMousePosition", WithNote(i,
		"Set mouse position XY"));

	i = Intrinsic::Create("");
	i.AddParam("offsetX");
	i.AddParam("offsetY");
	i.set_Code(INTRINSIC_LAMBDA {
		int offsetX = context.GetArg(0).IntValue();
		int offsetY = context.GetArg(1).IntValue();
		SetMouseOffset(offsetX, offsetY);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetMouseOffset", WithNote(i,
		"Set mouse offset (useful when rendering to different size targets)"));

	i = Intrinsic::Create("");
	i.AddParam("scaleX");
	i.AddParam("scaleY");
	i.set_Code(INTRINSIC_LAMBDA {
		float scaleX = context.GetArg(0).FloatValue();
		float scaleY = context.GetArg(1).FloatValue();
		SetMouseScale(scaleX, scaleY);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetMouseScale", WithNote(i,
		"Set mouse scaling (useful when rendering to different size targets)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		EnableCursor();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("EnableCursor", WithNote(i,
		"Enable cursor (unlock cursor)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		DisableCursor();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DisableCursor", WithNote(i,
		"Disable cursor (lock cursor)"));

	// Touch input functions

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetTouchX());
	});
	raylibModule.SetValue("GetTouchX", WithNote(i,
		"Get touch position X for touch point 0 (relative to screen size)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetTouchY());
	});
	raylibModule.SetValue("GetTouchY", WithNote(i,
		"Get touch position Y for touch point 0 (relative to screen size)"));

	i = Intrinsic::Create("");
	i.AddParam("index", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		int index = context.GetArg(0).IntValue();
		Vector2 pos = GetTouchPosition(index);
		ValueDict posMap;
		posMap.SetValue(CACHED_KEY("x"), Value(pos.x));
		posMap.SetValue(CACHED_KEY("y"), Value(pos.y));
		return IntrinsicResult(DynamicMap(posMap));
	});
	raylibModule.SetValue("GetTouchPosition", WithNote(i,
		"Get touch position for a touch point index (relative to screen size), as a map with x "
		"and y"));

	i = Intrinsic::Create("");
	i.AddParam("index", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		int index = context.GetArg(0).IntValue();
		return IntrinsicResult(GetTouchPointId(index));
	});
	raylibModule.SetValue("GetTouchPointId", WithNote(i,
		"Get touch point identifier for provided index"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetTouchPointCount());
	});
	raylibModule.SetValue("GetTouchPointCount", WithNote(i,
		"Get number of touch points"));

	// Gesture functions

	i = Intrinsic::Create("");
	i.AddParam("flags");
	i.set_Code(INTRINSIC_LAMBDA {
		unsigned int flags = (unsigned int)context.GetArg(0).IntValue();
		SetGesturesEnabled(flags);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetGesturesEnabled", WithNote(i,
		"Enable only desired gestures to be detected"));

	i = Intrinsic::Create("");
	i.AddParam("gesture");
	i.set_Code(INTRINSIC_LAMBDA {
		int gesture = context.GetArg(0).IntValue();
		return IntrinsicResult(IsGestureDetected(gesture));
	});
	raylibModule.SetValue("IsGestureDetected", WithNote(i,
		"Check if a gesture (GESTURE_* constant) has been detected"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetGestureDetected());
	});
	raylibModule.SetValue("GetGestureDetected", WithNote(i,
		"Get latest detected gesture (a GESTURE_* constant)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetGestureHoldDuration());
	});
	raylibModule.SetValue("GetGestureHoldDuration", WithNote(i,
		"Get gesture hold time in seconds"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		Vector2 dragVector = GetGestureDragVector();
		ValueDict dragMap;
		dragMap.SetValue(CACHED_KEY("x"), Value(dragVector.x));
		dragMap.SetValue(CACHED_KEY("y"), Value(dragVector.y));
		return IntrinsicResult(DynamicMap(dragMap));
	});
	raylibModule.SetValue("GetGestureDragVector", WithNote(i,
		"Get drag vector (from initial touch point to current), as a map with x and y"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetGestureDragAngle());
	});
	raylibModule.SetValue("GetGestureDragAngle", WithNote(i,
		"Get drag angle in degrees (horizontal-right is 0, counterclockwise)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		Vector2 pinchVector = GetGesturePinchVector();
		ValueDict pinchMap;
		pinchMap.SetValue(CACHED_KEY("x"), Value(pinchVector.x));
		pinchMap.SetValue(CACHED_KEY("y"), Value(pinchVector.y));
		return IntrinsicResult(DynamicMap(pinchMap));
	});
	raylibModule.SetValue("GetGesturePinchVector", WithNote(i,
		"Get the vector between two pinch points, as a map with x and y"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		return IntrinsicResult(GetGesturePinchAngle());
	});
	raylibModule.SetValue("GetGesturePinchAngle", WithNote(i,
		"Get angle between two pinch points, in degrees (horizontal-right is 0, counterclockwise)"));

	// 2D rendering mode functions

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		ValueDict cameraMap = context.GetArg(0).GetDict();
		Camera2D camera;
		camera.offset.x = cameraMap.Lookup(CACHED_KEY("offsetX"), Value::zero).FloatValue();
		camera.offset.y = cameraMap.Lookup(CACHED_KEY("offsetY"), Value::zero).FloatValue();
		camera.target.x = cameraMap.Lookup(CACHED_KEY("targetX"), Value::zero).FloatValue();
		camera.target.y = cameraMap.Lookup(CACHED_KEY("targetY"), Value::zero).FloatValue();
		camera.rotation = cameraMap.Lookup(CACHED_KEY("rotation"), Value::zero).FloatValue();
		camera.zoom = cameraMap.Lookup(CACHED_KEY("zoom"), Value::one).FloatValue();
		profiler::TimedScope timed("raylib.BeginMode2D");
		BeginMode2D(camera);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("BeginMode2D", WithNote(i,
		"Begin 2D mode with a custom camera: a map with offsetX, offsetY, targetX, targetY, "
		"rotation (default 0) and zoom (default 1)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		profiler::TimedScope timed("raylib.EndMode2D");
		EndMode2D();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("EndMode2D", WithNote(i,
		"End 2D mode with custom camera"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		ValueDict cameraMap = context.GetArg(0).GetDict();
		Camera2D camera;
		camera.offset.x = cameraMap.Lookup(CACHED_KEY("offsetX"), Value::zero).FloatValue();
		camera.offset.y = cameraMap.Lookup(CACHED_KEY("offsetY"), Value::zero).FloatValue();
		camera.target.x = cameraMap.Lookup(CACHED_KEY("targetX"), Value::zero).FloatValue();
		camera.target.y = cameraMap.Lookup(CACHED_KEY("targetY"), Value::zero).FloatValue();
		camera.rotation = cameraMap.Lookup(CACHED_KEY("rotation"), Value::zero).FloatValue();
		camera.zoom = cameraMap.Lookup(CACHED_KEY("zoom"), Value::one).FloatValue();

		return IntrinsicResult(MatrixToValue(GetCameraMatrix2D(camera)));
	});
	raylibModule.SetValue("GetCameraMatrix2D", WithNote(i,
		"Get 2D camera transform matrix (camera map as for BeginMode2D)"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		Vector2 position = ValueToVector2(context.GetArg(0));
		ValueDict cameraMap = context.GetArg(1).GetDict();
		Camera2D camera;
		camera.offset.x = cameraMap.Lookup(CACHED_KEY("offsetX"), Value::zero).FloatValue();
		camera.offset.y = cameraMap.Lookup(CACHED_KEY("offsetY"), Value::zero).FloatValue();
		camera.target.x = cameraMap.Lookup(CACHED_KEY("targetX"), Value::zero).FloatValue();
		camera.target.y = cameraMap.Lookup(CACHED_KEY("targetY"), Value::zero).FloatValue();
		camera.rotation = cameraMap.Lookup(CACHED_KEY("rotation"), Value::zero).FloatValue();
		camera.zoom = cameraMap.Lookup(CACHED_KEY("zoom"), Value::one).FloatValue();

		Vector2 result = GetWorldToScreen2D(position, camera);
		ValueDict resultMap;
		resultMap.SetValue(CACHED_KEY("x"), Value(result.x));
		resultMap.SetValue(CACHED_KEY("y"), Value(result.y));
		return IntrinsicResult(DynamicMap(resultMap));
	});
	raylibModule.SetValue("GetWorldToScreen2D", WithNote(i,
		"Get screen space position for a 2D camera world space position, as a map with x and y"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("camera");
	i.set_Code(INTRINSIC_LAMBDA {
		Vector2 position = ValueToVector2(context.GetArg(0));
		ValueDict cameraMap = context.GetArg(1).GetDict();
		Camera2D camera;
		camera.offset.x = cameraMap.Lookup(CACHED_KEY("offsetX"), Value::zero).FloatValue();
		camera.offset.y = cameraMap.Lookup(CACHED_KEY("offsetY"), Value::zero).FloatValue();
		camera.target.x = cameraMap.Lookup(CACHED_KEY("targetX"), Value::zero).FloatValue();
		camera.target.y = cameraMap.Lookup(CACHED_KEY("targetY"), Value::zero).FloatValue();
		camera.rotation = cameraMap.Lookup(CACHED_KEY("rotation"), Value::zero).FloatValue();
		camera.zoom = cameraMap.Lookup(CACHED_KEY("zoom"), Value::one).FloatValue();

		Vector2 result = GetScreenToWorld2D(position, camera);
		ValueDict resultMap;
		resultMap.SetValue(CACHED_KEY("x"), Value(result.x));
		resultMap.SetValue(CACHED_KEY("y"), Value(result.y));
		return IntrinsicResult(DynamicMap(resultMap));
	});
	raylibModule.SetValue("GetScreenToWorld2D", WithNote(i,
		"Get world space position for a 2D camera screen space position, as a map with x and y"));

	// Blend mode functions

	i = Intrinsic::Create("");
	i.AddParam("mode");
	i.set_Code(INTRINSIC_LAMBDA {
		int mode = context.GetArg(0).IntValue();
		profiler::TimedScope timed("raylib.BeginBlendMode");
		BeginBlendMode(mode);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("BeginBlendMode", WithNote(i,
		"Begin blending mode (a BLEND_* constant: alpha, additive, multiplied, subtract, "
		"custom...)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		profiler::TimedScope timed("raylib.EndBlendMode");
		EndBlendMode();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("EndBlendMode", WithNote(i,
		"End blending mode (reset to default: alpha blending)"));

	// Scissor mode functions

	i = Intrinsic::Create("");
	i.AddParam("x");
	i.AddParam("y");
	i.AddParam("width");
	i.AddParam("height");
	i.set_Code(INTRINSIC_LAMBDA {
		int x = context.GetArg(0).IntValue();
		int y = context.GetArg(1).IntValue();
		int width = context.GetArg(2).IntValue();
		int height = context.GetArg(3).IntValue();
		profiler::TimedScope timed("raylib.BeginScissorMode");
		BeginScissorMode(x, y, width, height);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("BeginScissorMode", WithNote(i,
		"Begin scissor mode (define screen area for following drawing); x and y are the "
		"upper-left corner"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		profiler::TimedScope timed("raylib.EndScissorMode");
		EndScissorMode();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("EndScissorMode", WithNote(i,
		"End scissor mode"));

	// VR stereo functions

	i = Intrinsic::Create("");
	i.AddParam("config");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("BeginVrStereoMode");
		return IntrinsicResult::Null;
	#endif
		VrStereoConfig config = ValueToVrStereoConfig(context.GetArg(0));
		BeginVrStereoMode(config);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("BeginVrStereoMode", WithNote(i,
		"Begin VR drawing configuration. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("EndVrStereoMode");
		return IntrinsicResult::Null;
	#endif
		EndVrStereoMode();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("EndVrStereoMode", WithNote(i,
		"End VR drawing process (and desktop mirror). Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("device");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("LoadVrStereoConfig");
		return IntrinsicResult::Null;
	#endif
		VrDeviceInfo device = ValueToVrDeviceInfo(context.GetArg(0));
		VrStereoConfig config = LoadVrStereoConfig(device);
		return IntrinsicResult(VrStereoConfigToValue(config));
	});
	raylibModule.SetValue("LoadVrStereoConfig", WithNote(i,
		"Load VR stereo config for VR simulator device parameters (a VrDeviceInfo map). Not "
		"supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("config");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("UnloadVrStereoConfig");
		return IntrinsicResult::Null;
	#endif
		VrStereoConfig config = ValueToVrStereoConfig(context.GetArg(0));
		UnloadVrStereoConfig(config);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadVrStereoConfig", WithNote(i,
		"Unload VR stereo config properties. Not supported on web"));

	// Utility functions

	i = Intrinsic::Create("");
	i.AddParam("url");
	i.set_Code(INTRINSIC_LAMBDA {
		if (fs::RefuseWhenSandboxed("OpenURL")) return IntrinsicResult::Null;
		String url = context.GetArg(0).ToString();
		OpenURL(url.c_str());
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("OpenURL", WithNote(i,
		"Open a URL in the default browser. Refused (does nothing) once sandboxed"));

	i = Intrinsic::Create("");
	i.AddParam("text");
	i.set_Code(INTRINSIC_LAMBDA {
		String text = context.GetArg(0).ToString();
		SetClipboardText(text.c_str());
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetClipboardText", WithNote(i,
		"Set clipboard text content"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifndef PLATFORM_WEB
		// A clipboard holding something other than text makes GLFW raise
		// GLFW_FORMAT_UNAVAILABLE, which raylib logs as a warning every time,
		// though the empty result already says as much.  Pass on every other
		// error; that code also reports real failures elsewhere in GLFW.
		static GLFWerrorfun raylibHandler = nullptr;
		raylibHandler = glfwSetErrorCallback([](int code, const char* desc) {
			if (code != GLFW_FORMAT_UNAVAILABLE && raylibHandler) raylibHandler(code, desc);
		});
		const char* text = GetClipboardText();
		glfwSetErrorCallback(raylibHandler);
		return IntrinsicResult(text);
	#else
		// Not raylib's GetClipboardText, which needs ASYNCIFY to wait.
		int id = partialResult.Done() ? clipboardStartRead() : partialResult.result.IntValue();
		if (!clipboardReadDone(id)) {
			context.vm.yielding = true;
			return IntrinsicResult(Value(id), false);
		}
		char* text = clipboardTakeText(id);
		if (text == nullptr) return IntrinsicResult::Null;
		String result(text);
		free(text);
		return IntrinsicResult(result);
	#endif
	});
	raylibModule.SetValue("GetClipboardText", WithNote(i,
		"Get the clipboard's text content, or null if it holds no text"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("EnableEventWaiting");
		return IntrinsicResult::Null;
	#endif
		EnableEventWaiting();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("EnableEventWaiting", WithNote(i,
		"Enable waiting for events on EndDrawing(), no automatic event polling. Not supported on "
		"web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("DisableEventWaiting");
		return IntrinsicResult::Null;
	#endif
		DisableEventWaiting();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DisableEventWaiting", WithNote(i,
		"Disable waiting for events on EndDrawing(), automatic events polling. Not supported on "
		"web"));

#if !defined(PLATFORM_WEB)
	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		Image image = GetClipboardImage();
		rcImage++;
		return IntrinsicResult(ImageToValue(image));
	});
	raylibModule.SetValue("GetClipboardImage", WithNote(i,
		"Get clipboard image (desktop only)"));
#endif

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.AddParam("ext");
	i.set_Code(INTRINSIC_LAMBDA {
		String fileName = context.GetArg(0).ToString();
		String ext = context.GetArg(1).ToString();
		return IntrinsicResult(IsFileExtension(fileName.c_str(), ext.c_str()));
	});
	raylibModule.SetValue("IsFileExtension", WithNote(i,
		"Check file extension, including the dot (e.g. \".png\"); ext may list several, like "
		"\".png;.jpg\""));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
		// Resolve through the file system, as ExportImage does, so the path is
		// relative to file.curdir and subject to the sandbox's mounts.
		fs::StagedFile out;   // a disk with no real file gets a temporary to commit
		if (!out.OpenForWrite(context.GetArg(0))) return IntrinsicResult::Null;
		// raylib puts a relative path under the working directory it saw at
		// InitWindow, so hand it an absolute one.
		String path(out.Path());
		const char* p = path.c_str();
		bool absolute = (p[0] == '/' || p[0] == '\\'
			|| (p[0] != '\0' && p[1] == ':'));   // Windows drive letter
		if (!absolute) path = String(GetWorkingDirectory()) + "/" + path;
		TakeScreenshot(path.c_str());
		out.Commit(true);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("TakeScreenshot", WithNote(i,
		"Take a screenshot of current screen and save it to a file; the file format depends on "
		"the fileName extension (e.g. .png)"));

	i = Intrinsic::Create("");
	i.AddParam("flags");
	i.set_Code(INTRINSIC_LAMBDA {
		unsigned int flags = (unsigned int)context.GetArg(0).IntValue();
		// With the window already open (after a restart), InitWindow applies
		// these instead of creating one.
		if (IsWindowReady()) pendingConfigFlags |= flags;
		else SetConfigFlags(flags);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetConfigFlags", WithNote(i,
		"Set up window configuration flags (FLAG_*). Call this before InitWindow, since it sets "
		"up flags for the window creation process; to change window states after creation, use "
		"SetWindowState()"));

	i = Intrinsic::Create("");
	i.AddParam("data");
	i.AddParam("dataSize");
	i.set_Code(INTRINSIC_LAMBDA {
		Value dataVal = context.GetArg(0);
		int dataSize = context.GetArg(1).IntValue();

		const unsigned char* bytes = nullptr;
		String tempStr;

		if (dataVal.Type() == ValueType::String) {
			tempStr = dataVal.ToString();
			bytes = (const unsigned char*)tempStr.c_str();
			if (dataSize <= 0) dataSize = tempStr.LengthB();
		} else if (dataVal.Type() == ValueType::Map) {
			BinaryData* rawData = ValueToRawData(dataVal);
			if (rawData != nullptr) {
				bytes = rawData->bytes;
				if (dataSize <= 0) dataSize = rawData->length;
			}
		}

		if (bytes == nullptr || dataSize <= 0) {
			return IntrinsicResult(String());
		}

		int outputSize = 0;
		char* encoded = EncodeDataBase64(bytes, dataSize, &outputSize);
		String result(encoded);
		if (encoded != nullptr) MemFree(encoded);
		return IntrinsicResult(result);
	});
	raylibModule.SetValue("EncodeDataBase64", WithNote(i,
		"Encode data (a string or RawData) to a Base64 string. If dataSize > 0, only that many "
		"bytes are encoded"));

	i = Intrinsic::Create("");
	i.AddParam("seconds", 1.0);
	i.set_Code(INTRINSIC_LAMBDA {
		double seconds = context.GetArg(0).DoubleValue();
		profiler::TimedScope timed("raylib.WaitTime");
		WaitTime(seconds);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("WaitTime", WithNote(i,
		"Wait for some time in seconds (default 1), halting program execution"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SwapScreenBuffer");
		return IntrinsicResult::Null;
	#endif
		profiler::TimedScope timed("raylib.SwapScreenBuffer");
		SwapScreenBuffer();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SwapScreenBuffer", WithNote(i,
		"Swap back buffer with front buffer (screen drawing). Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("PollInputEvents");
		return IntrinsicResult::Null;
	#endif
		PollInputEvents();
		UpdateJoysticks();
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("PollInputEvents", WithNote(i,
		"Register all input events. Not supported on web"));

	// Load text files
	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
		// Hold the String in a named local: ToString() returns a temporary whose
		// c_str() would otherwise dangle before LoadFileText reads it.
		String fileName;
		if (!fs::LoaderPath(context.GetArg(0), fileName)) return IntrinsicResult::Null;
		char *text = LoadFileText(fileName.c_str());
		if (text == nullptr) return IntrinsicResult::Null;
		String ret(text);
		UnloadFileText(text);
		return IntrinsicResult(ret);
	});
	raylibModule.SetValue("LoadFileText", WithNote(i,
		"Load text data from file as a string, or null if it can't be read"));

	// File system management

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
		// (On web, raylib reaches this through the fetch hook installed by
		// InstallLoadFileHooks, as LoadFileText does.)
		String fileName;
		if (!fs::LoaderPath(context.GetArg(0), fileName)) return IntrinsicResult::Null;
		int dataSize = 0;
		unsigned char* data = LoadFileData(fileName.c_str(), &dataSize);
		if (data == nullptr || dataSize <= 0) return IntrinsicResult::Null;

		Value result = BytesToRawDataValue(data, dataSize);
		UnloadFileData(data);
		return IntrinsicResult(result);
	});
	raylibModule.SetValue("LoadFileData", WithNote(i,
		"Load a file's contents as a RawData, or null if it can't be read"));

	i = Intrinsic::Create("");
	i.AddParam("data");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("UnloadFileData");
		return IntrinsicResult::Null;
	#endif
		Value dataValue = context.GetArg(0);
		BinaryData* rawData = ValueToRawData(dataValue);
		if (rawData == nullptr || rawData->bytes == nullptr) return IntrinsicResult::Null;

		UnloadFileData(rawData->bytes);
		rawData->bytes = nullptr;
		rawData->length = 0;
		rawData->ownsBuffer = false;

		if (dataValue.Type() == ValueType::Map) {
			ValueDict map = dataValue.GetDict();
			map.SetValue(CACHED_KEY("_handle"), Value::Null);   // a handle Value now, not a number
		}

		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadFileData", WithNote(i,
		"Release the buffer of a RawData from LoadFileData(), leaving it empty. Not needed: the "
		"RawData is freed automatically. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.AddParam("data");
	i.AddParam("dataSize", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SaveFileData");
		return IntrinsicResult::Zero;
	#endif
		fs::StagedFile out;   // a disk with no real file gets a temporary to commit
		if (!out.OpenForWrite(context.GetArg(0))) return IntrinsicResult::Zero;
		Value dataValue = context.GetArg(1);
		int dataSize = context.GetArg(2).IntValue();

		std::vector<unsigned char> scratch;
		const unsigned char* bytes = nullptr;
		int byteCount = 0;
		if (!GetBytesFromValue(dataValue, dataSize, scratch, &bytes, &byteCount)) return IntrinsicResult::Zero;

		return IntrinsicResult(out.Commit(SaveFileData(out.Path(), (void*)bytes, byteCount)));
	});
	raylibModule.SetValue("SaveFileData", WithNote(i,
		"Save data (RawData, string, or list of byte values) to file; if dataSize > 0, only that "
		"many bytes are written. Returns true on success. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("data");
	i.AddParam("dataSize");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("ExportDataAsCode");
		return IntrinsicResult::Zero;
	#endif
		Value dataValue = context.GetArg(0);
		int dataSize = context.GetArg(1).IntValue();
		fs::StagedFile out;   // a disk with no real file gets a temporary to commit
		if (!out.OpenForWrite(context.GetArg(2))) return IntrinsicResult::Zero;

		std::vector<unsigned char> scratch;
		const unsigned char* bytes = nullptr;
		int byteCount = 0;
		if (!GetBytesFromValue(dataValue, dataSize, scratch, &bytes, &byteCount)) return IntrinsicResult::Zero;

		return IntrinsicResult(out.Commit(ExportDataAsCode(bytes, byteCount, out.Path())));
	});
	raylibModule.SetValue("ExportDataAsCode", WithNote(i,
		"Export data (RawData, string, or list of byte values) to code (.h); if dataSize > 0, "
		"only that many bytes are exported. Returns true on success. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("text");
	i.set_Code(INTRINSIC_LAMBDA {
		// LoadFileText already returns a MiniScript String, so explicit unload is a no-op.
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadFileText", WithNote(i,
		"Does nothing; LoadFileText() returns an ordinary string, which needs no unloading"));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.AddParam("text");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SaveFileText");
		return IntrinsicResult::Zero;
	#endif
		fs::StagedFile out;   // a disk with no real file gets a temporary to commit
		if (!out.OpenForWrite(context.GetArg(0))) return IntrinsicResult::Zero;
		String text = context.GetArg(1).ToString();
		return IntrinsicResult(out.Commit(SaveFileText(out.Path(), text.c_str())));
	});
	raylibModule.SetValue("SaveFileText", WithNote(i,
		"Save text data to file (write). Returns true on success. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("callback", Value::Null);
	i.set_Code(INTRINSIC_LAMBDA {
		if (fs::RefuseWhenLatched("SetLoadFileDataCallback")) return IntrinsicResult::Null;
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetLoadFileDataCallback");
		return IntrinsicResult::Null;
	#endif
		Value callback = context.GetArg(0);
		if (callback.IsNull()) {
			g_callbackBridgeState.loadFileDataCallback = Value::Null;
			SetScriptLoadFileDataHook(nullptr);
			return IntrinsicResult::Null;
		}
		if (!IsFunctionOrNull(callback)) {
			TraceLog(LOG_ERROR, "SetLoadFileDataCallback: callback must be function or null.");
			return IntrinsicResult::Null;
		}

		g_callbackBridgeState.interpreter = context.vm.GetInterpreter();
		if (IsNull(g_callbackBridgeState.interpreter)) {
			TraceLog(LOG_ERROR, "SetLoadFileDataCallback: interpreter not available.");
			return IntrinsicResult::Null;
		}

		g_callbackBridgeState.loadFileDataCallback = callback;
		SetScriptLoadFileDataHook(MiniScriptLoadFileDataBridge);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetLoadFileDataCallback", WithNote(i,
		"Set custom file binary data loader: a function(fileName) that returns the file's data "
		"(RawData, string, or list of byte values), or null to clear. Refused once sandboxed; not "
		"supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("callback", Value::Null);
	i.set_Code(INTRINSIC_LAMBDA {
		if (fs::RefuseWhenLatched("SetSaveFileDataCallback")) return IntrinsicResult::Null;
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetSaveFileDataCallback");
		return IntrinsicResult::Null;
	#endif
		Value callback = context.GetArg(0);
		if (callback.IsNull()) {
			g_callbackBridgeState.saveFileDataCallback = Value::Null;
			SetSaveFileDataCallback(nullptr);
			return IntrinsicResult::Null;
		}
		if (!IsFunctionOrNull(callback)) {
			TraceLog(LOG_ERROR, "SetSaveFileDataCallback: callback must be function or null.");
			return IntrinsicResult::Null;
		}

		g_callbackBridgeState.interpreter = context.vm.GetInterpreter();
		if (IsNull(g_callbackBridgeState.interpreter)) {
			TraceLog(LOG_ERROR, "SetSaveFileDataCallback: interpreter not available.");
			return IntrinsicResult::Null;
		}

		g_callbackBridgeState.saveFileDataCallback = callback;
		SetSaveFileDataCallback(MiniScriptSaveFileDataBridge);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetSaveFileDataCallback", WithNote(i,
		"Set custom file binary data saver: a function(fileName, data, dataSize), where data is a "
		"RawData, that returns true on success; or null to clear. Refused once sandboxed; not "
		"supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("callback", Value::Null);
	i.set_Code(INTRINSIC_LAMBDA {
		if (fs::RefuseWhenLatched("SetLoadFileTextCallback")) return IntrinsicResult::Null;
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetLoadFileTextCallback");
		return IntrinsicResult::Null;
	#endif
		Value callback = context.GetArg(0);
		if (callback.IsNull()) {
			g_callbackBridgeState.loadFileTextCallback = Value::Null;
			SetScriptLoadFileTextHook(nullptr);
			return IntrinsicResult::Null;
		}
		if (!IsFunctionOrNull(callback)) {
			TraceLog(LOG_ERROR, "SetLoadFileTextCallback: callback must be function or null.");
			return IntrinsicResult::Null;
		}

		g_callbackBridgeState.interpreter = context.vm.GetInterpreter();
		if (IsNull(g_callbackBridgeState.interpreter)) {
			TraceLog(LOG_ERROR, "SetLoadFileTextCallback: interpreter not available.");
			return IntrinsicResult::Null;
		}

		g_callbackBridgeState.loadFileTextCallback = callback;
		SetScriptLoadFileTextHook(MiniScriptLoadFileTextBridge);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetLoadFileTextCallback", WithNote(i,
		"Set custom file text data loader: a function(fileName) that returns the text as a "
		"string, or null to clear. Refused once sandboxed; not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("callback", Value::Null);
	i.set_Code(INTRINSIC_LAMBDA {
		if (fs::RefuseWhenLatched("SetSaveFileTextCallback")) return IntrinsicResult::Null;
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetSaveFileTextCallback");
		return IntrinsicResult::Null;
	#endif
		Value callback = context.GetArg(0);
		if (callback.IsNull()) {
			g_callbackBridgeState.saveFileTextCallback = Value::Null;
			SetSaveFileTextCallback(nullptr);
			return IntrinsicResult::Null;
		}
		if (!IsFunctionOrNull(callback)) {
			TraceLog(LOG_ERROR, "SetSaveFileTextCallback: callback must be function or null.");
			return IntrinsicResult::Null;
		}

		g_callbackBridgeState.interpreter = context.vm.GetInterpreter();
		if (IsNull(g_callbackBridgeState.interpreter)) {
			TraceLog(LOG_ERROR, "SetSaveFileTextCallback: interpreter not available.");
			return IntrinsicResult::Null;
		}

		g_callbackBridgeState.saveFileTextCallback = callback;
		SetSaveFileTextCallback(MiniScriptSaveFileTextBridge);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetSaveFileTextCallback", WithNote(i,
		"Set custom file text data saver: a function(fileName, text) that returns true on "
		"success; or null to clear. Refused once sandboxed; not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.AddParam("fileRename");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("FileRename");
		return IntrinsicResult(-1);
	#endif
		String fileName, fileRename;
		if (fs::HostPathForWrite(context.GetArg(0), fileName)
				&& fs::HostPathForWrite(context.GetArg(1), fileRename)) {
			return IntrinsicResult(FileRename(fileName.c_str(), fileRename.c_str()));
		}
		fs::Resolved rs, rd;
		if (!VirtualPair(context.GetArg(0), context.GetArg(1), true, rs, rd)) return IntrinsicResult(-1);
		return IntrinsicResult(fs::MoveOrCopy(rs.virtualPath, rd.virtualPath, true, true).empty() ? 0 : -1);
	});
	raylibModule.SetValue("FileRename", WithNote(i,
		"Rename file (if it exists); returns 0 on success. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("FileRemove");
		return IntrinsicResult(-1);
	#endif
		String fileName;
		if (fs::HostPathForWrite(context.GetArg(0), fileName)) return IntrinsicResult(FileRemove(fileName.c_str()));
		fs::Resolved r;
		if (!fs::VirtualOnly(context.GetArg(0).ToString(), r, true)) return IntrinsicResult(-1);
		return IntrinsicResult(fs::Delete(r.virtualPath).empty() ? 0 : -1);
	});
	raylibModule.SetValue("FileRemove", WithNote(i,
		"Remove file (if it exists); returns 0 on success. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("srcPath");
	i.AddParam("dstPath");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("FileCopy");
		return IntrinsicResult(-1);
	#endif
		String srcPath, dstPath;
		if (fs::HostPath(context.GetArg(0), srcPath) && fs::HostPathForWrite(context.GetArg(1), dstPath)) {
			return IntrinsicResult(FileCopy(srcPath.c_str(), dstPath.c_str()));
		}
		fs::Resolved rs, rd;
		if (!VirtualPair(context.GetArg(0), context.GetArg(1), false, rs, rd)) return IntrinsicResult(-1);
		if (VirtualMakeDirs(fs::StripFileName(rd.virtualPath)) != 0) return IntrinsicResult(-1);
		return IntrinsicResult(fs::MoveOrCopy(rs.virtualPath, rd.virtualPath, false, true).empty() ? 0 : -1);
	});
	raylibModule.SetValue("FileCopy", WithNote(i,
		"Copy file from one path to another; returns 0 on success. If the destination path does "
		"not exist, it is created. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("srcPath");
	i.AddParam("dstPath");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("FileMove");
		return IntrinsicResult(-1);
	#endif
		String srcPath, dstPath;
		if (fs::HostPathForWrite(context.GetArg(0), srcPath) && fs::HostPathForWrite(context.GetArg(1), dstPath)) {
			return IntrinsicResult(FileMove(srcPath.c_str(), dstPath.c_str()));
		}
		fs::Resolved rs, rd;
		if (!VirtualPair(context.GetArg(0), context.GetArg(1), true, rs, rd)) return IntrinsicResult(-1);
		if (VirtualMakeDirs(fs::StripFileName(rd.virtualPath)) != 0) return IntrinsicResult(-1);
		return IntrinsicResult(fs::MoveOrCopy(rs.virtualPath, rd.virtualPath, true, true).empty() ? 0 : -1);
	});
	raylibModule.SetValue("FileMove", WithNote(i,
		"Move file from one directory to another; returns 0 on success. If destination "
		"directories do not exist, they are created. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.AddParam("search");
	i.AddParam("replacement");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("FileTextReplace");
		return IntrinsicResult(-1);
	#endif
		String fileName;
		String search = context.GetArg(1).ToString();
		String replacement = context.GetArg(2).ToString();
		if (fs::HostPathForWrite(context.GetArg(0), fileName)) {
			return IntrinsicResult(FileTextReplace(fileName.c_str(), search.c_str(), replacement.c_str()));
		}
		fs::Resolved r;
		String text;
		if (!fs::VirtualOnly(context.GetArg(0).ToString(), r, true)) return IntrinsicResult(-1);
		if (!fs::ReadText(r.virtualPath, text)) return IntrinsicResult(-1);
		char* updated = TextReplaceAlloc(text.c_str(), search.c_str(), replacement.c_str());
		if (updated == nullptr) return IntrinsicResult(-1);
		bool saved = fs::WriteText(r.virtualPath, String(updated)).empty();
		MemFree(updated);
		return IntrinsicResult(saved ? 0 : -1);
	});
	raylibModule.SetValue("FileTextReplace", WithNote(i,
		"Replace text in an existing file; returns 0 on success. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.AddParam("search");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("FileTextFindIndex");
		return IntrinsicResult(-1);
	#endif
		String fileName;
		String search = context.GetArg(1).ToString();
		if (fs::HostPath(context.GetArg(0), fileName)) {
			return IntrinsicResult(FileTextFindIndex(fileName.c_str(), search.c_str()));
		}
		fs::Resolved r;
		String text;
		if (!fs::VirtualOnly(context.GetArg(0).ToString(), r)) return IntrinsicResult(-1);
		if (!fs::ReadText(r.virtualPath, text)) return IntrinsicResult(-1);
		const char* found = strstr(text.c_str(), search.c_str());   // a byte index, as raylib's is
		return IntrinsicResult(found == nullptr ? -1 : (int)(found - text.c_str()));
	});
	raylibModule.SetValue("FileTextFindIndex", WithNote(i,
		"Find text index position in an existing file, or -1 if not found. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
		// (On web this sees the in-memory file system, i.e. a preloaded file package.)
		String fileName;
		if (fs::HostPath(context.GetArg(0), fileName)) return IntrinsicResult(FileExists(fileName.c_str()));
		fs::FileInfo info;   // raylib's is true for a directory too
		return IntrinsicResult(VirtualFileInfo(context.GetArg(0), info));
	});
	raylibModule.SetValue("FileExists", WithNote(i,
		"Check if the file exists"));

	i = Intrinsic::Create("");
	i.AddParam("dirPath");
	i.set_Code(INTRINSIC_LAMBDA {
		// (On web this sees the in-memory file system, i.e. a preloaded file package.)
		String dirPath;
		if (fs::HostPath(context.GetArg(0), dirPath)) return IntrinsicResult(DirectoryExists(dirPath.c_str()));
		fs::FileInfo info;
		return IntrinsicResult(VirtualFileInfo(context.GetArg(0), info) && info.isDirectory);
	});
	raylibModule.SetValue("DirectoryExists", WithNote(i,
		"Check if directory path exists"));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetFileLength");
		return IntrinsicResult::Zero;
	#endif
		String fileName;
		if (fs::HostPath(context.GetArg(0), fileName)) return IntrinsicResult(GetFileLength(fileName.c_str()));
		fs::FileInfo info;
		if (!VirtualFileInfo(context.GetArg(0), info) || info.isDirectory) return IntrinsicResult::Zero;
		return IntrinsicResult((double)info.size);
	});
	raylibModule.SetValue("GetFileLength", WithNote(i,
		"Get file length in bytes. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetFileModTime");
		return IntrinsicResult::Zero;
	#endif
		String fileName;
		if (fs::HostPath(context.GetArg(0), fileName)) return IntrinsicResult((double)GetFileModTime(fileName.c_str()));
		fs::FileInfo info;
		if (!VirtualFileInfo(context.GetArg(0), info)) return IntrinsicResult::Zero;
		struct tm t = {};
		if (sscanf(info.date.c_str(), "%d-%d-%d %d:%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday,
				&t.tm_hour, &t.tm_min, &t.tm_sec) != 6) return IntrinsicResult::Zero;
		t.tm_year -= 1900;
		t.tm_mon -= 1;
		t.tm_isdst = -1;   // fs dates are local time
		return IntrinsicResult((double)mktime(&t));
	});
	raylibModule.SetValue("GetFileModTime", WithNote(i,
		"Get file modification time (last write time), in seconds since the Unix epoch. Not "
		"supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
		String fileName = context.GetArg(0).ToString();
		return IntrinsicResult(String(GetFileExtension(fileName.c_str())));
	});
	raylibModule.SetValue("GetFileExtension", WithNote(i,
		"Get the extension of a file name, including the dot (e.g. \".png\"), or \"\" if it has "
		"none"));

	i = Intrinsic::Create("");
	i.AddParam("filePath");
	i.set_Code(INTRINSIC_LAMBDA {
		String filePath = context.GetArg(0).ToString();
		return IntrinsicResult(String(GetFileName(filePath.c_str())));
	});
	raylibModule.SetValue("GetFileName", WithNote(i,
		"Get the file name at the end of a path"));

	i = Intrinsic::Create("");
	i.AddParam("filePath");
	i.set_Code(INTRINSIC_LAMBDA {
		String filePath = context.GetArg(0).ToString();
		return IntrinsicResult(String(GetFileNameWithoutExt(filePath.c_str())));
	});
	raylibModule.SetValue("GetFileNameWithoutExt", WithNote(i,
		"Get the file name at the end of a path, without its last extension"));

	i = Intrinsic::Create("");
	i.AddParam("filePath");
	i.set_Code(INTRINSIC_LAMBDA {
		String filePath = context.GetArg(0).ToString();
		return IntrinsicResult(String(GetDirectoryPath(filePath.c_str())));
	});
	raylibModule.SetValue("GetDirectoryPath", WithNote(i,
		"Get the directory part of a file path"));

	i = Intrinsic::Create("");
	i.AddParam("dirPath");
	i.set_Code(INTRINSIC_LAMBDA {
		String dirPath = context.GetArg(0).ToString();
		return IntrinsicResult(String(GetPrevDirectoryPath(dirPath.c_str())));
	});
	raylibModule.SetValue("GetPrevDirectoryPath", WithNote(i,
		"Get the parent of a directory path"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		if (fs::RefuseWhenSandboxed("GetWorkingDirectory")) return IntrinsicResult(String());
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetWorkingDirectory");
		return IntrinsicResult(String());
	#endif
		return IntrinsicResult(String(GetWorkingDirectory()));
	});
	raylibModule.SetValue("GetWorkingDirectory", WithNote(i,
		"Get the current working directory (\"\" once sandboxed, and on web)"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		if (fs::RefuseWhenSandboxed("GetApplicationDirectory")) return IntrinsicResult(String());
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetApplicationDirectory");
		return IntrinsicResult(String());
	#endif
		return IntrinsicResult(String(GetApplicationDirectory()));
	});
	raylibModule.SetValue("GetApplicationDirectory", WithNote(i,
		"Get the directory of the running application (\"\" once sandboxed, and on web)"));

	i = Intrinsic::Create("");
	i.AddParam("dirPath");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("MakeDirectory");
		return IntrinsicResult(-1);
	#endif
		String dirPath;
		if (fs::HostPathForWrite(context.GetArg(0), dirPath)) return IntrinsicResult(MakeDirectory(dirPath.c_str()));
		fs::Resolved r;
		if (!fs::VirtualOnly(context.GetArg(0).ToString(), r, true)) return IntrinsicResult(-1);
		return IntrinsicResult(VirtualMakeDirs(r.virtualPath));
	});
	raylibModule.SetValue("MakeDirectory", WithNote(i,
		"Create directories (including full path requested); returns 0 on success. Not "
		"supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("dirPath");
	i.set_Code(INTRINSIC_LAMBDA {
		// Returns 0 on success (raylib 6.2 convention), nonzero on failure.
		if (fs::RefuseWhenSandboxed("ChangeDirectory")) return IntrinsicResult(-1);
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("ChangeDirectory");
		return IntrinsicResult(-1);
	#endif
		String dirPath = context.GetArg(0).ToString();
		return IntrinsicResult(ChangeDirectory(dirPath.c_str()));
	});
	raylibModule.SetValue("ChangeDirectory", WithNote(i,
		"Change working directory; returns 0 on success (nonzero on failure). Refused once "
		"sandboxed; not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("path");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("IsPathFile");
		return IntrinsicResult::Zero;
	#endif
		String path;
		if (fs::HostPath(context.GetArg(0), path)) return IntrinsicResult(IsPathFile(path.c_str()));
		fs::FileInfo info;
		return IntrinsicResult(VirtualFileInfo(context.GetArg(0), info) && !info.isDirectory);
	});
	raylibModule.SetValue("IsPathFile", WithNote(i,
		"Check if provided path points to a file. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("path");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("IsPathDirectory");
		return IntrinsicResult::Zero;
	#endif
		String path;
		// raylib 6.2's IsPathDirectory returns true for any path that is not a
		// regular file, including paths that don't exist; require existence too.
		if (fs::HostPath(context.GetArg(0), path)) {
			return IntrinsicResult(IsPathDirectory(path.c_str()) && DirectoryExists(path.c_str()));
		}
		fs::FileInfo info;
		return IntrinsicResult(VirtualFileInfo(context.GetArg(0), info) && info.isDirectory);
	});
	raylibModule.SetValue("IsPathDirectory", WithNote(i,
		"Check if provided path points to an existing directory. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("path");
	i.set_Code(INTRINSIC_LAMBDA {
		// Pure string check on the path as given; no host-path translation.
		String path = context.GetArg(0).ToString();
		return IntrinsicResult(IsPathAbsolute(path.c_str()));
	});
	raylibModule.SetValue("IsPathAbsolute", WithNote(i,
		"Check if provided path is an absolute path"));

	i = Intrinsic::Create("");
	i.AddParam("filePath");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("IsFileHidden");
		return IntrinsicResult::Zero;
	#endif
		String filePath;
		if (fs::HostPath(context.GetArg(0), filePath)) return IntrinsicResult(IsFileHidden(filePath.c_str()));
		// No OS attributes on such a disk: hidden means a leading dot, as raylib
		// decides it on every platform but Windows.
		fs::Resolved r;
		fs::FileInfo info;
		if (!fs::VirtualOnly(context.GetArg(0).ToString(), r) || !fs::GetInfo(r.virtualPath, info)) {
			return IntrinsicResult::Zero;
		}
		String name = fs::GetFileName(r.virtualPath);
		return IntrinsicResult(name.LengthB() > 0 && name.c_str()[0] == '.' && name != "." && name != "..");
	});
	raylibModule.SetValue("IsFileHidden", WithNote(i,
		"Check if file path (file or directory) is hidden by OS. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
		String fileName = context.GetArg(0).ToString();
		return IntrinsicResult(IsFileNameValid(fileName.c_str()));
	});
	raylibModule.SetValue("IsFileNameValid", WithNote(i,
		"Check if file name is valid for the platform/OS"));

	i = Intrinsic::Create("");
	i.AddParam("dirPath");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("LoadDirectoryFiles");
		return IntrinsicResult(Value::make_list(0));
	#endif
		String dirPath = context.GetArg(0).ToString();
		fs::Resolved onDisk;
		if (fs::IsSandboxed() || fs::VirtualOnly(dirPath, onDisk)) {
			// raylib's own version returns real host paths, which must never
			// reach script -- so sandboxed we list through fs and hand back
			// virtual ones.  This is also the only listing that can see /hw.
			String virtualDir;
			ValueList result;
			std::vector<String> names;
			if (fs::ResolvePath(dirPath, virtualDir) && fs::ListDir(virtualDir, names)) {
				for (size_t n = 0; n < names.size(); n++) {
					result.Add(fs::PathCombine(virtualDir, names[n]));
				}
			}
			return IntrinsicResult(DynamicList(result));
		}
		FilePathList files = LoadDirectoryFiles(dirPath.c_str());

		ValueList result;
		for (unsigned int n = 0; n < files.count; n++) result.Add(Value(String(files.paths[n])));
		UnloadDirectoryFiles(files);
		return IntrinsicResult(DynamicList(result));
	});
	raylibModule.SetValue("LoadDirectoryFiles", WithNote(i,
		"Get a list of the paths of files and directories in a directory (not recursive), with "
		"the directory path prepended. Returns an empty list on web"));

	i = Intrinsic::Create("");
	i.AddParam("basePath");
	i.AddParam("filter");
	i.AddParam("scanSubdirs", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		if (fs::RefuseWhenSandboxed("LoadDirectoryFilesEx")) return IntrinsicResult(Value::make_list(0));
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("LoadDirectoryFilesEx");
		return IntrinsicResult(Value::make_list(0));
	#endif
		String basePath = context.GetArg(0).ToString();
		String filter = context.GetArg(1).ToString();
		bool scanSubdirs = context.GetArg(2).IntValue() != 0;

		FilePathList files = LoadDirectoryFilesEx(basePath.c_str(), filter.c_str(), scanSubdirs);
		ValueList result;
		for (unsigned int n = 0; n < files.count; n++) result.Add(Value(String(files.paths[n])));
		UnloadDirectoryFiles(files);
		return IntrinsicResult(DynamicList(result));
	});
	raylibModule.SetValue("LoadDirectoryFilesEx", WithNote(i,
		"Get a list of file paths in a directory, filtered by extension (e.g. \".png;.jpg\"), "
		"optionally scanning subdirectories. Use \"*.*\" to include all files and directories, "
		"\"FILES*\" for only files, or \"DIRS*\" for only directories. Returns an empty list once "
		"sandboxed, and on web"));

	i = Intrinsic::Create("");
	i.AddParam("files");
	i.set_Code(INTRINSIC_LAMBDA {
		// LoadDirectoryFiles* wrappers return plain MiniScript lists and release native memory internally.
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadDirectoryFiles", WithNote(i,
		"Does nothing; LoadDirectoryFiles/LoadDirectoryFilesEx return ordinary lists, which need "
		"no unloading"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("IsFileDropped");
		return IntrinsicResult::Zero;
	#endif
		return IntrinsicResult(IsFileDropped());
	});
	raylibModule.SetValue("IsFileDropped", WithNote(i,
		"Check if file has been dropped into window. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		if (fs::RefuseWhenSandboxed("LoadDroppedFiles")) return IntrinsicResult(Value::make_list(0));
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("LoadDroppedFiles");
		return IntrinsicResult(Value::make_list(0));
	#endif
		FilePathList files = LoadDroppedFiles();
		ValueList result;
		for (unsigned int n = 0; n < files.count; n++) result.Add(Value(String(files.paths[n])));
		UnloadDroppedFiles(files);
		return IntrinsicResult(DynamicList(result));
	});
	raylibModule.SetValue("LoadDroppedFiles", WithNote(i,
		"Get a list of the paths of files dropped into the window. Returns an empty list once "
		"sandboxed, and on web"));

	i = Intrinsic::Create("");
	i.AddParam("files");
	i.set_Code(INTRINSIC_LAMBDA {
		// LoadDroppedFiles wrapper returns a plain MiniScript list and releases native memory internally.
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadDroppedFiles", WithNote(i,
		"Does nothing; LoadDroppedFiles returns an ordinary list, which needs no unloading"));

	i = Intrinsic::Create("");
	i.AddParam("dirPath");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetDirectoryFileCount");
		return IntrinsicResult::Zero;
	#endif
		String dirPath = context.GetArg(0).ToString();
		fs::Resolved onDisk;
		if (fs::IsSandboxed() || fs::VirtualOnly(dirPath, onDisk)) {
			String virtualDir;
			std::vector<String> names;
			if (!fs::ResolvePath(dirPath, virtualDir)) return IntrinsicResult::Zero;
			if (!fs::ListDir(virtualDir, names)) return IntrinsicResult::Zero;
			return IntrinsicResult((int)names.size());
		}
		return IntrinsicResult((int)GetDirectoryFileCount(dirPath.c_str()));
	});
	raylibModule.SetValue("GetDirectoryFileCount", WithNote(i,
		"Get the number of files and directories in a directory (0 on web)"));

	i = Intrinsic::Create("");
	i.AddParam("basePath");
	i.AddParam("filter");
	i.AddParam("scanSubdirs", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		if (fs::RefuseWhenSandboxed("GetDirectoryFileCountEx")) return IntrinsicResult::Zero;
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("GetDirectoryFileCountEx");
		return IntrinsicResult::Zero;
	#endif
		String basePath = context.GetArg(0).ToString();
		String filter = context.GetArg(1).ToString();
		bool scanSubdirs = context.GetArg(2).IntValue() != 0;
		return IntrinsicResult((int)GetDirectoryFileCountEx(basePath.c_str(), filter.c_str(), scanSubdirs));
	});
	raylibModule.SetValue("GetDirectoryFileCountEx", WithNote(i,
		"Count the files in a directory with the given extensions (e.g. \".png;.jpg\"; include "
		"\"DIR\" to count directories too), optionally searching subdirectories. Returns 0 once "
		"sandboxed, and on web"));

	// Compression and encoding helpers

	i = Intrinsic::Create("");
	i.AddParam("data");
	i.AddParam("dataSize", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Value dataValue = context.GetArg(0);
		int dataSize = context.GetArg(1).IntValue();

		std::vector<unsigned char> scratch;
		const unsigned char* bytes = nullptr;
		int byteCount = 0;
		if (!GetBytesFromValue(dataValue, dataSize, scratch, &bytes, &byteCount)) return IntrinsicResult::Null;

		int compSize = 0;
		unsigned char* compressed = CompressData(bytes, byteCount, &compSize);
		if (compressed == nullptr || compSize <= 0) return IntrinsicResult::Null;

		Value result = BytesToRawDataValue(compressed, compSize);
		MemFree(compressed);
		return IntrinsicResult(result);
	});
	raylibModule.SetValue("CompressData", WithNote(i,
		"Compress data with DEFLATE: a RawData, a string, or a list of byte values; dataSize, if "
		"given, uses only that many bytes. Returns a RawData, or null"));

	i = Intrinsic::Create("");
	i.AddParam("compData");
	i.AddParam("compDataSize", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Value compDataValue = context.GetArg(0);
		int compDataSize = context.GetArg(1).IntValue();

		std::vector<unsigned char> scratch;
		const unsigned char* bytes = nullptr;
		int byteCount = 0;
		if (!GetBytesFromValue(compDataValue, compDataSize, scratch, &bytes, &byteCount)) return IntrinsicResult::Null;

		int outSize = 0;
		unsigned char* decompressed = DecompressData(bytes, byteCount, &outSize);
		if (decompressed == nullptr || outSize <= 0) return IntrinsicResult::Null;

		Value result = BytesToRawDataValue(decompressed, outSize);
		MemFree(decompressed);
		return IntrinsicResult(result);
	});
	raylibModule.SetValue("DecompressData", WithNote(i,
		"Decompress DEFLATE data (as from CompressData): a RawData, a string, or a list of byte "
		"values; compDataSize, if given, uses only that many bytes. Returns a RawData, or null"));

	i = Intrinsic::Create("");
	i.AddParam("text");
	i.set_Code(INTRINSIC_LAMBDA {
		String text = context.GetArg(0).ToString();
		int outputSize = 0;
		unsigned char* decoded = DecodeDataBase64(text.c_str(), &outputSize);
		if (decoded == nullptr || outputSize <= 0) return IntrinsicResult::Null;

		Value result = BytesToRawDataValue(decoded, outputSize);
		MemFree(decoded);
		return IntrinsicResult(result);
	});
	raylibModule.SetValue("DecodeDataBase64", WithNote(i,
		"Decode a Base64 string into a RawData, or null"));

	i = Intrinsic::Create("");
	i.AddParam("data");
	i.AddParam("dataSize", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Value dataValue = context.GetArg(0);
		int dataSize = context.GetArg(1).IntValue();

		std::vector<unsigned char> scratch;
		const unsigned char* bytes = nullptr;
		int byteCount = 0;
		if (!GetBytesFromValue(dataValue, dataSize, scratch, &bytes, &byteCount)) return IntrinsicResult::Zero;

		return IntrinsicResult((int)ComputeCRC32((unsigned char*)bytes, byteCount));
	});
	raylibModule.SetValue("ComputeCRC32", WithNote(i,
		"Compute the CRC32 checksum of data: a RawData, a string, or a list of byte values; "
		"dataSize, if given, uses only that many bytes"));

	i = Intrinsic::Create("");
	i.AddParam("data");
	i.AddParam("dataSize", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Value dataValue = context.GetArg(0);
		int dataSize = context.GetArg(1).IntValue();

		std::vector<unsigned char> scratch;
		const unsigned char* bytes = nullptr;
		int byteCount = 0;
		if (!GetBytesFromValue(dataValue, dataSize, scratch, &bytes, &byteCount)) return IntrinsicResult::Null;

		unsigned int* hash = ComputeMD5((unsigned char*)bytes, byteCount);
		if (hash == nullptr) return IntrinsicResult::Null;

		ValueList result;
		for (int n = 0; n < 4; n++) result.Add(Value((double)hash[n]));
		return IntrinsicResult(DynamicList(result));
	});
	raylibModule.SetValue("ComputeMD5", WithNote(i,
		"Compute the MD5 hash of data (as for ComputeCRC32), as a list of four 32-bit integers"));

	i = Intrinsic::Create("");
	i.AddParam("data");
	i.AddParam("dataSize", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Value dataValue = context.GetArg(0);
		int dataSize = context.GetArg(1).IntValue();

		std::vector<unsigned char> scratch;
		const unsigned char* bytes = nullptr;
		int byteCount = 0;
		if (!GetBytesFromValue(dataValue, dataSize, scratch, &bytes, &byteCount)) return IntrinsicResult::Null;

		unsigned int* hash = ComputeSHA1((unsigned char*)bytes, byteCount);
		if (hash == nullptr) return IntrinsicResult::Null;

		ValueList result;
		for (int n = 0; n < 5; n++) result.Add(Value((double)hash[n]));
		return IntrinsicResult(DynamicList(result));
	});
	raylibModule.SetValue("ComputeSHA1", WithNote(i,
		"Compute the SHA-1 hash of data (as for ComputeCRC32), as a list of five 32-bit integers"));

	i = Intrinsic::Create("");
	i.AddParam("data");
	i.AddParam("dataSize", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Value dataValue = context.GetArg(0);
		int dataSize = context.GetArg(1).IntValue();

		std::vector<unsigned char> scratch;
		const unsigned char* bytes = nullptr;
		int byteCount = 0;
		if (!GetBytesFromValue(dataValue, dataSize, scratch, &bytes, &byteCount)) return IntrinsicResult::Null;

		unsigned int* hash = ComputeSHA256((unsigned char*)bytes, byteCount);
		if (hash == nullptr) return IntrinsicResult::Null;

		ValueList result;
		for (int n = 0; n < 8; n++) result.Add(Value((double)hash[n]));
		return IntrinsicResult(DynamicList(result));
	});
	raylibModule.SetValue("ComputeSHA256", WithNote(i,
		"Compute the SHA-256 hash of data (as for ComputeCRC32), as a list of eight 32-bit integers"));

	// Automation events functions

	i = Intrinsic::Create("");
	i.AddParam("fileName", String());
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("LoadAutomationEventList");
		return IntrinsicResult::Null;
	#endif
		// An empty name means "start a new empty list", so only resolve a name
		// that was actually given.
		String nameArg = context.GetArg(0).ToString();
		// raylib reads the file itself (fopen), so a disk with no real file
		// supplies a temporary copy.
		fs::StagedFile in;
		if (nameArg.LengthB() > 0 && !in.OpenForRead(Value(nameArg))) return IntrinsicResult::Null;
		const char* fileNamePtr = nameArg.LengthB() > 0 ? in.Path() : nullptr;
		AutomationEventList list = LoadAutomationEventList(fileNamePtr);
		return IntrinsicResult(AutomationEventListToValue(list));
	});
	raylibModule.SetValue("LoadAutomationEventList", WithNote(i,
		"Load automation events list from file, or pass no file name (\"\") for a new empty list "
		"(capacity MAX_AUTOMATION_EVENTS). Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("list");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("UnloadAutomationEventList");
		return IntrinsicResult::Null;
	#endif
		Value listValue = context.GetArg(0);
		AutomationEventList* listPtr = GetAutomationEventListPtr(listValue);
		if (listPtr == nullptr) return IntrinsicResult::Null;
		if (listPtr == activeAutomationEventListPtr) SetActiveAutomationEventList(Value::Null, nullptr);
		AutomationEventList list;
		TakeResource(listValue, &list);

		UnloadAutomationEventList(list);

		if (listValue.Type() == ValueType::Map) {
			ValueDict map = listValue.GetDict();
			map.SetValue(CACHED_KEY("capacity"), Value::zero);
			map.SetValue(CACHED_KEY("count"), Value::zero);
			map.SetValue(CACHED_KEY("events"), Value::make_list(0));
		}

		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadAutomationEventList", WithNote(i,
		"Unload automation events list, leaving it empty. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("list");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("ExportAutomationEventList");
		return IntrinsicResult::Zero;
	#endif
		Value listValue = context.GetArg(0);
		fs::StagedFile out;   // a disk with no real file gets a temporary to commit
		if (!out.OpenForWrite(context.GetArg(1))) return IntrinsicResult::Zero;

		AutomationEventList* listPtr = GetAutomationEventListPtr(listValue);
		if (listPtr != nullptr) return IntrinsicResult(out.Commit(ExportAutomationEventList(*listPtr, out.Path())));

		if (listValue.Type() != ValueType::Map) return IntrinsicResult::Zero;

		ValueDict map = listValue.GetDict();
		Value eventsValue = map.Lookup(CACHED_KEY("events"), Value::Null);
		if (eventsValue.Type() != ValueType::List) return IntrinsicResult::Zero;

		ValueList eventsList = eventsValue.GetList();
		std::vector<AutomationEvent> events;
		events.reserve(eventsList.Count());
		for (int n = 0; n < eventsList.Count(); n++) events.push_back(ValueToAutomationEvent(eventsList[n]));

		AutomationEventList list = {0};
		list.count = (unsigned int)events.size();
		list.capacity = (unsigned int)events.size();
		list.events = events.empty() ? nullptr : events.data();
		return IntrinsicResult(out.Commit(ExportAutomationEventList(list, out.Path())));
	});
	raylibModule.SetValue("ExportAutomationEventList", WithNote(i,
		"Export automation events list as text file; returns true on success. Not supported on "
		"web"));

	i = Intrinsic::Create("");
	i.AddParam("list", Value::Null);
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetAutomationEventList");
		return IntrinsicResult::Null;
	#endif
		Value listValue = context.GetArg(0);
		if (listValue.IsNull()) {
			SetActiveAutomationEventList(Value::Null, nullptr);
			return IntrinsicResult::Null;
		}

		AutomationEventList* listPtr = GetAutomationEventListPtr(listValue);
		if (listPtr == nullptr) return IntrinsicResult::Null;

		SetActiveAutomationEventList(listValue, listPtr);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetAutomationEventList", WithNote(i,
		"Set up automation event list to record to (null to clear). Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("frame");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetAutomationEventBaseFrame");
		return IntrinsicResult::Null;
	#endif
		int frame = context.GetArg(0).IntValue();
		SetAutomationEventBaseFrame(frame);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetAutomationEventBaseFrame", WithNote(i,
		"Set automation event internal base frame to start recording. Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("StartAutomationEventRecording");
		return IntrinsicResult::Null;
	#endif
		StartAutomationEventRecording();
		automationEventRecording = true;
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("StartAutomationEventRecording", WithNote(i,
		"Start recording automation events (an automation event list must be set with "
		"SetAutomationEventList). Not supported on web"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("StopAutomationEventRecording");
		return IntrinsicResult::Null;
	#endif
		StopAutomationEventRecording();
		automationEventRecording = false;
		SyncAutomationEventListValue(activeAutomationEventListMap);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("StopAutomationEventRecording", WithNote(i,
		"Stop recording automation events. Not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("event");
	i.set_Code(INTRINSIC_LAMBDA {
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("PlayAutomationEvent");
		return IntrinsicResult::Null;
	#endif
		AutomationEvent event = ValueToAutomationEvent(context.GetArg(0));
		PlayAutomationEvent(event);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("PlayAutomationEvent", WithNote(i,
		"Play a recorded automation event. Not supported on web"));

	// Random number generation
	i = Intrinsic::Create("");
	i.AddParam("seed");
	i.set_Code(INTRINSIC_LAMBDA {
		unsigned int seed = (unsigned int)context.GetArg(0).IntValue();
		SetRandomSeed(seed);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetRandomSeed", WithNote(i,
		"Set the seed for the random number generator"));

	i = Intrinsic::Create("");
	i.AddParam("min");
	i.AddParam("max");
	i.set_Code(INTRINSIC_LAMBDA {
		int min = context.GetArg(0).IntValue();
		int max = context.GetArg(1).IntValue();
		return IntrinsicResult(GetRandomValue(min, max));
	});
	raylibModule.SetValue("GetRandomValue", WithNote(i,
		"Get a random value between min and max included"));

	i = Intrinsic::Create("");
	i.AddParam("count");
	i.AddParam("min");
	i.AddParam("max");
	i.set_Code(INTRINSIC_LAMBDA {
		unsigned int count = (unsigned int)context.GetArg(0).IntValue();
		int min = context.GetArg(1).IntValue();
		int max = context.GetArg(2).IntValue();

		int* sequence = LoadRandomSequence(count, min, max);
		if (sequence == nullptr) return IntrinsicResult::Null;

		ValueList result;
		for (unsigned int i = 0; i < count; i++) {
			result.Add(Value(sequence[i]));
		}
		UnloadRandomSequence(sequence);
		return IntrinsicResult(DynamicList(result));
	});
	raylibModule.SetValue("LoadRandomSequence", WithNote(i,
		"Get a list of count random integers between min and max (inclusive), with no values "
		"repeated"));

	i = Intrinsic::Create("");
	i.AddParam("sequence", Value::Null);
	i.set_Code(INTRINSIC_LAMBDA {
		// LoadRandomSequence wrapper returns a plain MiniScript list and unloads native memory immediately.
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadRandomSequence", WithNote(i,
		"Does nothing; LoadRandomSequence returns an ordinary list, which needs no unloading"));

	// Logging and tracing

	i = Intrinsic::Create("");
	i.AddParam("logLevel");
	i.set_Code(INTRINSIC_LAMBDA {
		int logLevel = context.GetArg(0).IntValue();
		SetTraceLogLevel(logLevel);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetTraceLogLevel", WithNote(i,
		"Set the lowest level of raylib log message to print: LOG_ALL, LOG_TRACE, LOG_DEBUG, LOG_INFO "
		"(the default), LOG_WARNING, LOG_ERROR, LOG_FATAL or LOG_NONE"));

	i = Intrinsic::Create("");
	i.AddParam("callback", Value::Null);
	i.set_Code(INTRINSIC_LAMBDA {
		// raylib's messages carry real host paths; see MiniScriptTraceLogBridge.
		if (fs::RefuseWhenLatched("SetTraceLogCallback")) return IntrinsicResult::Null;
	#ifdef PLATFORM_WEB
		PrintWebNotSupported("SetTraceLogCallback");
		return IntrinsicResult::Null;
	#endif
		Value callback = context.GetArg(0);
		if (callback.IsNull()) {
			g_callbackBridgeState.traceLogCallback = Value::Null;
			g_callbackBridgeState.invokingTraceLogCallback = false;
			SetTraceLogCallback(nullptr);
			return IntrinsicResult::Null;
		}
		if (!IsFunctionOrNull(callback)) {
			fprintf(stderr, "SetTraceLogCallback: callback must be function or null.\n");
			return IntrinsicResult::Null;
		}

		g_callbackBridgeState.interpreter = context.vm.GetInterpreter();
		if (IsNull(g_callbackBridgeState.interpreter)) {
			fprintf(stderr, "SetTraceLogCallback: interpreter not available.\n");
			return IntrinsicResult::Null;
		}

		g_callbackBridgeState.traceLogCallback = callback;
		g_callbackBridgeState.invokingTraceLogCallback = false;
		SetTraceLogCallback(MiniScriptTraceLogBridge);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetTraceLogCallback", WithNote(i,
		"Set custom trace log handler: a function(logLevel, text), or null to restore default "
		"logging. Refused once sandboxed, and an earlier handler stops receiving messages then; "
		"not supported on web"));

	i = Intrinsic::Create("");
	i.AddParam("logLevel");
	i.AddParam("text");
	i.set_Code(INTRINSIC_LAMBDA {
		int logLevel = context.GetArg(0).IntValue();
		String text = context.GetArg(1).ToString();
		TraceLog(logLevel, "%s", text.c_str());
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("TraceLog", WithNote(i,
		"Log a message at the given level (LOG_INFO, LOG_WARNING, LOG_ERROR, LOG_DEBUG...)"));
}
