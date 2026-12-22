// Sun shadow cascade walk, mover tracking, and stats (extracted from ShadowManager.cpp).
#include "OuterRingLod.h"
#include "SkinBones.h"	// 2026-11-18: a skin's bone slots may be stale
#include "ClothWind.h"	// UNOFFICIAL 2026-11-21: sync c248 tracking across ViewModelShadowMap constant restore
#include "SunFadeDeferred.h"	// UNOFFICIAL 2026-11-21: static/dynamic split during DeferredFade
#include "ShadowFaceCull.h"
#include "PortalVisibility.h"	// UNOFFICIAL 2026-11-24: skip occluded-room refs in interior reflections and spot/fallback shadows
#include "../effects/Puddles/PuddleMap.h"	// 2026-11-12 Puddles map mode
#include "PointShadowSchedule.h"
#include "PointShadowForward.h"
#include "BeatSeries.h"	// UNOFFICIAL 2026-11-11 the beat detector's per-frame series
#include "TestTools.h"	// UNOFFICIAL: NVR_TEST_TOOLS (SkipWhenFadedCheck)
#include "OrthoProbe.h"	// UNOFFICIAL 2026-10-17 test tools: ortho map caster dump
#include "SunShadowStats.h"	// UNOFFICIAL 2026-10-21 test tools: where the sun cascades' CPU time goes
#include "../effects/CoverMap/CoverMap.h"	// UNOFFICIAL 2026-10-27 Persistent wetness and snow: CoverMapOrthoFrame
#include "DisplaceShadows.h"	// UNOFFICIAL 2026-10-27 displacement shadows: the land drawn with its bumps into the sun cascades
#include "ShadowAtlas.h"	// UNOFFICIAL 2026-10-30 ShadowAtlas (INTERIOR-SHADOWS-MODERN step 1)
#include "DeferredLamps.h"	// UNOFFICIAL 2026-11-23 deferred exterior night lamp shadows via ShadowAtlas
#include "CapsuleShadows.h"	// UNOFFICIAL 2026-10-31 CapsuleShadows (steps 2-3): DropActors
#include "PipboyFit.h"	// UNOFFICIAL 2026-11-04 ViewModelShadows: its object cleared before the viewmodel map
#include "NpcCharacterMaps.h"	// UNOFFICIAL 2026-11-08 CharacterShadowMapNpcs
#include "ViewModelLight.h"	// UNOFFICIAL 2026-11-15 DeferredFirstPerson: the view model map's light transform for the first-person deferred sun pass
#include "GpuProfiler.h"
#include "Occlusion.h"	// UNOFFICIAL 2026-11-29 occluded shadow casters
#include "ShadowManagerInternal.h"
using namespace ShadowManagerInternal;

// UNOFFICIAL 2026-11-04 (from Physically-Based-Reloaded ShadowManager::CastsIntoView, per cascade of the one walk) caster culling: the
// bound swept the way the light travels (a capsule) must reach what the cascade shades, the view inside the cascade's sphere, or
// nothing it shadows is ever seen. The sweep runs as far as a shadow falls from the bound's top to CasterDrop below its bottom. A
// capsule wholly behind one of the view's sides, or wholly outside the cascade sphere, is out. Conservative. Covered casters
// (SkipCoveredCasters): Shadow.hlsl takes a pixel from the first cascade whose sphere holds it and cross-fades into the next over
// the band (ShadowCascadeBands); a capsule wholly inside an earlier cascade's sphere less its band (less the margin) only shades
// pixels that cascade answers for, so it is left out of this one. Only the cascades RenderShadowMaps marks (drawn fresh every
// frame: a kept cascade would show what was left out as the camera turns). Returns the cascades of mask the caster still goes to.
unsigned ShadowManager::SunCastMask(const NiBound* Bound, unsigned mask) {
	if (!(mask & SunCastAny) || !Bound || Bound->Radius <= 0.0f) return mask;
	const D3DXVECTOR3 start(Bound->Center.x - TheRenderManager->CameraPosition.x, Bound->Center.y - TheRenderManager->CameraPosition.y,
		Bound->Center.z - TheRenderManager->CameraPosition.z);
	const float r = Bound->Radius;
	const ShadowsExteriorEffect::ShadowMapStruct& settings = TheShaderManager->Effects.ShadowsExteriors->Settings.ShadowMaps;
	const float length = (std::min)((2.0f * r + settings.CasterDrop) * SunCastPerHeight, 200000.0f);
	const D3DXVECTOR3 end = start + SunCastDir * length;
	for (unsigned rest = mask & SunCastAny, c; rest; ) {
		rest = ForEachSunCascade(rest, c);
		bool out = false;
		for (int k = 0; k < SunCoveringCount[c] && !out; k++) {
			const D3DXVECTOR3 centre(SunCovering[c][k].x, SunCovering[c][k].y, SunCovering[c][k].z);
			const float inner = SunCovering[c][k].w - settings.CasterMargin - r;
			if (inner <= 0.0f) continue;
			const D3DXVECTOR3 a = start - centre, b = end - centre;
			if (D3DXVec3LengthSq(&a) <= inner * inner && D3DXVec3LengthSq(&b) <= inner * inner) { SunCastersCovered++; out = true; }
		}
		if (!out && (SunCastView & (1u << c))) {
			const D3DXPLANE* planes = TheShaderManager->Effects.ShadowsExteriors->ShadowMaps[c].CasterPlanes;
			for (int p = 0; p < 4 && !out; p++)
				if (D3DXPlaneDotCoord(&planes[p], &start) < -r && D3DXPlaneDotCoord(&planes[p], &end) < -r) out = true;
			if (!out) {	// the sweep's nearest point to the sphere's centre
				const D3DXVECTOR3 centre(SunCastSphere[c].x, SunCastSphere[c].y, SunCastSphere[c].z);
				const D3DXVECTOR3 toCentre = centre - start;
				const float along = std::clamp(D3DXVec3Dot(&toCentre, &SunCastDir), 0.0f, length);
				const D3DXVECTOR3 nearest = start + SunCastDir * along - centre;
				const float reach = SunCastSphere[c].w + r + settings.CasterMargin;
				out = D3DXVec3LengthSq(&nearest) > reach * reach;
			}
			if (out) SunCastersCulled++;
		}
		if (out) mask &= ~(1u << c);
	}
	return mask;
}

// UNOFFICIAL 2026-11-29 Occlusion (core/Occlusion.h): a caster whose bound, swept the way the light travels (as far as SunCastMask's
// sweep), lies wholly behind what the main view sees can only shadow hidden ground: it is left out of the cascades drawn fresh this
// frame. Tested at the object level (WalkSunCell) and for land squares, not per shape.
unsigned ShadowManager::SunOcclusionMask(NiAVObject* Node, const NiBound* Bound, unsigned mask) {
	const unsigned fresh = mask & SunCastFresh;
	if (!fresh || !Bound || Bound->Radius <= 0.0f) return mask;
	const float r = Bound->Radius;
	const float length = (std::min)((2.0f * r + TheShaderManager->Effects.ShadowsExteriors->Settings.ShadowMaps.CasterDrop) * SunCastPerHeight, 200000.0f);
	const float centre[3] = { Bound->Center.x, Bound->Center.y, Bound->Center.z };
	const float dir[3] = { SunCastDir.x, SunCastDir.y, SunCastDir.z };
	return Occlusion::SweptCovered(Node, centre, r, dir, length) ? mask & ~fresh : mask;
}

namespace {
	UInt8 SunFormKindMask[256] = {};
	float SunMinRadius[4] = {};
}

void ShadowManager::WalkSunCascades(unsigned mask) {
	for (int c = 0; c < 4; c++) SunCasters[c].clear();
	WalkSunDynamic = false;
	if (!mask) return;

	for (int k = 0; k < 256; k++) SunFormKindMask[k] = 0u;
	for (unsigned rest = mask, c; rest; ) {
		rest = ForEachSunCascade(rest, c);
		const ShadowsExteriorEffect::FormsStruct* f = SunForms[c];
		const UInt8 bit = (UInt8)(1u << c);
		SunMinRadius[c] = f->MinRadius;
		for (int k = 0; k < 256; k++) {
			typedef TESForm::FormType Kind;
			bool allow = true;
			switch (k) {
			case Kind::kFormType_Land:               allow = false; break;
			case Kind::kFormType_Activator:          allow = f->Activators; break;
			case Kind::kFormType_Apparatus:          allow = f->Apparatus; break;
			case Kind::kFormType_Book:               allow = f->Books; break;
			case Kind::kFormType_Container:          allow = f->Containers; break;
			case Kind::kFormType_Door:               allow = f->Doors; break;
			case Kind::kFormType_Misc:               allow = f->Misc; break;
			case Kind::kFormType_Tree:               allow = f->Trees; break;
			case Kind::kFormType_Furniture:          allow = f->Furniture; break;
			case Kind::kFormType_NPC:
			case Kind::kFormType_Creature:
			case Kind::kFormType_LeveledCreature:    allow = f->Actors; break;
			case Kind::kFormType_Stat:
			case Kind::kFormType_StaticCollection:
			case Kind::kFormType_MoveableStatic:     allow = f->Statics; break;
			default:                                 allow = true; break;
			}
			if (allow) SunFormKindMask[k] |= bit;
		}
	}

	// The LOD sections are walked only when some cascade in the mask uses LOD forms.
	// Individual LOD chunks already covered by OuterRingLod's active camera-centered radius
	// are skipped per-node inside WalkSunChildren (so distant LOD beyond SmoothObjRadius /
	// SmoothTerRadius keeps casting sun shadows seamlessly across cascades).
	unsigned lodMask = 0;
	for (unsigned rest = mask, c; rest; ) { rest = ForEachSunCascade(rest, c); if (SunForms[c]->Lod) lodMask |= 1u << c; }
	if (lodMask) {
		WalkSunChildren(BGSTerrainManager::GetRootLandLODNode(), lodMask, true, true);
		WalkSunChildren(BGSTerrainManager::GetRootObjectLODNode(), lodMask, false, true);
	}
	if (!Player->GetWorldSpace()) {
		WalkSunCell(Player->parentCell, mask);
		return;
	}
	GridCellArray* cellArray = Tes->gridCellArray;
	const UInt32 cellCount = cellArray->size * cellArray->size;
	for (UInt32 i = 0; i < cellCount; i++) WalkSunCell(cellArray->GetCell(i), mask);
}

void ShadowManager::WalkSunCell(TESObjectCELL* Cell, unsigned mask) {
	if (!Cell || Cell->IsInterior()) return;

	unsigned landMask = 0;
	for (unsigned rest = mask, c; rest; ) { rest = ForEachSunCascade(rest, c); if (SunForms[c]->Terrain) landMask |= 1u << c; }
	if (landMask) {
		AccumulatingLand = true;
#if NVR_TEST_TOOLS
		OrthoProbe::CurrentLand = true; OrthoProbe::CurrentRef = nullptr;
#endif
		WalkSunChildren(Cell->GetChildNode(TESObjectCELL::kCellNode_Land), landMask, true, false);
		AccumulatingLand = false;
#if NVR_TEST_TOOLS
		OrthoProbe::CurrentLand = false;
#endif
	}

	for (TList<TESObjectREFR>::Entry* entry = &Cell->objectList.First; entry; entry = entry->next) {
		TESObjectREFR* const ref = entry->item;
		if (!ref || (ref->flags & TESForm::FormFlags::kFormFlags_NotCastShadows) != 0 || !ref->baseForm) continue;
		unsigned candMask = (unsigned)SunFormKindMask[ref->baseForm->formType] & mask;
		if (!candMask) continue;
		NiNode* const refNode = ref->GetNode();
		if (!refNode || (refNode->m_flags & NiAVObject::NiFlags::APP_CULLED) != 0) continue;
		const NiBound* const refBound = refNode->GetWorldBound();
		if (refBound) {
			const float r = refBound->Radius;
			for (unsigned rest = candMask, c; rest; ) {
				rest = ForEachSunCascade(rest, c);
				if (r < SunMinRadius[c]) candMask &= ~(1u << c);
			}
			if (!candMask) continue;
		}
		unsigned inMask = 0;
		for (unsigned rest = candMask, c; rest; ) {
			rest = ForEachSunCascade(rest, c);
			if (refNode->WithinFrustum(SunPlanes[c])) inMask |= 1u << c;
		}
		if (!inMask) continue;
		inMask = SunCastMask(refBound, inMask);	// UNOFFICIAL 2026-11-04 CasterCulling
		if (!inMask || IsRefracting(ref)) continue;
		inMask = SunOcclusionMask(refNode, refBound, inMask);	// UNOFFICIAL 2026-11-29 Occlusion
		if (!inMask) continue;
#if NVR_TEST_TOOLS
		OrthoProbe::CurrentRef = ref;
#endif
		WalkSunDynamic = RefMovesByKind(ref, refNode, false);
		WalkSunIsTree = ref->baseForm->formType == TESForm::FormType::kFormType_Tree;
		WalkSunChildren(refNode, inMask, false, false);
		WalkSunIsTree = false;
		WalkSunDynamic = false;
#if NVR_TEST_TOOLS
		OrthoProbe::CurrentRef = nullptr;
#endif
	}
}

void ShadowManager::WalkSunChildren(NiAVObject* Root, unsigned mask, bool isLand, bool isLOD) {
	if (Root == nullptr) return;

	const bool skipLoadedLod = isLOD && !isLand && TheShaderManager->Effects.ShadowsExteriors->Settings.ShadowMaps.LodSkipLoaded;
	const float outerLodR = isLOD ? (isLand ? OuterRingLod::GetActiveTerRadius() : OuterRingLod::GetActiveObjRadius()) : 0.0f;
	// The cascades of 'm' whose size limit this object's bound reaches (land has none).
	auto bigEnough = [this, isLand](NiAVObject* object, unsigned m) {
		if (isLand) return m;
		const float radius = object->GetWorldBoundRadius();
		unsigned out = 0;
		for (unsigned c; m; ) { m = ForEachSunCascade(m, c); if (radius >= SunForms[c]->MinRadius) out |= 1u << c; }
		return out;
	};

	std::vector<std::pair<NiAVObject*, unsigned>>& pending = SunContainers;
	pending.clear();
	// Geometry is taken at once; a container waits in 'pending' with the cascades still interested in it.
	auto queueOrTake = [&](NiAVObject* object, unsigned m, bool lodLand) {
		if (object->IsGeometry()) WalkSunObject(object, m, lodLand);
		else pending.emplace_back(object, m);
	};
	queueOrTake(Root, mask, isLand && isLOD);

	while (!pending.empty()) {
		NiAVObject* const object = pending.back().first;
		unsigned m = pending.back().second;
		pending.pop_back();

		if (object == nullptr) continue;
		NiNode* node = object->IsNiNode();
		if (!node || (node->m_flags & NiAVObject::NiFlags::APP_CULLED)) continue; // culling containers
		m = bigEnough(node, m);
		if (!m) continue;

		if (node->IsKindOf<NiSwitchNode>()) {
			// NiSwitchNode - only the active child (if there is one) goes to the shadow map.
			NiSwitchNode* switchNode = static_cast<NiSwitchNode*>(node);
			if (switchNode->m_iIndex < 0 || switchNode->m_iIndex >= node->m_children.end)
				continue;

			NiAVObject* active = node->m_children.data[switchNode->m_iIndex];
			if (!active || (skipLoadedLod && IsLodInLoadedCells(active)) || (outerLodR > 0.0f && IsLodInOuterRadius(active, outerLodR)))
				continue;
			queueOrTake(active, m, false);
			continue;
		}

		for (int i = 0; i < node->m_children.end; i++) {
			NiAVObject* child = node->m_children.data[i];
			if (!child || (child->m_flags & NiAVObject::NiFlags::APP_CULLED)) continue; // culling children
			unsigned cm = bigEnough(child, m);
			if (!cm) continue;

			// Frustum culling, per cascade.
			if (isLand || isLOD) {
				BSMultiBoundNode* mbNode = child->IsMultiBoundNode();
				if (mbNode) {
					unsigned in = 0;
					for (unsigned t = cm, c; t; ) { t = ForEachSunCascade(t, c); if (mbNode->spMultiBound->spShape->WithinFrustum(*SunPlanes[c])) in |= 1u << c; }
					cm = in;
				}
			}
			else {
				unsigned in = 0;
				for (unsigned t = cm, c; t; ) { t = ForEachSunCascade(t, c); if (child->WithinFrustum(SunPlanes[c])) in |= 1u << c; }
				cm = in;
			}
			if (!cm) continue;
			if (!isLOD) cm = SunCastMask(child->GetWorldBound(), cm);	// UNOFFICIAL 2026-11-04 CasterCulling: skip LOD chunks (distant ridges taller than CasterDrop cast into Near/Middle at low sun)
			if (cm && isLand && !isLOD) cm = SunOcclusionMask(child, child->GetWorldBound(), cm);	// UNOFFICIAL 2026-11-29 Occlusion: land squares
			if (!cm) continue;

			if (!WalkSunIsTree && !GpuDrivenWorld::IsOuterActive() && child->IsFadeNode() && static_cast<BSFadeNode*>(child)->FadeAlpha < TheShaderManager->Effects.ShadowsExteriors->Settings.ShadowMaps.CasterFadeMin) { FrameJournal::FadeDrops++; continue; } // stop rendering fadenodes below a certain opacity (UNOFFICIAL 2026-10-28: CasterFadeMin)
			if (skipLoadedLod && IsLodInLoadedCells(child)) continue; // object LOD inside the loaded cells
			if (outerLodR > 0.0f && IsLodInOuterRadius(child, outerLodR)) continue;
			queueOrTake(child, cm, isLand && isLOD);
		}
	}
}

// AccumObject for the cascades of 'mask': the tests that do not depend on the cascade once, the pass chosen per cascade (its forms
// decide the terrain LOD and alpha passes), in AccumObject's order.
void ShadowManager::WalkSunObject(NiAVObject* Object, unsigned mask, bool isLODLand) {
	auto* geo = static_cast<NiGeometry*>(Object);
	if (geo->shader == nullptr || !CheckShaderFlags(geo)) return;	// as in AccumObject
	if (IsExplodedShadowCaster(geo, isLODLand || AccumulatingLand)) return;
#if NVR_TEST_TOOLS
	OrthoProbe::NoteGeometry(geo);
#endif
	auto add = [this](unsigned m, NiGeometry* g, UInt8 pass, UInt8 dyn) {
		for (unsigned c; m; ) { m = ForEachSunCascade(m, c); SunCasters[c].push_back({ g, pass, dyn }); }
	};
	const int skinned = skinnedGeoPass->TestObject(geo);
	const UInt8 dyn = (WalkSunDynamic || skinned == 1) ? 1 : 0;
	if (skinned) { if (skinned == 1) add(mask, geo, kSunSkinned, 1); return; }
	if (speedTreePass->TestObject(geo)) { add(mask, geo, kSunTree, dyn); return; }

	int lodLand = -1, alpha = -1, opaque = -1;	// -1: not tested yet
	unsigned lodMask = 0, alphaMask = 0, opaqueMask = 0;
	for (unsigned m = mask, c; m; ) {
		m = ForEachSunCascade(m, c);
		const ShadowsExteriorEffect::FormsStruct* Forms = SunForms[c];
		if (Forms->Lod && isLODLand) {
			if (lodLand < 0) lodLand = terrainLODPass->TestObject(geo);
			if (lodLand) { lodMask |= 1u << c; continue; }
		}
		if (Forms->AlphaEnabled) {
			if (alpha < 0) alpha = alphaPass->TestObject(geo);
			if (alpha) { alphaMask |= 1u << c; continue; }
		}
		if (opaque < 0) opaque = geometryPass->TestObject(geo);
		if (opaque) opaqueMask |= 1u << c;
	}
	// One push per cascade, as AccumObject's (the pass order within a geometry does not matter: one geometry, one pass per cascade).
	// UNOFFICIAL 2026-10-27: cell land near the camera goes to the displaced land's pass (DisplaceShadows.h) instead of the opaque one.
	const UInt8 opaquePass = opaqueMask && AccumulatingLand && DisplaceShadows::Takes(geo) ? kSunDisplaceLand : kSunOpaque;
	for (unsigned m = mask, c; m; ) {
		m = ForEachSunCascade(m, c);
		const unsigned bit = 1u << c;
		if (lodMask & bit) SunCasters[c].push_back({ geo, kSunLodLand, 0 });
		else if (alphaMask & bit) SunCasters[c].push_back({ geo, kSunAlpha, dyn });
		else if (opaqueMask & bit) SunCasters[c].push_back({ geo, opaquePass, dyn });
	}
	if (opaqueMask && AccumulatingLand && RenderPass::LandDrop > 0.0f) RenderPass::LandSet.insert(geo);
}

RenderPass* ShadowManager::SunPassOf(UInt8 pass) {
	switch (pass) {
	case kSunOpaque: return geometryPass;
	case kSunLodLand: return terrainLODPass;
	case kSunAlpha: return alphaPass;
	case kSunSkinned: return skinnedGeoPass;
	case kSunDisplaceLand: return &DisplaceShadows::Pass;	// UNOFFICIAL 2026-10-27
	default: return speedTreePass;
	}
}

void ShadowManager::PushSunCasters(int cascade, int dynamicFilter) {
	for (const SunCaster& caster : SunCasters[cascade]) {
		if (dynamicFilter == 0 && caster.dynamic) continue;
		if (dynamicFilter == 1 && !caster.dynamic) continue;
		SunPassOf(caster.pass)->GeometryList.push(caster.geometry);
	}
}


// Billboard axes that face the sun (SpeedTree leaf cards in the sun maps): right = world up x sun (the x axis when the sun is
// straight above or below), billboard up = sun x right; both unit length, w = 0.
void ShadowManager::RecalculateBillboardVectors(D3DXVECTOR3* SunDir) {
	static const D3DXVECTOR3 zAxis(0.0f, 0.0f, 1.0f);
	D3DXVECTOR3 right, up;
	D3DXVec3Cross(&right, &zAxis, SunDir);
	if (D3DXVec3LengthSq(&right) < 0.0001f)
		right = D3DXVECTOR3(1.0f, 0.0f, 0.0f);
	D3DXVec3Normalize(&right, &right);
	D3DXVec3Cross(&up, SunDir, &right);
	D3DXVec3Normalize(&up, &up);
	BillboardRight = NiVector4(right.x, right.y, right.z, 0.0f);
	BillboardUp = NiVector4(up.x, up.y, up.z, 0.0f);
}

// Active high and middle-high actors from ProcessLists (includes persistent companions/NPCs absent from gridCellArray).
static int CollectProcessMoverActors(TESObjectREFR** out, int max) {
	int n = 0;
	__try {
		UInt8* lists = (UInt8*)0x11E0E80;
		Actor** data = *(Actor***)(lists + 0x08);
		for (int level = 0; data && level < 2; level++) {
			const UInt32 begin = *(UInt32*)(lists + 0x14 + level * 4), end = *(UInt32*)(lists + 0x24 + level * 4);
			if (end < begin || end - begin > 4096) continue;
			for (UInt32 i = begin; i < end && n < max; i++) {
				Actor* actor = data[i];
				if (!actor || !actor->IsActor() || (TESObjectREFR*)actor == (TESObjectREFR*)Player || (actor->flags & 0x800) != 0) continue;
				if (actor->parentCell && actor->parentCell->IsInterior()) continue;
				if (actor->GetNode()) out[n++] = (TESObjectREFR*)actor;
			}
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
	return n;
}

static bool IsMoverSphereInCascade(const D3DXVECTOR4& mover, const ShadowsExteriorEffect::ShadowMapSettings* ShadowMap, float pad) {
	const NiFrustumPlanes* planes = &ShadowMap->ShadowMapFrustumPlanes;
	for (UInt32 p = 0; p < NiFrustumPlanes::MaxPlanes; p++) {
		if (!planes->IsPlaneActive(p)) continue;
		const NiPlane& plane = planes->CullingPlanes[p];
		const float distance = plane.Normal.x * mover.x + plane.Normal.y * mover.y + plane.Normal.z * mover.z - plane.Constant;
		if (distance < -(mover.w + pad)) return false;
	}
	return true;
}

static float WrapAngleDiff(float a, float b) {
	float d = fabsf(a - b);
	if (d > 3.14159265f) d = fabsf(d - 6.2831853f);
	return d;
}

/*
* Renders the different shadow maps: Near, Far, Ortho.
*/
// CachedDistantShadows & NearCascadeInterval: the characters (and the player) in the loaded cells + process lists, as world bound spheres + motion state.
void ShadowManager::CollectMovers(const D3DXVECTOR3& SunDir) {
	FrameMovers.clear();
	FrameMoverEntries.clear();
	// How far a shadow reaches sideways per unit of height, for the current sun (capped for a sun near the horizon).
	MoverShadowStretch = min(sqrtf(SunDir.x * SunDir.x + SunDir.y * SunDir.y) / max(SunDir.z, 0.1f), 10.0f);
	auto add = [this](NiNode* node, const TESObjectREFR* ref) {
		if (!node || !ref || (node->m_flags & NiAVObject::APP_CULLED) || (ref->flags & 0x800) != 0) return;
		for (const FrameMoverEntry& existing : FrameMoverEntries)
			if (existing.snap.ref == ref) return;
		D3DXVECTOR4 sphere;
		NiBound* bound = node->GetWorldBound();
		if (bound && isfinite(bound->Radius) && isfinite(bound->Center.x) && isfinite(bound->Center.y) && isfinite(bound->Center.z) && bound->Radius <= 2000.0f)
			sphere = D3DXVECTOR4(bound->Center.x, bound->Center.y, bound->Center.z, bound->Radius);
		else	// exploded child bound (e.g. counter-scaled weapon anim node): keep a sane mover sphere at the actor's position
			sphere = D3DXVECTOR4(ref->pos.x, ref->pos.y, ref->pos.z + 64.0f, 128.0f);
		FrameMovers.push_back(sphere);
		FrameMoverEntry entry;
		entry.sphere = sphere;
		entry.snap.ref = ref;
		entry.snap.refPos = D3DXVECTOR3(ref->pos.x, ref->pos.y, ref->pos.z);
		entry.snap.nodePos = D3DXVECTOR3(node->m_worldTransform.pos.x, node->m_worldTransform.pos.y, node->m_worldTransform.pos.z);
		entry.snap.rot = D3DXVECTOR3(ref->rot.x, ref->rot.y, ref->rot.z);
		entry.snap.boundCenter = D3DXVECTOR3(sphere.x, sphere.y, sphere.z);
		entry.snap.boundRadius = sphere.w;
		FrameMoverEntries.push_back(entry);
	};
	add(Player->GetNode(), Player);
	TESObjectREFR* procActors[128];
	const int procCount = CollectProcessMoverActors(procActors, 128);
	for (int i = 0; i < procCount; i++)
		add(procActors[i]->GetNode(), procActors[i]);
	if (!Player->GetWorldSpace() || !Tes || !Tes->gridCellArray) return;
	GridCellArray* CellArray = Tes->gridCellArray;
	const UInt32 CellArraySize = CellArray->size * CellArray->size;
	for (UInt32 c = 0; c < CellArraySize; c++) {
		TESObjectCELL* Cell = CellArray->GetCell(c);
		if (!Cell || Cell->IsInterior()) continue;
		for (TList<TESObjectREFR>::Entry* Entry = &Cell->objectList.First; Entry; Entry = Entry->next) {
			TESObjectREFR* Ref = Entry->item;
			if (!Ref || !Ref->baseForm) continue;
			const UInt8 type = Ref->baseForm->formType;
			if (type == TESForm::FormType::kFormType_NPC || type == TESForm::FormType::kFormType_Creature ||
				type == TESForm::FormType::kFormType_LeveledCreature)
				add(Ref->GetNode(), Ref);
		}
	}
}

void ShadowManager::SnapshotNearCascadeMovers(ShadowsExteriorEffect::ShadowMapSettings* ShadowMap) {
	NearCascadeMovers.clear();
	if (ShadowMap && ShadowMap->Forms.Actors) {
		for (const FrameMoverEntry& entry : FrameMoverEntries) {
			if (IsMoverSphereInCascade(entry.sphere, ShadowMap, 64.0f))
				NearCascadeMovers.push_back(entry.snap);
		}
	}
	NearCascadeMoverSnapValid = true;
}

// NearCascadeInterval > 1 skips odd frames of MapNear while shifting ShadowCameraToLight by camera translation.
// Static world geometry stays locked, but any moving/turning/animating actor (player or NPC) inside MapNear
// leaves a 1-frame-old ghost caster in TESR_ShadowAtlas that self-shadows its own back at 30 Hz.
// Refresh MapNear on skipped frames whenever any actor inside MapNear moved/rotated/changed bounds or entered/left,
// or when the sun stepped or the camera whipped rapidly; keep skipping when everyone inside MapNear is still.
bool ShadowManager::NearCascadeNeedsMoverRefresh(ShadowsExteriorEffect::ShadowMapSettings* ShadowMap, const D3DXVECTOR3& SunDir) const {
	if (!ShadowMap) return false;
	if (!NearCascadeMoverSnapValid) return true;
	const D3DXVECTOR3 sunMoved = SunDir - CascadeRefreshSun[MapNear];
	if (D3DXVec3LengthSq(&sunMoved) > 1e-8f) return true;
	const D3DXVECTOR3 camera = WorldSceneGraph->camera->m_worldTransform.pos.toD3DXVEC3();
	const D3DXVECTOR3 forward(TheRenderManager->CameraForward.x, TheRenderManager->CameraForward.y, TheRenderManager->CameraForward.z);
	const D3DXVECTOR3 moved = camera - CascadeRefreshCamera[MapNear];
	const float moveDist = D3DXVec3Length(&moved);
	const float radius = ShadowMap->ShadowMapCascadeCenterRadius.w;
	if (radius > 0.0f && moveDist > 0.12f * radius) return true;
	if (D3DXVec3LengthSq(&CascadeRefreshForward[MapNear]) > 0.25f &&
		D3DXVec3Dot(&forward, &CascadeRefreshForward[MapNear]) < 0.985f)
		return true;
	if (!ShadowMap->Forms.Actors) return false;
	const float pad = moveDist + 64.0f;
	size_t matched = 0;
	for (const FrameMoverEntry& entry : FrameMoverEntries) {
		if (!IsMoverSphereInCascade(entry.sphere, ShadowMap, pad)) continue;
		const NearMoverSnapshot* prev = nullptr;
		for (const NearMoverSnapshot& s : NearCascadeMovers) {
			if (s.ref == entry.snap.ref) { prev = &s; break; }
		}
		if (!prev) return true;	// actor entered MapNear or became visible (e.g. 1st -> 3rd person)
		matched++;
		const D3DXVECTOR3 dRefPos = entry.snap.refPos - prev->refPos;
		const D3DXVECTOR3 dNodePos = entry.snap.nodePos - prev->nodePos;
		if (D3DXVec3LengthSq(&dRefPos) > 0.01f || D3DXVec3LengthSq(&dNodePos) > 0.01f) return true;
		if (WrapAngleDiff(entry.snap.rot.x, prev->rot.x) > 0.004f ||
			WrapAngleDiff(entry.snap.rot.y, prev->rot.y) > 0.004f ||
			WrapAngleDiff(entry.snap.rot.z, prev->rot.z) > 0.004f)
			return true;
		const D3DXVECTOR3 dBound = entry.snap.boundCenter - prev->boundCenter;
		if (D3DXVec3LengthSq(&dBound) > 0.1225f || fabsf(entry.snap.boundRadius - prev->boundRadius) > 0.5f)
			return true;
	}
	if (matched != NearCascadeMovers.size()) return true;	// actor left MapNear or was culled/disabled
	return false;
}

// Whether a character's shadow could come from this cascade. The planes are the ones from the cascade's last
// redraw (world space); the cached picture has moved with the camera since, so the test is widened by that distance.
// On screen, everything nearer than the previous cascade's end (InnerDepth, view depth) is shaded by the sharper
// cascades: their selection spheres enclose their slices of the view, and only their outer 10% cross-fades into the
// next one. So a character whose whole shadow stays nearer than 90% of InnerDepth is never sampled from this cascade
// and does not count; that keeps the player and anyone close by from forcing a redraw every frame.
bool ShadowManager::MoversInCascade(int cascade, ShadowsExteriorEffect::ShadowMapSettings* ShadowMap, float InnerDepth) {
	if (!ShadowMap->Forms.Actors || FrameMovers.empty()) return false;
	const D3DXVECTOR3 camera = WorldSceneGraph->camera->m_worldTransform.pos.toD3DXVEC3();
	const D3DXVECTOR3 forward(TheRenderManager->CameraForward.x, TheRenderManager->CameraForward.y, TheRenderManager->CameraForward.z);
	const D3DXVECTOR3 moved = camera - CascadeRefreshCamera[cascade];
	const float pad = D3DXVec3Length(&moved) + 64.0f;
	NiFrustumPlanes* planes = &ShadowMap->ShadowMapFrustumPlanes;
	for (const D3DXVECTOR4& mover : FrameMovers) {
		const D3DXVECTOR3 toMover = D3DXVECTOR3(mover.x, mover.y, mover.z) - camera;
		const float shadowReach = mover.w * (1.0f + 2.0f * MoverShadowStretch) + 64.0f;
		if (D3DXVec3Dot(&toMover, &forward) + shadowReach < 0.9f * InnerDepth) continue;
		bool inside = true;
		for (UInt32 p = 0; p < NiFrustumPlanes::MaxPlanes && inside; p++) {
			if (!planes->IsPlaneActive(p)) continue;
			const NiPlane& plane = planes->CullingPlanes[p];
			const float distance = plane.Normal.x * mover.x + plane.Normal.y * mover.y + plane.Normal.z * mover.z - plane.Constant;
			if (distance < -(mover.w + pad)) inside = false;
		}
		if (inside) return true;
	}
	return false;
}

// With the F10 profile and CachedDistantShadows on: every 240 frames, how often each sun cascade was redrawn on its
// schedule and how often because of characters.
void ShadowManager::LogSunShadowStats(bool cachedDistant) {
	if (!GpuTimer::Enabled || !cachedDistant) { SunStats = {}; return; }
	SunStats.Characters += (unsigned)FrameMovers.size();
	if (++SunStats.Frames < 240) return;
	const float perFrame = 100.0f / SunStats.Frames;
	Logger::Log("CACHED DISTANT SHADOWS %u frames: redrawn %% of frames (scheduled + for characters): near %.0f + %.0f, "
		"middle %.0f + %.0f, far %.0f + %.0f, LOD %.0f + %.0f; characters tracked %.1f",
		SunStats.Frames, SunStats.Scheduled[MapNear] * perFrame, SunStats.ForCharacters[MapNear] * perFrame,
		SunStats.Scheduled[MapMiddle] * perFrame, SunStats.ForCharacters[MapMiddle] * perFrame,
		SunStats.Scheduled[MapFar] * perFrame, SunStats.ForCharacters[MapFar] * perFrame,
		SunStats.Scheduled[MapLod] * perFrame, SunStats.ForCharacters[MapLod] * perFrame,
		SunStats.Characters / (float)SunStats.Frames);
	SunStats = {};
	// UNOFFICIAL 2026-10-31 SunCacheByChange: why each cached cascade was redrawn (or kept), % of frames
	if (TheSettingManager->GetSettingI("Main.Main.ReducedQuality", "SunCacheByChange")) {
		char text[400]; int used = 0;
		static const char* const names[4] = { "near", "middle", "far", "LOD" };
		for (int i = MapMiddle; i <= MapLod; i++) {
			const unsigned* r = SunCacheReasons[i];
			const float total = (float)max(r[0] + r[1] + r[2] + r[3] + r[4], 1u);
			used += sprintf_s(text + used, sizeof(text) - used, " | %s: kept %.0f, age %.0f, sun %.0f, moved %.0f, characters %.0f", names[i],
				100.0f * r[4] / total, 100.0f * r[0] / total, 100.0f * r[1] / total, 100.0f * r[2] / total, 100.0f * r[3] / total);
		}
		Logger::Log("SUN CACHE BY CHANGE (%% of frames)%s", text);
		memset(SunCacheReasons, 0, sizeof(SunCacheReasons));
	}
}

