// Programmable vertex-pulling shader for GPU-driven 3D reflection world cubemap (1.9-gpuworld).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuReflCube.vert.spv GpuReflCube.vert
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "GpuWorldCommon.glsl"

struct GpuShadowInstance {
    vec4  row0;
    vec4  row1;
    vec4  row2;
    uvec4 info; // x = flags, y = diffuseTexSlot, z = boneBase, w = glowTexSlot
}; // 64 bytes

layout(set = 1, binding = 0, std430) readonly buffer ShadowInstancesBuf { GpuShadowInstance instances[]; };
#ifdef OUTER_COMPACT_VERT
layout(set = 1, binding = 1, std430) readonly buffer VertexBuf          { GpuOuterVertex vertices[]; };
#else
layout(set = 1, binding = 1, std430) readonly buffer VertexBuf          { GpuWorldVertex vertices[]; };
#endif
layout(set = 1, binding = 2, std430) readonly buffer ShadowBonesBuf     { vec4 boneRows[]; };

layout(push_constant) uniform ReflCubePush {
    vec4  vpRows[4]; // transposed faceView * faceProj
    uvec4 meta;      // x = maxInstances, y = maxVertices (0 -> 4194304)
} pc;

layout(location = 0) out vec4 v_worldN_dist;
layout(location = 1) out vec2 v_uv;
layout(location = 2) out vec3 v_relPos;
layout(location = 3) flat out uvec2 v_texSlots;
layout(location = 4) out vec3 v_vcol;

void main() {
    const uint instIdx = uint(gl_InstanceIndex);
    const uint vtxIdx  = uint(gl_VertexIndex);
    const uint maxVerts = (pc.meta.y != 0u) ? pc.meta.y : 8388608u;
    if (instIdx >= pc.meta.x || vtxIdx >= maxVerts) {
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
        v_worldN_dist = vec4(0.0, 0.0, 1.0, 0.0);
        v_uv = vec2(0.0);
        v_relPos = vec3(0.0);
        v_texSlots = uvec2(0u);
        v_vcol = vec3(1.0);
        return;
    }

    const GpuShadowInstance inst = instances[instIdx];

    vec4 r0 = inst.row0;
    vec4 r1 = inst.row1;
    vec4 r2 = inst.row2;

#ifdef OUTER_COMPACT_VERT
    const GpuOuterVertex vert = vertices[vtxIdx];
    const vec3 lp = vec3(vert.px, vert.py, vert.pz);
    const vec3 ln = UnpackOctSnorm2x16(vert.normOct);
    const vec2 uv = unpackHalf2x16(vert.uvHalf);
    const uint c  = vert.color;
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

    const vec3 lp = vec3(vert.px, vert.py, vert.pz);
    const vec3 ln = UnpackOctSnorm2x16(vert.normOct);
    const vec2 uv = vec2(vert.u, vert.v);
    const uint c  = vert.color;
#endif
    const vec3 wp = vec3(
        dot(r0.xyz, lp) + r0.w,
        dot(r1.xyz, lp) + r1.w,
        dot(r2.xyz, lp) + r2.w);

    const vec3 worldN = vec3(
        dot(r0.xyz, ln),
        dot(r1.xyz, ln),
        dot(r2.xyz, ln));

    const vec4 clip = vec4(
        dot(pc.vpRows[0].xyz, wp) + pc.vpRows[0].w,
        dot(pc.vpRows[1].xyz, wp) + pc.vpRows[1].w,
        dot(pc.vpRows[2].xyz, wp) + pc.vpRows[2].w,
        dot(pc.vpRows[3].xyz, wp) + pc.vpRows[3].w);

    gl_Position = vec4(clip.x, -clip.y, clip.z, clip.w);

    v_worldN_dist = vec4(worldN, length(wp));
    v_uv = uv;
    v_relPos = wp;
    v_texSlots = uvec2(inst.info.y, inst.info.w);
    if ((inst.info.x & GW_FLAG_HAS_VCOLOR) != 0u) {
        const vec3 vc = vec3(float((c >> 16u) & 0xFFu), float((c >> 8u) & 0xFFu), float(c & 0xFFu)) / 255.0;
        v_vcol = pow(max(vc, vec3(0.0)), vec3(2.2));
    } else {
        v_vcol = vec3(1.0);
    }
}
