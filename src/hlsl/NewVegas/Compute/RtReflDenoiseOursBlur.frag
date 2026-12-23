// UNOFFICIAL 2026-11-07 RT reflection denoiser, core 0 ("ours"), pass 3 of 4: the spatial blur (ReBLUR-style, written from the
// published design). Over the accumulated signal, 12 golden-angle taps (turned every frame) in a disc of the specular lobe's size on
// screen: (hit distance / (view z + hit distance)) x the lobe's angle (2 roughness^2) / the angle of a grid pixel, capped at
// params2.z, times params2.w + (1 - params2.w) x the hit's share (sharp where the reflected thing touches the surface), and shrunk as
// the history grows (x sqrt(4 / history length), at least 0.25: a settled history needs little blur). Weights: the surface's plane,
// normal and roughness, and the hit distance (a reflection of something else blurs no further).
// Inputs: t_in0 this frame's moments (x accumulated hit distance, y history length), t_in1 the accumulated signal, t_in2 this frame's guide.
// Outputs: 0 the blurred signal, 1 (x the radius in grid pixels, for the debug view).
// Compile: glslangValidator -V --target-env vulkan1.1 -o RtReflDenoiseOursBlur.spv RtReflDenoiseOursBlur.frag
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "RtReflDenoise.glsl"

layout(location = 0) out vec4 o_blurred;
layout(location = 1) out vec4 o_radius;

void main() {
    ivec2 px = ivec2(gl_FragCoord.xy);
    if (any(greaterThanEqual(px, ACTIVE_GRID))) {
        o_blurred = vec4(0.0); o_radius = vec4(0.0);
        return;
    }
    vec2 rectUv = (vec2(px) + 0.5) * pc.size.zw;
    vec4 centre = Fetch(t_in1, px);
    o_blurred = centre;
    o_radius = vec4(0.0);
    vec4 g = Fetch(t_in2, px);
    if (g.x == 0.0 || IsMirror(g.y) || centre.a < 0.0) return;
    vec4 m = Fetch(t_in0, px);
    float z = abs(g.x), r = g.y, hit = max(m.x, 0.0), n = max(m.y, 1.0);
    bool centerWeapon;
    StripRoughness(Fetch(t_ray, px).y, centerWeapon);
    vec3 normal = OctDecodeN(g.zw);
    vec3 point = PointAtSurface(rectUv, z, centerWeapon);
    float a = r * r;
    float pixelAngle = 2.0 * length(pc.right.xyz) * (pc.size.z / max(pc.rect.x, 1.0e-4));
    if (centerWeapon && pc.activeSize.w > 1.0e-3) pixelAngle /= pc.activeSize.w;
    float lobe = hit / (z + hit) * 2.0 * a / pixelAngle;
    float radius = min(lobe, pc.params2.z) * clamp(sqrt(4.0 / n), 0.25, 1.0);
    o_radius = vec4(radius, lobe, 0.0, 0.0);
    if (radius < 0.5) return;
    float rotation = 6.2831853 * fract(52.9829189 * fract(dot(vec2(px) + pc.params3.w * 5.588238, vec2(0.06711056, 0.00583715))));
    vec4 sum = centre;
    float weights = 1.0;
    float planeTolerance = 0.01 * z + 2.0;
    if (centerWeapon) planeTolerance = max(planeTolerance, max(z * 0.04, 0.5));
    const float kT[12] = float[12](
        0.20412415, 0.35355339, 0.45643546, 0.54006172, 0.61237244, 0.67700320,
        0.73598007, 0.79056942, 0.84162541, 0.88975652, 0.93541435, 0.97894501
    );
    const float kG[12] = float[12](
        0.92004441, 0.77880078, 0.65924063, 0.55803515, 0.47236655, 0.39984965,
        0.33846543, 0.28650480, 0.24252107, 0.20528966, 0.17377394, 0.14709647
    );
    for (int k = 0; k < 12; k++) {
        float ang = rotation + float(k) * 2.39996323;
        vec2 o = vec2(cos(ang), sin(ang)) * kT[k] * radius;
        ivec2 q = px + ivec2(round(o));
        if (q == px || any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, ACTIVE_GRID))) continue;
        vec4 gq = Fetch(t_in2, q);
        if (gq.x == 0.0) continue;
        float nd = dot(OctDecodeN(gq.zw), normal);
        if (nd <= 0.80) continue;
        bool tapWeapon;
        StripRoughness(Fetch(t_ray, q).y, tapWeapon);
        if (tapWeapon != centerWeapon) continue;
        vec3 pq = PointAtSurface((vec2(q) + 0.5) * pc.size.zw, abs(gq.x), tapWeapon);
        float plane = abs(dot(pq - point, normal)) / planeTolerance;
        if (plane >= 1.0) continue;
        nd *= nd; nd *= nd; nd *= nd; nd *= nd; nd *= nd; nd *= nd;   // nd^64
        float w = kG[k] * (1.0 - plane) * nd
                * exp(-abs(gq.y - r) / (0.05 + 0.2 * r))
                * exp(-abs(Fetch(t_in0, q).x - hit) / (0.3 * hit + 0.1 * z + 5.0));
        vec4 v = Fetch(t_in1, q);
        if (!Finite(v) || v.a < 0.0 || w <= 0.0) continue;
        sum += v * w; weights += w;
    }
    o_blurred = sum / weights;
}
