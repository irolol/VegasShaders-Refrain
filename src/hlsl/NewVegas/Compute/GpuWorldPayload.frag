// Batched ZFUNC=EQUAL MaterialPayload (and merged Coat+Payload when GW_PAYLOAD_COAT) pass for GpuDrivenWorld (Tier 3 Option 3B).
#version 450
#extension GL_GOOGLE_include_directive : enable
#extension GL_EXT_nonuniform_qualifier : require
#define GW_STAGE_FRAG 1
#include "GpuWorldCommon.glsl"
#include "MaterialPayload.glsl"

layout(set = 0, binding = 0) uniform sampler u_samplers[4];
layout(set = 0, binding = 1) uniform texture2D u_textures[];

layout(set = 1, binding = 0, std430) readonly buffer FrameBuf     { GpuWorldFrame f; };
layout(set = 1, binding = 1, std430) readonly buffer InstancesBuf { GpuWorldInstance instances[]; };
layout(set = 1, binding = 4, std430) readonly buffer MaterialsBuf { GpuMaterialDesc materials[]; };

layout(push_constant) uniform Push {
    uvec4 params;
} pc;

layout(location = 0) in vec3 v_worldPos;
layout(location = 1) in vec3 v_smoothNormal;
layout(location = 2) in vec4 v_tangent;
layout(location = 3) in vec2 v_uv;
layout(location = 4) in vec4 v_color;
layout(location = 5) flat in uint v_instIdx;
layout(location = 6) in vec4 v_splat;

#ifdef GW_PAYLOAD_COAT
layout(location = 0) out vec4 o_coat;
layout(location = 1) out vec4 o_flake;
layout(location = 2) out vec4 o_payload;
#else
layout(location = 0) out vec4 o_payload;
#endif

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
    const bool isOuterGrass   = (f.camWorldPos.w > 0.5) && ((flags & GW_FLAG_SKINNED) == 0u) && ((flags & GW_FLAG_OUTER_GRASS) != 0u);
    const bool isOuterBush    = (f.camWorldPos.w > 0.5) && ((flags & GW_FLAG_SKINNED) == 0u) && ((flags & GW_FLAG_OUTER_BUSH) != 0u);
    const bool isOuterWater   = (f.camWorldPos.w > 0.5) && ((flags & GW_FLAG_SKINNED) == 0u) && ((flags & GW_FLAG_OUTER_WATER) != 0u);
    const uint smpIdx = ((flags & GW_FLAG_CLAMP_U) != 0u ? 1u : 0u)
                      | ((flags & GW_FLAG_CLAMP_V) != 0u ? 2u : 0u);

    const vec2 vpos = gl_FragCoord.xy - vec2(0.5);
    const bool ditherDrop = evalOuterOrFadeDiscard(f, inst, v_worldPos, vpos, isTerrainSplat, isOuterWater, isOuterGrass, isOuterBush);
    if (isTerrainSplat || isOuterWater) {
        if (ditherDrop) discard;
    }

    if (isOuterWater) {
#ifdef GW_PAYLOAD_COAT
        o_coat  = vec4(0.0);
        o_flake = vec4(0.0);
#endif
        const float waterRough = mix(0.055, 0.14, smoothstep(6000.0, 36000.0, length(v_worldPos)));
        o_payload = EncodeMaterialPayload(0.0, waterRough, 1.0, 0.02);
        return;
    }

    if (isTerrainSplat) {
        vec4 w = max(v_splat, vec4(0.0));
        const float wSum = w.x + w.y + w.z + w.w;
        w = (wSum > 1.0e-5) ? (w / wSum) : vec4(1.0, 0.0, 0.0, 0.0);
        const uvec4 dSlots = inst.tex;
        const uvec4 nSlots = floatBitsToUint(inst.matParams);
        const float terBias = mipBias - 1.0;
        const float terScale = exp2(terBias);
        const vec2 tgx = duv1 * terScale;
        const vec2 tgy = duv2 * terScale;
        const float varDist = length(v_worldPos);
        const float varBlend = (f.terrainVarExtra.x > 0.5 && f.terrainVarData.x > 0.0)
            ? clamp((varDist - f.terrainVarData.z) / max(f.terrainVarData.w, 1.0), 0.0, 1.0)
            : 0.0;
        TerVarOffsets so;
        if (varBlend > 0.01) so = computeTerVarOffsets(v_uv, f.terrainVarData.x);

        float glossSum = 0.0;
        float nW = 0.0;
        for (int li = 0; li < 4; li++) {
            const float wi = w[li];
            const uint ns = nSlots[li];
            if (wi <= 0.004 || ns == 0u) continue;
            float g;
            if (varBlend > 0.01) {
                const uint ds = dSlots[li];
                float sw = 1.0;
                if (ds != 0u) {
                    const vec4 s1 = sampleBindlessGrad(ds, 0u, v_uv + so.off1, tgx, tgy);
                    const vec4 s2 = sampleBindlessGrad(ds, 0u, v_uv + so.off2, tgx, tgy);
                    sw = terVarWeight(s1, s2, so.tap1W, f.terrainVarData.y);
                } else {
                    sw = so.tap1W;
                }
                const float n1a = sampleBindlessGrad(ns, 0u, v_uv + so.off1, tgx, tgy).a;
                const float n2a = sampleBindlessGrad(ns, 0u, v_uv + so.off2, tgx, tgy).a;
                const float nStoch = mix(n2a, n1a, sw);
                g = (varBlend < 0.99) ? mix(sampleBindlessGrad(ns, 0u, v_uv, tgx, tgy).a, nStoch, varBlend) : nStoch;
            } else {
                g = sampleBindlessGrad(ns, 0u, v_uv, tgx, tgy).a;
            }
            glossSum += g * wi;
            nW += wi;
        }
        const float gloss = nW > 1.0e-5 ? (glossSum / nW) : 0.0;
        const float terRough = clamp((1.0 - gloss) * f.terrainData.y, 0.0, 1.0);
#ifdef GW_PAYLOAD_COAT
        o_coat  = vec4(0.0);
        o_flake = vec4(0.0);
#endif
        o_payload = EncodeMaterialPayload(0.0, terRough, 1.0, 0.04);
        return;
    }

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
    const vec4 diffSample = (inst.tex.x != 0u) ? sampleBindlessGrad(inst.tex.x, smpIdx, objUV, objGx, objGy) : vec4(1.0);
    vec4 normSample = vec4(0.5, 0.5, 1.0, 0.0);
    float baseAAKernel = 0.0;
    if (inst.tex.y != 0u) {
        normSample = sampleBindlessGrad(inst.tex.y, smpIdx, objUV, objGx, objGy);
        baseAAKernel = specularAAKernel(normSample.xyz * 2.0 - 1.0);
    }

    bool cutDrop = false;
    if (alphaTest && inst.tex.x != 0u) {
        float alphaRefVal = 0.0;
        const vec2 texSz = vec2(textureSize(sampler2D(u_textures[nonuniformEXT(inst.tex.x)], u_samplers[0]), 0));
        const float cutAlpha = evalAlphaCutoutPreHash(f, inst, diffSample.a, v_color.a, mipBias, texSz, duv1, duv2, alphaRefVal);
        const float alphaFw = fwidth(cutAlpha);
        cutDrop = evalAlphaCutoutDiscard(f, flags, cutAlpha, alphaRefVal, alphaFw, vpos);
    }
    if (ditherDrop || cutDrop) discard;

    const float gloss = normSample.a;

    const uint matIdx = (inst.matParams2.y > 0.5) ? uint(inst.matParams2.y + 0.5) : 0u;
    const GpuMaterialDesc mat = materials[matIdx];
    const uint matFlags = mat.meta.w;
    const uint rmaosSlot = mat.meta.x;
    const uint envMaskSlot = mat.meta.y;

    const bool hasSpec = (flags & GW_FLAG_SPECULAR) != 0u;
    const bool hasGlow = (flags & GW_FLAG_HAS_GLOW) != 0u;
    const bool hasVColor = (flags & GW_FLAG_HAS_VCOLOR) != 0u;
    const vec3 tint = hasVColor ? v_color.rgb : vec3(1.0);
    const vec3 albedoStored = clamp(diffSample.rgb * tint, vec3(0.0), vec3(1.0));

    const bool hasRmaos = (rmaosSlot != 0u);
    vec4 rmaos = vec4(1.0, 0.0, 1.0, 1.0);
    float rmaosAmb = 1.0;
    if (hasRmaos) {
        rmaos = sampleBindlessGrad(rmaosSlot, smpIdx, objUV, objGx, objGy);
        if ((matFlags & GW_MAT_HAS_RULE) != 0u && mat.pbr0.z <= 0.0) {
            if (rmaos.g > 0.10 && rmaos.g < 0.62 && mat.pbr0.x > 0.0)
                rmaos.r = max(rmaos.r, mat.pbr0.x * 0.85);
            rmaos.g *= smoothstep(0.58, 0.75, rmaos.g);
        }
        rmaosAmb = mix(1.0, rmaos.b, clamp(mat.pbr1.y, 0.0, 1.0));
    }

    const vec3 emitCol = vec3(inst.matParams.z, inst.matParams.w, inst.matParams2.x);
    float glowDecouple = 0.0;
    if (hasGlow && inst.tex.z != 0u) {
        const vec3 glowRaw = sampleBindlessGrad(inst.tex.z, smpIdx, objUV, objGx, objGy).rgb * emitCol;
        const bool decoupleOn = (f.pbrEnv.x > 0.0);
        glowDecouple = decoupleOn ? clamp(max(glowRaw.r, max(glowRaw.g, glowRaw.b)), 0.0, 1.0) : 0.0;
    }

    float rough = clamp(max(0.043, 1.0 - gloss) * f.misc2.y, 0.02, 1.0);
    const bool hasRoughRule = (mat.pbr0.x >= 0.0);
    if (hasRoughRule) {
        rough = clamp(mix(mat.pbr0.x, mat.pbr0.y, clamp(1.0 - gloss, 0.0, 1.0)), 0.02, 1.0);
    }

    float bridgeT = 0.0;
    float bridgeTMap = 0.0;
    float bridgeRough = rough;
    float bridgeF0 = 0.04;
    if (hasSpec && f.vanillaBridge.x > 0.0) {
        const float shine = clamp(abs(inst.matParams2.z), 2.0, 2048.0);
        const bool replaceAuthored = ((matFlags & GW_MAT_REPLACE_AUTHORED) != 0u) || (inst.matParams2.z < 0.0);
        const float a2 = 2.0 / (shine + 2.0);
        bridgeRough = clamp(max(sqrt(sqrt(a2)), 0.043) * f.misc2.y, 0.0, 1.0);
        bridgeF0 = min(4.0 * a2 * clamp(gloss, 0.0, 1.0), 1.0);
        const bool overMaps = f.vanillaBridge.y > 0.5;
        const float t = replaceAuthored ? 0.0 : clamp(gloss * 25.0, 0.0, 1.0) * f.vanillaBridge.x;
        bridgeTMap = (hasRmaos && overMaps) ? t : 0.0;
        bridgeT = (hasRmaos && !overMaps) ? 0.0 : t;
        if (!hasRmaos && bridgeT > 0.0) {
            if (f.vanillaBridge.z < 0.999) {
                const float bridgeRoughW = bridgeT * clamp(f.vanillaBridge.z / max(2.0 * a2, 1.0e-4), 0.0, 1.0);
                const float rSafe = hasRoughRule ? rough : max(rough, min(bridgeRough, 0.40));
                rough = clamp(mix(rSafe, bridgeRough, bridgeRoughW), 0.02, 1.0);
            } else {
                rough = clamp(mix(rough, bridgeRough, bridgeT), 0.02, 1.0);
            }
        }
    }
    rough = applySpecularAA(baseAAKernel, rough);

    const float deferredSheen = f.misc.w;
    if (!hasSpec && deferredSheen > 0.0) {
        rough = deferredSheen;
    }

    float metal = 0.0;
    const bool matUseEnvMap = (matFlags & GW_MAT_USE_ENV_MAP) != 0u;
    const int metalMode = int((matFlags >> 8u) & 0xFu);
    if (hasRmaos) {
        rough = max(rmaos.r, 0.02);
        if (bridgeTMap > 0.0) {
            rough = clamp(mix(rough, bridgeRough, bridgeTMap), 0.02, 1.0);
        }
        rough = applySpecularAA(baseAAKernel, rough);
        if (f.pbrEnv.w > 0.0) {
            const bool metalFromMap = (matFlags & GW_MAT_RMAOS_METAL_MAP) != 0u;
            if (metalFromMap) {
                metal = clamp(rmaos.g, 0.0, 1.0);
            } else if (matUseEnvMap) {
                const float envMaskVal = (envMaskSlot != 0u)
                    ? sampleBindlessGrad(envMaskSlot, smpIdx, objUV, objGx, objGy).r
                    : mix(gloss, 1.0, mat.pbr1.x);
                metal = clamp(mat.pbr0.w * envMaskVal, 0.0, 1.0) * f.pbrEnv.w;
            } else if (metalMode == 3) {
                metal = clamp(mat.pbr0.z, 0.0, 1.0);
            } else if (metalMode == 2 && envMaskSlot != 0u) {
                metal = clamp(sampleBindlessGrad(envMaskSlot, smpIdx, objUV, objGx, objGy).r * mat.pbr0.z, 0.0, 1.0);
            } else if (metalMode == 1 || metalMode == 2 || metalMode == 4) {
                const float peak = max(max(albedoStored.r, albedoStored.g), albedoStored.b);
                const float chroma = (peak - min(min(albedoStored.r, albedoStored.g), albedoStored.b)) / max(peak, 0.001);
                const float greyness = 1.0 - smoothstep(f.pbrMetal.z, max(f.pbrMetal.w, f.pbrMetal.z + 0.001), chroma);
                const float maskMix = mix(f.pbrMetal.y, 1.0, smoothstep(0.05, 0.45, gloss));
                const float strength = (metalMode == 4) ? f.pbrEnv.w : mat.pbr0.z;
                metal = clamp(greyness * maskMix * strength, 0.0, 1.0);
            }
        }
    } else if (matUseEnvMap) {
        const float envMaskVal = (envMaskSlot != 0u)
            ? sampleBindlessGrad(envMaskSlot, smpIdx, objUV, objGx, objGy).r
            : mix(gloss, 1.0, mat.pbr1.x);
        metal = clamp(mat.pbr0.w * envMaskVal, 0.0, 1.0) * f.pbrEnv.w;
        if (metal > 0.001) {
            const float mMask = smoothstep(0.05, 0.45, gloss);
            float metalRough = clamp((mat.pbr0.x >= 0.0)
                ? mix(mat.pbr0.y, mat.pbr0.x, mMask)
                : mix(f.pbrEnv.y, f.pbrEnv.z, mMask), 0.02, 1.0);
            if (bridgeT > 0.0) {
                metalRough = mix(metalRough, min(metalRough, bridgeRough), bridgeT * mMask);
            }
            metalRough = applySpecularAA(baseAAKernel, metalRough);
            rough = mix(rough, metalRough, metal);
        }
    } else {
        if (metalMode == 3) {
            metal = clamp(mat.pbr0.z, 0.0, 1.0);
        } else if (metalMode == 2 && envMaskSlot != 0u) {
            const float maskR = sampleBindlessGrad(envMaskSlot, smpIdx, objUV, objGx, objGy).r;
            metal = clamp(maskR * mat.pbr0.z, 0.0, 1.0);
        } else if (metalMode == 1 || metalMode == 2 || metalMode == 4) {
            const float peak = max(max(albedoStored.r, albedoStored.g), albedoStored.b);
            const float chroma = (peak - min(min(albedoStored.r, albedoStored.g), albedoStored.b)) / max(peak, 0.001);
            const float greyness = 1.0 - smoothstep(f.pbrMetal.z, max(f.pbrMetal.w, f.pbrMetal.z + 0.001), chroma);
            const float maskMix = mix(f.pbrMetal.y, 1.0, smoothstep(0.05, 0.45, gloss));
            const float strength = (metalMode == 4) ? f.pbrEnv.w : mat.pbr0.z;
            metal = clamp(greyness * maskMix * strength, 0.0, 1.0);
        }
        if (metal > 0.001) {
            const float mMask = smoothstep(0.05, 0.45, gloss);
            float metalRough = clamp((mat.pbr0.x >= 0.0)
                ? mix(mat.pbr0.y, mat.pbr0.x, mMask)
                : mix(f.pbrEnv.y, f.pbrEnv.z, mMask), 0.02, 1.0);
            if (bridgeT > 0.0) {
                metalRough = mix(metalRough, min(metalRough, bridgeRough), bridgeT * mMask);
            }
            metalRough = applySpecularAA(baseAAKernel, metalRough);
            rough = mix(rough, metalRough, metal);
        }
    }

    if (hasGlow && glowDecouple > 0.0) {
        rough = mix(rough, 1.0, glowDecouple);
        metal *= (1.0 - glowDecouple);
    }

    const float plainF0 = hasRmaos ? (0.04 * rmaos.a) : 0.04;
    const float cappedBridgeF0 = min(bridgeF0, f.vanillaBridge.z);
    const float f0 = (hasRmaos || bridgeT > 0.001)
        ? clamp(mix(plainF0, cappedBridgeF0, bridgeT) * (1.0 - glowDecouple), 0.0, kMatPayloadMaxF0)
        : clamp(0.04 * (1.0 - glowDecouple), 0.0, kMatPayloadMaxF0);

#ifdef GW_PAYLOAD_COAT
    const uint coatSlot = mat.meta.z;
    if (coatSlot != 0u) {
        evalCoatFlakes(coatSlot, objUV, duv1, duv2, objGx, objGy, v_worldPos, o_coat, o_flake);
    } else {
        o_coat  = vec4(0.0);
        o_flake = vec4(0.0);
    }
#endif

    o_payload = EncodeMaterialPayload(metal, rough, rmaosAmb, f0);
}
