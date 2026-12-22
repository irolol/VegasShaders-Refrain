// Programmable vertex-pulling shader for GPU-driven vanilla grass cards (1.9-gpuworld).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuGrassCard.vert.spv GpuGrassCard.vert
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "GpuGrassCardCommon.glsl"

layout(set = 1, binding = 0, std430) readonly buffer FrameBuf    { GpuGrassFrame f; };
layout(set = 1, binding = 1, std430) readonly buffer BatchBuf    { GpuGrassBatch batches[]; };
layout(set = 1, binding = 2, std430) readonly buffer TuftBuf     { vec4 tufts[]; };
layout(set = 1, binding = 3, std430) readonly buffer VisBuf      { GpuGrassVisibleTuft vis[]; };
layout(set = 1, binding = 4, std430) readonly buffer VertexBuf   { GpuWorldVertex vertices[]; };

layout(location = 0) out vec3 v_worldPos;
layout(location = 1) out vec3 v_lightNormal;
layout(location = 2) out vec2 v_uv;
layout(location = 3) out vec4 v_color;
layout(location = 4) out vec4 v_amount;       // x = lightScale, y = lightScale*ndotl*addl, z = lightScale*addl, w = translucentF
layout(location = 5) out vec4 v_fogAndFade;   // xyz = stored fogColor, w = fade
layout(location = 6) out float v_fogAmt;
layout(location = 7) out float v_bendDebug;
layout(location = 8) flat out uint v_batchIdx;

float FoliageTranslucency(vec3 N, vec3 lback, vec3 pt, vec3 lsun) {
    const vec3 V = -pt / max(length(pt), 1.0e-6);
    const float backLit = clamp(-dot(N, lback), 0.0, 1.0);
    const float alignV = pow(clamp(dot(V, -lsun), 0.0, 1.0), max(f.translucency.y, 1.0e-4));
    const float gateF = clamp(lsun.z * f.translucency.z, 0.0, 1.0);
    return f.translucency.x * backLit * alignV * gateF;
}

void main() {
    const uint visIdx = uint(gl_InstanceIndex);
    const uint vtxIdx = uint(gl_VertexIndex);
    if (visIdx >= (f.limits.x * 2u) || vtxIdx >= 2097152u) {
        gl_Position = vec4(2.0, 2.0, 0.5, 1.0);
        v_worldPos = vec3(0.0); v_lightNormal = vec3(0.0, 0.0, 1.0);
        v_uv = vec2(0.0); v_color = vec4(1.0); v_amount = vec4(0.0);
        v_fogAndFade = vec4(0.0); v_fogAmt = 0.0; v_bendDebug = 0.0; v_batchIdx = 0u;
        return;
    }

    const GpuGrassVisibleTuft vinfo = vis[visIdx];
    const GpuGrassBatch batch = batches[vinfo.data.x];
    const vec4 inst = tufts[vinfo.data.y];
    const float fade = uintBitsToFloat(vinfo.data.z);
    const GpuWorldVertex vert = vertices[vtxIdx];

    // Unpack D3DCOLOR (A<<24 | R<<16 | G<<8 | B)
    const uint c = vert.extra.x;
    const bool hasVCol = (batch.geom.w & 8u) != 0u;
    const vec4 vcol = hasVCol ? vec4(
        float((c >> 16u) & 0xFFu) / 255.0,
        float((c >> 8u)  & 0xFFu) / 255.0,
        float(c          & 0xFFu) / 255.0,
        float((c >> 24u) & 0xFFu) / 255.0) : vec4(1.0);

    const vec3 relPos = inst.xyz - f.camPos.xyz;
    vec3 posW, lightN;
    float lightScale, bendReach;
    ComputeGrassLocalOffset(inst, relPos, batch, f, vert, vcol.a, posW, lightN, lightScale, bendReach);

    const vec3 wp = posW + relPos;
    const vec4 clip = vec4(
        dot(f.vpRows[0].xyz, wp) + f.vpRows[0].w,
        dot(f.vpRows[1].xyz, wp) + f.vpRows[1].w,
        dot(f.vpRows[2].xyz, wp) + f.vpRows[2].w,
        dot(f.vpRows[3].xyz, wp) + f.vpRows[3].w);

    gl_Position = vec4(clip.x, -clip.y, clip.z, clip.w);

    const vec3 sunDir = f.sunDir.xyz;
    float ndotl = clamp(dot(sunDir, lightN), 0.0, 1.0);
    float transF = 0.0;
    if (f.translucency.x > 0.0) {
        transF = FoliageTranslucency(lightN, sunDir, wp, sunDir);
        ndotl += transF;
    }

    float fogAmt = 0.0;
    if (f.fogColor.w > 0.5) {
        const float dist = length(vec3(clip.xy, clip.w - clip.z));
        const float rawFog = clamp((dist - f.fogParams.x) * f.fogParams.y, 0.0, 1.0);
        fogAmt = pow(rawFog, max(f.fogParams.z, 1.0e-4));
    }

    const float addlX = f.sunDir.w;
    v_worldPos    = wp;
    v_lightNormal = lightN;
    v_uv          = vec2(vert.pos_u.w, vert.norm_v.w);
    v_color       = vcol;
    v_amount      = vec4(lightScale, lightScale * ndotl * addlX, lightScale * addlX, transF);
    v_fogAndFade  = vec4(f.fogColor.rgb, fade);
    v_fogAmt      = fogAmt;
    v_bendDebug   = bendReach * f.materialParams.w;
    v_batchIdx    = vinfo.data.x;
}
