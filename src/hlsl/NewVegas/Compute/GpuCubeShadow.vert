// Programmable vertex-pulling shader for GPU-driven point-light shadow cubemaps (1.9-gpuworld).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuCubeShadow.vert.spv GpuCubeShadow.vert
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
layout(set = 1, binding = 1, std430) readonly buffer VertexBuf          { GpuWorldVertex vertices[]; };
layout(set = 1, binding = 2, std430) readonly buffer ShadowBonesBuf     { vec4 boneRows[]; };

layout(push_constant) uniform CubeShadowPush {
    vec4  vpRows[4];     // transposed faceView * faceProj
    vec4  lightPosRange; // xyz = eyeRel, w = 1.0 / max(cubeRange, 1e-4)
    uvec4 meta;          // x = maxInstances
} pc;

layout(location = 0) out vec3 v_toLight;
layout(location = 1) out vec2 v_uv;
layout(location = 2) flat out uint v_texSlot;

void main() {
    const uint instIdx = uint(gl_InstanceIndex);
    const uint vtxIdx  = uint(gl_VertexIndex);
    if (instIdx >= pc.meta.x || vtxIdx >= 8388608u) {
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
        v_toLight = vec3(0.0);
        v_uv = vec2(0.0);
        v_texSlot = 0u;
        return;
    }

    const GpuShadowInstance inst = instances[instIdx];
    const GpuWorldVertex vert = vertices[vtxIdx];

    vec4 r0 = inst.row0;
    vec4 r1 = inst.row1;
    vec4 r2 = inst.row2;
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

    const vec3 lp = vec3(vert.px, vert.py, vert.pz);
    const vec3 wp = vec3(
        dot(r0.xyz, lp) + r0.w,
        dot(r1.xyz, lp) + r1.w,
        dot(r2.xyz, lp) + r2.w);

    const vec4 clip = vec4(
        dot(pc.vpRows[0].xyz, wp) + pc.vpRows[0].w,
        dot(pc.vpRows[1].xyz, wp) + pc.vpRows[1].w,
        dot(pc.vpRows[2].xyz, wp) + pc.vpRows[2].w,
        dot(pc.vpRows[3].xyz, wp) + pc.vpRows[3].w);

    gl_Position = vec4(clip.x, -clip.y, clip.z, clip.w);

    v_toLight = pc.lightPosRange.xyz - wp;
    v_uv = vec2(vert.u, vert.v);
    v_texSlot = inst.info.y;
}
