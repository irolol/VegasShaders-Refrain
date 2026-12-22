// Bindless GBufferV2 + ambient/emissive/fog writer for GPU-driven static world meshes (1.9-gpuworld).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuWorld.frag.spv GpuWorld.frag
#version 450
#extension GL_GOOGLE_include_directive : enable
#extension GL_EXT_nonuniform_qualifier : require
#include "GpuWorldCommon.glsl"
#ifdef GPU_WORLD_OPAQUE
layout(early_fragment_tests) in;
#endif

layout(set = 0, binding = 0) uniform sampler u_samplers[4];
layout(set = 0, binding = 1) uniform texture2D u_textures[];

layout(set = 1, binding = 0, std430) readonly buffer FrameBuf     { GpuWorldFrame f; };
layout(set = 1, binding = 1, std430) readonly buffer InstancesBuf { GpuWorldInstance instances[]; };

layout(push_constant) uniform Push {
    uvec4 params; // x = passTag (1 = Pass1, 2 = Pass2)
} pc;

layout(location = 0) in vec3 v_worldPos;
layout(location = 1) in vec3 v_smoothNormal;
layout(location = 2) in vec4 v_tangent;
layout(location = 3) in vec2 v_uv;
layout(location = 4) in vec4 v_color;
layout(location = 5) flat in uint v_instIdx;
layout(location = 6) in vec4 v_splat;

layout(location = 0) out vec4 o_color;
layout(location = 1) out vec4 o_albedo;
layout(location = 2) out vec4 o_material;
layout(location = 3) out vec4 o_normal;

vec4 sampleBindless(uint texSlot, uint smpIdx, vec2 uv, float bias) {
    if (smpIdx == 0u) return texture(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[0]), uv, bias);
    if (smpIdx == 1u) return texture(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[1]), uv, bias);
    if (smpIdx == 2u) return texture(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[2]), uv, bias);
    return texture(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[3]), uv, bias);
}

vec2 encodeNormal(vec3 n) {
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1.0e-6);
    vec2 e = n.xy;
    if (n.z < 0.0) e = (1.0 - abs(e.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return e;
}

float triangleFlip(vec3 n, vec3 p, vec3 face) {
    const float ff = dot(face, face);
    const float side = dot(face, p);
    const float nf = dot(n, face);
    const bool usable = side * side > 1.0e-8 * ff * dot(p, p);
    const float test = usable ? (nf * nf > 0.01 * dot(n, n) * ff ? nf * side : -1.0) : dot(n, p);
    return test > 0.0 ? -1.0 : 1.0;
}

vec3 skyAmbientRadiance(vec3 N) {
    vec3 E = f.skySH[0].rgb
           + f.skySH[1].rgb * N.y
           + f.skySH[2].rgb * N.z
           + f.skySH[3].rgb * N.x
           + f.skySH[4].rgb * (N.x * N.y)
           + f.skySH[5].rgb * (N.y * N.z)
           + f.skySH[6].rgb * (3.0 * N.z * N.z - 1.0)
           + f.skySH[7].rgb * (N.x * N.z)
           + f.skySH[8].rgb * (N.x * N.x - N.y * N.y);
    return sqrt(max(E, vec3(0.0)));
}

vec3 skyTerrainRadiance(vec3 N) {
    vec3 E = f.terrainSkySH[0].rgb
           + f.terrainSkySH[1].rgb * N.y
           + f.terrainSkySH[2].rgb * N.z
           + f.terrainSkySH[3].rgb * N.x
           + f.terrainSkySH[4].rgb * (N.x * N.y)
           + f.terrainSkySH[5].rgb * (N.y * N.z)
           + f.terrainSkySH[6].rgb * (3.0 * N.z * N.z - 1.0)
           + f.terrainSkySH[7].rgb * (N.x * N.z)
           + f.terrainSkySH[8].rgb * (N.x * N.x - N.y * N.y);
    return sqrt(max(E, vec3(0.0)));
}

float macroHash(vec2 p) {
    vec3 p3 = fract(p.xyx * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

float macroNoise(vec2 p) {
    const vec2 i = floor(p);
    const vec2 g = fract(p);
    const vec2 u = g * g * (3.0 - 2.0 * g);
    return mix(mix(macroHash(i), macroHash(i + vec2(1.0, 0.0)), u.x),
               mix(macroHash(i + vec2(0.0, 1.0)), macroHash(i + vec2(1.0)), u.x), u.y);
}

vec3 macroVary(vec3 color, vec2 worldXY) {
    if (f.terrainMacro.x <= 0.0) return color;
    const vec2 w = worldXY * f.terrainMacro.y;
    const float brightness = clamp(((macroNoise(w) * 0.65 + macroNoise(w * 3.7 + 17.3) * 0.35) - 0.5) * 3.0, -1.0, 1.0);
    const float tint = clamp((macroNoise(w * 0.37 + 5.1) - 0.5) * 2.5, -1.0, 1.0);
    if (f.terrainMacro.x > 1.5) return vec3(0.25 + 0.2 * brightness);
    const vec3 varied = color * exp2(brightness * f.terrainMacro.z + tint * f.terrainMacro.w * vec3(0.6, 0.05, -0.6));
    return mix(color, max(varied, vec3(0.0)), clamp(f.terrainMacro.x, 0.0, 1.0));
}

float ignNoise(vec2 vpos, float frameOff) {
    const vec2 p = vpos + vec2(frameOff);
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

void main() {
    const vec3 dp1 = dFdx(v_worldPos);
    const vec3 dp2 = dFdy(v_worldPos);
    const vec2 duv1 = dFdx(v_uv);
    const vec2 duv2 = dFdy(v_uv);
    const float mipBias = f.texParams.x;

    const GpuWorldInstance inst = instances[v_instIdx];
    const uint flags = inst.geom.w;

    const bool twoSided    = (flags & GW_FLAG_TWO_SIDED) != 0u;
    const bool alphaTest   = (flags & GW_FLAG_ALPHA_TEST) != 0u;
    const bool hasSpec     = (flags & GW_FLAG_SPECULAR) != 0u;
    const bool hasSun      = (flags & GW_FLAG_HAS_SUN) != 0u;
    const bool clampU      = (flags & GW_FLAG_CLAMP_U) != 0u;
    const bool clampV      = (flags & GW_FLAG_CLAMP_V) != 0u;
    const bool noHighlight = (flags & GW_FLAG_NO_HIGHLIGHT) != 0u;
    const bool hasVColor   = (flags & GW_FLAG_HAS_VCOLOR) != 0u;
    const bool isExterior  = (flags & GW_FLAG_IS_EXTERIOR) != 0u;
    const bool isEnvMapped    = (flags & GW_FLAG_ENV_MAPPED) != 0u;
    const bool hasGlow        = (flags & GW_FLAG_HAS_GLOW) != 0u;
    const uint matCls         = (flags >> 8u) & 0xFu;
    const bool isTerrainSplat = (matCls == 4u) && ((flags & GW_FLAG_SKINNED) == 0u);
    const bool isOuterGrass   = (f.camWorldPos.w > 0.5) && ((flags & GW_FLAG_SKINNED) == 0u) && ((flags & GW_FLAG_OUTER_GRASS) != 0u);
    const bool isOuterBush    = (f.camWorldPos.w > 0.5) && ((flags & GW_FLAG_SKINNED) == 0u) && ((flags & GW_FLAG_OUTER_BUSH) != 0u);
    const bool isOuterWater   = (f.camWorldPos.w > 0.5) && ((flags & GW_FLAG_SKINNED) == 0u) && ((flags & GW_FLAG_OUTER_WATER) != 0u);
    const uint smpIdx         = (clampU ? 1u : 0u) | (clampV ? 2u : 0u);

#ifndef GPU_WORLD_OPAQUE
    {
        const vec2 vpos = gl_FragCoord.xy - vec2(0.5);
        // 1. Per-instance fade alpha:
        //    > 0 (near BSFadeNode fade-in): keep where ign < absFade
        //    < 0 (handing-off OuterRingLod cell): keep where (1.0 - ign) < absFade (strictly complementary)
        const float absFade = abs(inst.bmax.w);
        if (absFade < 0.999) {
            const float ign = ignNoise(vpos, f.outerObjClip.z);
            const float n = (inst.bmax.w < 0.0) ? (1.0 - ign) : ign;
            if (absFade <= 0.001 || n >= absFade)
                discard;
        }
        // 2. Outer-ring circular horizon complementary IGN dither (zero seam with xLODGen / TerrainLODTemplate)
        if (f.camWorldPos.w > 0.5) {
            const float rDist = length(v_worldPos.xy);
            if (isTerrainSplat || isOuterWater) {
                if (f.outerTerClip.x > 0.0) {
                    const float dOuter = (f.outerTerClip.x - rDist) * f.outerTerClip.y;
                    if (dOuter <= 0.0) discard;
                    if (dOuter < 1.0 && ignNoise(vpos, f.outerTerClip.z) >= dOuter) discard;
                }
            } else if (isOuterGrass) {
                if (f.outerGrassFade.w <= 0.0) discard;
                if (f.outerGrassFade.y > f.outerGrassFade.x) {
                    const float gIn  = clamp((rDist - f.outerGrassFade.x) / max(f.outerGrassFade.y - f.outerGrassFade.x, 1.0), 0.0, 1.0);
                    const float gOut = (f.outerGrassFade.w > f.outerGrassFade.z)
                        ? clamp((f.outerGrassFade.w - rDist) / max(f.outerGrassFade.w - f.outerGrassFade.z, 1.0), 0.0, 1.0)
                        : 1.0;
                    const float gCov = min(gIn, gOut);
                    if (gCov <= 0.001) discard;
                    if (gCov < 0.999 && ignNoise(vpos, f.outerObjClip.z) >= gCov) discard;
                }
            } else if (isOuterBush) {
                if (f.outerGrassFade.w <= 0.0) discard;
                if (f.outerGrassFade.w > f.outerGrassFade.z) {
                    const float bOut = clamp((f.outerGrassFade.w - rDist) / max(f.outerGrassFade.w - f.outerGrassFade.z, 1.0), 0.0, 1.0);
                    if (bOut <= 0.001) discard;
                    if (bOut < 0.999 && ignNoise(vpos, f.outerObjClip.z) >= bOut) discard;
                }
            } else {
                if (f.outerObjClip.x > 0.0) {
                    const float dOuter = (f.outerObjClip.x - rDist) * f.outerObjClip.y;
                    if (dOuter <= 0.0) discard;
                    if (dOuter < 1.0 && ignNoise(vpos, f.outerObjClip.z) >= dOuter) discard;
                }
            }
        }
    }
#endif

    if (isOuterWater) {
        const float dist = length(v_worldPos);
        const vec3 V = normalize(-v_worldPos);
        const vec2 wXY = v_worldPos.xy + f.camWorldPos.xy;
        const float t = f.texParams.z;
        vec2 waveXY = vec2(0.0);
        if (inst.tex.y != 0u) {
            const vec3 n1 = sampleBindless(inst.tex.y, 0u, wXY * 0.0018 + vec2( 0.014,  0.029) * t, mipBias).xyz * 2.0 - 1.0;
            const vec3 n2 = sampleBindless(inst.tex.y, 0u, wXY * 0.0041 + vec2(-0.026, -0.017) * t, mipBias).xyz * 2.0 - 1.0;
            waveXY = (n1.xy * 0.65 + n2.xy * 0.35);
        }
        const float waveAmp = mix(0.30, 0.10, smoothstep(6000.0, 36000.0, dist));
        const vec3 smoothN = vec3(0.0, 0.0, 1.0);
        const vec3 shadeN  = normalize(vec3(waveXY * waveAmp, 1.0));

        const float gamma = f.ambientColor.w;
        const float invGamma = f.fogParams.w;
        const vec3 deepRaw = vec3(inst.matParams.z, inst.matParams.w, inst.matParams2.x);
        const bool hasShallow = (v_color.r < 0.99 || v_color.g < 0.99 || v_color.b < 0.99);
        const vec3 shallowRaw = hasShallow ? v_color.rgb : clamp(deepRaw * 1.8, vec3(0.0), vec3(1.0));
        const vec3 shallowLin = (gamma > 1.0) ? pow(max(shallowRaw, vec3(0.0)), vec3(gamma)) : shallowRaw;
        const vec3 deepLin    = (gamma > 1.0) ? pow(max(deepRaw,    vec3(0.0)), vec3(gamma)) : deepRaw;
        const vec3 waterBody  = mix(shallowLin, deepLin, smoothstep(0.0, 0.85, clamp(v_color.a, 0.0, 1.0)));

        const float NdotV = clamp(dot(shadeN, V), 0.0, 1.0);
        const float reflScale = clamp(f.texParams.w, 0.25, 1.25);
        const float fresnel = clamp((0.02 + 0.98 * pow(1.0 - NdotV, 5.0)) * reflScale, 0.02, 0.95);
        vec3 R = reflect(-V, shadeN);
        R.z = max(R.z, 0.03);
        R = normalize(R);
        vec3 skyRefl = skyAmbientRadiance(R);
        if (gamma > 1.0) skyRefl = pow(max(skyRefl, vec3(0.0)), vec3(gamma));
        vec3 skyUp = skyAmbientRadiance(smoothN);
        if (gamma > 1.0) skyUp = pow(max(skyUp, vec3(0.0)), vec3(gamma));
        const vec3 amb = f.ambientColor.rgb * f.misc2.x + ((isExterior && f.sunDir.w > 0.0) ? skyUp * f.sunDir.w : vec3(0.0));
        vec3 lighting = mix(waterBody * amb, skyRefl * 1.15, fresnel);
        const vec3 Lsun = normalize(f.sunDir.xyz);
        if (Lsun.z > 0.02) {
            const vec3 Hsun = normalize(Lsun + V);
            const float sunGlint = pow(max(dot(shadeN, Hsun), 0.0), 192.0) * smoothstep(0.02, 0.15, Lsun.z) * (0.45 * reflScale);
            lighting += max(skyRefl, vec3(0.35)) * sunGlint;
        }

        vec3 shaded = (gamma > 1.0) ? pow(max(lighting, vec3(0.0)), vec3(invGamma)) : lighting;
        float fogKeep = 1.0;
        if (f.fogColor.w > 0.5) {
            const float rawFog = clamp((dist - f.fogParams.x) * f.fogParams.y, 0.0, 1.0);
            const float fogAmt = (rawFog > 0.0) ? pow(rawFog, max(f.fogParams.z, 1.0e-4)) : 0.0;
            shaded = mix(shaded, f.fogColor.rgb, fogAmt);
            fogKeep = 1.0 - fogAmt;
        }
        const int dbg = int(f.misc.y + 0.5);
        if (dbg == 1) shaded = vec3(0.15, 0.85, 0.95);
        else if (dbg == 2) shaded = (pc.params.x == 1u) ? vec3(0.15, 0.90, 0.25) : vec3(0.95, 0.85, 0.15);

        const vec3 outColor = (f.misc.z > 0.5 && gamma > 1.0) ? pow(max(shaded, vec3(0.0)), vec3(gamma)) : shaded;
        const vec2 shadeOct  = encodeNormal(shadeN);
        const vec2 smoothOct = encodeNormal(smoothN);
        const float waterRough = mix(0.055, 0.14, smoothstep(6000.0, 36000.0, dist));

        o_color    = vec4(outColor, 1.0);
        o_albedo   = vec4(waterBody * (1.0 - fresnel), 1.0 + fogKeep);
        o_material = vec4(1.0 + 16.0, shadeOct.x, waterRough, shadeOct.y);
        o_normal   = vec4(smoothOct.x, smoothOct.y, min(dist, 65000.0), 1.0 + (48.0 * 3.0) / 1024.0);
        return;
    }

    vec4 diffSample = vec4(1.0);
    vec4 normSample = vec4(0.5, 0.5, 1.0, 0.0);
    bool hasNormTex = false;

    if (isTerrainSplat) {
        vec4 w = max(v_splat, vec4(0.0));
        const float wSum = w.x + w.y + w.z + w.w;
        w = (wSum > 1.0e-5) ? (w / wSum) : vec4(1.0, 0.0, 0.0, 0.0);
        const uvec4 dSlots = inst.tex;
        const uvec4 nSlots = floatBitsToUint(inst.matParams);

        const float terBias = mipBias - 1.0;
        vec3 dAccum = vec3(0.0);
        vec4 nAccum = vec4(0.0);
        float dW = 0.0;
        float nW = 0.0;
        if (w.x > 0.004 && dSlots.x != 0u) {
            dAccum += sampleBindless(dSlots.x, 0u, v_uv, terBias).rgb * w.x; dW += w.x;
            if (nSlots.x != 0u) { nAccum += sampleBindless(nSlots.x, 0u, v_uv, terBias) * w.x; nW += w.x; }
        }
        if (w.y > 0.004 && dSlots.y != 0u) {
            dAccum += sampleBindless(dSlots.y, 0u, v_uv, terBias).rgb * w.y; dW += w.y;
            if (nSlots.y != 0u) { nAccum += sampleBindless(nSlots.y, 0u, v_uv, terBias) * w.y; nW += w.y; }
        }
        if (w.z > 0.004 && dSlots.z != 0u) {
            dAccum += sampleBindless(dSlots.z, 0u, v_uv, terBias).rgb * w.z; dW += w.z;
            if (nSlots.z != 0u) { nAccum += sampleBindless(nSlots.z, 0u, v_uv, terBias) * w.z; nW += w.z; }
        }
        if (w.w > 0.004 && dSlots.w != 0u) {
            dAccum += sampleBindless(dSlots.w, 0u, v_uv, terBias).rgb * w.w; dW += w.w;
            if (nSlots.w != 0u) { nAccum += sampleBindless(nSlots.w, 0u, v_uv, terBias) * w.w; nW += w.w; }
        }
        diffSample = vec4(dW > 1.0e-5 ? (dAccum / dW) : vec3(0.45, 0.39, 0.31), 1.0);
        if (nW > 1.0e-5) {
            normSample = nAccum / nW;
            hasNormTex = true;
        }
    } else {
        if (inst.tex.x != 0u)
            diffSample = sampleBindless(inst.tex.x, smpIdx, v_uv, mipBias);

#ifndef GPU_WORLD_OPAQUE
        const float alphaFw = fwidth(diffSample.a);

        if (alphaTest) {
            float cutAlpha = diffSample.a;
            if (f.texParams.y > 0.5) {
                // FarCoverage (mirrors AlphaHash.hlsl AlphaCutCoverage)
                if (f.alphaHash.w > 0.0 && f.alphaHash.x < 1.5 && inst.tex.x != 0u) {
                    const float q = floor(f.alphaHash.w * 0.5);
                    const float scale = f.alphaHash.w - 2.0 * q;
                    const vec2 texSz = vec2(textureSize(sampler2D(u_textures[nonuniformEXT(inst.tex.x)], u_samplers[0]), 0));
                    const vec2 dx = duv1 * texSz;
                    const vec2 dy = duv2 * texSz;
                    const float footprint = max(dot(dx, dx), dot(dy, dy));
                    const float mip = 0.5 * log2(max(footprint, 1.0e-12)) + mipBias;
                    cutAlpha = clamp(cutAlpha * (1.0 + max(mip, 0.0) * scale), 0.0, 1.0);
                }
                // SmoothCutouts hashed alpha test (mirrors AlphaHash.hlsl AlphaHash)
                if (f.alphaHash.x > 0.5) {
                    const float style = floor(f.alphaHash.z * (1.0 / 16.0));
                    const float width = max(alphaFw * (f.alphaHash.z - 16.0 * style), 1.0 / 255.0);
                    const float band = style > 5.5 ? 3.0 : style > 4.5 ? 1.5 : style > 2.5 ? 2.0 : 1.0;
                    const float ref = inst.bmin.w;
                    const float soft = clamp((cutAlpha - ref) * band + ref, 0.0, 1.0);
                    const float coverage = (f.alphaHash.x > 1.5) ? soft : clamp((cutAlpha - ref) / width + 0.5, 0.0, 1.0);
                    const vec2 vpos = gl_FragCoord.xy - vec2(0.5);
                    const vec2 p = vpos + (style < 0.5 ? f.alphaHash.y : 0.0);
                    const float noise = fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))) + (style < 0.5 ? 0.0 : f.alphaHash.y));
                    cutAlpha = (coverage > noise) ? 1.0 : -1.0;
                }
            }
            if (cutAlpha < inst.bmin.w)
                discard;
        }
#endif

        if (inst.tex.y != 0u) {
            normSample = sampleBindless(inst.tex.y, smpIdx, v_uv, mipBias);
            hasNormTex = true;
        }
    }

    const vec3 albedoStored = hasVColor ? (diffSample.rgb * v_color.rgb) : diffSample.rgb;
    const float gamma = f.ambientColor.w;
    const float invGamma = f.fogParams.w;
    vec3 baseColor = (gamma > 1.0) ? pow(max(albedoStored, vec3(0.0)), vec3(gamma)) : albedoStored;
    if (isTerrainSplat)
        baseColor = macroVary(baseColor, v_worldPos.xy + f.camWorldPos.xy);

    // Smooth normal (CapturedNormalOutTri: triangle-side flip)
    const vec3 faceN = cross(dp1, dp2);

    float lenN2 = dot(v_smoothNormal, v_smoothNormal);
    vec3 smoothN = lenN2 >= 1.0e-6 ? (v_smoothNormal * inversesqrt(lenN2)) : normalize(faceN * (dot(faceN, v_worldPos) > 0.0 ? -1.0 : 1.0));
    if (lenN2 >= 1.0e-6) {
        smoothN *= triangleFlip(smoothN, v_worldPos, faceN);
    }

    // Normal-mapped shading normal (CapturedDerivFrame using screen derivatives, matching HLSL Schuler frame)
    vec3 shadeN = smoothN;
    if (hasNormTex) {
        vec3 tsN = normSample.xyz * 2.0 - 1.0;
        const vec3 dp2perp = cross(dp2, smoothN);
        const vec3 dp1perp = cross(smoothN, dp1);
        const vec3 t = dp2perp * duv1.x + dp1perp * duv2.x;
        const vec3 b = dp2perp * duv1.y + dp1perp * duv2.y;
        const float invmax = inversesqrt(max(max(dot(t, t), dot(b, b)), 1.0e-30));
        shadeN = normalize((t * tsN.x + b * tsN.y) * (-invmax) + smoothN * tsN.z);
    }

    // Ambient lighting (flat ambient + SH skylight in exteriors, scaled by _rmaos occlusion when present)
    const bool hasRmaos = !isTerrainSplat && (inst.matParams2.y < -0.5);
    vec4 rmaos = vec4(1.0, 0.0, 1.0, 1.0);
    float rmaosAmb = 1.0;
    if (hasRmaos && inst.tex.w != 0u) {
        rmaos = sampleBindless(inst.tex.w, smpIdx, v_uv, mipBias);
        if (inst.matParams.y < -0.5) {
            if (rmaos.g > 0.10 && rmaos.g < 0.62 && inst.matParams.x > 0.0)
                rmaos.r = max(rmaos.r, inst.matParams.x * 0.85);
            rmaos.g *= smoothstep(0.58, 0.75, rmaos.g);
        }
        const float aoRaw = -inst.matParams2.y - 1.0;
        const float aoStr = (aoRaw >= 7.5) ? (aoRaw - 8.0) : aoRaw;
        rmaosAmb = mix(1.0, rmaos.b, clamp(aoStr, 0.0, 1.0));
    }
    vec3 lighting;
    if (isTerrainSplat) {
        const float lumaVal = dot(baseColor, vec3(0.2126, 0.7152, 0.0722));
        const vec3 graded = mix(vec3(lumaVal), baseColor, f.terrainData.w);
        vec3 terAmb = f.terrainAmbient.rgb * f.terrainData.x;
        if (isExterior && f.terrainData.z > 0.0) {
            vec3 skyT = skyTerrainRadiance(smoothN);
            if (gamma > 1.0) skyT = pow(max(skyT, vec3(0.0)), vec3(gamma));
            terAmb += skyT * f.terrainData.z;
        }
        lighting = terAmb * graded;
    } else {
        lighting = f.ambientColor.rgb * f.misc2.x * baseColor * rmaosAmb;
        if (isExterior && f.sunDir.w > 0.0) {
            vec3 sky = skyAmbientRadiance(smoothN);
            if (gamma > 1.0) sky = pow(max(sky, vec3(0.0)), vec3(gamma));
            lighting += sky * f.sunDir.w * baseColor * rmaosAmb;
        }
    }

    // Emissive / glow-map contribution
    const vec3 emitCol = isTerrainSplat ? vec3(0.0) : vec3(inst.matParams.z, inst.matParams.w, inst.matParams2.x);
    float glowDecouple = 0.0;
    if (!isTerrainSplat && hasGlow && inst.tex.z != 0u) {
        const vec3 glowTex = sampleBindless(inst.tex.z, smpIdx, v_uv, mipBias).rgb;
        const vec3 glowRaw = glowTex * emitCol;
        const float glowScale = f.pbrEnv.x;
        glowDecouple = (glowScale > 0.0) ? clamp(max(glowRaw.r, max(glowRaw.g, glowRaw.b)), 0.0, 1.0) : 0.0;
        const vec3 glowLin = (gamma > 1.0) ? pow(max(glowRaw, vec3(0.0)), vec3(gamma)) : glowRaw;
        lighting = lighting * (1.0 - glowDecouple) + baseColor * glowLin * (glowScale > 0.0 ? glowScale : 1.0);
    } else if (any(greaterThan(emitCol, vec3(0.0)))) {
        const float emitPeak = max(emitCol.r, max(emitCol.g, emitCol.b));
        const float emitScale = max(emitPeak, 1.0);
        const vec3 emitNorm = emitCol / emitScale;
        vec3 emitLin = ((gamma > 1.0) ? pow(max(emitNorm, vec3(0.0)), vec3(gamma)) : emitNorm) * min(emitScale, 4.0);
        lighting += baseColor * emitLin;
    }

    // Fog in stored curve + LinearSceneOut decode
    vec3 shaded = (gamma > 1.0) ? pow(max(lighting, vec3(0.0)), vec3(invGamma)) : lighting;
    float fogKeep = 1.0;
    if (f.fogColor.w > 0.5) {
        const float dist = length(v_worldPos);
        const float rawFog = clamp((dist - f.fogParams.x) * f.fogParams.y, 0.0, 1.0);
        const float fogAmt = (rawFog > 0.0) ? pow(rawFog, max(f.fogParams.z, 1.0e-4)) : 0.0;
        shaded = mix(shaded, f.fogColor.rgb, fogAmt);
        fogKeep = 1.0 - fogAmt;
    }

    const int dbg = int(f.misc.y + 0.5);
    if (dbg == 1) {
        shaded = vec3(0.15, 0.85, 0.95);
    } else if (dbg == 2) {
        shaded = (pc.params.x == 1u) ? vec3(0.15, 0.90, 0.25) : vec3(0.95, 0.85, 0.15);
    }

    vec3 outColor = (f.misc.z > 0.5 && gamma > 1.0) ? pow(max(shaded, vec3(0.0)), vec3(gamma)) : shaded;

    // Roughness, env/rule/_rmaos metalness, VanillaBridge & GBufferV2 packing
    const float gloss = normSample.a;
    float rough = isTerrainSplat
        ? clamp((1.0 - gloss) * f.terrainData.y, 0.0, 1.0)
        : clamp(max(0.043, 1.0 - gloss) * f.misc2.y, 0.02, 1.0);
    const bool hasRoughRule = !isTerrainSplat && inst.matParams.x >= 0.0;
    if (hasRoughRule) {
        rough = clamp(mix(inst.matParams.x, inst.matParams2.w, clamp(1.0 - gloss, 0.0, 1.0)), 0.02, 1.0);
    }

    float bridgeT = 0.0;
    float bridgeTMap = 0.0;
    float bridgeRough = rough;
    float bridgeF0 = 0.04;
    if (!isTerrainSplat && hasSpec && f.vanillaBridge.x > 0.0) {
        const float shine = clamp(abs(inst.matParams2.z), 2.0, 2048.0);
        const bool replaceAuthored = inst.matParams2.z < 0.0;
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

    const float deferredSheen = f.misc.w;
    const bool ruleReflective = hasRoughRule && inst.matParams.x <= 0.50 && !noHighlight;
    bool outSpecBit = isTerrainSplat ? true : (hasSpec || hasRmaos || ruleReflective);
    if (!isTerrainSplat && !hasSpec && deferredSheen > 0.0) {
        outSpecBit = true;
        rough = deferredSheen;
    }

    float metal = 0.0;
    if (!isTerrainSplat) {
        if (hasRmaos) {
            rough = max(rmaos.r, 0.02);
            if (bridgeTMap > 0.0) {
                rough = clamp(mix(rough, bridgeRough, bridgeTMap), 0.02, 1.0);
            }
            const bool metalFromMap = (-inst.matParams2.y - 1.0) >= 7.5;
            if (metalFromMap)    // 2026-12-09: pbrEnv.w = [Shaders.PBR.Metal] World: 0 turns map metal off, as in Object.hlsl
                metal = f.pbrEnv.w > 0.0 ? clamp(rmaos.g, 0.0, 1.0) : 0.0;
        } else if (isEnvMapped) {
            const float envMaskVal = (inst.tex.w != 0u)
                ? sampleBindless(inst.tex.w, smpIdx, v_uv, mipBias).g
                : mix(gloss, 1.0, inst.matParams2.y);
            metal = clamp(inst.matParams.y * envMaskVal, 0.0, 1.0) * f.pbrEnv.w;
            if (metal > 0.001) {
                float metalRough = clamp((inst.matParams.x >= 0.0)
                    ? mix(inst.matParams2.w, inst.matParams.x, envMaskVal)
                    : mix(f.pbrEnv.y, f.pbrEnv.z, envMaskVal), 0.02, 1.0);
                if (bridgeT > 0.0) {
                    metalRough = mix(metalRough, min(metalRough, bridgeRough), bridgeT * envMaskVal);
                }
                rough = mix(rough, metalRough, metal);
            }
        } else if (inst.matParams.y > 0.0) {
            metal = clamp(inst.matParams.y, 0.0, 1.0);
            if (metal > 0.001) {
                float metalRough = clamp((inst.matParams.x >= 0.0)
                    ? mix(inst.matParams2.w, inst.matParams.x, gloss)
                    : mix(f.pbrEnv.y, f.pbrEnv.z, gloss), 0.02, 1.0);
                if (bridgeT > 0.0) {
                    metalRough = mix(metalRough, min(metalRough, bridgeRough), bridgeT * gloss);
                }
                rough = mix(rough, metalRough, metal);
            }
        }
    }

    const vec3 outAlbedo = baseColor * (1.0 - glowDecouple);
    rough = mix(rough, 1.0, glowDecouple);
    metal *= (1.0 - glowDecouple);

    const float gbv2Rough = noHighlight ? (-2.0 - rough) : rough;

    const float matClass = float((flags >> 8u) & 0xFu);
    const float specBit  = outSpecBit ? 16.0 : 0.0;
    const float farLandMark = 0.0;
    const vec2 shadeOct  = encodeNormal(shadeN);
    const vec2 smoothOct = encodeNormal(smoothN);

    float normAlpha = 1.0;
    if (!isTerrainSplat && (hasRmaos || bridgeT > 0.001)) {
        const float plainF0 = hasRmaos ? (0.04 * rmaos.a) : 0.04;
        const float cappedBridgeF0 = min(bridgeF0, f.vanillaBridge.z);
        const float f0 = max(mix(plainF0, cappedBridgeF0, bridgeT), 0.02) * (1.0 - glowDecouple);
        const float s = 1.0 + floor(clamp(f0 * 12.5, 0.0, 1.0) * 8.0 + 0.5);
        normAlpha = 1.0 + (48.0 * s) / 1024.0;
    }

    o_color    = vec4(outColor, 1.0);
    o_albedo   = vec4(outAlbedo, (hasSun ? 1.0 : 3.0) + fogKeep);
    o_material = vec4(matClass + specBit + farLandMark + 0.49 * metal, shadeOct.x, gbv2Rough, shadeOct.y);
    o_normal   = vec4(smoothOct.x, smoothOct.y, min(length(v_worldPos), 65000.0), normAlpha);
}
