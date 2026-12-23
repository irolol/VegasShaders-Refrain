// Reflections technique 3 (Temporal, half resolution) as a Vulkan pass: Effects/Reflections.fx.hlsl TemporalPS line for line.
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "Reflections.glsl"

layout(set = 1, binding = 22) uniform texture2D t_traceDist;
layout(set = 1, binding = 35) uniform texture2D t_meta;

vec3 RgbToYCoCg(vec3 c) {
    float co = c.r - c.b;
    float tmp = c.b + co * 0.5;
    float cg = c.g - tmp;
    float y = tmp + cg * 0.5;
    return vec3(y, co, cg);
}

vec3 YCoCgToRgb(vec3 ycc) {
    float tmp = ycc.x - ycc.z * 0.5;
    float g = ycc.z + tmp;
    float b = tmp - ycc.y * 0.5;
    float r = b + ycc.y;
    return vec3(r, g, b);
}

void main() {
    vec2 vpos = floor(gl_FragCoord.xy);
    vec2 uv = (vpos + 0.5) * LowTexel;
    vec4 current = textureLod(sampler2D(t_trace, POINT_S), uv, 0.0);
    if (any(isnan(current)) || any(isinf(current))) current = vec4(0.0);   // (UNOFFICIAL 2026-10-30: no non-finite value into the history)
    if (current.a < 0.0) { o_color = current; return; }
    vec2 pixelUV = uv - 0.5 * (LowTexel - cb.reciprocalResolution.xy);
    const bool useMeta = (pc.pass & 8u) != 0u;
    float depth;
    bool centerWeapon;
    float roughness;
    float amount;
    bool probeOnly;
    bool isVm;
    if (useMeta) {
        vec4 meta = textureLod(sampler2D(t_meta, POINT_S), uv, 0.0);
        uint mf = uint(meta.a + 0.5);
        depth = meta.r;
        roughness = meta.g;
        amount = meta.b;
        centerWeapon = (mf & 1u) != 0u;
        probeOnly = (mf & 2u) != 0u;
        isVm = (mf & 4u) != 0u;
    } else {
        depth = readDepthLod(pixelUV);
        if (depth >= farZ * 0.98 && !ViewModelAt(pixelUV)) { o_color = current; return; }
        centerWeapon = WeaponAt(pixelUV);
        amount = Reflectivity(pixelUV, depth, ViewNormal(pixelUV), roughness);
        probeOnly = SurfaceProbeOnly;
        isVm = ViewModelAt(pixelUV);
    }
    const bool scaledWater = (roughness < 0.021) && (cb.renderScale.x < 0.99);
    if (amount <= 0.0 || probeOnly || (roughness < 0.021 && !scaledWater) || (centerWeapon && (pc.pass & 4u) != 0u)) {
        o_color = current;
        return;
    }

    bool hasValid = current.a > 1.0e-4;
    vec3 curC = hasValid ? max(current.rgb / current.a, vec3(0.0)) : vec3(0.0);
    vec3 lowC = curC, highC = curC;
    vec3 curYcc = RgbToYCoCg(curC);
    vec3 m1 = hasValid ? curYcc : vec3(0.0);
    vec3 m2 = hasValid ? curYcc * curYcc : vec3(0.0);
    float yCount = hasValid ? 1.0 : 0.0;
    float lowA = current.a, highA = current.a;
    for (int y = -1; y <= 1; y++) {
        for (int x = -1; x <= 1; x++) {
            if (x == 0 && y == 0) continue;
            vec2 tapUV = clampToRect(uv + vec2(x, y) * LowTexel, LowTexel);
            bool tapWeapon = useMeta
                ? ((uint(textureLod(sampler2D(t_meta, POINT_S), tapUV, 0.0).a + 0.5) & 1u) != 0u)
                : WeaponAt(tapUV - 0.5 * (LowTexel - cb.reciprocalResolution.xy));
            if (tapWeapon != centerWeapon) continue;
            vec4 tap = textureLod(sampler2D(t_trace, POINT_S), tapUV, 0.0);
            if (any(isnan(tap)) || any(isinf(tap)) || tap.a < 0.0) continue;   // (2026-10-30)
            lowA = min(lowA, tap.a); highA = max(highA, tap.a);
            if (tap.a > 1.0e-4) {
                vec3 tc = max(tap.rgb / tap.a, vec3(0.0));
                if (!hasValid) { lowC = tc; highC = tc; hasValid = true; }
                else { lowC = min(lowC, tc); highC = max(highC, tc); }
                vec3 tycc = RgbToYCoCg(tc);
                m1 += tycc;
                m2 += tycc * tycc;
                yCount += 1.0;
            }
        }
    }

    // UNOFFICIAL 2026-12-09: toWorld adds this frame's jitter since 2026-12-08 (for the trace); cb.reproject already carries the jitter's
    // change (TemporalJitterFix, Reflections.cpp), so take it back out here or the history is read a jitter step off every frame.
    vec3 world = toWorld(uv - screenToRect(cb.depthJitter.xy)) * depth;
    vec3 objMotion = vec3(0.0);
    // UNOFFICIAL 2026-10-29 ObjectMotion (the HLSL's): pass bit 1 (2u) = t_ortho holds TESR_ObjectMotionBuffer (Reflections.cpp ExtRender, technique 3)
    if ((pc.pass & 2u) != 0u) {
        objMotion = textureLod(sampler2D(t_ortho, POINT_S), pixelUV, 0.0).xyz;
        world -= objMotion;
    }
    vec4 clip = cb.reproject * vec4(world, 1.0);
    float w = max(clip.w, 0.001);
    vec2 last = screenToRect(vec2(clip.x / w * 0.5 + 0.5, 0.5 - clip.y / w * 0.5));
    // Virtual reflected hit-point reprojection reduces strafe/turn smearing on glossy/smooth hits (bit 4 = 16u: TraceDist bound).
    if ((pc.pass & 16u) != 0u && !isVm && roughness < 0.30 && dot(objMotion, objMotion) < 0.25) {
        float hitDist = textureLod(sampler2D(t_traceDist, POINT_S), uv, 0.0).r;
        if (hitDist > 1.0) {
            vec3 reflV = normalize(ViewPosition(pixelUV, depth));
            vec3 centerN = ViewNormal(pixelUV);
            vec3 virtWorld = world + ViewToWorldDir(reflect(reflV, centerN)) * hitDist;
            vec4 vclip = cb.reproject * vec4(virtWorld, 1.0);
            if (vclip.w > 0.001) {
                vec2 lastVirt = screenToRect(vec2(vclip.x / vclip.w * 0.5 + 0.5, 0.5 - vclip.y / vclip.w * 0.5));
                if (all(greaterThan(lastVirt, vec2(0.0))) && all(lessThan(lastVirt, cb.renderScale.xy))) {
                    float virtShare = 1.0 - smoothstep(0.05, 0.30, roughness);
                    last = mix(last, lastVirt, virtShare);
                }
            }
        }
    }
    // UNOFFICIAL 2026-10-30 RT weapon reflections: the weapon moves with the camera: its history is where it is on the screen.
    if (isVm) last = uv;   // (2026-11-09: ViewModelAt: the hands move with the camera too)
    float inside = float(all(greaterThan(last, vec2(0.0))) && all(lessThan(last, cb.renderScale.xy)) && highA > 0.0);
    vec4 history = textureLod(sampler2D(t_history, LINEAR_S), clampToRect(last, LowTexel), 0.0);
    if (any(isnan(history)) || any(isinf(history))) history = current;   // (2026-10-30: a bad texel never survives)
    if (hasValid && history.a > 1.0e-4) {
        vec3 histC = max(history.rgb / history.a, vec3(0.0));
        vec3 hc = clamp(histC, lowC, highC);
        if (yCount > 1.5) {
            vec3 meanYcc = m1 / yCount;
            vec3 varYcc = max(m2 / yCount - meanYcc * meanYcc, vec3(0.0));
            vec3 sigma = sqrt(varYcc) * 1.25;
            vec3 clippedYcc = clamp(RgbToYCoCg(histC), meanYcc - sigma, meanYcc + sigma);
            hc = clamp(max(YCoCgToRgb(clippedYcc), vec3(0.0)), lowC, highC);
        }
        float hl = dot(hc, vec3(0.2126, 0.7152, 0.0722));
        float maxTameL = BrightestReflection / (1.0 + BrightestReflection);
        if (hl > maxTameL) hc *= maxTameL / hl;
        float ha = clamp(history.a, lowA, highA);
        history = vec4(hc * ha, ha);
    } else {
        history = vec4(0.0);
    }
    float roughHist = smoothstep(0.02, 0.12, roughness);
    float blendWeight = scaledWater ? min(HistoryWeight, 0.35) * inside : HistoryWeight * inside * roughHist;
    o_color = mix(current, history, blendWeight);
}
