//
//  HostMap.cpp
//  raylib-miniscript
//
//  See HostMap.h.
//

#include "HostMap.h"
#include "Sandbox.h"

using namespace MiniScript;

HostMap::HostMap(const char* displayName, BuildFn buildTemplate, CopyFn complete,
		bool freezeAtLatch, CopyFn beforeFreeze)
	: buildTemplate(buildTemplate), complete(complete), beforeFreeze(beforeFreeze),
	  freezeAtLatch(freezeAtLatch) {
	// HostMaps are function-local statics, so `this` outlives every program.
	perProgram = PerProgram::New([this]() { return MakeCopy(); }, String(displayName));
}

Value HostMap::Template() {
	if (templateValue.IsNull()) {
		templateValue = buildTemplate();
		GCManager::AddRoot(templateValue);
		templateValue.Freeze();
	}
	return templateValue;
}

Value HostMap::MakeCopy() {
	Value copy = Template().MapConcat(Value::Null);
	if (complete != nullptr) complete(copy);
	if (freezeAtLatch) sandbox::FreezeAtLatch(copy, beforeFreeze);
	return copy;
}

Value HostMap::Get() {
	return perProgram.Get();
}
