// Reflections technique 1 (Trace, half resolution) as a Vulkan pass: Effects/Reflections.fx.hlsl TracePS line for line.
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "Reflections.glsl"

layout(location = 1) out vec4 o_meta;

void main() {
    vec2 vpos = floor(gl_FragCoord.xy);
    vec2 uv = (vpos + 0.5) * LowTexel;
    vec2 pixelUV = uv - 0.5 * (LowTexel - cb.reciprocalResolution.xy);   // a pixel centre in the block
    float depth = readDepthLod(pixelUV);
    if (depth >= farZ * 0.98 && !ViewModelAt(pixelUV)) {
        o_meta = vec4(depth, DryRoughness, 0.0, 0.0);
        o_color = vec4(0.0);
        return;
    }
    if (GBufferOn && !FilmOn && cb.wetFx.x < 0.5 && Wetness <= 0.001 && !PuddlesOn &&
        DryReflect <= 0.001 && (cb.material.w <= 0.0 || textureLod(sampler2D(t_glass, POINT_S), pixelUV, 0.0).r <= 0.5) && !IsWeapon(pixelUV)) {
        const float waterH = abs(cb.cameraPosition.z + toWorld(pixelUV).z * depth - cb.waterSettings.x);
        if (!WaterRtOn || waterH >= max(3.0, depth * 0.004)) {
            if (depth >= DrawDistance) {
                o_meta = vec4(depth, DryRoughness, 0.0, 0.0);
                o_color = vec4(0.0);
                return;
            }
            const vec4 rawM = textureLod(sampler2D(t_matbuf, POINT_S), pixelUV, 0.0);
            bool canReflect = false;
            if (rawM.r > 0.5) {
                const float c = floor(rawM.r + 0.01);
                const float spec = c >= 15.5 ? 1.0 : 0.0;
                const float model = c - 16.0 * spec;
                if (!(model > 3.5 && model < 10.5)) {
                    const float b = (rawM.b < -1.99 && rawM.b > -3.01) ? (-2.0 - rawM.b) : rawM.b;
                    if (b >= 0.0) {
                        const float metal = saturate((rawM.r - floor(rawM.r)) / 0.49);
                        if (spec > 0.5 || metal > 0.02) {
                            const float rEff = clamp(saturate(b) * MaterialRoughnessScale, 0.02, 1.0);
                            const float maxRough = max(cb.material.y, 0.05);
                            if (metal > 0.001 || rEff < max(0.85, maxRough)) {
                                canReflect = true;
                            }
                        }
                    }
                }
            }
            if (!canReflect) {
                o_meta = vec4(depth, DryRoughness, 0.0, 0.0);
                o_color = vec4(0.0);
                return;
            }
        }
    }
    vec3 N = ViewNormal(pixelUV);
    float roughness;
    float amount = Reflectivity(pixelUV, depth, N, roughness);
    bool weapon = WeaponAt(pixelUV);
    o_meta = vec4(depth, roughness, amount, (weapon ? 1.0 : 0.0) + (SurfaceProbeOnly ? 2.0 : 0.0) + (ViewModelAt(pixelUV) ? 4.0 : 0.0));
    if (amount <= 0.0) { o_color = vec4(0.0); return; }

    // (2026-11-21, Reflections.glsl FilmWetness) damp ground's share of the reflection: no screen trace and no random spread there, the
    // cube / grid / sky along the plain mirror direction at the film's own roughness. Standing water traces as before.
    float damp = SurfaceDamp;
    bool dampOnly = damp > 0.999;
    vec3 position = SurfacePosition(pixelUV, depth);   // (2026-11-27 upstream 1.1.5 merge: upstream's SurfacePosition, our damp share above)
    vec3 V = normalize(position);   // eye -> surface
    float mirrorBlend = smoothstep(0.02, 0.06, roughness);
    vec3 R;
    if (weapon || SurfaceProbeOnly) {
        // Weapons and Probe-Only tier read the pre-filtered 360-degree surroundings cubemap + light grid + sky by roughness,
        // so use the exact mirror direction with zero GGX jitter and zero screen-space ray marching.
        R = reflect(V, N);
        if (!weapon) R = AboveSurface(pixelUV, position, R);
    } else {
        // Spread the reflected direction by the roughness: a GGX half vector round the normal, a new one every frame.
        float a = roughness * roughness;
        float u1 = GradientNoise(vpos), u2 = GradientNoise(vpos + vec2(37.0, 17.0));
        float cosTheta = sqrt((1.0 - u1) / (1.0 + (a * a - 1.0) * u1));
        float sinTheta = sqrt(1.0 - cosTheta * cosTheta);
        float phi = 6.2831853 * u2;
        vec3 tangent = normalize(abs(N.z) < 0.999 ? cross(N, vec3(0, 0, 1)) : cross(N, vec3(1, 0, 0)));
        vec3 bitangent = cross(N, tangent);
        vec3 H = normalize(tangent * (sinTheta * cos(phi)) + bitangent * (sinTheta * sin(phi)) + N * cosTheta);
        // Smooth transition from mirror ray at <= 0.02 to full GGX spread by 0.06 (damp ground stays pure mirror).
        H = dampOnly ? N : normalize(mix(N, H, mirrorBlend));
        R = reflect(V, H);
        if (dot(R, N) <= 0.0) R = reflect(V, N);   // spread below the surface: the plain mirror direction
        R = AboveSurface(pixelUV, position, R);   // (2026-11-05) never under the real surface (a tilted normal map at a low angle)
    }

    // March: steps that grow along the ray (fine near the surface, coarse far off), the first one shifted by the noise.
    // (2026-12-01 unified water) Extend march reach & step floor on lakes/rivers and reject self-water intersections INSIDE the march
    // and refinement loops so grazing water rays skim smoothly across the lake plane to hit distant mountains, Hoover Dam, piers and houses.
    float marchLen = SurfaceWater ? max(RayLength, 32000.0) : RayLength;
    float marchSteps = SurfaceWater ? max(Steps, 36.0) : Steps;
    if (dampOnly) marchSteps = min(marchSteps, 12.0);
    float jitter = mix(0.5, GradientNoise(vpos + vec2(11.0, 71.0)), dampOnly ? 0.0 : mirrorBlend);
    float lastT = 0.0;
    float lastZ = position.z;
    float hitT = -1.0;
    bool searching = !weapon && !SurfaceProbeOnly;
    for (float i = 1.0; i <= marchSteps && searching; i += 1.0) {
        float s = (i - 1.0 + jitter) / marchSteps;
        float t = marchLen * s * s + 2.0;
        vec3 p = position + R * t;
        vec2 at = ToScreen(p);
        if (p.z <= nearZ || any(lessThanEqual(at, vec2(0.0))) || any(greaterThanEqual(at, cb.renderScale.xy))) searching = false;   // off the screen
        else {
            float sceneZ = readDepthLod(at);
            float behind = p.z - sceneZ;
            float thickSlope = SurfaceWater ? 0.045 : 0.03;
            float thickness = (max(abs(p.z - lastZ), 20.0) * 1.5 + t * thickSlope) * ThicknessScale;
            bool isSelfWater = SurfaceWater && abs(cb.cameraPosition.z + toWorld(at).z * sceneZ - cb.waterSettings.x) < max(6.0, sceneZ * 0.004);
            if (!isSelfWater && behind > 0.0 && behind < thickness && sceneZ < farZ * 0.98) { hitT = t; searching = false; }
            else { lastT = t; lastZ = p.z; }
        }
    }

    vec3 colour = vec3(0.0);
    float confidence = 0.0;
    if (hitT > 0.0) {
        float lo = lastT, hi = hitT;
        for (int r = 0; r < RefineSteps; r++) {
            float m = 0.5 * (lo + hi);
            vec3 q = position + R * m;
            vec2 qAt = ToScreen(q);
            float qZ = readDepthLod(qAt);
            bool qSelf = SurfaceWater && abs(cb.cameraPosition.z + toWorld(qAt).z * qZ - cb.waterSettings.x) < max(6.0, qZ * 0.004);
            if (!qSelf && q.z > qZ) hi = m; else lo = m;
        }
        vec2 hit = ToScreen(position + R * hi);
        float hitDepth = readDepthLod(hit);
        bool selfWaterHit = SurfaceWater && abs(cb.cameraPosition.z + toWorld(hit).z * hitDepth - cb.waterSettings.x) < max(6.0, hitDepth * 0.004);
        vec3 hitNormal = ViewNormal(hit);
        // Not the weapon (it is not where the depth says, for the world), not the back of something, and not the water plane itself.
        if (!IsWeapon(hit) && !selfWaterHit && dot(hitNormal, R) < 0.2) {
            colour = linearize(textureLod(sampler2D(t_rendered, LINEAR_S), hit, 0.0).rgb);
            vec2 edge = min(rectToScreen(hit), 1.0 - rectToScreen(hit));
            confidence = saturate(min(edge.x, edge.y) * 12.0) * (1.0 - smoothstep(0.75, 1.0, hi / marchLen));
        }
    }
    vec3 hitColour = colour;
    float hitConf = confidence;
    confidence *= 1.0 - damp;   // (2026-11-21) the damp share is the fallbacks' below
    // What the ray did not find on screen: the surroundings cube and (GridFallback) the light grid along it, then (outdoors)
    // the sky if it points up into it. Each fills only the share still missing (premultiplied sums).
    vec3 sum = colour * confidence;
    vec3 worldR = ViewToWorldDir(R);
    float screenShare = confidence, cubeShare = 0.0, gridShare = 0.0, skyShare = 0.0;   // (DebugView 6)
    vec4 grid = vec4(0.0), env = vec4(0.0);
    // (2026-11-26 mirror puddles, Reflections.glsl OpenSkyShare) a near-mirror ray into open sky: the sky panorama first, as RT misses
    if (confidence < 1.0) {
        float open = (1.0 - confidence) * OpenSkyShare(ViewToWorldDir(position), worldR, roughness);
        if (open > 0.0) { sum += PanoAlong(worldR) * open; confidence += open; skyShare = open; }
    }
    if (CubeOn > 0.0 && confidence < 1.0) env = EnvAlong(worldR, roughness);
    float gridFirst = smoothstep(0.15, 0.35, roughness);
    bool gridUseful = (gridFirst > 0.0 || env.a < 1.0) && !(SkyFallback > 0.0 && RoofMaskOn < 0.5 && worldR.z >= 0.15);
    if (GridOn > 0.0 && ((confidence < 1.0 && gridUseful) || abs(DebugView - 5.0) < 0.5)) grid = GridAlong(ViewToWorldDir(position), worldR);
    if (confidence < 1.0 && (CubeOn > 0.0 || GridOn > 0.0)) {
        float missing = 1.0 - confidence;
        float cubeA = missing * env.a, gridA = (missing - cubeA) * grid.a;   // the cube first
        float gridB = missing * grid.a, cubeB = (missing - gridB) * env.a;   // the grid first
        cubeShare = mix(cubeA, cubeB, gridFirst);
        gridShare = mix(gridA, gridB, gridFirst);
        sum += env.rgb * cubeShare + grid.rgb * gridShare;
        confidence += cubeShare + gridShare;
    }
    if (confidence < 1.0 && SkyFallback > 0.0) {
        skyShare = (1.0 - confidence) * smoothstep(0.0, 0.15, worldR.z);
        skyShare *= mix(1.0, mix(cb.sky.y, 1.0, textureLod(sampler2D(t_skyVis, LINEAR_S), uv, 0.0).b), cb.sky.x);
        sum += SkyGradientAlong(worldR) * skyShare;
        confidence += skyShare;
    }
    colour = sum / max(confidence, 1.0e-4);
    // (2026-11-21, owner: "pointlights isn't reflecting anymore") the cube's blur at damp ground's roughness smears a fire or a lamp away.
    // Damp ground still marches the screen along its mirror direction (no random spread: stable) and takes a hit only where it is far
    // brighter than what the fallbacks gave (lamps, fires, neon): a dark hit (the ground) or a miss never replaces the cube, so the
    // sky / ground flip that speckled stays out.
    if (damp > 0.0 && hitConf > 0.0) {
        float ratio = luma(hitColour) / max(luma(colour), 1.0e-4);
        colour = mix(colour, hitColour, damp * hitConf * smoothstep(3.0, 8.0, ratio));
    }
    // Diagnostics: 5 what the light grid gives along every reflected ray, 6 where each share came from.
    if (DebugView > 4.5) {
        if (DebugView < 5.5) colour = grid.rgb;
        else colour = vec3(gridShare, screenShare, cubeShare) + 0.5 * skyShare;
        o_color = vec4(Tame(colour), 1.0);
        return;
    }
    // (2026-12-01 unified water) When planar water is still drawn (!WaterPlanarSkipped), keep only crisp screen-space hits
    // so misses fall back seamlessly to the planar reflection map instead of replacing distant lakes with the coarse 128px cube.
    if (SurfaceWater && !WaterPlanarSkipped) {
        colour = hitColour;
        confidence = screenShare;
    }
    // Fireflies: a lower cap on rough surfaces; everything after this pass averages in the compressed space (Tame).
    float brightest = max(colour.r, max(colour.g, colour.b));
    float capRough = mix(roughness, min(roughness, DampMaxRoughness), damp);   // (2026-11-21: damp ground's glints capped as when traced)
    colour *= min(1.0, mix(BrightestReflection, 3.0, saturate(capRough * 2.0)) / max(brightest, 1.0e-4));
    o_color = vec4(Tame(colour) * confidence, confidence);
}
