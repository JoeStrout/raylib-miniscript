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

struct PendingFreeze {
	Value map;
	void (*beforeFreeze)(Value map);
};

// Per-program maps are not GC roots, so this list marks its own: a map made
// for a VM disposed before the latch stays alive until then, rather than
// leaving a dead Value here.
static std::vector<PendingFreeze>& mapsToFreeze() {
	static std::vector<PendingFreeze> maps;
	return maps;
}

static void MarkMapsToFreeze(void*) {
	for (const PendingFreeze& p : mapsToFreeze()) MiniScript::GCManager::Mark(p.map);
}

static void FreezeNow(const PendingFreeze& p) {
	if (p.beforeFreeze != nullptr) p.beforeFreeze(p.map);
	p.map.Freeze();
}

void FreezeAtLatch(const Value& map, void (*beforeFreeze)(Value map)) {
	static bool marking = false;
	if (!marking) {
		marking = true;
		MiniScript::GCManager::RegisterMarkCallback(MarkMapsToFreeze, nullptr);
	}
	PendingFreeze p = { map, beforeFreeze };
	if (latched) FreezeNow(p);
	else mapsToFreeze().push_back(p);
}

void FreezeHostMaps() {
	std::vector<PendingFreeze> maps;
	maps.swap(mapsToFreeze());
	for (const PendingFreeze& p : maps) FreezeNow(p);
}

void ResetForRestart() {
	latched = false;
	trustedRunning = false;
	hasTrusted = false;
	modal = false;
	mapsToFreeze().clear();
}

} // namespace sandbox
