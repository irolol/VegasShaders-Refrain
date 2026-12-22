// UNOFFICIAL 2026-12-19 Puddles Traced Wet Bounce Light (half-resolution, technique 11):
// Multi-ray depth-occluded hemisphere + broad glossy wet-surface GI trace against the HDR lit scene,
// with live 3D world cubemap off-screen fill so neon signs, marquees and lamps above or beside the
// camera continuously bathe rain-wet streets, sidewalks and puddle rims in colored indirect light
// while robots, poles, curbs and NPCs cast real contact shadows.
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "Reflections.glsl"

// Compute per-pixel wetness & standing puddle mask (matching Reflections.glsl FilmWetness / PuddleStanding).
void PuddleWetMask(vec2 pixelUV, float depth, vec3 worldN, out float wetMask, out float standing, out float wetRough) {
    wetMask = 0.0;
    standing = 0.0;
    wetRough = 1.0;
    if (depth >= DrawDistance || depth >= farZ * 0.98 || IsWeapon(pixelUV)) return;
    float floorShare = saturate((worldN.z - 0.55) / 0.30);
    float wallShare = (1.0 - floorShare) * saturate(WetWalls) * 0.35;
    float surfaceMask = max(floorShare, wallShare);
    if (surfaceMask <= 0.005) return;

    if (FilmOn) {
        vec4 f = textureLod(sampler2D(t_film, POINT_S), pixelUV, 0.0);
        if (f.g <= 0.001) return;
        float gloss = saturate(saturate((f.r - floor(f.r)) / 0.99) * cb.film.w);
        standing = FilmStandingShare(f.g);
        wetRough = f.g;
        wetMask = saturate(max(gloss, standing)) * surfaceMask;
    } else {
        float open = RoofMaskOn > 0.5 ? OpenAbove(pixelUV, depth) : 1.0;
        if (open <= 0.005) return;
        standing = PuddleStanding(pixelUV, depth, worldN.z) * open;
        float rain = saturate(Wetness) * open;
        wetMask = saturate(max(rain, standing)) * surfaceMask;
        wetRough = mix(WetRoughness, cb.puddle2.z, standing);
    }
    wetMask *= 1.0 - smoothstep(0.65 * DrawDistance, DrawDistance, depth);
}

// Evaluate one depth-tested ray in view space; falls back smoothly to the 3D world cubemap when off-screen.
// Wave 3: precompute linear projective ray coordinates once per ray (replaces 156 ToScreen() calls with FMAs).
vec3 TraceWetBounceRay(vec3 startV, vec3 dirV, float maxDist, float stepJitter, float dayAtten) {
    float prevT = 0.0;
    float prevZ = startV.z;
    const int kSteps = 10;
    vec3 hitCol = vec3(0.0);
    float hitConf = 0.0;

    const vec2 pScale = vec2(cb.projectionTransform[0][0] * 0.5, -cb.projectionTransform[1][1] * 0.5) * cb.renderScale.xy;
    const vec2 uvBias = (vec2(0.5) - cb.depthJitter.xy) * cb.renderScale.xy;
    const vec2 sXY = startV.xy * pScale;
    const vec2 dXY = dirV.xy * pScale;
    const float invKSteps = 1.0 / float(kSteps);

    for (int s = 1; s <= kSteps; s++) {
        float u = (float(s) - 0.35 + 0.70 * stepJitter) * invKSteps;
        float t = maxDist * u * u + 8.0;
        float qz = startV.z + dirV.z * t;
        if (qz <= nearZ) break;
        vec2 quv = (sXY + dXY * t) / qz + uvBias;
        if (any(lessThanEqual(quv, vec2(0.0))) || any(greaterThanEqual(quv, cb.renderScale.xy))) {
            break;
        }
        float sceneZ = readDepthLod(quv);
        if (sceneZ < farZ * 0.98) {
            float behind = qz - sceneZ;
            float thick = max(abs(qz - prevZ), 26.0) * 1.65 + t * 0.05;
            if (behind > 0.0 && behind < thick) {
                float lo = prevT;
                float hi = t;
                for (int r = 0; r < 3; r++) {
                    float mid = 0.5 * (lo + hi);
                    float mz = startV.z + dirV.z * mid;
                    vec2 muv = (sXY + dXY * mid) / mz + uvBias;
                    if (mz > readDepthLod(muv)) hi = mid; else lo = mid;
                }
                float hitZ = startV.z + dirV.z * hi;
                vec2 hitUV = (sXY + dXY * hi) / hitZ + uvBias;
                if (!IsWeapon(hitUV) && readDepthLod(hitUV) < farZ * 0.98) {
                    vec3 c = linearize(textureLod(sampler2D(t_rendered, LINEAR_S), hitUV, 0.0).rgb);
                    // Preserve bright emissive neon hue while preventing single-pixel fireflies.
                    float lum = luma(c);
                    if (lum > 14.0) c *= 14.0 / lum;
                    // Distance attenuation: nearby marquees & neon pour strong light onto the street beneath.
                    float dn = hi / max(maxDist * 0.42, 60.0);
                    float atten = 1.0 / (1.0 + dn * dn);
                    // Chromatic/emissive lift + soft dark-ambient floor: dark neutral walls/concrete do not lift wet asphalt
                    // into grey haze, while bright lamps, marquees and saturated neon signs pour vivid colored bounce light.
                    float cMax = max(c.r, max(c.g, c.b));
                    float cMin = min(c.r, min(c.g, c.b));
                    float sat = (cMax - cMin) / max(cMax, 1.0e-4);
                    float emitGate = smoothstep(0.08, 0.36, cMax + sat * 0.22);
                    float chromaWeight = mix(dayAtten * 0.55, 1.35 + 0.75 * smoothstep(0.18, 0.85, cMax), smoothstep(0.18, 0.65, sat)) * emitGate;
                    vec2 edge = min(rectToScreen(hitUV), 1.0 - rectToScreen(hitUV));
                    hitConf = saturate(min(edge.x, edge.y) * 10.0);
                    hitCol = c * (atten * chromaWeight);
                }
                break;
            }
        }
        prevT = t;
        prevZ = qz;
    }

    // Seamless 3D world cubemap fallback for off-screen / missed rays (skip open sky to avoid double-counting WetSkyReflection).
    if (hitConf < 0.999 && CubeOn > 0.0) {
        vec3 worldDir = normalize(ViewToWorldDir(dirV));
        // Weight horizon/building directions strongly; fade out straight-up open sky so daytime overcast sky never washes out bounce.
        float buildingBand = 1.0 - smoothstep(0.28, 0.72, worldDir.z);
        if (buildingBand > 0.01) {
            vec4 env = EnvAlong(worldDir, 0.68);
            if (env.a > 0.01) {
                vec3 ec = env.rgb;
                float elum = luma(ec);
                if (elum > 8.0) ec *= 8.0 / elum;
                float cMax = max(ec.r, max(ec.g, ec.b));
                float cMin = min(ec.r, min(ec.g, ec.b));
                float sat = (cMax - cMin) / max(cMax, 1.0e-4);
                float emitGate = smoothstep(0.10, 0.40, cMax + sat * 0.20);
                float cw = mix(dayAtten * 0.40, 1.20 + 0.55 * smoothstep(0.15, 0.75, cMax), smoothstep(0.18, 0.65, sat)) * emitGate;
                hitCol = mix(ec * (env.a * buildingBand * 0.55 * cw), hitCol, hitConf);
            }
        }
    }
    return hitCol;
}

void main() {
    vec2 vpos = floor(gl_FragCoord.xy);
    vec2 uv = (vpos + 0.5) * LowTexel;
    if (any(greaterThanEqual(uv, cb.renderScale.xy))) { o_color = vec4(0.0); return; }
    vec2 pixelUV = uv - 0.5 * (LowTexel - cb.reciprocalResolution.xy);
    float depth = readDepthLod(pixelUV);
    if (depth >= farZ * 0.98 || depth >= DrawDistance || IsWeapon(pixelUV)) { o_color = vec4(0.0); return; }

    vec3 Ns = SmoothViewNormal(pixelUV);
    vec3 P = SurfacePosition(pixelUV, depth);
    vec3 V = normalize(P);
    if (dot(Ns, V) > 0.0) Ns = -Ns;
    vec3 worldN = normalize(ViewToWorldDir(Ns));

    float wetMask, standing, wetRough;
    PuddleWetMask(pixelUV, depth, worldN, wetMask, standing, wetRough);
    if (wetMask <= 0.01 || PuddleTracedBounce <= 0.001) { o_color = vec4(0.0); return; }

    // Build orthonormal tangent frame around smooth geometric normal Ns.
    vec3 T = normalize(abs(Ns.z) < 0.99 ? cross(Ns, vec3(0.0, 0.0, 1.0)) : cross(Ns, vec3(1.0, 0.0, 0.0)));
    vec3 B = cross(Ns, T);

    // Subtle per-pixel IGN rotation & jitter (spatial bilateral blur integrates across 9x9 half-res = ~972 rays).
    float ign0 = GradientNoise(vpos);
    float ign1 = GradientNoise(vpos + vec2(41.0, 19.0));
    float maxDist = clamp(PuddleBounceRadius, 200.0, 4000.0);
    // Keep daytime neutral concrete grounded while letting saturated neon & night lights sing.
    float dayAtten = mix(0.95, 0.35, smoothstep(0.08, 0.55, cb.sunAmount.x));
    vec3 startV = P + Ns * (1.2 + depth * 0.003);

    // 1) 8 stratified cosine-weighted hemisphere rays for wide indirect neon & wall bounce light.
    // Wave 3: precomputed (sinT, cosT) pairs + incremental 45-degree rotation recurrence (1 sin/cos vs 8).
    vec3 diffuseSum = vec3(0.0);
    const vec2 kElevSC[8] = vec2[8](
        vec2(0.32, 0.9474175), vec2(0.68, 0.7332121), vec2(0.44, 0.8979978), vec2(0.82, 0.5723635),
        vec2(0.38, 0.9249865), vec2(0.74, 0.6726069), vec2(0.54, 0.8416650), vec2(0.88, 0.4749737)
    );
    const float phi0 = ign0 * 0.78539816;
    float cPhi = cos(phi0), sPhi = sin(phi0);
    const float kInvSqrt2 = 0.70710678;
    for (int i = 0; i < 8; i++) {
        const float sinT = kElevSC[i].x;
        const float cosT = kElevSC[i].y;
        vec3 dirV = normalize((T * cPhi + B * sPhi) * sinT + Ns * cosT);
        float j = fract(ign1 + float(i) * 0.38196601);
        diffuseSum += TraceWetBounceRay(startV, dirV, maxDist, j, dayAtten) * cosT;
        const float nc = (cPhi - sPhi) * kInvSqrt2;
        const float ns = (cPhi + sPhi) * kInvSqrt2;
        cPhi = nc; sPhi = ns;
    }
    diffuseSum *= (1.0 / 4.2);

    // 2) 4 broad glossy-lobe rays clustered around stretched reflection direction R for lush wet-asphalt colored sheen.
    vec3 R = reflect(V, Ns);
    if (dot(R, Ns) < 0.04) R = normalize(R + Ns * (0.04 - dot(R, Ns)));
    // Align vertical stretch toward Ns so reflections stretch along the wet road toward the viewer.
    vec3 upInR = normalize(Ns - R * dot(Ns, R) + vec3(1.0e-4));
    vec3 sideInR = normalize(cross(R, upInR));

    vec3 glossySum = vec3(0.0);
    float spreadBase = mix(0.28, 0.14, standing);
    const vec2 kLobe[4] = vec2[4](
        vec2(-0.55, -0.35),
        vec2( 0.55, -0.35),
        vec2(-0.35,  0.65),
        vec2( 0.35,  0.65)
    );
    const float ang = (ign0 - 0.5) * 0.65;
    const float ca = cos(ang), sa = sin(ang);
    const vec3 sideScaled = sideInR * (spreadBase * 0.85);
    const vec3 upScaled = upInR * (spreadBase * 1.65);
    for (int i = 0; i < 4; i++) {
        vec2 o = vec2(kLobe[i].x * ca - kLobe[i].y * sa, kLobe[i].x * sa + kLobe[i].y * ca);
        // Anisotropic stretch: taller along upInR (vertical wet-road streak), tighter horizontally.
        vec3 dirV = normalize(R + sideScaled * o.x + upScaled * o.y);
        if (dot(dirV, Ns) < 0.02) dirV = normalize(dirV + Ns * (0.02 - dot(dirV, Ns)));
        float j = fract(ign1 + float(i + 8) * 0.38196601);
        glossySum += TraceWetBounceRay(startV, dirV, maxDist * 1.35, j, dayAtten);
    }
    glossySum *= 0.25;

    // Combine wide diffuse bounce + broad glossy wet sheen (puddles favor crisp reflection in Composite; soaked rims/asphalt take full bounce).
    float glossyShare = mix(0.85, 0.45, standing);
    vec3 totalBounce = diffuseSum * 1.35 + glossySum * glossyShare;
    o_color = vec4(max(totalBounce, vec3(0.0)), wetMask);
}
