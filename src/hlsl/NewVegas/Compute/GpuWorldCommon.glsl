// Shared std430 layouts for GPU-driven static world rendering (1.9-gpuworld).
// Must match structs in src/core/GpuDrivenWorld.cpp byte-for-byte.

struct GpuWorldVertex {
    vec4  pos_u;     // xyz = object-space pos, w = u
    vec4  norm_v;    // xyz = object-space smooth normal, w = v
    vec4  tan_sign;  // xyz = object-space tangent, w = hasTangent (1.0 or 0.0)
    uvec4 extra;     // x = packed ABGR vertex color, y = packed 4xuint8 local bone indices, z = packed 4xunorm8 bone weights, w = 0
}; // 64 bytes

struct GpuOuterVertex {
    float px, py, pz; // object-space pos (explicit float3 avoids std430 vec3 padding ambiguity)
    uint  uvHalf;     // packHalf2x16(u, v)
    uint  normOct;    // packSnorm2x16(octEncode(normal))
    uint  tanSnorm;   // packSnorm4x8(tan.xyz, hasTangent)
    uint  color;      // packed D3DCOLOR (A<<24 | R<<16 | G<<8 | B)
    uint  splat;      // packed 4xuint8 terrain splat weights
}; // 32 bytes

vec3 UnpackOctSnorm2x16(uint p) {
    vec2 e = unpackSnorm2x16(p);
    vec3 n = vec3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0) {
        n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    }
    return normalize(n);
}

struct GpuWorldInstance {
    vec4  row0;       // cam-rel object->world affine row 0
    vec4  row1;       // cam-rel object->world affine row 1
    vec4  row2;       // cam-rel object->world affine row 2
    vec4  bmin;       // xyz = object-space AABB min, w = alphaRef (0..1)
    vec4  bmax;       // xyz = object-space AABB max, w = instance fade alpha (0..1, 1.0 = solid)
    uvec4 geom;       // x = firstIndex, y = indexCount, z = vertexOffset, w = flags
    uvec4 tex;        // x = diffuseSlot, y = normalSlot, z = glowSlot, w = envMaskSlot
    vec4  matParams;  // x = rule roughMin (<0: none), y = envStrength (or rule metal), z = emitR, w = emitG
    vec4  matParams2; // x = emitB, y = envNoMask, z = specPower, w = rule roughMax
}; // 144 bytes

struct DrawIndexedIndirectCmd {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int  vertexOffset;
    uint firstInstance;
}; // 20 bytes

struct GpuWorldFrame {
    vec4  vpRows[4];       // columns of WorldViewProjMatrix (cam-rel world -> D3D9 clip)
    vec4  frustumPlanes[6];// normalized frustum planes in cam-rel world space
    vec4  hizOrigin;       // xyz = curCam - prevCam, w = prevHizValid (> 0.5)
    vec4  hizSide;         // xyz = prevView.side * fu, w = Ou
    vec4  hizUp;           // xyz = prevView.up * (-fv), w = Ow
    vec4  hizFwd;          // xyz = prevView.fwd, w = prevView.n
    vec4  hizDim;          // x = prevW0, y = prevH0, z = curW0, w = curH0
    uvec4 prevHizLvl[6];   // x = off, y = w, z = h, w = 0
    uvec4 curHizLvl[6];    // x = off, y = w, z = h, w = 0
    vec4  ambientColor;    // rgb = cell ambient (linear), w = linearGamma
    vec4  fogColor;        // rgb = fog color (stored), w = fogEnabled
    vec4  fogParams;       // x = fogStart, y = invFogRange, z = fogPower, w = invLinearGamma
    vec4  skySH[9];        // TESR_SkyIrradianceObjects[0..8]
    vec4  sunDir;          // xyz = sunDir, w = linScaleSky
    vec4  misc;            // x = instanceCount, y = debugMode, z = linearSceneOut, w = deferredSheen
    vec4  misc2;           // x = linScaleAmbient, y = pbrRoughnessScale, z = twoPassEnabled, w = maxDrawCap
    vec4  viewport;        // x = rectW, y = rectH, z = depthTexW, w = depthTexH
    vec4  pbrEnv;          // x = glowScale (TESR_LinearScales.w), y = metalLookBare, z = metalLookPolished, w = pbrMetalStrength
    vec4  alphaHash;       // AlphaHash::Constant (x=mode, y=noiseOffset, z=edgeWidth+16*style, w=farCoverage)
    vec4  texParams;       // x = mipBias (TAAEffect::WorldMipBias(), <= 0), y = alphaHashLive (0/1), z = waterTimeSec, w = waterReflectivity
    vec4  terrainSkySH[9]; // TESR_SkyIrradianceTerrain[0..8]
    vec4  terrainData;     // x = LinScale(Data.w), y = Data.y (roughScale), z = LinScale(SkyData.x), w = ExtraData.y (saturation)
    vec4  terrainAmbient;  // rgb = linearized sunAmbient, w = reversedDepth (1.0/0.0)
    vec4  terrainMacro;    // TESR_TerrainMacroData (x=strength, y=1/size, z=brightness, w=tint)
    vec4  camWorldPos;     // xyz = sCamOrigin, w = isOuterPass (1.0 outer, 0.0 near)
    vec4  outerObjClip;    // x = outerObjRadius (0 off), y = invFeather, z = ditherFrameOff, w = active
    vec4  outerTerClip;    // x = outerTerRadius (0 off), y = invFeather, z = ditherFrameOff, w = active
    vec4  outerGrassFade;  // x = innerStart, y = innerEnd, z = outerStart, w = outerEnd
    vec4  vanillaBridge;   // x = amount (0..1, 0 off), y = overMaps (0/1), z = dielectricMax, w = unused
    vec4  outerDelta;      // xyz = curCam - outerAnchor, w = unused (total 1024 bytes)
};

// geom.w flags:
// bit 0: twoSided
// bit 1: alphaTest
// bit 2: specular
// bit 3: hasSun
// bit 4: clampU
// bit 5: clampV
// bit 6: hasTangent
// bit 7: noHighlight
// bits 8..11: materialClass (1..15)
// bit 12: hasVColor
// bit 13: isExterior
// bit 14: envMapped (FromGameData)
// bit 15: hasGlow (tex[2])
// bit 16: skinned (BonesBuf palette)
// bits 17..31: boneBase (15-bit starting bone index in BonesBuf, 0..32767)
#define GW_FLAG_TWO_SIDED      0x0001u
#define GW_FLAG_ALPHA_TEST     0x0002u
#define GW_FLAG_SPECULAR       0x0004u
#define GW_FLAG_HAS_SUN        0x0008u
#define GW_FLAG_CLAMP_U        0x0010u
#define GW_FLAG_CLAMP_V        0x0020u
#define GW_FLAG_HAS_TANGENT    0x0040u
#define GW_FLAG_NO_HIGHLIGHT   0x0080u
#define GW_FLAG_HAS_VCOLOR     0x1000u
#define GW_FLAG_IS_EXTERIOR    0x2000u
#define GW_FLAG_ENV_MAPPED     0x4000u
#define GW_FLAG_HAS_GLOW       0x8000u
#define GW_FLAG_SKINNED        0x00010000u
#define GW_FLAG_OUTER_GRASS    0x00020000u
#define GW_FLAG_OUTER_BUSH     0x00040000u
#define GW_FLAG_OUTER_WATER    0x00080000u
