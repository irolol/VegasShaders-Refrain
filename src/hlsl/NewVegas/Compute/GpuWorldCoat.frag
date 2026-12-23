// Batched ZFUNC=EQUAL coat/micro-flake pass for GPU-driven static world meshes (Tier 2).
// Writes VmCoat::CoatSurf (COLOR0) and VmCoat::FlakeSurf (COLOR1) matching VmCoat.h WritePS.
#version 450
#extension GL_GOOGLE_include_directive : enable
#extension GL_EXT_nonuniform_qualifier : require
#define GW_STAGE_FRAG 1
#include "GpuWorldCommon.glsl"

layout(set = 0, binding = 0) uniform sampler u_samplers[4];
layout(set = 0, binding = 1) uniform texture2D u_textures[];

layout(set = 1, binding = 0, std430) readonly buffer FrameBuf     { GpuWorldFrame f; };
layout(set = 1, binding = 1, std430) readonly buffer InstancesBuf { GpuWorldInstance instances[]; };
layout(set = 1, binding = 4, std430) readonly buffer MaterialsBuf { GpuMaterialDesc materials[]; };

layout(push_constant) uniform Push {
    uvec4 params; // x = passTag
} pc;

layout(location = 0) in vec3 v_worldPos;
layout(location = 1) in vec3 v_smoothNormal;
layout(location = 2) in vec4 v_tangent;
layout(location = 3) in vec2 v_uv;
layout(location = 4) in vec4 v_color;
layout(location = 5) flat in uint v_instIdx;
layout(location = 6) in vec4 v_splat;

layout(location = 0) out vec4 o_coat;
layout(location = 1) out vec4 o_flake;

#include "GpuWorldBindless.glsl"

void main() {
    // Hoist all implicit screen-space derivatives before any conditional discard.
    const vec3 dp1 = dFdx(v_worldPos);
    const vec3 dp2 = dFdy(v_worldPos);
    const vec2 duv1 = dFdx(v_uv);
    const vec2 duv2 = dFdy(v_uv);
    const float mipBias = f.texParams.x;
    const float objGradScale = exp2(mipBias);
    const vec2 objGx = duv1 * objGradScale;
    const vec2 objGy = duv2 * objGradScale;

    const GpuWorldInstance inst = instances[v_instIdx];
    const uint flags = inst.geom.w;
    const uint matCls = (flags >> 8u) & 0xFu;
    const bool isTerrainSplat = (matCls == 4u) && ((flags & GW_FLAG_SKINNED) == 0u);
    const bool isOuterWater   = (f.camWorldPos.w > 0.5) && ((flags & GW_FLAG_SKINNED) == 0u) && ((flags & GW_FLAG_OUTER_WATER) != 0u);
    if (isTerrainSplat || isOuterWater) discard;

    const uint matIdx = (inst.matParams2.y > 0.5) ? uint(inst.matParams2.y + 0.5) : 0u;
    const GpuMaterialDesc mat = materials[matIdx];
    const uint coatSlot = mat.meta.z;
    if (coatSlot == 0u) discard;

    const bool isOuterGrass = (f.camWorldPos.w > 0.5) && ((flags & GW_FLAG_SKINNED) == 0u) && ((flags & GW_FLAG_OUTER_GRASS) != 0u);
    const bool isOuterBush  = (f.camWorldPos.w > 0.5) && ((flags & GW_FLAG_SKINNED) == 0u) && ((flags & GW_FLAG_OUTER_BUSH) != 0u);
    const uint smpIdx = ((flags & GW_FLAG_CLAMP_U) != 0u ? 1u : 0u)
                      | ((flags & GW_FLAG_CLAMP_V) != 0u ? 2u : 0u);

    const vec2 vpos = gl_FragCoord.xy - vec2(0.5);
    const bool ditherDrop = evalOuterOrFadeDiscard(f, inst, v_worldPos, vpos, false, false, isOuterGrass, isOuterBush);

    const vec3 faceN = cross(dp1, dp2);
    const float lenN2 = dot(v_smoothNormal, v_smoothNormal);
    vec3 smoothN;
    if (lenN2 >= 1.0e-6) {
        const vec3 rawN = v_smoothNormal * inversesqrt(lenN2);
        smoothN = rawN * triangleFlip(rawN, v_worldPos, faceN);
    } else {
        smoothN = safeNormalize(faceN * (dot(faceN, v_worldPos) > 0.0 ? -1.0 : 1.0), vec3(0.0, 0.0, 1.0));
    }

    const bool isParallax = ((flags & (GW_FLAG_SKINNED | GW_FLAG_PLANT_WIND)) == 0u) &&
                            ((flags & GW_FLAG_PARALLAX) != 0u) && (inst.tex.w != 0u) && (f.parallaxData.x > 0.0);
    float parallaxH = -1.0;
    const vec2 objUV = isParallax
        ? computeParallaxUV(v_worldPos, smoothN, dp1, dp2, duv1, duv2, v_uv, objGx, objGy, inst.tex.w, smpIdx, parallaxH)
        : v_uv;

    const bool alphaTest = (flags & GW_FLAG_ALPHA_TEST) != 0u;
    bool cutDrop = false;
    if (alphaTest && inst.tex.x != 0u) {
        const vec4 diffSample = sampleBindlessGrad(inst.tex.x, smpIdx, objUV, objGx, objGy);
        float alphaRefVal = 0.0;
        const vec2 texSz = vec2(textureSize(sampler2D(u_textures[nonuniformEXT(inst.tex.x)], u_samplers[0]), 0));
        const float cutAlpha = evalAlphaCutoutPreHash(f, inst, diffSample.a, v_color.a, mipBias, texSz, duv1, duv2, alphaRefVal);
        const float alphaFw = fwidth(cutAlpha);
        cutDrop = evalAlphaCutoutDiscard(f, flags, cutAlpha, alphaRefVal, alphaFw, vpos);
    }
    if (ditherDrop || cutDrop) discard;

    evalCoatFlakes(coatSlot, objUV, duv1, duv2, objGx, objGy, v_worldPos, o_coat, o_flake);
}
