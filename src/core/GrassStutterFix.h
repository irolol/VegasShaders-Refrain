#pragma once

// UNOFFICIAL: native port of Grass Stutter Fix (mrfury97/FNV-Grass-Stutter-Fix).
// Eliminates main-thread UpdateGrass rebuild hitches during camera rotation, memoizes empty chunks,
// and budgets far CreateGrass calls per frame. Auto-yields if standalone GrassStutterFix.dll is loaded.
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>
#include "GpuDrivenWorld.h"

namespace GrassStutterFix {
namespace detail {

struct Vec3 { float x, y, z; };

typedef bool(__thiscall* LandIsLoadedFn)(void* land);
typedef void(__cdecl* UpdateGrassFn)(Vec3 pos, Vec3 dir, float angle);
typedef bool(__cdecl* ContainsChunkFn)(uint32_t grassID, uint32_t chunk);
typedef void(__cdecl* CreateGrassFn)(int32_t cx, int32_t cy, uint32_t block, void* land, uint32_t chunk, Vec3* vpos,
	void* node, Vec3 cam, void* param, float* density, float dist, float endDist, uint32_t heightLimit, int32_t water,
	float cellWater, uint32_t minSlope, uint32_t maxSlope);
typedef void(__cdecl* RemoveFromCellFn)(int32_t x, int32_t y);
typedef void(__cdecl* RemoveFromChunkFn)(uint32_t chunk);
typedef void(__cdecl* RemoveAllFn)();

constexpr uintptr_t kAddrLastGrassDir   = 0x011E0C08u;
constexpr uintptr_t kAddrLastGrassPos   = 0x011E0C14u;
inline const LandIsLoadedFn kLandIsLoaded  = reinterpret_cast<LandIsLoadedFn>(0x005394A0u);
inline const ContainsChunkFn kContainsRaw  = reinterpret_cast<ContainsChunkFn>(0x00B617B0u);

constexpr uintptr_t kSiteUpdateCam      = 0x0094C130u;
constexpr uintptr_t kSitesUpdateOther[4] = { 0x00451436u, 0x00454822u, 0x00858F18u, 0x005B7170u };
constexpr uintptr_t kSiteCreateGrass    = 0x0057DC1Du;
constexpr uintptr_t kSiteContainsChunk  = 0x0057DAD4u;
constexpr uintptr_t kSiteRemoveCell     = 0x0057D45Fu;
constexpr uintptr_t kSiteRemoveChunk    = 0x0057DD28u;
constexpr uintptr_t kSitesRemoveAll[2]  = { 0x0057D10Eu, 0x00B62A47u };
constexpr uintptr_t kSiteKeepOffscreenJz = 0x0057D93Bu;

struct Settings {
	bool  enabled       = true;
	bool  keepOffscreen = true;
	bool  skipTurnOnly  = true;
	bool  memoEmpty     = true;
	int   budget        = 150;
	float nearRadius    = 3000.0f;
};
inline Settings gSet = {};

inline UpdateGrassFn    oUpdateGrassCam      = nullptr;
inline UpdateGrassFn    oUpdateGrassOther[4] = {};
inline CreateGrassFn    oCreate              = nullptr;
inline ContainsChunkFn  oContains            = nullptr;
inline RemoveFromCellFn oRemoveCell          = nullptr;
inline RemoveFromChunkFn oRemoveChunk        = nullptr;
inline RemoveAllFn      oRemoveAll[2]        = {};

struct MemoEntry {
	int64_t cell = 0;
	std::vector<uint32_t> ids;
};
inline std::unordered_map<uint32_t, MemoEntry>            gMemo;
inline std::unordered_map<int64_t, std::vector<uint32_t>> gMemoCells;

inline bool     gInstalled    = false;
inline bool     gInCam        = false;
inline bool     gPending      = false;
inline bool     gHadCamUpdate = false;
inline int      gCreates      = 0;
inline int32_t  gLastCellX    = INT32_MIN;
inline int32_t  gLastCellY    = INT32_MIN;
inline uint32_t gSettingsRev  = 0xFFFFFFFFu;

inline int64_t CellKey(int32_t x, int32_t y) {
	return (static_cast<int64_t>(x) << 32) | static_cast<uint32_t>(y);
}

inline void MemoClear() {
	gMemo.clear();
	gMemoCells.clear();
}

inline bool MemoHas(uint32_t chunk, uint32_t id) {
	auto it = gMemo.find(chunk);
	if (it == gMemo.end()) return false;
	for (uint32_t v : it->second.ids) {
		if (v == id) return true;
	}
	return false;
}

inline void MemoAdd(int32_t cx, int32_t cy, uint32_t chunk, uint32_t id) {
	auto it = gMemo.find(chunk);
	if (it == gMemo.end()) {
		const int64_t ck = CellKey(cx, cy);
		it = gMemo.emplace(chunk, MemoEntry{ ck, {} }).first;
		gMemoCells[ck].push_back(chunk);
	}
	it->second.ids.push_back(id);
}

inline uintptr_t PatchRelCall(uintptr_t at, void* fn) {
	const uintptr_t prev = at + 5u + static_cast<uintptr_t>(*reinterpret_cast<const int32_t*>(at + 1));
	SafeWrite32(at + 1, static_cast<UInt32>(reinterpret_cast<uintptr_t>(fn) - at - 5u));
	return prev;
}

inline bool PatchBytes(uintptr_t at, const uint8_t* expect, const uint8_t* repl, size_t n) {
	if (memcmp(reinterpret_cast<const void*>(at), expect, n) != 0) return false;
	DWORD old = 0;
	if (!VirtualProtect(reinterpret_cast<void*>(at), n, PAGE_EXECUTE_READWRITE, &old)) return false;
	memcpy(reinterpret_cast<void*>(at), repl, n);
	VirtualProtect(reinterpret_cast<void*>(at), n, old, &old);
	return true;
}

inline void LoadSettings() {
	gSet = Settings{};
	if (!TheSettingManager) return;
	SettingManager::Configuration::ConfigNode node;
	if (TheSettingManager->Config.FillNode(&node, "Shaders.Grass.StutterFix", "Enabled"))
		gSet.enabled = node.BoolValue;
	if (TheSettingManager->Config.FillNode(&node, "Shaders.Grass.StutterFix", "KeepOffscreen"))
		gSet.keepOffscreen = node.BoolValue;
	if (TheSettingManager->Config.FillNode(&node, "Shaders.Grass.StutterFix", "SkipTurnOnly"))
		gSet.skipTurnOnly = node.BoolValue;
	if (TheSettingManager->Config.FillNode(&node, "Shaders.Grass.StutterFix", "MemoEmpty"))
		gSet.memoEmpty = node.BoolValue;
	if (TheSettingManager->Config.FillNode(&node, "Shaders.Grass.StutterFix", "Budget"))
		gSet.budget = std::clamp(node.IntValue, 0, 10000);
	if (TheSettingManager->Config.FillNode(&node, "Shaders.Grass.StutterFix", "NearRadius"))
		gSet.nearRadius = std::clamp(node.FloatValue, 0.0f, 32768.0f);
	if (TheSettingManager) gSettingsRev = TheSettingManager->SettingsRevision;
}

inline void RefreshLiveSettings() {
	if (!TheSettingManager || TheSettingManager->SettingsRevision == gSettingsRev) return;
	gSettingsRev = TheSettingManager->SettingsRevision;
	SettingManager::Configuration::ConfigNode node;
	if (TheSettingManager->Config.FillNode(&node, "Shaders.Grass.StutterFix", "SkipTurnOnly"))
		gSet.skipTurnOnly = node.BoolValue;
	if (TheSettingManager->Config.FillNode(&node, "Shaders.Grass.StutterFix", "Budget"))
		gSet.budget = std::clamp(node.IntValue, 0, 10000);
	if (TheSettingManager->Config.FillNode(&node, "Shaders.Grass.StutterFix", "NearRadius"))
		gSet.nearRadius = std::clamp(node.FloatValue, 0.0f, 32768.0f);
}

inline bool __cdecl Hook_Contains(uint32_t id, uint32_t chunk) {
	if (oContains(id, chunk)) return true;
	if (gSet.memoEmpty && MemoHas(chunk, id)) return true;
	return false;
}

inline void __cdecl Hook_Create(int32_t cx, int32_t cy, uint32_t block, void* land, uint32_t chunk, Vec3* vpos, void* node,
	Vec3 cam, void* param, float* density, float dist, float endDist, uint32_t heightLimit, int32_t water, float cellWater,
	uint32_t minSlope, uint32_t maxSlope)
{
	if (gInCam && gSet.budget > 0 && gCreates >= gSet.budget && vpos) {
		const float dx = vpos->x + 256.0f - cam.x;
		const float dy = vpos->y + 256.0f - cam.y;
		if (dx * dx + dy * dy > gSet.nearRadius * gSet.nearRadius) {
			gPending = true;
			return;
		}
	}
	gCreates++;
	oCreate(cx, cy, block, land, chunk, vpos, node, cam, param, density, dist, endDist, heightLimit, water, cellWater, minSlope, maxSlope);
	if (gSet.memoEmpty && param) {
		const uint32_t id = *reinterpret_cast<const uint32_t*>(static_cast<const char*>(param) + 4);
		if (!kContainsRaw(id, chunk) && land && kLandIsLoaded(land)) {
			MemoAdd(cx, cy, chunk, id);
		}
	}
}

inline void __cdecl Hook_RemoveCell(int32_t x, int32_t y) {
	auto it = gMemoCells.find(CellKey(x, y));
	if (it != gMemoCells.end()) {
		for (uint32_t c : it->second) gMemo.erase(c);
		gMemoCells.erase(it);
	}
	oRemoveCell(x, y);
}

inline void __cdecl Hook_RemoveChunk(uint32_t chunk) {
	gMemo.erase(chunk);
	oRemoveChunk(chunk);
}

inline void __cdecl Hook_RemoveAll0() {
	MemoClear();
	GpuDrivenWorld::OnGrassRemovedAll();
	oRemoveAll[0]();
}

inline void __cdecl Hook_RemoveAll1() {
	MemoClear();
	GpuDrivenWorld::OnGrassRemovedAll();
	oRemoveAll[1]();
}

inline void __cdecl Hook_UpdateGrassCam(Vec3 pos, Vec3 dir, float angle) {
	RefreshLiveSettings();
	const Vec3& lastPos = *reinterpret_cast<const Vec3*>(kAddrLastGrassPos);
	const float mx = pos.x - lastPos.x;
	const float my = pos.y - lastPos.y;
	const bool moved = (mx * mx + my * my) > (64.0f * 64.0f);
	const int32_t cx = static_cast<int32_t>(floorf(pos.x / 4096.0f));
	const int32_t cy = static_cast<int32_t>(floorf(pos.y / 4096.0f));
	const bool sameCell = (cx == gLastCellX && cy == gLastCellY);
	if (gSet.keepOffscreen && gSet.skipTurnOnly && !moved && !gPending && sameCell && gHadCamUpdate) {
		return;
	}
	if (gLastCellX != INT32_MIN && (abs(cx - gLastCellX) > 1 || abs(cy - gLastCellY) > 1)) {
		MemoClear();
	}
	gLastCellX = cx;
	gLastCellY = cy;
	gInCam = true;
	gPending = false;
	gCreates = 0;
	oUpdateGrassCam(pos, dir, angle);
	gInCam = false;
	gHadCamUpdate = true;
}

inline void OtherUpdate(int idx, Vec3 pos, Vec3 dir, float angle) {
	MemoClear();
	gPending = false;
	gHadCamUpdate = false;
	oUpdateGrassOther[idx](pos, dir, angle);
}

inline void __cdecl Hook_UpdateOther0(Vec3 p, Vec3 d, float a) { OtherUpdate(0, p, d, a); }
inline void __cdecl Hook_UpdateOther1(Vec3 p, Vec3 d, float a) { OtherUpdate(1, p, d, a); }
inline void __cdecl Hook_UpdateOther2(Vec3 p, Vec3 d, float a) { OtherUpdate(2, p, d, a); }
inline void __cdecl Hook_UpdateOther3(Vec3 p, Vec3 d, float a) { OtherUpdate(3, p, d, a); }

} // namespace detail

inline void Install() {
	if (GetModuleHandleA("GrassStutterFix.dll") != nullptr) {
		Logger::Log("UNOFFICIAL GrassStutterFix: standalone GrassStutterFix.dll detected; built-in hooks yielded");
		return;
	}
	detail::LoadSettings();
	if (!detail::gSet.enabled) {
		Logger::Log("UNOFFICIAL GrassStutterFix: disabled via Shaders.Grass.StutterFix.Enabled");
		return;
	}

	auto isRelCall = [](uintptr_t at) -> bool { return *reinterpret_cast<const uint8_t*>(at) == 0xE8u; };
	bool allUpdateCallsValid = isRelCall(detail::kSiteUpdateCam);
	for (int i = 0; i < 4; i++) {
		if (!isRelCall(detail::kSitesUpdateOther[i])) allUpdateCallsValid = false;
	}
	if (!allUpdateCallsValid) {
		Logger::Log("UNOFFICIAL GrassStutterFix: UpdateGrass call sites differ from vanilla (another plugin?); stayed off");
		return;
	}

	void* otherHooks[4] = {
		reinterpret_cast<void*>(&detail::Hook_UpdateOther0),
		reinterpret_cast<void*>(&detail::Hook_UpdateOther1),
		reinterpret_cast<void*>(&detail::Hook_UpdateOther2),
		reinterpret_cast<void*>(&detail::Hook_UpdateOther3),
	};
	detail::oUpdateGrassCam = reinterpret_cast<detail::UpdateGrassFn>(
		detail::PatchRelCall(detail::kSiteUpdateCam, reinterpret_cast<void*>(&detail::Hook_UpdateGrassCam)));
	for (int i = 0; i < 4; i++) {
		detail::oUpdateGrassOther[i] = reinterpret_cast<detail::UpdateGrassFn>(
			detail::PatchRelCall(detail::kSitesUpdateOther[i], otherHooks[i]));
	}

	if (isRelCall(detail::kSiteCreateGrass)) {
		detail::oCreate = reinterpret_cast<detail::CreateGrassFn>(
			detail::PatchRelCall(detail::kSiteCreateGrass, reinterpret_cast<void*>(&detail::Hook_Create)));
	} else {
		detail::gSet.budget = 0;
		detail::gSet.memoEmpty = false;
	}

	if (detail::gSet.memoEmpty) {
		const bool memoCallsValid =
			isRelCall(detail::kSiteContainsChunk) &&
			isRelCall(detail::kSiteRemoveCell) &&
			isRelCall(detail::kSiteRemoveChunk) &&
			isRelCall(detail::kSitesRemoveAll[0]) &&
			isRelCall(detail::kSitesRemoveAll[1]);
		if (memoCallsValid) {
			detail::oContains    = reinterpret_cast<detail::ContainsChunkFn>(detail::PatchRelCall(detail::kSiteContainsChunk, reinterpret_cast<void*>(&detail::Hook_Contains)));
			detail::oRemoveCell  = reinterpret_cast<detail::RemoveFromCellFn>(detail::PatchRelCall(detail::kSiteRemoveCell, reinterpret_cast<void*>(&detail::Hook_RemoveCell)));
			detail::oRemoveChunk = reinterpret_cast<detail::RemoveFromChunkFn>(detail::PatchRelCall(detail::kSiteRemoveChunk, reinterpret_cast<void*>(&detail::Hook_RemoveChunk)));
			detail::oRemoveAll[0] = reinterpret_cast<detail::RemoveAllFn>(detail::PatchRelCall(detail::kSitesRemoveAll[0], reinterpret_cast<void*>(&detail::Hook_RemoveAll0)));
			detail::oRemoveAll[1] = reinterpret_cast<detail::RemoveAllFn>(detail::PatchRelCall(detail::kSitesRemoveAll[1], reinterpret_cast<void*>(&detail::Hook_RemoveAll1)));
		} else {
			detail::gSet.memoEmpty = false;
		}
	}

	if (detail::gSet.keepOffscreen) {
		static constexpr uint8_t kJz[6]  = { 0x0F, 0x84, 0x07, 0x03, 0x00, 0x00 };
		static constexpr uint8_t kNop[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
		if (!detail::PatchBytes(detail::kSiteKeepOffscreenJz, kJz, kNop, 6)) {
			detail::gSet.keepOffscreen = false;
		}
	}

	detail::gInstalled = true;
	Logger::Log("UNOFFICIAL GrassStutterFix: active (keepOffscreen=%d skipTurnOnly=%d memo=%d budget=%d nearRadius=%.0f)",
		detail::gSet.keepOffscreen ? 1 : 0,
		(detail::gSet.keepOffscreen && detail::gSet.skipTurnOnly) ? 1 : 0,
		detail::gSet.memoEmpty ? 1 : 0,
		detail::gSet.budget,
		detail::gSet.nearRadius);
}

inline void OnMainGameLoop() {
	if (detail::gInstalled && detail::gPending) {
		*reinterpret_cast<detail::Vec3*>(detail::kAddrLastGrassDir) = { 0.0f, 0.0f, 0.0f };
	}
}

inline void ResetState() {
	detail::MemoClear();
	detail::gPending = false;
	detail::gHadCamUpdate = false;
	detail::gLastCellX = INT32_MIN;
	detail::gLastCellY = INT32_MIN;
}

} // namespace GrassStutterFix
