// UNOFFICIAL 2026-12-21 StormLightning (experimental fork, Under Development):
// RDR2-inspired 3D volumetric storm lightning pass (core/StormLightning.h).
// Renders:
//   1) Volumetric cloud-deck plume & bolt-head scattering strictly masked to real VolumetricClouds opacity
//   2) True 3D fractal branched lightning bolts with GPU multi-octave micro-crackle organic displacement,
//      cloud-belly emergence feathering, hot HDR plasma core + electric blue-violet corona + depth occlusion behind ridges
//   3) Localized RDR2-style terrain illumination pools beneath strikes/plumes + physically attenuated directional flash
// Compile: glslang -V --target-env vulkan1.1 -o StormLightning.spv StormLightning.frag
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "Common.glsl"

layout(set = 1, binding = 0) uniform texture2D t_rendered;
layout(set = 1, binding = 1) uniform texture2D t_depth;
layout(set = 1, binding = 2) uniform texture2D t_normals;
layout(set = 1, binding = 3) uniform texture2D t_clouds;
layout(set = 1, binding = 4) uniform texture2D t_albedo;
layout(set = 1, binding = 5) uniform texture3D t_cloudShape;
layout(set = 1, binding = 6) uniform texture3D t_cloudDetail;
layout(set = 1, binding = 7) uniform texture2D t_wetFilm;

struct GpuEvent {
    vec4 originRel; // xyz camera-relative cloud origin (world units), w cloudGlowIntensity
    vec4 targetRel; // xyz camera-relative ground target (world units), w groundPoolIntensity
    vec4 params;    // x trunkIntensity, y branchIntensity, z leaderProgress, w worldFlashIntensity
    vec4 radii;     // x cloudGlowRadius, y groundPoolRadius, z boltThicknessScale, w hazeFactor
    vec4 meta;      // x segStart, y segCount, z kind (1 strike, 2 plume), w seed
};

struct GpuSegment {
    vec4 aRel; // xyz camera-relative A, w thickness
    vec4 bRel; // xyz camera-relative B, w tOrder (+10.0 if branch)
};

layout(set = 2, binding = 0, std140) uniform Constants {
    mat4 projectionTransform;
    mat4 viewTransform;
    vec4 cameraData;           // x nearZ, y farZ
    vec4 cameraPosition;       // xyz world cam pos, w time
    vec4 reciprocalResolution;
    vec4 renderScale;          // xy scale, zw 1/scale
    vec4 cloudHistoryScale;    // xy scale, zw jitter offset
    vec4 cloudShape;           // x base (m), y thickness (m), z coverage, w density
    vec4 cloudNoise;           // x shapeTile (m), y detailTile (m), z erosion, w weatherTile (m)
    vec4 cloudWind;            // xy wind offset (m), z detail drift (m), w type bias
    vec4 colorParams;          // rgb plasma tint, w boltBrightness
    vec4 lightParams;          // x cloudGlowStr, y groundPoolStr, z worldFlashStr, w boltThickness
    vec4 countParams;          // x eventCount, y totalSegments, z cloudsValid, w albedoValid
    vec4 adaptParams;          // xyz unit world dir toward last bright strike, w postEyeDip (0..0.62)
    GpuEvent events[4];
    GpuSegment segments[160];
} cb;

layout(push_constant) uniform Push {
    uint linearSampler;
    uint pointSampler;
    uint wrapSampler;
    uint flags; // bit 0: hasClouds, bit 1: hasAlbedo, bit 2: hasCloudVolumes
} pc;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 o_color;

#define LINEAR_S NVR_SAMPLER(pc.linearSampler)
#define POINT_S  NVR_SAMPLER(pc.pointSampler)
#define WRAP_S   NVR_SAMPLER(pc.wrapSampler)

const float kEarthRadius = 6371000.0;
const float kMetresPerUnit = 1.0 / 70.0;

float ShellDistance(float dz, float above) {
    return kEarthRadius * (-dz + sqrt(dz * dz + 2.0 * above / kEarthRadius));
}

vec3 toWorld(vec2 screenUv) {
    vec3 fwd = vec3(cb.viewTransform[0][2], cb.viewTransform[1][2], cb.viewTransform[2][2]);
    vec3 rgt = vec3(cb.viewTransform[0][0], cb.viewTransform[1][0], cb.viewTransform[2][0]);
    vec3 upv = vec3(cb.viewTransform[0][1], cb.viewTransform[1][1], cb.viewTransform[2][1]);
    vec3 v = fwd;
    v += (1.0 / cb.projectionTransform[0][0] * (2.0 * screenUv.x - 1.0)) * rgt;
    v += (-1.0 / cb.projectionTransform[1][1] * (2.0 * screenUv.y - 1.0)) * upv;
    return v;
}

// Removed synthetic 2D cloud swirl noise: real VolumetricClouds radiance & transmittance provide 100% of the cloud detail,
// giving tight, flat, horizontal RDR2-style cloud-deck illumination with zero fake swirls, zero cones, and zero grid lines.

// Lightweight deterministic hash per event seed (for unique asymmetric multi-lobe cloud discharge geometry — never used per-pixel!)
float hash11(float x) {
    x = fract(x * 0.1031);
    x *= x + 33.33;
    x *= x + x;
    return fract(x);
}

// 1D jagged crackle displacement (continuous across segment interior, zeroed smoothly at endpoints via sin(u*pi)
// so macro polyline joints stay 100% seamless while every straight segment turns into crisp organic RDR2 lightning).
float crackle1D(float s) {
    float n1 = sin(s * 1.0) * 0.52;
    float n2 = sin(s * 2.37 + 1.7) * 0.28;
    float n3 = sin(s * 5.41 + 3.1) * 0.14;
    float n4 = sin(s * 11.8 + 0.9) * 0.06;
    return n1 + n2 + n3 + n4;
}

// Closest point on 3D segment A->B with GPU organic micro-crackle perpendicular displacement.
vec3 RaySegmentCrackle(vec3 D, vec3 A, vec3 B, float seed, float segId, out vec3 outSegPt) {
    vec3 S = B - A;
    float ss = max(dot(S, S), 1.0e-4);
    float ds = dot(D, S);
    float da = dot(D, A);
    float sa = dot(S, A);
    float denom = max(ss - ds * ds, 1.0e-5);
    float u = clamp((da * ds - sa) / denom, 0.0, 1.0);
    outSegPt = A + S * u;
    float t = dot(outSegPt, D);
    if (t <= 1.0) {
        return vec3(10.0, -1.0, u);
    }

    // Organic perpendicular crackle offset in the view-facing plane around the segment
    float segLen = sqrt(ss);
    vec3 segDir = S / max(segLen, 1.0);
    vec3 side = cross(segDir, D);
    float sideLen = length(side);
    vec3 diff = outSegPt - D * t;
    if (sideLen > 1.0e-3) {
        side /= sideLen;
        float env = sin(u * 3.14159265); // exact 0 at u=0 and u=1 -> zero breaks at segment vertices
        float phase = (segId * 7.13 + u * 6.2831853 * 1.65) + seed * 3.7;
        float kink = crackle1D(phase) * env * segLen * 0.145;
        diff += side * kink;
    }
    float ang = length(diff) / t;
    return vec3(ang, t, u);
}

void main() {
    vec2 scale = cb.renderScale.x > 0.0 ? cb.renderScale.xy : vec2(1.0);
    vec2 ruv = uv * scale;
    vec4 sceneColor = textureLod(sampler2D(t_rendered, POINT_S), ruv, 0.0);
    vec3 linScene = linearize(max(sceneColor.rgb, vec3(0.0)));

    int eventCount = int(cb.countParams.x + 0.5);
    float postEyeDip = clamp(cb.adaptParams.w, 0.0, 0.96);
    bool isPostPass = (pc.flags & 8u) != 0u;
    bool hasMaterial = (pc.flags & 16u) != 0u;
    if (!isPostPass && eventCount <= 0) {
        o_color = sceneColor;
        return;
    }
    if (isPostPass && eventCount <= 0 && postEyeDip <= 0.002) {
        o_color = sceneColor;
        return;
    }

    float farZ = max(cb.cameraData.y, 1000.0);
    float depth = textureLod(sampler2D(t_depth, POINT_S), ruv, 0.0).x * farZ;
    bool isSky = depth >= farZ * 0.996;

    vec3 eyeRay = toWorld(uv);
    float eyeLen = length(eyeRay);
    vec3 D = eyeRay / max(eyeLen, 1.0e-5);
    vec3 camFwdW = normalize(vec3(cb.viewTransform[0][2], cb.viewTransform[1][2], cb.viewTransform[2][2]));

    float pixelAng = (2.0 / max(cb.projectionTransform[0][0], 0.1)) * cb.reciprocalResolution.x * cb.renderScale.z;

    vec3 plasmaTint = max(cb.colorParams.rgb, vec3(0.15));
    // Richer electric blue-violet outer corona vs blazing white-blue core (matching RDR2 Stills 1, 3, 5, 6)
    vec3 coronaTint = plasmaTint * vec3(0.76, 0.86, 1.12);
    vec3 coreWhite = mix(vec3(1.0), plasmaTint, 0.12);
    float boltBright = cb.colorParams.w;
    float cloudGlowStr = cb.lightParams.x;
    float groundPoolStr = cb.lightParams.y;
    float worldFlashStr = cb.lightParams.z;
    float thicknessMul = cb.lightParams.w;

    bool hasClouds = (pc.flags & 1u) != 0u;
    bool hasAlbedo = (pc.flags & 2u) != 0u;

    // =========================================================================
    // PASS 1 (Step 17): Sky dome illumination + 3D clouds + 3D lightning bolts
    // =========================================================================
    if (!isPostPass) {

    // Sample real VolumetricClouds transmittance + radiance directly (no heavy blur, no fake swirls!)
    // Local luminance ratio extracts the real 3D volumetric cloud billows & crevices at any time of day.
    float cloudOpacity = 0.72;
    float cloudScatterMask = 1.0;
    if (isSky && hasClouds) {
        vec2 cloudUv = clamp(uv + cb.cloudHistoryScale.zw, vec2(0.001), vec2(0.999));
        vec4 cTap = textureLod(sampler2D(t_clouds, LINEAR_S), cloudUv, 0.0);
        cloudOpacity = saturate(1.0 - cTap.a);

        // Local cloud structure from real VolumetricClouds radiance (exposure-independent ratio)
        vec2 dUv = cb.reciprocalResolution.xy * 18.0;
        vec4 cL = textureLod(sampler2D(t_clouds, LINEAR_S), clamp(cloudUv + vec2(-dUv.x, 0.0), vec2(0.001), vec2(0.999)), 0.0);
        vec4 cR = textureLod(sampler2D(t_clouds, LINEAR_S), clamp(cloudUv + vec2( dUv.x, 0.0), vec2(0.001), vec2(0.999)), 0.0);
        vec4 cU = textureLod(sampler2D(t_clouds, LINEAR_S), clamp(cloudUv + vec2(0.0, -dUv.y), vec2(0.001), vec2(0.999)), 0.0);
        vec4 cD = textureLod(sampler2D(t_clouds, LINEAR_S), clamp(cloudUv + vec2(0.0,  dUv.y), vec2(0.001), vec2(0.999)), 0.0);

        float lC = dot(max(cTap.rgb, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722));
        float lAvg = 0.25 * (
            dot(max(cL.rgb, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722)) +
            dot(max(cR.rgb, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722)) +
            dot(max(cU.rgb, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722)) +
            dot(max(cD.rgb, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722))
        );
        // Gently emphasize real cloud billow highlights and keep thick dark cloud undersides sculptural
        float realStructure = (lAvg > 1.0e-5) ? clamp(lC / lAvg, 0.62, 1.42) : 1.0;
        float bodyMask = smoothstep(0.05, 0.42, cloudOpacity);
        float rimRelief = mix(1.18, 0.80, smoothstep(0.68, 0.99, cloudOpacity));
        cloudScatterMask = bodyMask * rimRelief * realStructure;
    }

    // 1) True 3D VolumetricClouds Lightning Scattering (using VolumetricClouds' actual 3D Perlin-Worley cloud volumes!)
    // Zero UFO ovals, zero fake noise swirls, zero cones, zero grid lines — authentic backlit RDR2 cumulus clouds!
    vec3 cloudAdd = vec3(0.0);
    vec3 skySweepAdd = vec3(0.0);
    if (isSky && (cloudGlowStr > 0.001 || worldFlashStr > 0.001)) {
        bool hasVol = (pc.flags & 4u) != 0u;
        vec3 camM = cb.cameraPosition.xyz * kMetresPerUnit;
        float baseM = max(cb.cloudShape.x, 300.0);
        float thickM = max(cb.cloudShape.y, 400.0);
        float baseAboveM = max(baseM - camM.z, 80.0);
        float shapeTile = max(cb.cloudNoise.x, 1000.0);
        float detailTile = max(cb.cloudNoise.y, 300.0);
        vec3 windM = vec3(cb.cloudWind.xy, 0.0);

        // Precompute this sky ray's real 3D entry point into the VolumetricClouds shell (shared across all events)
        // Use smooth macro-cumulus mip levels of TESR_CloudShape (no high-frequency detail stipple/grain!)
        float tBaseM = (D.z > 0.015) ? ShellDistance(D.z, baseAboveM) : 0.0;
        vec3 pBaseM = camM + D * tBaseM + windM;
        float baseMacro = 0.55;
        float basePuff  = 0.55;
        if (hasVol && D.z > 0.015) {
            baseMacro = textureLod(sampler3D(t_cloudShape, WRAP_S), pBaseM / (shapeTile * 0.85), 0.7).r;
            basePuff  = textureLod(sampler3D(t_cloudShape, WRAP_S), (pBaseM + vec3(0.0, 0.0, thickM * 0.14)) / (shapeTile * 0.38), 1.0).r;
        }

        for (int e = 0; e < eventCount; ++e) {
            float cInt = cb.events[e].originRel.w;
            if (cInt <= 0.001) continue;
            vec3 org = cb.events[e].originRel.xyz;
            float orgLen = length(org);
            vec3 orgDir = org / max(orgLen, 1.0);
            float cosAng = dot(D, orgDir);
            if (cosAng < -0.1) continue;

            float glowRad = max(cb.events[e].radii.x, 4000.0);
            float haze = cb.events[e].radii.w;
            float isPlume = step(1.5, cb.events[e].meta.z);
            float seed = cb.events[e].meta.w;

            // Smooth C-infinity tangent-space frame around orgDir (zero cones, zero seams)
            vec3 tRight = cross(orgDir, vec3(0.0, 0.0, 1.0));
            float trLen = length(tRight);
            tRight = (trLen > 1.0e-3) ? (tRight / trLen) : vec3(1.0, 0.0, 0.0);
            vec3 tUp = cross(tRight, orgDir);

            float ang = acos(clamp(cosAng, -1.0, 1.0));
            vec3 dTan = D - orgDir * cosAng;
            float dTanLen = length(dTan);
            float angScale = (dTanLen > 1.0e-4) ? (ang / dTanLen) : 1.0;
            vec2 angXY = vec2(dot(dTan, tRight), dot(dTan, tUp)) * angScale;

            // Per-event randomized tilt & aspect so no two strikes or plumes ever share the same oval stamp!
            float tilt = (hash11(seed * 1.13 + 0.7) - 0.5) * 0.42; // +/- 12 deg natural cloud-deck slope
            float ct = cos(tilt), st = sin(tilt);
            vec2 rotXY = vec2(ct * angXY.x - st * angXY.y, st * angXY.x + ct * angXY.y);

            float rawAng = (glowRad / max(orgLen, 1.0)) * mix(0.15, 0.22, isPlume);
            float radY = clamp(rawAng, mix(0.013, 0.022, isPlume), mix(0.038, 0.052, isPlume));
            float aspectJitter = mix(0.72, 1.38, hash11(seed * 2.41 + 3.1));
            float horizStretch = mix(2.95, 1.55, smoothstep(0.10, 0.72, orgDir.z)) * aspectJitter;
            vec2 qBase = vec2(rotXY.x / (radY * horizStretch), rotXY.y / radY);
            float rBase = length(qBase);

            float atten = 1.0 - haze * 0.34;

            // (a) Multi-lobe asymmetric intra-cloud discharge cluster sculpted by smooth real 3D VolumetricClouds!
            // Real lightning crawls horizontally through multiple irregular cloud pockets — never a single identical oval.
            if (rBase < 6.2 && (!hasClouds || cloudScatterMask > 0.002)) {
                // Smooth real 3D cumulus cloud shadowing (zero high-freq stipple, organic dark cloud bands cutting across glow!)
                float volTrans = 1.0;
                float volBillow = 1.0;
                if (hasVol && D.z > 0.015) {
                    vec3 orgM = camM + org * kMetresPerUnit + windM + vec3(0.0, 0.0, thickM * 0.14);
                    vec3 sPt1 = mix(pBaseM, orgM, 0.24);
                    vec3 sPt2 = mix(pBaseM, orgM, 0.54);
                    float d1 = textureLod(sampler3D(t_cloudShape, WRAP_S), sPt1 / (shapeTile * 0.75), 0.7).r;
                    float d2 = textureLod(sampler3D(t_cloudShape, WRAP_S), sPt2 / (shapeTile * 0.55), 0.9).r;

                    float localMass = saturate(baseMacro * 0.55 + basePuff * 0.45);
                    float occMass   = saturate(d1 * 0.55 + d2 * 0.45);
                    float shadowWeight = mix(1.2, 4.8, smoothstep(0.05, 1.20, rBase));
                    volTrans  = exp(-occMass * occMass * shadowWeight);
                    // Crisp smooth real-cloud billow contrast (no noise, just macro cloud banks carving irregular silhouettes!)
                    volBillow = mix(0.18, 1.65, smoothstep(0.30, 0.72, localMass));
                }

                // Build 3 strongly asymmetric intra-cloud sub-pockets from this event's unique seed:
                // creates genuinely distinct cloud silhouettes every strike (swept shelf, twin bloom, off-center anvil, streak)
                float sideSign = (hash11(seed * 3.17 + 1.9) < 0.5) ? -1.0 : 1.0;
                float styleRoll = hash11(seed * 16.7 + 0.3); // varies overall silhouette character per event
                vec2 off1 = vec2(sideSign * mix(0.55, 1.45, hash11(seed * 4.71 + 2.3)),
                                 (hash11(seed * 5.23 + 0.4) - 0.38) * 0.75);
                vec2 sc1  = vec2(mix(0.75, 1.55, hash11(seed * 6.13 + 5.1)),
                                 mix(0.45, 1.10, hash11(seed * 7.31 + 1.2)));

                vec2 off2 = vec2(-sideSign * mix(0.45, 1.35, hash11(seed * 8.19 + 4.7)),
                                 (hash11(seed * 9.41 + 6.3) - 0.52) * 0.85);
                vec2 sc2  = vec2(mix(0.60, 1.35, hash11(seed * 10.7 + 2.9)),
                                 mix(0.42, 1.00, hash11(seed * 11.3 + 8.4)));

                vec2 off3 = vec2(sideSign * mix(1.15, 2.35, hash11(seed * 12.9 + 3.7)),
                                 (hash11(seed * 13.7 + 1.5) - 0.45) * 0.65);
                vec2 sc3  = vec2(mix(0.95, 1.80, hash11(seed * 14.3 + 7.2)),
                                 mix(0.38, 0.80, hash11(seed * 15.1 + 4.1)));

                // Subtle sheet-lightning travel pulse across sub-pockets on standalone plumes
                float ripple1 = (isPlume > 0.5) ? (0.62 + 0.38 * sin(cb.cameraPosition.w * 11.0 + seed * 2.1)) : 1.0;
                float ripple2 = (isPlume > 0.5) ? (0.62 + 0.38 * sin(cb.cameraPosition.w * 11.0 + seed * 2.1 + 2.0)) : 1.0;

                float r1 = length((qBase - off1) / sc1);
                float r2 = length((qBase - off2) / sc2);
                float r3 = length((qBase - off3) / sc3);

                float win = 1.0 - smoothstep(3.0, 6.2, rBase);
                // Asymmetric bright cloud breakthrough: tight bolt exit core + distinct secondary lit cloud pocket
                float w1 = mix(0.45, 0.92, styleRoll);
                float w2 = mix(0.75, 0.25, styleRoll);
                float headHot = (1.0 / (1.0 + rBase * rBase * mix(18.0, 6.0, isPlume))) * exp(-rBase * rBase * mix(2.4, 0.75, isPlume))
                              * mix(0.40, 1.15, volTrans);
                headHot += (1.0 / (1.0 + r1 * r1 * mix(8.5, 3.8, isPlume))) * exp(-r1 * r1 * 0.85)
                         * mix(0.42, 0.85, isPlume) * w1 * ripple1 * volTrans;
                headHot += (1.0 / (1.0 + r2 * r2 * mix(10.0, 4.5, isPlume))) * exp(-r2 * r2 * 1.05)
                         * mix(0.26, 0.60, isPlume) * w2 * ripple2 * volTrans;

                // Asymmetric multi-pocket cloud scatter sculpted by real 3D VolumetricClouds
                float lobe0 = (1.0 / (1.0 + rBase * rBase * mix(1.65, 1.15, isPlume))) * 0.48;
                float lobe1 = (1.0 / (1.0 + r1 * r1 * 1.15)) * (0.88 * w1) * ripple1;
                float lobe2 = (1.0 / (1.0 + r2 * r2 * 1.30)) * (0.72 * w2) * ripple2;
                float lobe3 = (1.0 / (1.0 + r3 * r3 * 1.25)) * 0.45 * ripple1;
                float wideScatter = (lobe0 + lobe1 + lobe2 + lobe3) * 0.62 * win * volTrans * volBillow;

                float mask = hasClouds ? cloudScatterMask : 0.75;
                vec3 headCol = mix(plasmaTint, vec3(1.0), 0.80) * (headHot * mix(1.70, 0.64, isPlume));
                vec3 haloCol = mix(coronaTint, vec3(0.84, 0.90, 1.0), 0.26) * (wideScatter * mix(0.95, 0.80, isPlume));
                cloudAdd += (headCol + haloCol) * (cInt * cloudGlowStr * mask * atten);
            }

            // (b) Full-sky cool blue-white atmospheric illumination during bright strikes (matching real-life storm flashes:
            // illuminates both non-clouded sky AND broad overcast clouds in luminous blue-white, strongest toward the source!)
            {
                vec3 midSrc = (isPlume > 0.5) ? org : mix(org, cb.events[e].targetRel.xyz, 0.30);
                vec3 midDir = normalize(midSrc);
                float cosMid = clamp(dot(D, midDir), -1.0, 1.0);
                float skyAng = acos(cosMid);
                float skySpread = mix(1.05, 0.48, haze);
                float skyHalo = exp(-skyAng * skyAng / (skySpread * skySpread * 0.65)) * 0.62
                              + exp(-skyAng / (skySpread * 1.45)) * 0.38;
                float nearBoost = mix(1.0, 0.28, haze);
                float boltAirBoost = (isPlume > 0.5) ? 0.55 : 1.0;

                // Clear-skybox Rayleigh/Mie scatter around nearby strikes
                float clearShare = hasClouds ? (1.0 - smoothstep(0.05, 0.50, cloudOpacity)) : 0.4;
                vec3 atmTint = mix(vec3(0.34, 0.48, 0.88), coronaTint, 0.45);
                cloudAdd += atmTint * (skyHalo * clearShare * nearBoost * boltAirBoost * cInt * cloudGlowStr * 0.14);

                // Broad luminous pale blue-white whole-sky & cloud-deck flash sweep on return strokes
                // (matches real-life storm lightning lighting up the entire sky dome & clouds in luminous blue-white,
                // strongest toward the strike source, sculpted by real 3D clouds, and reflected in puddles below!)
                float strokeDrive = max(cb.events[e].params.x, cInt * 0.38);
                float skyDistAtten = mix(1.0, 0.26, haze);
                float skyFlashDrive = strokeDrive * skyDistAtten * worldFlashStr * mix(1.0, 0.52, isPlume);
                if (skyFlashDrive > 0.005) {
                    float dirSweep = 0.16 + 0.84 * pow(0.5 + 0.5 * cosMid, 1.65);
                    // Smooth atmospheric glow all the way down to the horizon silhouette (no dark band above mountains!)
                    float elevSoft = 0.38 + 0.62 * smoothstep(-0.01, 0.09, D.z);
                    float volSculpt = 1.0;
                    if (hasVol && D.z > 0.015) {
                        float mCloud = saturate(baseMacro * 0.60 + basePuff * 0.40);
                        volSculpt = mix(0.46, 1.48, smoothstep(0.20, 0.78, mCloud));
                    }
                    float cloudCatch = hasClouds
                        ? mix(0.50, 1.18 * volSculpt, smoothstep(0.04, 0.55, cloudOpacity))
                        : 0.76;
                    vec3 skyFlashCol = mix(vec3(0.50, 0.64, 1.0), mix(plasmaTint, vec3(0.86, 0.92, 1.0), 0.35), 0.45);
                    skySweepAdd += skyFlashCol * (skyFlashDrive * dirSweep * elevSoft * cloudCatch * 0.32);
                }
            }
        }
        // Soft-compress stacked multi-strike sky sweeps so triple volleys stay richly sculptural without washing out flat
        cloudAdd += skySweepAdd / (vec3(1.0) + skySweepAdd * 1.15);
    }

    // 2) 3D Fractal + GPU Micro-Crackled Lightning Bolts (depth occluded behind ridges & feathered into cloud bellies)
    vec3 boltAdd = vec3(0.0);
    if (boltBright > 0.001) {
        for (int e = 0; e < eventCount; ++e) {
            float trunkI = cb.events[e].params.x;
            float branchI = cb.events[e].params.y;
            if (trunkI <= 0.001 && branchI <= 0.001) continue;

            int segStart = int(cb.events[e].meta.x + 0.5);
            int segCount = int(cb.events[e].meta.y + 0.5);
            if (segCount <= 0) continue;

            vec3 midPt = 0.5 * (cb.events[e].originRel.xyz + cb.events[e].targetRel.xyz);
            float midLen = max(length(midPt), 1.0);
            float spanAng = (length(cb.events[e].originRel.xyz - cb.events[e].targetRel.xyz) * 0.75) / midLen + 0.14;
            float angToMid = acos(clamp(dot(D, midPt / midLen), -1.0, 1.0));
            if (angToMid > spanAng) continue;

            float leaderP = cb.events[e].params.z;
            float boltScale = cb.events[e].radii.z * thicknessMul;
            float haze = cb.events[e].radii.w;
            float seed = cb.events[e].meta.w;

            float bestCore = 0.0;
            float coronaSum = 0.0;
            float wideGlow = 0.0;

            for (int s = 0; s < segCount; ++s) {
                int idx = segStart + s;
                if (idx >= 160) break;
                vec4 aRel = cb.segments[idx].aRel;
                vec4 bRel = cb.segments[idx].bRel;

                bool isBranch = bRel.w >= 5.0;
                float tOrder = isBranch ? (bRel.w - 10.0) : bRel.w;
                float segInt = isBranch ? branchI : trunkI;
                if (segInt <= 0.001) continue;

                if (tOrder > leaderP + 0.07) continue;
                float leaderGate = 1.0 - smoothstep(leaderP - 0.02, leaderP + 0.06, tOrder);
                float tipBoost = (leaderP < 0.98 && !isBranch) ? (1.0 + 0.85 * exp(-abs(tOrder - leaderP) * 28.0)) : 1.0;

                vec3 segPt;
                vec3 res = RaySegmentCrackle(D, aRel.xyz, bRel.xyz, seed, float(s), segPt);
                float ang = res.x;
                float rayDist = res.y;
                float segU = res.z;
                if (rayDist <= 0.0 || ang > 0.15) continue;

                // Softly feather the top 10% of the trunk so it emerges organically from INSIDE the glowing volumetric cloud belly
                float approxT = max(0.0, tOrder - (1.0 - segU) * 0.0625);
                float cloudEmerge = isBranch ? 1.0 : smoothstep(0.0, 0.10, approxT);
                // When looking at the upper cloud-tucked portion through thick clouds, diffuse the core slightly into cloud scatter
                float inCloudSoften = (isSky && hasClouds && approxT < 0.22)
                    ? mix(1.0, 1.0 - 0.45 * smoothstep(0.45, 0.92, cloudOpacity), 1.0 - smoothstep(0.04, 0.22, approxT))
                    : 1.0;

                float boltViewZ = dot(segPt, camFwdW);
                float vis = 1.0;
                if (!isSky) {
                    // Strict depth occlusion against mountains, hills, and buildings (no farZ pull-forward clamp!)
                    float margin = max(depth * 0.008, 90.0);
                    vis = 1.0 - smoothstep(depth - margin, depth, boltViewZ);
                }

                float baseW = mix(0.00046, 0.00118, 1.0 - haze) * aRel.w * boltScale;
                float coreW = max(baseW, pixelAng * (isBranch ? 0.65 : 0.88));

                float rCore = ang / coreW;
                float core = exp(-rCore * rCore * 1.65) * segInt * leaderGate * tipBoost * vis * cloudEmerge * inCloudSoften;

                float rCor = ang / (coreW * 4.2);
                float cor = (1.0 / (1.0 + rCor * rCor * 1.45)) * 0.42 * segInt * leaderGate * vis * mix(0.5, 1.0, cloudEmerge);

                float rWide = ang / (coreW * 22.0);
                // Strictly respect terrain occlusion (0.0 behind mountains — never bleed ghost trails through solid hills!)
                float wGlow = exp(-rWide * 1.65) * 0.068 * segInt * leaderGate * vis * (isBranch ? 0.32 : 1.0);

                bestCore = max(bestCore, core);
                coronaSum += cor;
                wideGlow += wGlow;
            }

            coronaSum = min(coronaSum, 1.55);
            wideGlow = min(wideGlow, 0.78);

            float hazeCoreAtten = mix(1.0, 0.44, haze);
            float hazeGlowAtten = mix(1.0, 0.60, haze);
            vec3 evCol = coreWhite * (bestCore * 14.0 * hazeCoreAtten)
                       + coronaTint * (coronaSum * 3.1 * hazeGlowAtten + wideGlow * 1.20 * hazeGlowAtten);
            boltAdd += evCol * boltBright;
        }
    }

    vec3 outLin = linScene + cloudAdd + boltAdd;
    o_color = vec4(delinearize(max(outLin, vec3(0.0))), sceneColor.a);
    return;
    }

    // =========================================================================
    // PASS 2 (Step 38.5 — AFTER Shadows, AO, Puddles/Wetness, Traced Reflections, VolumetricFog; BEFORE Bloom):
    //   1) Full hemispheric sky-dome bounce light on the entire world in lockstep with the lit sky
    //   2) Directional strike key light + localized RDR2 ground illumination pool
    //   3) Wet/puddle/glossy Fresnel specular reflection of the lit sky dome + elongated bolt reflection streak
    //   4) Luminous periwinkle-blue atmospheric aerial haze wrapping distant hills/trees/structures
    //   5) Authentic HDR post-flash camera/eye auto-exposure dip (blackens dark sky & unlit world for ~0.25s
    //      while preserving bright lights, traced reflections bouncing on wet surfaces, moonlight highlights,
    //      and the thin fading lightning bolt filament!)
    // =========================================================================
    vec3 worldAdd = vec3(0.0);
    if (!isSky && eventCount > 0 && (groundPoolStr > 0.001 || worldFlashStr > 0.001)) {
        vec3 P_w = eyeRay * depth;
        vec3 nView = textureLod(sampler2D(t_normals, POINT_S), ruv, 0.0).xyz * 2.0 - 1.0;
        vec3 N_w = normalize(nView * mat3(cb.viewTransform));

        vec3 surfAlb = vec3(0.24, 0.24, 0.20);
        if (hasAlbedo) {
            vec4 alb4 = textureLod(sampler2D(t_albedo, POINT_S), ruv, 0.0);
            if (alb4.a > 0.5) {
                surfAlb = clamp(alb4.rgb, vec3(0.03), vec3(0.82));
            }
            else {
                float scMax = max(linScene.r, max(linScene.g, linScene.b));
                vec3 scHue = scMax > 1.0e-4 ? (linScene / scMax) : vec3(0.95, 0.98, 0.88);
                surfAlb = mix(vec3(0.24, 0.24, 0.20), scHue * 0.34, smoothstep(0.003, 0.04, scMax));
            }
        }
        else {
            float scMax = max(linScene.r, max(linScene.g, linScene.b));
            vec3 scHue = scMax > 1.0e-4 ? (linScene / scMax) : vec3(0.95, 0.98, 0.88);
            surfAlb = mix(vec3(0.24, 0.24, 0.20), scHue * 0.34, smoothstep(0.003, 0.04, scMax));
        }

        // Decode true per-pixel surface class, PBR roughness, metalness, water plane, and real standing puddles:
        // Never blanket rough dirt/sand/grass terrain with fake wet gloss — only real water, real standing puddles
        // (from DeferredWetness::FilmTexture), smooth wet PBR concrete/asphalt roads, and smooth metal reflect crisply!
        const bool hasWetFilm = (pc.flags & 32u) != 0u;
        float matRough = 0.88;
        float matMetal = 0.0;
        bool isLand = false;
        bool isMatteOrganic = false;
        if (hasMaterial) {
            vec4 matSample = textureLod(sampler2D(t_clouds, POINT_S), ruv, 0.0);
            if (matSample.r > 0.5) {
                float c = floor(matSample.r + 0.01);
                float specBit = (c >= 15.5) ? 1.0 : 0.0;
                float model = c - 16.0 * specBit;
                isLand = abs(model - 4.0) < 0.5;
                isMatteOrganic = (abs(model - 3.0) < 0.5) || (model > 4.5 && model < 10.5); // cloth, plants, skin, grass, hair, eyes, unlit
                if (isLand || isMatteOrganic) {
                    matRough = 0.92;
                    matMetal = 0.0;
                } else {
                    matMetal = clamp(fract(matSample.r) / 0.49, 0.0, 1.0);
                    float decodedRough = 0.85;
                    if (matSample.b >= 0.0 && matSample.b <= 1.05) {
                        decodedRough = clamp(matSample.b, 0.04, 1.0);
                    } else if (matSample.b <= -1.9 && matSample.b >= -3.1) {
                        decodedRough = clamp(-2.0 - matSample.b, 0.04, 1.0);
                    }
                    // Non-specular, non-metal diffuse solids remain matte; PBR roads/concrete/painted/metal keep real roughness
                    matRough = (specBit > 0.5 || matMetal > 0.02) ? decodedRough : max(decodedRough, 0.78);
                }
            }
        }

        // Detect actual water planes via world Z vs TESR_WaterSettings.x
        float waterZ = cb.cameraData.z;
        bool isWaterPlane = (waterZ > -1.0e8) && (N_w.z > 0.75) && (abs(cb.cameraPosition.z + P_w.z - waterZ) < max(4.0, depth * 0.003));

        // Sample real per-pixel wetness & standing puddles from DeferredWetness::FilmTexture (slot 7)
        float filmGloss = 0.0;
        float filmRough = 1.0;
        float standingPuddle = 0.0;
        if (hasWetFilm) {
            vec4 wf = textureLod(sampler2D(t_wetFilm, POINT_S), ruv, 0.0);
            if (wf.g > 0.001) {
                filmGloss = clamp(fract(wf.r) / 0.99, 0.0, 1.0);
                filmRough = clamp(wf.g, 0.015, 1.0);
                // Standing water puddles have flattened low roughness (~0.02..0.10); damp dirt stays rough
                standingPuddle = (1.0 - smoothstep(0.03, 0.14, filmRough)) * filmGloss;
            }
        }

        float rainWet = clamp(cb.cameraData.w, 0.0, 1.0);
        float worldMask = smoothstep(28.0, 95.0, depth);
        float effRough = matRough;
        if (isWaterPlane) {
            effRough = 0.025;
        } else if (isLand || isMatteOrganic) {
            // Rough dirt/sand/grass terrain stays matte even in rain; ONLY genuine standing puddles reflect!
            float dampDirtRough = mix(0.92, 0.78, filmGloss * 0.55);
            effRough = mix(dampDirtRough, min(filmRough, 0.08), standingPuddle * worldMask);
        } else {
            // PBR concrete/asphalt roads, structures, vehicles, metal: scale wetness smoothing by underlying PBR smoothness
            float pbrSmoothBias = smoothstep(0.86, 0.20, matRough);
            float wetDrive = hasWetFilm ? filmGloss : (rainWet * smoothstep(0.35, 0.90, N_w.z) * worldMask);
            float dampTarget = hasWetFilm ? max(filmRough, matRough * 0.48) : (matRough * 0.55);
            float dampRough = mix(matRough, min(matRough, dampTarget), wetDrive * pbrSmoothBias);
            effRough = mix(dampRough, min(filmRough, 0.08), standingPuddle * worldMask);
        }

        vec3 skyLightCol = mix(vec3(0.52, 0.66, 1.0), mix(plasmaTint, vec3(0.90, 0.94, 1.0), 0.35), 0.45);
        vec3 groundLightCol = mix(vec3(0.76, 0.85, 1.0), plasmaTint, 0.42);
        float distFade = 1.0 - smoothstep(farZ * 0.72, farZ * 0.995, depth) * 0.25;

        vec3 R_w = reflect(D, N_w);
        float NdotV = saturate(dot(N_w, -D));
        float fresnel = mix(0.03, 1.0, pow(1.0 - NdotV, 4.2));
        float smoothness = saturate(1.0 - effRough);
        // Physical GGX-like smoothness rolloff: ~0.004 on rough dirt (0.78), ~0.34 on wet PBR concrete/asphalt (0.26), ~0.93 on puddles/water (0.02)
        float specPower = pow(smoothness, 3.6);
        // Elongated bolt reflection streak strictly gated to smooth surfaces (puddles, water, smooth wet PBR concrete/asphalt, metal)
        float streakMask = smoothstep(0.45, 0.04, effRough);
        float reflUp = smoothstep(-0.08, 0.14, R_w.z);
        float hemiUp = 0.22 + 0.78 * saturate(N_w.z * 0.85 + 0.15);

        float skyDomeRaw = 0.0;
        vec3 directSum = vec3(0.0);
        vec3 boltReflSum = vec3(0.0);
        float aerialDirSum = 0.0;

        for (int e = 0; e < eventCount; ++e) {
            float poolI = cb.events[e].targetRel.w;
            float flashI = cb.events[e].params.w;
            float trunkI = cb.events[e].params.x;
            float cInt = cb.events[e].originRel.w;
            if (poolI <= 0.001 && flashI <= 0.001 && trunkI <= 0.001 && cInt <= 0.001) continue;

            vec3 targetRel = cb.events[e].targetRel.xyz;
            vec3 originRel = cb.events[e].originRel.xyz;
            float poolRad = max(cb.events[e].radii.y, 12000.0);
            float haze = cb.events[e].radii.w;
            float isPlume = step(1.5, cb.events[e].meta.z);

            // Match Pass 1's exact sky-dome flash energy so the world ALWAYS reacts proportionally to the lit sky!
            float strokeDrive = max(trunkI, cInt * 0.38);
            float skyDistAtten = mix(1.0, 0.26, haze);
            float skyFlashDrive = strokeDrive * skyDistAtten * worldFlashStr * mix(1.0, 0.52, isPlume);
            skyDomeRaw += skyFlashDrive;

            vec3 midCol = mix(targetRel, originRel, 0.45);
            vec3 midDir = normalize(midCol);
            float dirToward = 0.25 + 0.75 * pow(0.5 + 0.5 * clamp(dot(D, midDir), -1.0, 1.0), 1.4);
            aerialDirSum += skyFlashDrive * dirToward;

            // (a) Localized RDR2 ground illumination pool right under the strike / cloud plume
            float poolTerm = 0.0;
            if (poolI > 0.001 && groundPoolStr > 0.001) {
                float dXY = length(P_w.xy - targetRel.xy);
                float rPool = dXY / poolRad;
                if (rPool < 2.5) {
                    vec3 toLight = normalize(vec3(targetRel.x, targetRel.y, targetRel.z + poolRad * 0.65) - P_w);
                    float ndl = 0.30 + 0.70 * saturate(dot(N_w, toLight));
                    float falloff = exp(-rPool * rPool * 2.1) * (1.0 - smoothstep(1.75, 2.5, rPool));
                    poolTerm = poolI * groundPoolStr * falloff * ndl * 1.95;
                }
            }

            // (b) Directional strike key light across surfaces facing the bolt/cloud source
            float dirKey = 0.0;
            if (skyFlashDrive > 0.005) {
                vec3 toBolt = normalize(midCol - P_w);
                float facing = pow(saturate(dot(N_w, toBolt)), 1.25);
                dirKey = (skyFlashDrive * 0.68 + flashI * worldFlashStr * 0.55) * (0.10 + 0.90 * facing) * hemiUp;
            }
            directSum += surfAlb * groundLightCol * ((poolTerm + dirKey) * distFade);

            // (c) Elongated glossy specular reflection streak of the vertical lightning bolt strictly on smooth surfaces (puddles, water, wet PBR roads, metal)
            if (isPlume < 0.5 && trunkI > 0.01 && streakMask > 0.005 && reflUp > 0.01) {
                vec3 bDirH = normalize(vec3(midCol.x, midCol.y, 0.0) + vec3(1.0e-5, 0.0, 0.0));
                vec3 rDirH = normalize(vec3(R_w.x, R_w.y, 0.0) + vec3(1.0e-5, 0.0, 0.0));
                float cosAz = clamp(dot(bDirH, rDirH), -1.0, 1.0);
                float azAng = acos(cosAz);
                float streakW = mix(0.012, 0.12, effRough * effRough);
                float streak = exp(-(azAng * azAng) / (streakW * streakW + 1.0e-5));
                float boltElevMax = clamp(normalize(originRel).z + 0.12, 0.15, 0.95);
                float elevMatch = smoothstep(-0.04, 0.04, R_w.z) * (1.0 - smoothstep(boltElevMax, boltElevMax + 0.22, R_w.z));
                float specAmp = streak * elevMatch * fresnel * streakMask * specPower * reflUp * trunkI * skyDistAtten * worldFlashStr;
                boltReflSum += mix(plasmaTint, vec3(1.0), 0.55) * (specAmp * 2.2);
            }
        }

        // Soft-compress sky-dome bounce energy identically to Pass 1 so Triple volleys stay rich and balanced
        float skyDomeComp = skyDomeRaw / (1.0 + skyDomeRaw * 1.15);
        float aerialComp  = aerialDirSum / (1.0 + aerialDirSum * 1.15);

        // (d) Hemispheric periwinkle blue-white sky-dome diffuse light (physical matte diffuse — never washes out like specular!)
        vec3 hemiDiffuse = surfAlb * skyLightCol * (skyDomeComp * hemiUp * 0.72 * distFade);

        // (e) Physically roughness-scaled Fresnel reflection of the illuminated blue-white sky dome
        vec3 F0 = mix(vec3(0.04), surfAlb, matMetal);
        vec3 specTint = mix(F0, vec3(1.0), fresnel);
        vec3 skySpecRefl = specTint * skyLightCol * (skyDomeComp * specPower * reflUp * 0.92);

        // (f) Luminous periwinkle-blue atmospheric aerial haze wrapping distant hills, trees, and structures during flash
        float aerialFog = (1.0 - exp(-depth / 24000.0)) * smoothstep(250.0, 2600.0, depth);
        vec3 aerialAdd = skyLightCol * (aerialComp * aerialFog * 0.34);

        worldAdd = hemiDiffuse + directSum + skySpecRefl + boltReflSum + aerialAdd;
    }

    vec3 outLin = linScene + worldAdd;

    // Authentic post-flash camera/eye auto-exposure dip (Image 2 -> Image 3 -> Image 4):
    // Runs AFTER Reflections, Puddles, VolumetricFog, and Bolts! Right after a blinding flash drops off,
    // exposure pulls dark sky & unlit world deep dark (~2.7 stops) for a few frames while bright lights,
    // traced reflections bouncing on wet surfaces, strong moonlight highlights, and the fading bolt filament
    // remain vividly visible — then smoothly recovers back to the normal colored world.
    if (postEyeDip > 0.002) {
        float scLuma = dot(max(outLin, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722));
        float brightKeep = smoothstep(0.030, 0.38, scLuma);
        float stops = postEyeDip * mix(2.90, 0.30, brightKeep);
        outLin *= exp2(-stops);
    }

    o_color = vec4(delinearize(max(outLin, vec3(0.0))), sceneColor.a);
}
