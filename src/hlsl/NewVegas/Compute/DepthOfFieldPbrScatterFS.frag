// AAA PBR DOF Pass 3b (Vulkan GPU-Driven Indirect Geometry FS): Analytical Physical Aperture Bokeh Rasterizer.
// Additive-blended (NVR_EXT_BLEND_ADD) into half-res RGBA16F pbrScatterTex:
//   - Curved polygonal / circular aperture diaphragm with rotation & anamorphic squeeze
//   - Two-circle mechanical cat's-eye pupil clipping & optical edge distortion
//   - Energy-normalized spherical aberration (bright rim vs creamy core) & concentric onion rings
//   - Longitudinal Chromatic Aberration (LoCA): distinct R/G/B aperture radius shift near vs far
//   - Fraunhofer aperture-blade diffraction starburst spikes on bright highlights
//   - Strict depth-aware foreground occlusion guard (far bokeh never bleeds over sharp foreground)
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "DepthOfFieldPbr.glsl"

layout(set = 1, binding = 0) uniform texture2D t_cocDepth; // Half-res (maxNearCoC, maxFarCoC, minDepthM, maxDepthM)

layout(location = 0) in vec2  i_local;
layout(location = 1) flat in vec3  i_energy;
layout(location = 2) flat in float i_cocFull;
layout(location = 3) flat in float i_depthM;
layout(location = 4) flat in float i_highlight;
layout(location = 5) flat in vec2  i_screenUV;

layout(location = 0) out vec4 o_scatter;

void main() {
    float rHalf = max(abs(i_cocFull) * 0.5, 0.75);
    float aa = 1.0 / max(rHalf, 1.25);

    // Axial / Longitudinal Chromatic Aberration (LoCA):
    // Realistic glass dispersion: far-field shifts cyan/green subtly outward vs red; near-field reverses.
    float ca = u.aberrations.y * 0.048;
    float locaDir = (i_cocFull >= 0.0) ? 1.0 : -1.0;
    vec3 chScale = vec3(1.0 + locaDir * ca, 1.0 - locaDir * ca * 0.25, 1.0 - locaDir * ca * 0.85);

    vec3 cov;
    float pupilG = 1.0;
    float dG = 1.0;

    if (ca > 0.002) {
        float pR, pB;
        float dR = PbrApertureSDF(i_local * chScale.r, i_screenUV, pR);
        dG       = PbrApertureSDF(i_local * chScale.g, i_screenUV, pupilG);
        float dB = PbrApertureSDF(i_local * chScale.b, i_screenUV, pB);

        float profR = PbrBokehRadialProfile(min(dR, 1.0), i_cocFull, rHalf * 2.0);
        float profG = PbrBokehRadialProfile(min(dG, 1.0), i_cocFull, rHalf * 2.0);
        float profB = PbrBokehRadialProfile(min(dB, 1.0), i_cocFull, rHalf * 2.0);

        cov.r = smoothstep(1.0 + aa, 1.0 - aa, dR) * pR * profR;
        cov.g = smoothstep(1.0 + aa, 1.0 - aa, dG) * pupilG * profG;
        cov.b = smoothstep(1.0 + aa, 1.0 - aa, dB) * pB * profB;
    } else {
        dG = PbrApertureSDF(i_local, i_screenUV, pupilG);
        float prof = PbrBokehRadialProfile(min(dG, 1.0), i_cocFull, rHalf * 2.0);
        float c = smoothstep(1.0 + aa, 1.0 - aa, dG) * pupilG * prof;
        cov = vec3(c);
    }

    // Add Fraunhofer diffraction starburst spikes on bright highlights
    float spike = PbrDiffractionSpike(i_local, i_highlight);
    vec3 totalShape = cov + vec3(spike);
    if (max(totalShape.r, max(totalShape.g, totalShape.b)) <= 1.0e-4) discard;

    // Depth-aware foreground occlusion guard:
    // A far-field highlight (i_cocFull > 0) must be occluded by any nearer, sharper foreground object!
    float occ = 1.0;
    if (i_cocFull > 0.0) {
        ivec2 hp = clamp(ivec2(gl_FragCoord.xy), ivec2(0), max(ivec2(u.halfRes.xy) - ivec2(1), ivec2(0)));
        vec4 dstCD = texelFetch(sampler2D(t_cocDepth, PBR_POINT), hp, 0);
        float dstMinDepthM = dstCD.z;
        float dstMaxCoC = max(dstCD.x, dstCD.y);
        if (dstMinDepthM < i_depthM * 0.88) {
            occ = smoothstep(0.4, 2.5, dstMaxCoC);
            if (occ <= 0.002) discard;
        }
    }

    // Energy-conserving normalization by actual squeezed/polygonal aperture area in half-res pixels!
    float areaPx = max(PbrApertureAreaFactor() * rHalf * rHalf, 1.0);
    vec3 outColor = (i_energy * totalShape) * (occ / areaPx);
    // Clamp per-sprite peak to prevent FP16 Inf when dozens of sprites stack on one pixel
    outColor = min(outColor, vec3(64.0));

    o_scatter = vec4(outColor, occ * saturate(max(cov.r, max(cov.g, cov.b))));
}
