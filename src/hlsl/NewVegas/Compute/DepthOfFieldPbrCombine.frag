// AAA PBR DOF Pass 6 (Vulkan Graphics FS): Full-Res Physically Based Hybrid Composite & 12 Debug Modes.
// Combines sharp full-res frame -> temporally stabilized far gather -> GPU-driven HDR bokeh scatter ->
// temporally stabilized near foreground (preserving razor-sharp Pip-Boy & ADS center sights), applies
// physical aperture-coupled optical vignetting, reverses the reversible HDR knee cleanly, and supports
// all 12 diagnostic visualization modes:
//   0 = Off (final)               1 = Signed CoC              2 = Near-field CoC
//   3 = Far-field CoC             4 = Focus plane             5 = Depth reconstruction
//   6 = Tile classification       7 = Blur radius heatmap     8 = Live aperture shape preview
//   9 = Temporal history weight  10 = Disocclusion mask      11 = HDR highlight extraction
//  12 = 4-way compositing split (Sharp | Gather | Scatter | Final)
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "DepthOfFieldPbr.glsl"

layout(set = 1, binding = 0) uniform texture2D t_source;         // Full-res sharp original image
layout(set = 1, binding = 1) uniform texture2D t_far;            // Half-res temporally stabilized far bokeh (HDR)
layout(set = 1, binding = 2) uniform texture2D t_near;           // Half-res temporally stabilized near bokeh (HDR + alpha)
layout(set = 1, binding = 3) uniform texture2D t_scatter;        // Half-res GPU-driven HDR bokeh scatter
layout(set = 1, binding = 4) uniform texture2D t_tile;           // 1/16-res tile classification
layout(set = 1, binding = 5) uniform texture2D t_histMeta;       // Half-res (depthM, coc, histWeight, disocc)
layout(set = 1, binding = 6) uniform texture2D t_hlMask;         // Half-res extracted highlight mask
layout(set = 1, binding = 7) uniform texture2D t_combinedDepth;  // CombineDepth linear R32F
layout(set = 1, binding = 8) uniform texture2D t_vmDepth;        // Raw 1st-person ViewModel INTZ depth
layout(set = 1, binding = 9, std430) readonly buffer FocusBuf {
    PbrFocusData focusState;
};

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 o_color;

vec3 TurboHeat(float t) {
    t = saturate(t);
    const vec3 c0 = vec3(0.11, 0.14, 0.45);
    const vec3 c1 = vec3(0.10, 0.68, 0.72);
    const vec3 c2 = vec3(0.95, 0.85, 0.18);
    const vec3 c3 = vec3(0.85, 0.14, 0.08);
    if (t < 0.333) return mix(c0, c1, t * 3.0);
    if (t < 0.666) return mix(c1, c2, (t - 0.333) * 3.0);
    return mix(c2, c3, (t - 0.666) * 3.0);
}

void main() {
    vec4 src = textureLod(sampler2D(t_source, PBR_POINT), uv, 0.0);
    float focusMeters = max(focusState.focusMeters, 0.15);

    float dUnits, vmUnits;
    bool isVm;
    PbrSampleDepth(t_combinedDepth, t_vmDepth, uv, dUnits, isVm, vmUnits);
    float coc = PbrComputeSignedCoC(uv, dUnits, isVm, vmUnits, focusMeters);

    vec3 sharpLin = max(linearize(max(src.rgb, vec3(0.0))), vec3(0.0));
    vec3 sharpHdr = PbrExpandHDR(sharpLin);

    vec4 farTap     = textureLod(sampler2D(t_far,     PBR_LINEAR), uv, 0.0);
    vec4 nearTap    = textureLod(sampler2D(t_near,    PBR_LINEAR), uv, 0.0);
    vec4 scatterTap = FlagScatterEnabled() ? textureLod(sampler2D(t_scatter, PBR_LINEAR), uv, 0.0) : vec4(0.0);

    // Protect sharp Pip-Boy & sharp hip-fire/ADS-sight-center viewmodel pixels from receiving bokeh bleed.
    float vmProtect = 1.0;
    if (isVm) {
        if (u.pipboy.x > 0.001) {
            vmProtect = 0.0;
        } else if (FlagFirstPerson()) {
            vmProtect = smoothstep(0.15, 1.25, -coc);
        }
    }

    // 1. Sharp full-res -> smoothly transition into half-res far gather
    float farBlend = smoothstep(0.45, 2.0, max(coc, 0.0)) * vmProtect;
    vec3 gatherOnly = mix(sharpHdr, farTap.rgb, farBlend);

    // 2. Add energy-preserving HDR bokeh scatter (masked where sharp foreground/viewmodel stands in front)
    float scatterMask = vmProtect;
    if (coc <= 0.45 && nearTap.a < 0.15) {
        // Keep razor-sharp in-focus world surfaces crisp unless a near-field sprite covers them
        scatterMask *= smoothstep(0.25, 1.8, max(abs(coc), nearTap.a * 4.0));
    }
    vec3 hybridHdr = gatherOnly + scatterTap.rgb * scatterMask;

    // 3. Composite foreground near-field bokeh translucently over sharp + far + scatter
    float nearAlpha = saturate(nearTap.a) * vmProtect;
    vec3 resultHdr = mix(hybridHdr, nearTap.rgb, nearAlpha);

    // 4. Reverse reversible HDR knee cleanly back to linear display radiance
    vec3 resultLin = PbrCompressHDR(resultHdr);

    // 5. Physical aperture-coupled optical vignetting (cos^4 + barrel falloff; stronger at wide f-stops)
    float vigAmt = u.optics.z;
    if (vigAmt > 0.001) {
        vec2 centered = (uv - vec2(0.5)) * vec2(u.distant.w, 1.0);
        float r2 = dot(centered, centered);
        float wideBoost = 0.45 + 0.55 * saturate((5.6 - u.lens.y) / 4.2);
        float cos4 = 1.0 / pow(1.0 + r2 * 0.55, 2.0);
        float vig = mix(1.0, cos4, saturate(vigAmt * wideBoost));
        resultLin *= vig;
    }

    vec3 outSrgb = delinearize(max(resultLin, vec3(0.0)));
    if (any(isnan(outSrgb)) || any(isinf(outSrgb))) outSrgb = src.rgb;

    // ---------------- All 12 Debug Visualization Modes (pc.passMode = 1..12) ----------------
    uint dbg = pc.passMode;
    if (dbg == 0u) {
        o_color = vec4(outSrgb, src.a);
        return;
    }

    float maxCoC = max(u.lens.w, 1.0);
    if (dbg == 1u) {
        // Mode 1: Signed CoC (cyan = near, green = in-focus, orange = far)
        float norm = coc / maxCoC;
        vec3 c = (norm < 0.0) ? vec3(0.0, 0.85, 1.0) * saturate(-norm) : vec3(1.0, 0.35, 0.05) * saturate(norm);
        if (abs(coc) < 0.5) c = vec3(0.1, 0.95, 0.25);
        o_color = vec4(mix(src.rgb * 0.30, c, 0.78), src.a);
        return;
    }
    if (dbg == 2u) {
        // Mode 2: Near-field CoC heatmap
        float n = saturate(-coc / maxCoC);
        o_color = vec4(mix(src.rgb * 0.25, TurboHeat(n), 0.82), src.a);
        return;
    }
    if (dbg == 3u) {
        // Mode 3: Far-field CoC heatmap
        float f = saturate(coc / maxCoC);
        o_color = vec4(mix(src.rgb * 0.25, TurboHeat(f), 0.82), src.a);
        return;
    }
    if (dbg == 4u) {
        // Mode 4: Focus plane highlight (emerald contour band where depth matches focusMeters)
        float pxM = (isVm ? vmUnits : dUnits) * MetersPerUnit;
        float effF = mix(focusMeters, u.pipboy.z, saturate(u.pipboy.x));
        float relErr = abs(pxM - effF) / max(effF, 0.25);
        float planeBand = 1.0 - smoothstep(0.02, 0.14, relErr);
        float zebra = 0.5 + 0.5 * sin((uv.x + uv.y) * 90.0);
        vec3 col = mix(src.rgb * 0.45, vec3(0.05, 1.0, 0.35) * (0.75 + 0.25 * zebra), planeBand * 0.88);
        o_color = vec4(col, src.a);
        return;
    }
    if (dbg == 5u) {
        // Mode 5: Depth reconstruction (log linear depth + cyan viewmodel highlight)
        float pxM = (isVm ? vmUnits : dUnits) * MetersPerUnit;
        float dLog = saturate(log2(1.0 + pxM) / log2(1.0 + 250.0));
        vec3 col = isVm ? vec3(0.1, 0.9, 1.0) * (1.0 - saturate(vmUnits * MetersPerUnit * 0.4)) : vec3(dLog);
        o_color = vec4(col, src.a);
        return;
    }
    if (dbg == 6u) {
        // Mode 6: GPU Tile classification (0=blue skip, 1=green uniform far, 2=yellow complex far, 3=red near+far)
        vec4 tile = textureLod(sampler2D(t_tile, PBR_POINT), uv, 0.0);
        float cls = tile.w;
        vec3 tc = (cls < 0.5) ? vec3(0.08, 0.20, 0.65) :
                  (cls < 1.5) ? vec3(0.12, 0.78, 0.28) :
                  (cls < 2.5) ? vec3(0.96, 0.78, 0.12) : vec3(0.95, 0.18, 0.15);
        // Subtle 16x16 full-res tile grid lines
        vec2 gp = fract(gl_FragCoord.xy / 16.0);
        float grid = (gp.x < 0.06 || gp.y < 0.06) ? 0.22 : 0.0;
        o_color = vec4(mix(src.rgb * 0.40, tc, 0.62) + vec3(grid), src.a);
        return;
    }
    if (dbg == 7u) {
        // Mode 7: Blur radius heatmap (0..MaxBlur px)
        float rNorm = saturate(abs(coc) / maxCoC);
        o_color = vec4(TurboHeat(rNorm), src.a);
        return;
    }
    if (dbg == 8u) {
        // Mode 8: Live Interactive Analytical Aperture Shape Preview (center + corner cat-eye comparison!)
        vec2 pC = (uv - vec2(0.5)) * vec2(u.distant.w, 1.0) * 4.4;
        vec2 pEdge = (uv - vec2(0.80, 0.25)) * vec2(u.distant.w, 1.0) * 5.6;
        vec3 bg = outSrgb * 0.25;

        // Center bokeh disc (on-axis)
        float ca = u.aberrations.y * 0.048;
        vec3 ch = vec3(1.0 + ca, 1.0 - ca * 0.25, 1.0 - ca * 0.85);
        float pR, pG, pB;
        float dR = PbrApertureSDF(pC * ch.r, vec2(0.5), pR);
        float dG = PbrApertureSDF(pC * ch.g, vec2(0.5), pG);
        float dB = PbrApertureSDF(pC * ch.b, vec2(0.5), pB);
        vec3 discC = vec3(
            smoothstep(1.02, 0.98, dR) * pR * PbrBokehRadialProfile(min(dR, 1.0), 10.0, 24.0),
            smoothstep(1.02, 0.98, dG) * pG * PbrBokehRadialProfile(min(dG, 1.0), 10.0, 24.0),
            smoothstep(1.02, 0.98, dB) * pB * PbrBokehRadialProfile(min(dB, 1.0), 10.0, 24.0)
        ) + vec3(PbrDiffractionSpike(pC, 1.0));

        // Corner bokeh disc (off-axis cat-eye + pupil clipping + distortion)
        float eR, eG, eB;
        float edR = PbrApertureSDF(pEdge * ch.r, vec2(0.95, 0.08), eR);
        float edG = PbrApertureSDF(pEdge * ch.g, vec2(0.95, 0.08), eG);
        float edB = PbrApertureSDF(pEdge * ch.b, vec2(0.95, 0.08), eB);
        vec3 discE = vec3(
            smoothstep(1.02, 0.98, edR) * eR * PbrBokehRadialProfile(min(edR, 1.0), 10.0, 24.0),
            smoothstep(1.02, 0.98, edG) * eG * PbrBokehRadialProfile(min(edG, 1.0), 10.0, 24.0),
            smoothstep(1.02, 0.98, edB) * eB * PbrBokehRadialProfile(min(edB, 1.0), 10.0, 24.0)
        ) + vec3(PbrDiffractionSpike(pEdge, 1.0));

        o_color = vec4(saturate(bg + discC * 0.85 + discE * 0.85), src.a);
        return;
    }
    if (dbg == 9u) {
        // Mode 9: Temporal history blend weight (blue = fresh/unblended, green/yellow = converged history)
        vec4 meta = textureLod(sampler2D(t_histMeta, PBR_LINEAR), uv, 0.0);
        o_color = vec4(mix(src.rgb * 0.25, TurboHeat(meta.z), 0.82), src.a);
        return;
    }
    if (dbg == 10u) {
        // Mode 10: Disocclusion detection mask (red = rejected/disoccluded history, dark = stable)
        vec4 meta = textureLod(sampler2D(t_histMeta, PBR_LINEAR), uv, 0.0);
        vec3 col = mix(src.rgb * 0.35, vec3(1.0, 0.12, 0.08), saturate(meta.w));
        o_color = vec4(col, src.a);
        return;
    }
    if (dbg == 11u) {
        // Mode 11: HDR highlight extraction + scattered bokeh layer
        float hl = textureLod(sampler2D(t_hlMask, PBR_LINEAR), uv, 0.0).r;
        vec3 scVis = delinearize(PbrCompressHDR(scatterTap.rgb * 2.0));
        vec3 col = src.rgb * 0.18 + scVis + vec3(1.0, 0.92, 0.25) * hl * 0.85;
        o_color = vec4(saturate(col), src.a);
        return;
    }
    // Mode 12: 4-way compositing split (TL = Sharp, TR = Gather-only, BL = HDR Scatter-only, BR = Final Hybrid)
    vec3 gatherOnlySrgb = delinearize(PbrCompressHDR(mix(gatherOnly, nearTap.rgb, nearAlpha)));
    vec3 scatterOnlySrgb = delinearize(PbrCompressHDR(scatterTap.rgb * 2.5));
    vec3 splitCol = (uv.y < 0.5)
        ? ((uv.x < 0.5) ? src.rgb : gatherOnlySrgb)
        : ((uv.x < 0.5) ? scatterOnlySrgb : outSrgb);
    // Crisp white crosshairs dividing the 4 quadrants
    if (abs(uv.x - 0.5) < u.res.z * 1.5 || abs(uv.y - 0.5) < u.res.w * 1.5) splitCol = vec3(1.0);
    o_color = vec4(splitCol, src.a);
}
