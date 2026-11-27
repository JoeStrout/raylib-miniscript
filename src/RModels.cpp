#include "RaylibIntrinsics.h"
#include "RaylibTypes.h"
#include "FileSystem.h"
#include "RawData.h"
#include "raylib.h"
#include "raymath.h"
#include "miniscript.h"
#include "macros.h"
#include <vector>
#include <cstdio>
#include <cstring>

using namespace MiniScript;

// Size of every Material's maps array (set privately in raylib's rmodels.c).
#ifndef MAX_MATERIAL_MAPS
#define MAX_MATERIAL_MAPS 12
#endif

static Mesh* GetMeshPtr(Value value) {
	return ResourcePtr<Mesh>(value);
}

static Material* GetMaterialPtr(Value value) {
	return ResourcePtr<Material>(value);
}

static Model* GetModelPtr(Value value) {
	return ResourcePtr<Model>(value);
}

// Record, in the model map's `groupKey` sub-map under `key`, a resource map the
// model's materials now use.  raylib's UnloadModel never unloads material
// shaders or textures, so the script keeps ownership of them; this reference
// just keeps an auto-unloading resource from being collected while the model
// still draws with it.
static void KeepModelMaterialRef(Value modelValue, const char* groupKey, Value key, Value resource) {
	ValueDict modelMap = modelValue.GetDict();
	Value group = modelMap.Lookup(String(groupKey), Value::Null);
	if (group.Type() != ValueType::Map) {
		ValueDict groupMap;
		group = DynamicMap(groupMap);
		modelMap.SetValue(String(groupKey), group);
	}
	group.GetDict().SetValue(key, resource);
}

// Layout of each mesh vertex buffer, by the index UpdateMeshBuffer and
// GetMeshBuffer take (raylib's RL_DEFAULT_SHADER_ATTRIB_LOCATION_* order).
enum class MeshElem { Float, UByte, UShort };
struct MeshBufferLayout { int components; MeshElem elem; };
static bool GetMeshBufferLayout(int index, MeshBufferLayout* out) {
	switch (index) {
		case 0: *out = {3, MeshElem::Float}; return true;	// vertices
		case 1: *out = {2, MeshElem::Float}; return true;	// texcoords
		case 2: *out = {3, MeshElem::Float}; return true;	// normals
		case 3: *out = {4, MeshElem::UByte}; return true;	// colors
		case 4: *out = {4, MeshElem::Float}; return true;	// tangents
		case 5: *out = {2, MeshElem::Float}; return true;	// texcoords2
		case 6: *out = {1, MeshElem::UShort}; return true;	// indices
		case 7: *out = {4, MeshElem::UByte}; return true;	// boneIndices
		case 8: *out = {4, MeshElem::Float}; return true;	// boneWeights
		default: return false;
	}
}

static int MeshElemSize(MeshElem elem) {
	switch (elem) {
		case MeshElem::UByte: return 1;
		case MeshElem::UShort: return 2;
		default: return 4;
	}
}

static void AppendMeshNumber(std::vector<unsigned char>& bytes, MeshElem elem, double value) {
	switch (elem) {
		case MeshElem::UByte: {
			unsigned char v = (unsigned char)value;
			bytes.push_back(v);
			break;
		}
		case MeshElem::UShort: {
			unsigned short v = (unsigned short)value;
			const unsigned char* p = (const unsigned char*)&v;
			bytes.insert(bytes.end(), p, p + sizeof(v));
			break;
		}
		default: {
			float v = (float)value;
			const unsigned char* p = (const unsigned char*)&v;
			bytes.insert(bytes.end(), p, p + sizeof(v));
			break;
		}
	}
}

// Pack mesh buffer data given as RawData (raw bytes, used as is), a flat list
// of numbers, or a list of vectors/colors (one per vertex) into the buffer's
// element type.  Sets *outCount to the number of elements (numbers) packed;
// a null value packs nothing.  Returns false with *err set on bad data.
static bool PackMeshData(Value value, MeshBufferLayout layout,
		std::vector<unsigned char>& bytes, int* outCount, String* err) {
	bytes.clear();
	*outCount = 0;
	if (value.IsNull()) return true;
	int elemSize = MeshElemSize(layout.elem);

	if (value.Type() == ValueType::Map) {
		BinaryData* raw = ValueToRawData(value);
		if (raw == nullptr) { *err = "expected a list or RawData"; return false; }
		if (raw->bytes == nullptr || raw->length <= 0) return true;
		if (raw->length % elemSize != 0) { *err = "RawData length is not a whole number of elements"; return false; }
		const unsigned char* p = (const unsigned char*)raw->bytes;
		bytes.assign(p, p + raw->length);
		*outCount = raw->length / elemSize;
		return true;
	}

	if (value.Type() != ValueType::List) { *err = "expected a list or RawData"; return false; }
	ValueList list = value.GetList();
	bytes.reserve(list.Count() * layout.components * elemSize);
	for (int n = 0; n < list.Count(); n++) {
		Value item = list[n];
		if (item.Type() == ValueType::Map || item.Type() == ValueType::List) {
			// One vector (or color) per vertex
			if (layout.components == 1) { *err = "expected a flat list of numbers"; return false; }
			if (layout.elem == MeshElem::UByte) {
				Color c = ValueToColor(item);
				AppendMeshNumber(bytes, layout.elem, c.r);
				AppendMeshNumber(bytes, layout.elem, c.g);
				AppendMeshNumber(bytes, layout.elem, c.b);
				AppendMeshNumber(bytes, layout.elem, c.a);
			} else if (layout.components == 2) {
				Vector2 v = ValueToVector2(item);
				AppendMeshNumber(bytes, layout.elem, v.x);
				AppendMeshNumber(bytes, layout.elem, v.y);
			} else if (layout.components == 3) {
				Vector3 v = ValueToVector3(item);
				AppendMeshNumber(bytes, layout.elem, v.x);
				AppendMeshNumber(bytes, layout.elem, v.y);
				AppendMeshNumber(bytes, layout.elem, v.z);
			} else {
				Vector4 v = ValueToVector4(item);
				AppendMeshNumber(bytes, layout.elem, v.x);
				AppendMeshNumber(bytes, layout.elem, v.y);
				AppendMeshNumber(bytes, layout.elem, v.z);
				AppendMeshNumber(bytes, layout.elem, v.w);
			}
			*outCount += layout.components;
		} else {
			double d = item.DoubleValue();
			if (layout.elem == MeshElem::UShort && (d < 0 || d > 65535)) {
				*err = "index out of range 0-65535";
				return false;
			}
			AppendMeshNumber(bytes, layout.elem, d);
			*outCount += 1;
		}
	}
	return true;
}

// Copy packed bytes into a buffer from raylib's allocator (UnloadMesh frees it).
template<typename T> static T* MeshAllocCopy(const std::vector<unsigned char>& bytes) {
	if (bytes.empty()) return nullptr;
	void* p = MemAlloc((unsigned int)bytes.size());
	memcpy(p, bytes.data(), bytes.size());
	return (T*)p;
}

// The map UnloadModelAnimations is given: the list LoadModelAnimations
// returned, or any one entry of it (all share the array's handle).
static Value ModelAnimationArrayMap(Value value) {
	if (value.Type() == ValueType::List) {
		ValueList list = value.GetList();
		if (list.Count() == 0) return Value::Null;
		return list[0];
	}
	return value;
}

static Value ModelAnimationArrayItemToValue(Value arrayHandle, const ModelAnimation& anim, int index) {
	rcModelAnimation++;
	ValueDict map;
	map.SetValue(Value::magicIsA, ModelAnimationClass());
	map.SetValue(CACHED_KEY("_handle"), arrayHandle);
	map.SetValue(CACHED_KEY("name"), Value(String(anim.name)));
	map.SetValue(CACHED_KEY("boneCount"), Value(anim.boneCount));
	map.SetValue(CACHED_KEY("keyframeCount"), Value(anim.keyframeCount));
	map.SetValue(CACHED_KEY("_arrayIndex"), Value(index));
	return DynamicMap(map);
}

static void SyncMaterialShaderMetadata(Value materialValue, Shader shader) {
	if (materialValue.Type() != ValueType::Map) return;
	ValueDict map = materialValue.GetDict();
	map.SetValue(CACHED_KEY("shaderId"), Value((int)shader.id));
	Value shaderValue = ShaderToValue(shader);
	MarkBorrowed(shaderValue, materialValue);		// UnloadMaterial unloads it
	map.SetValue(CACHED_KEY("shader"), shaderValue);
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

void AddRModelsMethods(ValueDict& raylibModule) {
	Intrinsic i;

	// Basic geometric 3D drawing

	i = Intrinsic::Create("");
	i.AddParam("startPos");
	i.AddParam("endPos");
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 startPos = ValueToVector3(context.GetArg(0));
		Vector3 endPos = ValueToVector3(context.GetArg(1));
		Color color = ValueToColor(context.GetArg(2));
		DrawLine3D(startPos, endPos, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawLine3D", WithNote(i,
		"Draw a line in 3D world space"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 position = ValueToVector3(context.GetArg(0));
		Color color = ValueToColor(context.GetArg(1));
		DrawPoint3D(position, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawPoint3D", WithNote(i,
		"Draw a point in 3D space (actually a very short line, as OpenGL ES 2.0 does not support "
		"point mode drawing)"));

	i = Intrinsic::Create("");
	i.AddParam("center");
	i.AddParam("radius", Value(1.0));
	i.AddParam("rotationAxis", Vector3ToValue(Vector3{0, 1, 0}));
	i.AddParam("rotationAngle", Value::zero);
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 center = ValueToVector3(context.GetArg(0));
		float radius = context.GetArg(1).FloatValue();
		Vector3 rotationAxis = ValueToVector3(context.GetArg(2));
		float rotationAngle = context.GetArg(3).FloatValue();
		Color color = ValueToColor(context.GetArg(4));
		DrawCircle3D(center, radius, rotationAxis, rotationAngle, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawCircle3D", WithNote(i,
		"Draw a circle in 3D world space, rotated rotationAngle degrees around rotationAxis"));

	i = Intrinsic::Create("");
	i.AddParam("v1");
	i.AddParam("v2");
	i.AddParam("v3");
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 v1 = ValueToVector3(context.GetArg(0));
		Vector3 v2 = ValueToVector3(context.GetArg(1));
		Vector3 v3 = ValueToVector3(context.GetArg(2));
		Color color = ValueToColor(context.GetArg(3));
		DrawTriangle3D(v1, v2, v3, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawTriangle3D", WithNote(i,
		"Draw a color-filled triangle (vertices in counter-clockwise order!)"));

	i = Intrinsic::Create("");
	i.AddParam("points");
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Value pointsValue = context.GetArg(0);
		if (pointsValue.Type() != ValueType::List) return IntrinsicResult::Null;
		ValueList pointsList = pointsValue.GetList();
		int pointCount = pointsList.Count();
		if (pointCount < 3) return IntrinsicResult::Null;

		std::vector<Vector3> points;
		points.reserve(pointCount);
		for (int n = 0; n < pointCount; n++) points.push_back(ValueToVector3(pointsList[n]));

		Color color = ValueToColor(context.GetArg(1));
		DrawTriangleStrip3D(points.data(), pointCount, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawTriangleStrip3D", WithNote(i,
		"Draw a triangle strip defined by a list of points (at least 3)"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("width", Value(1.0));
	i.AddParam("height", Value(1.0));
	i.AddParam("length", Value(1.0));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 position = ValueToVector3(context.GetArg(0));
		float width = context.GetArg(1).FloatValue();
		float height = context.GetArg(2).FloatValue();
		float length = context.GetArg(3).FloatValue();
		Color color = ValueToColor(context.GetArg(4));
		DrawCube(position, width, height, length, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawCube", WithNote(i,
		"Draw a cube; position is its center"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("size", Vector3ToValue(Vector3{1, 1, 1}));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 position = ValueToVector3(context.GetArg(0));
		Vector3 size = ValueToVector3(context.GetArg(1));
		Color color = ValueToColor(context.GetArg(2));
		DrawCubeV(position, size, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawCubeV", WithNote(i,
		"Draw a cube, with its size given as a vector; position is its center"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("width", Value(1.0));
	i.AddParam("height", Value(1.0));
	i.AddParam("length", Value(1.0));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 position = ValueToVector3(context.GetArg(0));
		float width = context.GetArg(1).FloatValue();
		float height = context.GetArg(2).FloatValue();
		float length = context.GetArg(3).FloatValue();
		Color color = ValueToColor(context.GetArg(4));
		DrawCubeWires(position, width, height, length, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawCubeWires", WithNote(i,
		"Draw cube wires; position is the cube's center"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("size", Vector3ToValue(Vector3{1, 1, 1}));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 position = ValueToVector3(context.GetArg(0));
		Vector3 size = ValueToVector3(context.GetArg(1));
		Color color = ValueToColor(context.GetArg(2));
		DrawCubeWiresV(position, size, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawCubeWiresV", WithNote(i,
		"Draw cube wires, with the size given as a vector; position is the cube's center"));

	i = Intrinsic::Create("");
	i.AddParam("centerPos");
	i.AddParam("radius", Value(1.0));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 centerPos = ValueToVector3(context.GetArg(0));
		float radius = context.GetArg(1).FloatValue();
		Color color = ValueToColor(context.GetArg(2));
		DrawSphere(centerPos, radius, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawSphere", WithNote(i,
		"Draw sphere"));

	i = Intrinsic::Create("");
	i.AddParam("centerPos");
	i.AddParam("radius", Value(1.0));
	i.AddParam("rings", Value(16));
	i.AddParam("slices", Value(16));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 centerPos = ValueToVector3(context.GetArg(0));
		float radius = context.GetArg(1).FloatValue();
		int rings = context.GetArg(2).IntValue();
		int slices = context.GetArg(3).IntValue();
		Color color = ValueToColor(context.GetArg(4));
		DrawSphereEx(centerPos, radius, rings, slices, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawSphereEx", WithNote(i,
		"Draw sphere with defined rings and slices"));

	i = Intrinsic::Create("");
	i.AddParam("centerPos");
	i.AddParam("radius", Value(1.0));
	i.AddParam("rings", Value(16));
	i.AddParam("slices", Value(16));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 centerPos = ValueToVector3(context.GetArg(0));
		float radius = context.GetArg(1).FloatValue();
		int rings = context.GetArg(2).IntValue();
		int slices = context.GetArg(3).IntValue();
		Color color = ValueToColor(context.GetArg(4));
		DrawSphereWires(centerPos, radius, rings, slices, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawSphereWires", WithNote(i,
		"Draw sphere wires"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("radiusTop", Value(1.0));
	i.AddParam("radiusBottom", Value(1.0));
	i.AddParam("height", Value(2.0));
	i.AddParam("sides", Value(16));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 position = ValueToVector3(context.GetArg(0));
		float radiusTop = context.GetArg(1).FloatValue();
		float radiusBottom = context.GetArg(2).FloatValue();
		float height = context.GetArg(3).FloatValue();
		int sides = context.GetArg(4).IntValue();
		Color color = ValueToColor(context.GetArg(5));
		DrawCylinder(position, radiusTop, radiusBottom, height, sides, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawCylinder", WithNote(i,
		"Draw a cylinder. It can also be used for pyramids and cones"));

	i = Intrinsic::Create("");
	i.AddParam("startPos");
	i.AddParam("endPos");
	i.AddParam("startRadius", Value(1.0));
	i.AddParam("endRadius", Value(1.0));
	i.AddParam("sides", Value(16));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 startPos = ValueToVector3(context.GetArg(0));
		Vector3 endPos = ValueToVector3(context.GetArg(1));
		float startRadius = context.GetArg(2).FloatValue();
		float endRadius = context.GetArg(3).FloatValue();
		int sides = context.GetArg(4).IntValue();
		Color color = ValueToColor(context.GetArg(5));
		DrawCylinderEx(startPos, endPos, startRadius, endRadius, sides, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawCylinderEx", WithNote(i,
		"Draw a cylinder with base at startPos and top at endPos. It can also be used for "
		"pyramids and cones"));

	i = Intrinsic::Create("");
	i.AddParam("position");
	i.AddParam("radiusTop", Value(1.0));
	i.AddParam("radiusBottom", Value(1.0));
	i.AddParam("height", Value(2.0));
	i.AddParam("sides", Value(16));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 position = ValueToVector3(context.GetArg(0));
		float radiusTop = context.GetArg(1).FloatValue();
		float radiusBottom = context.GetArg(2).FloatValue();
		float height = context.GetArg(3).FloatValue();
		int sides = context.GetArg(4).IntValue();
		Color color = ValueToColor(context.GetArg(5));
		DrawCylinderWires(position, radiusTop, radiusBottom, height, sides, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawCylinderWires", WithNote(i,
		"Draw a wired cylinder. It can also be used for pyramids and cones"));

	i = Intrinsic::Create("");
	i.AddParam("startPos");
	i.AddParam("endPos");
	i.AddParam("startRadius", Value(1.0));
	i.AddParam("endRadius", Value(1.0));
	i.AddParam("sides", Value(16));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 startPos = ValueToVector3(context.GetArg(0));
		Vector3 endPos = ValueToVector3(context.GetArg(1));
		float startRadius = context.GetArg(2).FloatValue();
		float endRadius = context.GetArg(3).FloatValue();
		int sides = context.GetArg(4).IntValue();
		Color color = ValueToColor(context.GetArg(5));
		DrawCylinderWiresEx(startPos, endPos, startRadius, endRadius, sides, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawCylinderWiresEx", WithNote(i,
		"Draw a wired cylinder with base at startPos and top at endPos. It can also be used "
		"for pyramids and cones"));

	i = Intrinsic::Create("");
	i.AddParam("startPos");
	i.AddParam("endPos");
	i.AddParam("radius", Value(1.0));
	i.AddParam("rings", Value(8));
	i.AddParam("slices", Value(16));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 startPos = ValueToVector3(context.GetArg(0));
		Vector3 endPos = ValueToVector3(context.GetArg(1));
		float radius = context.GetArg(2).FloatValue();
		int rings = context.GetArg(3).IntValue();
		int slices = context.GetArg(4).IntValue();
		Color color = ValueToColor(context.GetArg(5));
		DrawCapsule(startPos, endPos, radius, rings, slices, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawCapsule", WithNote(i,
		"Draw a capsule with the center of its sphere caps at startPos and endPos"));

	i = Intrinsic::Create("");
	i.AddParam("startPos");
	i.AddParam("endPos");
	i.AddParam("radius", Value(1.0));
	i.AddParam("rings", Value(8));
	i.AddParam("slices", Value(16));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 startPos = ValueToVector3(context.GetArg(0));
		Vector3 endPos = ValueToVector3(context.GetArg(1));
		float radius = context.GetArg(2).FloatValue();
		int rings = context.GetArg(3).IntValue();
		int slices = context.GetArg(4).IntValue();
		Color color = ValueToColor(context.GetArg(5));
		DrawCapsuleWires(startPos, endPos, radius, rings, slices, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawCapsuleWires", WithNote(i,
		"Draw capsule wires with the center of its sphere caps at startPos and endPos"));

	i = Intrinsic::Create("");
	i.AddParam("centerPos");
	i.AddParam("size", Vector2ToValue(Vector2{1, 1}));
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 centerPos = ValueToVector3(context.GetArg(0));
		Vector2 size = ValueToVector2(context.GetArg(1));
		Color color = ValueToColor(context.GetArg(2));
		DrawPlane(centerPos, size, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawPlane", WithNote(i,
		"Draw a plane"));

	i = Intrinsic::Create("");
	i.AddParam("ray");
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Ray ray = ValueToRay(context.GetArg(0));
		Color color = ValueToColor(context.GetArg(1));
		DrawRay(ray, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawRay", WithNote(i,
		"Draw a ray line"));

	i = Intrinsic::Create("");
	i.AddParam("slices", Value(10));
	i.AddParam("spacing", Value(1.0));
	i.set_Code(INTRINSIC_LAMBDA {
		int slices = context.GetArg(0).IntValue();
		float spacing = context.GetArg(1).FloatValue();
		DrawGrid(slices, spacing);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawGrid", WithNote(i,
		"Draw a grid centered at (0, 0, 0)"));

	// Billboards

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("texture");
	i.AddParam("position");
	i.AddParam("scale", Value(1.0));
	i.AddParam("tint", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Camera camera = ValueToCamera3D(context.GetArg(0));
		Texture texture = ValueToTexture(context.GetArg(1));
		Vector3 position = ValueToVector3(context.GetArg(2));
		float scale = context.GetArg(3).FloatValue();
		Color tint = ValueToColor(context.GetArg(4));
		DrawBillboard(camera, texture, position, scale, tint);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawBillboard", WithNote(i,
		"Draw a billboard"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("texture");
	i.AddParam("rec");
	i.AddParam("position");
	i.AddParam("size", Vector2ToValue(Vector2{1, 1}));
	i.AddParam("tint", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Camera camera = ValueToCamera3D(context.GetArg(0));
		Texture texture = ValueToTexture(context.GetArg(1));
		Rectangle rec = ValueToRectangle(context.GetArg(2));
		Vector3 position = ValueToVector3(context.GetArg(3));
		Vector2 size = ValueToVector2(context.GetArg(4));
		Color tint = ValueToColor(context.GetArg(5));
		DrawBillboardRec(camera, texture, rec, position, size, tint);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawBillboardRec", WithNote(i,
		"Draw a billboard (part of a texture defined by a rectangle)"));

	i = Intrinsic::Create("");
	i.AddParam("camera");
	i.AddParam("texture");
	i.AddParam("rec");
	i.AddParam("position");
	i.AddParam("up", Vector3ToValue(Vector3{0, 1, 0}));
	i.AddParam("size", Vector2ToValue(Vector2{1, 1}));
	i.AddParam("origin", Vector2ToValue(Vector2{0.5, 0.5}));
	i.AddParam("rotation", Value::zero);
	i.AddParam("tint", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Camera camera = ValueToCamera3D(context.GetArg(0));
		Texture texture = ValueToTexture(context.GetArg(1));
		Rectangle rec = ValueToRectangle(context.GetArg(2));
		Vector3 position = ValueToVector3(context.GetArg(3));
		Vector3 up = ValueToVector3(context.GetArg(4));
		Vector2 size = ValueToVector2(context.GetArg(5));
		Vector2 origin = ValueToVector2(context.GetArg(6));
		float rotation = context.GetArg(7).FloatValue();
		Color tint = ValueToColor(context.GetArg(8));
		DrawBillboardPro(camera, texture, rec, position, up, size, origin, rotation, tint);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawBillboardPro", WithNote(i,
		"Draw a billboard texture defined by source rectangle, with scaling and rotation (in "
		"degrees)"));

	// Model management

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
		String path;
		if (!fs::LoaderPath(context.GetArg(0), path)) return IntrinsicResult::Null;
		Model model = LoadModel(path.c_str());
		if (!IsModelValid(model)) return IntrinsicResult::Null;
		rcModel++;
		return IntrinsicResult(ModelToValue(model));
	});
	raylibModule.SetValue("LoadModel", WithNote(i,
		"Load a model (meshes and materials) from a file. Returns null on failure"));

	i = Intrinsic::Create("");
	i.AddParam("mesh");
	i.set_Code(INTRINSIC_LAMBDA {
		// raylib's model takes a shallow copy of the mesh, pointing at the same
		// vertex data, and UnloadModel frees that data.  So, as in C, the mesh
		// passed in stays usable (to draw, read, collide or update) while the
		// model lives; here it becomes a view of the model's mesh, as from
		// GetModelMesh: UnloadMesh of it does nothing, and once the model is
		// unloaded it reads as unloaded.  A mesh that is already a view (of
		// this or another model) is refused, as two models can't both own it.
		Value meshValue = context.GetArg(0);
		Mesh* meshPtr = GetMeshPtr(meshValue);
		ResourceHeader* meshBox = ResourceBoxOf(meshValue, ResourceKind::Mesh);
		if (meshPtr == nullptr || meshBox->borrowed) return IntrinsicResult::Null;
		Model model = LoadModelFromMesh(*meshPtr);
		if (!IsModelValid(model)) {
			model.meshCount = 0;		// free the model's own parts, not the mesh
			UnloadModel(model);
			return IntrinsicResult::Null;
		}
		rcMesh--;		// counted from now on as part of the model
		rcModel++;
		Value modelValue = ModelToValue(model);
		MarkBorrowed(meshValue, modelValue);
		return IntrinsicResult(modelValue);
	});
	raylibModule.SetValue("LoadModelFromMesh", WithNote(i,
		"Load a model from a mesh (e.g. from MakeMesh or GenMeshCube), with a default material. "
		"The model takes ownership of the mesh's data: you can go on using the mesh while the "
		"model is loaded, but UnloadModel unloads it (and UnloadMesh of it does nothing).  "
		"Returns null if the mesh is unloaded or already part of a model"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.set_Code(INTRINSIC_LAMBDA {
		Model model = ValueToModel(context.GetArg(0));
		return IntrinsicResult(IsModelValid(model));
	});
	raylibModule.SetValue("IsModelValid", WithNote(i,
		"Check if model is valid (loaded in GPU, VAO/VBOs)"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.set_Code(INTRINSIC_LAMBDA {
		Model model;
		if (!TakeResource(context.GetArg(0), &model)) return IntrinsicResult::Null;
		UnloadModel(model);
		rcModel--;

		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadModel", WithNote(i,
		"Unload a model and its meshes from memory (RAM and VRAM). Shaders and textures used by "
		"its materials are not unloaded, as they may be shared; unload those separately"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.set_Code(INTRINSIC_LAMBDA {
		Model model = ValueToModel(context.GetArg(0));
		BoundingBox bounds = GetModelBoundingBox(model);
		return IntrinsicResult(BoundingBoxToValue(bounds));
	});
	raylibModule.SetValue("GetModelBoundingBox", WithNote(i,
		"Compute model bounding box limits (considers all meshes)"));

	// Model drawing

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("position", Vector3ToValue(Vector3{0, 0, 0}));
	i.AddParam("scale", Value(1.0));
	i.AddParam("tint", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Model model = ValueToModel(context.GetArg(0));
		Vector3 position = ValueToVector3(context.GetArg(1));
		float scale = context.GetArg(2).FloatValue();
		Color tint = ValueToColor(context.GetArg(3));
		DrawModel(model, position, scale, tint);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawModel", WithNote(i,
		"Draw a model (with texture if set) at a position and uniform scale"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("position", Vector3ToValue(Vector3{0, 0, 0}));
	i.AddParam("rotationAxis", Vector3ToValue(Vector3{0, 1, 0}));
	i.AddParam("rotationAngle", Value::zero);
	i.AddParam("scale", Vector3ToValue(Vector3{1, 1, 1}));
	i.AddParam("tint", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Model model = ValueToModel(context.GetArg(0));
		Vector3 position = ValueToVector3(context.GetArg(1));
		Vector3 rotationAxis = ValueToVector3(context.GetArg(2));
		float rotationAngle = context.GetArg(3).FloatValue();
		Vector3 scale = ValueToVector3(context.GetArg(4));
		Color tint = ValueToColor(context.GetArg(5));
		DrawModelEx(model, position, rotationAxis, rotationAngle, scale, tint);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawModelEx", WithNote(i,
		"Draw a model with custom transform (rotationAngle in degrees)"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("position", Vector3ToValue(Vector3{0, 0, 0}));
	i.AddParam("scale", Value(1.0));
	i.AddParam("tint", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Model model = ValueToModel(context.GetArg(0));
		Vector3 position = ValueToVector3(context.GetArg(1));
		float scale = context.GetArg(2).FloatValue();
		Color tint = ValueToColor(context.GetArg(3));
		DrawModelWires(model, position, scale, tint);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawModelWires", WithNote(i,
		"Draw a model as wires (with texture if set)"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("position", Vector3ToValue(Vector3{0, 0, 0}));
	i.AddParam("rotationAxis", Vector3ToValue(Vector3{0, 1, 0}));
	i.AddParam("rotationAngle", Value::zero);
	i.AddParam("scale", Vector3ToValue(Vector3{1, 1, 1}));
	i.AddParam("tint", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Model model = ValueToModel(context.GetArg(0));
		Vector3 position = ValueToVector3(context.GetArg(1));
		Vector3 rotationAxis = ValueToVector3(context.GetArg(2));
		float rotationAngle = context.GetArg(3).FloatValue();
		Vector3 scale = ValueToVector3(context.GetArg(4));
		Color tint = ValueToColor(context.GetArg(5));
		DrawModelWiresEx(model, position, rotationAxis, rotationAngle, scale, tint);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawModelWiresEx", WithNote(i,
		"Draw a model as wires, with custom transform (rotationAngle in degrees)"));

	i = Intrinsic::Create("");
	i.AddParam("box");
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		BoundingBox box = ValueToBoundingBox(context.GetArg(0));
		Color color = ValueToColor(context.GetArg(1));
		DrawBoundingBox(box, color);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawBoundingBox", WithNote(i,
		"Draw a bounding box with wires"));

	// Mesh management

	i = Intrinsic::Create("");
	i.AddParam("mesh");
	i.AddParam("dynamic", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Mesh* meshPtr = GetMeshPtr(context.GetArg(0));
		if (meshPtr == nullptr) return IntrinsicResult::Null;
		bool dynamic = context.GetArg(1).IntValue() != 0;
		UploadMesh(meshPtr, dynamic);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UploadMesh", WithNote(i,
		"Upload a mesh's vertex data to the GPU, into a VAO (if supported) and VBOs; set dynamic "
		"true for buffers you will update often. Meshes from MakeMesh and the GenMesh functions "
		"are already uploaded"));

	i = Intrinsic::Create("");
	i.AddParam("mesh");
	i.AddParam("index");
	i.AddParam("data");
	i.AddParam("offset", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Mesh* meshPtr = GetMeshPtr(context.GetArg(0));
		if (meshPtr == nullptr) return IntrinsicResult::Null;

		int index = context.GetArg(1).IntValue();
		int offset = context.GetArg(3).IntValue();
		Value dataVal = context.GetArg(2);

		if (dataVal.Type() == ValueType::Map) {
			BinaryData* rawData = ValueToRawData(dataVal);
			if (rawData == nullptr || rawData->bytes == nullptr || rawData->length <= 0) return IntrinsicResult::Null;
			UpdateMeshBuffer(*meshPtr, index, rawData->bytes, rawData->length, offset);
			return IntrinsicResult::Null;
		}

		if (dataVal.Type() == ValueType::List) {
			// Pack the numbers as the buffer's own element type: bytes for
			// colors and bone indices, 16-bit for indices, floats otherwise.
			MeshBufferLayout layout;
			if (!GetMeshBufferLayout(index, &layout)) layout = {1, MeshElem::Float};
			std::vector<unsigned char> bytes;
			int count;
			String err;
			if (!PackMeshData(dataVal, layout, bytes, &count, &err)) {
				context.vm.RaiseRuntimeError(String("UpdateMeshBuffer: ") + err);
				return IntrinsicResult::Null;
			}
			if (bytes.empty()) return IntrinsicResult::Null;
			UpdateMeshBuffer(*meshPtr, index, bytes.data(), (int)bytes.size(), offset);
			return IntrinsicResult::Null;
		}

		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UpdateMeshBuffer", WithNote(i,
		"Update one of a mesh's vertex buffers on the GPU. index is as for GetMeshBuffer (0 "
		"vertices, 1 texcoords, 2 normals, 3 colors, ... 6 indices ...); data is a RawData (raw "
		"bytes) or a list of numbers or of vectors/colors, packed to the buffer's element type; "
		"offset is in bytes. Only the GPU copy changes, not the data GetMeshBuffer returns"));

	i = Intrinsic::Create("");
	i.AddParam("vertices");
	i.AddParam("indices", Value::Null);
	i.AddParam("texcoords", Value::Null);
	i.AddParam("normals", Value::Null);
	i.AddParam("colors", Value::Null);
	i.AddParam("dynamic", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		static const char* names[] = {"vertices", "indices", "texcoords", "normals", "colors"};
		static const int bufferIndex[] = {0, 6, 1, 2, 3};
		std::vector<unsigned char> data[5];
		int counts[5];
		for (int a = 0; a < 5; a++) {
			MeshBufferLayout layout;
			GetMeshBufferLayout(bufferIndex[a], &layout);
			String err;
			if (!PackMeshData(context.GetArg(a), layout, data[a], &counts[a], &err)) {
				context.vm.RaiseRuntimeError(String("MakeMesh: ") + names[a] + ": " + err);
				return IntrinsicResult::Null;
			}
		}

		if (counts[0] == 0 || counts[0] % 3 != 0) {
			context.vm.RaiseRuntimeError("MakeMesh: vertices must hold 3 numbers per vertex, and at least one vertex");
			return IntrinsicResult::Null;
		}
		int vertexCount = counts[0] / 3;
		static const int perVertex[] = {3, 0, 2, 3, 4};
		for (int a = 2; a < 5; a++) {
			if (counts[a] != 0 && counts[a] != vertexCount * perVertex[a]) {
				char msg[160];
				snprintf(msg, sizeof(msg), "MakeMesh: %s must hold %d numbers per vertex (%d for %d vertices), not %d",
					names[a], perVertex[a], vertexCount * perVertex[a], vertexCount, counts[a]);
				context.vm.RaiseRuntimeError(msg);
				return IntrinsicResult::Null;
			}
		}
		if (counts[1] % 3 != 0) {
			context.vm.RaiseRuntimeError("MakeMesh: indices must hold 3 numbers per triangle");
			return IntrinsicResult::Null;
		}
		// raylib reads vertices[index] on the CPU too (GetRayCollisionMesh), so
		// an index past the last vertex would read outside the array.
		const unsigned short* idx = (const unsigned short*)data[1].data();
		for (int n = 0; n < counts[1]; n++) {
			if (idx[n] >= vertexCount) {
				context.vm.RaiseRuntimeError("MakeMesh: an index refers past the last vertex");
				return IntrinsicResult::Null;
			}
		}

		Mesh mesh = { 0 };
		mesh.vertexCount = vertexCount;
		mesh.triangleCount = (counts[1] > 0) ? counts[1] / 3 : vertexCount / 3;
		mesh.vertices = MeshAllocCopy<float>(data[0]);
		mesh.indices = MeshAllocCopy<unsigned short>(data[1]);
		mesh.texcoords = MeshAllocCopy<float>(data[2]);
		mesh.normals = MeshAllocCopy<float>(data[3]);
		mesh.colors = MeshAllocCopy<unsigned char>(data[4]);
		// Upload now, as GenMesh* do: raylib only creates the mesh's buffer
		// table in UploadMesh, and DrawMesh, UpdateMeshBuffer and IsModelValid
		// read it unchecked.
		UploadMesh(&mesh, context.GetArg(5).IntValue() != 0);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("MakeMesh", WithNote(i,
		"Make a mesh from vertex data: flat lists of numbers, lists of vectors/colors (one per "
		"vertex), or RawData. vertices is required (3 numbers per vertex); indices (3 per "
		"triangle, 0-65535), texcoords (2 per vertex), normals (3 per vertex) and colors (4 per "
		"vertex, 0-255) are optional. The mesh is uploaded to the GPU (with dynamic buffers if "
		"dynamic is true, for frequent UpdateMeshBuffer calls), ready to draw; UnloadMesh frees it"));

	i = Intrinsic::Create("");
	i.AddParam("mesh");
	i.AddParam("index");
	i.set_Code(INTRINSIC_LAMBDA {
		Mesh* meshPtr = GetMeshPtr(context.GetArg(0));
		if (meshPtr == nullptr) return IntrinsicResult::Null;
		int index = context.GetArg(1).IntValue();
		MeshBufferLayout layout;
		if (!GetMeshBufferLayout(index, &layout)) return IntrinsicResult::Null;

		const void* src = nullptr;
		switch (index) {
			case 0: src = meshPtr->vertices; break;
			case 1: src = meshPtr->texcoords; break;
			case 2: src = meshPtr->normals; break;
			case 3: src = meshPtr->colors; break;
			case 4: src = meshPtr->tangents; break;
			case 5: src = meshPtr->texcoords2; break;
			case 6: src = meshPtr->indices; break;
			case 7: src = meshPtr->boneIndices; break;
			case 8: src = meshPtr->boneWeights; break;
		}
		if (src == nullptr) return IntrinsicResult::Null;
		int count = (index == 6) ? meshPtr->triangleCount * 3 : meshPtr->vertexCount * layout.components;

		ValueList result;
		for (int n = 0; n < count; n++) {
			switch (layout.elem) {
				case MeshElem::UByte: result.Add(Value((int)((const unsigned char*)src)[n])); break;
				case MeshElem::UShort: result.Add(Value((int)((const unsigned short*)src)[n])); break;
				default: result.Add(Value((double)((const float*)src)[n])); break;
			}
		}
		return IntrinsicResult(DynamicList(result));
	});
	raylibModule.SetValue("GetMeshBuffer", WithNote(i,
		"Get a copy of one of a mesh's vertex data arrays, as a flat list of numbers, by the same "
		"index UpdateMeshBuffer takes: 0 vertices, 1 texcoords, 2 normals, 3 colors, 4 tangents, 5 "
		"texcoords2, 6 indices, 7 boneIndices, 8 boneWeights. Returns null if the mesh has no such "
		"data"));

	i = Intrinsic::Create("");
	i.AddParam("mesh");
	i.set_Code(INTRINSIC_LAMBDA {
		// A mesh a model owns (from GetModelMesh, or given to LoadModelFromMesh)
		// is unloaded by UnloadModel; unloading it here too would free its data
		// twice.
		ResourceHeader* box = ResourceBoxOf(context.GetArg(0), ResourceKind::Mesh);
		if (box != nullptr && box->borrowed) return IntrinsicResult::Null;
		Mesh mesh;
		if (!TakeResource(context.GetArg(0), &mesh)) return IntrinsicResult::Null;
		UnloadMesh(mesh);
		rcMesh--;

		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadMesh", WithNote(i,
		"Unload mesh from memory (RAM and VRAM).  Does nothing for a mesh a model owns (from "
		"GetModelMesh, or given to LoadModelFromMesh): UnloadModel unloads that"));

	i = Intrinsic::Create("");
	i.AddParam("mesh");
	i.AddParam("material");
	i.AddParam("transform", MatrixToValue(MatrixIdentity()));
	i.set_Code(INTRINSIC_LAMBDA {
		Mesh mesh = ValueToMesh(context.GetArg(0));
		// An unloaded mesh (or one a model took over) has no buffer table, and
		// raylib would read through its null vboId.
		if (mesh.vboId == nullptr) return IntrinsicResult::Null;
		Material material = ValueToMaterial(context.GetArg(1));
		Matrix transform = ValueToMatrix(context.GetArg(2));
		DrawMesh(mesh, material, transform);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawMesh", WithNote(i,
		"Draw a 3D mesh with material and transform"));

	i = Intrinsic::Create("");
	i.AddParam("mesh");
	i.AddParam("material");
	i.AddParam("transforms");
	i.set_Code(INTRINSIC_LAMBDA {
		Mesh mesh = ValueToMesh(context.GetArg(0));
		if (mesh.vboId == nullptr) return IntrinsicResult::Null;	// unloaded (see DrawMesh)
		Material material = ValueToMaterial(context.GetArg(1));
		Value transformsValue = context.GetArg(2);
		if (transformsValue.Type() != ValueType::List) return IntrinsicResult::Null;

		ValueList transformsList = transformsValue.GetList();
		int instances = transformsList.Count();
		if (instances <= 0) return IntrinsicResult::Null;

		std::vector<Matrix> transforms;
		transforms.reserve(instances);
		for (int n = 0; n < instances; n++) {
			transforms.push_back(ValueToMatrix(transformsList[n]));
		}

		DrawMeshInstanced(mesh, material, transforms.data(), instances);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("DrawMeshInstanced", WithNote(i,
		"Draw multiple mesh instances with material, one per matrix in the transforms list"));

	i = Intrinsic::Create("");
	i.AddParam("mesh");
	i.set_Code(INTRINSIC_LAMBDA {
		Mesh mesh = ValueToMesh(context.GetArg(0));
		BoundingBox bounds = GetMeshBoundingBox(mesh);
		return IntrinsicResult(BoundingBoxToValue(bounds));
	});
	raylibModule.SetValue("GetMeshBoundingBox", WithNote(i,
		"Compute mesh bounding box limits, in the mesh's own coordinates (not transformed by any "
		"model transform)"));

	i = Intrinsic::Create("");
	i.AddParam("mesh");
	i.set_Code(INTRINSIC_LAMBDA {
		Mesh* meshPtr = GetMeshPtr(context.GetArg(0));
		if (meshPtr == nullptr) return IntrinsicResult::Null;
		GenMeshTangents(meshPtr);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("GenMeshTangents", WithNote(i,
		"Compute mesh tangents"));

	i = Intrinsic::Create("");
	i.AddParam("mesh");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
		Mesh mesh = ValueToMesh(context.GetArg(0));
		fs::StagedFile out;   // a disk with no real file gets a temporary to commit
		if (!out.OpenForWrite(context.GetArg(1))) return IntrinsicResult::Zero;
		return IntrinsicResult(out.Commit(ExportMesh(mesh, out.Path())));
	});
	raylibModule.SetValue("ExportMesh", WithNote(i,
		"Export mesh data to a file (e.g. .obj). Returns true on success"));

	i = Intrinsic::Create("");
	i.AddParam("mesh");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
		Mesh mesh = ValueToMesh(context.GetArg(0));
		fs::StagedFile out;   // a disk with no real file gets a temporary to commit
		if (!out.OpenForWrite(context.GetArg(1))) return IntrinsicResult::Zero;
		return IntrinsicResult(out.Commit(ExportMeshAsCode(mesh, out.Path())));
	});
	raylibModule.SetValue("ExportMeshAsCode", WithNote(i,
		"Export mesh as a C code file (.h) defining arrays of vertex attributes. Returns true on "
		"success"));

	// Mesh generation

	i = Intrinsic::Create("");
	i.AddParam("sides", Value(6));
	i.AddParam("radius", Value(1.0));
	i.set_Code(INTRINSIC_LAMBDA {
		int sides = context.GetArg(0).IntValue();
		float radius = context.GetArg(1).FloatValue();
		Mesh mesh = GenMeshPoly(sides, radius);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("GenMeshPoly", WithNote(i,
		"Generate polygonal mesh"));

	i = Intrinsic::Create("");
	i.AddParam("width", Value(1.0));
	i.AddParam("length", Value(1.0));
	i.AddParam("resX", Value(1));
	i.AddParam("resZ", Value(1));
	i.set_Code(INTRINSIC_LAMBDA {
		float width = context.GetArg(0).FloatValue();
		float length = context.GetArg(1).FloatValue();
		int resX = context.GetArg(2).IntValue();
		int resZ = context.GetArg(3).IntValue();
		Mesh mesh = GenMeshPlane(width, length, resX, resZ);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("GenMeshPlane", WithNote(i,
		"Generate plane mesh (with subdivisions)"));

	i = Intrinsic::Create("");
	i.AddParam("width", Value(1.0));
	i.AddParam("height", Value(1.0));
	i.AddParam("length", Value(1.0));
	i.set_Code(INTRINSIC_LAMBDA {
		float width = context.GetArg(0).FloatValue();
		float height = context.GetArg(1).FloatValue();
		float length = context.GetArg(2).FloatValue();
		Mesh mesh = GenMeshCube(width, height, length);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("GenMeshCube", WithNote(i,
		"Generate cuboid mesh"));

	i = Intrinsic::Create("");
	i.AddParam("radius", Value(1.0));
	i.AddParam("rings", Value(16));
	i.AddParam("slices", Value(16));
	i.set_Code(INTRINSIC_LAMBDA {
		float radius = context.GetArg(0).FloatValue();
		int rings = context.GetArg(1).IntValue();
		int slices = context.GetArg(2).IntValue();
		Mesh mesh = GenMeshSphere(radius, rings, slices);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("GenMeshSphere", WithNote(i,
		"Generate sphere mesh (standard sphere)"));

	i = Intrinsic::Create("");
	i.AddParam("radius", Value(1.0));
	i.AddParam("rings", Value(16));
	i.AddParam("slices", Value(16));
	i.set_Code(INTRINSIC_LAMBDA {
		float radius = context.GetArg(0).FloatValue();
		int rings = context.GetArg(1).IntValue();
		int slices = context.GetArg(2).IntValue();
		Mesh mesh = GenMeshHemiSphere(radius, rings, slices);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("GenMeshHemiSphere", WithNote(i,
		"Generate hemisphere mesh (half sphere, no bottom cap)"));

	i = Intrinsic::Create("");
	i.AddParam("radius", Value(1.0));
	i.AddParam("height", Value(2.0));
	i.AddParam("slices", Value(16));
	i.set_Code(INTRINSIC_LAMBDA {
		float radius = context.GetArg(0).FloatValue();
		float height = context.GetArg(1).FloatValue();
		int slices = context.GetArg(2).IntValue();
		Mesh mesh = GenMeshCylinder(radius, height, slices);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("GenMeshCylinder", WithNote(i,
		"Generate cylinder mesh"));

	i = Intrinsic::Create("");
	i.AddParam("radius", Value(1.0));
	i.AddParam("height", Value(2.0));
	i.AddParam("slices", Value(16));
	i.set_Code(INTRINSIC_LAMBDA {
		float radius = context.GetArg(0).FloatValue();
		float height = context.GetArg(1).FloatValue();
		int slices = context.GetArg(2).IntValue();
		Mesh mesh = GenMeshCone(radius, height, slices);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("GenMeshCone", WithNote(i,
		"Generate cone/pyramid mesh"));

	i = Intrinsic::Create("");
	i.AddParam("radius", Value(1.0));
	i.AddParam("size", Value(0.5));
	i.AddParam("radSeg", Value(16));
	i.AddParam("sides", Value(16));
	i.set_Code(INTRINSIC_LAMBDA {
		float radius = context.GetArg(0).FloatValue();
		float size = context.GetArg(1).FloatValue();
		int radSeg = context.GetArg(2).IntValue();
		int sides = context.GetArg(3).IntValue();
		Mesh mesh = GenMeshTorus(radius, size, radSeg, sides);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("GenMeshTorus", WithNote(i,
		"Generate torus mesh. The ring's center line has radius size/2; radius (clamped to "
		"0.1-1) is the tube's radius relative to that"));

	i = Intrinsic::Create("");
	i.AddParam("radius", Value(1.0));
	i.AddParam("size", Value(0.5));
	i.AddParam("radSeg", Value(16));
	i.AddParam("sides", Value(16));
	i.set_Code(INTRINSIC_LAMBDA {
		float radius = context.GetArg(0).FloatValue();
		float size = context.GetArg(1).FloatValue();
		int radSeg = context.GetArg(2).IntValue();
		int sides = context.GetArg(3).IntValue();
		Mesh mesh = GenMeshKnot(radius, size, radSeg, sides);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("GenMeshKnot", WithNote(i,
		"Generate trefoil knot mesh"));

	i = Intrinsic::Create("");
	i.AddParam("heightmap");
	i.AddParam("size", Vector3ToValue(Vector3{1, 1, 1}));
	i.set_Code(INTRINSIC_LAMBDA {
		Image image = ValueToImage(context.GetArg(0));
		Vector3 size = ValueToVector3(context.GetArg(1));
		Mesh mesh = GenMeshHeightmap(image, size);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("GenMeshHeightmap", WithNote(i,
		"Generate a terrain mesh from a heightmap image; size is the mesh's size in world "
		"units (y being the maximum height)"));

	i = Intrinsic::Create("");
	i.AddParam("cubicmap");
	i.AddParam("cubeSize", Vector3ToValue(Vector3{1, 1, 1}));
	i.set_Code(INTRINSIC_LAMBDA {
		Image image = ValueToImage(context.GetArg(0));
		Vector3 cubeSize = ValueToVector3(context.GetArg(1));
		Mesh mesh = GenMeshCubicmap(image, cubeSize);
		rcMesh++;
		return IntrinsicResult(MeshToValue(mesh));
	});
	raylibModule.SetValue("GenMeshCubicmap", WithNote(i,
		"Generate a mesh of cubes from a cubicmap image (white pixels become cubes, other "
		"pixels floor and ceiling), each cubeSize in size"));

	// Material management

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
		// The .mtl parser opens the file itself (fopen), so a disk with no real
		// file supplies a temporary copy.
		fs::StagedFile in;
		if (!in.OpenForRead(context.GetArg(0))) return IntrinsicResult::Null;
		int count = 0;
		Material* materials = LoadMaterials(in.Path(), &count);
		if (materials == nullptr || count <= 0) return IntrinsicResult::Null;

		ValueList result;
		for (int n = 0; n < count; n++) {
			rcMaterial++;
			result.Add(MaterialToValue(materials[n]));
		}

		MemFree(materials);
		return IntrinsicResult(DynamicList(result));
	});
	raylibModule.SetValue("LoadMaterials", WithNote(i,
		"Load materials from a model file. Returns a list of materials, or null on failure"));

	i = Intrinsic::Create("");
	i.set_Code(INTRINSIC_LAMBDA {
		Material material = LoadMaterialDefault();
		rcMaterial++;
		return IntrinsicResult(MaterialToValue(material));
	});
	raylibModule.SetValue("LoadMaterialDefault", WithNote(i,
		"Load default material (Supports: DIFFUSE, SPECULAR, NORMAL maps)"));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.set_Code(INTRINSIC_LAMBDA {
		Material material = ValueToMaterial(context.GetArg(0));
		return IntrinsicResult(IsMaterialValid(material));
	});
	raylibModule.SetValue("IsMaterialValid", WithNote(i,
		"Check if material is valid (map textures loaded in GPU)"));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.set_Code(INTRINSIC_LAMBDA {
		Material material;
		if (!TakeResource(context.GetArg(0), &material)) return IntrinsicResult::Null;
		UnloadMaterial(material);
		rcMaterial--;

		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadMaterial", WithNote(i,
		"Unload material from memory. Also unloads the shader and every texture map set on it, so "
		"don't unload those separately"));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.AddParam("mapType");
	i.AddParam("texture");
	i.set_Code(INTRINSIC_LAMBDA {
		Material* materialPtr = GetMaterialPtr(context.GetArg(0));
		if (materialPtr == nullptr) return IntrinsicResult::Null;

		int mapType = context.GetArg(1).IntValue();
		Texture texture = ValueToTexture(context.GetArg(2));
		SetMaterialTexture(materialPtr, mapType, texture);
		TransferOwnership(context.GetArg(2));		// UnloadMaterial unloads it now
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetMaterialTexture", WithNote(i,
		"Set texture for a material map type (MATERIAL_MAP_DIFFUSE, MATERIAL_MAP_SPECULAR...). "
		"The material owns the new texture: UnloadMaterial unloads it. Any texture previously set "
		"on that map is not unloaded"));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.AddParam("mapType");
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Material* materialPtr = GetMaterialPtr(context.GetArg(0));
		if (materialPtr == nullptr || materialPtr->maps == nullptr) return IntrinsicResult::Null;
		int mapType = context.GetArg(1).IntValue();
		if (mapType < 0 || mapType >= MAX_MATERIAL_MAPS) return IntrinsicResult::Null;
		materialPtr->maps[mapType].color = ValueToColor(context.GetArg(2));
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetMaterialColor", WithNote(i,
		"Set the color of one map (MATERIAL_MAP_DIFFUSE, MATERIAL_MAP_SPECULAR...) of a material. "
		"The diffuse color tints whatever is drawn with the material, multiplied with its texture."));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.set_Code(INTRINSIC_LAMBDA {
		Value materialValue = context.GetArg(0);
		Material* materialPtr = GetMaterialPtr(materialValue);
		if (materialPtr == nullptr) return IntrinsicResult::Null;

		Value shaderValue = ShaderToValue(materialPtr->shader);
		MarkBorrowed(shaderValue, materialValue);		// UnloadMaterial unloads it
		SyncMaterialShaderMetadata(materialValue, materialPtr->shader);
		return IntrinsicResult(shaderValue);
	});
	raylibModule.SetValue("GetMaterialShader", WithNote(i,
		"Get the shader a material uses.  The material owns it: UnloadMaterial unloads it"));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.AddParam("shader");
	i.set_Code(INTRINSIC_LAMBDA {
		Value materialValue = context.GetArg(0);
		Material* materialPtr = GetMaterialPtr(materialValue);
		if (materialPtr == nullptr) return IntrinsicResult::Null;

		Shader shader = ValueToShader(context.GetArg(1));
		materialPtr->shader = shader;
		TransferOwnership(context.GetArg(1));		// UnloadMaterial unloads it now
		SyncMaterialShaderMetadata(materialValue, shader);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetMaterialShader", WithNote(i,
		"Set the shader a material uses.  The material takes ownership of it: UnloadMaterial "
		"unloads it"));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.AddParam("uniformName");
	i.set_Code(INTRINSIC_LAMBDA {
		Material* materialPtr = GetMaterialPtr(context.GetArg(0));
		if (materialPtr == nullptr) return IntrinsicResult(-1);

		String uniformName = context.GetArg(1).ToString();
		return IntrinsicResult(GetShaderLocation(materialPtr->shader, uniformName.c_str()));
	});
	raylibModule.SetValue("GetMaterialShaderLocation", WithNote(i,
		"Get the location of a uniform in a material's shader, or -1"));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.AddParam("attribName");
	i.set_Code(INTRINSIC_LAMBDA {
		Material* materialPtr = GetMaterialPtr(context.GetArg(0));
		if (materialPtr == nullptr) return IntrinsicResult(-1);

		String attribName = context.GetArg(1).ToString();
		return IntrinsicResult(GetShaderLocationAttrib(materialPtr->shader, attribName.c_str()));
	});
	raylibModule.SetValue("GetMaterialShaderLocationAttrib", WithNote(i,
		"Get the location of a vertex attribute in a material's shader, or -1"));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.AddParam("locIndex");
	i.AddParam("value");
	i.AddParam("uniformType", Value(SHADER_UNIFORM_FLOAT));
	i.set_Code(INTRINSIC_LAMBDA {
		Material* materialPtr = GetMaterialPtr(context.GetArg(0));
		if (materialPtr == nullptr) return IntrinsicResult::Null;

		int locIndex = context.GetArg(1).IntValue();
		Value value = context.GetArg(2);
		int uniformType = context.GetArg(3).IntValue();

		BinaryData* rawData = nullptr;
		if (value.Type() == ValueType::Map) rawData = ValueToRawData(value);
		if (rawData != nullptr && rawData->bytes != nullptr && rawData->length > 0) {
			SetShaderValue(materialPtr->shader, locIndex, rawData->bytes, uniformType);
			return IntrinsicResult::Null;
		}

		int components = ShaderUniformComponentCount(uniformType);
		if (IsShaderUniformFloatType(uniformType)) {
			std::vector<float> packed;
			int count = 1;
			PackFloatUniformData(value, components, count, packed);
			SetShaderValue(materialPtr->shader, locIndex, packed.data(), uniformType);
			return IntrinsicResult::Null;
		}

		if (IsShaderUniformIntType(uniformType)) {
			std::vector<int> packed;
			int count = 1;
			PackIntUniformData(value, components, count, packed);
			SetShaderValue(materialPtr->shader, locIndex, packed.data(), uniformType);
			return IntrinsicResult::Null;
		}

		if (IsShaderUniformUIntType(uniformType)) {
			std::vector<unsigned int> packed;
			int count = 1;
			PackUIntUniformData(value, components, count, packed);
			SetShaderValue(materialPtr->shader, locIndex, packed.data(), uniformType);
			return IntrinsicResult::Null;
		}

		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetMaterialShaderValue", WithNote(i,
		"Set a uniform in a material's shader.  value is a number, a list of components, or a "
		"RawData; uniformType is a SHADER_UNIFORM_ constant"));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.AddParam("locIndex");
	i.AddParam("value");
	i.AddParam("uniformType", Value(SHADER_UNIFORM_FLOAT));
	i.AddParam("count", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Material* materialPtr = GetMaterialPtr(context.GetArg(0));
		if (materialPtr == nullptr) return IntrinsicResult::Null;

		int locIndex = context.GetArg(1).IntValue();
		Value value = context.GetArg(2);
		int uniformType = context.GetArg(3).IntValue();
		int count = context.GetArg(4).IntValue();

		BinaryData* rawData = nullptr;
		if (value.Type() == ValueType::Map) rawData = ValueToRawData(value);
		if (rawData != nullptr && rawData->bytes != nullptr && rawData->length > 0) {
			if (count <= 0) count = 1;
			SetShaderValueV(materialPtr->shader, locIndex, rawData->bytes, uniformType, count);
			return IntrinsicResult::Null;
		}

		int components = ShaderUniformComponentCount(uniformType);
		if (IsShaderUniformFloatType(uniformType)) {
			std::vector<float> packed;
			PackFloatUniformData(value, components, count, packed);
			SetShaderValueV(materialPtr->shader, locIndex, packed.data(), uniformType, count);
			return IntrinsicResult::Null;
		}

		if (IsShaderUniformIntType(uniformType)) {
			std::vector<int> packed;
			PackIntUniformData(value, components, count, packed);
			SetShaderValueV(materialPtr->shader, locIndex, packed.data(), uniformType, count);
			return IntrinsicResult::Null;
		}

		if (IsShaderUniformUIntType(uniformType)) {
			std::vector<unsigned int> packed;
			PackUIntUniformData(value, components, count, packed);
			SetShaderValueV(materialPtr->shader, locIndex, packed.data(), uniformType, count);
			return IntrinsicResult::Null;
		}

		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetMaterialShaderValueV", WithNote(i,
		"Set a uniform array in a material's shader, from a list (of numbers or of vectors) or a "
		"RawData.  If count is 0, it is the number of elements in the list, or 1 for a RawData"));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.AddParam("locIndex");
	i.AddParam("mat");
	i.set_Code(INTRINSIC_LAMBDA {
		Material* materialPtr = GetMaterialPtr(context.GetArg(0));
		if (materialPtr == nullptr) return IntrinsicResult::Null;

		int locIndex = context.GetArg(1).IntValue();
		Matrix mat = ValueToMatrix(context.GetArg(2));
		SetShaderValueMatrix(materialPtr->shader, locIndex, mat);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetMaterialShaderValueMatrix", WithNote(i,
		"Set a matrix uniform in a material's shader"));

	i = Intrinsic::Create("");
	i.AddParam("material");
	i.AddParam("locIndex");
	i.AddParam("texture");
	i.set_Code(INTRINSIC_LAMBDA {
		Material* materialPtr = GetMaterialPtr(context.GetArg(0));
		if (materialPtr == nullptr) return IntrinsicResult::Null;

		int locIndex = context.GetArg(1).IntValue();
		Texture2D texture = ValueToTexture(context.GetArg(2));
		SetShaderValueTexture(materialPtr->shader, locIndex, texture);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetMaterialShaderValueTexture", WithNote(i,
		"Set a sampler2D uniform in a material's shader to a texture"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("meshId");
	i.AddParam("materialId");
	i.set_Code(INTRINSIC_LAMBDA {
		Model* modelPtr = GetModelPtr(context.GetArg(0));
		if (modelPtr == nullptr) return IntrinsicResult::Null;

		int meshId = context.GetArg(1).IntValue();
		int materialId = context.GetArg(2).IntValue();
		SetModelMeshMaterial(modelPtr, meshId, materialId);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetModelMeshMaterial", WithNote(i,
		"Set the material for a mesh"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("materialIndex");
	i.AddParam("shader");
	i.set_Code(INTRINSIC_LAMBDA {
		Value modelValue = context.GetArg(0);
		Model* modelPtr = GetModelPtr(modelValue);
		if (modelPtr == nullptr) return IntrinsicResult::Null;

		int idx = context.GetArg(1).IntValue();
		if (idx < 0 || idx >= modelPtr->materialCount) return IntrinsicResult::Null;

		Value shaderValue = context.GetArg(2);
		Shader shader = ValueToShader(shaderValue);
		if (shader.id == 0) return IntrinsicResult::Null;

		// The script keeps ownership of the shader (no TransferOwnership),
		// as raylib's UnloadModel does not unload material shaders.
		modelPtr->materials[idx].shader = shader;
		KeepModelMaterialRef(modelValue, "_materialShaders", Value(idx), shaderValue);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetModelMaterialShader", WithNote(i,
		"Set the shader of one material of a model. Use this to shade a model with a custom "
		"shader; BeginShaderMode does not affect DrawModel. The script keeps ownership of the "
		"shader and must unload it with UnloadShader."));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("materialIndex");
	i.AddParam("mapType");
	i.AddParam("texture");
	i.set_Code(INTRINSIC_LAMBDA {
		Value modelValue = context.GetArg(0);
		Model* modelPtr = GetModelPtr(modelValue);
		if (modelPtr == nullptr) return IntrinsicResult::Null;

		int idx = context.GetArg(1).IntValue();
		if (idx < 0 || idx >= modelPtr->materialCount) return IntrinsicResult::Null;
		int mapType = context.GetArg(2).IntValue();
		if (mapType < 0 || mapType >= MAX_MATERIAL_MAPS) return IntrinsicResult::Null;

		Value textureValue = context.GetArg(3);
		Texture texture = ValueToTexture(textureValue);
		if (texture.id == 0) return IntrinsicResult::Null;

		// The script keeps ownership of the texture (no TransferOwnership),
		// as raylib's UnloadModel does not unload material textures.
		modelPtr->materials[idx].maps[mapType].texture = texture;
		KeepModelMaterialRef(modelValue, "_materialTextures",
			Value(idx * MAX_MATERIAL_MAPS + mapType), textureValue);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetModelMaterialTexture", WithNote(i,
		"Set the texture of one map (MATERIAL_MAP_DIFFUSE, MATERIAL_MAP_SPECULAR...) of one "
		"material of a model. The script keeps ownership of the texture and must unload it with "
		"UnloadTexture."));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("materialIndex");
	i.AddParam("mapType");
	i.AddParam("color", ColorToValue(WHITE));
	i.set_Code(INTRINSIC_LAMBDA {
		Model* modelPtr = GetModelPtr(context.GetArg(0));
		if (modelPtr == nullptr) return IntrinsicResult::Null;

		int idx = context.GetArg(1).IntValue();
		if (idx < 0 || idx >= modelPtr->materialCount) return IntrinsicResult::Null;
		int mapType = context.GetArg(2).IntValue();
		if (mapType < 0 || mapType >= MAX_MATERIAL_MAPS) return IntrinsicResult::Null;

		modelPtr->materials[idx].maps[mapType].color = ValueToColor(context.GetArg(3));
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetModelMaterialColor", WithNote(i,
		"Set the color of one map (MATERIAL_MAP_DIFFUSE, MATERIAL_MAP_SPECULAR...) of one material "
		"of a model. The diffuse color tints the model, multiplied with the texture and the "
		"DrawModel tint."));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("meshIndex", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Value modelValue = context.GetArg(0);
		Model* modelPtr = GetModelPtr(modelValue);
		if (modelPtr == nullptr) return IntrinsicResult::Null;
		int idx = context.GetArg(1).IntValue();
		if (idx < 0 || idx >= modelPtr->meshCount) return IntrinsicResult::Null;

		Value meshValue = MeshToValue(modelPtr->meshes[idx]);
		MarkBorrowed(meshValue, modelValue);		// UnloadModel unloads it
		return IntrinsicResult(meshValue);
	});
	raylibModule.SetValue("GetModelMesh", WithNote(i,
		"Get one of a model's meshes, for DrawMesh, GetRayCollisionMesh, GetMeshBoundingBox, "
		"GetMeshBuffer, UpdateMeshBuffer and the like. The model owns the mesh: UnloadMesh of it "
		"does nothing, and once the model is unloaded it reads as unloaded too. Functions that "
		"change the Mesh struct itself (GenMeshTangents, UploadMesh) do "
		"not affect the model; use them before LoadModelFromMesh"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.set_Code(INTRINSIC_LAMBDA {
		Model* modelPtr = GetModelPtr(context.GetArg(0));
		if (modelPtr == nullptr) return IntrinsicResult::Null;
		return IntrinsicResult(MatrixToValue(modelPtr->transform));
	});
	raylibModule.SetValue("GetModelTransform", WithNote(i,
		"Get a model's local transform matrix, which DrawModel applies before the position, "
		"rotation and scale it is given"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("transform");
	i.set_Code(INTRINSIC_LAMBDA {
		Model* modelPtr = GetModelPtr(context.GetArg(0));
		if (modelPtr == nullptr) return IntrinsicResult::Null;
		modelPtr->transform = ValueToMatrix(context.GetArg(1));
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("SetModelTransform", WithNote(i,
		"Set a model's local transform matrix, which DrawModel applies before the position, "
		"rotation and scale it is given"));

	// Model animations

	i = Intrinsic::Create("");
	i.AddParam("fileName");
	i.set_Code(INTRINSIC_LAMBDA {
		String path;
		if (!fs::LoaderPath(context.GetArg(0), path)) return IntrinsicResult::Null;
		int animCount = 0;
		ModelAnimation* animations = LoadModelAnimations(path.c_str(), &animCount);
		if (animations == nullptr || animCount <= 0) return IntrinsicResult::Null;

		Value arrayHandle = NewResourceHandle(ModelAnimationArray{animations, animCount});
		ValueList result;
		for (int n = 0; n < animCount; n++) {
			result.Add(ModelAnimationArrayItemToValue(arrayHandle, animations[n], n));
		}

		return IntrinsicResult(DynamicList(result));
	});
	raylibModule.SetValue("LoadModelAnimations", WithNote(i,
		"Load model animations from a file. Returns a list of animations (maps with name, "
		"boneCount and keyframeCount), or null on failure; unload with UnloadModelAnimations"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("animation");
	i.AddParam("frame", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Model model = ValueToModel(context.GetArg(0));
		ModelAnimation animation = ValueToModelAnimation(context.GetArg(1));
		float frame = context.GetArg(2).FloatValue();
		UpdateModelAnimation(model, animation, frame);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UpdateModelAnimation", WithNote(i,
		"Update model animation data (vertex buffers / bone matrices) to the pose at a given frame. "
		"frame may be fractional, interpolating between two frames. With CPU skinning the vertex "
		"data is uploaded to the GPU now; with GPU skinning, bone matrices go to the shader when "
		"the model is drawn"));

#ifndef PLATFORM_WEB
	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("animationA");
	i.AddParam("frameA", Value::zero);
	i.AddParam("animationB");
	i.AddParam("frameB", Value::zero);
	i.AddParam("blend", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		Model model = ValueToModel(context.GetArg(0));
		ModelAnimation animationA = ValueToModelAnimation(context.GetArg(1));
		float frameA = context.GetArg(2).FloatValue();
		ModelAnimation animationB = ValueToModelAnimation(context.GetArg(3));
		float frameB = context.GetArg(4).FloatValue();
		float blend = context.GetArg(5).FloatValue();
		UpdateModelAnimationEx(model, animationA, frameA, animationB, frameB, blend);
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UpdateModelAnimationEx", WithNote(i,
		"Update model animation data (vertex buffers / bone matrices) to a pose blending two "
		"animations at given frames (blend 0-1, 0 being all animationA). Frames may be fractional, "
		"interpolating between two frames. Not available on web"));
#endif

	i = Intrinsic::Create("");
	i.AddParam("animations");
	i.set_Code(INTRINSIC_LAMBDA {
		ModelAnimationArray array;
		if (!TakeResource(ModelAnimationArrayMap(context.GetArg(0)), &array)) return IntrinsicResult::Null;

		UnloadModelAnimations(array.animations, array.count);
		rcModelAnimation -= array.count;
		return IntrinsicResult::Null;
	});
	raylibModule.SetValue("UnloadModelAnimations", WithNote(i,
		"Unload the list of animations LoadModelAnimations returned (passing any one of them "
		"unloads them all)"));

	i = Intrinsic::Create("");
	i.AddParam("model");
	i.AddParam("animation");
	i.set_Code(INTRINSIC_LAMBDA {
		Model model = ValueToModel(context.GetArg(0));
		ModelAnimation animation = ValueToModelAnimation(context.GetArg(1));
		return IntrinsicResult(IsModelAnimationValid(model, animation));
	});
	raylibModule.SetValue("IsModelAnimationValid", WithNote(i,
		"Check whether an animation's skeleton matches a model's (only the number of bones and "
		"parent connections are checked)"));

	i = Intrinsic::Create("");
	i.AddParam("animation");
	i.AddParam("frame", Value::zero);
	i.set_Code(INTRINSIC_LAMBDA {
		ModelAnimation anim = ValueToModelAnimation(context.GetArg(0));
		if (anim.keyframePoses == nullptr) return IntrinsicResult::Null;
		int frame = context.GetArg(1).IntValue();
		if (frame < 0 || frame >= anim.keyframeCount) return IntrinsicResult::Null;
		ModelAnimPose pose = anim.keyframePoses[frame];
		if (pose == nullptr) return IntrinsicResult::Null;

		ValueList result;
		for (unsigned int b = 0; b < anim.boneCount; b++) result.Add(TransformToValue(pose[b]));
		return IntrinsicResult(DynamicList(result));
	});
	raylibModule.SetValue("GetModelAnimationPose", WithNote(i,
		"Get an animation's bone poses at one keyframe: a list of {translation, rotation, scale}, "
		"one per bone (in the order of the model's bones list). Returns null if the frame is out "
		"of range"));

	// Collision detection

	i = Intrinsic::Create("");
	i.AddParam("center1");
	i.AddParam("radius1");
	i.AddParam("center2");
	i.AddParam("radius2");
	i.set_Code(INTRINSIC_LAMBDA {
		Vector3 center1 = ValueToVector3(context.GetArg(0));
		float radius1 = context.GetArg(1).FloatValue();
		Vector3 center2 = ValueToVector3(context.GetArg(2));
		float radius2 = context.GetArg(3).FloatValue();
		return IntrinsicResult(CheckCollisionSpheres(center1, radius1, center2, radius2));
	});
	raylibModule.SetValue("CheckCollisionSpheres", WithNote(i,
		"Check collision between two spheres; returns true or false"));

	i = Intrinsic::Create("");
	i.AddParam("box1");
	i.AddParam("box2");
	i.set_Code(INTRINSIC_LAMBDA {
		BoundingBox box1 = ValueToBoundingBox(context.GetArg(0));
		BoundingBox box2 = ValueToBoundingBox(context.GetArg(1));
		return IntrinsicResult(CheckCollisionBoxes(box1, box2));
	});
	raylibModule.SetValue("CheckCollisionBoxes", WithNote(i,
		"Check collision between two bounding boxes (each defined by its min and max points); "
		"returns true or false"));

	i = Intrinsic::Create("");
	i.AddParam("box");
	i.AddParam("center");
	i.AddParam("radius");
	i.set_Code(INTRINSIC_LAMBDA {
		BoundingBox box = ValueToBoundingBox(context.GetArg(0));
		Vector3 center = ValueToVector3(context.GetArg(1));
		float radius = context.GetArg(2).FloatValue();
		return IntrinsicResult(CheckCollisionBoxSphere(box, center, radius));
	});
	raylibModule.SetValue("CheckCollisionBoxSphere", WithNote(i,
		"Check collision between bounding box and sphere; returns true or false"));

	i = Intrinsic::Create("");
	i.AddParam("ray");
	i.AddParam("center");
	i.AddParam("radius");
	i.set_Code(INTRINSIC_LAMBDA {
		Ray ray = ValueToRay(context.GetArg(0));
		Vector3 center = ValueToVector3(context.GetArg(1));
		float radius = context.GetArg(2).FloatValue();
		RayCollision result = GetRayCollisionSphere(ray, center, radius);
		return IntrinsicResult(RayCollisionToValue(result));
	});
	raylibModule.SetValue("GetRayCollisionSphere", WithNote(i,
		"Get collision info between ray and sphere, as a map with hit, distance, point and normal"));

	i = Intrinsic::Create("");
	i.AddParam("ray");
	i.AddParam("box");
	i.set_Code(INTRINSIC_LAMBDA {
		Ray ray = ValueToRay(context.GetArg(0));
		BoundingBox box = ValueToBoundingBox(context.GetArg(1));
		RayCollision result = GetRayCollisionBox(ray, box);
		return IntrinsicResult(RayCollisionToValue(result));
	});
	raylibModule.SetValue("GetRayCollisionBox", WithNote(i,
		"Get collision info between ray and bounding box, as a map with hit, distance, point and "
		"normal"));

	i = Intrinsic::Create("");
	i.AddParam("ray");
	i.AddParam("mesh");
	i.AddParam("transform", MatrixToValue(MatrixIdentity()));
	i.set_Code(INTRINSIC_LAMBDA {
		Ray ray = ValueToRay(context.GetArg(0));
		Mesh mesh = ValueToMesh(context.GetArg(1));
		Matrix transform = ValueToMatrix(context.GetArg(2));
		RayCollision result = GetRayCollisionMesh(ray, mesh, transform);
		return IntrinsicResult(RayCollisionToValue(result));
	});
	raylibModule.SetValue("GetRayCollisionMesh", WithNote(i,
		"Get collision info between ray and mesh (placed by transform), as a map with hit, "
		"distance, point and normal"));

	i = Intrinsic::Create("");
	i.AddParam("ray");
	i.AddParam("p1");
	i.AddParam("p2");
	i.AddParam("p3");
	i.set_Code(INTRINSIC_LAMBDA {
		Ray ray = ValueToRay(context.GetArg(0));
		Vector3 p1 = ValueToVector3(context.GetArg(1));
		Vector3 p2 = ValueToVector3(context.GetArg(2));
		Vector3 p3 = ValueToVector3(context.GetArg(3));
		RayCollision result = GetRayCollisionTriangle(ray, p1, p2, p3);
		return IntrinsicResult(RayCollisionToValue(result));
	});
	raylibModule.SetValue("GetRayCollisionTriangle", WithNote(i,
		"Get collision info between ray and triangle (points in counter-clockwise winding), as a "
		"map with hit, distance, point and normal"));

	i = Intrinsic::Create("");
	i.AddParam("ray");
	i.AddParam("p1");
	i.AddParam("p2");
	i.AddParam("p3");
	i.AddParam("p4");
	i.set_Code(INTRINSIC_LAMBDA {
		Ray ray = ValueToRay(context.GetArg(0));
		Vector3 p1 = ValueToVector3(context.GetArg(1));
		Vector3 p2 = ValueToVector3(context.GetArg(2));
		Vector3 p3 = ValueToVector3(context.GetArg(3));
		Vector3 p4 = ValueToVector3(context.GetArg(4));
		RayCollision result = GetRayCollisionQuad(ray, p1, p2, p3, p4);
		return IntrinsicResult(RayCollisionToValue(result));
	});
	raylibModule.SetValue("GetRayCollisionQuad", WithNote(i,
		"Get collision info between ray and quad (points in counter-clockwise winding), as a map "
		"with hit, distance, point and normal"));
}
