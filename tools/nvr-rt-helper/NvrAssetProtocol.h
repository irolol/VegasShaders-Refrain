#pragma once
// UNOFFICIAL 2026-12-06 (1.10-assetbank): 64-bit Vulkan Asset & Memory Server protocol.
// Shared between 64-bit tools/nvr-rt-helper/NvrRtHelper.exe (--asset-server) and 32-bit src/core/AssetBank.h.
// Fixed-width little-endian POD structs, 8-byte aligned, identical layout in 32-bit and 64-bit builds.

#include <cstdint>

#define NVR_ASSET_PROTOCOL_MAGIC   0x54534156u   // 'VAST'
#define NVR_ASSET_PROTOCOL_VERSION 3u
#define NVR_ASSET_CLIENT_SLABS     (1u << 0)
#define NVR_ASSET_SERVER_SLABS     (1u << 0)

#define NVR_ASSET_RING_CAPACITY    1024u
#define NVR_ASSET_RING_MASK        (NVR_ASSET_RING_CAPACITY - 1u)
#define NVR_ASSET_MAX_BSAS         128u
#define NVR_ASSET_BULK_CELL_BYTES  (16u * 1024u * 1024u)
#define NVR_ASSET_BULK_CTRL_OFFSET NVR_ASSET_BULK_CELL_BYTES
#define NVR_ASSET_BULK_CTRL_BYTES  (2u * 1024u * 1024u)
#define NVR_ASSET_BULK_BYTES       (NVR_ASSET_BULK_CELL_BYTES + NVR_ASSET_BULK_CTRL_BYTES)
#define NVR_OUTER_TERRAIN_SLOTS    1408u
#define NVR_OUTER_GRASS_SLOTS      480u
#define NVR_OUTER_SLOT_NONE        0xFFFFFFFFu

#define NVR_ASSET_SHM_REQ_SUFFIX   L"-req"
#define NVR_ASSET_SHM_DONE_SUFFIX  L"-done"
#define NVR_ASSET_SHM_BULK_SUFFIX  L"-bulk"

enum NvrAssetState : uint32_t {
	NVR_ASSET_STATE_STARTING = 0,
	NVR_ASSET_STATE_READY    = 1,
	NVR_ASSET_STATE_FAILED   = 2,
	NVR_ASSET_STATE_EXITED   = 3,
};

enum NvrAssetOp : uint32_t {
	NVR_ASSET_OP_NONE          = 0,
	NVR_ASSET_OP_PING          = 1,
	NVR_ASSET_OP_LOAD_TEXTURE  = 2,
	NVR_ASSET_OP_UPLOAD_BUFFER = 3,
	NVR_ASSET_OP_RELEASE       = 4,
	NVR_ASSET_OP_SHUTDOWN      = 5,
	NVR_ASSET_OP_LIST_SUFFIXES = 6,
	NVR_ASSET_OP_INIT_OUTER_BUFFERS = 7,
	NVR_ASSET_OP_SCAN_WORLD         = 8,
	NVR_ASSET_OP_LOAD_OUTER_CELL    = 9,
	NVR_ASSET_OP_LOAD_OUTER_TERRAIN = 10,
	NVR_ASSET_OP_LOAD_OUTER_GRASS   = 11,
	NVR_ASSET_OP_EVICT_OUTER_CELL   = 12,
	NVR_ASSET_OP_SLAB_CREATED       = 13,
	NVR_ASSET_OP_SLAB_FREED         = 14,
};

enum NvrAssetTexFlags : uint32_t {
	NVR_ASSET_TEX_SRGB          = 1u << 0,
	NVR_ASSET_TEX_ALLOW_BSA     = 1u << 1,
	NVR_ASSET_TEX_PREFER_LOOSE  = 1u << 2,
	NVR_ASSET_TEX_HIGH_PRIORITY = 1u << 3,
	NVR_ASSET_TEX_ALPHA_MIPS    = 1u << 4, // Rebuild mips 1..N alpha coverage in-place (cutoff u8 in req.extra & 0xFF)
	NVR_ASSET_TEX_POOL_SHIFT    = 5u,
	NVR_ASSET_TEX_POOL_MASK     = 0x3u << 5u, // Lifetime-segregated slab pool tag (bits 5..6)
	NVR_ASSET_TEX_POOL_WORLD    = 0u << 5u,   // OuterRingLod / worldspace-scoped textures
	NVR_ASSET_TEX_POOL_RMAOS    = 1u << 5u,   // PBR _rmaos / _coat sidecar textures
	NVR_ASSET_TEX_POOL_OFFLOAD  = 2u << 5u,   // TextureOffload streaming high-res textures
	NVR_ASSET_TEX_POOL_MIPTAIL  = 3u << 5u,   // Persistent low-mip tail textures (Tier 3)
};

static inline uint32_t NvrAssetTexPool(uint32_t flags) {
	return (flags & NVR_ASSET_TEX_POOL_MASK) >> NVR_ASSET_TEX_POOL_SHIFT;
}

struct NvrAssetRequest {
	uint64_t reqId;
	uint32_t op;
	uint32_t flags;       // NvrAssetTexFlags for LOAD_TEXTURE; VkBufferUsageFlags for UPLOAD_BUFFER; client-owned GPU slot for LOAD_OUTER_TERRAIN / LOAD_OUTER_GRASS
	uint32_t minMip;      // LOAD_TEXTURE: first mip level to keep (0 = full); LOAD_OUTER_*: cellX
	uint32_t maxDim;      // LOAD_TEXTURE: drop top mips larger than maxDim (0 = unlimited); LOAD_OUTER_*: cellY
	uint64_t resourceId;  // RELEASE: resourceId to free; UPLOAD_BUFFER / LOAD_OUTER_*: bulkOffset
	uint64_t size;        // UPLOAD_BUFFER / LOAD_OUTER_*: byte count / slot capacity in bulk SHM (0 = full bulk)
	uint32_t extra;       // UPLOAD_BUFFER: bit 0 = deviceAddress
	uint32_t reserved;
	char     relPath[260];
};
static_assert(sizeof(NvrAssetRequest) == 312, "NvrAssetRequest layout mismatch");

struct NvrAssetCompletion {
	uint64_t reqId;
	uint32_t op;
	int32_t  status;          // 0 = OK, negative = error
	uint64_t resourceId;      // helper-owned handle ID (for OP_RELEASE)
	uint64_t timelineVal;     // semDone value to GPU-wait before reading
	uint64_t handleToParent;  // duplicated OPAQUE_WIN32 NT handle valid in parent process
	uint32_t vkFormat;
	uint32_t width;
	uint32_t height;
	uint32_t mipLevels;
	uint32_t usage;
	uint32_t flags;
	uint32_t layout;
	uint32_t memoryTypeIndex;
	uint64_t allocationSize;
	uint64_t bufferSize;      // requested buffer size for UPLOAD_BUFFER
	uint32_t dedicated;
	uint32_t allowSrgbView;
	uint32_t deviceAddress;
	uint32_t slabId;          // 0 = dedicated memory, >0 = sub-allocated inside slabId
	uint64_t slabOffset;
	char     detail[64];
};
static_assert(sizeof(NvrAssetCompletion) == 176, "NvrAssetCompletion layout mismatch");

struct NvrAssetShared {
	uint32_t magic;
	uint32_t version;
	uint32_t size;
	uint32_t parentPid;

	uint32_t vendorId;
	uint32_t deviceLuidValid;
	uint8_t  deviceLuid[8];
	uint8_t  deviceUuid[16];
	uint64_t semDoneHandle;   // duplicated DXVK timeline semaphore handle valid in helper
	uint64_t bulkBytes;
	volatile uint32_t setupDone;
	volatile uint32_t quit;
	volatile uint32_t state;  // NvrAssetState
	volatile uint32_t deviceLocalVramMB;
	volatile uint32_t clientFlags;
	volatile uint32_t serverFlags;

	// Helper-side telemetry (updated periodically and on init/release; aligned 8 bytes)
	volatile uint64_t helperVramBudgetBytes;
	volatile uint64_t helperVramUsageBytes;
	volatile uint64_t helperSlabTotalBytes;
	volatile uint64_t helperSlabUsedBytes;
	volatile uint64_t helperDedicatedBytes;
	volatile uint32_t helperSlabCount;
	volatile uint32_t helperDedicatedCount;

	char     dataDir[260];    // UTF-8 game Data directory path
	uint32_t bsaCount;
	char     bsaNames[NVR_ASSET_MAX_BSAS][128];  // load-order BSA filenames relative to Data
	char     statusMsg[256];

	volatile uint32_t reqHead;   // producer (game) writes reqHead
	volatile uint32_t reqTail;   // consumer (helper) writes reqTail
	uint32_t padRing0[14];
	NvrAssetRequest reqRing[NVR_ASSET_RING_CAPACITY];

	volatile uint32_t cmpHead;   // producer (helper) writes cmpHead
	volatile uint32_t cmpTail;   // consumer (game) writes cmpTail
	uint32_t padRing1[14];
	NvrAssetCompletion cmpRing[NVR_ASSET_RING_CAPACITY];
};
static_assert((sizeof(NvrAssetShared) & 7u) == 0u, "NvrAssetShared alignment");

// 64-byte GpuWorldVertex mirrored in protocol for 64-bit NIF packing
struct NvrGpuWorldVertex {
	float    posU[4];
	float    normV[4];
	float    tanSign[4];
	uint32_t extra[4];
};
static_assert(sizeof(NvrGpuWorldVertex) == 64, "NvrGpuWorldVertex layout mismatch");

// Compact 32-byte outer vertex for 64-bit VRAM mega-buffers (matches GLSL GpuOuterVertex)
struct NvrOuterVertex {
	float    pos[3];    // exact object-space float3
	uint32_t uvHalf;    // packHalf2x16(u, v)
	uint32_t normOct;   // packSnorm2x16(octEncode(normal))
	uint32_t tanSnorm;  // packSnorm4x8(tan.x, tan.y, tan.z, hasTangent ? 1 : 0)
	uint32_t color;     // D3DCOLOR (A<<24 | R<<16 | G<<8 | B)
	uint32_t splat;     // packed 4xuint8 terrain splat weights
};
static_assert(sizeof(NvrOuterVertex) == 32, "NvrOuterVertex layout mismatch");

struct NvrOuterSubmeshInst {
	uint32_t firstIndex;
	uint32_t indexCount;
	int32_t  vertexOffset;
	uint32_t flags;         // GW_FLAG_* bits (twoSided, alphaTest, specular, clampU/V, hasTangent, hasVColor, hasGlow)
	float    pos[3];        // world-space position
	float    rot[3];        // Gamebryo Euler XYZ radians (REFR DATA)
	float    scale;
	float    alphaRef;      // 0..1
	float    bmin[3];       // model-space AABB min
	float    bmax[3];       // model-space AABB max
	float    emit[3];       // emissive RGB * emitMult
	float    specPower;     // NiMaterialProperty glossiness
	uint32_t diffTexIdx;    // index into cell's texture path table (0xFFFFFFFF = none)
	uint32_t normTexIdx;    // index into cell's texture path table (0xFFFFFFFF = none)
	uint32_t glowTexIdx;    // index into cell's texture path table (0xFFFFFFFF = none; for terrain splat = diff1)
	uint32_t refFid;        // canonical REFR FormID for live disabled check
	uint32_t xespParentFid; // canonical XESP enable-parent FormID (0 = none)
	uint32_t xespFlags;     // XESP flags (bit 0 = opposite of parent)
	uint32_t extraTexIdx[5];// objects: extraTexIdx[0]=_rmaos, [1]=_m envMask; terrain: diff2, diff3, norm1, norm2, norm3
	float    envMapScale;   // BSShaderPPLightingProperty::fEnvMapScale when GW_FLAG_ENV_MAPPED is set
};
static_assert(sizeof(NvrOuterSubmeshInst) == 136, "NvrOuterSubmeshInst layout mismatch");

struct NvrOuterCellHeader {
	int32_t  cellX;
	int32_t  cellY;
	uint32_t instCount;
	uint32_t texCount;
	uint32_t texTableOffset; // byte offset from start of BulkPtr to packed NUL-terminated UTF-8 paths
	uint32_t totalBytes;
};
static_assert(sizeof(NvrOuterCellHeader) == 24, "NvrOuterCellHeader layout mismatch");
