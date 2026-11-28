//
//  Sandbox.cpp
//  raylib-miniscript
//
//  See Sandbox.h.
//

#include "Sandbox.h"
#include <vector>

namespace sandbox {

using MiniScript::Value;

static bool latched = false;
static bool trustedRunning = false;
static bool hasTrusted = false;
static bool modal = false;

void Latch() { latched = true; }
bool IsLatched() { return latched; }
bool IsRestricted() { return latched && !trustedRunning; }
bool IsTrustedRunning() { return trustedRunning; }

TrustScope::TrustScope(bool trusted) : prev(trustedRunning) {
	trustedRunning = trusted;
}

TrustScope::~TrustScope() {
	trustedRunning = prev;
}

void SetHasTrusted() { hasTrusted = true; }
bool HasTrusted() { return hasTrusted; }

void SetModal(bool m) { modal = m; }
bool IsModal() { return modal; }

bool InputBlocked() { return modal && !trustedRunning; }

// Every registered map is a GC root already, so this list need not be.
static std::vector<Value>& mapsToFreeze() {
	static std::vector<Value> maps;
	return maps;
}

void FreezeAtLatch(const Value& map) {
	if (latched) map.Freeze();
	else mapsToFreeze().push_back(map);
}

void FreezeHostMaps() {
	for (const Value& map : mapsToFreeze()) map.Freeze();
	mapsToFreeze().clear();
}

} // namespace sandbox
