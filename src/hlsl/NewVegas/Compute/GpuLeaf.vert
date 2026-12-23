// Bindless vertex-pulling shader for GPU-driven SpeedTree leaves (Step 1).
// Mirrors STLEAF001.vso.hlsl (billboard expansion, wind swing, branch matrix skinning,
// backlit translucency, and sun/ambient split for FoliageDeferred).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuLeaf.vert.spv GpuLeaf.vert
#version 450

struct GpuLeafFrame {
    vec4  vpRows[4];       // columns of camera-relative WorldViewProj
    vec4  camWorldPos;     // xyz = camera world pos, w = linearSceneOut (0/1)
    vec4  viewport;        // x = activeW, y = activeH, z = linearGamma, w = invLinearGamma
    vec4  ambientColor;    // rgb = stored ambient color, w = fogEnabled (0/1)
    vec4  diffuseColor;    // rgb = stored directional sun diffuse color, w = sunScaleX
    vec4  fogColor;        // rgb = stored fog color, w = shadowFormatZ (1 exterior, 0 interior)
    vec4  fogParams;       // x = fogStart, y = invFogRange, z = fogPower, w = mipBias
    vec4  sunDirWorld;     // xyz = world sun direction, w = normalAdjustY
    vec4  translucency;    // x = strength, y = power, z = gate, w = alphaHashLive (0/1)
    vec4  alphaHash;       // x = mode, y = noiseOffset, z = edgeWidth+16*style, w = farCoverage
    vec4  leafStorm;       // x = swingScale, y = flutterAmp, z = flutterPhase, w = 0
    vec4  plantWind[3];    // TESR_PlantLeafWind, Wind2, Wind3
    vec4  rockParams;      // WindA (0x01200658)
    vec4  rustleParams;    // WindB (0x01200668)
    vec4  windMatrixes[16];// 4 x 4x4 BranchRows (0x01200688)
    vec4  skySH[9];        // TESR_SkyIrradianceObjects[0..8]
    vec4  misc;            // x = instanceCount, y = linScaleAmbient, z = linScaleSky, w = debugMode
};

struct GpuLeafInstance {
    vec4  row0;            // cam-rel object->world affine row 0
    vec4  row1;            // cam-rel object->world affine row 1
    vec4  row2;            // cam-rel object->world affine row 2
    vec4  camRightModel;   // xyz = model-space camera right, w = alphaRef (0..1)
    vec4  camUpModel;      // xyz = model-space camera up,    w = fadeAlpha (0..1)
    vec4  sunDirModel;     // xyz = model-space sun dir,      w = sunScaleOverride (>0 overrides frame)
    uvec4 geom;            // x = firstIndex, y = indexCount, z = vertexOffset, w = flags (bits 0..1 clampUV, bit 2 alphaTest, bit 3 hasSun)
    uvec4 tex;             // x = diffSlot, y = leafTableBase (vec4 offset), z = leafTableCount (<=48), w = 0
}; // 128 bytes

struct GpuLeafVertex {
    float px, py, pz;
    float u, v;
    float nx, ny, nz;
    float bx, by, bz, bw;  // x = branch blend, y = matrix idx, z = leaf idx + light scale, w = corner scale
}; // 48 bytes

layout(set = 1, binding = 0, std430) readonly buffer FrameBuf    { GpuLeafFrame f; };
layout(set = 1, binding = 1, std430) readonly buffer InstanceBuf { GpuLeafInstance instances[]; };
layout(set = 1, binding = 2, std430) readonly buffer VertexBuf   { GpuLeafVertex vertices[]; };
layout(set = 1, binding = 3, std430) readonly buffer LeafDataBuf { vec4 leafData[]; };

layout(location = 0) out vec3 v_worldPos;
layout(location = 1) out vec2 v_uv;
layout(location = 2) out vec3 v_sunStored;
layout(location = 3) out vec3 v_ambStored;
layout(location = 4) out float v_fogAmt;
layout(location = 5) flat out uint v_instIdx;

float WrapPi(float vv, float scl) {
    return fract(vv * scl + 0.5) * 6.28318548 - 3.14159274;
}

float PlantLeafGust(vec2 worldXY, vec2 dir, float time) {
    const float w0 = 0.5 + 0.5 * sin(time - dot(worldXY, dir) * 0.0022);
    const float w1 = 0.75 + 0.25 * sin(time * 0.43 - dot(worldXY, vec2(-dir.y, dir.x)) * 0.0011);
    return w0 * w0 * w1;
}

float FoliageTranslucency(vec3 N, vec3 lback, vec3 pt, vec3 lsun) {
    const vec3 V = -pt / max(length(pt), 1.0e-6);
    const float backLit = clamp(-dot(N, lback), 0.0, 1.0);
    const float alignV = pow(clamp(dot(V, -lsun), 0.0, 1.0), max(f.translucency.y, 1.0e-4));
    const float gateF = clamp(lsun.z * f.translucency.z, 0.0, 1.0);
    return f.translucency.x * backLit * alignV * gateF;
}

vec3 SkyAmbientStored(vec3 N, float gamma, float invGamma) {
    if (f.misc.z <= 0.0) return vec3(0.0);
    const vec3 E = f.skySH[0].rgb
                 + f.skySH[1].rgb * N.y
                 + f.skySH[2].rgb * N.z
                 + f.skySH[3].rgb * N.x
                 + f.skySH[4].rgb * (N.x * N.y)
                 + f.skySH[5].rgb * (N.y * N.z)
                 + f.skySH[6].rgb * (3.0 * N.z * N.z - 1.0)
                 + f.skySH[7].rgb * (N.x * N.z)
                 + f.skySH[8].rgb * (N.x * N.x - N.y * N.y);
    const vec3 skyLin = ((gamma > 1.0) ? pow(max(E, vec3(0.0)), vec3(0.5 * gamma)) : sqrt(max(E, vec3(0.0)))) * f.misc.z;
    return (gamma > 1.0) ? pow(max(skyLin, vec3(0.0)), vec3(invGamma)) : skyLin;
}

void main() {
    const uint instIdx = uint(gl_InstanceIndex);
    const uint vtxIdx  = uint(gl_VertexIndex);
    if (instIdx >= uint(f.misc.x + 0.5) || vtxIdx >= 8388608u) {
        gl_Position = vec4(2.0, 2.0, 0.5, 1.0);
        v_worldPos = vec3(0.0); v_uv = vec2(0.0);
        v_sunStored = vec3(0.0); v_ambStored = vec3(0.0);
        v_fogAmt = 0.0; v_instIdx = 0u;
        return;
    }

    const GpuLeafInstance inst = instances[instIdx];
    const GpuLeafVertex vert = vertices[vtxIdx];
    const vec4 tmpV0 = vec4(vert.px, vert.py, vert.pz, 1.0);
    const vec4 tmpV3 = vec4(vert.bx, vert.by, vert.bz, vert.bw);
    const vec3 baseN = vec3(vert.nx, vert.ny, vert.nz);

    // Match STLEAF001.vso.hlsl swing + storm + plant wind gust math
    float aa = WrapPi(tmpV3.z * 0.020833334 + f.rustleParams.y, 0.499999583);
    float bStorm = WrapPi(tmpV3.z * 0.020833334 + f.rockParams.y, 0.499999583);
    float swingA = sin(aa) * f.rustleParams.z * f.rustleParams.x;
    float swingB = sin(bStorm) * f.rockParams.z * f.rockParams.x;

    if (f.leafStorm.y > 0.0) {
        const float flutter = f.leafStorm.y * sin(f.leafStorm.z + tmpV3.z * 1.7);
        swingA = swingA * f.leafStorm.x + flutter;
        swingB = swingB * f.leafStorm.x + flutter * 0.7;
    }

    float leafLean = 0.0;
    if (f.plantWind[0].w > 0.0) {
        const vec2 baseXY = vec2(inst.row0.w, inst.row1.w) + f.camWorldPos.xy;
        const float gust = PlantLeafGust(baseXY, f.plantWind[0].xy, f.plantWind[0].z);
        const float flutter = f.plantWind[1].x * sin(2.0 * f.plantWind[0].z + tmpV3.z * 1.7 + (baseXY.x - baseXY.y) * 0.0078125);
        const float boost = 1.0 + f.plantWind[1].w * gust;
        swingA = swingA * boost + flutter;
        swingB = swingB * boost + flutter * 0.7;
        const float rise = clamp(tmpV0.z * f.plantWind[1].z, 0.0, 1.0);
        leafLean = f.plantWind[1].y * gust * rise * rise;
    }

    aa = WrapPi(swingA, 0.159154937);
    const vec3 locAxis1 = vec3(cos(aa), -sin(aa), 0.0);
    const vec3 locTan1  = vec3(sin(aa),  cos(aa), 0.0);

    const float bb = WrapPi(swingB, 0.159154937);
    const vec3 locAxis2 = vec3(0.0, cos(bb), -sin(bb));
    const vec3 locTan2  = vec3(0.0, sin(bb),  cos(bb));

    const uint maxLeaf = (inst.tex.z > 0u) ? (inst.tex.z - 1u) : 0u;
    const uint leafIdx = min(uint(max(floor(tmpV3.z), 0.0)), maxLeaf);
    const uint matIdx  = min(uint(max(floor(tmpV3.y), 0.0)), 12u);
    const vec4 leafV   = tmpV3.w * leafData[inst.tex.y + leafIdx];

    const float d1 = dot(locAxis1, inst.camRightModel.xyz);
    const float d2 = dot(locAxis1, inst.camUpModel.xyz);

    const float pt = dot(locAxis2, leafV.xyz);
    const vec4 tmpR5 = vec4(d1 * pt, pt * dot(locTan1, inst.camRightModel.xyz), pt * inst.camRightModel.z, 0.0);

    const float qq = dot(locTan2, leafV.xyz);
    const vec4 tmpR1 = vec4(d2 * qq, dot(locTan1, inst.camUpModel.xyz) * qq, qq * inst.camUpModel.z, 0.0);

    const vec4 localP = tmpR5 + tmpR1 + tmpV0;
    const vec4 locSkinned = vec4(
        dot(f.windMatrixes[matIdx + 0u], localP),
        dot(f.windMatrixes[matIdx + 1u], localP),
        dot(f.windMatrixes[matIdx + 2u], localP),
        dot(f.windMatrixes[matIdx + 3u], localP));
    const vec4 posModel = mix(localP, locSkinned, clamp(tmpV3.x, 0.0, 1.0));

    vec3 wp = vec3(
        dot(inst.row0.xyz, posModel.xyz) + inst.row0.w,
        dot(inst.row1.xyz, posModel.xyz) + inst.row1.w,
        dot(inst.row2.xyz, posModel.xyz) + inst.row2.w);
    if (leafLean != 0.0) {
        wp.xy += f.plantWind[2].xy * leafLean;
    }

    const vec4 clip = vec4(
        dot(f.vpRows[0].xyz, wp) + f.vpRows[0].w,
        dot(f.vpRows[1].xyz, wp) + f.vpRows[1].w,
        dot(f.vpRows[2].xyz, wp) + f.vpRows[2].w,
        dot(f.vpRows[3].xyz, wp) + f.vpRows[3].w);

    const vec2 halfPxClip = vec2(1.0 / max(f.viewport.x, 1.0), 1.0 / max(f.viewport.y, 1.0)) * clip.w;
    gl_Position = vec4(clip.x + halfPxClip.x, -clip.y + halfPxClip.y, clip.z, clip.w);

    // Bent normal in model space (matches STLEAF001.vso.hlsl)
    const float lvLen2 = dot(leafV.xyz, leafV.xyz);
    const vec3 leafDir = (lvLen2 > 1.0e-10) ? (leafV.xyz * inversesqrt(lvLen2)) : vec3(0.0, 0.0, 1.0);
    const vec3 Nraw = leafDir * f.sunDirWorld.w + baseN;
    const float nLen2 = dot(Nraw, Nraw);
    const vec3 N = (nLen2 > 1.0e-10) ? (Nraw * inversesqrt(nLen2)) : vec3(0.0, 0.0, 1.0);

    const bool hasSun = (inst.geom.w & 8u) != 0u;
    const float lightScale = fract(tmpV3.z);
    float nDotL = hasSun ? clamp(dot(N, inst.sunDirModel.xyz), 0.0, 1.0) : 0.0;
    if (hasSun && f.translucency.x > 0.0 && f.fogColor.w > 0.5) {
        nDotL += FoliageTranslucency(N, inst.sunDirModel.xyz, wp, f.sunDirWorld.xyz) * f.fogColor.w;
    }

    const float sunScale = (inst.sunDirModel.w > 0.0) ? inst.sunDirModel.w : f.diffuseColor.w;
    v_sunStored = hasSun ? (lightScale * nDotL * f.diffuseColor.rgb * sunScale) : vec3(0.0);

    vec3 ambCol = f.ambientColor.rgb;
    if (f.fogColor.w > 0.5 && f.misc.z > 0.0) {
        const vec3 worldN = vec3(dot(inst.row0.xyz, N), dot(inst.row1.xyz, N), dot(inst.row2.xyz, N));
        const float wn2 = dot(worldN, worldN);
        const vec3 wNu = (wn2 > 1.0e-10) ? (worldN * inversesqrt(wn2)) : vec3(0.0, 0.0, 1.0);
        const float gamma = f.viewport.z;
        const float invGamma = f.viewport.w;
        const vec3 ambLin = (gamma > 1.0) ? pow(max(ambCol, vec3(0.0)), vec3(gamma)) : ambCol;
        const vec3 skyLin = (gamma > 1.0) ? pow(max(SkyAmbientStored(wNu, gamma, invGamma), vec3(0.0)), vec3(gamma)) : SkyAmbientStored(wNu, gamma, invGamma);
        const vec3 totLin = ambLin * f.misc.y + skyLin;
        ambCol = (gamma > 1.0) ? pow(max(totLin, vec3(0.0)), vec3(invGamma)) : totLin;
    }
    v_ambStored = lightScale * ambCol;

    float fogAmt = 0.0;
    if (f.ambientColor.w > 0.5) {
        const float rawFog = clamp((length(wp) - f.fogParams.x) * f.fogParams.y, 0.0, 1.0);
        fogAmt = (rawFog > 0.0) ? pow(rawFog, max(f.fogParams.z, 1.0e-4)) : 0.0;
    }
    v_fogAmt   = fogAmt;
    v_worldPos = wp;
    v_uv       = vec2(vert.u, vert.v);
    v_instIdx  = instIdx;
}
