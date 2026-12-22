// UNOFFICIAL 2026-12-03 GpuDrivenWorld ([Main.Main.Performance] GpuDrivenWorld, live; default true since 2026-12-04).
// Hybrid Vulkan GPU-driven static world renderer paired with DXVK fork patch 0038 (ID3D9NvrExtBindless).

#include "GpuDrivenWorld.h"
#include "DxvkCompute.h"
#include "GpuProfiler.h"
#include "DeferredRenderer.h"
#include "CapturedNormals.h"
#include "LinearScene.h"
#include "Occlusion.h"
#include "DeferredFog.h"
#include "PassSort.h"
#include "OnePassDepth.h"
#include "HiddenObjectCulling.h"
#include "ClothWind.h"
#include "PlantWind.h"
#include "RenderRect.h"
#include "SkinBones.h"
#include "NewGrass.h"
#include "GrassShadows.h"
#include "GrassWind.h"
#include "../effects/Grass/Grass.h"
#include "../effects/PBR/PBR.h"
#include "../effects/ShadowsExteriors/ShadowsExterior.h"
#include "../effects/Terrain/Terrain.h"
#include "../effects/Water/Water.h"
#include "AlphaHash.h"
#include "../effects/TAA/TAA.h"
#include "OuterRingLod.h"	// UNOFFICIAL 2026-12-06 (1.10-assetbank): static outer-ring LOD streaming manager
#include "TextureOffload.h"	// UNOFFICIAL 2026-12-06 (1.10-assetbank): opt-in 4K static world texture proxy offload

namespace RtPathTrace { bool Replacing(); }

#include <unordered_map>
#include <vector>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <float.h>
#include <intrin.h>

namespace GpuDrivenWorld {
namespace {

	// Engine vtable & default-texture constants (FNV 1.4.0.525, matching MergeCopies.cpp)
	constexpr UInt32 kVtblTriShape        = 0x0109D454u;
	constexpr UInt32 kVtblTriStrips       = 0x0109CD44u;
	constexpr UInt32 kVtblTriShapeData    = 0x0109DAC4u;
	constexpr UInt32 kVtblTriStripsData   = 0x0109D8ACu;
	constexpr UInt32 kVtblPPLighting      = 0x010AE0D0u;
	constexpr UInt32 kVtblShadowLight     = 0x010AF2F8u;
	constexpr UInt32 kDefaultNormalMap    = 0x011F9510u;
	constexpr UInt32 kDefaultNormalGloss  = 0x011F9518u;

	constexpr UInt32 kMaxVertices         = 4194304u; // 256 MiB vertex mega-buffer
	constexpr UInt32 kMaxIndices          = 16777216u; // 64 MiB index mega-buffer
	constexpr UInt32 kMaxInstances        = 65536u;
	constexpr UInt32 kMaxOuterInstances   = 131072u;   // 18 MiB persistent outer instance buffer
	constexpr UInt32 kMaxOuterInstancesBig = 262144u;  // UNOFFICIAL 2026-12-08: 36 MiB on cards over 16.5 GB (large outer rings)
	UInt32           sMaxOuterInstances   = kMaxOuterInstances; // set when the buffers are made
	constexpr UInt32 kMaxBones            = 16384u;   // 768 KiB bone matrix buffer (3x4 camera-relative per bone)
	constexpr UInt32 kMaxShadowInstances  = 98304u;   // 6 MiB shadow instance buffer across cube faces + sun cascades + outer ring per frame
	constexpr UInt32 kMaxShadowBones      = 65536u;   // 3 MiB shadow bone matrix buffer across cube faces + sun cascades per frame
	constexpr UInt32 kMaxGrassBatches     = 2048u;
	constexpr UInt32 kMaxGrassTufts       = 1048576u; // 16 MiB persistent tuft SSBO
	constexpr UInt32 kMaxGrassVisPerBucket = 65536u;  // 65k visible tufts per bucket (back-culled / two-sided)
	constexpr UInt32 kGrassStatsBytes     = 32u;
	constexpr UInt32 kMeshBudgetCount     = 32u;
	constexpr UInt32 kMeshBudgetBytes     = 2u * 1024u * 1024u;
	constexpr UINT   kUploadChunkBytes    = 65536u;
	constexpr UINT   kStatsBytes          = 64u;
	constexpr UINT   kHizLevels           = 6u;

	// GpuWorldCommon.glsl flags (must stay in sync with shaders)
	constexpr UInt32 kFlagTwoSided        = 0x0001u;
	constexpr UInt32 kFlagAlphaTest       = 0x0002u;
	constexpr UInt32 kFlagSpecular        = 0x0004u;
	constexpr UInt32 kFlagHasSun          = 0x0008u;
	constexpr UInt32 kFlagClampU          = 0x0010u;
	constexpr UInt32 kFlagClampV          = 0x0020u;
	constexpr UInt32 kFlagHasTangent      = 0x0040u;
	constexpr UInt32 kFlagNoHighlight     = 0x0080u;
	constexpr UInt32 kFlagHasVColor       = 0x1000u;
	constexpr UInt32 kFlagIsExterior      = 0x2000u;
	constexpr UInt32 kFlagEnvMapped       = 0x4000u;
	constexpr UInt32 kFlagHasGlow         = 0x8000u;
	constexpr UInt32 kFlagSkinned         = 0x00010000u;

	struct alignas(16) GpuWorldVertex {
		float  posU[4];
		float  normV[4];
		float  tanSign[4];
		UInt32 extra[4];
	};
	static_assert(sizeof(GpuWorldVertex) == 64, "GpuWorldVertex must match GpuWorldCommon.glsl (64 bytes)");

	struct alignas(16) GpuWorldInstance {
		float  row0[4];
		float  row1[4];
		float  row2[4];
		float  bmin[4];
		float  bmax[4];
		UInt32 geom[4];
		UInt32 tex[4];
		float  matParams[4];
		float  matParams2[4];
	};
	static_assert(sizeof(GpuWorldInstance) == 144, "GpuWorldInstance must match GpuWorldCommon.glsl (144 bytes)");

	struct DrawIndexedIndirectCmd {
		UInt32 indexCount;
		UInt32 instanceCount;
		UInt32 firstIndex;
		SInt32 vertexOffset;
		UInt32 firstInstance;
	};
	static_assert(sizeof(DrawIndexedIndirectCmd) == 20, "DrawIndexedIndirectCmd must be 20 bytes");

	struct alignas(16) GpuShadowInstance {
		float  row0[4];
		float  row1[4];
		float  row2[4];
		UInt32 info[4]; // x = flags | ((boneBase & 0x7FFFu) << 17u), y = diffuseTexSlot
	};
	static_assert(sizeof(GpuShadowInstance) == 64, "GpuShadowInstance must match GpuShadow.vert (64 bytes)");

	struct alignas(16) ShadowPushData {
		float  vpRows[4][4];
		UInt32 meta[4];
	};
	static_assert(sizeof(ShadowPushData) == 80, "ShadowPushData must match GpuShadow.vert (80 bytes)");

	struct alignas(16) CubeShadowPushData {
		float  vpRows[4][4];
		float  lightPosRange[4];
		UInt32 meta[4];
	};
	static_assert(sizeof(CubeShadowPushData) == 96, "CubeShadowPushData must match GpuCubeShadow.vert (96 bytes)");

	struct alignas(16) GpuWorldFrame {
		float  vpRows[4][4];
		float  frustumPlanes[6][4];
		float  hizOrigin[4];
		float  hizSide[4];
		float  hizUp[4];
		float  hizFwd[4];
		float  hizDim[4];
		UInt32 prevHizLvl[6][4];
		UInt32 curHizLvl[6][4];
		float  ambientColor[4];
		float  fogColor[4];
		float  fogParams[4];
		float  skySH[9][4];
		float  sunDir[4];
		float  misc[4];
		float  misc2[4];
		float  viewport[4];
		float  pbrEnv[4];
		float  alphaHash[4];
		float  texParams[4];
		float  terrainSkySH[9][4];
		float  terrainData[4];
		float  terrainAmbient[4];
		float  terrainMacro[4];
		float  camWorldPos[4];
		float  outerObjClip[4];
		float  outerTerClip[4];
		float  outerGrassFade[4];
		float  vanillaBridge[4];
		float  outerDelta[4];
	};
	static_assert(sizeof(GpuWorldFrame) == 1024, "GpuWorldFrame must match GpuWorldCommon.glsl (1024 bytes)");

	struct alignas(16) GpuGrassFrame {
		float  vpRows[4][4];
		float  frustumPlanes[6][4];
		float  camPos[4];
		float  windData[4];
		float  windLanes[4];
		float  grassPairing[4];
		float  alphaParam[4];
		float  bendData[4];
		float  translucency[4];
		float  sunDir[4];
		float  sunColor[4];
		float  ambientColor[4];
		float  fogColor[4];
		float  fogParams[4];
		float  brightness[4];
		float  pbrMisc[4];
		float  materialParams[4];
		float  extraParams[4];
		float  skySH[9][4];
		float  lightData[4];
		float  lampPos[8][4];
		float  lampColor[8][4];
		float  hizOrigin[4];
		float  hizSide[4];
		float  hizUp[4];
		float  hizFwd[4];
		float  hizDim[4];
		UInt32 prevHizLvl[6][4];
		UInt32 limits[4];
		float  alphaHash[4];
		float  linSunBase[4];
		float  fdHue[4];
		float  linAmbBase[4];
	};
	static_assert(sizeof(GpuGrassFrame) == 1088, "GpuGrassFrame must match GpuGrassCardCommon.glsl (1088 bytes)");

	struct alignas(16) GpuGrassBatch {
		float  scaleMask[4];
		float  lodBatch[4];
		UInt32 geom[4];
		UInt32 texAndTufts[4];
	};
	static_assert(sizeof(GpuGrassBatch) == 64, "GpuGrassBatch must match GpuGrassCardCommon.glsl (64 bytes)");

	struct alignas(16) GpuGrassVisibleTuft {
		UInt32 data[4];
	};
	static_assert(sizeof(GpuGrassVisibleTuft) == 16, "GpuGrassVisibleTuft must match GpuGrassCardCommon.glsl (16 bytes)");

	struct alignas(16) GrassCullPushData {
		float  shadowVpRows[4][4];
		float  shadowParams[4];
		UInt32 meta[4];
	};
	static_assert(sizeof(GrassCullPushData) == 96, "GrassCullPushData must match GpuGrassCardCull.comp (96 bytes)");

	struct alignas(16) GrassShadowPushData {
		float  vpRows[4][4];
		UInt32 meta[4];
	};
	static_assert(sizeof(GrassShadowPushData) == 80, "GrassShadowPushData must match GpuGrassCardShadow.vert (80 bytes)");

	struct MeshKey {
		const NiGeometryBufferData* data;
		const IDirect3DVertexBuffer9* vb0;
		const IDirect3DIndexBuffer9* ib;
		UInt32 vertCount;
		UInt32 triCount;
		UInt32 baseVertexIndex;
		UInt8  isSkinned;

		bool operator==(const MeshKey& o) const {
			return data == o.data && vb0 == o.vb0 && ib == o.ib &&
				vertCount == o.vertCount && triCount == o.triCount &&
				baseVertexIndex == o.baseVertexIndex && isSkinned == o.isSkinned;
		}
	};
	struct MeshKeyHash {
		size_t operator()(const MeshKey& k) const {
			UInt64 h = 14695981039346656037ull;
			auto mix = [&](UInt64 v) { h = (h ^ v) * 1099511628211ull; };
			mix((uintptr_t)k.data);
			mix((uintptr_t)k.vb0);
			mix((uintptr_t)k.ib);
			mix(k.vertCount);
			mix(k.triCount);
			mix(k.baseVertexIndex);
			mix(k.isSkinned);
			return (size_t)h;
		}
	};

	struct CachedMesh {
		UInt32 firstIndex = 0;
		UInt32 indexCount = 0;
		UInt32 vertexOffset = 0;
		UInt32 vertCount = 0;
		UInt32 grassInstanceCount = 0;
		mutable UInt32 lastUsedFrame = 0;
		float  bmin[3] = {};
		float  bmax[3] = {};
		bool   hasTangent = false;
		bool   pinned = false;
	};

	struct SpanAllocator {
		struct Span { UInt32 off; UInt32 cnt; };
		std::vector<Span> freeSpans;
		UInt32 cap = 0u;
		UInt32 used = 0u;

		void Reset(UInt32 c) {
			cap = c;
			used = 0u;
			freeSpans.clear();
			if (c > 0u) freeSpans.push_back({ 0u, c });
		}

		bool Alloc(UInt32 n, UInt32& outOff) {
			if (n == 0u) { outOff = 0u; return true; }
			for (size_t i = 0; i < freeSpans.size(); i++) {
				if (freeSpans[i].cnt >= n) {
					outOff = freeSpans[i].off;
					if (freeSpans[i].cnt == n) {
						freeSpans.erase(freeSpans.begin() + i);
					} else {
						freeSpans[i].off += n;
						freeSpans[i].cnt -= n;
					}
					used += n;
					return true;
				}
			}
			return false;
		}

		void Free(UInt32 off, UInt32 n) {
			if (n == 0u) return;
			used = (used >= n) ? (used - n) : 0u;
			size_t pos = 0;
			while (pos < freeSpans.size() && freeSpans[pos].off < off) pos++;
			freeSpans.insert(freeSpans.begin() + pos, { off, n });
			if (pos + 1 < freeSpans.size() && freeSpans[pos].off + freeSpans[pos].cnt == freeSpans[pos + 1].off) {
				freeSpans[pos].cnt += freeSpans[pos + 1].cnt;
				freeSpans.erase(freeSpans.begin() + pos + 1);
			}
			if (pos > 0 && freeSpans[pos - 1].off + freeSpans[pos - 1].cnt == freeSpans[pos].off) {
				freeSpans[pos - 1].cnt += freeSpans[pos].cnt;
				freeSpans.erase(freeSpans.begin() + pos);
			}
		}
	};

	struct RetiredMeshSpan {
		UInt32 vOff = 0u;
		UInt32 vCnt = 0u;
		UInt32 iOff = 0u;
		UInt32 iCnt = 0u;
		UInt32 readyFrame = 0u;
	};

	struct VertElem {
		int    stream = -1;
		UINT   offset = 0;
		BYTE   type   = D3DDECLTYPE_UNUSED;
	};

	struct VertLayout {
		VertElem pos;
		VertElem norm;
		VertElem tan;
		VertElem uv;
		VertElem uv1;
		VertElem col;
		VertElem blendIdx;
		VertElem blendWt;
	};

	template<typename T>
	struct ComPtr {
		T* ptr = nullptr;
		~ComPtr() { if (ptr) ptr->Release(); }
		ComPtr() = default;
		ComPtr(const ComPtr&) = delete;
		ComPtr& operator=(const ComPtr&) = delete;
	};

	// Cached settings
	UInt32 sSettingsRev          = 0xFFFFFFFFu;
	bool   sWanted               = false;
	bool   sPrevWantedInit       = false;
	bool   sTwoPass              = true;
	int    sDebugMode            = 0;
	bool   sGpuGrassWanted       = false;
	bool   sOuterTickedThisFrame = false;

	void RefreshSettings();

	// Extension & GPU resource state
	ID3D9NvrExtBindless*         sBindless         = nullptr;
	ID3D9NvrExtAsset*            sAssetExt         = nullptr;
	ID3D9NvrExtAsset2*           sAsset2           = nullptr;
	ID3D9NvrExtReadback*         sReadback         = nullptr;
	ID3D9NvrExtBindlessPipeline* sDrawPipe            = nullptr;
	ID3D9NvrExtBindlessPipeline* sDrawOpaquePipe      = nullptr;
	ID3D9NvrExtBindlessPipeline* sOuterDrawPipe       = nullptr;
	ID3D9NvrExtBindlessPipeline* sOuterDrawOpaquePipe = nullptr;
	ID3D9NvrExtBindlessPipeline* sShadowOpaquePipe    = nullptr;
	ID3D9NvrExtBindlessPipeline* sShadowAlphaPipe     = nullptr;
	ID3D9NvrExtBindlessPipeline* sOuterShadowOpaquePipe = nullptr;
	ID3D9NvrExtBindlessPipeline* sOuterShadowAlphaPipe  = nullptr;
	ID3D9NvrExtBindlessPipeline* sCubeShadowOpaquePipe    = nullptr;
	ID3D9NvrExtBindlessPipeline* sCubeShadowAlphaPipe     = nullptr;
	ID3D9NvrExtBindlessPipeline* sCubeShadowMinOpaquePipe = nullptr;
	ID3D9NvrExtBindlessPipeline* sCubeShadowMinAlphaPipe  = nullptr;
	ID3D9NvrExtBindlessPipeline* sReflCubeOpaquePipe      = nullptr;
	ID3D9NvrExtBindlessPipeline* sReflCubeAlphaPipe       = nullptr;
	ID3D9NvrExtPipeline*         sHizBasePipe      = nullptr;
	ID3D9NvrExtPipeline*         sHizMipPipe       = nullptr;
	ID3D9NvrExtPipeline*         sCull1Pipe        = nullptr;
	ID3D9NvrExtPipeline*         sCull2Pipe        = nullptr;
	ID3D9NvrExtPipeline*         sGrassCullPipe    = nullptr;
	ID3D9NvrExtBindlessPipeline* sGrassDrawPipe    = nullptr;
	ID3D9NvrExtBindlessPipeline* sGrassShadowPipe  = nullptr;

	ID3D9NvrExtBuffer*           sVertexBuf        = nullptr;
	ID3D9NvrExtBuffer*           sIndexBuf         = nullptr;
	ID3D9NvrExtBuffer*           sInstanceBuf      = nullptr;
	ID3D9NvrExtBuffer*           sOuterInstBuf     = nullptr;
	ID3D9NvrExtBuffer*           sBoneBuf          = nullptr;
	ID3D9NvrExtBuffer*           sFrameBuf         = nullptr;
	ID3D9NvrExtBuffer*           sIndirectBuf      = nullptr;
	ID3D9NvrExtBuffer*           sCountBuf         = nullptr;
	ID3D9NvrExtBuffer*           sRejectedBuf      = nullptr;
	ID3D9NvrExtBuffer*           sMidHizBuf        = nullptr;
	ID3D9NvrExtBuffer*           sDummyHizBuf      = nullptr;
	ID3D9NvrExtBuffer*           sShadowInstBuf    = nullptr;
	ID3D9NvrExtBuffer*           sShadowIndBuf     = nullptr;
	ID3D9NvrExtBuffer*           sShadowBoneBuf    = nullptr;
	ID3D9NvrExtBuffer*           sReflCubeParamsBuf = nullptr;
	ID3D9NvrExtBuffer*           sGrassFrameBuf    = nullptr;
	ID3D9NvrExtBuffer*           sGrassBatchBuf    = nullptr;
	ID3D9NvrExtBuffer*           sGrassTuftBuf     = nullptr;
	ID3D9NvrExtBuffer*           sGrassVisBuf      = nullptr;
	ID3D9NvrExtBuffer*           sGrassIndBuf      = nullptr;
	ID3D9NvrExtBuffer*           sGrassCountBuf    = nullptr;
	ID3D9NvrExtBuffer*           sGrassCountRb     = nullptr;
	ID3D9NvrExtBuffer*           sStatsRb[4]       = {};

	bool                         sGrassReady       = false;
	bool                         sReflCubeReady    = false;
	bool                         sGrassRbQueued    = false;
	bool                         sGrassRbLogged    = false;

	UINT                         sMidHizElems  = 0;
	bool                         sRbPending[4] = {};
	UInt32                       sFrameCounter = 0;

	bool                         sInitAttempted    = false;
	bool                         sReady            = false;
	bool                         sListReady        = false;
	bool                         sWarnedUnavail    = false;
	bool                         sInitedResources  = false;

	// Mega-buffer & texture pool state
	std::unordered_map<MeshKey, CachedMesh, MeshKeyHash> sMeshCache;
	SpanAllocator                sVertAlloc;
	SpanAllocator                sIdxAlloc;
	std::vector<RetiredMeshSpan> sRetiredMeshSpans;
	UInt32                       sRetiredVerts = 0u;
	UInt32                       sRetiredIndices = 0u;
	UInt32                       sInnerFrameSeq = 0;
	UInt32                       sTextureSlots = 0;
	TESObjectCELL*               sLastCell     = nullptr;
	TESWorldSpace*               sLastWorldSpace = nullptr;
	bool                         sLastInterior = false;
	LiveStats                    sLastCellStats = {};

	// Scratch buffers for mesh upload
	std::vector<GpuWorldVertex>  sTmpVerts;
	std::vector<UInt32>          sTmpIndices;

	static inline UInt32 HashPtr32(const void* p) {
		UInt32 h = (UInt32)(uintptr_t)p;
		h ^= h >> 16; h *= 0x7feb352du;
		h ^= h >> 15; h *= 0x846ca68bu;
		h ^= h >> 16;
		return h;
	}

	// Zero-per-frame-allocation flat open-addressing pointer set (O(1) generation-stamped Clear).
	struct FlatPtrSet {
		static constexpr UInt32 kCap  = 32768u;
		static constexpr UInt32 kMask = kCap - 1u;
		struct Slot { const void* key; UInt32 gen; };
		std::vector<Slot> slots;
		UInt32 gen = 0u;

		void Clear() {
			if (slots.empty()) return;
			if (++gen == 0u) {
				gen = 1u;
				std::memset(slots.data(), 0, slots.size() * sizeof(Slot));
			}
		}

		void Insert(const void* p) {
			if (!p) return;
			if (slots.empty()) {
				slots.assign(kCap, { nullptr, 0u });
				gen = 1u;
			}
			UInt32 idx = HashPtr32(p) & kMask;
			for (UInt32 step = 0u; step < kCap; step++) {
				Slot& s = slots[idx];
				if (s.gen != gen || s.key == p) {
					s.key = p;
					s.gen = gen;
					return;
				}
				idx = (idx + 1u) & kMask;
			}
		}

		bool Contains(const void* p) const {
			if (!p || slots.empty() || gen == 0u) return false;
			UInt32 idx = HashPtr32(p) & kMask;
			for (UInt32 step = 0u; step < kCap; step++) {
				const Slot& s = slots[idx];
				if (s.gen != gen) return false;
				if (s.key == p) return true;
				idx = (idx + 1u) & kMask;
			}
			return false;
		}
	};

	// Frame-local generation-stamped NiSourceTexture* -> bindless slot cache (cleared every BeginFrame; no ABA risk).
	struct FrameTexCache {
		static constexpr UInt32 kCap        = 16384u;
		static constexpr UInt32 kMask       = kCap - 1u;
		static constexpr UInt32 kMaxEntries = kCap / 2u;
		struct Slot { const NiSourceTexture* key; UINT val; UInt32 gen; };
		std::vector<Slot> slots;
		UInt32 gen   = 0u;
		UInt32 count = 0u;

		void Clear() {
			count = 0u;
			if (slots.empty()) return;
			if (++gen == 0u) {
				gen = 1u;
				std::memset(slots.data(), 0, slots.size() * sizeof(Slot));
			}
		}

		bool Find(const NiSourceTexture* tex, UINT& outVal) const {
			if (!tex || slots.empty() || gen == 0u) return false;
			UInt32 idx = HashPtr32(tex) & kMask;
			for (UInt32 step = 0u; step < kCap; step++) {
				const Slot& s = slots[idx];
				if (s.gen != gen) return false;
				if (s.key == tex) {
					outVal = s.val;
					return true;
				}
				idx = (idx + 1u) & kMask;
			}
			return false;
		}

		void Insert(const NiSourceTexture* tex, UINT val) {
			if (!tex || count >= kMaxEntries) return;
			if (slots.empty()) {
				slots.assign(kCap, { nullptr, 0u, 0u });
				gen = 1u;
			}
			UInt32 idx = HashPtr32(tex) & kMask;
			for (UInt32 step = 0u; step < kCap; step++) {
				Slot& s = slots[idx];
				if (s.gen != gen) {
					s.key = tex;
					s.val = val;
					s.gen = gen;
					count++;
					return;
				}
				if (s.key == tex) {
					s.val = val;
					return;
				}
				idx = (idx + 1u) & kMask;
			}
		}
	};

	// Per-frame planned work
	std::vector<GpuWorldInstance> sInstances;
	std::vector<float>           sBones;
	std::vector<float>           sTmpSkinBones;
	FlatPtrSet                   sClaimedPasses;
	FrameTexCache                sFrameTexCache;
	struct GeoClaimCacheEntry {
		const void* gd = nullptr;
		const void* shade = nullptr;
		const void* shader = nullptr;
		const NiSourceTexture* diff = nullptr;
		bool isSkinned = false;
		bool hasOuterRef = false;
		UInt32 outerRefFid = 0u;
		bool hangsOnSkeleton = false;
		bool hasMatInfo = false;
		bool dynamicVerts = false;
		UInt16 lastDirtyRev = 0u;
		MaterialInfo matInfo = {};
	};
	std::unordered_map<const NiGeometry*, GeoClaimCacheEntry> sGeoClaimCache;
	UInt32                       sGeoClaimCacheRev = 0u;
	uint32_t                     sGeoClaimCacheOuterGen = 0u;
	double                       sCamOrigin[3] = {};
	UInt32                       sClaimedCount  = 0;
	bool                         sHasSunClaimed = false;
	UInt32                       sSkinnedClaimed = 0;
	UInt32                       sSkinnedParts  = 0;
	UInt32                       sFallbackCount = 0;
	UInt32                       sFallbackReasons[FbReasonCount] = {};
	UInt32                       sSkipMatSub[7] = {};
	UInt32                       sSkipFl0Bits[32] = {};
	UInt32                       sSkipFl1Bits[32] = {};
	UInt32                       sTexRegCalls   = 0;
	UInt32                       sTexCacheHits  = 0;
	double                       sQpcInvMs      = 0.0;
	double                       sBeginMsSum    = 0.0;
	double                       sRenderMsSum   = 0.0;

	// Per-frame sun + point-cube shadow state (disjoint slices across passes)
	UInt32                       sShadowInstCursor   = 0;
	UInt32                       sShadowBoneCursor   = 0;
	UInt32                       sShadowIndCursor    = 0;
	UInt32                       sShadowBudgetMeshes = 0;
	UInt32                       sShadowBudgetBytes  = 0;
	std::vector<GpuShadowInstance> sShadowInstScratch;
	std::vector<float>           sShadowBoneScratch;
	std::vector<DrawIndexedIndirectCmd> sShadowIndBuckets[4];
	std::vector<DrawIndexedIndirectCmd> sShadowIndPackScratch;
	std::vector<NiGeometry*>     sShadowPopScratch;
	std::vector<NiGeometry*>     sShadowKeepScratch;
	struct CachedShadowSkin {
		UInt32            partCount = 0u;
		const CachedMesh* meshes[16] = {};
		UInt32            partBoneBase[16] = {};
	};
	std::unordered_map<const NiSkinInstance*, CachedShadowSkin> sFrameShadowSkinCache;
	std::unordered_map<const NiGeometryBufferData*, const CachedMesh*> sFrameShadowRigidCache;
	std::vector<std::pair<const NiSkinInstance*, CachedShadowSkin>> sPendingShadowSkins;
	UInt32                       sShadowClaimed      = 0;
	UInt32                       sShadowSkinned      = 0;
	UInt32                       sShadowFallback     = 0;
	UInt32                       sShadowCascades     = 0;
	float                        sShadowMs           = 0.0f;
	double                       sShadowMsSum        = 0.0;
	UInt32                       sCubeClaimed        = 0;
	UInt32                       sCubeSkinned        = 0;
	UInt32                       sCubeFallback       = 0;
	UInt32                       sCubeFaces          = 0;
	float                        sCubeMs             = 0.0f;
	double                       sCubeMsSum          = 0.0;

	// GPU-driven vanilla grass card state
	struct CachedGrassPatch {
		const NiGeometryData*       geomData = nullptr;
		const NiGeometryBufferData* buffData = nullptr;
		UInt32                      vertCount = 0;
		UInt32                      firstIndex = 0;
		UInt32                      indexCount = 0;
		UInt32                      vertexOffset = 0;
		UInt32                      tuftOffset = 0;
		UInt32                      tuftCount  = 0;
		float                       scaleMask[3] = {};
		float                       tuftBoundRadius = 0.0f;
		float                       alphaRef = 0.4f;
		float                       center[3] = {};
		UInt8                       variant = 0;
		bool                        isStatic = false;
		bool                        twoSided = false;
		bool                        hasVColor = false;
		NiSourceTexture*            diffuseTex = nullptr;
		IDirect3DTexture9*          normalTex  = nullptr;
	};
	FlatPtrSet                   sClaimedGrassPasses;
	std::unordered_map<const NiGeometry*, CachedGrassPatch> sGrassPatchCache;
	std::unordered_map<const IDirect3DBaseTexture9*, UINT>  sGrassNormalTexSlots;
	// UNOFFICIAL 2026-12-08: each source texture's slot and when GpuDrivenWorld last asked for it. The fork's slot keeps the
	// texture's Vulkan image alive, and nothing returned a slot short of a full ResetPools (a worldspace change or 6000+
	// slots), so every texture of every cell crossed stayed in VRAM (owner's log 12-08: texSlots 2150 -> 5428, VRAM 5.9 ->
	// 12.9 GB on a 6 GB card). SweepIdleSourceSlots gives back slots unused for kSlotIdleMs.
	struct SourceSlotEntry { UINT slot; UInt32 lastUseMs; };
	std::unordered_map<IDirect3DBaseTexture9*, SourceSlotEntry> sSourceTexSlots;
	std::vector<UINT>            sOrphanSlots;          // slots whose map entry was overwritten (a freed texture's address reused)
	UInt32                       sNowMs = 0u;            // GetTickCount64 at this BeginFrame
	UInt32                       sLastSlotSweepMs = 0u;
	UInt32                       sSlotsReturned = 0u;    // for the log
	constexpr UInt32             kSlotIdleMs = 10000u;
	constexpr UInt32             kSlotSweepEveryMs = 1000u;
	constexpr size_t             kSlotSweepMax = 256u;   // the fork's unregister walks its whole map: bound the work per sweep
	std::vector<GpuGrassBatch>   sGrassBatches;
	std::vector<float>           sGrassBatchDistSq;
	std::vector<DrawIndexedIndirectCmd> sGrassInitCmds;
	UInt32                       sGrassBackBatches       = 0;
	UInt32                       sGrassTwoBatches        = 0;
	bool                         sGrassActive            = false;
	bool                         sGrassAllClaimed        = false;
	bool                         sGrassUploadedThisFrame = false;
	float                        sGrassFadeStart         = 0.0f;
	float                        sGrassFadeRange         = 0.0f;
	GameSetting*                 sIniGrassStart          = nullptr;
	GameSetting*                 sIniGrassRange          = nullptr;
	float                        sGrassAddlX             = 1.0f;
	UInt32                       sGrassTuftCursor        = 0;
	UInt32                       sGrassMaxBatchTufts     = 0;
	UInt32                       sGrassClaimed           = 0;
	UInt32                       sGrassTufts             = 0;
	UInt32                       sGrassFallback          = 0;
	float                        sGrassMs                = 0.0f;
	double                       sGrassMsSum             = 0.0;
	UInt32                       sFramesSinceReset       = 0;
	bool                         sPoolHitFull            = false;

	bool UploadBufferChunked(ID3D9NvrExt* ext, ID3D9NvrExtBuffer* buf, UINT offset, const void* data, UINT bytes) {
		if (!ext || !buf || (!data && bytes)) return false;
		if (bytes == 0u) return true;
		const UInt8* src = (const UInt8*)data;
		// Only advance pos after chunk succeeds, so fallback resumes safely from failed offset.
		UINT pos = 0;
		if (sAsset2 && bytes > 4096u) {
			constexpr UINT kBulkChunkBytes = 2u * 1024u * 1024u;
			bool bulkOk = true;
			while (pos < bytes) {
				const UINT chunk = (std::min)(bytes - pos, kBulkChunkBytes);
				if (FAILED(sAsset2->UploadBufferBulk(buf, offset + pos, chunk, src + pos))) {
					bulkOk = false;
					break;
				}
				pos += chunk;
			}
			if (bulkOk) return true;
		}
		while (pos < bytes) {
			const UINT chunk = (std::min)(bytes - pos, kUploadChunkBytes);
			if (FAILED(ext->UpdateBuffer(buf, offset + pos, chunk, src + pos)))
				return false;
			pos += chunk;
		}
		return true;
	}

	bool CreateSpirvComputePipeline(const char* name, const NVR_EXT_BINDING_DESC* bindings, UINT bindingCount, UINT pushSize, ID3D9NvrExtPipeline** out) {
		std::vector<char> words;
		if (!DxvkCompute::LoadSpirv(name, words)) return false;
		NVR_EXT_COMPUTE_PIPELINE_DESC desc = {};
		desc.pSpirv           = words.data();
		desc.SpirvSize        = (UINT)words.size();
		desc.BindingCount     = bindingCount;
		desc.pBindings        = bindings;
		desc.PushConstantSize = pushSize;
		desc.UsesSamplerHeap  = FALSE;
		desc.pDebugName       = name;
		return SUCCEEDED(DxvkCompute::Extension()->CreateComputePipeline(&desc, out));
	}

	void ResetGrassTuftPool() {
		Logger::Log("UNOFFICIAL GpuDrivenWorld: ResetGrassTuftPool (tufts=%u/%u patches=%u)",
			sGrassTuftCursor, kMaxGrassTufts, (unsigned)sGrassPatchCache.size());
		sGrassPatchCache.clear();
		sGrassTuftCursor = 0u;
	}

	void DrainRetiredInnerSpans() {
		for (size_t i = 0; i < sRetiredMeshSpans.size(); ) {
			if ((SInt32)(sInnerFrameSeq - sRetiredMeshSpans[i].readyFrame) >= 0) {
				sVertAlloc.Free(sRetiredMeshSpans[i].vOff, sRetiredMeshSpans[i].vCnt);
				sIdxAlloc.Free(sRetiredMeshSpans[i].iOff, sRetiredMeshSpans[i].iCnt);
				sRetiredVerts = (sRetiredVerts >= sRetiredMeshSpans[i].vCnt) ? (sRetiredVerts - sRetiredMeshSpans[i].vCnt) : 0u;
				sRetiredIndices = (sRetiredIndices >= sRetiredMeshSpans[i].iCnt) ? (sRetiredIndices - sRetiredMeshSpans[i].iCnt) : 0u;
				sRetiredMeshSpans[i] = sRetiredMeshSpans.back();
				sRetiredMeshSpans.pop_back();
			} else {
				i++;
			}
		}
	}

	void EvictStaleInnerMeshes(UInt32 minAgeFrames, UInt32 targetFreeVerts, UInt32 targetFreeIdx) {
		struct Cand { MeshKey key; UInt32 lastUsed; UInt32 vOff; UInt32 vCnt; UInt32 iOff; UInt32 iCnt; };
		std::vector<Cand> cands;
		cands.reserve(sMeshCache.size());
		for (const auto& kv : sMeshCache) {
			const CachedMesh& m = kv.second;
			if (m.pinned || m.indexCount == 0u || m.vertCount == 0u) continue;
			if ((UInt32)(sInnerFrameSeq - m.lastUsedFrame) < minAgeFrames) continue;
			cands.push_back({ kv.first, m.lastUsedFrame, m.vertexOffset, m.vertCount, m.firstIndex, m.indexCount });
		}
		if (cands.empty()) return;
		std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
			return (SInt32)(a.lastUsed - b.lastUsed) < 0;
		});
		UInt32 freedV = 0u, freedI = 0u, evicted = 0u;
		for (const Cand& c : cands) {
			if (freedV >= targetFreeVerts && freedI >= targetFreeIdx) break;
			sMeshCache.erase(c.key);
			sRetiredMeshSpans.push_back({ c.vOff, c.vCnt, c.iOff, c.iCnt, sInnerFrameSeq + 6u });
			sRetiredVerts += c.vCnt;
			sRetiredIndices += c.iCnt;
			freedV += c.vCnt;
			freedI += c.iCnt;
			evicted++;
		}
		Stats.cachedMeshes = (unsigned)sMeshCache.size();
		if (evicted > 0u) {
			sFrameShadowSkinCache.clear();
			sFrameShadowRigidCache.clear();
			static uint32_t sEvictLogs = 0;
			if (sEvictLogs < 16u) {
				sEvictLogs++;
				Logger::Log("UNOFFICIAL GpuDrivenWorld: LRU evicted %u stale inner meshes (age>=%u, freed=%uv/%ui, used=%u/%uv %u/%ui)",
					evicted, minAgeFrames, freedV, freedI, sVertAlloc.used, kMaxVertices, sIdxAlloc.used, kMaxIndices);
			}
		}
	}

	void ResetPools() {
		Logger::Log("UNOFFICIAL GpuDrivenWorld: ResetPools (verts=%u/%u idx=%u/%u tex=%u meshes=%u tufts=%u)",
			sVertAlloc.used, kMaxVertices, sIdxAlloc.used, kMaxIndices, sTextureSlots, (unsigned)sMeshCache.size(), sGrassTuftCursor);
		sMeshCache.clear();
		sFrameShadowSkinCache.clear();
		sFrameShadowRigidCache.clear();
		sPendingShadowSkins.clear();
		sGrassPatchCache.clear();
		sGrassNormalTexSlots.clear();
		sSourceTexSlots.clear();
		sOrphanSlots.clear(); // the reset returned every slot: none of these is ours any more
		sFrameTexCache.Clear();
		sGeoClaimCache.clear();
		sVertAlloc.Reset(kMaxVertices);
		sIdxAlloc.Reset(kMaxIndices);
		sRetiredMeshSpans.clear();
		sRetiredVerts = 0u;
		sRetiredIndices = 0u;
		sGrassTuftCursor = 0;
		sTextureSlots = 0;
		sFramesSinceReset = 0;
		sPoolHitFull = false;
		if (sBindless) sBindless->ResetTextures();
		OuterRingLod::OnBindlessReset();
	}

	void RefreshSettings() {
		if (!TheSettingManager) return;
		const UInt32 rev = TheSettingManager->SettingsRevision;
		if (rev == sSettingsRev) return;
		sSettingsRev = rev;

		const bool prevWanted = sWanted;
		SettingManager::Configuration::ConfigNode node;
		sWanted = TheSettingManager->Config.FillNode(&node, "Main.Main.Performance", "GpuDrivenWorld") && node.BoolValue;
		sTwoPass = !TheSettingManager->Config.FillNode(&node, "Main.Main.Performance", "GpuDrivenWorldTwoPass") || node.BoolValue;
		sDebugMode = TheSettingManager->Config.FillNode(&node, "Main.Main.Performance", "GpuDrivenWorldDebug") ? (int)node.IntValue : 0;
		sGpuGrassWanted = TheSettingManager->Config.FillNode(&node, "Shaders.Grass.GPUGrass", "Enabled") && node.BoolValue;

		if (sPrevWantedInit && prevWanted != sWanted) {
			if (!sWanted) {
				Active = false;
				sListReady = false;
				sGrassActive = false;
				sGrassAllClaimed = false;
				sLastCell = nullptr;
				sLastWorldSpace = nullptr;
				sLastInterior = false;
				OuterRingLod::OnDisabled();
			} else {
				OuterRingLod::OnReenabled();
				if (sReady) ResetPools();
			}
		}
		sPrevWantedInit = true;
	}

	bool EnsureMidHizCapacity(UINT neededElems) {
		ID3D9NvrExt* ext = DxvkCompute::Extension();
		if (!ext) return false;
		if (sMidHizBuf && neededElems <= sMidHizElems) return true;
		DxvkCompute::Drop(sMidHizBuf);
		const UINT allocElems = (std::max)(neededElems, 262144u); // >= 1 MiB
		NVR_EXT_BUFFER_DESC bd = { allocElems * (UINT)sizeof(float), NVR_EXT_BUFFER_STORAGE, "GpuWorld MidHiz" };
		if (FAILED(ext->CreateBuffer(&bd, &sMidHizBuf))) {
			sMidHizBuf = nullptr;
			sMidHizElems = 0;
			return false;
		}
		sMidHizElems = allocElems;
		return true;
	}

	bool EnsureInitialized() {
		if (sInitAttempted) return sReady;
		sInitAttempted = true;

		ID3D9NvrExt* ext = DxvkCompute::Extension();
		if (!ext) {
			if (!sWarnedUnavail) {
				sWarnedUnavail = true;
				Logger::Log("[WARNING] GpuDrivenWorld requires updated d3d9.dll (1.9-gpuworld): ID3D9NvrExt missing");
			}
			Stats.available = false;
			return false;
		}

		if (FAILED(ext->QueryInterface(__uuidof(ID3D9NvrExtBindless), (void**)&sBindless)) || !sBindless) {
			if (!sWarnedUnavail) {
				sWarnedUnavail = true;
				Logger::Log("[WARNING] GpuDrivenWorld requires updated d3d9.dll (1.9-gpuworld): ID3D9NvrExtBindless unavailable");
			}
			Stats.available = false;
			return false;
		}

		NVR_EXT_BINDLESS_INFO info = {};
		sBindless->GetBindlessInfo(&info);
		if (!info.Supported || !info.HasDrawIndirectFirstInstance || !info.HasDrawIndirectCount) {
			if (!sWarnedUnavail) {
				sWarnedUnavail = true;
				Logger::Log("[WARNING] GpuDrivenWorld requires updated d3d9.dll (1.9-gpuworld): %s", info.Reason[0] ? info.Reason : "unsupported device features");
			}
			DxvkCompute::Drop(sBindless);
			Stats.available = false;
			return false;
		}

		ext->QueryInterface(__uuidof(ID3D9NvrExtReadback), (void**)&sReadback);
		ext->QueryInterface(__uuidof(ID3D9NvrExtAsset), (void**)&sAssetExt);
		ext->QueryInterface(__uuidof(ID3D9NvrExtAsset2), (void**)&sAsset2);

		auto createBuf = [&](UINT size, UINT flags, const char* dbg, ID3D9NvrExtBuffer** out) -> bool {
			NVR_EXT_BUFFER_DESC bd = { size, flags, dbg };
			return SUCCEEDED(ext->CreateBuffer(&bd, out));
		};

		bool ok = true;
		ok = ok && createBuf(kMaxVertices * sizeof(GpuWorldVertex), NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_TRANSFER_DST, "GpuWorld VertexBuf", &sVertexBuf);
		ok = ok && createBuf(kMaxIndices * sizeof(UInt32), NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_INDEX | NVR_EXT_BUFFER_TRANSFER_DST, "GpuWorld IndexBuf", &sIndexBuf);
		ok = ok && createBuf(kMaxInstances * sizeof(GpuWorldInstance), NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_TRANSFER_DST, "GpuWorld InstanceBuf", &sInstanceBuf);
		{
			const uint32_t vramMB = AssetBank::GetDeviceLocalVramMB(); // 0 until AssetBank is up: the old cap
			sMaxOuterInstances = (vramMB > 16896u) ? kMaxOuterInstancesBig : kMaxOuterInstances;
			if (sMaxOuterInstances != kMaxOuterInstances)
				Logger::Log("UNOFFICIAL GpuDrivenWorld: %u MB VRAM: outer instance buffer for %u objects", vramMB, sMaxOuterInstances);
		}
		ok = ok && createBuf(sMaxOuterInstances * sizeof(GpuWorldInstance), NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_TRANSFER_DST, "GpuWorld OuterInstBuf", &sOuterInstBuf);
		ok = ok && createBuf(kMaxBones * 12u * sizeof(float), NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_TRANSFER_DST, "GpuWorld BoneBuf", &sBoneBuf);
		ok = ok && createBuf(sizeof(GpuWorldFrame), NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_TRANSFER_DST, "GpuWorld FrameBuf", &sFrameBuf);
		ok = ok && createBuf(8u * kMaxInstances * sizeof(DrawIndexedIndirectCmd), NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_INDIRECT | NVR_EXT_BUFFER_TRANSFER_DST, "GpuWorld IndirectBuf", &sIndirectBuf);
		ok = ok && createBuf(kStatsBytes, NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_INDIRECT | NVR_EXT_BUFFER_TRANSFER_SRC | NVR_EXT_BUFFER_TRANSFER_DST, "GpuWorld CountBuf", &sCountBuf);
		ok = ok && createBuf(kMaxInstances * sizeof(UInt32), NVR_EXT_BUFFER_STORAGE, "GpuWorld RejectedBuf", &sRejectedBuf);
		ok = ok && createBuf(64u, NVR_EXT_BUFFER_STORAGE, "GpuWorld DummyPrevHiz", &sDummyHizBuf);
		ok = ok && createBuf(kMaxShadowInstances * sizeof(GpuShadowInstance), NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_TRANSFER_DST, "GpuShadow InstBuf", &sShadowInstBuf);
		ok = ok && createBuf(kMaxShadowInstances * sizeof(DrawIndexedIndirectCmd), NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_INDIRECT | NVR_EXT_BUFFER_TRANSFER_DST, "GpuShadow IndBuf", &sShadowIndBuf);
		ok = ok && createBuf(kMaxShadowBones * 12u * sizeof(float), NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_TRANSFER_DST, "GpuShadow BoneBuf", &sShadowBoneBuf);
		ok = ok && EnsureMidHizCapacity(262144u);
		if (ok && sIndirectBuf)   ext->ClearBuffer(sIndirectBuf, 0, 8u * kMaxInstances * sizeof(DrawIndexedIndirectCmd), 0);
		if (ok && sBoneBuf)       ext->ClearBuffer(sBoneBuf, 0, kMaxBones * 12u * sizeof(float), 0);
		if (ok && sShadowIndBuf)  ext->ClearBuffer(sShadowIndBuf, 0, kMaxShadowInstances * sizeof(DrawIndexedIndirectCmd), 0);
		if (ok && sShadowBoneBuf) ext->ClearBuffer(sShadowBoneBuf, 0, kMaxShadowBones * 12u * sizeof(float), 0);

		if (ok && sReadback) {
			for (int i = 0; i < 4; i++) {
				if (FAILED(sReadback->CreateReadbackBuffer(kStatsBytes, "GpuWorld StatsRb", &sStatsRb[i]))) {
					DxvkCompute::Drop(sStatsRb[i]);
				}
			}
		}

		// Compute pipelines
		if (ok) {
			const NVR_EXT_BINDING_DESC hizBaseB[] = {
				{ 0, 0, NVR_EXT_BIND_SAMPLED_IMAGE,  0, NVR_EXT_VIEW_2D, FALSE, 0 },
				{ 0, 1, NVR_EXT_BIND_STORAGE_BUFFER, 0, NVR_EXT_VIEW_2D, TRUE,  0 },
			};
			ok = CreateSpirvComputePipeline("GpuWorldHizBase", hizBaseB, _countof(hizBaseB), 16, &sHizBasePipe);
		}
		if (ok) {
			const NVR_EXT_BINDING_DESC hizMipB[] = {
				{ 0, 0, NVR_EXT_BIND_STORAGE_BUFFER, 0, NVR_EXT_VIEW_2D, TRUE, 0 },
			};
			ok = CreateSpirvComputePipeline("GpuWorldHizMip", hizMipB, _countof(hizMipB), 32, &sHizMipPipe);
		}
		if (ok) {
			const NVR_EXT_BINDING_DESC cullB[] = {
				{ 0, 0, NVR_EXT_BIND_STORAGE_BUFFER, 0, NVR_EXT_VIEW_2D, FALSE, 0 }, // FrameBuf
				{ 0, 1, NVR_EXT_BIND_STORAGE_BUFFER, 1, NVR_EXT_VIEW_2D, FALSE, 0 }, // InstancesBuf
				{ 0, 2, NVR_EXT_BIND_STORAGE_BUFFER, 2, NVR_EXT_VIEW_2D, FALSE, 0 }, // PrevHizBuf
				{ 0, 3, NVR_EXT_BIND_STORAGE_BUFFER, 3, NVR_EXT_VIEW_2D, FALSE, 0 }, // MidHizBuf
				{ 0, 4, NVR_EXT_BIND_STORAGE_BUFFER, 4, NVR_EXT_VIEW_2D, TRUE,  0 }, // IndirectBuf
				{ 0, 5, NVR_EXT_BIND_STORAGE_BUFFER, 5, NVR_EXT_VIEW_2D, TRUE,  0 }, // CountBuf
				{ 0, 6, NVR_EXT_BIND_STORAGE_BUFFER, 6, NVR_EXT_VIEW_2D, TRUE,  0 }, // RejectBuf
			};
			ok = CreateSpirvComputePipeline("GpuWorldCullPass1", cullB, _countof(cullB), 0, &sCull1Pipe);
			ok = ok && CreateSpirvComputePipeline("GpuWorldCullPass2", cullB, _countof(cullB), 0, &sCull2Pipe);
		}

		// Bindless graphics pipelines (main GBuffer world + compact outer + sun shadow opaque/alpha)
		if (ok) {
			std::vector<char> vsWords, ovsWords, fsWords, fsOpaqueWords;
			ok = DxvkCompute::LoadSpirv("GpuWorld.vert", vsWords)
				&& DxvkCompute::LoadSpirv("GpuWorldOuter.vert", ovsWords)
				&& DxvkCompute::LoadSpirv("GpuWorld.frag", fsWords)
				&& DxvkCompute::LoadSpirv("GpuWorldOpaque.frag", fsOpaqueWords);
			if (ok) {
				NVR_EXT_BINDLESS_PIPELINE_DESC pdesc = {};
				pdesc.pVertexSpirv       = vsWords.data();
				pdesc.VertexSpirvSize    = (UINT)vsWords.size();
				pdesc.pFragmentSpirv     = fsWords.data();
				pdesc.FragmentSpirvSize  = (UINT)fsWords.size();
				pdesc.StorageBufferCount = 4u;
				pdesc.PushConstantSize   = 16u;
				pdesc.ColorTargetCount   = 4u;
				pdesc.Blend              = NVR_EXT_BLEND_NONE;
				pdesc.pDebugName         = "GpuWorld Pipeline";
				ok = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sDrawPipe)) && sDrawPipe;
			}
			if (ok) {
				NVR_EXT_BINDLESS_PIPELINE_DESC pdesc = {};
				pdesc.pVertexSpirv       = vsWords.data();
				pdesc.VertexSpirvSize    = (UINT)vsWords.size();
				pdesc.pFragmentSpirv     = fsOpaqueWords.data();
				pdesc.FragmentSpirvSize  = (UINT)fsOpaqueWords.size();
				pdesc.StorageBufferCount = 4u;
				pdesc.PushConstantSize   = 16u;
				pdesc.ColorTargetCount   = 4u;
				pdesc.Blend              = NVR_EXT_BLEND_NONE;
				pdesc.pDebugName         = "GpuWorld Opaque Pipeline";
				ok = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sDrawOpaquePipe)) && sDrawOpaquePipe;
			}
			if (ok) {
				NVR_EXT_BINDLESS_PIPELINE_DESC pdesc = {};
				pdesc.pVertexSpirv       = ovsWords.data();
				pdesc.VertexSpirvSize    = (UINT)ovsWords.size();
				pdesc.pFragmentSpirv     = fsWords.data();
				pdesc.FragmentSpirvSize  = (UINT)fsWords.size();
				pdesc.StorageBufferCount = 4u;
				pdesc.PushConstantSize   = 16u;
				pdesc.ColorTargetCount   = 4u;
				pdesc.Blend              = NVR_EXT_BLEND_NONE;
				pdesc.pDebugName         = "GpuWorld Outer Pipeline";
				ok = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sOuterDrawPipe)) && sOuterDrawPipe;
			}
			if (ok) {
				NVR_EXT_BINDLESS_PIPELINE_DESC pdesc = {};
				pdesc.pVertexSpirv       = ovsWords.data();
				pdesc.VertexSpirvSize    = (UINT)ovsWords.size();
				pdesc.pFragmentSpirv     = fsOpaqueWords.data();
				pdesc.FragmentSpirvSize  = (UINT)fsOpaqueWords.size();
				pdesc.StorageBufferCount = 4u;
				pdesc.PushConstantSize   = 16u;
				pdesc.ColorTargetCount   = 4u;
				pdesc.Blend              = NVR_EXT_BLEND_NONE;
				pdesc.pDebugName         = "GpuWorld Outer Opaque Pipeline";
				ok = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sOuterDrawOpaquePipe)) && sOuterDrawOpaquePipe;
			}
		}
		if (ok) {
			std::vector<char> shVsWords, shOvsWords, shOpaqueWords, shAlphaWords;
			ok = DxvkCompute::LoadSpirv("GpuShadow.vert", shVsWords) &&
				DxvkCompute::LoadSpirv("GpuShadowOuter.vert", shOvsWords) &&
				DxvkCompute::LoadSpirv("GpuShadowOpaque.frag", shOpaqueWords) &&
				DxvkCompute::LoadSpirv("GpuShadowAlpha.frag", shAlphaWords);
			if (ok) {
				NVR_EXT_BINDLESS_PIPELINE_DESC pdesc = {};
				pdesc.pVertexSpirv       = shVsWords.data();
				pdesc.VertexSpirvSize    = (UINT)shVsWords.size();
				pdesc.pFragmentSpirv     = shOpaqueWords.data();
				pdesc.FragmentSpirvSize  = (UINT)shOpaqueWords.size();
				pdesc.StorageBufferCount = 3u;
				pdesc.PushConstantSize   = sizeof(ShadowPushData);
				pdesc.ColorTargetCount   = 1u;
				pdesc.Blend              = NVR_EXT_BLEND_NONE;
				pdesc.pDebugName         = "GpuShadow Opaque";
				ok = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sShadowOpaquePipe)) && sShadowOpaquePipe;
				if (ok) {
					pdesc.pFragmentSpirv    = shAlphaWords.data();
					pdesc.FragmentSpirvSize = (UINT)shAlphaWords.size();
					pdesc.pDebugName        = "GpuShadow Alpha";
					ok = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sShadowAlphaPipe)) && sShadowAlphaPipe;
				}
				if (ok) {
					pdesc.pVertexSpirv      = shOvsWords.data();
					pdesc.VertexSpirvSize   = (UINT)shOvsWords.size();
					pdesc.pFragmentSpirv    = shOpaqueWords.data();
					pdesc.FragmentSpirvSize = (UINT)shOpaqueWords.size();
					pdesc.pDebugName        = "GpuShadow Outer Opaque";
					ok = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sOuterShadowOpaquePipe)) && sOuterShadowOpaquePipe;
				}
				if (ok) {
					pdesc.pFragmentSpirv    = shAlphaWords.data();
					pdesc.FragmentSpirvSize = (UINT)shAlphaWords.size();
					pdesc.pDebugName        = "GpuShadow Outer Alpha";
					ok = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sOuterShadowAlphaPipe)) && sOuterShadowAlphaPipe;
				}
			}
		}
		if (ok) {
			std::vector<char> cbVsWords, cbOpaqueWords, cbAlphaWords;
			ok = DxvkCompute::LoadSpirv("GpuCubeShadow.vert", cbVsWords) &&
				DxvkCompute::LoadSpirv("GpuCubeShadowOpaque.frag", cbOpaqueWords) &&
				DxvkCompute::LoadSpirv("GpuCubeShadowAlpha.frag", cbAlphaWords);
			if (ok) {
				NVR_EXT_BINDLESS_PIPELINE_DESC pdesc = {};
				pdesc.pVertexSpirv       = cbVsWords.data();
				pdesc.VertexSpirvSize    = (UINT)cbVsWords.size();
				pdesc.pFragmentSpirv     = cbOpaqueWords.data();
				pdesc.FragmentSpirvSize  = (UINT)cbOpaqueWords.size();
				pdesc.StorageBufferCount = 3u;
				pdesc.PushConstantSize   = sizeof(CubeShadowPushData);
				pdesc.ColorTargetCount   = 1u;
				pdesc.Blend              = NVR_EXT_BLEND_NONE;
				pdesc.pDebugName         = "GpuCubeShadow Opaque";
				ok = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sCubeShadowOpaquePipe)) && sCubeShadowOpaquePipe;
				if (ok) {
					pdesc.pFragmentSpirv    = cbAlphaWords.data();
					pdesc.FragmentSpirvSize = (UINT)cbAlphaWords.size();
					pdesc.pDebugName        = "GpuCubeShadow Alpha";
					ok = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sCubeShadowAlphaPipe)) && sCubeShadowAlphaPipe;
				}
				if (ok && DxvkCompute::Info().ExtVersionMinor >= 7u) {
					pdesc.pFragmentSpirv    = cbOpaqueWords.data();
					pdesc.FragmentSpirvSize = (UINT)cbOpaqueWords.size();
					pdesc.Blend             = NVR_EXT_BLEND_MIN;
					pdesc.pDebugName        = "GpuCubeShadowMin Opaque";
					if (FAILED(sBindless->CreateBindlessPipeline(&pdesc, &sCubeShadowMinOpaquePipe)))
						sCubeShadowMinOpaquePipe = nullptr;
					pdesc.pFragmentSpirv    = cbAlphaWords.data();
					pdesc.FragmentSpirvSize = (UINT)cbAlphaWords.size();
					pdesc.pDebugName        = "GpuCubeShadowMin Alpha";
					if (FAILED(sBindless->CreateBindlessPipeline(&pdesc, &sCubeShadowMinAlphaPipe)))
						sCubeShadowMinAlphaPipe = nullptr;
				}
			}
		}

		// Optional GPU-driven 3D reflection world cubemap pipelines & params buffer
		sReflCubeReady = false;
		if (ok) {
			bool reflOk = createBuf(13u * 16u, NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_TRANSFER_DST, "GpuReflCube Params", &sReflCubeParamsBuf);
			std::vector<char> rcVsWords, rcOpaqueWords, rcAlphaWords;
			reflOk = reflOk &&
				DxvkCompute::LoadSpirv("GpuReflCube.vert", rcVsWords) &&
				DxvkCompute::LoadSpirv("GpuReflCubeOpaque.frag", rcOpaqueWords) &&
				DxvkCompute::LoadSpirv("GpuReflCubeAlpha.frag", rcAlphaWords);
			if (reflOk) {
				NVR_EXT_BINDLESS_PIPELINE_DESC pdesc = {};
				pdesc.pVertexSpirv       = rcVsWords.data();
				pdesc.VertexSpirvSize    = (UINT)rcVsWords.size();
				pdesc.pFragmentSpirv     = rcOpaqueWords.data();
				pdesc.FragmentSpirvSize  = (UINT)rcOpaqueWords.size();
				pdesc.StorageBufferCount = 4u;
				pdesc.PushConstantSize   = sizeof(ShadowPushData);
				pdesc.ColorTargetCount   = 1u;
				pdesc.Blend              = NVR_EXT_BLEND_NONE;
				pdesc.pDebugName         = "GpuReflCube Opaque";
				reflOk = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sReflCubeOpaquePipe)) && sReflCubeOpaquePipe;
				if (reflOk) {
					pdesc.pFragmentSpirv    = rcAlphaWords.data();
					pdesc.FragmentSpirvSize = (UINT)rcAlphaWords.size();
					pdesc.pDebugName        = "GpuReflCube Alpha";
					reflOk = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sReflCubeAlphaPipe)) && sReflCubeAlphaPipe;
				}
			}
			sReflCubeReady = reflOk;
		}

		// Optional GPU-driven vanilla grass card buffers + pipelines
		sGrassReady = false;
		if (ok) {
			bool grassOk = true;
			auto allocGrassBuf = [&](ID3D9NvrExtBuffer*& dst, UINT bytes, UINT usage, const char* name) {
				if (!grassOk) return;
				NVR_EXT_BUFFER_DESC bd = { bytes, usage, name };
				if (FAILED(ext->CreateBuffer(&bd, &dst)) || !dst) {
					dst = nullptr;
					grassOk = false;
				}
			};
			allocGrassBuf(sGrassFrameBuf, sizeof(GpuGrassFrame),                                      NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_TRANSFER_DST,                         "GpuGrass Frame");
			allocGrassBuf(sGrassBatchBuf, kMaxGrassBatches * (UINT)sizeof(GpuGrassBatch),             NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_TRANSFER_DST,                         "GpuGrass Batches");
			allocGrassBuf(sGrassTuftBuf,  kMaxGrassTufts * 16u,                                       NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_TRANSFER_DST,                         "GpuGrass Tufts");
			allocGrassBuf(sGrassVisBuf,   2u * kMaxGrassVisPerBucket * (UINT)sizeof(GpuGrassVisibleTuft), NVR_EXT_BUFFER_STORAGE,                                                     "GpuGrass Vis");
			allocGrassBuf(sGrassIndBuf,   kMaxGrassBatches * (UINT)sizeof(DrawIndexedIndirectCmd),         NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_INDIRECT | NVR_EXT_BUFFER_TRANSFER_DST, "GpuGrass Indirect");
			allocGrassBuf(sGrassCountBuf, kGrassStatsBytes,                                           NVR_EXT_BUFFER_STORAGE | NVR_EXT_BUFFER_INDIRECT | NVR_EXT_BUFFER_TRANSFER_SRC | NVR_EXT_BUFFER_TRANSFER_DST, "GpuGrass Counts");
			if (grassOk && sGrassIndBuf)
				ext->ClearBuffer(sGrassIndBuf, 0, kMaxGrassBatches * (UINT)sizeof(DrawIndexedIndirectCmd), 0);
			if (grassOk && sReadback) {
				if (FAILED(sReadback->CreateReadbackBuffer(kGrassStatsBytes, "GpuGrass StatsRb", &sGrassCountRb))) {
					DxvkCompute::Drop(sGrassCountRb);
				}
			}

			if (grassOk) {
				const NVR_EXT_BINDING_DESC grassCullB[] = {
					{ 0, 0, NVR_EXT_BIND_STORAGE_BUFFER, 0, NVR_EXT_VIEW_2D, FALSE, 0 }, // FrameBuf
					{ 0, 1, NVR_EXT_BIND_STORAGE_BUFFER, 1, NVR_EXT_VIEW_2D, FALSE, 0 }, // BatchBuf
					{ 0, 2, NVR_EXT_BIND_STORAGE_BUFFER, 2, NVR_EXT_VIEW_2D, FALSE, 0 }, // TuftBuf
					{ 0, 3, NVR_EXT_BIND_STORAGE_BUFFER, 3, NVR_EXT_VIEW_2D, FALSE, 0 }, // PrevHizBuf
					{ 0, 4, NVR_EXT_BIND_STORAGE_BUFFER, 4, NVR_EXT_VIEW_2D, TRUE,  0 }, // VisBuf
					{ 0, 5, NVR_EXT_BIND_STORAGE_BUFFER, 5, NVR_EXT_VIEW_2D, TRUE,  0 }, // IndirectBuf
					{ 0, 6, NVR_EXT_BIND_STORAGE_BUFFER, 6, NVR_EXT_VIEW_2D, TRUE,  0 }, // CountBuf
				};
				grassOk = CreateSpirvComputePipeline("GpuGrassCardCull", grassCullB, _countof(grassCullB), sizeof(GrassCullPushData), &sGrassCullPipe) && sGrassCullPipe;
			}
			if (grassOk) {
				std::vector<char> vsWords, fsWords;
				grassOk = DxvkCompute::LoadSpirv("GpuGrassCard.vert", vsWords) && DxvkCompute::LoadSpirv("GpuGrassCard.frag", fsWords);
				if (grassOk) {
					NVR_EXT_BINDLESS_PIPELINE_DESC pdesc = {};
					pdesc.pVertexSpirv       = vsWords.data();
					pdesc.VertexSpirvSize    = (UINT)vsWords.size();
					pdesc.pFragmentSpirv     = fsWords.data();
					pdesc.FragmentSpirvSize  = (UINT)fsWords.size();
					pdesc.StorageBufferCount = 5u;
					pdesc.PushConstantSize   = 0u;
					pdesc.ColorTargetCount   = 4u;
					pdesc.Blend              = NVR_EXT_BLEND_NONE;
					pdesc.pDebugName         = "GpuGrassCard Pipeline";
					grassOk = SUCCEEDED(sBindless->CreateBindlessPipeline(&pdesc, &sGrassDrawPipe)) && sGrassDrawPipe;
				}
			}
			if (grassOk && DxvkCompute::Info().ExtVersionMinor >= 7u) {
				std::vector<char> shVsWords, shFsWords;
				if (DxvkCompute::LoadSpirv("GpuGrassCardShadow.vert", shVsWords) &&
					DxvkCompute::LoadSpirv("GpuGrassCardShadow.frag", shFsWords)) {
					NVR_EXT_BINDLESS_PIPELINE_DESC pdesc = {};
					pdesc.pVertexSpirv       = shVsWords.data();
					pdesc.VertexSpirvSize    = (UINT)shVsWords.size();
					pdesc.pFragmentSpirv     = shFsWords.data();
					pdesc.FragmentSpirvSize  = (UINT)shFsWords.size();
					pdesc.StorageBufferCount = 5u;
					pdesc.PushConstantSize   = sizeof(GrassShadowPushData);
					pdesc.ColorTargetCount   = 1u;
					pdesc.Blend              = NVR_EXT_BLEND_MIN;
					pdesc.pDebugName         = "GpuGrassCardShadow Pipeline";
					if (FAILED(sBindless->CreateBindlessPipeline(&pdesc, &sGrassShadowPipe)))
						sGrassShadowPipe = nullptr;
				}
			}
			if (!grassOk) {
				DxvkCompute::Drop(sGrassShadowPipe);
				DxvkCompute::Drop(sGrassDrawPipe);
				DxvkCompute::Drop(sGrassCullPipe);
				DxvkCompute::Drop(sGrassCountBuf);
				DxvkCompute::Drop(sGrassIndBuf);
				DxvkCompute::Drop(sGrassVisBuf);
				DxvkCompute::Drop(sGrassTuftBuf);
				DxvkCompute::Drop(sGrassBatchBuf);
				DxvkCompute::Drop(sGrassFrameBuf);
				Logger::Log("[WARNING] GpuDrivenWorld: GPU vanilla grass buffers/pipelines failed to init; leaving grass on D3D9");
			} else {
				sGrassReady = true;
			}
		}

		if (!ok) {
			Logger::Log("[ERROR] GpuDrivenWorld: failed to allocate Vulkan buffers or pipelines; staying off");
			ReleaseResources();
			sInitAttempted = true;
			Stats.available = false;
			return false;
		}

		sReady = true;
		sInitedResources = true;
		sVertAlloc.Reset(kMaxVertices);
		sIdxAlloc.Reset(kMaxIndices);
		sRetiredMeshSpans.clear();
		Stats.available = true;
		Logger::Log("UNOFFICIAL GpuDrivenWorld: initialized (maxTextures=%u, indirectCount=%s, grass=%s, grassShadow=%s)",
			info.MaxTextures, info.HasDrawIndirectCount ? "yes" : "fallback",
			sGrassReady ? "ready" : "off", sGrassShadowPipe ? "ready" : "off");
		return true;
	}

	bool ExtractVertexLayout(const NiGeometryBufferData* data, VertLayout& out) {
		out = {};
		if (data->VertexDeclaration) {
			D3DVERTEXELEMENT9 elems[32];
			UINT count = 0;
			if (FAILED(data->VertexDeclaration->GetDeclaration(nullptr, &count)) || count == 0 || count > 32)
				return false;
			if (FAILED(data->VertexDeclaration->GetDeclaration(elems, &count)))
				return false;
			for (UINT i = 0; i < count && elems[i].Stream != 0xFF; i++) {
				const D3DVERTEXELEMENT9& e = elems[i];
				if (e.Usage == D3DDECLUSAGE_POSITION && e.UsageIndex == 0 && out.pos.stream < 0)
					out.pos = { (int)e.Stream, e.Offset, e.Type };
				else if (e.Usage == D3DDECLUSAGE_NORMAL && e.UsageIndex == 0 && out.norm.stream < 0)
					out.norm = { (int)e.Stream, e.Offset, e.Type };
				else if (e.Usage == D3DDECLUSAGE_TANGENT && e.UsageIndex == 0 && out.tan.stream < 0)
					out.tan = { (int)e.Stream, e.Offset, e.Type };
				else if (e.Usage == D3DDECLUSAGE_TEXCOORD && e.UsageIndex == 0 && out.uv.stream < 0)
					out.uv = { (int)e.Stream, e.Offset, e.Type };
				else if (e.Usage == D3DDECLUSAGE_TEXCOORD && e.UsageIndex == 1 && out.uv1.stream < 0)
					out.uv1 = { (int)e.Stream, e.Offset, e.Type };
				else if (e.Usage == D3DDECLUSAGE_COLOR && e.UsageIndex == 0 && out.col.stream < 0)
					out.col = { (int)e.Stream, e.Offset, e.Type };
				else if (e.Usage == D3DDECLUSAGE_BLENDINDICES && e.UsageIndex == 0 && out.blendIdx.stream < 0)
					out.blendIdx = { (int)e.Stream, e.Offset, e.Type };
				else if (e.Usage == D3DDECLUSAGE_BLENDWEIGHT && e.UsageIndex == 0 && out.blendWt.stream < 0)
					out.blendWt = { (int)e.Stream, e.Offset, e.Type };
			}
			return out.pos.stream >= 0;
		}

		if (data->FVF && (data->FVF & D3DFVF_POSITION_MASK) == D3DFVF_XYZ) {
			UINT off = 12u;
			out.pos = { 0, 0, D3DDECLTYPE_FLOAT3 };
			if (data->FVF & D3DFVF_NORMAL)  { out.norm = { 0, off, D3DDECLTYPE_FLOAT3 }; off += 12u; }
			if (data->FVF & D3DFVF_DIFFUSE) { out.col  = { 0, off, D3DDECLTYPE_D3DCOLOR }; off += 4u; }
			if ((data->FVF & D3DFVF_TEXCOUNT_MASK) >= D3DFVF_TEX1) {
				out.uv = { 0, off, D3DDECLTYPE_FLOAT2 };
			}
			return true;
		}
		return false;
	}

	bool DecodeFloatN(const UInt8* ptr, BYTE type, int n, float* out) {
		switch (type) {
		case D3DDECLTYPE_FLOAT1:
		case D3DDECLTYPE_FLOAT2:
		case D3DDECLTYPE_FLOAT3:
		case D3DDECLTYPE_FLOAT4: {
			const int avail = (int)(type - D3DDECLTYPE_FLOAT1 + 1);
			if (avail < n) return false;
			memcpy(out, ptr, n * sizeof(float));
			return true;
		}
		case D3DDECLTYPE_FLOAT16_2:
			if (n > 2) return false;
			D3DXFloat16To32Array(out, (const D3DXFLOAT16*)ptr, n);
			return true;
		case D3DDECLTYPE_FLOAT16_4:
			if (n > 4) return false;
			D3DXFloat16To32Array(out, (const D3DXFLOAT16*)ptr, n);
			return true;
		case D3DDECLTYPE_UBYTE4N: {
			const UInt8* b = ptr;
			for (int i = 0; i < n; i++) out[i] = (float)b[i] / 255.0f;
			return true;
		}
		case D3DDECLTYPE_SHORT4N: {
			const SInt16* s = (const SInt16*)ptr;
			for (int i = 0; i < n; i++) out[i] = (std::max)(-1.0f, (float)s[i] / 32767.0f);
			return true;
		}
		case D3DDECLTYPE_SHORT2N: {
			if (n > 2) return false;
			const SInt16* s = (const SInt16*)ptr;
			for (int i = 0; i < n; i++) out[i] = (std::max)(-1.0f, (float)s[i] / 32767.0f);
			return true;
		}
		case D3DDECLTYPE_UDEC3: {
			const UInt32 w = *(const UInt32*)ptr;
			out[0] = (float)(w & 0x3FFu) / 1023.0f;
			out[1] = (float)((w >> 10u) & 0x3FFu) / 1023.0f;
			out[2] = (float)((w >> 20u) & 0x3FFu) / 1023.0f;
			return n <= 3;
		}
		case D3DDECLTYPE_DEC3N: {
			const UInt32 w = *(const UInt32*)ptr;
			auto s10 = [](UInt32 v) -> float {
				const SInt32 sv = (v & 0x200u) ? (SInt32)(v | ~0x3FFu) : (SInt32)(v & 0x3FFu);
				return (std::max)(-1.0f, (float)sv / 511.0f);
			};
			out[0] = s10(w);
			out[1] = s10(w >> 10u);
			out[2] = s10(w >> 20u);
			return n <= 3;
		}
		case D3DDECLTYPE_D3DCOLOR: {
			const UInt32 c = *(const UInt32*)ptr;
			out[0] = (float)((c >> 16u) & 0xFFu) / 255.0f;
			out[1] = (float)((c >> 8u)  & 0xFFu) / 255.0f;
			out[2] = (float)(c          & 0xFFu) / 255.0f;
			if (n > 3) out[3] = (float)((c >> 24u) & 0xFFu) / 255.0f;
			return true;
		}
		default:
			return false;
		}
	}

	UInt32 DecodeColor32(const UInt8* ptr, BYTE type) {
		if (type == D3DDECLTYPE_D3DCOLOR) {
			return *(const UInt32*)ptr;
		}
		float c[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		if (!DecodeFloatN(ptr, type, 4, c)) {
			if (!DecodeFloatN(ptr, type, 3, c)) return 0xFFFFFFFFu;
		}
		auto to8 = [](float x) -> UInt32 {
			return (UInt32)std::clamp((int)(x * 255.0f + 0.5f), 0, 255);
		};
		return (to8(c[3]) << 24u) | (to8(c[0]) << 16u) | (to8(c[1]) << 8u) | to8(c[2]);
	}

	int DeclTypeComponents(BYTE type) {
		switch (type) {
		case D3DDECLTYPE_FLOAT1:    return 1;
		case D3DDECLTYPE_FLOAT2:
		case D3DDECLTYPE_FLOAT16_2:
		case D3DDECLTYPE_SHORT2N:   return 2;
		case D3DDECLTYPE_FLOAT3:
		case D3DDECLTYPE_UDEC3:
		case D3DDECLTYPE_DEC3N:     return 3;
		case D3DDECLTYPE_FLOAT4:
		case D3DDECLTYPE_FLOAT16_4:
		case D3DDECLTYPE_UBYTE4N:
		case D3DDECLTYPE_SHORT4N:
		case D3DDECLTYPE_D3DCOLOR:  return 4;
		default:                    return 0;
		}
	}

	const CachedMesh* GetOrUploadMesh(const NiGeometryBufferData* data, bool isSkinned, UInt32 maxBones, UInt32 bonesPerVert, UInt32& budgetMeshes, UInt32& budgetBytes) {
		if (!data || !data->VertCount || !data->TriCount || !data->IB || !data->VBChip || !data->VertexStride || !data->StreamCount)
			return nullptr;
		if (!data->VBChip[0] || !data->VBChip[0]->VB)
			return nullptr;
		if (data->PrimitiveType != D3DPT_TRIANGLELIST && data->PrimitiveType != D3DPT_TRIANGLESTRIP)
			return nullptr;

		const MeshKey key = { data, data->VBChip[0]->VB, data->IB, data->VertCount, data->TriCount, data->BaseVertexIndex, (UInt8)(isSkinned ? 1u : 0u) };
		auto it = sMeshCache.find(key);
		if (it != sMeshCache.end()) {
			if (it->second.indexCount) {
				it->second.lastUsedFrame = sInnerFrameSeq;
				return &it->second;
			}
			return nullptr;
		}

		// Budget and capacity check before locking any D3D9 buffer
		if (budgetMeshes >= kMeshBudgetCount || budgetBytes >= kMeshBudgetBytes)
			return nullptr;
		if ((kMaxVertices - sVertAlloc.used) < data->VertCount || (kMaxIndices - sIdxAlloc.used) < data->TriCount * 3u) {
			sPoolHitFull = true;
			return nullptr;
		}

		auto failMesh = [&]() -> const CachedMesh* {
			sMeshCache.emplace(key, CachedMesh{});
			return nullptr;
		};

		VertLayout vl;
		if (!ExtractVertexLayout(data, vl))
			return failMesh();

		auto validElem = [&](const VertElem& e) -> bool {
			return e.stream >= 0 && (UInt32)e.stream < data->StreamCount && data->VBChip[e.stream] && data->VBChip[e.stream]->VB;
		};
		if (!validElem(vl.pos)) return failMesh();

		const UInt32 bpv = isSkinned ? std::clamp<UInt32>(bonesPerVert ? bonesPerVert : 4u, 1u, 4u) : 0u;
		int wtAvail = 0;
		if (isSkinned) {
			if (!maxBones || maxBones > 256u) return failMesh();
			if (!validElem(vl.blendIdx)) return failMesh();
			if (vl.blendIdx.type != D3DDECLTYPE_D3DCOLOR && vl.blendIdx.type != D3DDECLTYPE_UBYTE4) return failMesh();
			if (bpv > 1u) {
				if (!validElem(vl.blendWt)) return failMesh();
				wtAvail = DeclTypeComponents(vl.blendWt.type);
				if (wtAvail <= 0) return failMesh();
			}
		}

		// Lock required unique streams
		struct StreamLock {
			IDirect3DVertexBuffer9* vb = nullptr;
			const UInt8* base = nullptr;
			UInt32 stride = 0;
			bool locked = false;
			~StreamLock() { if (locked && vb) vb->Unlock(); }
		};
		StreamLock locks[4] = {};
		const UInt32 streamCap = (std::min<UInt32>)(data->StreamCount, 4u);
		bool hitDynamicVb = false;
		auto ensureStream = [&](const VertElem& e) -> bool {
			if (e.stream < 0) return true;
			if ((UInt32)e.stream >= streamCap || !validElem(e)) return false;
			StreamLock& sl = locks[e.stream];
			if (sl.locked) return true;
			sl.vb = data->VBChip[e.stream]->VB;
			sl.stride = data->VertexStride[e.stream];
			if (!sl.stride) return false;
			D3DVERTEXBUFFER_DESC vbd = {};
			if (FAILED(sl.vb->GetDesc(&vbd))) return false;
			// UNOFFICIAL 2026-12-17: never freeze CPU-updated dynamic vertex buffers (e.g. NiGeomMorpherController billowing tents/flags)
			// in sMeshCache; leave them on D3D9 so main color/depth and shadow maps stay in lockstep every frame.
			if ((vbd.Usage & D3DUSAGE_DYNAMIC) != 0u) {
				hitDynamicVb = true;
				return false;
			}
			const UINT startByte = data->BaseVertexIndex * sl.stride;
			const UINT lockBytes = data->VertCount * sl.stride;
			if (startByte + lockBytes > vbd.Size) return false;
			void* bits = nullptr;
			if (FAILED(sl.vb->Lock(startByte, lockBytes, &bits, D3DLOCK_READONLY)) || !bits) return false;
			sl.base = (const UInt8*)bits;
			sl.locked = true;
			return true;
		};

		if (!ensureStream(vl.pos)) {
			if (hitDynamicVb) {
				static UInt32 sLoggedDynVb = 0u;
				if (sLoggedDynVb < 8u) {
					sLoggedDynVb++;
					Logger::Log("GPU DRIVEN WORLD skipDynamicVB: verts=%u tris=%u skinned=%u (left on D3D9)",
						(unsigned)data->VertCount, (unsigned)data->TriCount, isSkinned ? 1u : 0u);
				}
				return failMesh();
			}
			return nullptr;
		}
		if (isSkinned) {
			if (!ensureStream(vl.blendIdx)) return hitDynamicVb ? failMesh() : nullptr;
			if (bpv > 1u && !ensureStream(vl.blendWt)) return hitDynamicVb ? failMesh() : nullptr;
		}
		if (!ensureStream(vl.norm)) { if (hitDynamicVb) return failMesh(); vl.norm.stream = -1; }
		if (!ensureStream(vl.tan))  { if (hitDynamicVb) return failMesh(); vl.tan.stream  = -1; }
		if (!ensureStream(vl.uv))   { if (hitDynamicVb) return failMesh(); vl.uv.stream   = -1; }
		if (!ensureStream(vl.col))  { if (hitDynamicVb) return failMesh(); vl.col.stream  = -1; }

		// Build vertices and compute tight object-space AABB
		const UInt32 vc = data->VertCount;
		sTmpVerts.resize(vc);
		float bmin[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
		float bmax[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
		const bool hasNorm = vl.norm.stream >= 0;
		const bool hasTan  = vl.tan.stream >= 0;
		const bool hasUv   = vl.uv.stream >= 0;
		const bool hasCol  = vl.col.stream >= 0;

		for (UInt32 v = 0; v < vc; v++) {
			float pos[3] = {};
			const UInt8* pPtr = locks[vl.pos.stream].base + v * locks[vl.pos.stream].stride + vl.pos.offset;
			if (!DecodeFloatN(pPtr, vl.pos.type, 3, pos)) return nullptr;
			for (int k = 0; k < 3; k++) {
				bmin[k] = (std::min)(bmin[k], pos[k]);
				bmax[k] = (std::max)(bmax[k], pos[k]);
			}

			float uv[2] = { 0.0f, 0.0f };
			if (hasUv) {
				const UInt8* uPtr = locks[vl.uv.stream].base + v * locks[vl.uv.stream].stride + vl.uv.offset;
				if (!DecodeFloatN(uPtr, vl.uv.type, 2, uv)) { uv[0] = uv[1] = 0.0f; }
			}

			float nrm[3] = { 0.0f, 0.0f, 0.0f };
			if (hasNorm) {
				const UInt8* nPtr = locks[vl.norm.stream].base + v * locks[vl.norm.stream].stride + vl.norm.offset;
				if (!DecodeFloatN(nPtr, vl.norm.type, 3, nrm)) { nrm[0] = nrm[1] = nrm[2] = 0.0f; }
			}

			float tan[3] = { 0.0f, 0.0f, 0.0f };
			float tanOk = 0.0f;
			if (hasTan) {
				const UInt8* tPtr = locks[vl.tan.stream].base + v * locks[vl.tan.stream].stride + vl.tan.offset;
				if (DecodeFloatN(tPtr, vl.tan.type, 3, tan)) tanOk = 1.0f;
			}

			const UInt32 col = hasCol
				? DecodeColor32(locks[vl.col.stream].base + v * locks[vl.col.stream].stride + vl.col.offset, vl.col.type)
				: 0xFFFFFFFFu;

			UInt32 packedIdx = 0u;
			UInt32 packedWt  = 0u;
			if (isSkinned) {
				// Both D3DCOLOR (swizzled in shader via .zyxw) and UBYTE4 keep byte k aligned with weight k in memory
				const UInt8* biPtr = locks[vl.blendIdx.stream].base + v * locks[vl.blendIdx.stream].stride + vl.blendIdx.offset;
				UInt8 bi[4] = { biPtr[0], biPtr[1], biPtr[2], biPtr[3] };
				float bw[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				if (bpv <= 1u) {
					bw[0] = 1.0f;
				} else {
					const UInt8* bwPtr = locks[vl.blendWt.stream].base + v * locks[vl.blendWt.stream].stride + vl.blendWt.offset;
					const int readN = (std::min)(wtAvail, (int)bpv);
					if (!DecodeFloatN(bwPtr, vl.blendWt.type, readN, bw)) return nullptr;
					if (wtAvail < 4 && (int)bpv > wtAvail) {
						float explicitSum = 0.0f;
						for (int k = 0; k < wtAvail; k++) explicitSum += bw[k];
						bw[wtAvail] = (std::max)(0.0f, 1.0f - explicitSum);
					}
				}
				float wSum = 0.0f;
				for (UInt32 k = 0; k < 4u; k++) {
					bw[k] = (k < bpv && bw[k] > 0.0f) ? bw[k] : 0.0f;
					wSum += bw[k];
				}
				if (wSum > 1.0e-6f) {
					const float invW = 1.0f / wSum;
					for (UInt32 k = 0; k < 4u; k++) bw[k] *= invW;
				} else {
					bw[0] = 1.0f; bw[1] = bw[2] = bw[3] = 0.0f;
				}
				UInt32 wBytes[4] = {};
				for (UInt32 k = 0; k < 4u; k++) {
					if (bw[k] > 0.0f) {
						if ((UInt32)bi[k] >= maxBones) return nullptr;
					} else {
						bi[k] = 0u;
					}
					wBytes[k] = (UInt32)std::clamp((int)(bw[k] * 255.0f + 0.5f), 0, 255);
				}
				packedIdx = (UInt32)bi[0] | ((UInt32)bi[1] << 8u) | ((UInt32)bi[2] << 16u) | ((UInt32)bi[3] << 24u);
				packedWt  = wBytes[0] | (wBytes[1] << 8u) | (wBytes[2] << 16u) | (wBytes[3] << 24u);
			}

			GpuWorldVertex& dst = sTmpVerts[v];
			dst.posU[0]    = pos[0]; dst.posU[1]    = pos[1]; dst.posU[2]    = pos[2]; dst.posU[3]    = uv[0];
			dst.normV[0]   = nrm[0]; dst.normV[1]   = nrm[1]; dst.normV[2]   = nrm[2]; dst.normV[3]   = uv[1];
			dst.tanSign[0] = tan[0]; dst.tanSign[1] = tan[1]; dst.tanSign[2] = tan[2]; dst.tanSign[3] = tanOk;
			dst.extra[0]   = col;    dst.extra[1]   = packedIdx; dst.extra[2] = packedWt; dst.extra[3] = 0u;
		}

		// Extract and unwind indices
		D3DINDEXBUFFER_DESC ibd = {};
		if (FAILED(data->IB->GetDesc(&ibd))) return nullptr;
		const bool is32 = (ibd.Format == D3DFMT_INDEX32);
		const UInt32 elemSize = is32 ? 4u : 2u;

		void* ibBits = nullptr;
		if (FAILED(data->IB->Lock(0, 0, &ibBits, D3DLOCK_READONLY)) || !ibBits)
			return nullptr;

		auto readIdx = [&](UInt32 idxPos) -> UInt32 {
			return is32 ? ((const UInt32*)ibBits)[idxPos] : (UInt32)((const UInt16*)ibBits)[idxPos];
		};

		sTmpIndices.clear();
		bool rangeBad = false;
		const UInt32 maxIbElems = ibd.Size / elemSize;

		if (data->PrimitiveType == D3DPT_TRIANGLELIST) {
			const UInt32 needed = data->TriCount * 3u;
			if (needed > maxIbElems) rangeBad = true;
			else {
				sTmpIndices.reserve(needed);
				for (UInt32 i = 0; i < data->TriCount; i++) {
					const UInt32 a = readIdx(i * 3u + 0u);
					const UInt32 b = readIdx(i * 3u + 1u);
					const UInt32 c = readIdx(i * 3u + 2u);
					if (a >= vc || b >= vc || c >= vc) { rangeBad = true; break; }
					if (a == b || b == c || a == c) continue;
					sTmpIndices.push_back(a);
					sTmpIndices.push_back(b);
					sTmpIndices.push_back(c);
				}
			}
		} else {
			UInt32 start = 0;
			const UInt32 numStrips = data->NumArrays ? data->NumArrays : 1u;
			for (UInt32 s = 0; s < numStrips && !rangeBad; s++) {
				const UInt32 len = data->ArrayLengths ? data->ArrayLengths[s] : (data->TriCount + 2u);
				if (start + len > maxIbElems) { rangeBad = true; break; }
				for (UInt32 j = 0; j + 2u < len; j++) {
					UInt32 a = readIdx(start + j + 0u);
					UInt32 b = readIdx(start + j + 1u);
					UInt32 c = readIdx(start + j + 2u);
					if (a >= vc || b >= vc || c >= vc) { rangeBad = true; break; }
					if (a == b || b == c || a == c) continue;
					if (j & 1u) std::swap(b, c);
					sTmpIndices.push_back(a);
					sTmpIndices.push_back(b);
					sTmpIndices.push_back(c);
				}
				start += len;
			}
		}
		data->IB->Unlock();

		if (rangeBad || sTmpIndices.empty()) return nullptr;

		const UInt32 ic = (UInt32)sTmpIndices.size();
		UInt32 vOff = 0u, iOff = 0u;
		if (!sVertAlloc.Alloc(vc, vOff)) {
			sPoolHitFull = true;
			return nullptr;
		}
		if (!sIdxAlloc.Alloc(ic, iOff)) {
			sVertAlloc.Free(vOff, vc);
			sPoolHitFull = true;
			return nullptr;
		}

		ID3D9NvrExt* ext = DxvkCompute::Extension();
		const UInt32 vBytes = vc * (UINT)sizeof(GpuWorldVertex);
		const UInt32 iBytes = ic * (UINT)sizeof(UInt32);
		if (!UploadBufferChunked(ext, sVertexBuf, vOff * sizeof(GpuWorldVertex), sTmpVerts.data(), vBytes) ||
			!UploadBufferChunked(ext, sIndexBuf, iOff * sizeof(UInt32), sTmpIndices.data(), iBytes)) {
			sVertAlloc.Free(vOff, vc);
			sIdxAlloc.Free(iOff, ic);
			return nullptr;
		}

		CachedMesh cm = {};
		cm.firstIndex    = iOff;
		cm.indexCount    = ic;
		cm.vertexOffset  = vOff;
		cm.vertCount     = vc;
		cm.lastUsedFrame = sInnerFrameSeq;
		cm.bmin[0] = bmin[0]; cm.bmin[1] = bmin[1]; cm.bmin[2] = bmin[2];
		cm.bmax[0] = bmax[0]; cm.bmax[1] = bmax[1]; cm.bmax[2] = bmax[2];
		cm.hasTangent    = hasTan;

		budgetMeshes++;
		budgetBytes += vBytes + iBytes;

		auto inserted = sMeshCache.emplace(key, cm);
		Stats.cachedMeshes = (unsigned)sMeshCache.size();
		return &inserted.first->second;
	}

	bool HangsOnSkeleton(const NiGeometry* geometry) {
		const NiNode* node = geometry->m_parent;
		for (int depth = 0; node && depth < 32; ++depth, node = node->m_parent) {
			if (node->m_pcName && !_strnicmp(node->m_pcName, "Bip01", 5)) return true;
		}
		return false;
	}

	// Claims ONLY Opt (0xFC/0xFD), Lit (0x95..0xC2, 0xFB, 0xFE..0x12B except 0x102), and non-glow many-lamp (0xC3..0xD6).
	// NEVER claims light-only AD passes (0xD7..0xFA).
	bool IsClaimablePassId(UInt16 id) {
		if (id == 0xFCu || id == 0xFDu) return true;
		if (id >= 0xC3u && id <= 0xD6u) return true;
		if ((id >= 0x95u && id <= 0xC2u) || id == 0xFBu || (id >= 0xFEu && id <= 0x12Bu && id != 0x102u)) return true;
		return false;
	}

	inline bool FailPass(FallbackReason r) {
		sFallbackCount++;
		sFallbackReasons[r]++;
		return false;
	}

	bool RegisterSourceTexture(NiSourceTexture* tex, UINT& outSlot) {
		outSlot = 0;
		if (!tex) return false;
		if (sFrameTexCache.Find(tex, outSlot)) {
			sTexCacheHits++;
			return outSlot != 0u;
		}
		sTexRegCalls++;
		NiDX9TextureData* rd = tex->GetDX9RendererData();
		const HRESULT hr = (rd && rd->dTexture) ? sBindless->RegisterTexture(rd->dTexture, FALSE, &outSlot) : E_FAIL;
		if (FAILED(hr) || outSlot == 0u) {
			if (hr == D3DERR_OUTOFVIDEOMEMORY) sPoolHitFull = true;
			outSlot = 0;
			sFrameTexCache.Insert(tex, 0u);
			return false;
		}
		sFrameTexCache.Insert(tex, outSlot);
		{
			auto ins = sSourceTexSlots.try_emplace(rd->dTexture, SourceSlotEntry{ outSlot, sNowMs });
			if (!ins.second) {
				SourceSlotEntry& e = ins.first->second;
				if (e.slot != outSlot && e.slot != 0u) sOrphanSlots.push_back(e.slot); // a reused address: the old slot has no other owner
				e.slot = outSlot;
				e.lastUseMs = sNowMs;
			}
		}
		if (outSlot > sTextureSlots) {
			sTextureSlots = outSlot;
			Stats.textureSlots = sTextureSlots;
		}
		return true;
	}

	bool RegisterRawTexture(IDirect3DTexture9* tex, UINT& outSlot) {
		outSlot = 0;
		if (!tex || !sBindless) return false;
		auto it = sGrassNormalTexSlots.find(tex);
		if (it != sGrassNormalTexSlots.end()) {
			outSlot = it->second;
			return outSlot != 0u;
		}
		const HRESULT hr = sBindless->RegisterTexture(tex, FALSE, &outSlot);
		if (FAILED(hr) || outSlot == 0u) {
			outSlot = 0u;
			if (hr == D3DERR_OUTOFVIDEOMEMORY) sPoolHitFull = true;
			else sGrassNormalTexSlots.emplace(tex, 0u);
			return false;
		}
		sGrassNormalTexSlots.emplace(tex, outSlot);
		if (outSlot > sTextureSlots) {
			sTextureSlots = outSlot;
			Stats.textureSlots = sTextureSlots;
		}
		return true;
	}

	const CachedMesh* GetOrUploadGrassTemplateMesh(const NiGeometryData* gd) {
		const NiGeometryBufferData* data = gd ? gd->m_pkBuffData : nullptr;
		if (!gd || !data)
			return nullptr;
		if (data->PrimitiveType != D3DPT_TRIANGLELIST && data->PrimitiveType != D3DPT_TRIANGLESTRIP)
			return nullptr;

		const bool hasGpuVb = data->VertCount && data->TriCount && data->IB &&
			data->VBChip && data->VertexStride && data->StreamCount &&
			data->VBChip[0] && data->VBChip[0]->VB;

		ID3D9NvrExt* ext = DxvkCompute::Extension();
		auto uploadAndCache = [&](const MeshKey& key, UInt32 vc, const float bmin[3], const float bmax[3], bool hasCol, UInt32 grassInstCount) -> const CachedMesh* {
			const UInt32 ic = (UInt32)sTmpIndices.size();
			if (!vc || !ic) return nullptr;
			UInt32 vOff = 0u, iOff = 0u;
			if (!sVertAlloc.Alloc(vc, vOff)) {
				sPoolHitFull = true;
				return nullptr;
			}
			if (!sIdxAlloc.Alloc(ic, iOff)) {
				sVertAlloc.Free(vOff, vc);
				sPoolHitFull = true;
				return nullptr;
			}
			if (!UploadBufferChunked(ext, sVertexBuf, vOff * (UINT)sizeof(GpuWorldVertex), sTmpVerts.data(), vc * (UINT)sizeof(GpuWorldVertex)) ||
				!UploadBufferChunked(ext, sIndexBuf, iOff * (UINT)sizeof(UInt32), sTmpIndices.data(), ic * (UINT)sizeof(UInt32))) {
				sVertAlloc.Free(vOff, vc);
				sIdxAlloc.Free(iOff, ic);
				return nullptr;
			}
			CachedMesh cm = {};
			cm.firstIndex         = iOff;
			cm.indexCount         = ic;
			cm.vertexOffset       = vOff;
			cm.vertCount          = vc;
			cm.grassInstanceCount = grassInstCount;
			cm.lastUsedFrame      = sInnerFrameSeq;
			cm.bmin[0] = bmin[0]; cm.bmin[1] = bmin[1]; cm.bmin[2] = bmin[2];
			cm.bmax[0] = bmax[0]; cm.bmax[1] = bmax[1]; cm.bmax[2] = bmax[2];
			cm.hasTangent    = hasCol;
			cm.pinned        = true;
			auto inserted = sMeshCache.emplace(key, cm);
			Stats.cachedMeshes = (unsigned)sMeshCache.size();
			return &inserted.first->second;
		};

		if (hasGpuVb) {
			const MeshKey key = {
				data,
				data->VBChip[0]->VB,
				data->IB,
				gd->m_usVertices,
				0u,
				data->BaseVertexIndex,
				2u
			};
			auto it = sMeshCache.find(key);
			if (it != sMeshCache.end()) {
				it->second.lastUsedFrame = sInnerFrameSeq;
				return &it->second;
			}

			VertLayout vl;
			if (ExtractVertexLayout(data, vl)) {
				auto validElem = [&](const VertElem& e) -> bool {
					return e.stream >= 0 && (UInt32)e.stream < data->StreamCount && data->VBChip && data->VBChip[e.stream] && data->VBChip[e.stream]->VB;
				};
				if (validElem(vl.pos) && validElem(vl.uv1)) {
					struct StreamLock {
						IDirect3DVertexBuffer9* vb = nullptr;
						const UInt8* base = nullptr;
						UInt32 stride = 0;
						bool locked = false;
						~StreamLock() { if (locked && vb) vb->Unlock(); }
					};
					StreamLock locks[4] = {};
					const UInt32 streamCap = (std::min<UInt32>)(data->StreamCount, 4u);
					auto ensureStream = [&](const VertElem& e) -> bool {
						if (e.stream < 0) return true;
						if ((UInt32)e.stream >= streamCap || !validElem(e)) return false;
						StreamLock& sl = locks[e.stream];
						if (sl.locked) return true;
						sl.vb = data->VBChip[e.stream]->VB;
						sl.stride = data->VertexStride[e.stream];
						if (!sl.stride) return false;
						D3DVERTEXBUFFER_DESC vbd = {};
						if (FAILED(sl.vb->GetDesc(&vbd))) return false;
						const UINT startByte = data->BaseVertexIndex * sl.stride;
						const UINT lockBytes = data->VertCount * sl.stride;
						if (startByte + lockBytes > vbd.Size) return false;
						void* bits = nullptr;
						if (FAILED(sl.vb->Lock(startByte, lockBytes, &bits, D3DLOCK_READONLY)) || !bits) return false;
						sl.base = (const UInt8*)bits;
						sl.locked = true;
						return true;
					};

					if (ensureStream(vl.pos) && ensureStream(vl.uv1)) {
						if (!ensureStream(vl.norm)) vl.norm.stream = -1;
						if (!ensureStream(vl.uv))   vl.uv.stream   = -1;
						if (!ensureStream(vl.col))  vl.col.stream  = -1;

						const UInt32 totalVc = data->VertCount;
						std::vector<SInt32> oldToNew(totalVc, -1);
						sTmpVerts.clear();
						float bmin[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
						float bmax[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
						const bool hasNorm = vl.norm.stream >= 0;
						const bool hasUv   = vl.uv.stream >= 0;
						const bool hasCol  = vl.col.stream >= 0;

						bool vertOk = true;
						UInt32 maxUv1Idx = 0u;
						bool sawUv1 = false;
						for (UInt32 v = 0; v < totalVc; v++) {
							float uv1 = -1.0f;
							const UInt8* u1Ptr = locks[vl.uv1.stream].base + v * locks[vl.uv1.stream].stride + vl.uv1.offset;
							if (!DecodeFloatN(u1Ptr, vl.uv1.type, 1, &uv1)) { vertOk = false; break; }
							if (_finite(uv1) && uv1 >= 0.0f && uv1 < 256.0f) {
								const UInt32 ix = (UInt32)uv1;
								if (!sawUv1 || ix > maxUv1Idx) { maxUv1Idx = ix; sawUv1 = true; }
							}
							if (uv1 >= 0.5f) continue;

							float pos[3] = {};
							const UInt8* pPtr = locks[vl.pos.stream].base + v * locks[vl.pos.stream].stride + vl.pos.offset;
							if (!DecodeFloatN(pPtr, vl.pos.type, 3, pos)) { vertOk = false; break; }
							for (int k = 0; k < 3; k++) {
								bmin[k] = (std::min)(bmin[k], pos[k]);
								bmax[k] = (std::max)(bmax[k], pos[k]);
							}

							float uv[2] = { 0.0f, 0.0f };
							if (hasUv) {
								const UInt8* uPtr = locks[vl.uv.stream].base + v * locks[vl.uv.stream].stride + vl.uv.offset;
								if (!DecodeFloatN(uPtr, vl.uv.type, 2, uv)) { uv[0] = uv[1] = 0.0f; }
							}

							float nrm[3] = { 0.0f, 0.0f, 1.0f };
							if (hasNorm) {
								const UInt8* nPtr = locks[vl.norm.stream].base + v * locks[vl.norm.stream].stride + vl.norm.offset;
								if (!DecodeFloatN(nPtr, vl.norm.type, 3, nrm)) { nrm[0] = nrm[1] = 0.0f; nrm[2] = 1.0f; }
							}

							const UInt32 col = hasCol
								? DecodeColor32(locks[vl.col.stream].base + v * locks[vl.col.stream].stride + vl.col.offset, vl.col.type)
								: 0xFFFFFFFFu;

							oldToNew[v] = (SInt32)sTmpVerts.size();
							GpuWorldVertex dst = {};
							dst.posU[0]   = pos[0]; dst.posU[1]   = pos[1]; dst.posU[2]   = pos[2]; dst.posU[3]   = uv[0];
							dst.normV[0]  = nrm[0]; dst.normV[1]  = nrm[1]; dst.normV[2]  = nrm[2]; dst.normV[3]  = uv[1];
							dst.extra[0]  = col;
							sTmpVerts.push_back(dst);
						}

						const UInt32 vc = (UInt32)sTmpVerts.size();
						D3DINDEXBUFFER_DESC ibd = {};
						void* ibBits = nullptr;
						if (vertOk && vc > 0 && SUCCEEDED(data->IB->GetDesc(&ibd)) &&
							SUCCEEDED(data->IB->Lock(0, 0, &ibBits, D3DLOCK_READONLY)) && ibBits) {
							const bool is32 = (ibd.Format == D3DFMT_INDEX32);
							const UInt32 elemSize = is32 ? 4u : 2u;
							auto readIdx = [&](UInt32 idxPos) -> UInt32 {
								return is32 ? ((const UInt32*)ibBits)[idxPos] : (UInt32)((const UInt16*)ibBits)[idxPos];
							};

							sTmpIndices.clear();
							bool rangeBad = false;
							const UInt32 maxIbElems = ibd.Size / elemSize;
							auto emitTri = [&](UInt32 a, UInt32 b, UInt32 c) {
								if (a >= totalVc || b >= totalVc || c >= totalVc) { rangeBad = true; return; }
								if (a == b || b == c || a == c) return;
								const SInt32 na = oldToNew[a], nb = oldToNew[b], nc = oldToNew[c];
								if (na >= 0 && nb >= 0 && nc >= 0) {
									sTmpIndices.push_back((UInt32)na);
									sTmpIndices.push_back((UInt32)nb);
									sTmpIndices.push_back((UInt32)nc);
								}
							};

							if (data->PrimitiveType == D3DPT_TRIANGLELIST) {
								const UInt32 needed = data->TriCount * 3u;
								if (needed > maxIbElems) rangeBad = true;
								else {
									for (UInt32 i = 0; i < data->TriCount && !rangeBad; i++)
										emitTri(readIdx(i * 3u + 0u), readIdx(i * 3u + 1u), readIdx(i * 3u + 2u));
								}
							} else {
								UInt32 start = 0;
								const UInt32 numStrips = data->NumArrays ? data->NumArrays : 1u;
								for (UInt32 s = 0; s < numStrips && !rangeBad; s++) {
									const UInt32 len = data->ArrayLengths ? data->ArrayLengths[s] : (data->TriCount + 2u);
									if (start + len > maxIbElems) { rangeBad = true; break; }
									for (UInt32 j = 0; j + 2u < len && !rangeBad; j++) {
										UInt32 a = readIdx(start + j + 0u);
										UInt32 b = readIdx(start + j + 1u);
										UInt32 c = readIdx(start + j + 2u);
										if (j & 1u) std::swap(b, c);
										emitTri(a, b, c);
									}
									start += len;
								}
							}
							data->IB->Unlock();

							if (!rangeBad && !sTmpIndices.empty()) {
								const UInt32 grassInstCount = sawUv1 ? (maxUv1Idx + 1u) : (vc > 0u ? (totalVc / vc) : 0u);
								return uploadAndCache(key, vc, bmin, bmax, hasCol, grassInstCount);
							}
						}
					}
				}
			}
		}

		// CPU-array fallback when D3D9 VBChip isn't packed yet
		if (!gd->m_pkVertex || gd->m_usVertices < 3u || !data->IndexArray || data->IndexCount < 3u)
			return nullptr;

		const MeshKey cpuKey = { data, nullptr, nullptr, gd->m_usVertices, 0u, 0u, 3u };
		auto cpuIt = sMeshCache.find(cpuKey);
		if (cpuIt != sMeshCache.end()) {
			cpuIt->second.lastUsedFrame = sInnerFrameSeq;
			return &cpuIt->second;
		}

		const UInt32 total = gd->m_usVertices;
		const UInt32 uvSets = gd->m_usDataFlags & 0x3Fu;
		UInt32 vpm = 0u;
		if (gd->m_pkTexture && uvSets >= 2u) {
			const NiPoint2* uv1 = gd->m_pkTexture + total;
			while (vpm < total && uv1[vpm].x < 0.5f) vpm++;
		}
		if (vpm < 3u || vpm >= total) {
			vpm = 0u;
			const UInt32 maxN = (std::min<UInt32>)(228u, total / 3u);
			for (UInt32 N = maxN; N >= 2u; N--) {
				if (total % N != 0u) continue;
				const UInt32 k = total / N;
				if (memcmp(gd->m_pkVertex, gd->m_pkVertex + k, k * sizeof(NiPoint3)) == 0 &&
					memcmp(gd->m_pkVertex, gd->m_pkVertex + (N - 1u) * k, k * sizeof(NiPoint3)) == 0) {
					vpm = k;
					break;
				}
			}
			if (vpm == 0u) vpm = total;
		}
		if (vpm < 3u || vpm > total) return nullptr;

		sTmpVerts.clear();
		sTmpVerts.reserve(vpm);
		float bmin[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
		float bmax[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
		const bool hasNorm = gd->m_pkNormal != nullptr;
		const bool hasUv   = gd->m_pkTexture != nullptr && uvSets >= 1u;
		const bool hasCol  = gd->m_pkColor != nullptr;
		auto to8 = [](float v) -> UInt32 {
			if (v <= 0.0f) return 0u;
			if (v >= 1.0f) return 255u;
			return (UInt32)(v * 255.0f + 0.5f);
		};

		for (UInt32 v = 0; v < vpm; v++) {
			const NiPoint3& p = gd->m_pkVertex[v];
			bmin[0] = (std::min)(bmin[0], p.x); bmin[1] = (std::min)(bmin[1], p.y); bmin[2] = (std::min)(bmin[2], p.z);
			bmax[0] = (std::max)(bmax[0], p.x); bmax[1] = (std::max)(bmax[1], p.y); bmax[2] = (std::max)(bmax[2], p.z);

			const NiPoint3 n = hasNorm ? gd->m_pkNormal[v] : NiPoint3(0.0f, 0.0f, 1.0f);
			const float u0 = hasUv ? gd->m_pkTexture[v].x : 0.0f;
			const float v0 = hasUv ? gd->m_pkTexture[v].y : 0.0f;
			UInt32 col = 0xFFFFFFFFu;
			if (hasCol) {
				const NiColorAlpha& c = gd->m_pkColor[v];
				col = (to8(c.a) << 24u) | (to8(c.r) << 16u) | (to8(c.g) << 8u) | to8(c.b);
			}

			GpuWorldVertex dst = {};
			dst.posU[0]  = p.x; dst.posU[1]  = p.y; dst.posU[2]  = p.z; dst.posU[3]  = u0;
			dst.normV[0] = n.x; dst.normV[1] = n.y; dst.normV[2] = n.z; dst.normV[3] = v0;
			dst.extra[0] = col;
			sTmpVerts.push_back(dst);
		}

		sTmpIndices.clear();
		const UInt16* ia = data->IndexArray;
		const UInt32 icTotal = data->IndexCount;
		auto emitCpuTri = [&](UInt32 a, UInt32 b, UInt32 c) {
			if (a < vpm && b < vpm && c < vpm && a != b && b != c && a != c) {
				sTmpIndices.push_back(a);
				sTmpIndices.push_back(b);
				sTmpIndices.push_back(c);
			}
		};

		if (data->PrimitiveType == D3DPT_TRIANGLELIST) {
			const UInt32 tris = (std::min)(data->TriCount, icTotal / 3u);
			for (UInt32 i = 0; i < tris; i++)
				emitCpuTri(ia[i * 3u + 0u], ia[i * 3u + 1u], ia[i * 3u + 2u]);
		} else {
			UInt32 start = 0;
			const UInt32 numStrips = data->NumArrays ? data->NumArrays : 1u;
			for (UInt32 s = 0; s < numStrips && start < icTotal; s++) {
				const UInt32 len = data->ArrayLengths ? (UInt32)data->ArrayLengths[s] : (data->TriCount + 2u);
				if (start + len > icTotal) break;
				for (UInt32 j = 0; j + 2u < len; j++) {
					UInt32 a = ia[start + j + 0u];
					UInt32 b = ia[start + j + 1u];
					UInt32 c = ia[start + j + 2u];
					if (j & 1u) std::swap(b, c);
					emitCpuTri(a, b, c);
				}
				start += len;
			}
		}

		if (sTmpIndices.empty()) return nullptr;
		UInt32 cpuInstCount = (vpm > 0u) ? (total / vpm) : 0u;
		if (gd->m_pkTexture && uvSets >= 2u) {
			const NiPoint2* uv1 = gd->m_pkTexture + total;
			UInt32 maxCpuIx = 0u;
			bool sawCpu = false;
			for (UInt32 v = 0u; v < total; v++) {
				const float u = uv1[v].x;
				if (_finite(u) && u >= 0.0f && u < 256.0f) {
					const UInt32 ix = (UInt32)u;
					if (!sawCpu || ix > maxCpuIx) { maxCpuIx = ix; sawCpu = true; }
				}
			}
			if (sawCpu) cpuInstCount = maxCpuIx + 1u;
		}
		return uploadAndCache(cpuKey, vpm, bmin, bmax, hasCol, cpuInstCount);
	}

	inline void RecordSkipFlagBits(UInt32 mask, UInt32 bits[32]) {
		while (mask) {
			unsigned long idx = 0;
			_BitScanForward(&idx, mask);
			bits[idx]++;
			mask &= mask - 1u;
		}
	}

	struct SkinnedPrep {
		const NiSkinPartition::Partition* parts[16] = {};
		const CachedMesh* meshes[16] = {};
		float bmin[16][3] = {};
		float bmax[16][3] = {};
		UInt32 partCount = 0u;
		UInt32 totalBones = 0u;
		bool unrenderable = false;
	};

	bool PrepareSkinnedPartitions(const NiSkinInstance* skin, const double camOrigin[3], bool computeBounds, SkinnedPrep& out) {
		out = {};
		const NiSkinData* sd = skin->SkinData;
		const NiSkinPartition* parts = skin->SkinPartition;
		if (!sd || !sd->BoneData || !skin->BoneObjects || !skin->Bones || skin->Bones > 512u || skin->Bones > sd->Bones ||
			!parts || !parts->Partitions || !parts->PartitionsCount || parts->PartitionsCount > 16u) {
			return false;
		}
		const BSDismemberSkinInstance* dism = skin->IsKindOf<BSDismemberSkinInstance>() ? (const BSDismemberSkinInstance*)skin : nullptr;
		if (dism && !dism->IsRenderable) {
			out.unrenderable = true;
			return false;
		}

		for (UInt32 p = 0; p < parts->PartitionsCount; p++) {
			if (dism && dism->partitions && p < dism->partitionNumber && !dism->partitions[p].Enabled) continue;
			const NiSkinPartition::Partition* part = &parts->Partitions[p];
			if (!part->BuffData || !part->pBones || !part->Bones || part->Bones > 256u || part->BonesPerVertex > 4u)
				return false;
			out.parts[out.partCount++] = part;
			out.totalBones += part->Bones;
		}
		if (out.partCount == 0u) return false;

		sTmpSkinBones.assign((size_t)skin->Bones * 12u, 0.0f);
		UInt8 boneBuilt[512] = {};
		for (UInt32 i = 0; i < out.partCount; i++) {
			const NiSkinPartition::Partition* part = out.parts[i];
			float bmin[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
			float bmax[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
			for (UInt32 b = 0; b < part->Bones; b++) {
				const UInt16 gb = part->pBones[b];
				if (gb >= skin->Bones) return false;
				const NiAVObject* bone = skin->BoneObjects[gb];
				if (!SkinBones::Live(bone)) return false;

				const NiTransform& a = bone->m_worldTransform;
				if (!std::isfinite(a.pos.x) || !std::isfinite(a.pos.y) || !std::isfinite(a.pos.z) || !std::isfinite(a.scale))
					return false;

				if (!boneBuilt[gb]) {
					boneBuilt[gb] = 1u;
					const NiTransform& sb = sd->BoneData[gb].SkinToBone;
					const float scB = a.scale * sb.scale;
					float* m = &sTmpSkinBones[(size_t)gb * 12u];
					for (int r = 0; r < 3; r++) {
						for (int c = 0; c < 3; c++) {
							m[r * 4 + c] = scB * (a.rot.data[r][0] * sb.rot.data[0][c] +
								a.rot.data[r][1] * sb.rot.data[1][c] +
								a.rot.data[r][2] * sb.rot.data[2][c]);
						}
						const double ap = r == 0 ? a.pos.x : (r == 1 ? a.pos.y : a.pos.z);
						const double off = a.rot.data[r][0] * sb.pos.x + a.rot.data[r][1] * sb.pos.y + a.rot.data[r][2] * sb.pos.z;
						m[r * 4 + 3] = (float)(ap + (double)a.scale * off - camOrigin[r]);
					}
					for (int k = 0; k < 12; k++) {
						if (!std::isfinite(m[k])) return false;
					}
				}

				if (computeBounds) {
					const NiBound& bnd = sd->BoneData[gb].Bound;
					const float cx = (float)((double)a.pos.x + (double)a.scale * (a.rot.data[0][0] * bnd.Center.x + a.rot.data[0][1] * bnd.Center.y + a.rot.data[0][2] * bnd.Center.z) - camOrigin[0]);
					const float cy = (float)((double)a.pos.y + (double)a.scale * (a.rot.data[1][0] * bnd.Center.x + a.rot.data[1][1] * bnd.Center.y + a.rot.data[1][2] * bnd.Center.z) - camOrigin[1]);
					const float cz = (float)((double)a.pos.z + (double)a.scale * (a.rot.data[2][0] * bnd.Center.x + a.rot.data[2][1] * bnd.Center.y + a.rot.data[2][2] * bnd.Center.z) - camOrigin[2]);
					const float rad = fabsf(a.scale) * (bnd.Radius > 0.0f ? bnd.Radius : 8.0f) + 2.0f;
					bmin[0] = (std::min)(bmin[0], cx - rad); bmax[0] = (std::max)(bmax[0], cx + rad);
					bmin[1] = (std::min)(bmin[1], cy - rad); bmax[1] = (std::max)(bmax[1], cy + rad);
					bmin[2] = (std::min)(bmin[2], cz - rad); bmax[2] = (std::max)(bmax[2], cz + rad);
				}
			}
			if (computeBounds) {
				if (!std::isfinite(bmin[0]) || !std::isfinite(bmin[1]) || !std::isfinite(bmin[2]) ||
					!std::isfinite(bmax[0]) || !std::isfinite(bmax[1]) || !std::isfinite(bmax[2]) ||
					!(bmin[0] < bmax[0] && bmin[1] < bmax[1] && bmin[2] < bmax[2])) return false;
				out.bmin[i][0] = bmin[0]; out.bmin[i][1] = bmin[1]; out.bmin[i][2] = bmin[2];
				out.bmax[i][0] = bmax[0]; out.bmax[i][1] = bmax[1]; out.bmax[i][2] = bmax[2];
			}
		}
		return true;
	}

	UInt32 SafeResolveGeometryRefFid(const NiGeometry* g) {
		__try {
			const NiAVObject* cur = (const NiAVObject*)g;
			for (int depth = 0; cur && depth < 16; depth++) {
				if (depth > 0 && (uintptr_t)cur > 0x10000u && const_cast<NiAVObject*>(cur)->IsFadeNode()) {
					const TESObjectREFR* r = *(const TESObjectREFR* const*)((const UInt8*)cur + 0xCC);
					if (r && (uintptr_t)r > 0x10000u && r->refID != 0u) return r->refID;
				}
				cur = (const NiAVObject*)cur->m_parent;
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {}
		return 0u;
	}

	const char* SafeControllerRttiName(const NiTimeController* ctrl) {
		__try {
			if (!ctrl || (uintptr_t)ctrl <= 0x10000u) return "?";
			const NiRTTI* r = ((const NiObject*)ctrl)->GetRTTI();
			if (r && r->name) return r->name;
		} __except (EXCEPTION_EXECUTE_HANDLER) {}
		return "?";
	}

	bool TryClaimPass(const UInt8* pass, UInt16 passId, UInt32& budgetMeshes, UInt32& budgetBytes, const bool isExterior) {
		if (!pass || !pass[7]) return FailPass(FbNotFirstPass); // require first-pass
		const UInt8* geometryPtr = *(const UInt8* const*)pass;
		if (!geometryPtr) return FailPass(FbNotFirstPass);

		const UInt32 vt = *(const UInt32*)geometryPtr;
		if (vt != kVtblTriShape && vt != kVtblTriStrips) return FailPass(FbGeomType);

		NiGeometry* g = (NiGeometry*)geometryPtr;
		NiSkinInstance* skin = g->skinInstance;
		const bool isSkinned = (skin != nullptr);

		const NiGeometryData* gd = g->geomData;
		const UInt32 dvt = gd ? *(const UInt32*)gd : 0u;
		if (dvt != kVtblTriShapeData && dvt != kVtblTriStripsData) return FailPass(FbGeomType);

		// UNOFFICIAL 2026-12-17: geometry with an attached NiTimeController (e.g. NiGeomMorpherController on billowing
		// tents/flags, or UV/morph controllers) animates its vertices or properties outside GpuDrivenWorld's static mesh cache.
		// Leave it on D3D9 so main rendering and D3D9 shadow passes (flashlight/sun/cube) stay in lockstep every frame.
		if (g->m_controller != nullptr) {
			static UInt32 sLoggedCtrlSkips = 0u;
			if (sLoggedCtrlSkips < 12u) {
				sLoggedCtrlSkips++;
				Logger::Log("GPU DRIVEN WORLD skipController: '%s' ctrl=%s dirty=0x%04X skinned=%u",
					g->m_pcName ? g->m_pcName : "?", SafeControllerRttiName(g->m_controller),
					(unsigned)gd->m_usDirtyFlags, isSkinned ? 1u : 0u);
			}
			return FailPass(FbMesh);
		}

		const UInt8* prop = (const UInt8*)g->propertyState.m_spShadeProperty;
		if (!prop || *(const UInt32*)prop != kVtblPPLighting || !g->shader || *(const UInt32*)g->shader != kVtblShadowLight) {
			static UInt32 sLoggedShaderSamples = 0;
			if (sLoggedShaderSamples < 12u) {
				sLoggedShaderSamples++;
				Logger::Log("GPU DRIVEN WORLD shaderSample: '%s' pass=0x%X prop=0x%08X shader=0x%08X",
					g->m_pcName ? g->m_pcName : "?", (unsigned)passId,
					prop ? *(const UInt32*)prop : 0u,
					g->shader ? *(const UInt32*)g->shader : 0u);
			}
			return FailPass(FbShaderProp);
		}

		const BSShaderPPLightingProperty* pp = (const BSShaderPPLightingProperty*)prop;
		GeoClaimCacheEntry& ce = sGeoClaimCache[g];
		const UInt16 dirtyRev = (UInt16)(gd->m_usDirtyFlags & 0x0FFFu);
		if (ce.gd != gd || ce.shade != prop || ce.shader != g->shader || ce.isSkinned != isSkinned) {
			ce = {};
			ce.gd = gd;
			ce.shade = prop;
			ce.shader = g->shader;
			ce.isSkinned = isSkinned;
			ce.lastDirtyRev = dirtyRev;
		} else if (dirtyRev != ce.lastDirtyRev) {
			ce.lastDirtyRev = dirtyRev;
			if (!ce.dynamicVerts) {
				ce.dynamicVerts = true;
				static UInt32 sLoggedDirtySkips = 0u;
				if (sLoggedDirtySkips < 12u) {
					sLoggedDirtySkips++;
					Logger::Log("GPU DRIVEN WORLD skipDirtyVerts: '%s' dirty=0x%04X skinned=%u",
						g->m_pcName ? g->m_pcName : "?", (unsigned)gd->m_usDirtyFlags, isSkinned ? 1u : 0u);
				}
			}
		}
		if (ce.dynamicVerts) return FailPass(FbMesh);
		UInt32 outerRefFid = 0u;
		if (isExterior && !isSkinned && OuterRingLod::HasRenderableData()) {
			if (!ce.hasOuterRef) {
				ce.outerRefFid = SafeResolveGeometryRefFid(g);
				ce.hasOuterRef = true;
			}
			outerRefFid = ce.outerRefFid;
		}
		const bool outerCovered = (outerRefFid != 0u) && OuterRingLod::IsRefCoveredByOuter(outerRefFid);
		if (pp->fAlpha < 0.999f || (!outerCovered && pp->fFadeAlpha < 0.01f) || pp->fDepthBias != 0.0f) return FailPass(FbAlphaBias);

		const NiAlphaProperty* alpha = g->propertyState.m_spAlphaProperty;
		if (alpha && (alpha->flags & NiAlphaProperty::ALPHA_BLEND_MASK)) return FailPass(FbAlphaBias);
		if (alpha && (alpha->flags & NiAlphaProperty::TEST_ENABLE_MASK)) {
			const UInt16 func = (UInt16)((alpha->flags >> 10) & 7u);
			if (func != 4u && func != 6u) return FailPass(FbAlphaBias);
		}

		const UInt32 fl0 = pp->ulFlags[0];
		const UInt32 fl1 = pp->ulFlags[1];
		if ((fl0 & 0x80000000u) == 0u || (fl1 & 0x00000001u) == 0u) return FailPass(FbZState); // require ZBuffer_Test & ZBuffer_Write

		constexpr UInt32 kSpecialEnv = (1u << BSSP_EYE_ENVIRONMENT_MAPPING) | (1u << BSSP_WINDOW_ENVIRONMENT_MAPPING);
		constexpr UInt32 kParallax = BSShaderProperty::Parallax_Shader | BSShaderProperty::Parallax_Occlusion;
		constexpr UInt32 kDecal = (1u << BSSP_DECAL) | (1u << BSSP_DYNAMIC_DECAL);
		constexpr UInt32 kOtherSkipFlags0 =
			BSShaderProperty::Model_Space_Normals | BSShaderProperty::FaceGen | BSShaderProperty::Hair | BSShaderProperty::Landscape | BSShaderProperty::Tree_Billboard |
			0x00000002u | 0x00000008u | 0x00080000u |
			(1u << BSSP_REFRACTION) | (1u << BSSP_FIRE_REFRACTION);
		if (fl0 & kSpecialEnv) return FailPass(FbEnvMap);
		if (fl0 & kParallax)   return FailPass(FbParallax);
		if (fl0 & kDecal)      return FailPass(FbDecal);
		const UInt32 otherSkip0 = isSkinned ? (kOtherSkipFlags0 & ~0x00000002u) : kOtherSkipFlags0;
		if (fl0 & otherSkip0) {
			const UInt32 hit0 = fl0 & otherSkip0;
			RecordSkipFlagBits(hit0, sSkipFl0Bits);
			static UInt32 sLoggedFl0Samples = 0;
			if ((hit0 & 0x00080000u) && sLoggedFl0Samples < 8u) {
				sLoggedFl0Samples++;
				NiSourceTexture** const* t = pp->ppTextures;
				Logger::Log("GPU DRIVEN WORLD flagSample: '%s' pass=0x%X fl0=0x%08X fl1=0x%08X tex=[%d,%d,%d,%d,%d,%d]",
					g->m_pcName ? g->m_pcName : "?", (unsigned)passId, (unsigned)fl0, (unsigned)fl1,
					(t[0] && *t[0]) ? 1 : 0, (t[1] && *t[1]) ? 1 : 0, (t[2] && *t[2]) ? 1 : 0,
					(t[3] && *t[3]) ? 1 : 0, (t[4] && *t[4]) ? 1 : 0, (t[5] && *t[5]) ? 1 : 0);
			}
			return FailPass(FbOtherFlags);
		}

		constexpr UInt32 kSkipFlags1 = 0x00000002u | 0x00000004u | 0x00000040u | 0x00100000u;
		if (fl1 & kSkipFlags1) {
			RecordSkipFlagBits(fl1 & kSkipFlags1, sSkipFl1Bits);
			return FailPass(FbOtherFlags);
		}

		const bool isEnvMapped = (fl0 & (1u << BSSP_ENVIRONMENT_MAPPING)) != 0u;

		// Allow diffuse tex[0], normal tex[1], glow tex[2], and (when env-mapped) cube tex[4] + _m mask tex[5]
		NiSourceTexture** const* tex = pp->ppTextures;
		if (!tex[0] || !*tex[0]) {
			static UInt32 sLoggedNoTex0Samples = 0;
			if (sLoggedNoTex0Samples < 6u) {
				sLoggedNoTex0Samples++;
				Logger::Log("GPU DRIVEN WORLD shaderSample(noTex0): '%s' pass=0x%X fl0=0x%08X fl1=0x%08X",
					g->m_pcName ? g->m_pcName : "?", (unsigned)passId, (unsigned)fl0, (unsigned)fl1);
			}
			return FailPass(FbShaderProp);
		}
		if ((tex[3] && *tex[3]) || (!isEnvMapped && ((tex[4] && *tex[4]) || (tex[5] && *tex[5])))) return FailPass(FbMultiTex);

		NiSourceTexture* diffuseTex = *tex[0];
		NiSourceTexture* rawNormTex = (tex[1] && *tex[1]) ? *tex[1] : nullptr;
		NiSourceTexture* rawGlowTex = (tex[2] && *tex[2]) ? *tex[2] : nullptr;
		if (!isSkinned && !(fl0 & BSShaderProperty::Landscape) && TheRenderManager && TheRenderManager->device) {
			TextureOffload::ObserveWorldTexture(TheRenderManager->device, diffuseTex);
			if (rawNormTex) TextureOffload::ObserveWorldTexture(TheRenderManager->device, rawNormTex);
			if (rawGlowTex) TextureOffload::ObserveWorldTexture(TheRenderManager->device, rawGlowTex);
		}
		bool hangsOnSkeleton = false;
		MaterialInfo matInfo = {};
		if (ce.hasMatInfo && ce.diff == diffuseTex) {
			hangsOnSkeleton = ce.hangsOnSkeleton;
			matInfo = ce.matInfo;
		} else {
			hangsOnSkeleton = HangsOnSkeleton(g);
			if (QueryMaterialOf) {
				QueryMaterialOf(g, diffuseTex, hangsOnSkeleton, matInfo);
			} else {
				if (SkipMaterialOf && SkipMaterialOf(g, diffuseTex)) matInfo.skip = true;
				if (hangsOnSkeleton || isSkinned) matInfo.skip = true;
			}
			if (!(matInfo.skip && matInfo.skipSub == 1u)) {
				ce.diff = diffuseTex;
				ce.hangsOnSkeleton = hangsOnSkeleton;
				ce.matInfo = matInfo;
				ce.hasMatInfo = true;
			}
		}
		if (matInfo.skip) {
			if (matInfo.skipSub < 7u) sSkipMatSub[matInfo.skipSub]++;
			return FailPass(FbSkipMaterial);
		}

		if (sInstances.size() >= kMaxInstances) return FailPass(FbCapOrMark);

		// Validate skinning data & bone transforms BEFORE registering/uploading meshes or marking
		SkinnedPrep skinPrep;
		if (isSkinned) {
			if (!PrepareSkinnedPartitions(skin, sCamOrigin, true, skinPrep)) return FailPass(FbSkinned);
			if (sInstances.size() + skinPrep.partCount > kMaxInstances) return FailPass(FbCapOrMark);
			if ((sBones.size() / 12u) + skinPrep.totalBones > kMaxBones) return FailPass(FbCapOrMark);
		}

		UINT diffSlot = 0;
		if (!RegisterSourceTexture(diffuseTex, diffSlot)) return FailPass(FbTexReg);

		UINT normSlot = 0;
		NiSourceTexture* normTex = (tex[1] && *tex[1])
			? *tex[1]
			: *(NiSourceTexture* const*)((fl0 & 0x80u) ? kDefaultNormalGloss : kDefaultNormalMap);
		if (normTex) RegisterSourceTexture(normTex, normSlot);

		UINT glowSlot = 0;
		if (tex[2] && *tex[2]) {
			if (!RegisterSourceTexture(*tex[2], glowSlot)) return FailPass(FbTexReg);
		}

		const bool hasRmaos = (matInfo.rmaosTex != nullptr);
		const bool useEnvMap = !hasRmaos && isEnvMapped && matInfo.envLive;
		UINT envMaskSlot = 0;
		if (hasRmaos) {
			if (!RegisterRawTexture(matInfo.rmaosTex, envMaskSlot)) return FailPass(FbTexReg);
		} else if (useEnvMap && tex[5] && *tex[5]) {
			RegisterSourceTexture(*tex[5], envMaskSlot);
		}

		const CachedMesh* rigidMesh = nullptr;
		if (!isSkinned) {
			rigidMesh = GetOrUploadMesh(gd->m_pkBuffData, false, 0u, 0u, budgetMeshes, budgetBytes);
			if (!rigidMesh) return FailPass(FbMesh);
		} else {
			for (UInt32 i = 0; i < skinPrep.partCount; i++) {
				const NiSkinPartition::Partition* part = skinPrep.parts[i];
				skinPrep.meshes[i] = GetOrUploadMesh(part->BuffData, true, part->Bones, part->BonesPerVertex ? part->BonesPerVertex : 4u, budgetMeshes, budgetBytes);
				if (!skinPrep.meshes[i]) return FailPass(FbMesh);
			}
		}

		const NiTransform& xf = g->m_worldTransform;
		const float sc = xf.scale;
		const auto& r = xf.rot.data;
		const float det =
			r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) -
			r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
			r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);

		const NiStencilProperty* stencil = (const NiStencilProperty*)g->propertyState.m_spStencilProperty;
		const bool drawCw = stencil && stencil->GetDrawMode() == NiStencilProperty::DRAW_CW;
		const bool flippedWinding = isSkinned ? drawCw : (((det * sc) < 0.0f) != drawCw);
		const bool twoSided = (stencil && stencil->GetDrawMode() == NiStencilProperty::DRAW_BOTH) || ((fl1 & 0x10u) != 0u) || flippedWinding;
		const bool alphaTest = alpha && (alpha->flags & NiAlphaProperty::TEST_ENABLE_MASK) != 0u;
		const float alphaRef = alphaTest ? (float)alpha->alphaTestRef / 255.0f : 0.0f;

		const auto* rpv = (const PointShadowForward::RenderPassView*)pass;
		const bool hasDirLight = (passId != 0xCAu && passId != 0xD1u) &&
			rpv->numLights > 0u && rpv->lights && rpv->lights[0] && !rpv->lights[0]->bPointLight;
		const bool hasSun = isExterior || (DeferredSun::Live && hasDirLight);
		const bool isSpecular = (fl0 & BSShaderProperty::Specular) != 0u;
		const bool ruleReflective = matInfo.hasRule && matInfo.ruleReflective;

		const UInt32 clampNi = *(const UInt32*)(prop + 0xD8);
		const bool clampU = (clampNi & 2u) == 0u;
		const bool clampV = (clampNi & 1u) == 0u;
		const bool hasVColor = (fl1 & BSShaderProperty::Vertex_Colors) != 0u;
		const bool noHighlight = CapturedNormals::NoHighlightFlag && CapturedNormals::PtCodesCompiled && !isSpecular && !isEnvMapped && !hasRmaos && !ruleReflective;

		UInt32 baseFlags = 0u;
		if (twoSided)    baseFlags |= kFlagTwoSided;
		if (alphaTest)   baseFlags |= kFlagAlphaTest;
		if (isSpecular)  baseFlags |= kFlagSpecular;
		if (hasSun)      baseFlags |= kFlagHasSun;
		if (clampU)      baseFlags |= kFlagClampU;
		if (clampV)      baseFlags |= kFlagClampV;
		if (noHighlight) baseFlags |= kFlagNoHighlight;
		if (hasVColor)   baseFlags |= kFlagHasVColor;
		if (isExterior)  baseFlags |= kFlagIsExterior;
		if (useEnvMap)   baseFlags |= kFlagEnvMapped;
		if (glowSlot)    baseFlags |= kFlagHasGlow;
		baseFlags |= ((UInt32)(matInfo.matClass & 0xFu) << 8u);

		GpuWorldInstance inst = {};
		inst.bmin[3] = alphaRef;
		inst.bmax[3] = outerCovered ? 1.0f : std::clamp(pp->fFadeAlpha, 0.0f, 1.0f);

		inst.tex[0] = diffSlot;
		inst.tex[1] = normSlot;
		inst.tex[2] = glowSlot;
		inst.tex[3] = envMaskSlot;

		inst.matParams[0] = matInfo.roughMin;
		if (hasRmaos) {
			inst.matParams[1] = (matInfo.hasRule && matInfo.metal <= 0.0f) ? -1.0f : 0.0f;
		} else {
			inst.matParams[1] = useEnvMap ? (std::clamp(pp->fEnvMapScale, 0.0f, 4.0f) * matInfo.envAmount) : matInfo.metal;
		}

		const float rmaosPacked = hasRmaos
			? -(1.0f + std::clamp(matInfo.rmaosAoStrength, 0.0f, 4.0f) + (matInfo.rmaosMetalFromMap ? 8.0f : 0.0f))
			: (useEnvMap ? matInfo.envNoMask : 0.04f);

		const NiMaterialProperty* mat = (const NiMaterialProperty*)g->propertyState.m_spMaterialProperty;
		const float baseShine = std::clamp(mat ? mat->fShine : 10.0f, 2.0f, 2048.0f);
		const float packedShine = matInfo.replaceAuthored ? -baseShine : baseShine;
		if (mat) {
			inst.matParams[2]  = mat->emit.r * mat->fEmitMult;
			inst.matParams[3]  = mat->emit.g * mat->fEmitMult;
			inst.matParams2[0] = mat->emit.b * mat->fEmitMult;
			inst.matParams2[1] = rmaosPacked;
			inst.matParams2[2] = packedShine;
		} else {
			inst.matParams2[1] = rmaosPacked;
			inst.matParams2[2] = packedShine;
		}
		inst.matParams2[3] = matInfo.roughMax;

		// Mark claimed object in DeferredRenderer right before committing instance so no early return leaves it marked
		if (!DeferredRenderer::Marked(g, true)) return FailPass(FbCapOrMark);
		if (DeferredRenderer::PlainOf)
			*DeferredRenderer::PlainOf = !isSpecular && !DeferredRenderer::SheenCompiled();
		if (!isSkinned && hangsOnSkeleton && NoteRigidMotionOf)
			NoteRigidMotionOf(g);
		if (isSkinned && NoteSkinnedMotionOf)
			NoteSkinnedMotionOf(g, sTmpSkinBones.data(), skin->Bones);

		if (!isSkinned) {
			inst.row0[0] = xf.rot.data[0][0] * sc; inst.row0[1] = xf.rot.data[0][1] * sc; inst.row0[2] = xf.rot.data[0][2] * sc;
			inst.row0[3] = (float)((double)xf.pos.x - sCamOrigin[0]);
			inst.row1[0] = xf.rot.data[1][0] * sc; inst.row1[1] = xf.rot.data[1][1] * sc; inst.row1[2] = xf.rot.data[1][2] * sc;
			inst.row1[3] = (float)((double)xf.pos.y - sCamOrigin[1]);
			inst.row2[0] = xf.rot.data[2][0] * sc; inst.row2[1] = xf.rot.data[2][1] * sc; inst.row2[2] = xf.rot.data[2][2] * sc;
			inst.row2[3] = (float)((double)xf.pos.z - sCamOrigin[2]);

			inst.bmin[0] = rigidMesh->bmin[0]; inst.bmin[1] = rigidMesh->bmin[1]; inst.bmin[2] = rigidMesh->bmin[2];
			inst.bmax[0] = rigidMesh->bmax[0]; inst.bmax[1] = rigidMesh->bmax[1]; inst.bmax[2] = rigidMesh->bmax[2];

			inst.geom[0] = rigidMesh->firstIndex;
			inst.geom[1] = rigidMesh->indexCount;
			inst.geom[2] = rigidMesh->vertexOffset;
			inst.geom[3] = baseFlags | (rigidMesh->hasTangent ? kFlagHasTangent : 0u);
			sInstances.push_back(inst);
		} else {
			inst.row0[0] = 1.0f; inst.row1[1] = 1.0f; inst.row2[2] = 1.0f;
			for (UInt32 i = 0; i < skinPrep.partCount; i++) {
				const NiSkinPartition::Partition* part = skinPrep.parts[i];
				const CachedMesh* pm = skinPrep.meshes[i];
				const UInt32 boneOffset = (UInt32)(sBones.size() / 12u);
				for (UInt32 b = 0; b < part->Bones; b++) {
					const float* srcM = &sTmpSkinBones[(size_t)part->pBones[b] * 12u];
					sBones.insert(sBones.end(), srcM, srcM + 12);
				}
				inst.bmin[0] = skinPrep.bmin[i][0]; inst.bmin[1] = skinPrep.bmin[i][1]; inst.bmin[2] = skinPrep.bmin[i][2];
				inst.bmax[0] = skinPrep.bmax[i][0]; inst.bmax[1] = skinPrep.bmax[i][1]; inst.bmax[2] = skinPrep.bmax[i][2];
				inst.geom[0] = pm->firstIndex;
				inst.geom[1] = pm->indexCount;
				inst.geom[2] = pm->vertexOffset;
				inst.geom[3] = baseFlags | (pm->hasTangent ? kFlagHasTangent : 0u) | kFlagSkinned | ((boneOffset & 0x7FFFu) << 17u);
				sInstances.push_back(inst);
			}
			sSkinnedClaimed++;
			sSkinnedParts += skinPrep.partCount;
		}

		sClaimedPasses.Insert(pass);
		sClaimedCount++;
		if (hasSun) sHasSunClaimed = true;
		if (outerCovered) OuterRingLod::NotifyNearRefDrawn(outerRefFid);
		return true;
	}

	void BuildCameraRelVP(const NiCamera* cam, const D3DXMATRIX& proj, D3DXMATRIX& out) {
		const NiMatrix33& axes = cam->m_worldTransform.rot;
		D3DXMATRIX view;
		D3DXMatrixIdentity(&view);
		// View columns: side, up, fwd (matching RenderManager::SetupSceneCamera, zero translation -> camera-relative input)
		for (int r = 0; r < 3; r++) {
			view.m[r][0] = axes.data[r][2]; // side
			view.m[r][1] = axes.data[r][1]; // up
			view.m[r][2] = axes.data[r][0]; // fwd
		}
		D3DXMatrixMultiply(&out, &view, &proj);
	}

	void NormalizePlane(const float in[4], float out[4]) {
		const float len = sqrtf(in[0] * in[0] + in[1] * in[1] + in[2] * in[2]);
		const float inv = len > 1e-8f ? 1.0f / len : 0.0f;
		out[0] = in[0] * inv; out[1] = in[1] * inv; out[2] = in[2] * inv; out[3] = in[3] * inv;
	}

	void ComputePyramid(UINT rectW, UINT rectH, Occlusion::MipLayout out[kHizLevels], UINT& totalElems) {
		UINT w = (std::max)(1u, (rectW + 7u) / 8u);
		UINT h = (std::max)(1u, (rectH + 7u) / 8u);
		UINT off = 0u;
		for (UINT k = 0; k < kHizLevels; k++) {
			out[k] = { off, w, h };
			off += w * h;
			w = (std::max)(1u, (w + 1u) / 2u);
			h = (std::max)(1u, (h + 1u) / 2u);
		}
		totalElems = off;
	}

	void FormatFallbackReasons(const unsigned reasons[FbReasonCount], char* buf, size_t bufSize) {
		if (!buf || !bufSize) return;
		buf[0] = '\0';
		int pos = 0;
		for (unsigned i = 0; i < FbReasonCount && pos < (int)bufSize - 24; i++) {
			if (reasons[i]) {
				pos += sprintf_s(buf + pos, bufSize - (size_t)pos, "%s%s=%u", pos ? " " : "", FallbackReasonNames[i], reasons[i]);
			}
		}
	}

	void FormatFlagBits(const unsigned fl0Bits[32], const unsigned fl1Bits[32], char* buf, size_t bufSize) {
		if (!buf || !bufSize) return;
		buf[0] = '\0';
		int pos = 0;
		auto appendGroup = [&](const char* name, const unsigned bits[32]) {
			bool any = false;
			for (int b = 0; b < 32; b++) if (bits[b]) { any = true; break; }
			if (!any || pos >= (int)bufSize - 24) return;
			pos += sprintf_s(buf + pos, bufSize - (size_t)pos, " %s[", name);
			bool first = true;
			for (int b = 0; b < 32 && pos < (int)bufSize - 24; b++) {
				if (bits[b]) {
					pos += sprintf_s(buf + pos, bufSize - (size_t)pos, "%s0x%X=%u", first ? "" : " ", 1u << b, bits[b]);
					first = false;
				}
			}
			if (pos < (int)bufSize - 2) pos += sprintf_s(buf + pos, bufSize - (size_t)pos, "]");
		};
		appendGroup("fl0", fl0Bits);
		appendGroup("fl1", fl1Bits);
	}

	void PollReadback() {
		if (!sReadback) return;
		const int oldest = (int)((sFrameCounter + 1u) & 3u);
		if (!sRbPending[oldest] || !sStatsRb[oldest]) return;

		UInt32 counts[kStatsBytes / 4] = {};
		if (sReadback->TryReadback(sStatsRb[oldest], 0, kStatsBytes, counts) == S_OK) {
			sRbPending[oldest] = false;
			Stats.pass1Back     = counts[0] + counts[8];
			Stats.pass1TwoSided = counts[1] + counts[9];
			Stats.pass2Back     = counts[3] + counts[10];
			Stats.pass2TwoSided = counts[4] + counts[11];
			Stats.frustumCulled = counts[5];
			Stats.hizOccluded   = counts[6];
			// UNOFFICIAL 2026-12-09: counts[7] = draws the cull dropped because a bucket was full (kMaxInstances each). The outer
			// ring now holds up to 262144 objects on big cards, so say once if a frame ever hits that cap.
			static bool loggedDrawCap = false;
			if (counts[7] && !loggedDrawCap) {
				loggedDrawCap = true;
				Logger::Log("UNOFFICIAL GpuDrivenWorld: a draw bucket was full: %u visible objects not drawn in one frame (cap %u per bucket; logged once)", counts[7], kMaxInstances);
			}
		}
	}

	bool UploadGrassFrameAndBatches(bool forceFrameUpload = false) {
		if (!sGrassActive || sGrassBatches.empty() || !sGrassReady) return false;
		if (!forceFrameUpload && sGrassUploadedThisFrame) return true;
		if (!TheRenderManager || !TheShaderManager || !TheShaderManager->Shaders.Grass || !WorldSceneGraph || !WorldSceneGraph->camera)
			return false;

		ID3D9NvrExt* ext = DxvkCompute::Extension();
		if (!ext) return false;

		const UINT batchCount = (UINT)sGrassBatches.size();
		const bool reversed = TheRenderManager->IsReversedDepth();
		NiCamera* cam = WorldSceneGraph->camera;
		const GrassShaders* grass = TheShaderManager->Shaders.Grass;
		const PBRShaders* pbr = TheShaderManager->Shaders.PBR;
		const SkyShaders* sky = TheShaderManager->Shaders.Sky;
		const SandstormEffect* sandstorm = TheShaderManager->Effects.Sandstorm;

		D3DXMATRIX camRelVP;
		BuildCameraRelVP(cam, NiDX9Renderer::GetSingleton()->projMatrix, camRelVP);

		GpuGrassFrame frame = {};
		for (int c = 0; c < 4; c++) {
			frame.vpRows[c][0] = camRelVP.m[0][c];
			frame.vpRows[c][1] = camRelVP.m[1][c];
			frame.vpRows[c][2] = camRelVP.m[2][c];
			frame.vpRows[c][3] = camRelVP.m[3][c];
		}

		const float pL[4]  = { frame.vpRows[3][0] + frame.vpRows[0][0], frame.vpRows[3][1] + frame.vpRows[0][1], frame.vpRows[3][2] + frame.vpRows[0][2], frame.vpRows[3][3] + frame.vpRows[0][3] };
		const float pR[4]  = { frame.vpRows[3][0] - frame.vpRows[0][0], frame.vpRows[3][1] - frame.vpRows[0][1], frame.vpRows[3][2] - frame.vpRows[0][2], frame.vpRows[3][3] - frame.vpRows[0][3] };
		const float pB[4]  = { frame.vpRows[3][0] + frame.vpRows[1][0], frame.vpRows[3][1] + frame.vpRows[1][1], frame.vpRows[3][2] + frame.vpRows[1][2], frame.vpRows[3][3] + frame.vpRows[1][3] };
		const float pT[4]  = { frame.vpRows[3][0] - frame.vpRows[1][0], frame.vpRows[3][1] - frame.vpRows[1][1], frame.vpRows[3][2] - frame.vpRows[1][2], frame.vpRows[3][3] - frame.vpRows[1][3] };
		const float pZ0[4] = { frame.vpRows[2][0], frame.vpRows[2][1], frame.vpRows[2][2], frame.vpRows[2][3] };
		const float pZ1[4] = { frame.vpRows[3][0] - frame.vpRows[2][0], frame.vpRows[3][1] - frame.vpRows[2][1], frame.vpRows[3][2] - frame.vpRows[2][2], frame.vpRows[3][3] - frame.vpRows[2][3] };
		NormalizePlane(pL, frame.frustumPlanes[0]);
		NormalizePlane(pR, frame.frustumPlanes[1]);
		NormalizePlane(pB, frame.frustumPlanes[2]);
		NormalizePlane(pT, frame.frustumPlanes[3]);
		NormalizePlane(reversed ? pZ1 : pZ0, frame.frustumPlanes[4]);
		NormalizePlane(reversed ? pZ0 : pZ1, frame.frustumPlanes[5]);

		frame.camPos[0] = (float)sCamOrigin[0];
		frame.camPos[1] = (float)sCamOrigin[1];
		frame.camPos[2] = (float)sCamOrigin[2];
		frame.camPos[3] = (float)batchCount;

		const float* c4 = (const float*)0x01200550;
		frame.windData[0] = c4[0]; frame.windData[1] = c4[1]; frame.windData[2] = c4[2]; frame.windData[3] = c4[3];
		if (GrassWind::On) {
			frame.windLanes[0] = GrassWind::Lanes[0];
			frame.windLanes[1] = GrassWind::Lanes[1];
			frame.windLanes[2] = GrassWind::Lanes[2];
			frame.windLanes[3] = GrassWind::Lanes[3];
		}
		frame.grassPairing[0] = 1.0f;
		frame.grassPairing[1] = sandstorm ? sandstorm->GrassStorm[0] : 0.0f;
		frame.grassPairing[2] = GrassWind::On ? GrassWind::ClockNow : (sandstorm ? sandstorm->GrassStorm[1] : 0.0f);
		frame.grassPairing[3] = 0.0f;

		frame.alphaParam[0] = 0.4f;
		frame.alphaParam[1] = 0.0f;
		frame.alphaParam[2] = (sIniGrassStart && sIniGrassStart->fValue > 0.0f) ? sIniGrassStart->fValue : sGrassFadeStart;
		frame.alphaParam[3] = (std::max)((sIniGrassRange && sIniGrassRange->fValue > 0.0f) ? sIniGrassRange->fValue : sGrassFadeRange, 1.0f);

		frame.bendData[0] = grass->Constants.Bend.x;
		frame.bendData[1] = grass->Constants.Bend.y;
		frame.bendData[2] = grass->Constants.Bend.z;
		frame.bendData[3] = grass->Constants.Bend.w;

		frame.translucency[0] = pbr ? pbr->Constants.Translucency.x : 0.0f;
		frame.translucency[1] = pbr ? (std::max)(pbr->Constants.Translucency.y, 1.0e-4f) : 1.0f;
		frame.translucency[2] = pbr ? pbr->Constants.Translucency.z : 0.0f;
		frame.translucency[3] = grass->BendPush;

		const D3DXVECTOR4& sd = TheShaderManager->ShaderConst.SunDir;
		const float sLen = sqrtf(sd.x * sd.x + sd.y * sd.y + sd.z * sd.z);
		if (sLen > 1.0e-6f) {
			frame.sunDir[0] = sd.x / sLen;
			frame.sunDir[1] = sd.y / sLen;
			frame.sunDir[2] = sd.z / sLen;
		} else {
			frame.sunDir[0] = 0.0f;
			frame.sunDir[1] = 0.0f;
			frame.sunDir[2] = 1.0f;
		}
		frame.sunDir[3] = sGrassAddlX;

		const D3DXVECTOR4& sunCol = TheShaderManager->ShaderConst.sunColor;
		frame.sunColor[0] = sunCol.x;
		frame.sunColor[1] = sunCol.y;
		frame.sunColor[2] = sunCol.z;
		frame.sunColor[3] = (grass->Constants.Scale.w >= 2.0f) ? 1.0f : 0.0f;

		const float gamma = (std::max)(LinearScene::Gamma, 1.0f);
		const float invGamma = 1.0f / gamma;
		const D3DXVECTOR4& sunAmb = TheShaderManager->ShaderConst.sunAmbient;
		frame.ambientColor[0] = sunAmb.x;
		frame.ambientColor[1] = sunAmb.y;
		frame.ambientColor[2] = sunAmb.z;
		frame.ambientColor[3] = gamma;

		float fogCols[4] = {};
		const bool fogOn = DeferredFog::Params(fogCols);
		const D3DXVECTOR4& fogDist = TheShaderManager->ShaderConst.fogData;
		frame.fogColor[0]  = fogCols[0]; frame.fogColor[1] = fogCols[1]; frame.fogColor[2] = fogCols[2];
		frame.fogColor[3]  = fogOn ? 1.0f : 0.0f;
		frame.fogParams[0] = fogDist.x;
		frame.fogParams[1] = 1.0f / (std::max)(fogDist.y - fogDist.x, 1.0e-3f);
		frame.fogParams[2] = (std::max)(fogDist.w, 1.0e-4f);
		frame.fogParams[3] = invGamma;

		frame.brightness[0] = grass->Constants.Brightness.x;
		frame.brightness[1] = grass->Constants.Brightness.y;
		frame.brightness[2] = grass->Constants.Brightness.z;
		frame.brightness[3] = grass->Constants.Brightness.w;

		frame.pbrMisc[0] = LinearScene::Linear ? 1.0f : 0.0f;
		frame.pbrMisc[1] = (pbr && pbr->Constants.Data.z > 0.0f) ? pbr->Constants.Data.z : 1.0f;
		frame.pbrMisc[2] = (pbr && pbr->Constants.Data.w > 0.0f) ? pbr->Constants.Data.w : 1.0f;
		frame.pbrMisc[3] = pbr ? pbr->Constants.LinearScales.z : 0.0f;

		frame.materialParams[0] = grass->NormalMaps.Enabled ? grass->NormalMaps.Strength : 0.0f;
		frame.materialParams[1] = grass->Specular.Enabled ? grass->Specular.Strength : 0.0f;
		frame.materialParams[2] = grass->Specular.Glossiness;
		frame.materialParams[3] = grass->Interaction.Debug ? 1.0f : 0.0f;

		frame.extraParams[0] = pbr ? pbr->Constants.Linear.z : 1.0f;
		const TAAEffect* taa = TheShaderManager ? TheShaderManager->Effects.TAA : nullptr;
		frame.extraParams[1] = taa ? (std::clamp)(taa->WorldMipBias(), -3.0f, 0.0f) : 0.0f;
		frame.extraParams[2] = AlphaHash::Live ? 1.0f : 0.0f;
		frame.extraParams[3] = (taa && taa->IsJitterActive())
			? (5.588238f * (float)(TheFrameRateManager ? (TheFrameRateManager->FrameNumber % 64u) : (AlphaHash::Frame % 64u)))
			: 0.0f;
		frame.alphaHash[0] = AlphaHash::Constant.x;
		frame.alphaHash[1] = AlphaHash::Constant.y;
		frame.alphaHash[2] = AlphaHash::Constant.z;
		frame.alphaHash[3] = AlphaHash::Constant.w;

		if (sky) {
			for (int i = 0; i < 9; i++) {
				frame.skySH[i][0] = sky->Constants.IrradianceObjects[i].x;
				frame.skySH[i][1] = sky->Constants.IrradianceObjects[i].y;
				frame.skySH[i][2] = sky->Constants.IrradianceObjects[i].z;
				frame.skySH[i][3] = sky->Constants.IrradianceObjects[i].w;
			}
		}

		const int lampCount = (int)(std::min)(grass->Constants.LightData.x, 8.0f);
		auto linChan = [&](float v) -> float {
			return (gamma > 1.0f) ? powf((std::max)(v, 0.0f), gamma) : v;
		};
		const float lightScale = frame.pbrMisc[1];
		const float ambScale   = frame.pbrMisc[2];
		frame.linSunBase[0] = linChan(sunCol.x * lightScale);
		frame.linSunBase[1] = linChan(sunCol.y * lightScale);
		frame.linSunBase[2] = linChan(sunCol.z * lightScale);
		const float sunLumBase = 0.2126f * frame.linSunBase[0] + 0.7152f * frame.linSunBase[1] + 0.0722f * frame.linSunBase[2];
		frame.linSunBase[3] = sunLumBase;
		if (sunLumBase > 1.0e-8f) {
			frame.fdHue[0] = frame.linSunBase[0] / sunLumBase;
			frame.fdHue[1] = frame.linSunBase[1] / sunLumBase;
			frame.fdHue[2] = frame.linSunBase[2] / sunLumBase;
			const float bbHi = frame.fdHue[0] * frame.fdHue[0] + frame.fdHue[1] * frame.fdHue[1] + frame.fdHue[2] * frame.fdHue[2];
			frame.fdHue[3] = (bbHi > 1.0e-12f) ? (1.0f / bbHi) : 0.0f;
		}
		frame.linAmbBase[0] = linChan(sunAmb.x * ambScale);
		frame.linAmbBase[1] = linChan(sunAmb.y * ambScale);
		frame.linAmbBase[2] = linChan(sunAmb.z * ambScale);
		frame.linAmbBase[3] = exp2f(frame.extraParams[1]);

		frame.lightData[0] = grass->Constants.LightData.x;
		frame.lightData[1] = grass->Constants.LightData.y;
		frame.lightData[2] = grass->Constants.LightData.z;
		frame.lightData[3] = (float)DebugMode;
		for (int i = 0; i < lampCount; i++) {
			frame.lampPos[i][0]   = grass->LightPosition[i].x;
			frame.lampPos[i][1]   = grass->LightPosition[i].y;
			frame.lampPos[i][2]   = grass->LightPosition[i].z;
			frame.lampPos[i][3]   = grass->LightPosition[i].w;
			frame.lampColor[i][0] = linChan(grass->LightColor[i].x * lightScale);
			frame.lampColor[i][1] = linChan(grass->LightColor[i].y * lightScale);
			frame.lampColor[i][2] = linChan(grass->LightColor[i].z * lightScale);
			frame.lampColor[i][3] = grass->LightColor[i].w;
		}

		frame.hizFwd[3] = cam->Frustum.Near;

		frame.limits[0] = kMaxGrassVisPerBucket;
		frame.limits[1] = batchCount;
		frame.limits[2] = reversed ? 1u : 0u;
		frame.limits[3] = 0u;

		if (!UploadBufferChunked(ext, sGrassFrameBuf, 0, &frame, (UINT)sizeof(frame)) ||
			(!sGrassUploadedThisFrame && !UploadBufferChunked(ext, sGrassBatchBuf, 0, sGrassBatches.data(), batchCount * (UINT)sizeof(GpuGrassBatch)))) {
			return false;
		}
		sGrassUploadedThisFrame = true;
		return true;
	}

} // namespace

// UNOFFICIAL 2026-12-08: return the slots of source textures GpuDrivenWorld has not drawn for kSlotIdleMs, and orphaned
// slots. Runs at the start of a BeginFrame, after the frame cache is cleared and before any slot is looked up, so no slot
// number freed here is held anywhere (instances are rebuilt every frame; the claim cache holds no slots). A slot shared with
// the grass normal-map table (the fork gives one image one slot) or with another live entry is kept.
static void SweepIdleSourceSlots() {
	if (!sAssetExt || (UInt32)(sNowMs - sLastSlotSweepMs) < kSlotSweepEveryMs) return;
	sLastSlotSweepMs = sNowMs;
	if (sOrphanSlots.empty() && sSourceTexSlots.empty()) return;
	std::unordered_map<UINT, UInt32> inUse; // slot -> live owners
	inUse.reserve(sSourceTexSlots.size() + sGrassNormalTexSlots.size());
	for (const auto& kv : sSourceTexSlots) if (kv.second.slot) inUse[kv.second.slot]++;
	for (const auto& kv : sGrassNormalTexSlots) if (kv.second) inUse[kv.second] += 1000u; // never returned from here
	size_t done = 0u;
	while (!sOrphanSlots.empty() && done < kSlotSweepMax) {
		const UINT slot = sOrphanSlots.back();
		sOrphanSlots.pop_back();
		if (inUse.count(slot)) continue; // re-issued to a live texture since: not ours to free
		sAssetExt->UnregisterBindlessSlot(slot);
		done++;
	}
	for (auto it = sSourceTexSlots.begin(); it != sSourceTexSlots.end() && done < kSlotSweepMax; ) {
		const SourceSlotEntry e = it->second;
		if ((UInt32)(sNowMs - e.lastUseMs) < kSlotIdleMs) { ++it; continue; }
		auto u = inUse.find(e.slot);
		const bool shared = e.slot && u != inUse.end() && u->second > 1u;
		it = sSourceTexSlots.erase(it);
		if (e.slot && u != inUse.end()) u->second--;
		if (!e.slot || shared) continue;
		sAssetExt->UnregisterBindlessSlot(e.slot);
		done++;
	}
	if (done) {
		sSlotsReturned += (UInt32)done;
		sFrameTexCache.Clear();
		static UInt32 sLoggedSweeps = 0u;
		if (sLoggedSweeps < 4u || (sLoggedSweeps % 100u) == 0u)
			Logger::Log("UNOFFICIAL GpuDrivenWorld: returned %u idle texture slots (%u in all; %u still held)",
				(unsigned)done, sSlotsReturned, (unsigned)sSourceTexSlots.size());
		sLoggedSweeps++;
	}
}

void BeginFrame(IDirect3DDevice9* dev, void* accumulator, UInt32 first, UInt32 last, SInt32 group, bool world) {
	Active = false;
	sInstances.clear();
	if (sInstances.capacity() < 2048u) sInstances.reserve(2048u);
	sBones.clear();
	sClaimedPasses.Clear();
	sFrameTexCache.Clear();
	sNowMs = (UInt32)GetTickCount64();
	SweepIdleSourceSlots();	// UNOFFICIAL 2026-12-08: idle texture slots back to the fork
	sClaimedCount = 0;
	sHasSunClaimed = false;
	sSkinnedClaimed = 0;
	sSkinnedParts = 0;
	sFallbackCount = 0;
	std::memset(sFallbackReasons, 0, sizeof(sFallbackReasons));
	std::memset(sSkipMatSub, 0, sizeof(sSkipMatSub));
	std::memset(sSkipFl0Bits, 0, sizeof(sSkipFl0Bits));
	std::memset(sSkipFl1Bits, 0, sizeof(sSkipFl1Bits));
	sTexRegCalls = 0;
	sTexCacheHits = 0;

	if (world && first == 1u && last == 0x25Bu && group < 0) {
		sGrassActive = false;
		sGrassAllClaimed = false;
		sGrassUploadedThisFrame = false;
		sGrassBatches.clear();
		sGrassBatchDistSq.clear();
		sGrassInitCmds.clear();
		sGrassBackBatches = 0;
		sGrassTwoBatches = 0;
		sGrassMaxBatchTufts = 0;
		sGrassClaimed = 0;
		sGrassTufts = 0;
		sGrassFallback = 0;
		sGrassMs = 0.0f;
		sClaimedGrassPasses.Clear();
		Stats.grassClaimed = 0;
		Stats.grassTufts = 0;
		Stats.grassFallback = 0;
		Stats.grassMs = 0.0f;
	}

	RefreshSettings();
	sListReady = false;
	TwoPass = sTwoPass;
	DebugMode = sDebugMode;
	Stats.active = false;
	Stats.skinnedClaimed = 0;
	Stats.skinnedParts = 0;
	std::memset(Stats.fallbackReasons, 0, sizeof(Stats.fallbackReasons));
	std::memset(Stats.skipFl0Bits, 0, sizeof(Stats.skipFl0Bits));
	std::memset(Stats.skipFl1Bits, 0, sizeof(Stats.skipFl1Bits));
	Stats.texRegCalls = 0;
	Stats.texCacheHits = 0;
	Stats.beginMs = 0.0f;
	Stats.renderMs = 0.0f;

	if (!sWanted || !world || first != 1u || last != 0x25Bu || group >= 0) return;
	if (!dev || !accumulator || !TheRenderManager || !TheShaderManager) return;
	if (!DeferredRenderer::Live || !DeferredRenderer::GBufferV2()) return;
	if (OnePassDepth::Mode != 0) return;
	if (!CapturedNormals::Live || !CapturedNormals::AlbedoDrawSurface() ||
		!CapturedNormals::MaterialDrawSurface() || !CapturedNormals::DrawSurface()) return;

	const bool isExterior = TheShaderManager->GameState.isExterior;
	if (isExterior && !DeferredRenderer::SunRuns()) return;
	if (!WorldSceneGraph || !WorldSceneGraph->camera) return;

	const UInt8* acc = (const UInt8*)accumulator;
	if (*(const UInt32*)(acc + 0x19C) != 0u || acc[0x164] || acc[0x165]) return;

	if (!EnsureInitialized()) return;
	sListReady = true;

	if (sQpcInvMs == 0.0) {
		LARGE_INTEGER freq;
		QueryPerformanceFrequency(&freq);
		sQpcInvMs = freq.QuadPart > 0 ? (1000.0 / (double)freq.QuadPart) : 0.0;
	}
	LARGE_INTEGER t0;
	QueryPerformanceCounter(&t0);

	sInnerFrameSeq++;
	DrainRetiredInnerSpans();
	const bool poolWasFull = sPoolHitFull;	// UNOFFICIAL 2026-12-08: the block below clears it; the reset check further down needs it
	{
		const UInt32 activeVerts = (sVertAlloc.used > sRetiredVerts) ? (sVertAlloc.used - sRetiredVerts) : 0u;
		const UInt32 activeIdx   = (sIdxAlloc.used > sRetiredIndices) ? (sIdxAlloc.used - sRetiredIndices) : 0u;
		if (activeVerts > (kMaxVertices * 85u) / 100u || activeIdx > (kMaxIndices * 85u) / 100u || sPoolHitFull) {
			EvictStaleInnerMeshes(120u, kMaxVertices / 5u, kMaxIndices / 5u);
			const UInt32 remVerts = (sVertAlloc.used > sRetiredVerts) ? (sVertAlloc.used - sRetiredVerts) : 0u;
			const UInt32 remIdx   = (sIdxAlloc.used > sRetiredIndices) ? (sIdxAlloc.used - sRetiredIndices) : 0u;
			if ((kMaxVertices - remVerts) < kMaxVertices / 10u || (kMaxIndices - remIdx) < kMaxIndices / 10u) {
				EvictStaleInnerMeshes(12u, kMaxVertices / 5u, kMaxIndices / 5u);
			}
			sPoolHitFull = false;
		}
	}

	// Log previous cell summary & recycle/reset mega-pools across transitions or bindless exhaustion
	TESObjectCELL* cell = Player ? Player->parentCell : nullptr;
	const uint32_t curOuterGen = OuterRingLod::GetShadowGeneration();
	if (sGeoClaimCacheRev != sSettingsRev || sGeoClaimCacheOuterGen != curOuterGen ||
	    (sInnerFrameSeq % 60u) == 0u || cell != sLastCell || sGeoClaimCache.size() > 8192u) {
		sGeoClaimCache.clear();
		sGeoClaimCacheRev = sSettingsRev;
		sGeoClaimCacheOuterGen = curOuterGen;
	}
	if (cell != sLastCell) {
		if (sLastCellStats.claimed > 0u || sLastCellStats.fallbackPasses > 0u) {
			char fbBuf[256], flBuf[256];
			FormatFallbackReasons(sLastCellStats.fallbackReasons, fbBuf, sizeof(fbBuf));
			FormatFlagBits(sLastCellStats.skipFl0Bits, sLastCellStats.skipFl1Bits, flBuf, sizeof(flBuf));
			Logger::Log("GPU DRIVEN WORLD (cell): claimed=%u skinned=%u(%u) grass=%u(t=%u fb=%u) meshes=%u texSlots=%u texReg=%u hit=%u begin=%.2fms fallback=%u [%s]%s",
				sLastCellStats.claimed, sLastCellStats.skinnedClaimed, sLastCellStats.skinnedParts,
				sLastCellStats.grassClaimed, sLastCellStats.grassTufts, sLastCellStats.grassFallback,
				sLastCellStats.cachedMeshes, sLastCellStats.textureSlots,
				sLastCellStats.texRegCalls, sLastCellStats.texCacheHits, sLastCellStats.beginMs,
				sLastCellStats.fallbackPasses, fbBuf, flBuf);
		}
		const bool wsChanged = sLastCell && cell &&
			(cell->worldSpace != sLastWorldSpace || cell->IsInterior() != sLastInterior);
		if (wsChanged || sTextureSlots > 6000u) {
			if (wsChanged) OuterRingLod::OnWorldSpaceChanging(cell ? cell->worldSpace : nullptr);
			ResetPools();
		} else if (sGrassTuftCursor > (kMaxGrassTufts * 80u) / 100u) {
			ResetGrassTuftPool();
		}
		sLastCell = cell;
		sLastWorldSpace = cell ? cell->worldSpace : nullptr;
		sLastInterior = cell ? cell->IsInterior() : false;
	}
	sFramesSinceReset++;
	if ((sTextureSlots > 7000u ||
	    (poolWasFull && ((kMaxVertices - sVertAlloc.used) < kMaxVertices / 20u || (kMaxIndices - sIdxAlloc.used) < kMaxIndices / 20u))) &&
	    sFramesSinceReset >= 240u) {
		ResetPools();
	}
	if (sGrassTuftCursor > (kMaxGrassTufts * 85u) / 100u) {
		ResetGrassTuftPool();
	}
	sPoolHitFull = false;

	const NiPoint3& camPos = WorldSceneGraph->camera->m_worldTransform.pos;
	sCamOrigin[0] = camPos.x;
	sCamOrigin[1] = camPos.y;
	sCamOrigin[2] = camPos.z;

	UInt32 budgetMeshes = 0;
	UInt32 budgetBytes  = 0;

	const UInt32 count = *(const UInt32*)(acc + 0x18C);
	for (UInt32 r = 0; r < count && r < 2u; r++) {
		UInt8* renderer = *(UInt8* const*)(acc + 0x174 + 4u * r);
		if (!renderer) continue;
		PassSort::PassIdNode* list = (PassSort::PassIdNode*)(renderer + 0x2C);
		if (!list->next && !list->id) continue;
		for (PassSort::PassIdNode* p = list; p; p = p->next) {
			if (!IsClaimablePassId(p->id)) continue;
			UInt32 index = 0;
			if (!(UInt8)ThisCall(0x00853130, renderer + 0x0C, (UInt32)p->id, &index)) continue;
			UInt8* grp = *(UInt8**)(renderer + 8) + index * 0x68u;
			for (unsigned b = 0; b < 5u; b++) {
				for (UInt32* node = *(UInt32**)(grp + b * 0x14u + 4u); node; node = (UInt32*)node[0]) {
					const UInt8* pass = (const UInt8*)node[2];
					if (!pass) continue;
					TryClaimPass(pass, p->id, budgetMeshes, budgetBytes, isExterior);
				}
			}
		}
	}

	// Claim vanilla grass card passes (0x25C..0x287) cached on previous frames
	const GrassShaders* grass = TheShaderManager->Shaders.Grass;
	if (isExterior && sGrassReady && sGrassFadeStart > 0.0f && grass && grass->Enabled &&
		!sGpuGrassWanted && !NewGrass::S.Enabled && !RtPathTrace::Replacing()) {
		if (sGrassBatches.capacity() < 512u) sGrassBatches.reserve(512u);
		const float pixelsPerUnit = 0.5f * (float)TheRenderManager->height * TheRenderManager->projMatrix._22;
		for (UInt32 r = 0; r < count && r < 2u; r++) {
			UInt8* renderer = *(UInt8* const*)(acc + 0x174 + 4u * r);
			if (!renderer) continue;
			PassSort::PassIdNode* list = (PassSort::PassIdNode*)(renderer + 0x2C);
			if (!list->next && !list->id) continue;
			for (PassSort::PassIdNode* p = list; p; p = p->next) {
				if (p->id < 0x25Cu || p->id > 0x287u) continue;
				UInt32 index = 0;
				if (!(UInt8)ThisCall(0x00853130, renderer + 0x0C, (UInt32)p->id, &index)) continue;
				UInt8* grp = *(UInt8**)(renderer + 8) + index * 0x68u;
				for (unsigned b = 0; b < 5u; b++) {
					for (UInt32* node = *(UInt32**)(grp + b * 0x14u + 4u); node; node = (UInt32*)node[0]) {
						const UInt8* pass = (const UInt8*)node[2];
						if (!pass) continue;
						NiGeometry* g = *(NiGeometry* const*)pass;
						if (!g || !g->geomData || !g->geomData->m_pkBuffData) { sGrassFallback++; continue; }
						const NiGeometryData* gd = g->geomData;
						const NiGeometryBufferData* bd = gd->m_pkBuffData;
						NiShadeProperty* shade = (NiShadeProperty*)g->GetProperty(NiProperty::kType_Shade);
						if (!shade || shade->m_eShaderType != NiShadeProperty::kProp_TallGrass) { sGrassFallback++; continue; }
						NiSourceTexture* diffTex = *(NiSourceTexture* const*)((const UInt8*)shade + 0x84);

						auto it = sGrassPatchCache.find(g);
						if (it == sGrassPatchCache.end()) { sGrassFallback++; continue; }
						const CachedGrassPatch& patch = it->second;
						if (patch.geomData != gd || patch.buffData != bd ||
							patch.vertCount != gd->m_usVertices || patch.diffuseTex != diffTex) {
							static bool sLoggedGrassInv = false;
							if (!sLoggedGrassInv) {
								sLoggedGrassInv = true;
								Logger::Log("UNOFFICIAL GpuDrivenWorld: grass patch invalidated (gd=%d bd=%d vc=%d tex=%d)",
									patch.geomData != gd ? 1 : 0, patch.buffData != bd ? 1 : 0,
									patch.vertCount != gd->m_usVertices ? 1 : 0, patch.diffuseTex != diffTex ? 1 : 0);
							}
							sGrassPatchCache.erase(it);
							sGrassFallback++;
							continue;
						}
						if (sGrassBatches.size() >= kMaxGrassBatches || sGrassTufts + patch.tuftCount > 2u * kMaxGrassVisPerBucket) { sGrassFallback++; continue; }

						UINT diffSlot = 0u;
						if (diffTex && !RegisterSourceTexture(diffTex, diffSlot)) { sGrassFallback++; continue; }
						UINT normSlot = 0u;
						if (grass->NormalMaps.Enabled && patch.normalTex)
							RegisterRawTexture(patch.normalTex, normSlot);

						float lodX = 0.0f, lodY = 0.0f;
						if (grass->LOD.Enabled) {
							const float detail = 1.0f + grass->LOD.DetailStrength * (std::min)((float)gd->m_usVertices / grass->LOD.DetailVertices, 1.0f);
							lodX = (std::max)(gd->m_kBound.Radius, 0.0f) * pixelsPerUnit / grass->LOD.FadePixels;
							lodY = grass->LOD.MinPixels * detail / grass->LOD.FadePixels;
						}

						GpuGrassBatch batch = {};
						batch.scaleMask[0]   = patch.scaleMask[0];
						batch.scaleMask[1]   = patch.scaleMask[1];
						batch.scaleMask[2]   = patch.scaleMask[2];
						batch.scaleMask[3]   = patch.tuftBoundRadius;
						batch.lodBatch[0]    = lodX;
						batch.lodBatch[1]    = lodY;
						batch.lodBatch[2]    = patch.isStatic ? 1.0f : 0.0f;
						batch.lodBatch[3]    = patch.alphaRef;
						batch.geom[0]        = patch.firstIndex;
						batch.geom[1]        = patch.indexCount;
						batch.geom[2]        = patch.vertexOffset;
						batch.geom[3]        = (UInt32)(patch.variant & 3u) | (patch.twoSided ? 4u : 0u) | (patch.hasVColor ? 8u : 0u);
						batch.texAndTufts[0] = diffSlot;
						batch.texAndTufts[1] = normSlot;
						batch.texAndTufts[2] = patch.tuftOffset;
						batch.texAndTufts[3] = patch.tuftCount;

						const float dcx = patch.center[0] - (float)sCamOrigin[0];
						const float dcy = patch.center[1] - (float)sCamOrigin[1];
						const float dcz = patch.center[2] - (float)sCamOrigin[2];
						sGrassBatches.push_back(batch);
						sGrassBatchDistSq.push_back(dcx * dcx + dcy * dcy + dcz * dcz);
						sClaimedGrassPasses.Insert(pass);
						sGrassClaimed++;
						sGrassTufts += patch.tuftCount;
						sGrassMaxBatchTufts = (std::max)(sGrassMaxBatchTufts, patch.tuftCount);
					}
				}
			}
		}
		if (!sGrassBatches.empty()) {
			// Partition back-culled vs two-sided and sort front-to-back within each group for Early-Z
			static std::vector<UInt32> sOrder;
			static std::vector<GpuGrassBatch> sSorted;
			sOrder.resize(sGrassBatches.size());
			for (size_t i = 0u; i < sOrder.size(); i++) sOrder[i] = (UInt32)i;
			std::sort(sOrder.begin(), sOrder.end(), [&](UInt32 a, UInt32 b) {
				const bool ta = (sGrassBatches[a].geom[3] & 4u) != 0u;
				const bool tb = (sGrassBatches[b].geom[3] & 4u) != 0u;
				if (ta != tb) return !ta;
				return sGrassBatchDistSq[a] < sGrassBatchDistSq[b];
			});
			sSorted.resize(sGrassBatches.size());
			UInt32 backCnt = 0u;
			for (size_t i = 0u; i < sOrder.size(); i++) {
				sSorted[i] = sGrassBatches[sOrder[i]];
				if ((sSorted[i].geom[3] & 4u) == 0u) backCnt++;
			}
			sGrassBatches.swap(sSorted);
			sGrassBackBatches = backCnt;
			sGrassTwoBatches  = (UInt32)sGrassBatches.size() - backCnt;
			sGrassInitCmds.resize(sGrassBatches.size());
			UInt32 visCursor = 0u;
			for (size_t i = 0; i < sGrassBatches.size(); i++) {
				const GpuGrassBatch& b = sGrassBatches[i];
				DrawIndexedIndirectCmd& cmd = sGrassInitCmds[i];
				cmd.indexCount    = b.geom[1];
				cmd.instanceCount = 0u;
				cmd.firstIndex    = b.geom[0];
				cmd.vertexOffset  = (SInt32)b.geom[2];
				cmd.firstInstance = visCursor;
				visCursor        += b.texAndTufts[3];
			}
		}
		sGrassActive = !sGrassBatches.empty();
		sGrassAllClaimed = sGrassActive && (sGrassFallback == 0u);
	}

	LARGE_INTEGER t1;
	QueryPerformanceCounter(&t1);
	const float beginMs = sQpcInvMs > 0.0 ? (float)((double)(t1.QuadPart - t0.QuadPart) * sQpcInvMs) : 0.0f;

	Active = !sInstances.empty();
	Stats.claimed        = sClaimedCount;
	Stats.skinnedClaimed = sSkinnedClaimed;
	Stats.skinnedParts   = sSkinnedParts;
	Stats.fallbackPasses = sFallbackCount;
	Stats.cachedMeshes   = (unsigned)sMeshCache.size();
	Stats.textureSlots   = sTextureSlots;
	Stats.texRegCalls    = sTexRegCalls;
	Stats.texCacheHits   = sTexCacheHits;
	Stats.grassClaimed   = sGrassClaimed;
	Stats.grassTufts     = sGrassTufts;
	Stats.grassFallback  = sGrassFallback;
	Stats.grassMs        = 0.0f;
	Stats.beginMs        = beginMs;
	std::memcpy(Stats.fallbackReasons, sFallbackReasons, sizeof(Stats.fallbackReasons));
	std::memcpy(Stats.skipFl0Bits, sSkipFl0Bits, sizeof(Stats.skipFl0Bits));
	std::memcpy(Stats.skipFl1Bits, sSkipFl1Bits, sizeof(Stats.skipFl1Bits));
	Stats.active         = Active;
	sLastCellStats       = Stats;
	sBeginMsSum         += beginMs;
}

void EndList() {
	Active = false;
	sListReady = false;
	sClaimedPasses.Clear();
}

bool ShouldRenderWorld() {
	return Active || (sListReady && sWanted && sReady && sAssetExt != nullptr);
}

bool IsOuterActive() {
	return sWanted && sReady && sAssetExt != nullptr && OnePassDepth::Mode == 0 &&
		(!TheShaderManager || (TheShaderManager->GameState.isExterior && DeferredRenderer::SunRuns()));
}

UInt32 ResolveGeometryRefFid(const NiGeometry* geometry) {
	return geometry ? SafeResolveGeometryRefFid(geometry) : 0u;
}

bool IsOuterRefCovered(UInt32 refFid) {
	return OuterRingLod::IsRefCoveredByOuter(refFid);
}

void NotifyNearRefDrawn(UInt32 refFid) {
	OuterRingLod::NotifyNearRefDrawn(refFid);
}

void RegisterGrassIniSetting(GameSetting* setting) {
	if (!setting || !setting->Name) return;
	if (strcmp(setting->Name, "fGrassStartFadeDistance:Grass") == 0) sIniGrassStart = setting;
	else if (strcmp(setting->Name, "fGrassFadeRange:Grass") == 0) sIniGrassRange = setting;
}

bool ShouldSkipPass(const void* pass) {
	if (!pass) return false;
	if (Active && sClaimedPasses.Contains(pass)) return true;
	if (sGrassActive && sClaimedGrassPasses.Contains(pass)) return true;
	return false;
}

void RenderWorld(IDirect3DDevice9* dev) {
	if (sWanted && sAssetExt && sReady && !sOuterTickedThisFrame && CapturedNormals::InSpan && dev) {
		bool outerBindlessFull = false;
		OuterRingLod::Tick(dev, sAssetExt, &outerBindlessFull);
		sOuterTickedThisFrame = true;
		if (outerBindlessFull) sPoolHitFull = true;
	}

	const bool hasNear  = Active && !sInstances.empty();
	const bool hasOuter = sWanted && sAssetExt && OuterRingLod::HasRenderableData();
	if ((!hasNear && !hasOuter) || !sReady || !CapturedNormals::InSpan || !dev) return;

	if (sQpcInvMs == 0.0) {
		LARGE_INTEGER freq;
		QueryPerformanceFrequency(&freq);
		sQpcInvMs = freq.QuadPart > 0 ? (1000.0 / (double)freq.QuadPart) : 0.0;
	}
	LARGE_INTEGER rt0Start;
	QueryPerformanceCounter(&rt0Start);

	ComPtr<IDirect3DSurface9> rt0, ds;
	if (FAILED(dev->GetRenderTarget(0, &rt0.ptr)) || !rt0.ptr) { Active = false; sClaimedPasses.Clear(); return; }
	if (FAILED(dev->GetDepthStencilSurface(&ds.ptr)) || !ds.ptr) { Active = false; sClaimedPasses.Clear(); return; }

	IDirect3DSurface9* rt1 = CapturedNormals::AlbedoDrawSurface();
	IDirect3DSurface9* rt2 = CapturedNormals::MaterialDrawSurface();
	IDirect3DSurface9* rt3 = CapturedNormals::DrawSurface();
	if (!rt1 || !rt2 || !rt3) { Active = false; sClaimedPasses.Clear(); return; }

	D3DSURFACE_DESC d0 = {}, d1 = {};
	if (FAILED(rt0.ptr->GetDesc(&d0)) || FAILED(rt1->GetDesc(&d1)) ||
		d0.Width != d1.Width || d0.Height != d1.Height || d0.MultiSampleType != d1.MultiSampleType) {
		Active = false;
		sClaimedPasses.Clear();
		return;
	}

	static GpuTimer gdwWorldTimer("  GDW: world indirect");
	GpuProfileScope gdwWorldGpu(gdwWorldTimer, dev);

	D3DVIEWPORT9 sceneVp = {};
	RenderRect::ResolveSceneViewport(dev, false, false, sceneVp);
	const UINT activeX = sceneVp.X;
	const UINT activeY = sceneVp.Y;
	const UINT activeW = sceneVp.Width  ? sceneVp.Width  : d0.Width;
	const UINT activeH = sceneVp.Height ? sceneVp.Height : d0.Height;
	if (!activeW || !activeH) return;

	const bool reversed = TheRenderManager->IsReversedDepth();
	NiCamera* cam = WorldSceneGraph ? WorldSceneGraph->camera : nullptr;
	if (!cam) { Active = false; sClaimedPasses.Clear(); return; }
	if (!hasNear) {
		const NiPoint3& camPos = cam->m_worldTransform.pos;
		sCamOrigin[0] = camPos.x;
		sCamOrigin[1] = camPos.y;
		sCamOrigin[2] = camPos.z;
	}

	D3DXMATRIX camRelVP;
	BuildCameraRelVP(cam, NiDX9Renderer::GetSingleton()->projMatrix, camRelVP);

	GpuWorldFrame frame = {};
	for (int c = 0; c < 4; c++) {
		frame.vpRows[c][0] = camRelVP.m[0][c];
		frame.vpRows[c][1] = camRelVP.m[1][c];
		frame.vpRows[c][2] = camRelVP.m[2][c];
		frame.vpRows[c][3] = camRelVP.m[3][c];
	}

	// Frustum planes (left, right, bottom, top, near, far)
	const float pL[4] = { frame.vpRows[3][0] + frame.vpRows[0][0], frame.vpRows[3][1] + frame.vpRows[0][1], frame.vpRows[3][2] + frame.vpRows[0][2], frame.vpRows[3][3] + frame.vpRows[0][3] };
	const float pR[4] = { frame.vpRows[3][0] - frame.vpRows[0][0], frame.vpRows[3][1] - frame.vpRows[0][1], frame.vpRows[3][2] - frame.vpRows[0][2], frame.vpRows[3][3] - frame.vpRows[0][3] };
	const float pB[4] = { frame.vpRows[3][0] + frame.vpRows[1][0], frame.vpRows[3][1] + frame.vpRows[1][1], frame.vpRows[3][2] + frame.vpRows[1][2], frame.vpRows[3][3] + frame.vpRows[1][3] };
	const float pT[4] = { frame.vpRows[3][0] - frame.vpRows[1][0], frame.vpRows[3][1] - frame.vpRows[1][1], frame.vpRows[3][2] - frame.vpRows[1][2], frame.vpRows[3][3] - frame.vpRows[1][3] };
	const float pZ0[4] = { frame.vpRows[2][0], frame.vpRows[2][1], frame.vpRows[2][2], frame.vpRows[2][3] };
	const float pZ1[4] = { frame.vpRows[3][0] - frame.vpRows[2][0], frame.vpRows[3][1] - frame.vpRows[2][1], frame.vpRows[3][2] - frame.vpRows[2][2], frame.vpRows[3][3] - frame.vpRows[2][3] };
	NormalizePlane(pL, frame.frustumPlanes[0]);
	NormalizePlane(pR, frame.frustumPlanes[1]);
	NormalizePlane(pB, frame.frustumPlanes[2]);
	NormalizePlane(pT, frame.frustumPlanes[3]);
	NormalizePlane(reversed ? pZ1 : pZ0, frame.frustumPlanes[4]); // near
	NormalizePlane(reversed ? pZ0 : pZ1, frame.frustumPlanes[5]); // far

	// Prev-frame Hi-Z reprojection (mirrors GpuGrass.cpp:610-620)
	Occlusion::GpuHizInfo prevHiz = {};
	Occlusion::GetPrevGpuHiz(sCamOrigin, prevHiz);
	if (prevHiz.active) {
		const auto& pv = prevHiz.prevView;
		const float w0 = (float)prevHiz.lvl[0].w, h0 = (float)prevHiz.lvl[0].h;
		const float fu = w0 / (pv.r - pv.l), fv = h0 / (pv.t - pv.b);
		frame.hizOrigin[0] = prevHiz.camDelta[0]; frame.hizOrigin[1] = prevHiz.camDelta[1]; frame.hizOrigin[2] = prevHiz.camDelta[2]; frame.hizOrigin[3] = 1.0f;
		frame.hizSide[0]   = pv.side[0] * fu; frame.hizSide[1] = pv.side[1] * fu; frame.hizSide[2] = pv.side[2] * fu; frame.hizSide[3] = -pv.l * fu;
		frame.hizUp[0]     = pv.up[0] * (-fv); frame.hizUp[1] = pv.up[1] * (-fv); frame.hizUp[2] = pv.up[2] * (-fv); frame.hizUp[3] = pv.t * fv;
		frame.hizFwd[0]    = pv.fwd[0]; frame.hizFwd[1] = pv.fwd[1]; frame.hizFwd[2] = pv.fwd[2]; frame.hizFwd[3] = pv.n;
		frame.hizDim[0]    = w0; frame.hizDim[1] = h0;
		for (UINT k = 0; k < kHizLevels; k++) {
			frame.prevHizLvl[k][0] = prevHiz.lvl[k].off;
			frame.prevHizLvl[k][1] = prevHiz.lvl[k].w;
			frame.prevHizLvl[k][2] = prevHiz.lvl[k].h;
		}
	} else {
		frame.hizFwd[3] = cam->Frustum.Near;
	}

	Occlusion::MipLayout curLvl[kHizLevels] = {};
	UINT midElems = 0;
	ComputePyramid(activeW, activeH, curLvl, midElems);
	if (!EnsureMidHizCapacity(midElems)) { Active = false; sClaimedPasses.Clear(); return; }

	frame.hizDim[2] = (float)curLvl[0].w;
	frame.hizDim[3] = (float)curLvl[0].h;
	for (UINT k = 0; k < kHizLevels; k++) {
		frame.curHizLvl[k][0] = curLvl[k].off;
		frame.curHizLvl[k][1] = curLvl[k].w;
		frame.curHizLvl[k][2] = curLvl[k].h;
	}

	// Lighting, ambient, sky SH, and fog constants
	const PBRShaders* pbr = TheShaderManager->Shaders.PBR;
	const SkyShaders* sky = TheShaderManager->Shaders.Sky;
	const float gamma = (std::max)(LinearScene::Gamma, 1.0f);
	const float invGamma = 1.0f / gamma;

	if (pbr) {
		frame.ambientColor[0] = PBRShaders::IblAmbient.x;
		frame.ambientColor[1] = PBRShaders::IblAmbient.y;
		frame.ambientColor[2] = PBRShaders::IblAmbient.z;
	} else {
		const D3DXVECTOR4& sunAmb = TheShaderManager->ShaderConst.sunAmbient;
		frame.ambientColor[0] = (gamma > 1.0f) ? powf((std::max)(sunAmb.x, 0.0f), gamma) : sunAmb.x;
		frame.ambientColor[1] = (gamma > 1.0f) ? powf((std::max)(sunAmb.y, 0.0f), gamma) : sunAmb.y;
		frame.ambientColor[2] = (gamma > 1.0f) ? powf((std::max)(sunAmb.z, 0.0f), gamma) : sunAmb.z;
	}
	frame.ambientColor[3] = gamma;

	float fogCols[4] = {};
	const bool fogOn = DeferredFog::Params(fogCols);
	const D3DXVECTOR4& fogDist = TheShaderManager->ShaderConst.fogData;
	frame.fogColor[0] = fogCols[0]; frame.fogColor[1] = fogCols[1]; frame.fogColor[2] = fogCols[2];
	frame.fogColor[3] = fogOn ? 1.0f : 0.0f;
	frame.fogParams[0] = fogDist.x;
	frame.fogParams[1] = 1.0f / (std::max)(fogDist.y - fogDist.x, 1.0e-3f);
	frame.fogParams[2] = (std::max)(fogDist.w, 1.0e-4f);
	frame.fogParams[3] = invGamma;

	if (sky) {
		for (int i = 0; i < 9; i++) {
			frame.skySH[i][0] = sky->Constants.IrradianceObjects[i].x;
			frame.skySH[i][1] = sky->Constants.IrradianceObjects[i].y;
			frame.skySH[i][2] = sky->Constants.IrradianceObjects[i].z;
			frame.skySH[i][3] = sky->Constants.IrradianceObjects[i].w;
		}
	}

	const D3DXVECTOR4& sd = TheShaderManager->ShaderConst.SunDir;
	frame.sunDir[0] = sd.x; frame.sunDir[1] = sd.y; frame.sunDir[2] = sd.z;
	frame.sunDir[3] = pbr ? pbr->Constants.LinearScales.z : 1.0f;

	const UINT instCount = (UINT)sInstances.size();
	frame.misc[0] = (float)instCount;
	frame.misc[1] = (float)DebugMode;
	frame.misc[2] = LinearScene::Linear ? 1.0f : 0.0f;
	frame.misc[3] = DeferredRenderer::SheenCompiled() ? DeferredRenderer::SheenFloor : 0.0f;

	frame.misc2[0] = 1.0f;
	frame.misc2[1] = pbr && pbr->Constants.Data.y > 0.0f ? pbr->Constants.Data.y : 1.0f;
	const bool runTwoPass = hasNear && TwoPass && reversed && prevHiz.active && TheTextureManager && TheTextureManager->DepthTexture && (instCount >= 32u);
	if (!runTwoPass) frame.hizOrigin[3] = 0.0f;
	frame.misc2[2] = runTwoPass ? 1.0f : 0.0f;
	frame.misc2[3] = (float)kMaxInstances;

	frame.viewport[0] = (float)activeW;
	frame.viewport[1] = (float)activeH;
	frame.viewport[2] = (float)d0.Width;
	frame.viewport[3] = (float)d0.Height;

	frame.pbrEnv[0] = pbr ? pbr->Constants.LinearScales.w : 0.0f;
	frame.pbrEnv[1] = pbr ? pbr->Constants.MetalLook.x    : 0.55f;
	frame.pbrEnv[2] = pbr ? pbr->Constants.MetalLook.y    : 0.18f;
	frame.pbrEnv[3] = pbr ? pbr->Constants.Metal.x        : 0.0f;

	const TAAEffect* taa = TheShaderManager ? TheShaderManager->Effects.TAA : nullptr;
	const float mipBias = taa ? (std::clamp)(taa->WorldMipBias(), -3.0f, 0.0f) : 0.0f;
	frame.alphaHash[0] = AlphaHash::Constant.x;
	frame.alphaHash[1] = AlphaHash::Constant.y;
	frame.alphaHash[2] = AlphaHash::Constant.z;
	frame.alphaHash[3] = AlphaHash::Constant.w;
	static const ULONGLONG sWaterT0 = GetTickCount64();
	const WaterShaders* water = TheShaderManager ? TheShaderManager->Shaders.Water : nullptr;
	frame.texParams[0] = mipBias;
	frame.texParams[1] = AlphaHash::Live ? 1.0f : 0.0f;
	frame.texParams[2] = (float)(GetTickCount64() - sWaterT0) * 0.001f;
	frame.texParams[3] = water ? water->Constants.Default.waveParams.w : 1.0f;

	const TerrainShaders* ter = TheShaderManager->Shaders.Terrain;
	auto linScale = [gamma](float s) -> float {
		return (gamma > 1.0f) ? powf((std::max)(s, 0.0f), gamma) : s;
	};
	if (sky) {
		for (int i = 0; i < 9; i++) {
			frame.terrainSkySH[i][0] = sky->Constants.IrradianceTerrain[i].x;
			frame.terrainSkySH[i][1] = sky->Constants.IrradianceTerrain[i].y;
			frame.terrainSkySH[i][2] = sky->Constants.IrradianceTerrain[i].z;
			frame.terrainSkySH[i][3] = sky->Constants.IrradianceTerrain[i].w;
		}
	}
	if (ter) {
		frame.terrainData[0] = linScale(ter->Constants.Data.w);    // AmbientScale
		frame.terrainData[1] = ter->Constants.Data.y;              // RoughnessScale
		frame.terrainData[2] = linScale(ter->Constants.SkyData.x); // SkylightingScale
		frame.terrainData[3] = ter->Constants.ExtraData.y;         // TerrainSaturation
		const bool macroOn = !TheSettingManager || TheSettingManager->GetSettingI("Shaders.Terrain.Macro", "Enabled") != 0;
		frame.terrainMacro[0] = macroOn ? ter->Constants.MacroData.x : 0.0f;
		frame.terrainMacro[1] = ter->Constants.MacroData.y;
		frame.terrainMacro[2] = ter->Constants.MacroData.z;
		frame.terrainMacro[3] = ter->Constants.MacroData.w;
	} else {
		frame.terrainData[0] = 1.0f; frame.terrainData[1] = 1.0f;
		frame.terrainData[2] = 0.0f; frame.terrainData[3] = 1.0f;
	}
	{
		const D3DXVECTOR4& sunAmb = TheShaderManager->ShaderConst.sunAmbient;
		frame.terrainAmbient[0] = (gamma > 1.0f) ? powf((std::max)(sunAmb.x, 0.0f), gamma) : sunAmb.x;
		frame.terrainAmbient[1] = (gamma > 1.0f) ? powf((std::max)(sunAmb.y, 0.0f), gamma) : sunAmb.y;
		frame.terrainAmbient[2] = (gamma > 1.0f) ? powf((std::max)(sunAmb.z, 0.0f), gamma) : sunAmb.z;
		frame.terrainAmbient[3] = reversed ? 1.0f : 0.0f;
	}
	frame.camWorldPos[0] = (float)sCamOrigin[0];
	frame.camWorldPos[1] = (float)sCamOrigin[1];
	frame.camWorldPos[2] = (float)sCamOrigin[2];
	frame.camWorldPos[3] = 0.0f;

	const float ditherOff = (taa && taa->IsJitterActive())
		? (5.588238f * (float)(TheFrameRateManager ? (TheFrameRateManager->FrameNumber % 64u) : (AlphaHash::Frame % 64u)))
		: 0.0f;
	OuterRingLod::GetActiveLodClipParams(ditherOff, frame.outerObjClip);
	frame.outerObjClip[2] = ditherOff;
	OuterRingLod::GetActiveTerrainClipParams(ditherOff, frame.outerTerClip);
	frame.outerTerClip[2] = ditherOff;
	const float liveGrassStart = (sIniGrassStart && sIniGrassStart->fValue > 100.0f) ? sIniGrassStart->fValue : ((sGrassFadeStart > 100.0f) ? sGrassFadeStart : 7000.0f);
	const float liveGrassRange = (sIniGrassRange && sIniGrassRange->fValue > 100.0f) ? sIniGrassRange->fValue : ((sGrassFadeRange > 100.0f) ? sGrassFadeRange : 1500.0f);
	OuterRingLod::GetOuterGrassFade(liveGrassStart, liveGrassRange, frame.outerGrassFade);

	const bool vbOn = TheSettingManager->GetSettingI("Shaders.PBR.Main", "VanillaBridge") != 0;
	const float vbDielectricMaxRaw = TheSettingManager->GetSettingF("Shaders.PBR.Main", "VanillaBridgeDielectricMax");
	const float vbDielectricMax = (vbDielectricMaxRaw > 0.0f && vbDielectricMaxRaw < 1.0f) ? (std::max)(vbDielectricMaxRaw, 0.01f) : 1.0f;
	const float vbRaw = (vbOn && pbr) ? pbr->Constants.Data.x : 0.0f;
	const bool vbOverMaps = vbRaw > 1.5f;
	frame.vanillaBridge[0] = vbOn ? std::clamp(vbOverMaps ? (vbRaw - 2.0f) : vbRaw, 0.0f, 1.0f) : 0.0f;
	frame.vanillaBridge[1] = vbOverMaps ? 1.0f : 0.0f;
	frame.vanillaBridge[2] = vbDielectricMax;
	frame.vanillaBridge[3] = 0.0f;

	ID3D9NvrExt* ext = DxvkCompute::Extension();
	const UInt32 zeros[kStatsBytes / 4] = {};
	ID3D9NvrExtBuffer* prevHizBuf = (prevHiz.active && prevHiz.buf) ? prevHiz.buf : sDummyHizBuf;
	const NVR_EXT_RESOURCE_BINDING cullBindings[] = {
		{ 0, NVR_EXT_BIND_STORAGE_BUFFER, sFrameBuf,    0, 0, 0, FALSE },
		{ 1, NVR_EXT_BIND_STORAGE_BUFFER, sInstanceBuf, 0, 0, 0, FALSE },
		{ 2, NVR_EXT_BIND_STORAGE_BUFFER, prevHizBuf,   0, 0, 0, FALSE },
		{ 3, NVR_EXT_BIND_STORAGE_BUFFER, sMidHizBuf,   0, 0, 0, FALSE },
		{ 4, NVR_EXT_BIND_STORAGE_BUFFER, sIndirectBuf, 0, 0, 0, FALSE },
		{ 5, NVR_EXT_BIND_STORAGE_BUFFER, sCountBuf,    0, 0, 0, FALSE },
		{ 6, NVR_EXT_BIND_STORAGE_BUFFER, sRejectedBuf, 0, 0, 0, FALSE },
	};

	// Common graphics draw setup
	NVR_EXT_DEPTH_STENCIL dsDesc = {};
	dsDesc.pResource        = ds.ptr;
	dsDesc.DepthTest        = TRUE;
	dsDesc.DepthWrite       = TRUE;
	dsDesc.DepthCompare     = reversed ? NVR_EXT_COMPARE_GREATER_EQUAL : NVR_EXT_COMPARE_LESS_EQUAL;
	dsDesc.StencilReadMask  = 0xFFu;
	dsDesc.StencilWriteMask = 0xFFu;

	NVR_EXT_BINDLESS_DRAW_DESC drawDesc = {};
	drawDesc.pPipeline          = sDrawPipe;
	drawDesc.TargetCount        = 4u;
	drawDesc.Targets[0]         = { rt0.ptr, 0, 0, FALSE };
	drawDesc.Targets[1]         = { rt1,     0, 0, FALSE };
	drawDesc.Targets[2]         = { rt2,     0, 0, FALSE };
	drawDesc.Targets[3]         = { rt3,     0, 0, FALSE };
	drawDesc.pDepthStencil      = &dsDesc;
	drawDesc.ViewportX          = (INT)activeX;
	drawDesc.ViewportY          = (INT)activeY;
	drawDesc.ViewportWidth      = activeW;
	drawDesc.ViewportHeight     = activeH;
	drawDesc.Multisample        = (d0.MultiSampleType != D3DMULTISAMPLE_NONE) ? TRUE : FALSE;
	drawDesc.StorageBufferCount = 4u;
	drawDesc.pStorageBuffers[0] = sFrameBuf;
	drawDesc.pStorageBuffers[1] = sInstanceBuf;
	drawDesc.pStorageBuffers[2] = sVertexBuf;
	drawDesc.pStorageBuffers[3] = sBoneBuf;
	drawDesc.pIndexBuffer       = sIndexBuf;
	drawDesc.pIndirectArgs      = sIndirectBuf;
	drawDesc.IndirectStride     = sizeof(DrawIndexedIndirectCmd);
	drawDesc.pCountBuffer       = sCountBuf;
	drawDesc.MaxDrawCount       = kMaxInstances;

	auto emitPassDraws = [&](ID3D9NvrExtBindlessPipeline* pipe, UINT rBack, UINT cBack, UINT nBack, UINT rTwo, UINT cTwo, UINT nTwo) {
		drawDesc.pPipeline = pipe;
		auto logDrawErr = [](HRESULT hr) {
			if (FAILED(hr)) {
				static bool sWarnedWorldDraw = false;
				if (!sWarnedWorldDraw) {
					sWarnedWorldDraw = true;
					Logger::Log("[WARNING] GpuDrivenWorld: world DrawBindlessIndirectCount failed (hr=0x%08lX)", hr);
				}
			}
		};
		if (nBack > 0u) {
			drawDesc.CullMode       = NVR_EXT_CULL_BACK;
			drawDesc.IndirectOffset = rBack * kMaxInstances * (UINT)sizeof(DrawIndexedIndirectCmd);
			drawDesc.CountOffset    = cBack * 4u;
			drawDesc.MaxDrawCount   = nBack;
			logDrawErr(sBindless->DrawBindlessIndirectCount(&drawDesc));
		}
		if (nTwo > 0u) {
			drawDesc.CullMode       = NVR_EXT_CULL_NONE;
			drawDesc.IndirectOffset = rTwo * kMaxInstances * (UINT)sizeof(DrawIndexedIndirectCmd);
			drawDesc.CountOffset    = cTwo * 4u;
			drawDesc.MaxDrawCount   = nTwo;
			logDrawErr(sBindless->DrawBindlessIndirectCount(&drawDesc));
		}
	};

	if (hasNear) {
		if (!UploadBufferChunked(ext, sFrameBuf, 0, &frame, sizeof(frame)) ||
			!UploadBufferChunked(ext, sInstanceBuf, 0, sInstances.data(), instCount * sizeof(GpuWorldInstance)) ||
			(!sBones.empty() && !UploadBufferChunked(ext, sBoneBuf, 0, sBones.data(), (UINT)(sBones.size() * sizeof(float)))) ||
			!UploadBufferChunked(ext, sCountBuf, 0, zeros, kStatsBytes)) {
			Active = false;
			sClaimedPasses.Clear();
			return;
		}

		// Pass 1 cull
		{
			NVR_EXT_DISPATCH_DESC dd = {};
			dd.pPipeline    = sCull1Pipe;
			dd.BindingCount = _countof(cullBindings);
			dd.pBindings    = cullBindings;
			dd.GroupsX      = (instCount + 63u) / 64u;
			dd.GroupsY      = 1u;
			dd.GroupsZ      = 1u;
			ext->Dispatch(&dd);
		}

		UINT opBackCount = 0u, opTwoCount = 0u, alBackCount = 0u, alTwoCount = 0u;
		for (const GpuWorldInstance& inst : sInstances) {
			const bool twoSided     = (inst.geom[3] & kFlagTwoSided) != 0u;
			const bool needsDiscard = ((inst.geom[3] & kFlagAlphaTest) != 0u) || (fabsf(inst.bmax[3]) < 0.999f);
			if (needsDiscard) {
				if (twoSided) alTwoCount++; else alBackCount++;
			} else {
				if (twoSided) opTwoCount++; else opBackCount++;
			}
		}

		// Pass 1 draw (opaque Early-Z before alpha-tested cutouts)
		const UInt32 push1[4] = { 1u, 0u, 0u, 0u };
		drawDesc.pPushData    = push1;
		drawDesc.PushDataSize = sizeof(push1);
		emitPassDraws(sDrawOpaquePipe, 0u, 0u, opBackCount, 1u, 1u, opTwoCount);
		emitPassDraws(sDrawPipe,       4u, 8u, alBackCount, 5u, 9u, alTwoCount);

		// Pass 2: resolve current depth -> build mid-frame Hi-Z -> recover disoccluded -> draw
		if (runTwoPass) {
			IDirect3DTexture9* depthTex = TheTextureManager->DepthTexture;
			TheRenderManager->ResolveDepthBuffer(depthTex);

			const UInt32 hizBasePush[4] = { activeW, activeH, curLvl[0].w, curLvl[0].h };
			const NVR_EXT_RESOURCE_BINDING hb[] = {
				{ 0, NVR_EXT_BIND_SAMPLED_IMAGE,  depthTex,   0, 0, 0, FALSE },
				{ 0, NVR_EXT_BIND_STORAGE_BUFFER, sMidHizBuf, 0, 0, 0, FALSE },
			};
			NVR_EXT_DISPATCH_DESC dBase = {};
			dBase.pPipeline    = sHizBasePipe;
			dBase.BindingCount = _countof(hb);
			dBase.pBindings    = hb;
			dBase.pPushData    = hizBasePush;
			dBase.PushDataSize = sizeof(hizBasePush);
			dBase.GroupsX      = curLvl[0].w;
			dBase.GroupsY      = curLvl[0].h;
			dBase.GroupsZ      = 1u;
			ext->Dispatch(&dBase);

			const NVR_EXT_RESOURCE_BINDING hm[] = {
				{ 0, NVR_EXT_BIND_STORAGE_BUFFER, sMidHizBuf, 0, 0, 0, FALSE },
			};
			for (UINT L = 1u; L < kHizLevels; L++) {
				const UInt32 mipPush[8] = {
					curLvl[L - 1u].off, curLvl[L - 1u].w, curLvl[L - 1u].h, 0u,
					curLvl[L].off,      curLvl[L].w,      curLvl[L].h,      0u
				};
				NVR_EXT_DISPATCH_DESC dMip = {};
				dMip.pPipeline    = sHizMipPipe;
				dMip.BindingCount = _countof(hm);
				dMip.pBindings    = hm;
				dMip.pPushData    = mipPush;
				dMip.PushDataSize = sizeof(mipPush);
				dMip.GroupsX      = (curLvl[L].w + 7u) / 8u;
				dMip.GroupsY      = (curLvl[L].h + 7u) / 8u;
				dMip.GroupsZ      = 1u;
				ext->Dispatch(&dMip);
			}

			// Pass 2 cull
			{
				NVR_EXT_DISPATCH_DESC dd2 = {};
				dd2.pPipeline    = sCull2Pipe;
				dd2.BindingCount = _countof(cullBindings);
				dd2.pBindings    = cullBindings;
				dd2.GroupsX      = (instCount + 63u) / 64u;
				dd2.GroupsY      = 1u;
				dd2.GroupsZ      = 1u;
				ext->Dispatch(&dd2);
			}

			// Pass 2 draw (opaque Early-Z before alpha-tested cutouts)
			const UInt32 push2[4] = { 2u, 0u, 0u, 0u };
			drawDesc.pPushData    = push2;
			drawDesc.PushDataSize = sizeof(push2);
			emitPassDraws(sDrawOpaquePipe, 2u, 3u,  opBackCount, 3u, 4u,  opTwoCount);
			emitPassDraws(sDrawPipe,       6u, 10u, alBackCount, 7u, 11u, alTwoCount);
		}

		// Queue non-blocking async readback of GPU cull counters before outer ring reuses sCountBuf
		if (sReadback) {
			PollReadback();
			const int slot = (int)(sFrameCounter & 3u);
			if (sStatsRb[slot]) {
				if (SUCCEEDED(sReadback->CopyToReadback(sStatsRb[slot], 0, sCountBuf, 0, kStatsBytes)))
					sRbPending[slot] = true;
			}
			sFrameCounter++;
		}
	}

	if (hasOuter) {
		ID3D9NvrExtBuffer* outerVB = OuterRingLod::GetVertexBuffer();
		ID3D9NvrExtBuffer* outerIB = OuterRingLod::GetIndexBuffer();
		if (outerVB && outerIB && sOuterInstBuf && sOuterDrawPipe && sOuterDrawOpaquePipe) {
			double outerAnchor[3] = {};
			uint32_t outerTotal = 0u;
			auto uploadOuterSpan = [&](uint32_t firstInst, const GpuWorldInstance* src, uint32_t cnt) -> bool {
				if (!cnt || !src) return true;
				return UploadBufferChunked(ext, sOuterInstBuf,
					firstInst * (UINT)sizeof(GpuWorldInstance), src, cnt * (UINT)sizeof(GpuWorldInstance));
			};
			if (OuterRingLod::SyncPersistentInstances<GpuWorldInstance>(sCamOrigin, sMaxOuterInstances, outerAnchor, outerTotal, uploadOuterSpan) && outerTotal > 0u) {
				frame.hizOrigin[3]   = 0.0f;
				frame.misc2[2]       = 0.0f;
				frame.camWorldPos[3] = 1.0f;
				frame.misc[0]        = (float)outerTotal;
				frame.outerDelta[0]  = (float)(sCamOrigin[0] - outerAnchor[0]);
				frame.outerDelta[1]  = (float)(sCamOrigin[1] - outerAnchor[1]);
				frame.outerDelta[2]  = (float)(sCamOrigin[2] - outerAnchor[2]);
				frame.outerDelta[3]  = 0.0f;

				const NVR_EXT_RESOURCE_BINDING outerCullBindings[] = {
					{ 0, NVR_EXT_BIND_STORAGE_BUFFER, sFrameBuf,     0, 0, 0, FALSE },
					{ 1, NVR_EXT_BIND_STORAGE_BUFFER, sOuterInstBuf, 0, 0, 0, FALSE },
					{ 2, NVR_EXT_BIND_STORAGE_BUFFER, prevHizBuf,    0, 0, 0, FALSE },
					{ 3, NVR_EXT_BIND_STORAGE_BUFFER, sMidHizBuf,    0, 0, 0, FALSE },
					{ 4, NVR_EXT_BIND_STORAGE_BUFFER, sIndirectBuf,  0, 0, 0, FALSE },
					{ 5, NVR_EXT_BIND_STORAGE_BUFFER, sCountBuf,     0, 0, 0, FALSE },
					{ 6, NVR_EXT_BIND_STORAGE_BUFFER, sRejectedBuf,  0, 0, 0, FALSE },
				};
				if (UploadBufferChunked(ext, sFrameBuf, 0, &frame, sizeof(frame)) &&
					UploadBufferChunked(ext, sCountBuf, 0, zeros, kStatsBytes)) {
					NVR_EXT_DISPATCH_DESC ddo = {};
					ddo.pPipeline    = sCull1Pipe;
					ddo.BindingCount = _countof(outerCullBindings);
					ddo.pBindings    = outerCullBindings;
					ddo.GroupsX      = (outerTotal + 63u) / 64u;
					ddo.GroupsY      = 1u;
					ddo.GroupsZ      = 1u;
					ext->Dispatch(&ddo);

					const UInt32 pushOuter[4]   = { 1u, 0u, 0u, 0u };
					drawDesc.pStorageBuffers[1] = sOuterInstBuf;
					drawDesc.pStorageBuffers[2] = outerVB;
					drawDesc.pIndexBuffer       = outerIB;
					drawDesc.pPushData          = pushOuter;
					drawDesc.PushDataSize       = sizeof(pushOuter);
					const UINT capDraws = (std::min<UINT>)(outerTotal, kMaxInstances);
					emitPassDraws(sOuterDrawOpaquePipe, 0u, 0u, capDraws, 1u, 1u, capDraws);
					emitPassDraws(sOuterDrawPipe,       4u, 8u, capDraws, 5u, 9u, capDraws);
				}
			}
		}
	}

	// Notify CapturedNormals that all three G-buffer targets were populated cleanly
	CapturedNormals::Drawn         = true;
	CapturedNormals::MaterialDrawn = true;
	CapturedNormals::AlbedoDrawn   = true;

	// Notify DeferredLamps / DeferredSun and ensure ManyLamps builds the world froxel table even if
	// GpuDrivenWorld claimed every D3D9 deferred pass in view (otherwise DeferredBindsThisSpan == 0
	// clears kFlagIntHasBinds and shuts off all point lights until a fallback D3D9 mesh enters view).
	if (DeferredLamps::Live)
		DeferredLamps::DeferredBindsThisSpan++;
	if (DeferredSun::Live && (sHasSunClaimed || hasOuter))
		DeferredSun::LightFreeBindsThisSpan++;
	if (ManyLamps::ListsFrame != ManyLamps::FrameId && !ManyLamps::TableFailed &&
		(ManyLamps::StandaloneLive || (DeferredLamps::Live && ManyLamps::WorldBuild()))) {
		ManyLamps::WorldDraw = true;
		ManyLamps::BuildTable();
	}

	LARGE_INTEGER rt0End;
	QueryPerformanceCounter(&rt0End);
	const float renderMs = sQpcInvMs > 0.0 ? (float)((double)(rt0End.QuadPart - rt0Start.QuadPart) * sQpcInvMs) : 0.0f;
	Stats.renderMs = renderMs;
	sRenderMsSum  += renderMs;
}

void BeginShadowFrame() {
	RefreshSettings();
	if (sWanted && sAssetExt && sReady && !sOuterTickedThisFrame &&
	    TheShaderManager && TheShaderManager->GameState.isExterior &&
	    TheRenderManager && TheRenderManager->device) {
		bool outerBindlessFull = false;
		OuterRingLod::Tick(TheRenderManager->device, sAssetExt, &outerBindlessFull);
		sOuterTickedThisFrame = true;
		if (outerBindlessFull) sPoolHitFull = true;
	}
	sShadowInstCursor   = 0u;
	sShadowBoneCursor   = 0u;
	sShadowIndCursor    = 0u;
	sShadowBudgetMeshes = 0u;
	sShadowBudgetBytes  = 0u;
	sShadowClaimed      = 0u;
	sShadowSkinned      = 0u;
	sShadowFallback     = 0u;
	sShadowCascades     = 0u;
	sShadowMs           = 0.0f;
	sCubeClaimed        = 0u;
	sCubeSkinned        = 0u;
	sCubeFallback       = 0u;
	sCubeFaces          = 0u;
	sCubeMs             = 0.0f;
	sFrameTexCache.Clear();
	sFrameShadowSkinCache.clear();
	sFrameShadowRigidCache.clear();
	sPendingShadowSkins.clear();

	Stats.shadowClaimed  = 0u;
	Stats.shadowSkinned  = 0u;
	Stats.shadowFallback = 0u;
	Stats.shadowCascades = 0u;
	Stats.shadowMs       = 0.0f;
	Stats.cubeClaimed    = 0u;
	Stats.cubeSkinned    = 0u;
	Stats.cubeFallback   = 0u;
	Stats.cubeFaces      = 0u;
	Stats.cubeMs         = 0.0f;
}

namespace {
	void RenderShadowPassInternal(
		IDirect3DDevice9* dev,
		const D3DXMATRIX& lightVP,
		const D3DVIEWPORT9& vp,
		RenderPass* opaquePass,
		RenderPass* alphaPass,
		RenderPass* skinnedPass,
		bool twoSided,
		bool skinnedAlphaTest,
		float landDrop,
		const std::unordered_set<NiGeometry*>* landSet,
		bool isCube,
		const D3DXVECTOR3& eyeRel,
		float cubeRange,
		bool minBlend,
		int sunCascadeIdx = -1,
		float sunMinRadius = 0.0f) {
		if (!sWanted || !dev || !TheRenderManager) return;
		const bool wantOuterSun = !isCube && (sunCascadeIdx >= 0) && OuterRingLod::HasRenderableData()
			&& OuterRingLod::GetVertexBuffer() && OuterRingLod::GetIndexBuffer();
		if (!wantOuterSun &&
			(!opaquePass || opaquePass->GeometryList.empty()) &&
			(!alphaPass || alphaPass->GeometryList.empty()) &&
			(!skinnedPass || skinnedPass->GeometryList.empty())) {
			return;
		}
		if (!EnsureInitialized() || !vp.Width || !vp.Height) return;
		ID3D9NvrExtBindlessPipeline* opaquePipe = isCube
			? (minBlend ? sCubeShadowMinOpaquePipe : sCubeShadowOpaquePipe)
			: sShadowOpaquePipe;
		ID3D9NvrExtBindlessPipeline* alphaPipe  = isCube
			? (minBlend ? sCubeShadowMinAlphaPipe  : sCubeShadowAlphaPipe)
			: sShadowAlphaPipe;
		if (!opaquePipe || !alphaPipe) return;

		ComPtr<IDirect3DSurface9> rt0, ds;
		if (FAILED(dev->GetRenderTarget(0, &rt0.ptr)) || !rt0.ptr) return;
		if (FAILED(dev->GetDepthStencilSurface(&ds.ptr)) || !ds.ptr) return;
		D3DSURFACE_DESC d0 = {};
		if (FAILED(rt0.ptr->GetDesc(&d0))) return;

		static GpuTimer gdwSunShadowTimer("  GDW: sun shadows");
		static GpuTimer gdwCubeShadowTimer("  GDW: point shadows");
		GpuProfileScope gdwShadowGpu(isCube ? gdwCubeShadowTimer : gdwSunShadowTimer, dev);

		if (sQpcInvMs == 0.0) {
			LARGE_INTEGER freq;
			QueryPerformanceFrequency(&freq);
			sQpcInvMs = freq.QuadPart > 0 ? (1000.0 / (double)freq.QuadPart) : 0.0;
		}
		LARGE_INTEGER t0;
		QueryPerformanceCounter(&t0);

		const double cam[3] = {
			TheRenderManager->CameraPosition.x,
			TheRenderManager->CameraPosition.y,
			TheRenderManager->CameraPosition.z
		};
		const UInt32 instBase = sShadowInstCursor;
		const UInt32 boneBase = sShadowBoneCursor;

		sShadowInstScratch.clear();
		sShadowBoneScratch.clear();
		sPendingShadowSkins.clear();
		for (auto& b : sShadowIndBuckets) b.clear();

		UInt32& claimedStat  = isCube ? sCubeClaimed  : sShadowClaimed;
		UInt32& skinnedStat  = isCube ? sCubeSkinned  : sShadowSkinned;
		UInt32& fallbackStat = isCube ? sCubeFallback : sShadowFallback;

		const bool checkCloth = ClothWind::S.On && ClothWind::S.CompiledIn;
		const bool checkPlant = !isCube && PlantWind::StaticsOn;

		static std::vector<NiGeometry*> sShadowClaimedScratch[3];
		auto processPass = [&](int passIdx, RenderPass* pass, bool forceAlpha, bool expectSkinned) {
			sShadowClaimedScratch[passIdx].clear();
			if (!pass || pass->GeometryList.empty()) return;
			sShadowPopScratch.clear();
			sShadowKeepScratch.clear();
			while (!pass->GeometryList.empty()) {
				NiGeometry* g = pass->GeometryList.top();
				pass->GeometryList.pop();
				if (g) sShadowPopScratch.push_back(g);
			}

			for (NiGeometry* g : sShadowPopScratch) {
				const UInt32 vt = *(const UInt32*)g;
				if (vt != kVtblTriShape && vt != kVtblTriStrips) {
					sShadowKeepScratch.push_back(g);
					fallbackStat++;
					continue;
				}
				const NiGeometryData* gd = g->geomData;
				const UInt32 dvt = gd ? *(const UInt32*)gd : 0u;
				if (dvt != kVtblTriShapeData && dvt != kVtblTriStripsData) {
					sShadowKeepScratch.push_back(g);
					fallbackStat++;
					continue;
				}
				if (g->m_controller != nullptr) {
					sShadowKeepScratch.push_back(g);
					fallbackStat++;
					continue;
				}

				NiSkinInstance* skin = g->skinInstance;
				const bool isSkinned = (skin != nullptr);
				if (isSkinned != expectSkinned) {
					sShadowKeepScratch.push_back(g);
					fallbackStat++;
					continue;
				}

				const BSShaderProperty* shade = (const BSShaderProperty*)g->propertyState.m_spShadeProperty;
				const UInt32 shadeVt = shade ? *(const UInt32*)shade : 0u;
				if (shadeVt != kVtblPPLighting && shadeVt != 0x010B9910u) {
					sShadowKeepScratch.push_back(g);
					fallbackStat++;
					continue;
				}
				NiSourceTexture* const* t0Ptr = ((const BSShaderPPLightingProperty*)shade)->ppTextures[0];
				NiSourceTexture* diffuseTex = t0Ptr ? *t0Ptr : nullptr;

				// Leave any wind-animated cloth or static plant (or uncached texture verdict) on D3D9
				bool windKeep = false;
				if (checkCloth) {
					if (!diffuseTex || !diffuseTex->ddsPath1) {
						if (isSkinned) windKeep = true;
					} else {
						auto cw = ClothWind::ByTexture.find(diffuseTex);
						if (cw == ClothWind::ByTexture.end() || cw->second.second || cw->second.first != diffuseTex->ddsPath1) {
							windKeep = true;
						} else if (isSkinned && ClothWind::S.AutoDetect) {
							auto av = ClothWind::VerdictOfData.find(gd);
							if (av == ClothWind::VerdictOfData.end() || !av->second.v || av->second.v->state == 2)
								windKeep = true;
						}
					}
				}
				if (!windKeep && !isSkinned && checkPlant && diffuseTex && diffuseTex->ddsPath1) {
					auto pw = PlantWind::ByTexture.find(diffuseTex);
					if (pw == PlantWind::ByTexture.end() || pw->second.second || pw->second.first != diffuseTex->ddsPath1)
						windKeep = true;
				}
				if (windKeep) {
					sShadowKeepScratch.push_back(g);
					fallbackStat++;
					continue;
				}

				bool wantAlpha = false;
				if (forceAlpha) {
					wantAlpha = (diffuseTex != nullptr);
				} else if (isSkinned && skinnedAlphaTest) {
					const NiAlphaProperty* alpha = g->propertyState.m_spAlphaProperty;
					wantAlpha = alpha &&
						(alpha->flags & (NiAlphaProperty::ALPHA_BLEND_MASK | NiAlphaProperty::TEST_ENABLE_MASK)) != 0u &&
						diffuseTex != nullptr;
				}

				UINT diffSlot = 0u;
				if (wantAlpha && !RegisterSourceTexture(diffuseTex, diffSlot)) {
					sShadowKeepScratch.push_back(g);
					fallbackStat++;
					continue;
				}

				const NiStencilProperty* stencil = (const NiStencilProperty*)g->propertyState.m_spStencilProperty;
				const bool drawBoth = stencil && stencil->GetDrawMode() == NiStencilProperty::DRAW_BOTH;
				const bool drawCw   = stencil && stencil->GetDrawMode() == NiStencilProperty::DRAW_CW;

				if (!isSkinned) {
					if (instBase + (UInt32)sShadowInstScratch.size() + 1u > kMaxShadowInstances) {
						sShadowKeepScratch.push_back(g);
						fallbackStat++;
						continue;
					}
					const CachedMesh* mesh = nullptr;
					{
						auto rit = sFrameShadowRigidCache.find(gd->m_pkBuffData);
						if (rit != sFrameShadowRigidCache.end()) {
							mesh = rit->second;
							mesh->lastUsedFrame = sInnerFrameSeq;
						} else {
							mesh = GetOrUploadMesh(gd->m_pkBuffData, false, 0u, 0u, sShadowBudgetMeshes, sShadowBudgetBytes);
							if (mesh) sFrameShadowRigidCache.emplace(gd->m_pkBuffData, mesh);
						}
					}
					if (!mesh) {
						sShadowKeepScratch.push_back(g);
						fallbackStat++;
						continue;
					}

					const NiTransform& xf = g->m_worldTransform;
					const float sc = xf.scale;
					const auto& r = xf.rot.data;
					const float det =
						r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) -
						r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
						r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
					const bool flipped = ((det * sc) < 0.0f) != drawCw;
					const int bucket = (wantAlpha ? 2 : 0) + ((twoSided || drawBoth || flipped) ? 1 : 0);

					GpuShadowInstance inst = {};
					inst.row0[0] = r[0][0] * sc; inst.row0[1] = r[0][1] * sc; inst.row0[2] = r[0][2] * sc;
					inst.row0[3] = (float)((double)xf.pos.x - cam[0]);
					inst.row1[0] = r[1][0] * sc; inst.row1[1] = r[1][1] * sc; inst.row1[2] = r[1][2] * sc;
					inst.row1[3] = (float)((double)xf.pos.y - cam[1]);
					inst.row2[0] = r[2][0] * sc; inst.row2[1] = r[2][1] * sc; inst.row2[2] = r[2][2] * sc;
					inst.row2[3] = (float)((double)xf.pos.z - cam[2]);
					if (!isCube && landDrop > 0.0f && landSet && landSet->count(g) != 0)
						inst.row2[3] -= landDrop;
					inst.info[0] = 0u;
					inst.info[1] = diffSlot;

					const UInt32 globalInstIdx = instBase + (UInt32)sShadowInstScratch.size();
					sShadowInstScratch.push_back(inst);
					sShadowIndBuckets[bucket].push_back({ mesh->indexCount, 1u, mesh->firstIndex, (SInt32)mesh->vertexOffset, globalInstIdx });
					sShadowClaimedScratch[passIdx].push_back(g);
					claimedStat++;
				} else {
					const int bucket = (wantAlpha ? 2 : 0) + ((twoSided || drawBoth || drawCw) ? 1 : 0);
					auto cachedIt = sFrameShadowSkinCache.find(skin);
					if (cachedIt != sFrameShadowSkinCache.end()) {
						const CachedShadowSkin& cs = cachedIt->second;
						if (instBase + (UInt32)sShadowInstScratch.size() + cs.partCount > kMaxShadowInstances) {
							sShadowKeepScratch.push_back(g);
							fallbackStat++;
							continue;
						}
						for (UInt32 i = 0; i < cs.partCount; i++) {
							GpuShadowInstance inst = {};
							inst.row0[0] = 1.0f; inst.row1[1] = 1.0f; inst.row2[2] = 1.0f;
							inst.info[0] = kFlagSkinned;
							inst.info[1] = diffSlot;
							inst.info[2] = cs.partBoneBase[i];
							const UInt32 globalInstIdx = instBase + (UInt32)sShadowInstScratch.size();
							sShadowInstScratch.push_back(inst);
							sShadowIndBuckets[bucket].push_back({ cs.meshes[i]->indexCount, 1u, cs.meshes[i]->firstIndex, (SInt32)cs.meshes[i]->vertexOffset, globalInstIdx });
						}
						sShadowClaimedScratch[passIdx].push_back(g);
						claimedStat++;
						skinnedStat++;
						continue;
					}

					SkinnedPrep skinPrep;
					if (!PrepareSkinnedPartitions(skin, cam, false, skinPrep)) {
						if (!skinPrep.unrenderable) {
							sShadowKeepScratch.push_back(g);
							fallbackStat++;
						}
						continue;
					}
					if (instBase + (UInt32)sShadowInstScratch.size() + skinPrep.partCount > kMaxShadowInstances ||
						boneBase + (UInt32)(sShadowBoneScratch.size() / 12u) + skinPrep.totalBones > kMaxShadowBones) {
						sShadowKeepScratch.push_back(g);
						fallbackStat++;
						continue;
					}
					bool meshOk = true;
					for (UInt32 i = 0; i < skinPrep.partCount; i++) {
						const NiSkinPartition::Partition* part = skinPrep.parts[i];
						skinPrep.meshes[i] = GetOrUploadMesh(part->BuffData, true, part->Bones, part->BonesPerVertex ? part->BonesPerVertex : 4u, sShadowBudgetMeshes, sShadowBudgetBytes);
						if (!skinPrep.meshes[i]) { meshOk = false; break; }
					}
					if (!meshOk) {
						sShadowKeepScratch.push_back(g);
						fallbackStat++;
						continue;
					}

					CachedShadowSkin newCached = {};
					newCached.partCount = skinPrep.partCount;
					for (UInt32 i = 0; i < skinPrep.partCount; i++) {
						const NiSkinPartition::Partition* part = skinPrep.parts[i];
						const CachedMesh* pm = skinPrep.meshes[i];
						const UInt32 partBoneBase = boneBase + (UInt32)(sShadowBoneScratch.size() / 12u);
						for (UInt32 b = 0; b < part->Bones; b++) {
							const float* srcM = &sTmpSkinBones[(size_t)part->pBones[b] * 12u];
							sShadowBoneScratch.insert(sShadowBoneScratch.end(), srcM, srcM + 12);
						}

						newCached.meshes[i]       = pm;
						newCached.partBoneBase[i] = partBoneBase;

						GpuShadowInstance inst = {};
						inst.row0[0] = 1.0f; inst.row1[1] = 1.0f; inst.row2[2] = 1.0f;
						inst.info[0] = kFlagSkinned;
						inst.info[1] = diffSlot;
						inst.info[2] = partBoneBase;

						const UInt32 globalInstIdx = instBase + (UInt32)sShadowInstScratch.size();
						sShadowInstScratch.push_back(inst);
						sShadowIndBuckets[bucket].push_back({ pm->indexCount, 1u, pm->firstIndex, (SInt32)pm->vertexOffset, globalInstIdx });
					}
					sPendingShadowSkins.emplace_back(skin, newCached);
					sShadowClaimedScratch[passIdx].push_back(g);
					claimedStat++;
					skinnedStat++;
				}
			}

			for (auto it = sShadowKeepScratch.rbegin(); it != sShadowKeepScratch.rend(); ++it)
				pass->GeometryList.push(*it);
		};

		processPass(0, opaquePass,  false, false);
		processPass(1, alphaPass,   true,  false);
		processPass(2, skinnedPass, false, true);

		UINT bucketOffset[4] = {};
		UINT bucketCount[4]  = {};
		UINT totalCmds = 0u;
		for (int b = 0; b < 4; b++) {
			bucketOffset[b] = sShadowIndCursor + totalCmds;
			bucketCount[b]  = (UINT)sShadowIndBuckets[b].size();
			totalCmds += bucketCount[b];
		}

		auto restoreClaimedCasters = [&]() {
			RenderPass* passes[3] = { opaquePass, alphaPass, skinnedPass };
			for (int p = 0; p < 3; p++) {
				if (!passes[p]) continue;
				const UInt32 restored = (UInt32)sShadowClaimedScratch[p].size();
				for (auto it = sShadowClaimedScratch[p].rbegin(); it != sShadowClaimedScratch[p].rend(); ++it) {
					passes[p]->GeometryList.push(*it);
					fallbackStat++;
				}
				claimedStat = (claimedStat >= restored) ? (claimedStat - restored) : 0u;
				if (p == 2) skinnedStat = (skinnedStat >= restored) ? (skinnedStat - restored) : 0u;
				sShadowClaimedScratch[p].clear();
			}
			sShadowInstScratch.clear();
			sShadowBoneScratch.clear();
			sPendingShadowSkins.clear();
			for (auto& b : sShadowIndBuckets) b.clear();
		};

		if (totalCmds > 0u && sShadowIndCursor + totalCmds <= kMaxShadowInstances) {
			ID3D9NvrExt* ext = DxvkCompute::Extension();
			sShadowIndPackScratch.clear();
			if (sShadowIndPackScratch.capacity() < totalCmds) sShadowIndPackScratch.reserve(totalCmds);
			for (int b = 0; b < 4; b++) {
				if (!sShadowIndBuckets[b].empty())
					sShadowIndPackScratch.insert(sShadowIndPackScratch.end(), sShadowIndBuckets[b].begin(), sShadowIndBuckets[b].end());
			}

			bool uploadOk = UploadBufferChunked(ext, sShadowInstBuf,
				instBase * (UINT)sizeof(GpuShadowInstance),
				sShadowInstScratch.data(),
				(UINT)(sShadowInstScratch.size() * sizeof(GpuShadowInstance)));
			if (uploadOk && !sShadowBoneScratch.empty()) {
				uploadOk = UploadBufferChunked(ext, sShadowBoneBuf,
					boneBase * 12u * (UINT)sizeof(float),
					sShadowBoneScratch.data(),
					(UINT)(sShadowBoneScratch.size() * sizeof(float)));
			}
			if (uploadOk) {
				uploadOk = UploadBufferChunked(ext, sShadowIndBuf,
					sShadowIndCursor * (UINT)sizeof(DrawIndexedIndirectCmd),
					sShadowIndPackScratch.data(),
					totalCmds * (UINT)sizeof(DrawIndexedIndirectCmd));
			}

			if (uploadOk) {
				sShadowInstCursor += (UInt32)sShadowInstScratch.size();
				sShadowBoneCursor += (UInt32)(sShadowBoneScratch.size() / 12u);
				sShadowIndCursor  += totalCmds;
				for (const auto& kv : sPendingShadowSkins)
					sFrameShadowSkinCache[kv.first] = kv.second;

				ShadowPushData sunPc = {};
				CubeShadowPushData cubePc = {};
				const void* pushPtr = nullptr;
				UINT pushSize = 0u;
				if (!isCube) {
					for (int c = 0; c < 4; c++) {
						sunPc.vpRows[c][0] = lightVP.m[0][c];
						sunPc.vpRows[c][1] = lightVP.m[1][c];
						sunPc.vpRows[c][2] = lightVP.m[2][c];
						sunPc.vpRows[c][3] = lightVP.m[3][c];
					}
					sunPc.meta[0] = sShadowInstCursor;
					sunPc.meta[1] = kMaxVertices;
					pushPtr = &sunPc;
					pushSize = sizeof(sunPc);
				} else {
					for (int c = 0; c < 4; c++) {
						cubePc.vpRows[c][0] = lightVP.m[0][c];
						cubePc.vpRows[c][1] = lightVP.m[1][c];
						cubePc.vpRows[c][2] = lightVP.m[2][c];
						cubePc.vpRows[c][3] = lightVP.m[3][c];
					}
					cubePc.lightPosRange[0] = eyeRel.x;
					cubePc.lightPosRange[1] = eyeRel.y;
					cubePc.lightPosRange[2] = eyeRel.z;
					cubePc.lightPosRange[3] = 1.0f / (std::max)(cubeRange, 1.0e-4f);
					cubePc.meta[0] = sShadowInstCursor;
					pushPtr = &cubePc;
					pushSize = sizeof(cubePc);
				}

				NVR_EXT_DEPTH_STENCIL dsDesc = {};
				dsDesc.pResource        = ds.ptr;
				dsDesc.DepthTest        = TRUE;
				dsDesc.DepthWrite       = TRUE;
				dsDesc.DepthCompare     = NVR_EXT_COMPARE_LESS_EQUAL;
				dsDesc.StencilReadMask  = 0xFFu;
				dsDesc.StencilWriteMask = 0xFFu;

				NVR_EXT_BINDLESS_DRAW_DESC drawDesc = {};
				drawDesc.TargetCount        = 1u;
				drawDesc.Targets[0]         = { rt0.ptr, 0, 0, FALSE };
				drawDesc.pDepthStencil      = &dsDesc;
				drawDesc.ViewportX          = (INT)vp.X;
				drawDesc.ViewportY          = (INT)vp.Y;
				drawDesc.ViewportWidth      = vp.Width;
				drawDesc.ViewportHeight     = vp.Height;
				drawDesc.Multisample        = (d0.MultiSampleType != D3DMULTISAMPLE_NONE) ? TRUE : FALSE;
				drawDesc.StorageBufferCount = 3u;
				drawDesc.pStorageBuffers[0] = sShadowInstBuf;
				drawDesc.pStorageBuffers[1] = sVertexBuf;
				drawDesc.pStorageBuffers[2] = sShadowBoneBuf;
				drawDesc.pIndexBuffer       = sIndexBuf;
				drawDesc.pIndirectArgs      = sShadowIndBuf;
				drawDesc.IndirectStride     = sizeof(DrawIndexedIndirectCmd);
				drawDesc.pCountBuffer       = nullptr;
				drawDesc.pPushData          = pushPtr;
				drawDesc.PushDataSize       = pushSize;

				for (int b = 0; b < 4; b++) {
					if (bucketCount[b] == 0u) continue;
					drawDesc.pPipeline      = (b < 2) ? opaquePipe : alphaPipe;
					drawDesc.CullMode       = (b & 1) ? NVR_EXT_CULL_NONE : NVR_EXT_CULL_BACK;
					drawDesc.IndirectOffset = bucketOffset[b] * (UINT)sizeof(DrawIndexedIndirectCmd);
					drawDesc.MaxDrawCount   = bucketCount[b];
					const HRESULT hrDraw = sBindless->DrawBindlessIndirectCount(&drawDesc);
					if (FAILED(hrDraw)) {
						static bool sWarnedShadowDraw = false;
						if (!sWarnedShadowDraw) {
							sWarnedShadowDraw = true;
							Logger::Log("[WARNING] GpuDrivenWorld: shadow DrawBindlessIndirectCount failed (hr=0x%08lX)", hrDraw);
						}
					}
				}
			} else {
				restoreClaimedCasters();
				static bool sWarnedShadowUpload = false;
				if (!sWarnedShadowUpload) {
					sWarnedShadowUpload = true;
					Logger::Log("[WARNING] GpuDrivenWorld: shadow buffer upload failed");
				}
			}
		} else if (totalCmds > 0u) {
			restoreClaimedCasters();
			static bool sWarnedShadowCap = false;
			if (!sWarnedShadowCap) {
				sWarnedShadowCap = true;
				Logger::Log("[WARNING] GpuDrivenWorld: shadow indirect capacity reached (%u + %u > %u), falling back to D3D9",
					sShadowIndCursor, totalCmds, kMaxShadowInstances);
			}
		}

		if (wantOuterSun && sShadowInstCursor < kMaxShadowInstances && sShadowIndCursor < kMaxShadowInstances) {
			ID3D9NvrExtBuffer* outerVB = OuterRingLod::GetVertexBuffer();
			ID3D9NvrExtBuffer* outerIB = OuterRingLod::GetIndexBuffer();
			const UInt32 outerInstBase = sShadowInstCursor;
			const UInt32 outerIndBase  = sShadowIndCursor;
			const UInt32 remain = (std::min)(kMaxShadowInstances - outerInstBase, kMaxShadowInstances - outerIndBase);
			float vpRows[4][4];
			for (int c = 0; c < 4; c++) {
				vpRows[c][0] = lightVP.m[0][c];
				vpRows[c][1] = lightVP.m[1][c];
				vpRows[c][2] = lightVP.m[2][c];
				vpRows[c][3] = lightVP.m[3][c];
			}
			sShadowInstScratch.clear();
			for (auto& b : sShadowIndBuckets) b.clear();
			const float effMinRadius = (std::max)(sunMinRadius, (sunCascadeIdx >= 3) ? 24.0f : 8.0f);
			OuterRingLod::BuildSunShadowInstances(cam, vpRows, effMinRadius, twoSided, landDrop,
				outerInstBase, remain, sShadowInstScratch, sShadowIndBuckets, sunCascadeIdx);

			UINT outerBucketOffset[4] = {};
			UINT outerBucketCount[4]  = {};
			UINT outerCmds = 0u;
			for (int b = 0; b < 4; b++) {
				outerBucketOffset[b] = outerIndBase + outerCmds;
				outerBucketCount[b]  = (UINT)sShadowIndBuckets[b].size();
				outerCmds += outerBucketCount[b];
			}
			if (outerCmds > 0u && outerIndBase + outerCmds <= kMaxShadowInstances) {
				ID3D9NvrExt* ext = DxvkCompute::Extension();
				sShadowIndPackScratch.clear();
				if (sShadowIndPackScratch.capacity() < outerCmds) sShadowIndPackScratch.reserve(outerCmds);
				for (int b = 0; b < 4; b++) {
					if (!sShadowIndBuckets[b].empty())
						sShadowIndPackScratch.insert(sShadowIndPackScratch.end(), sShadowIndBuckets[b].begin(), sShadowIndBuckets[b].end());
				}
				bool upOk = UploadBufferChunked(ext, sShadowInstBuf,
					outerInstBase * (UINT)sizeof(GpuShadowInstance),
					sShadowInstScratch.data(),
					(UINT)(sShadowInstScratch.size() * sizeof(GpuShadowInstance)));
				if (upOk) {
					upOk = UploadBufferChunked(ext, sShadowIndBuf,
						outerIndBase * (UINT)sizeof(DrawIndexedIndirectCmd),
						sShadowIndPackScratch.data(),
						outerCmds * (UINT)sizeof(DrawIndexedIndirectCmd));
				}
				if (upOk && sOuterShadowOpaquePipe && sOuterShadowAlphaPipe) {
					sShadowInstCursor += (UInt32)sShadowInstScratch.size();
					sShadowIndCursor  += outerCmds;
					claimedStat += outerCmds;

					ShadowPushData outerPc = {};
					std::memcpy(outerPc.vpRows, vpRows, sizeof(vpRows));
					outerPc.meta[0] = sShadowInstCursor;
					outerPc.meta[1] = (UInt32)(outerVB->GetSize() / 32ull);

					NVR_EXT_DEPTH_STENCIL odsDesc = {};
					odsDesc.pResource        = ds.ptr;
					odsDesc.DepthTest        = TRUE;
					odsDesc.DepthWrite       = TRUE;
					odsDesc.DepthCompare     = NVR_EXT_COMPARE_LESS_EQUAL;
					odsDesc.StencilReadMask  = 0xFFu;
					odsDesc.StencilWriteMask = 0xFFu;

					NVR_EXT_BINDLESS_DRAW_DESC odrawDesc = {};
					odrawDesc.TargetCount        = 1u;
					odrawDesc.Targets[0]         = { rt0.ptr, 0, 0, FALSE };
					odrawDesc.pDepthStencil      = &odsDesc;
					odrawDesc.ViewportX          = (INT)vp.X;
					odrawDesc.ViewportY          = (INT)vp.Y;
					odrawDesc.ViewportWidth      = vp.Width;
					odrawDesc.ViewportHeight     = vp.Height;
					odrawDesc.Multisample        = (d0.MultiSampleType != D3DMULTISAMPLE_NONE) ? TRUE : FALSE;
					odrawDesc.StorageBufferCount = 3u;
					odrawDesc.pStorageBuffers[0] = sShadowInstBuf;
					odrawDesc.pStorageBuffers[1] = outerVB;
					odrawDesc.pStorageBuffers[2] = sShadowBoneBuf;
					odrawDesc.pIndexBuffer       = outerIB;
					odrawDesc.pIndirectArgs      = sShadowIndBuf;
					odrawDesc.IndirectStride     = sizeof(DrawIndexedIndirectCmd);
					odrawDesc.pCountBuffer       = nullptr;
					odrawDesc.pPushData          = &outerPc;
					odrawDesc.PushDataSize       = sizeof(outerPc);

					for (int b = 0; b < 4; b++) {
						if (outerBucketCount[b] == 0u) continue;
						odrawDesc.pPipeline      = (b < 2) ? sOuterShadowOpaquePipe : sOuterShadowAlphaPipe;
						odrawDesc.CullMode       = (b & 1) ? NVR_EXT_CULL_NONE : NVR_EXT_CULL_BACK;
						odrawDesc.IndirectOffset = outerBucketOffset[b] * (UINT)sizeof(DrawIndexedIndirectCmd);
						odrawDesc.MaxDrawCount   = outerBucketCount[b];
						const HRESULT hrOuterDraw = sBindless->DrawBindlessIndirectCount(&odrawDesc);
						if (FAILED(hrOuterDraw)) {
							static bool sWarnedOuterShadowDraw = false;
							if (!sWarnedOuterShadowDraw) {
								sWarnedOuterShadowDraw = true;
								Logger::Log("[WARNING] GpuDrivenWorld: outer shadow DrawBindlessIndirectCount failed (hr=0x%08lX)", hrOuterDraw);
							}
						}
					}
				}
			}
		}

		LARGE_INTEGER t1;
		QueryPerformanceCounter(&t1);
		const float ms = sQpcInvMs > 0.0 ? (float)((double)(t1.QuadPart - t0.QuadPart) * sQpcInvMs) : 0.0f;
		if (!isCube) {
			sShadowMs += ms;
			sShadowMsSum += ms;
			sShadowCascades++;
			Stats.shadowClaimed  = sShadowClaimed;
			Stats.shadowSkinned  = sShadowSkinned;
			Stats.shadowFallback = sShadowFallback;
			Stats.shadowCascades = sShadowCascades;
			Stats.shadowMs       = sShadowMs;
		} else {
			sCubeMs += ms;
			sCubeMsSum += ms;
			sCubeFaces++;
			Stats.cubeClaimed  = sCubeClaimed;
			Stats.cubeSkinned  = sCubeSkinned;
			Stats.cubeFallback = sCubeFallback;
			Stats.cubeFaces    = sCubeFaces;
			Stats.cubeMs       = sCubeMs;
		}
		Stats.cachedMeshes = (unsigned)sMeshCache.size();
		Stats.textureSlots = sTextureSlots;
		Stats.texRegCalls  = sTexRegCalls;
		Stats.texCacheHits = sTexCacheHits;
	}
} // anonymous namespace

void RenderSunShadowPass(
	IDirect3DDevice9* dev,
	const D3DXMATRIX& lightVP,
	const D3DVIEWPORT9& vp,
	RenderPass* opaquePass,
	RenderPass* alphaPass,
	RenderPass* skinnedPass,
	bool twoSided,
	bool skinnedAlphaTest,
	float landDrop,
	const std::unordered_set<NiGeometry*>& landSet,
	int sunCascadeIdx,
	float sunMinRadius) {
	static const D3DXVECTOR3 kZero(0.0f, 0.0f, 0.0f);
	RenderShadowPassInternal(dev, lightVP, vp, opaquePass, alphaPass, skinnedPass,
		twoSided, skinnedAlphaTest, landDrop, &landSet, false, kZero, 0.0f, false,
		sunCascadeIdx, sunMinRadius);
}

void RenderCubeShadowPass(
	IDirect3DDevice9* dev,
	const D3DXMATRIX& faceVP,
	const D3DXVECTOR3& eyeRel,
	float cubeRange,
	const D3DVIEWPORT9& vp,
	RenderPass* opaquePass,
	RenderPass* alphaPass,
	RenderPass* skinnedPass,
	bool twoSided,
	bool skinnedAlphaTest,
	bool minBlend) {
	RenderShadowPassInternal(dev, faceVP, vp, opaquePass, alphaPass, skinnedPass,
		twoSided, skinnedAlphaTest, 0.0f, nullptr, true, eyeRel, cubeRange, minBlend);
}

void RenderReflCubePass(
	IDirect3DDevice9* dev,
	const D3DXMATRIX& faceVP,
	const D3DXVECTOR4 psConsts[13],
	const D3DVIEWPORT9& vp,
	RenderPass* opaquePass,
	RenderPass* alphaPass,
	RenderPass* skinnedPass,
	bool twoSided,
	bool skinnedAlphaTest) {
	if (!sWanted || !dev || !TheRenderManager || !psConsts) return;
	if ((!opaquePass || opaquePass->GeometryList.empty()) &&
		(!alphaPass || alphaPass->GeometryList.empty()) &&
		(!skinnedPass || skinnedPass->GeometryList.empty())) {
		return;
	}
	if (!EnsureInitialized() || !sReflCubeReady || !vp.Width || !vp.Height) return;
	if (!sReflCubeOpaquePipe || !sReflCubeAlphaPipe || !sReflCubeParamsBuf) return;

	ComPtr<IDirect3DSurface9> rt0, ds;
	if (FAILED(dev->GetRenderTarget(0, &rt0.ptr)) || !rt0.ptr) return;
	if (FAILED(dev->GetDepthStencilSurface(&ds.ptr)) || !ds.ptr) return;
	D3DSURFACE_DESC d0 = {};
	if (FAILED(rt0.ptr->GetDesc(&d0))) return;

	const double cam[3] = {
		TheRenderManager->CameraPosition.x,
		TheRenderManager->CameraPosition.y,
		TheRenderManager->CameraPosition.z
	};
	const UInt32 instBase = sShadowInstCursor;
	const UInt32 boneBase = sShadowBoneCursor;

	sShadowInstScratch.clear();
	sShadowBoneScratch.clear();
	sPendingShadowSkins.clear();
	for (auto& b : sShadowIndBuckets) b.clear();

	UInt32 claimedCount = 0u;
	UInt32 fallbackCount = 0u;
	UInt32 fbVt = 0u, fbSkin = 0u, fbNoPpl = 0u, fbTex = 0u, fbMesh = 0u, fbCap = 0u;

	auto processPass = [&](RenderPass* pass, bool forceAlpha, bool expectSkinned) {
		if (!pass || pass->GeometryList.empty()) return;
		sShadowPopScratch.clear();
		sShadowKeepScratch.clear();
		while (!pass->GeometryList.empty()) {
			NiGeometry* g = pass->GeometryList.top();
			pass->GeometryList.pop();
			if (g) sShadowPopScratch.push_back(g);
		}

		for (NiGeometry* g : sShadowPopScratch) {
			const UInt32 vt = *(const UInt32*)g;
			if (vt != kVtblTriShape && vt != kVtblTriStrips) {
				sShadowKeepScratch.push_back(g);
				fallbackCount++;
				fbVt++;
				continue;
			}
			const NiGeometryData* gd = g->geomData;
			const UInt32 dvt = gd ? *(const UInt32*)gd : 0u;
			if (dvt != kVtblTriShapeData && dvt != kVtblTriStripsData) {
				sShadowKeepScratch.push_back(g);
				fallbackCount++;
				fbVt++;
				continue;
			}
			if (g->m_controller != nullptr) {
				sShadowKeepScratch.push_back(g);
				fallbackCount++;
				fbMesh++;
				continue;
			}

			NiSkinInstance* skin = g->skinInstance;
			const bool isSkinned = (skin != nullptr);
			if (isSkinned != expectSkinned) {
				sShadowKeepScratch.push_back(g);
				fallbackCount++;
				fbSkin++;
				continue;
			}

			const BSShaderProperty* shade = (const BSShaderProperty*)g->propertyState.m_spShadeProperty;
			const UInt32 shadeVt = shade ? *(const UInt32*)shade : 0u;
			if (shadeVt != kVtblPPLighting && shadeVt != 0x010B9910u) {
				sShadowKeepScratch.push_back(g);
				fallbackCount++;
				fbNoPpl++;
				continue;
			}
			const BSShaderPPLightingProperty* pp = (const BSShaderPPLightingProperty*)shade;
			NiSourceTexture* diffuseTex = pp->ppTextures[0] ? *pp->ppTextures[0] : nullptr;

			bool wantAlpha = false;
			if (forceAlpha) {
				wantAlpha = (diffuseTex != nullptr);
			} else if (isSkinned && skinnedAlphaTest) {
				const NiAlphaProperty* alpha = g->propertyState.m_spAlphaProperty;
				wantAlpha = alpha &&
					(alpha->flags & (NiAlphaProperty::ALPHA_BLEND_MASK | NiAlphaProperty::TEST_ENABLE_MASK)) != 0u &&
					diffuseTex != nullptr;
			}

			UINT diffSlot = 0u;
			if (diffuseTex && !RegisterSourceTexture(diffuseTex, diffSlot)) {
				sShadowKeepScratch.push_back(g);
				fallbackCount++;
				fbTex++;
				continue;
			}

			UINT glowSlot = 0u;
			if ((shade->ulFlags[0] & (BSShaderProperty::Hair | BSShaderProperty::FaceGen)) == 0u && shade->uiShaderIndex != 0xEu) {
				NiSourceTexture* glowTex = pp->ppTextures[2] ? *pp->ppTextures[2] : nullptr;
				if (glowTex && !RegisterSourceTexture(glowTex, glowSlot)) {
					sShadowKeepScratch.push_back(g);
					fallbackCount++;
					fbTex++;
					continue;
				}
			}

			const NiStencilProperty* stencil = (const NiStencilProperty*)g->propertyState.m_spStencilProperty;
			const bool drawBoth = stencil && stencil->GetDrawMode() == NiStencilProperty::DRAW_BOTH;
			const bool drawCw   = stencil && stencil->GetDrawMode() == NiStencilProperty::DRAW_CW;

			if (!isSkinned) {
				if (instBase + (UInt32)sShadowInstScratch.size() + 1u > kMaxShadowInstances) {
					sShadowKeepScratch.push_back(g);
					fallbackCount++;
					fbCap++;
					continue;
				}
				const CachedMesh* mesh = nullptr;
				{
					auto rit = sFrameShadowRigidCache.find(gd->m_pkBuffData);
					if (rit != sFrameShadowRigidCache.end()) {
						mesh = rit->second;
						mesh->lastUsedFrame = sInnerFrameSeq;
					} else {
						mesh = GetOrUploadMesh(gd->m_pkBuffData, false, 0u, 0u, sShadowBudgetMeshes, sShadowBudgetBytes);
						if (mesh) sFrameShadowRigidCache.emplace(gd->m_pkBuffData, mesh);
					}
				}
				if (!mesh) {
					sShadowKeepScratch.push_back(g);
					fallbackCount++;
					fbMesh++;
					continue;
				}

				const NiTransform& xf = g->m_worldTransform;
				const float sc = xf.scale;
				const auto& r = xf.rot.data;
				const float det =
					r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) -
					r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
					r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
				const bool flipped = ((det * sc) < 0.0f) != drawCw;
				const int bucket = (wantAlpha ? 2 : 0) + ((twoSided || drawBoth || flipped) ? 1 : 0);

				GpuShadowInstance inst = {};
				inst.row0[0] = r[0][0] * sc; inst.row0[1] = r[0][1] * sc; inst.row0[2] = r[0][2] * sc;
				inst.row0[3] = (float)((double)xf.pos.x - cam[0]);
				inst.row1[0] = r[1][0] * sc; inst.row1[1] = r[1][1] * sc; inst.row1[2] = r[1][2] * sc;
				inst.row1[3] = (float)((double)xf.pos.y - cam[1]);
				inst.row2[0] = r[2][0] * sc; inst.row2[1] = r[2][1] * sc; inst.row2[2] = r[2][2] * sc;
				inst.row2[3] = (float)((double)xf.pos.z - cam[2]);
				inst.info[0] = 0u;
				inst.info[1] = diffSlot;
				inst.info[3] = glowSlot;

				const UInt32 globalInstIdx = instBase + (UInt32)sShadowInstScratch.size();
				sShadowInstScratch.push_back(inst);
				sShadowIndBuckets[bucket].push_back({ mesh->indexCount, 1u, mesh->firstIndex, (SInt32)mesh->vertexOffset, globalInstIdx });
				claimedCount++;
			} else {
				const int bucket = (wantAlpha ? 2 : 0) + ((twoSided || drawBoth || drawCw) ? 1 : 0);
				auto cachedIt = sFrameShadowSkinCache.find(skin);
				if (cachedIt != sFrameShadowSkinCache.end()) {
					const CachedShadowSkin& cs = cachedIt->second;
					if (instBase + (UInt32)sShadowInstScratch.size() + cs.partCount > kMaxShadowInstances) {
						sShadowKeepScratch.push_back(g);
						fallbackCount++;
						fbCap++;
						continue;
					}
					for (UInt32 i = 0; i < cs.partCount; i++) {
						GpuShadowInstance inst = {};
						inst.row0[0] = 1.0f; inst.row1[1] = 1.0f; inst.row2[2] = 1.0f;
						inst.info[0] = kFlagSkinned;
						inst.info[1] = diffSlot;
						inst.info[2] = cs.partBoneBase[i];
						inst.info[3] = glowSlot;
						const UInt32 globalInstIdx = instBase + (UInt32)sShadowInstScratch.size();
						sShadowInstScratch.push_back(inst);
						sShadowIndBuckets[bucket].push_back({ cs.meshes[i]->indexCount, 1u, cs.meshes[i]->firstIndex, (SInt32)cs.meshes[i]->vertexOffset, globalInstIdx });
					}
					claimedCount++;
					continue;
				}

				SkinnedPrep skinPrep;
				if (!PrepareSkinnedPartitions(skin, cam, false, skinPrep)) {
					if (!skinPrep.unrenderable) {
						sShadowKeepScratch.push_back(g);
						fallbackCount++;
						fbSkin++;
					}
					continue;
				}
				if (instBase + (UInt32)sShadowInstScratch.size() + skinPrep.partCount > kMaxShadowInstances ||
					boneBase + (UInt32)(sShadowBoneScratch.size() / 12u) + skinPrep.totalBones > kMaxShadowBones) {
					sShadowKeepScratch.push_back(g);
					fallbackCount++;
					fbCap++;
					continue;
				}
				bool meshOk = true;
				for (UInt32 i = 0; i < skinPrep.partCount; i++) {
					const NiSkinPartition::Partition* part = skinPrep.parts[i];
					skinPrep.meshes[i] = GetOrUploadMesh(part->BuffData, true, part->Bones, part->BonesPerVertex ? part->BonesPerVertex : 4u, sShadowBudgetMeshes, sShadowBudgetBytes);
					if (!skinPrep.meshes[i]) { meshOk = false; break; }
				}
				if (!meshOk) {
					sShadowKeepScratch.push_back(g);
					fallbackCount++;
					fbMesh++;
					continue;
				}

				CachedShadowSkin newCached = {};
				newCached.partCount = skinPrep.partCount;
				for (UInt32 i = 0; i < skinPrep.partCount; i++) {
					const NiSkinPartition::Partition* part = skinPrep.parts[i];
					const CachedMesh* pm = skinPrep.meshes[i];
					const UInt32 partBoneBase = boneBase + (UInt32)(sShadowBoneScratch.size() / 12u);
					for (UInt32 b = 0; b < part->Bones; b++) {
						const float* srcM = &sTmpSkinBones[(size_t)part->pBones[b] * 12u];
						sShadowBoneScratch.insert(sShadowBoneScratch.end(), srcM, srcM + 12);
					}

					newCached.meshes[i]       = pm;
					newCached.partBoneBase[i] = partBoneBase;

					GpuShadowInstance inst = {};
					inst.row0[0] = 1.0f; inst.row1[1] = 1.0f; inst.row2[2] = 1.0f;
					inst.info[0] = kFlagSkinned;
					inst.info[1] = diffSlot;
					inst.info[2] = partBoneBase;
					inst.info[3] = glowSlot;

					const UInt32 globalInstIdx = instBase + (UInt32)sShadowInstScratch.size();
					sShadowInstScratch.push_back(inst);
					sShadowIndBuckets[bucket].push_back({ pm->indexCount, 1u, pm->firstIndex, (SInt32)pm->vertexOffset, globalInstIdx });
				}
				sPendingShadowSkins.emplace_back(skin, newCached);
				claimedCount++;
			}
		}

		for (auto it = sShadowKeepScratch.rbegin(); it != sShadowKeepScratch.rend(); ++it)
			pass->GeometryList.push(*it);
	};

	processPass(opaquePass,  false, false);
	processPass(alphaPass,   true,  false);
	processPass(skinnedPass, false, true);

	UINT bucketOffset[4] = {};
	UINT bucketCount[4]  = {};
	UINT totalCmds = 0u;
	for (int b = 0; b < 4; b++) {
		bucketOffset[b] = sShadowIndCursor + totalCmds;
		bucketCount[b]  = (UINT)sShadowIndBuckets[b].size();
		totalCmds += bucketCount[b];
	}

	if (totalCmds > 0u && sShadowIndCursor + totalCmds <= kMaxShadowInstances) {
		ID3D9NvrExt* ext = DxvkCompute::Extension();
		sShadowIndPackScratch.clear();
		if (sShadowIndPackScratch.capacity() < totalCmds) sShadowIndPackScratch.reserve(totalCmds);
		for (int b = 0; b < 4; b++) {
			if (!sShadowIndBuckets[b].empty())
				sShadowIndPackScratch.insert(sShadowIndPackScratch.end(), sShadowIndBuckets[b].begin(), sShadowIndBuckets[b].end());
		}

		bool uploadOk = SUCCEEDED(ext->UpdateBuffer(sReflCubeParamsBuf, 0u, 13u * 16u, psConsts));
		if (uploadOk) {
			uploadOk = UploadBufferChunked(ext, sShadowInstBuf,
				instBase * (UINT)sizeof(GpuShadowInstance),
				sShadowInstScratch.data(),
				(UINT)(sShadowInstScratch.size() * sizeof(GpuShadowInstance)));
		}
		if (uploadOk && !sShadowBoneScratch.empty()) {
			uploadOk = UploadBufferChunked(ext, sShadowBoneBuf,
				boneBase * 12u * (UINT)sizeof(float),
				sShadowBoneScratch.data(),
				(UINT)(sShadowBoneScratch.size() * sizeof(float)));
		}
		if (uploadOk) {
			uploadOk = UploadBufferChunked(ext, sShadowIndBuf,
				sShadowIndCursor * (UINT)sizeof(DrawIndexedIndirectCmd),
				sShadowIndPackScratch.data(),
				totalCmds * (UINT)sizeof(DrawIndexedIndirectCmd));
		}

		if (uploadOk) {
			sShadowInstCursor += (UInt32)sShadowInstScratch.size();
			sShadowBoneCursor += (UInt32)(sShadowBoneScratch.size() / 12u);
			sShadowIndCursor  += totalCmds;
			for (const auto& kv : sPendingShadowSkins)
				sFrameShadowSkinCache[kv.first] = kv.second;

			ShadowPushData pc = {};
			for (int c = 0; c < 4; c++) {
				pc.vpRows[c][0] = faceVP.m[0][c];
				pc.vpRows[c][1] = faceVP.m[1][c];
				pc.vpRows[c][2] = faceVP.m[2][c];
				pc.vpRows[c][3] = faceVP.m[3][c];
			}
			pc.meta[0] = sShadowInstCursor;

			NVR_EXT_DEPTH_STENCIL dsDesc = {};
			dsDesc.pResource        = ds.ptr;
			dsDesc.DepthTest        = TRUE;
			dsDesc.DepthWrite       = TRUE;
			dsDesc.DepthCompare     = NVR_EXT_COMPARE_LESS_EQUAL;
			dsDesc.StencilReadMask  = 0xFFu;
			dsDesc.StencilWriteMask = 0xFFu;

			NVR_EXT_BINDLESS_DRAW_DESC drawDesc = {};
			drawDesc.TargetCount        = 1u;
			drawDesc.Targets[0]         = { rt0.ptr, 0, 0, FALSE };
			drawDesc.pDepthStencil      = &dsDesc;
			drawDesc.ViewportX          = (INT)vp.X;
			drawDesc.ViewportY          = (INT)vp.Y;
			drawDesc.ViewportWidth      = vp.Width;
			drawDesc.ViewportHeight     = vp.Height;
			drawDesc.Multisample        = (d0.MultiSampleType != D3DMULTISAMPLE_NONE) ? TRUE : FALSE;
			drawDesc.StorageBufferCount = 4u;
			drawDesc.pStorageBuffers[0] = sShadowInstBuf;
			drawDesc.pStorageBuffers[1] = sVertexBuf;
			drawDesc.pStorageBuffers[2] = sShadowBoneBuf;
			drawDesc.pStorageBuffers[3] = sReflCubeParamsBuf;
			drawDesc.pIndexBuffer       = sIndexBuf;
			drawDesc.pIndirectArgs      = sShadowIndBuf;
			drawDesc.IndirectStride     = sizeof(DrawIndexedIndirectCmd);
			drawDesc.pCountBuffer       = nullptr;
			drawDesc.pPushData          = &pc;
			drawDesc.PushDataSize       = sizeof(pc);

			bool anyDrawn = false;
			for (int b = 0; b < 4; b++) {
				if (bucketCount[b] == 0u) continue;
				drawDesc.pPipeline      = (b < 2) ? sReflCubeOpaquePipe : sReflCubeAlphaPipe;
				drawDesc.CullMode       = (b & 1) ? NVR_EXT_CULL_NONE : NVR_EXT_CULL_BACK;
				drawDesc.IndirectOffset = bucketOffset[b] * (UINT)sizeof(DrawIndexedIndirectCmd);
				drawDesc.MaxDrawCount   = bucketCount[b];
				const HRESULT hrDraw = sBindless->DrawBindlessIndirectCount(&drawDesc);
				if (FAILED(hrDraw)) {
					static bool sWarnedReflDraw = false;
					if (!sWarnedReflDraw) {
						sWarnedReflDraw = true;
						Logger::Log("[WARNING] GpuDrivenWorld: ReflCube DrawBindlessIndirectCount failed (hr=0x%08lX)", hrDraw);
					}
				} else {
					anyDrawn = true;
				}
			}
			if (anyDrawn) {
				static bool sLoggedReflActive = false;
				if (!sLoggedReflActive) {
					sLoggedReflActive = true;
					Logger::Log("UNOFFICIAL GpuDrivenWorld: ReflCube pass active (claimed=%u fallback=%u cmds=%u | vt=%u skin=%u noPpl=%u tex=%u mesh=%u cap=%u)",
						claimedCount, fallbackCount, totalCmds, fbVt, fbSkin, fbNoPpl, fbTex, fbMesh, fbCap);
				}
			}
		} else {
			static bool sWarnedReflUpload = false;
			if (!sWarnedReflUpload) {
				sWarnedReflUpload = true;
				Logger::Log("[WARNING] GpuDrivenWorld: ReflCube buffer upload failed");
			}
		}
	}
}

bool HasGrass() {
	return sGrassActive;
}

bool AllGrassClaimed() {
	return sGrassAllClaimed;
}

bool WantCacheGrass(const NiGeometry* g) {
	if (!AllowGrassCache || !sWanted || !sReady || !sGrassReady || !g || !g->geomData || !g->geomData->m_pkBuffData)
		return false;
	if (!TheShaderManager || !TheShaderManager->GameState.isExterior || !TheShaderManager->Shaders.Grass || !TheShaderManager->Shaders.Grass->Enabled)
		return false;
	if (sGpuGrassWanted || NewGrass::S.Enabled || RtPathTrace::Replacing())
		return false;
	auto it = sGrassPatchCache.find(g);
	if (it == sGrassPatchCache.end())
		return true;
	const CachedGrassPatch& p = it->second;
	return p.geomData != g->geomData || p.buffData != g->geomData->m_pkBuffData || p.vertCount != g->geomData->m_usVertices;
}

void NotifyGrassSetup(IDirect3DDevice9* dev, NiGeometry* g, const NiSourceTexture* diffuseTex, IDirect3DTexture9* normalTex, bool isStatic) {
	if (!dev || !WantCacheGrass(g)) return;
	if (NewGrass::LastVariant < '0' || NewGrass::LastVariant > '3') return;
	const NiTransform& xf = g->m_worldTransform;
	if (fabsf(xf.pos.x) + fabsf(xf.pos.y) + fabsf(xf.pos.z) > 0.5f || fabsf(xf.scale - 1.0f) > 1.0e-3f)
		return;
	TallGrassShader* tgs = TallGrassShader::GetShader();
	if (!tgs || !tgs->pInstanceData || tgs->ucInstanceCount == 0u || tgs->ucInstanceCount > 228u)
		return;

	float scaleMask[4] = {}, alphaParam[4] = {}, addlParams[4] = {};
	if (FAILED(dev->GetVertexShaderConstantF(2, scaleMask, 1)) ||
		FAILED(dev->GetVertexShaderConstantF(5, alphaParam, 1)) ||
		FAILED(dev->GetVertexShaderConstantF(7, addlParams, 1))) {
		return;
	}
	if (!(alphaParam[2] > 0.0f)) return;
	sGrassFadeStart = alphaParam[2];
	sGrassFadeRange = (std::max)(alphaParam[3], 1.0f);
	sGrassAddlX     = (addlParams[0] > 0.0f) ? addlParams[0] : 1.0f;

	const CachedMesh* tm = GetOrUploadGrassTemplateMesh(g->geomData);
	if (!tm) return;

	// TallGrassShader::ucInstanceCount is the shader's constant-register upload cap (up to 228),
	// NOT the patch's allocated instance count: patches with fewer tufts (e.g. high-poly modded grass
	// capped by 16-bit vertex indices, or sparse cell-border patches) only populate [0 .. actualCount - 1]
	// in pInstanceData. Reading past actualCount over-reads uninitialized/adjacent heap memory (NaN / 1e38),
	// producing exploded screen-covering grass triangles.
	UInt32 rawTuftCount = (UInt32)tgs->ucInstanceCount;
	if (tm->grassInstanceCount > 0u && rawTuftCount > tm->grassInstanceCount)
		rawTuftCount = tm->grassInstanceCount;
	if (tm->vertCount > 0u && g->geomData->m_usVertices >= tm->vertCount) {
		const UInt32 byVerts = (UInt32)g->geomData->m_usVertices / tm->vertCount;
		if (byVerts > 0u && rawTuftCount > byVerts)
			rawTuftCount = byVerts;
	}
	NiPoint4 validTufts[228];
	UInt32 tuftCount = 0u;
	for (UInt32 ti = 0u; ti < rawTuftCount && ti < 228u; ti++) {
		const NiPoint4& tt = tgs->pInstanceData[ti];
		if (!_finite(tt.x) || !_finite(tt.y) || !_finite(tt.z) || !_finite(tt.w)) continue;
		if (fabsf(tt.x) >= 1.0e6f || fabsf(tt.y) >= 1.0e6f || fabsf(tt.z) >= 1.0e6f || fabsf(tt.w) >= 1000.0f) continue;
		validTufts[tuftCount++] = tt;
	}
	if (tuftCount == 0u) return;

	UInt32 dstTuftOffset = sGrassTuftCursor;
	bool reuseSlot = false;
	auto existingIt = sGrassPatchCache.find(g);
	if (existingIt != sGrassPatchCache.end() && tuftCount <= existingIt->second.tuftCount) {
		dstTuftOffset = existingIt->second.tuftOffset;
		reuseSlot = true;
	} else {
		if (sGrassTuftCursor + tuftCount > kMaxGrassTufts) {
			if (!sGrassActive && sGrassTuftCursor > 0u) {
				ResetGrassTuftPool();
				dstTuftOffset = 0u;
			} else {
				return;
			}
		}
	}

	ID3D9NvrExt* ext = DxvkCompute::Extension();
	if (!UploadBufferChunked(ext, sGrassTuftBuf, dstTuftOffset * 16u, validTufts, tuftCount * 16u))
		return;

	const NiAlphaProperty* alpha = g->propertyState.m_spAlphaProperty;
	const float alphaRef = (alpha && (alpha->flags & NiAlphaProperty::TEST_ENABLE_MASK))
		? ((float)alpha->alphaTestRef / 255.0f)
		: 0.4f;
	const NiStencilProperty* stencil = (const NiStencilProperty*)g->propertyState.m_spStencilProperty;
	const bool twoSided = !stencil || stencil->GetDrawMode() == NiStencilProperty::DRAW_BOTH || stencil->GetDrawMode() == NiStencilProperty::DRAW_CCW_OR_BOTH;

	const float mx = (std::max)(fabsf(tm->bmin[0]), fabsf(tm->bmax[0]));
	const float my = (std::max)(fabsf(tm->bmin[1]), fabsf(tm->bmax[1]));
	const float mz = (std::max)(fabsf(tm->bmin[2]), fabsf(tm->bmax[2]));
	const float tuftRadius = sqrtf(mx * mx + my * my + mz * mz);

	CachedGrassPatch patch = {};
	patch.geomData        = g->geomData;
	patch.buffData        = g->geomData->m_pkBuffData;
	patch.vertCount       = g->geomData->m_usVertices;
	patch.firstIndex      = tm->firstIndex;
	patch.indexCount      = tm->indexCount;
	patch.vertexOffset    = tm->vertexOffset;
	patch.tuftOffset      = dstTuftOffset;
	patch.tuftCount       = tuftCount;
	patch.scaleMask[0]    = scaleMask[0];
	patch.scaleMask[1]    = scaleMask[1];
	patch.scaleMask[2]    = scaleMask[2];
	patch.tuftBoundRadius = tuftRadius;
	patch.alphaRef        = alphaRef;
	{
		double cx = 0.0, cy = 0.0, cz = 0.0;
		for (UInt32 ti = 0u; ti < tuftCount; ti++) {
			cx += (double)validTufts[ti].x;
			cy += (double)validTufts[ti].y;
			cz += (double)validTufts[ti].z;
		}
		const double invT = 1.0 / (double)tuftCount;
		patch.center[0] = (float)(cx * invT);
		patch.center[1] = (float)(cy * invT);
		patch.center[2] = (float)(cz * invT);
	}
	patch.variant         = (UInt8)(NewGrass::LastVariant - '0');
	patch.isStatic        = isStatic;
	patch.twoSided        = twoSided;
	patch.hasVColor       = tm->hasTangent;
	patch.diffuseTex      = const_cast<NiSourceTexture*>(diffuseTex);
	patch.normalTex       = normalTex;

	sGrassPatchCache[g] = patch;
	if (!reuseSlot) sGrassTuftCursor += tuftCount;

	static bool sLoggedFirstGrassPatch = false;
	if (!sLoggedFirstGrassPatch) {
		sLoggedFirstGrassPatch = true;
		const NiPoint4& t0 = validTufts[0];
		float dist0 = -1.0f;
		if (TheRenderManager) {
			const float dx = t0.x - TheRenderManager->CameraPosition.x;
			const float dy = t0.y - TheRenderManager->CameraPosition.y;
			const float dz = t0.z - TheRenderManager->CameraPosition.z;
			dist0 = sqrtf(dx * dx + dy * dy + dz * dz);
		}
		Logger::Log("UNOFFICIAL GpuDrivenWorld: first grass patch cached (fade=%.1f+%.1f addl=%.2f scale=(%.2f,%.2f,%.2f) vc=%u ic=%u z=[%.1f,%.1f] r=%.1f tufts=%u t0=(%.1f,%.1f,%.1f,%.1f) d=%.1f var=%u twoSided=%d vcol=%d tex=%s)",
			sGrassFadeStart, sGrassFadeRange, sGrassAddlX, scaleMask[0], scaleMask[1], scaleMask[2],
			(unsigned)g->geomData->m_usVertices, tm->indexCount, tm->bmin[2], tm->bmax[2], tuftRadius,
			tuftCount, t0.x, t0.y, t0.z, t0.w, dist0, (unsigned)patch.variant, twoSided ? 1 : 0, patch.hasVColor ? 1 : 0,
			(diffuseTex && diffuseTex->ddsPath1) ? diffuseTex->ddsPath1 : "?");
	}
}

void RenderGrassShadows(IDirect3DDevice9* dev) {
	if (!sGrassActive || !sGrassReady || !sGrassShadowPipe || !GrassShadows::Enabled || !dev || !TheShaderManager || !TheShaderManager->GameState.isExterior)
		return;
	ShadowsExteriorEffect* shadows = TheShaderManager->Effects.ShadowsExteriors;
	if (!shadows || !shadows->Enabled || !shadows->ShadowAtlasSurface ||
		shadows->Settings.ShadowMaps.Mode != 3 || shadows->ShadowAtlasSurfaceMSAA ||
		!(shadows->Constants.ShadowFade.y > 0.0f) || shadows->Constants.ShadowFade.x >= 1.0f) {
		return;
	}
	if (!UploadGrassFrameAndBatches(false)) return;

	static GpuTimer gdwGrassShadowTimer("  GDW: grass shadows");
	GpuProfileScope gdwGrassShadowGpu(gdwGrassShadowTimer, dev);

	if (sQpcInvMs == 0.0) {
		LARGE_INTEGER freq;
		QueryPerformanceFrequency(&freq);
		sQpcInvMs = freq.QuadPart > 0 ? (1000.0 / (double)freq.QuadPart) : 0.0;
	}
	LARGE_INTEGER t0;
	QueryPerformanceCounter(&t0);

	ID3D9NvrExt* ext = DxvkCompute::Extension();
	ID3D9NvrExtBuffer* prevHizBuf = sDummyHizBuf;

	const UINT batchCount = (UINT)sGrassBatches.size();
	const UINT groupsY = (sGrassMaxBatchTufts + 63u) / 64u;
	if (!batchCount || sGrassInitCmds.size() != batchCount || !groupsY) return;

	const NVR_EXT_RESOURCE_BINDING cullB[] = {
		{ 0, NVR_EXT_BIND_STORAGE_BUFFER, sGrassFrameBuf, 0, 0, 0, FALSE },
		{ 1, NVR_EXT_BIND_STORAGE_BUFFER, sGrassBatchBuf, 0, 0, 0, FALSE },
		{ 2, NVR_EXT_BIND_STORAGE_BUFFER, sGrassTuftBuf,  0, 0, 0, FALSE },
		{ 3, NVR_EXT_BIND_STORAGE_BUFFER, prevHizBuf,     0, 0, 0, FALSE },
		{ 4, NVR_EXT_BIND_STORAGE_BUFFER, sGrassVisBuf,   0, 0, 0, FALSE },
		{ 5, NVR_EXT_BIND_STORAGE_BUFFER, sGrassIndBuf,   0, 0, 0, FALSE },
		{ 6, NVR_EXT_BIND_STORAGE_BUFFER, sGrassCountBuf, 0, 0, 0, FALSE },
	};

	const bool drawOldAtlas = shadows->DeferredCaptureReady && shadows->ShadowAtlasOldSurface;

	for (int cascade = ShadowsExteriorEffect::MapNear; cascade <= ShadowsExteriorEffect::MapFar; cascade++) {
		if (cascade > ShadowsExteriorEffect::MapNear) {
			if (!(GrassShadows::Reach > 0.0f) || !(SunCascadesDrawnMask & (1u << cascade))) continue;
			const D3DXVECTOR4& inner = shadows->ShadowMaps[cascade - 1].ShadowMapCascadeCenterRadius;
			const float innerSplit = ((const float*)&shadows->Constants.ShadowMapRadius)[cascade - 1];
			const float handover = (std::max)(0.1f * inner.w, (std::min)(shadows->Constants.ForwardData.w, inner.w));
			if (innerSplit - handover >= GrassShadows::Reach) continue;
		}

		const ShadowsExteriorEffect::ShadowMapSettings& map = shadows->ShadowMaps[cascade];
		if (!UploadBufferChunked(ext, sGrassIndBuf, 0, sGrassInitCmds.data(), batchCount * (UINT)sizeof(DrawIndexedIndirectCmd))) continue;

		GrassCullPushData cullPc = {};
		for (int c = 0; c < 4; c++) {
			cullPc.shadowVpRows[c][0] = map.ShadowCameraToLight.m[0][c];
			cullPc.shadowVpRows[c][1] = map.ShadowCameraToLight.m[1][c];
			cullPc.shadowVpRows[c][2] = map.ShadowCameraToLight.m[2][c];
			cullPc.shadowVpRows[c][3] = map.ShadowCameraToLight.m[3][c];
		}
		if (cascade > ShadowsExteriorEffect::MapNear) {
			const float reachStart = (std::max)(GrassShadows::Reach, 64.0f);
			const float reachEnd   = reachStart + 256.0f;
			cullPc.shadowParams[0] = reachEnd * reachEnd;
			cullPc.shadowParams[1] = reachStart;
			cullPc.shadowParams[2] = 1.0f / (reachEnd - reachStart);
		}
		cullPc.meta[0] = 1u;
		cullPc.meta[1] = 2u * kMaxGrassVisPerBucket;
		cullPc.meta[2] = 0u;

		NVR_EXT_DISPATCH_DESC dd = {};
		dd.pPipeline    = sGrassCullPipe;
		dd.BindingCount = _countof(cullB);
		dd.pBindings    = cullB;
		dd.pPushData    = &cullPc;
		dd.PushDataSize = sizeof(cullPc);
		dd.GroupsX      = batchCount;
		dd.GroupsY      = groupsY;
		dd.GroupsZ      = 1u;
		ext->Dispatch(&dd);

		GrassShadowPushData drawPc = {};
		std::memcpy(drawPc.vpRows, cullPc.shadowVpRows, sizeof(drawPc.vpRows));
		drawPc.meta[0] = 2u * kMaxGrassVisPerBucket;

		NVR_EXT_BINDLESS_DRAW_DESC drawDesc = {};
		drawDesc.pPipeline          = sGrassShadowPipe;
		drawDesc.TargetCount        = 1u;
		drawDesc.Targets[0]         = { shadows->ShadowAtlasSurface, 0, 0, FALSE };
		drawDesc.pDepthStencil      = nullptr;
		drawDesc.ViewportX          = (INT)map.ShadowMapViewPort.X;
		drawDesc.ViewportY          = (INT)map.ShadowMapViewPort.Y;
		drawDesc.ViewportWidth      = map.ShadowMapViewPort.Width;
		drawDesc.ViewportHeight     = map.ShadowMapViewPort.Height;
		drawDesc.CullMode           = NVR_EXT_CULL_NONE;
		drawDesc.Multisample        = FALSE;
		drawDesc.StorageBufferCount = 5u;
		drawDesc.pStorageBuffers[0] = sGrassFrameBuf;
		drawDesc.pStorageBuffers[1] = sGrassBatchBuf;
		drawDesc.pStorageBuffers[2] = sGrassTuftBuf;
		drawDesc.pStorageBuffers[3] = sGrassVisBuf;
		drawDesc.pStorageBuffers[4] = sVertexBuf;
		drawDesc.pIndexBuffer       = sIndexBuf;
		drawDesc.pIndirectArgs      = sGrassIndBuf;
		drawDesc.IndirectOffset     = 0u;
		drawDesc.IndirectStride     = sizeof(DrawIndexedIndirectCmd);
		drawDesc.pCountBuffer       = nullptr;
		drawDesc.CountOffset        = 0u;
		drawDesc.MaxDrawCount       = batchCount;
		drawDesc.pPushData          = &drawPc;
		drawDesc.PushDataSize       = sizeof(drawPc);
		sBindless->DrawBindlessIndirectCount(&drawDesc);
		if (drawOldAtlas) {
			drawDesc.Targets[0] = { shadows->ShadowAtlasOldSurface, 0, 0, FALSE };
			sBindless->DrawBindlessIndirectCount(&drawDesc);
		}
	}

	LARGE_INTEGER t1;
	QueryPerformanceCounter(&t1);
	const float ms = sQpcInvMs > 0.0 ? (float)((double)(t1.QuadPart - t0.QuadPart) * sQpcInvMs) : 0.0f;
	sGrassMs += ms;
	sGrassMsSum += ms;
	Stats.grassMs = sGrassMs;
}

void RenderGrassCards(IDirect3DDevice9* dev) {
	if (!sGrassActive || !sGrassReady || !sGrassDrawPipe || !CapturedNormals::InSpan || !dev) return;

	if (sQpcInvMs == 0.0) {
		LARGE_INTEGER freq;
		QueryPerformanceFrequency(&freq);
		sQpcInvMs = freq.QuadPart > 0 ? (1000.0 / (double)freq.QuadPart) : 0.0;
	}
	LARGE_INTEGER t0;
	QueryPerformanceCounter(&t0);

	ComPtr<IDirect3DSurface9> rt0, ds;
	if (FAILED(dev->GetRenderTarget(0, &rt0.ptr)) || !rt0.ptr) return;
	if (FAILED(dev->GetDepthStencilSurface(&ds.ptr)) || !ds.ptr) return;

	IDirect3DSurface9* rt1 = CapturedNormals::AlbedoDrawSurface();
	IDirect3DSurface9* rt2 = CapturedNormals::MaterialDrawSurface();
	IDirect3DSurface9* rt3 = CapturedNormals::DrawSurface();
	if (!rt1 || !rt2 || !rt3) return;

	D3DSURFACE_DESC d0 = {}, d1 = {};
	if (FAILED(rt0.ptr->GetDesc(&d0)) || FAILED(rt1->GetDesc(&d1)) ||
		d0.Width != d1.Width || d0.Height != d1.Height || d0.MultiSampleType != d1.MultiSampleType) {
		return;
	}

	static GpuTimer gdwGrassCardsTimer("  GDW: grass cards");
	GpuProfileScope gdwGrassCardsGpu(gdwGrassCardsTimer, dev);

	D3DVIEWPORT9 sceneVp = {};
	RenderRect::ResolveSceneViewport(dev, false, false, sceneVp);
	const UINT activeW = sceneVp.Width  ? sceneVp.Width  : d0.Width;
	const UINT activeH = sceneVp.Height ? sceneVp.Height : d0.Height;
	if (!activeW || !activeH) return;

	if (!UploadGrassFrameAndBatches(true)) return;

	ID3D9NvrExt* ext = DxvkCompute::Extension();
	const UINT batchCount = (UINT)sGrassBatches.size();
	const UINT groupsY = (sGrassMaxBatchTufts + 63u) / 64u;
	if (!batchCount || sGrassInitCmds.size() != batchCount || !groupsY) return;

	if (!UploadBufferChunked(ext, sGrassIndBuf, 0, sGrassInitCmds.data(), batchCount * (UINT)sizeof(DrawIndexedIndirectCmd))) return;

	const bool wantStats = (sReadback && sGrassCountRb && !sGrassRbQueued && !sGrassRbLogged);
	if (wantStats) {
		const UInt32 zeros[kGrassStatsBytes / 4] = {};
		if (!UploadBufferChunked(ext, sGrassCountBuf, 0, zeros, kGrassStatsBytes)) return;
	}

	ID3D9NvrExtBuffer* prevHizBuf = sDummyHizBuf;

	const NVR_EXT_RESOURCE_BINDING cullB[] = {
		{ 0, NVR_EXT_BIND_STORAGE_BUFFER, sGrassFrameBuf, 0, 0, 0, FALSE },
		{ 1, NVR_EXT_BIND_STORAGE_BUFFER, sGrassBatchBuf, 0, 0, 0, FALSE },
		{ 2, NVR_EXT_BIND_STORAGE_BUFFER, sGrassTuftBuf,  0, 0, 0, FALSE },
		{ 3, NVR_EXT_BIND_STORAGE_BUFFER, prevHizBuf,     0, 0, 0, FALSE },
		{ 4, NVR_EXT_BIND_STORAGE_BUFFER, sGrassVisBuf,   0, 0, 0, FALSE },
		{ 5, NVR_EXT_BIND_STORAGE_BUFFER, sGrassIndBuf,   0, 0, 0, FALSE },
		{ 6, NVR_EXT_BIND_STORAGE_BUFFER, sGrassCountBuf, 0, 0, 0, FALSE },
	};
	GrassCullPushData cullPc = {};
	cullPc.meta[0] = 0u;
	cullPc.meta[1] = 2u * kMaxGrassVisPerBucket;
	cullPc.meta[2] = wantStats ? 1u : 0u;

	NVR_EXT_DISPATCH_DESC dd = {};
	dd.pPipeline    = sGrassCullPipe;
	dd.BindingCount = _countof(cullB);
	dd.pBindings    = cullB;
	dd.pPushData    = &cullPc;
	dd.PushDataSize = sizeof(cullPc);
	dd.GroupsX      = batchCount;
	dd.GroupsY      = groupsY;
	dd.GroupsZ      = 1u;
	const HRESULT hrDisp = ext->Dispatch(&dd);

	const bool reversed = TheRenderManager->IsReversedDepth();
	NVR_EXT_DEPTH_STENCIL dsDesc = {};
	dsDesc.pResource        = ds.ptr;
	dsDesc.DepthTest        = TRUE;
	dsDesc.DepthWrite       = TRUE;
	dsDesc.DepthCompare     = reversed ? NVR_EXT_COMPARE_GREATER_EQUAL : NVR_EXT_COMPARE_LESS_EQUAL;
	dsDesc.StencilReadMask  = 0xFFu;
	dsDesc.StencilWriteMask = 0xFFu;

	NVR_EXT_BINDLESS_DRAW_DESC drawDesc = {};
	drawDesc.pPipeline          = sGrassDrawPipe;
	drawDesc.TargetCount        = 4u;
	drawDesc.Targets[0]         = { rt0.ptr, 0, 0, FALSE };
	drawDesc.Targets[1]         = { rt1,     0, 0, FALSE };
	drawDesc.Targets[2]         = { rt2,     0, 0, FALSE };
	drawDesc.Targets[3]         = { rt3,     0, 0, FALSE };
	drawDesc.pDepthStencil      = &dsDesc;
	drawDesc.ViewportX          = (INT)sceneVp.X;
	drawDesc.ViewportY          = (INT)sceneVp.Y;
	drawDesc.ViewportWidth      = activeW;
	drawDesc.ViewportHeight     = activeH;
	drawDesc.Multisample        = (d0.MultiSampleType != D3DMULTISAMPLE_NONE) ? TRUE : FALSE;
	drawDesc.StorageBufferCount = 5u;
	drawDesc.pStorageBuffers[0] = sGrassFrameBuf;
	drawDesc.pStorageBuffers[1] = sGrassBatchBuf;
	drawDesc.pStorageBuffers[2] = sGrassTuftBuf;
	drawDesc.pStorageBuffers[3] = sGrassVisBuf;
	drawDesc.pStorageBuffers[4] = sVertexBuf;
	drawDesc.pIndexBuffer       = sIndexBuf;
	drawDesc.pIndirectArgs      = sGrassIndBuf;
	drawDesc.IndirectStride     = sizeof(DrawIndexedIndirectCmd);
	drawDesc.pCountBuffer       = nullptr;
	drawDesc.CountOffset        = 0u;

	HRESULT hrDraw0 = S_OK, hrDraw1 = S_OK;
	if (sGrassBackBatches > 0u) {
		drawDesc.CullMode       = NVR_EXT_CULL_BACK;
		drawDesc.IndirectOffset = 0u;
		drawDesc.MaxDrawCount   = sGrassBackBatches;
		hrDraw0 = sBindless->DrawBindlessIndirectCount(&drawDesc);
	}
	if (sGrassTwoBatches > 0u) {
		drawDesc.CullMode       = NVR_EXT_CULL_NONE;
		drawDesc.IndirectOffset = sGrassBackBatches * (UINT)sizeof(DrawIndexedIndirectCmd);
		drawDesc.MaxDrawCount   = sGrassTwoBatches;
		hrDraw1 = sBindless->DrawBindlessIndirectCount(&drawDesc);
	}

	if (wantStats) {
		if (SUCCEEDED(sReadback->CopyToReadback(sGrassCountRb, 0, sGrassCountBuf, 0, kGrassStatsBytes)))
			sGrassRbQueued = true;
	}

	static bool sLoggedFirstGrassDraw = false;
	if (!sLoggedFirstGrassDraw) {
		sLoggedFirstGrassDraw = true;
		const GpuGrassBatch& b0 = sGrassBatches[0];
		Logger::Log("UNOFFICIAL GpuDrivenWorld: first grass draw (batches=%u[back=%u two=%u] tufts=%u groupsY=%u cam=(%.1f,%.1f,%.1f) vp=%ux%u tex=(%u,%u) lod=(%.2f,%.2f,%.1f,%.2f) fade=%.1f hr=(0x%08X,0x%08X,0x%08X))",
			batchCount, sGrassBackBatches, sGrassTwoBatches, sGrassTufts, groupsY,
			(float)sCamOrigin[0], (float)sCamOrigin[1], (float)sCamOrigin[2],
			activeW, activeH, b0.texAndTufts[0], b0.texAndTufts[1],
			b0.lodBatch[0], b0.lodBatch[1], b0.lodBatch[2], b0.lodBatch[3], sGrassFadeStart,
			(unsigned)hrDisp, (unsigned)hrDraw0, (unsigned)hrDraw1);
	}

	LARGE_INTEGER t1;
	QueryPerformanceCounter(&t1);
	const float ms = sQpcInvMs > 0.0 ? (float)((double)(t1.QuadPart - t0.QuadPart) * sQpcInvMs) : 0.0f;
	sGrassMs += ms;
	sGrassMsSum += ms;
	Stats.grassMs = sGrassMs;
}

void OnFrameEnd() {
	RefreshSettings();
	if (!sOuterTickedThisFrame)
		OuterRingLod::PollIdle();
	sOuterTickedThisFrame = false;
	sGrassActive = false;
	sGrassAllClaimed = false;
	sClaimedGrassPasses.Clear();
	if (sReadback) {
		PollReadback();
		if (sGrassCountRb && sGrassRbQueued && !sGrassRbLogged) {
			UInt32 gcnt[kGrassStatsBytes / 4] = {};
			if (sReadback->TryReadback(sGrassCountRb, 0, kGrassStatsBytes, gcnt) == S_OK) {
				sGrassRbQueued = false;
				sGrassRbLogged = true;
				Logger::Log("UNOFFICIAL GpuDrivenWorld: first grass cull counts (visBack=%u visTwo=%u total=%u fade=%u[dist=%u lod=%u] frustum=%u hiz=%u)",
					gcnt[0], gcnt[1], gcnt[2], gcnt[3], gcnt[6], gcnt[7], gcnt[4], gcnt[5]);
			}
		}
	}
	if (GpuTimer::Enabled && (Stats.active || Stats.grassClaimed > 0u || Stats.shadowCascades > 0u || Stats.cubeFaces > 0u)) {
		static UInt32 logFrames = 0;
		if (++logFrames >= 240u) {
			const double avgBeginMs  = sBeginMsSum / (double)logFrames;
			const double avgRenderMs = sRenderMsSum / (double)logFrames;
			const double avgShadowMs = sShadowMsSum / (double)logFrames;
			const double avgCubeMs   = sCubeMsSum / (double)logFrames;
			const double avgGrassMs  = sGrassMsSum / (double)logFrames;
			sBeginMsSum  = 0.0;
			sRenderMsSum = 0.0;
			sShadowMsSum = 0.0;
			sCubeMsSum   = 0.0;
			sGrassMsSum  = 0.0;
			logFrames = 0;
			char fbBuf[256], flBuf[256];
			FormatFallbackReasons(Stats.fallbackReasons, fbBuf, sizeof(fbBuf));
			FormatFlagBits(Stats.skipFl0Bits, Stats.skipFl1Bits, flBuf, sizeof(flBuf));
			Logger::Log("GPU DRIVEN WORLD: claimed=%u skinned=%u(%u) (p1Back=%u p1Two=%u p2Back=%u p2Two=%u, frustum=%u hiz=%u), grass=%u(t=%u fb=%u %.2fms), meshes=%u, texSlots=%u, texReg=%u hit=%u, begin=%.2fms render=%.2fms, shadow=%u(skin=%u fb=%u c=%u %.2fms), cube=%u(skin=%u fb=%u f=%u %.2fms), fallback=%u [%s matSub(rmaos=%u cloth=%u tree=%u plant=%u pb=%u dbg=%u)]%s",
				Stats.claimed, Stats.skinnedClaimed, Stats.skinnedParts,
				Stats.pass1Back, Stats.pass1TwoSided, Stats.pass2Back, Stats.pass2TwoSided,
				Stats.frustumCulled, Stats.hizOccluded,
				Stats.grassClaimed, Stats.grassTufts, Stats.grassFallback, avgGrassMs,
				Stats.cachedMeshes, Stats.textureSlots,
				Stats.texRegCalls, Stats.texCacheHits, avgBeginMs, avgRenderMs,
				Stats.shadowClaimed, Stats.shadowSkinned, Stats.shadowFallback, Stats.shadowCascades, avgShadowMs,
				Stats.cubeClaimed, Stats.cubeSkinned, Stats.cubeFallback, Stats.cubeFaces, avgCubeMs,
				Stats.fallbackPasses, fbBuf,
				sSkipMatSub[1], sSkipMatSub[2], sSkipMatSub[3], sSkipMatSub[4], sSkipMatSub[5], sSkipMatSub[6], flBuf);
		}
	}
}

void ReleaseResources() {
	Active = false;
	sGrassActive = false;
	sGrassAllClaimed = false;
	sGrassUploadedThisFrame = false;
	sInstances.clear();
	sBones.clear();
	sTmpSkinBones.clear();
	sShadowInstScratch.clear();
	sShadowBoneScratch.clear();
	for (auto& b : sShadowIndBuckets) b.clear();
	sShadowIndPackScratch.clear();
	sShadowPopScratch.clear();
	sShadowKeepScratch.clear();
	sFrameShadowSkinCache.clear();
	sFrameShadowRigidCache.clear();
	sPendingShadowSkins.clear();
	sClaimedPasses.Clear();
	sClaimedGrassPasses.Clear();
	sGrassPatchCache.clear();
	sGrassNormalTexSlots.clear();
	sSourceTexSlots.clear();
	sOrphanSlots.clear();
	sGrassBatches.clear();
	sGrassInitCmds.clear();
	sGrassBackBatches = 0;
	sGrassTwoBatches = 0;
	sFrameTexCache.Clear();
	sGeoClaimCache.clear();
	sMeshCache.clear();
	sVertAlloc.Reset(kMaxVertices);
	sIdxAlloc.Reset(kMaxIndices);
	sRetiredMeshSpans.clear();
	sRetiredVerts = 0u;
	sRetiredIndices = 0u;
	sInnerFrameSeq = 0;
	sGrassTuftCursor = 0;
	sGrassMaxBatchTufts = 0;
	sGrassFadeStart = 0.0f;
	sGrassFadeRange = 0.0f;
	sGrassAddlX = 1.0f;
	sTextureSlots = 0;
	sShadowInstCursor = 0;
	sShadowBoneCursor = 0;
	sShadowIndCursor  = 0;
	sLastCell       = nullptr;
	sLastWorldSpace = nullptr;
	sLastInterior   = false;
	sLastCellStats  = {};

	for (int i = 0; i < 4; i++) {
		DxvkCompute::Drop(sStatsRb[i]);
		sRbPending[i] = false;
	}
	DxvkCompute::Drop(sGrassCountRb);
	sGrassRbQueued = false;
	sGrassRbLogged = false;
	DxvkCompute::Drop(sVertexBuf);
	DxvkCompute::Drop(sIndexBuf);
	DxvkCompute::Drop(sInstanceBuf);
	DxvkCompute::Drop(sOuterInstBuf);
	DxvkCompute::Drop(sBoneBuf);
	DxvkCompute::Drop(sFrameBuf);
	DxvkCompute::Drop(sIndirectBuf);
	DxvkCompute::Drop(sCountBuf);
	DxvkCompute::Drop(sRejectedBuf);
	DxvkCompute::Drop(sMidHizBuf);
	sMidHizElems = 0;
	DxvkCompute::Drop(sDummyHizBuf);
	DxvkCompute::Drop(sShadowInstBuf);
	DxvkCompute::Drop(sShadowIndBuf);
	DxvkCompute::Drop(sShadowBoneBuf);
	DxvkCompute::Drop(sReflCubeParamsBuf);
	DxvkCompute::Drop(sGrassFrameBuf);
	DxvkCompute::Drop(sGrassBatchBuf);
	DxvkCompute::Drop(sGrassTuftBuf);
	DxvkCompute::Drop(sGrassVisBuf);
	DxvkCompute::Drop(sGrassIndBuf);
	DxvkCompute::Drop(sGrassCountBuf);
	DxvkCompute::Drop(sDrawOpaquePipe);
	DxvkCompute::Drop(sDrawPipe);
	DxvkCompute::Drop(sOuterDrawOpaquePipe);
	DxvkCompute::Drop(sOuterDrawPipe);
	DxvkCompute::Drop(sShadowOpaquePipe);
	DxvkCompute::Drop(sShadowAlphaPipe);
	DxvkCompute::Drop(sOuterShadowOpaquePipe);
	DxvkCompute::Drop(sOuterShadowAlphaPipe);
	DxvkCompute::Drop(sCubeShadowOpaquePipe);
	DxvkCompute::Drop(sCubeShadowAlphaPipe);
	DxvkCompute::Drop(sCubeShadowMinOpaquePipe);
	DxvkCompute::Drop(sCubeShadowMinAlphaPipe);
	DxvkCompute::Drop(sReflCubeOpaquePipe);
	DxvkCompute::Drop(sReflCubeAlphaPipe);
	DxvkCompute::Drop(sGrassDrawPipe);
	DxvkCompute::Drop(sGrassShadowPipe);
	DxvkCompute::Drop(sHizBasePipe);
	DxvkCompute::Drop(sHizMipPipe);
	DxvkCompute::Drop(sCull1Pipe);
	DxvkCompute::Drop(sCull2Pipe);
	DxvkCompute::Drop(sGrassCullPipe);
	DxvkCompute::Drop(sReadback);
	OuterRingLod::Shutdown();
	if (sBindless) sBindless->ResetTextures();
	DxvkCompute::Drop(sBindless);
	DxvkCompute::Drop(sAssetExt);
	DxvkCompute::Drop(sAsset2);

	sReady            = false;
	sGrassReady       = false;
	sReflCubeReady    = false;
	sInitAttempted    = false;
	sInitedResources  = false;
	Stats.available   = false;
	Stats.active      = false;
}

void InvalidateMaterialCache() {
	sFrameTexCache.Clear();
	sGeoClaimCache.clear();
}

void ForgetRawTexture(IDirect3DTexture9* tex) {
	if (!tex) return;
	sFrameTexCache.Clear();
	sGeoClaimCache.clear();
	auto it = sGrassNormalTexSlots.find(tex);
	if (it != sGrassNormalTexSlots.end()) {
		const UINT slot = it->second;
		sGrassNormalTexSlots.erase(it);
		if (slot != 0u && sAssetExt)
			sAssetExt->UnregisterBindlessSlot(slot);
	}
	auto sit = sSourceTexSlots.find(tex);
	if (sit != sSourceTexSlots.end()) {
		const UINT slot = sit->second.slot;
		sSourceTexSlots.erase(sit);
		if (slot != 0u && sAssetExt)
			sAssetExt->UnregisterBindlessSlot(slot);
	}
}

void ForgetSourceTexture(IDirect3DBaseTexture9* dTex) {
	if (!dTex) return;
	sFrameTexCache.Clear();
	sGeoClaimCache.clear();
	// Note: dTex may point to an already-destroyed texture queued by DrainPendingForgets; use as an opaque map key only.
	auto it = sSourceTexSlots.find(dTex);
	if (it != sSourceTexSlots.end()) {
		const UINT slot = it->second.slot;
		sSourceTexSlots.erase(it);
		if (slot != 0u && sAssetExt)
			sAssetExt->UnregisterBindlessSlot(slot);
	}
	auto git = sGrassNormalTexSlots.find(dTex);
	if (git != sGrassNormalTexSlots.end()) {
		const UINT slot = git->second;
		sGrassNormalTexSlots.erase(git);
		if (slot != 0u && sAssetExt)
			sAssetExt->UnregisterBindlessSlot(slot);
	}
}

const LiveStats& GetStats() {
	return Stats;
}

} // namespace GpuDrivenWorld
