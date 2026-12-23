// Programmable vertex-pulling shader for GPU-driven sun shadow cascades (1.9-gpuworld).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuShadow.vert.spv GpuShadow.vert
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "GpuWorldCommon.glsl"

struct GpuShadowInstance {
    vec4  row0;
    vec4  row1;
    vec4  row2;
    uvec4 info; // x = flags, y = diffuseTexSlot, z = boneBase, w = 0
}; // 64 bytes

layout(set = 1, binding = 0, std430) readonly buffer ShadowInstancesBuf { GpuShadowInstance instances[]; };
#ifdef OUTER_COMPACT_VERT
layout(set = 1, binding = 1, std430) readonly buffer VertexBuf          { GpuOuterVertex vertices[]; };
#else
layout(set = 1, binding = 1, std430) readonly buffer VertexBuf          { GpuWorldVertex vertices[]; };
#endif
layout(set = 1, binding = 2, std430) readonly buffer ShadowBonesBuf     { vec4 boneRows[]; };

layout(push_constant) uniform ShadowPush {
    vec4  vpRows[4]; // transposed D3DXMATRIX lightVP
    uvec4 meta;      // x = maxInstances, y = maxVertices (0 -> 2097152)
} pc;

layout(location = 0) out vec2 v_clipZW;
layout(location = 1) out vec2 v_uv;
layout(location = 2) flat out uint v_texSlot;

void main() {
    const uint instIdx = uint(gl_InstanceIndex);
    const uint vtxIdx  = uint(gl_VertexIndex);
    const uint maxVerts = (pc.meta.y != 0u) ? pc.meta.y : 8388608u;
    if (instIdx >= pc.meta.x || vtxIdx >= maxVerts) {
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
        v_clipZW = vec2(0.0, 1.0);
        v_uv = vec2(0.0);
        v_texSlot = 0u;
        return;
    }

    const GpuShadowInstance inst = instances[instIdx];

    vec4 r0 = inst.row0;
    vec4 r1 = inst.row1;
    vec4 r2 = inst.row2;

#ifdef OUTER_COMPACT_VERT
    const GpuOuterVertex vert = vertices[vtxIdx];
    const vec3 lp = vec3(vert.px, vert.py, vert.pz);
    const vec2 uv = unpackHalf2x16(vert.uvHalf);
#else
    const GpuWorldVertex vert = vertices[vtxIdx];
    if ((inst.info.x & GW_FLAG_SKINNED) != 0u) {
        const uint boneBase = inst.info.z;
        const uint bIdx = vert.boneIdx;
        const uint bWt  = vert.boneWt;
        const uint i0 = bIdx & 0xFFu;
        const uint i1 = (bIdx >> 8u)  & 0xFFu;
        const uint i2 = (bIdx >> 16u) & 0xFFu;
        const uint i3 = (bIdx >> 24u) & 0xFFu;
        vec4 w = vec4(
            float(bWt & 0xFFu),
            float((bWt >> 8u)  & 0xFFu),
            float((bWt >> 16u) & 0xFFu),
            float((bWt >> 24u) & 0xFFu));
        const float wSum = w.x + w.y + w.z + w.w;
        w = (wSum > 0.0) ? (w / wSum) : vec4(1.0, 0.0, 0.0, 0.0);
        const uint o0 = min(boneBase + i0, 65535u) * 3u;
        const uint o1 = min(boneBase + i1, 65535u) * 3u;
        const uint o2 = min(boneBase + i2, 65535u) * 3u;
        const uint o3 = min(boneBase + i3, 65535u) * 3u;
        r0 = boneRows[o0]      * w.x + boneRows[o1]      * w.y + boneRows[o2]      * w.z + boneRows[o3]      * w.w;
        r1 = boneRows[o0 + 1u] * w.x + boneRows[o1 + 1u] * w.y + boneRows[o2 + 1u] * w.z + boneRows[o3 + 1u] * w.w;
        r2 = boneRows[o0 + 2u] * w.x + boneRows[o1 + 2u] * w.y + boneRows[o2 + 2u] * w.z + boneRows[o3 + 2u] * w.w;
    }

    vec3 lp = vec3(vert.px, vert.py, vert.pz);
    if ((inst.info.x & GW_FLAG_SKINNED) == 0u && (inst.info.x & GW_FLAG_PLANT_WIND) != 0u) {
        const uint wBase = min(inst.info.z, 65534u) * 3u;
        lp += plantWindMove(lp, boneRows[wBase + 0u], boneRows[wBase + 1u], boneRows[wBase + 2u],
                            boneRows[wBase + 3u], boneRows[wBase + 4u], boneRows[wBase + 5u]);
    }
    const vec2 uv = vec2(vert.u, vert.v);
#endif
    const vec3 wp = vec3(
        dot(r0.xyz, lp) + r0.w,
        dot(r1.xyz, lp) + r1.w,
        dot(r2.xyz, lp) + r2.w);

    const vec4 clip = vec4(
        dot(pc.vpRows[0].xyz, wp) + pc.vpRows[0].w,
        dot(pc.vpRows[1].xyz, wp) + pc.vpRows[1].w,
        dot(pc.vpRows[2].xyz, wp) + pc.vpRows[2].w,
        dot(pc.vpRows[3].xyz, wp) + pc.vpRows[3].w);

    const float pz = max(clip.z, 0.0);
    gl_Position = vec4(clip.x, -clip.y, pz, clip.w);

    v_clipZW = vec2(pz, clip.w);
    v_uv = uv;
    v_texSlot = inst.info.y;
}
