// Reflections technique 3 (Temporal, half resolution) as a Vulkan pass: Effects/Reflections.fx.hlsl TemporalPS, except the water and mirror-ramp retune of 2026-12-08, made here only.
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "Reflections.glsl"

layout(set = 1, binding = 35) uniform texture2D t_meta;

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
            if (any(isnan(tap)) || any(isinf(tap))) continue;   // (2026-10-30)
            lowA = min(lowA, tap.a); highA = max(highA, tap.a);
            if (tap.a > 1.0e-4) {
                vec3 tc = max(tap.rgb / tap.a, vec3(0.0));
                if (!hasValid) { lowC = tc; highC = tc; hasValid = true; }
                else { lowC = min(lowC, tc); highC = max(highC, tc); }
            }
        }
    }

    // UNOFFICIAL 2026-12-09: toWorld adds this frame's jitter since 2026-12-08 (for the trace); cb.reproject already carries the jitter's
    // change (TemporalJitterFix, Reflections.cpp), so take it back out here or the history is read a jitter step off every frame.
    vec3 world = toWorld(uv - screenToRect(cb.depthJitter.xy)) * depth;
    // UNOFFICIAL 2026-10-29 ObjectMotion (the HLSL's): pass bit 1 (2u) = t_ortho holds TESR_ObjectMotionBuffer (Reflections.cpp ExtRender, technique 3)
    if ((pc.pass & 2u) != 0u) world -= textureLod(sampler2D(t_ortho, POINT_S), pixelUV, 0.0).xyz;
    vec4 clip = cb.reproject * vec4(world, 1.0);
    float w = max(clip.w, 0.001);
    // (2026-11-24) the history is in the RenderScale rect too: read and edge-tested there, as the HLSL's TemporalPS (screenToRect, the
    // rect's size as the edge). Native frames: renderScale is 1, unchanged. Rect frames run this Vulkan pass too
    // (Reflections.h ExtSupportsRenderRect is true), so this path is live in every FSR / DLSS frame below RenderScale 1.
    vec2 last = screenToRect(vec2(clip.x / w * 0.5 + 0.5, 0.5 - clip.y / w * 0.5));
    // UNOFFICIAL 2026-10-30 RT weapon reflections: the weapon moves with the camera: its history is where it is on the screen.
    if (isVm) last = uv;   // (2026-11-09: ViewModelAt: the hands move with the camera too)
    float inside = float(all(greaterThan(last, vec2(0.0))) && all(lessThan(last, cb.renderScale.xy)) && highA > 0.0);
    vec4 history = textureLod(sampler2D(t_history, POINT_S), last, 0.0);
    if (any(isnan(history)) || any(isinf(history))) history = current;   // (2026-10-30: a bad texel never survives)
    if (hasValid && history.a > 1.0e-4) {
        vec3 hc = clamp(max(history.rgb / history.a, vec3(0.0)), lowC, highC);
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
