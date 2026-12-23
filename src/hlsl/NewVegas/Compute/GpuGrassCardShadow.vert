// Programmable vertex-pulling sun shadow caster shader for GPU-driven vanilla grass cards (1.9-gpuworld).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuGrassCardShadow.vert.spv GpuGrassCardShadow.vert
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "GpuGrassCardCommon.glsl"

layout(set = 1, binding = 0, std430) readonly buffer FrameBuf    { GpuGrassFrame f; };
layout(set = 1, binding = 1, std430) readonly buffer BatchBuf    { GpuGrassBatch batches[]; };
layout(set = 1, binding = 2, std430) readonly buffer TuftBuf     { vec4 tufts[]; };
layout(set = 1, binding = 3, std430) readonly buffer VisBuf      { GpuGrassVisibleTuft vis[]; };
layout(set = 1, binding = 4, std430) readonly buffer VertexBuf   { GpuWorldVertex vertices[]; };

layout(push_constant) uniform GrassShadowPush {
    vec4  vpRows[4]; // transposed cascade ShadowCameraToLight
    uvec4 meta;      // x = maxVis, y = isFarCascade (0=near, 1=mid/far)
} pc;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec3 v_depthFadeAlpha; // x = light depth, y = fade, z = per-batch alphaRef
layout(location = 2) flat out uint v_texSlot;

void main() {
    const uint visIdx = uint(gl_InstanceIndex);
    const uint vtxIdx = uint(gl_VertexIndex);
    if (visIdx >= pc.meta.x || vtxIdx >= 8388608u) {
        gl_Position = vec4(2.0, 2.0, 0.5, 1.0);
        v_uv = vec2(0.0); v_depthFadeAlpha = vec3(1.0, 0.0, 0.4); v_texSlot = 0u;
        return;
    }

    const GpuGrassVisibleTuft vinfo = vis[visIdx];
    const GpuGrassBatch batch = batches[vinfo.data.x];
    const vec4 inst = tufts[vinfo.data.y];
    const float fade = uintBitsToFloat(vinfo.data.z);
    const vec2 packedW = unpackHalf2x16(vinfo.data.w);
    const float thinWiden = max(packedW.x, 1.0);
    const GpuWorldVertex vert = vertices[vtxIdx];

    const uint c = vert.color;
    const float vertAlpha = ((batch.geom.w & 8u) != 0u) ? (float((c >> 24u) & 0xFFu) / 255.0) : 1.0;

    const vec3 relPos = inst.xyz - f.camPos.xyz;
    vec3 posW, unusedN;
    float unusedLs, unusedBr;
    ComputeGrassLocalOffset(inst, relPos, batch, f, vert, vertAlpha, thinWiden, (pc.meta.y != 0u), posW, unusedN, unusedLs, unusedBr);

    const vec3 wp = posW + relPos;
    const vec4 clip = vec4(
        dot(pc.vpRows[0].xyz, wp) + pc.vpRows[0].w,
        dot(pc.vpRows[1].xyz, wp) + pc.vpRows[1].w,
        dot(pc.vpRows[2].xyz, wp) + pc.vpRows[2].w,
        dot(pc.vpRows[3].xyz, wp) + pc.vpRows[3].w);

    const float pz = max(clip.z, 0.0);
    gl_Position = vec4(clip.x, -clip.y, pz, clip.w);

    v_uv = vec2(vert.u, vert.v);
    const float rawAlphaRef = (batch.lodBatch.w > 0.0) ? batch.lodBatch.w : 0.4;
    const float alphaRef = max(rawAlphaRef * 0.72, 0.12);
    v_depthFadeAlpha = vec3(pz / max(clip.w, 1.0e-6), fade, alphaRef);
    const uint smpIdx = (batch.geom.w >> 5u) & 3u;
    v_texSlot = (batch.texAndTufts.x & 0x3FFFFFFFu) | (smpIdx << 30u);
}
