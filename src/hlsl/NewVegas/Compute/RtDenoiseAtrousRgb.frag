// UNOFFICIAL 2026-10-29 shared RT denoiser (core\RtDenoise.h), RGB mode, pass 2 (run 3 times): the edge-stopping a-trous of
// RtDenoiseAtrous.frag on rgb, the value weight from the luma's temporal variance. In / out: A = (rgb, history length),
// B = (luma second moment, view depth, 0, 0); the last iteration writes the caller's target (rgb in A's place, B to a scratch).
// Compile: glslangValidator -V --target-env vulkan1.1 -o RtDenoiseAtrousRgb.spv RtDenoiseAtrousRgb.frag
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "Common.glsl"

layout(set = 1, binding = 0) uniform texture2D t_a;
layout(set = 1, binding = 1) uniform texture2D t_normals;
layout(set = 1, binding = 2) uniform texture2D t_b;
// (2026-11-07) Settings.Guide: the game's own lit frame (as stored in the scene: x^(1/2.2)) and the first surface's colour (linear); their
// ratio is the game's shading (normal maps, cracks, creases), and a tap whose shading differs from this pixel's is weighed down, so the
// smoothing stops at the edges the game's picture shows instead of only where the smooth normals or the depth change (stand-ins when off)
layout(set = 1, binding = 3) uniform texture2D t_guideFrame;
layout(set = 1, binding = 4) uniform texture2D t_guideAlbedo;
// (2026-11-07 ptaaa-denoiser) specular mode (pc.specular 1, Settings.Specular: the path tracer's specular signal): no guide; t_guideFrame
// is the roughness image (.g). A reflection on a smooth surface is sharp: the taps around a pixel weigh smoothstep(0.05, 0.4, roughness)
// (a mirror is left as the temporal pass made it), only taps of a like roughness count and the normal test is 8x stricter on smooth ones
// (NRD ReLAX's specular lobe weights, simplified)
// UNOFFICIAL 2026-11-09 (pt-mirrors) specular bit 2 (PTDenoiseMirrorSurface): t_guideAlbedo is the path tracer's raw specular image, whose
// alpha is the reflected hit distance, NEGATIVE where the reflected thing stands in for a smooth metal (RtPathTrace.comp gReflAlbedo: the
// reflected colour already divided out). Such a pixel is no longer left alone: its reflection is smoothed like a diffuse surface, over the
// marked taps of the same mirror (depth, the 8x stricter normal test: a curved mirror's taps see other directions) whose reflected hit lies
// at a like distance (the edges of the reflected things), with the usual brightness test. Bit 2 off: as before.

layout(push_constant) uniform Push {
    vec4 params;   // x step, y depth sigma, z normal power, w value sigma
    vec4 size;     // x 1 / width, y 1 / height, z >= 2: the mean's variance over up to z frames (Settings.MeanVariance), w 1: the 3 x 3 kernel
    uint samplerIndex;
    float guideSigma;   // (2026-11-07) Settings.GuideSigma: the relative shading difference that weighs a tap down by 1 / e (0 = no guide)
    uint specular;      // (2026-11-07 ptaaa-denoiser) bit 0: specular mode (above); bit 1: the symmetric brightness test (AntiFirefly, below); bit 4 (2026-11-16): Settings.Soft
    float historyFix;   // (2026-11-07 ptaaa-denoiser) Settings.HistoryFix: pixels with a history this short or shorter (frames; 0 off) are
                        // smoothed by geometry only, more the newer (NRD ReLAX's history fix): a newly seen pixel's one noisy path is not
                        // kept as a speckle by the brightness test (the trails behind a moving lamp or object)
} pc;

float GuideShade(vec2 at) {
    const vec3 f = pow(max(textureLod(sampler2D(t_guideFrame, NVR_SAMPLER(pc.samplerIndex)), at, 0.0).rgb, vec3(0.0)), vec3(2.2));
    const vec4 a = textureLod(sampler2D(t_guideAlbedo, NVR_SAMPLER(pc.samplerIndex)), at, 0.0);
    return a.a < 0.5 ? -1.0 : luma(f) / max(luma(a.rgb), 0.02);
}

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 o_a;
layout(location = 1) out vec4 o_b;

const float kernel[3] = float[3](3.0 / 8.0, 1.0 / 4.0, 1.0 / 16.0);
const float kernel3[2] = float[2](1.0 / 2.0, 1.0 / 4.0);   // the 3 x 3 kernel (Settings.Kernel 3): 9 taps instead of 25

void main() {
    const vec2 rectMax = (pc.specular >> 6u) != 0u
        ? vec2(float((pc.specular >> 6u) & 0x1FFFu), float((pc.specular >> 19u) & 0x1FFFu)) * (1.0 / 8191.0)
        : vec2(1.0);
    if (uv.x >= rectMax.x || uv.y >= rectMax.y) { o_a = vec4(0.0); o_b = vec4(0.0); return; }
    const vec4 ca = textureLod(sampler2D(t_a, NVR_SAMPLER(pc.samplerIndex)), uv, 0.0);
    const vec4 cb = textureLod(sampler2D(t_b, NVR_SAMPLER(pc.samplerIndex)), uv, 0.0);
    const vec3 n = safeNormalize3(textureLod(sampler2D(t_normals, NVR_SAMPLER(pc.samplerIndex)), uv, 0.0).xyz * 2.0 - 1.0);
    const float z = cb.g;
    if (z <= 0.0) { o_a = ca; o_b = cb; return; }
    const float l = luma(ca.rgb);
    const float variance = max(cb.r - l * l, 0.0);
    // (2026-11-07 ptaaa-denoiser) size.z >= 2 (Settings.MeanVariance): the brightness test uses the variance of the accumulated MEAN of up
    // to size.z frames (the per-path variance / min(history length, size.z)), not of one path: a converged thin shadow (a chain-link
    // wire's) is an edge again instead of noise to smooth away (host ptdisocclusion: 2 frames keep 83 % of a 1-pixel shadow line, was 61 %)
    const float meanOf = pc.size.z > 1.5 ? clamp(ca.a, 1.0, pc.size.z) : 1.0;
    const float valueSigma = pc.params.w * sqrt(variance / meanOf + (ca.a < 4.0 ? 0.05 : 0.0)) + 1.0e-3;
    const float rawSlope = max(abs(dFdx(z)), abs(dFdy(z)));
    const float zSlope = min(rawSlope, 0.05 * z) * pc.params.x + 1.0e-2 * z;
    const bool spec = (pc.specular & 1u) != 0u;
    // (ptaaa-denoiser) bit 1 (with AntiFirefly): the brightness test's tolerance from both pixels' deviations (their mean), not the
    // centre's only: with the centre's alone a bright, noisy pixel took its dim neighbours in while they shut it out, and the picture
    // darkened where the light is heavy-tailed (rare bright paths; host ptfirefly through the a-trous: the room 1.037 -> 0.898 of the
    // reference, the analytic case 1.001 -> 0.912; with this 1.040 / 1.008. The mean of the two variances overshot: 1.056 / 1.019)
    const bool symmetric = (pc.specular & 2u) != 0u;
    const float boost = ca.a < 4.0 ? 0.05 : 0.0, ownVar = variance / meanOf;
    // UNOFFICIAL 2026-11-13 (rtgi-review B2) specular bit 3 (Settings.GuideOnce, in the passes after the first): the guide's value is in B's blue, written
    // there by the pass before (below): this texel's and each tap's come with the B reads already made, in place of 2 more texture reads and a pow
    // per tap. The first pass reads the guide's textures as before (B's blue is the temporal pass's fast history then).
    const bool guideInB = (pc.specular & 8u) != 0u;
    const float g0 = pc.guideSigma > 0.0 && !spec ? (guideInB ? cb.b : GuideShade(uv)) : -1.0;
    // UNOFFICIAL 2026-11-16 (rtgi-review) specular bit 4 (Settings.Soft bit 2, with the guide): a texel the albedo buffer has no texel for (the guide
    // is -1 there: grass, drawn by the game's own shader) is a SOFT surface: its blades sit each at their own depth and normal, so no tap passed the
    // tests below and every grass texel kept its own value. Round a soft texel every tap within 25 % of its depth counts, whatever its normal and
    // brightness. Solid texels: as before (they still shut soft taps out by depth and normal).
    const bool soft0 = (pc.specular & 16u) != 0u && pc.guideSigma > 0.0 && !spec && g0 < 0.0;
    const float r0 = spec ? textureLod(sampler2D(t_guideFrame, NVR_SAMPLER(pc.samplerIndex)), uv, 0.0).g : 1.0;
    const float spread = spec ? smoothstep(0.05, 0.4, r0) : 1.0;
    const float normalPower = spec ? pc.params.z * mix(8.0, 1.0, spread) : pc.params.z;
    // (pt-mirrors) bit 2: a marked mirror pixel (its raw hit distance < 0) is smoothed in reflection space (above)
    const float h0 = spec && (pc.specular & 4u) != 0u ? textureLod(sampler2D(t_guideAlbedo, NVR_SAMPLER(pc.samplerIndex)), uv, 0.0).a : 0.0;
    const bool mirror = h0 < 0.0;
    if (spec && spread <= 0.0 && !mirror) { o_a = ca; o_b = cb; return; }   // (ptaaa-denoiser) a mirror: left as the temporal pass made it (no taps read)
    // (ptaaa-denoiser) the history fix: 1 at one frame of history, 0 from historyFix + 1 frames on
    const float fresh = pc.historyFix > 0.0 ? clamp((pc.historyFix + 1.0 - ca.a) / pc.historyFix, 0.0, 1.0) : 0.0;
    const float effNormalPower = fresh > 0.0 ? mix(normalPower, min(normalPower, 10.0), fresh) : normalPower;

    const int reach = pc.size.w > 0.5 ? 1 : 2;
    const float w0 = reach == 1 ? kernel3[0] * kernel3[0] : kernel[0] * kernel[0];
    vec3 sum = ca.rgb * w0;
    float moment = cb.r * w0, weights = w0;
    const float ownSigma = sqrt(ownVar + boost);
    for (int y = -reach; y <= reach; y++) {
        for (int x = -reach; x <= reach; x++) {
            if (x == 0 && y == 0) continue;
            const vec2 tapUv = clamp(uv + vec2(x, y) * pc.params.x * pc.size.xy, 0.5 * pc.size.xy, rectMax - 0.5 * pc.size.xy);
            const vec4 tb = textureLod(sampler2D(t_b, NVR_SAMPLER(pc.samplerIndex)), tapUv, 0.0);
            if (tb.g <= 0.0) continue;
            if (!soft0 && abs(tb.g - z) > max(0.15 * z, 12.0)) continue;
            const vec4 ta = textureLod(sampler2D(t_a, NVR_SAMPLER(pc.samplerIndex)), tapUv, 0.0);
            float w = reach == 1 ? kernel3[abs(x)] * kernel3[abs(y)] : kernel[abs(x)] * kernel[abs(y)];
            if (soft0) {   // (2026-11-16 Settings.Soft) the loose depth test alone
                w *= clamp(1.0 - abs(tb.g - z) / (0.25 * z + 1.0e-3), 0.0, 1.0);
                sum += ta.rgb * w; moment += tb.r * w; weights += w;
                continue;
            }
            const vec3 tn = safeNormalize3(textureLod(sampler2D(t_normals, NVR_SAMPLER(pc.samplerIndex)), tapUv, 0.0).xyz * 2.0 - 1.0);
            const float nd = dot(n, tn);
            if (nd <= 0.0 && effNormalPower > 0.0) continue;
            w *= exp(-abs(tb.g - z) / (pc.params.y * zSlope * length(vec2(x, y)) + 1.0e-3));
            w *= pow(max(nd, 0.0), effNormalPower);
            if (spec) {
                const float rt = textureLod(sampler2D(t_guideFrame, NVR_SAMPLER(pc.samplerIndex)), tapUv, 0.0).g;
                w *= (mirror ? 1.0 : spread) * exp(-abs(rt - r0) / (0.05 + 0.25 * r0));
                if (mirror) {   // (pt-mirrors) only marked taps, their reflected hit at a like distance
                    const float ht = textureLod(sampler2D(t_guideAlbedo, NVR_SAMPLER(pc.samplerIndex)), tapUv, 0.0).a;
                    // (a hit not known on either side, -0.5: no hit test; one known, one not: no tap)
                    w = !(ht < 0.0) ? 0.0 : (ht > -0.9 || h0 > -0.9) ? (ht > -0.9 && h0 > -0.9 ? w : 0.0)
                        : w * exp(-abs(ht - h0) / (0.03 * -h0 * pc.params.x * length(vec2(x, y)) + 2.0));
                }
            }
            const float lt = luma(ta.rgb);
            float sigmaT = valueSigma;
            if (symmetric) {
                const float tapVar = max(tb.r - lt * lt, 0.0) / (pc.size.z > 1.5 ? clamp(ta.a, 1.0, pc.size.z) : 1.0);
                sigmaT = pc.params.w * 0.5 * (ownSigma + sqrt(tapVar + boost)) + 1.0e-3;
            }
            w *= mix(exp(-abs(lt - l) / sigmaT), 1.0, fresh);   // (ptaaa-denoiser: the history fix)
            if (pc.guideSigma > 0.0 && !spec) {
                const float gt = guideInB ? tb.b : GuideShade(tapUv);
                if ((g0 >= 0.0) != (gt >= 0.0)) continue;
                if (g0 >= 0.0 && gt >= 0.0) w *= exp(-abs(gt - g0) / (pc.guideSigma * 0.5 * (gt + g0) + 1.0e-4));
            }
            sum += ta.rgb * w;
            moment += tb.r * w;
            weights += w;
        }
    }
    o_a = vec4((weights > 0.0 && !any(isnan(sum)) && !any(isinf(sum))) ? sum / weights : ca.rgb, ca.a);
    o_b = vec4((weights > 0.0 && !isnan(moment) && !isinf(moment)) ? moment / weights : cb.r, z, pc.guideSigma > 0.0 && !spec ? g0 : 0.0, 0.0);   // (b: 2026-11-13 B2, the guide for the next pass)
}
