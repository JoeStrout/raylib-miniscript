//
//  RaylibIntrinsics.cpp
//  raylib-miniscript
//
//  Raylib intrinsics for MiniScript
//

#include "RaylibIntrinsics.h"
#include "HostMap.h"
#include "MoreIntrinsics.h"
#include "RaylibTypes.h"
#include "RawData.h"
#include "Matrix.h"
#include "raylib.h"
#include "miniscript.h"
#include <math.h>
#include <string.h>
#include <map>
#include "macros.h"

using namespace MiniScript;

// Helper methods, one per Raylib module (each defined in its own .cpp file)
void AddRAudioMethods(ValueDict& raylibModule);
void AddRCoreMethods(ValueDict& raylibModule);
void AddTrustedInterpreterGuards(ValueDict& raylibModule);
void AddRLglMethods(ValueDict& raylibModule);
void AddRModelsMethods(ValueDict& raylibModule);
void AddRMathMethods(ValueDict& raylibModule);
void AddRShapesMethods(ValueDict& raylibModule);
void AddRTextMethods(ValueDict& raylibModule);
void AddRTexturesMethods(ValueDict& raylibModule);

// And one more for all the constants
void AddConstants(ValueDict& raylibModule);

static Value BuildRaylibModule() {
	ValueDict raylibModule;
	AddRAudioMethods(raylibModule);
	AddRCoreMethods(raylibModule);
	AddRLglMethods(raylibModule);
	AddRModelsMethods(raylibModule);
	AddRMathMethods(raylibModule);
	AddRShapesMethods(raylibModule);
	AddRTextMethods(raylibModule);
	AddRTexturesMethods(raylibModule);
	AddConstants(raylibModule);
	AddTrustedInterpreterGuards(raylibModule);   // last: wraps bindings above
	return GCManager::NewMapFromDict(raylibModule);
}

// Add intrinsics to the interpreter
void AddRaylibIntrinsics() {
	Intrinsic f;

	// Create accessors for the classes
	f = Intrinsic::Create("RawData");
	f.set_Code(INTRINSIC_LAMBDA { return IntrinsicResult(RawDataClass()); });

	f = Intrinsic::Create("Matrix");
	f.set_Code(INTRINSIC_LAMBDA { return IntrinsicResult(MatrixClass()); });

	// The raylib module: each program's own copy of a template built on first
	// use (see HostMap.h), completed with that program's class maps.
	f = Intrinsic::Create("raylib");
	f.set_Code(INTRINSIC_LAMBDA {
		static HostMap hostMap("raylib", BuildRaylibModule, AddTypeClasses);
		return IntrinsicResult(hostMap.Get());
	});
}
