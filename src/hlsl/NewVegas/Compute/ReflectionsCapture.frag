// Reflections technique 5 (Capture, one cube face per draw) as a Vulkan pass: Effects/Reflections.fx.hlsl CapturePS line for line,
// except that the sky here is SkyGradientAlong's (the sky panorama and the CloudSky clouds are Vulkan-only, as everywhere else).
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "Reflections.glsl"

layout(set = 1, binding = 32) uniform textureCube t_worldCube;   // 2026-11-24 the world cubemap (CubeMode 2; ReflectionsEffect::RenderCube). (2026-11-27 upstream 1.1.5 merge: binding 30 is Reflections.glsl t_gbAlbedo; moved to 32, slot 31 in Reflections.cpp)
layout(set = 1, binding = 33) uniform textureCube t_captureDepth;
layout(location = 1) out vec4 o_depth;

// Two-step parallax-corrected lookup into the static world cubemap (t_worldCube.a stores hit distance in units, 0 = sky).
vec4 SampleWorldCube(vec3 ndir, out float outDist, out float outHit) {
    vec3 delta = cb.worldCubeDelta.xyz;
    vec3 sampleDir = ndir;
    if (cb.worldCubeDelta.w > 0.5 && dot(delta, delta) > 4.0) {
        float d0 = textureLod(samplerCube(t_worldCube, POINT_S), ndir, 0.0).a;
        if (d0 > 0.5) {
            vec3 dir1 = normalize(delta + ndir * d0);
            float d1 = textureLod(samplerCube(t_worldCube, POINT_S), dir1, 0.0).a;
            float dUse = d1 > 0.5 ? d1 : d0;
            float t1 = max(dot(dir1 * dUse - delta, ndir), 16.0);
            sampleDir = normalize(delta + ndir * t1);
        }
    }
    vec4 worldPt = textureLod(samplerCube(t_worldCube, POINT_S), sampleDir, 0.0);
    if (worldPt.a > 0.5) {
        vec4 worldLin = textureLod(samplerCube(t_worldCube, LINEAR_S), sampleDir, 0.0);
        vec3 rgb = (worldLin.a > 0.5 && abs(worldLin.a - worldPt.a) < worldPt.a * 0.35) ? worldLin.rgb : worldPt.rgb;
        outHit = 1.0;
        outDist = clamp(length(sampleDir * worldPt.a - delta), 16.0, 16384.0);
        return vec4(rgb, 1.0);
    }
    outHit = 0.0;
    outDist = 0.0;
    return vec4(0.0);
}

// CubeMode 1 and 2: what a direction the screen has not shown holds (Reflections.fx.hlsl CubeBackdropFx).
// Returns premultiplied RGBA: outdoors with SkyFallback off (SkyFallback < -0.5) leaves open sky empty (alpha 0) so only
// real 3D geometry (t_worldCube) reflects instead of painting a flat grey sheet over puddles.
vec4 CubeBackdrop(vec3 ndir) {
    if (SkyFallback > 0.0) {
        vec3 horizonLin = linearize(cb.horizonColor.rgb);
        vec3 skyCol = SkyGradientAlong(ndir);   // (2026-11-24 review: the sky's own function, not a copy of it)
        // Only add the synthetic sun corona/disk when SkyPanorama is off: PanoAlong already captures the drawn sun & clouds.
        if (!SkyPanoOn && cb.sunAmount.x > 0.02 && cb.sunPosition.z > 0.0) {
            vec3 sunPos = normalize(cb.sunPosition.xyz);
            float sunCos = max(dot(ndir, sunPos), 0.0);
            float corona = pow(sunCos, 48.0) * 0.45 + smoothstep(0.9985, 0.9998, sunCos) * 12.0;
            skyCol += linearize(cb.sunDiskColor.rgb) * (corona * saturate(cb.sunAmount.x * 2.0) * smoothstep(0.0, 0.1, sunPos.z));
        }
        vec3 groundLin = horizonLin * mix(0.45, 0.18, clamp(-ndir.z * 2.0, 0.0, 1.0));
        vec3 env = mix(groundLin, skyCol, smoothstep(-0.08, 0.06, ndir.z));
        if (GridOn > 0.5) {
            vec4 g = GridAlong(vec3(0.0), ndir);
            env = mix(env, g.rgb, saturate(g.a));
        }
        return vec4(env, 1.0);
    }
    if (SkyFallback < -0.5) {
        if (GridOn > 0.5) {
            vec4 g = GridAlong(vec3(0.0), ndir);
            float ga = saturate(g.a);
            return vec4(g.rgb * ga, ga);
        }
        return vec4(0.0);
    }
    vec3 fallbackLin = linearize(cb.horizonColor.rgb) * 0.15;
    if (GridOn > 0.5) {
        vec4 g = GridAlong(vec3(0.0), ndir);
        return vec4(mix(fallbackLin, g.rgb, saturate(g.a)), 1.0);
    }
    return vec4(fallbackLin, 1.0);
}

void main() {
    vec2 vpos = floor(gl_FragCoord.xy);
    vec2 st = (vpos + 0.5) / CubeSize * 2.0 - 1.0;
    vec3 dir = FaceDirection(CubeFace, st);
    vec3 view = WorldToViewDir(dir);
    // (2026-11-27 cube-visible) on screen this frame, the screen's picture is the truth. CubeMode 2 pulled EVERY texel, these too, 12 %
    // a frame toward the world cube's cheap render (no shadows, flat light, 128 a face) while the screen put back only CubeCapture (0.25
    // default, 0.02 in the owner's file): where the screen showed the real thing the cube held 26-85 % of the hazy world render, the
    // bluish ghost over the crisp capture. Now a texel on screen fades at CubeFade as in CubeMode 1. (2026-11-27 cube-keep-capture) Out of
    // view too: it went to the world cube at max(CubeFade x 8, 0.03), half in ~23 frames, so what the screen had just shown was gone a
    // second after looking away (the owner's window). It now gives way only as the camera moves: -CubeReset, the distance moved this
    // frame over 2 x CubeMoveThreshold (Reflections.cpp CubeStep), 0 while turning on the spot.
    vec2 uv = view.z > 0.05 ? ToScreen(view) : vec2(-1.0);
    vec2 suv = view.z > 0.05 ? rectToScreen(uv) : vec2(-1.0);
    bool onScreen = view.z > 0.05 && all(greaterThan(suv, vec2(0.005))) && all(lessThan(suv, vec2(0.995)));
    vec4 result;
    float outDist = 0.0;
    if (CubeOn >= 1.5) {
        vec3 ndir = normalize(dir);
        vec4 baseEnv = CubeBackdrop(ndir);
        float worldDist = 0.0;
        float worldHit = 0.0;
        if (CubeOn > 2.5) {
            vec4 world = SampleWorldCube(ndir, worldDist, worldHit);
            baseEnv = mix(baseEnv, vec4(world.rgb, 1.0), worldHit);
        }
        float decay = (CubeOn > 2.5 && !onScreen) ? max(CubeFade, -min(CubeReset, 0.0)) : CubeFade;
        vec4 prev;
        float prevDist = 0.0;
        if (CubeReset > 0.0) {
            prev = baseEnv;
            outDist = worldDist;
            result = baseEnv;
        } else {
            vec3 capDelta = cb.captureDelta.xyz;
            vec3 capDir = dir;
            if (cb.captureDelta.w > 0.5 && dot(capDelta, capDelta) > 1.0) {
                float cd0 = textureLod(samplerCube(t_captureDepth, POINT_S), ndir, 0.0).r;
                if (cd0 > 1.0) {
                    vec3 cdir1 = normalize(capDelta + ndir * cd0);
                    float cd1 = textureLod(samplerCube(t_captureDepth, POINT_S), cdir1, 0.0).r;
                    float cdUse = cd1 > 1.0 ? cd1 : cd0;
                    float ct1 = max(dot(cdir1 * cdUse - capDelta, ndir), 16.0);
                    capDir = normalize(capDelta + ndir * ct1);
                }
            }
            vec3 capNorm = normalize(capDir);
            float sampleDist = textureLod(samplerCube(t_captureDepth, POINT_S), capNorm, 0.0).r;
            if (sampleDist > 1.0) {
                prev = textureLod(samplerCube(t_capture, LINEAR_S), capNorm, 0.0);
                prevDist = clamp(length(capNorm * sampleDist - capDelta), 16.0, 16384.0);
            } else {
                prev = textureLod(samplerCube(t_capture, POINT_S), dir, 0.0);
                prevDist = 0.0;
            }
            result = mix(prev, baseEnv, decay);
            if (worldHit > 0.5) {
                outDist = prevDist > 1.0 ? mix(prevDist, worldDist, decay) : worldDist;
            } else {
                outDist = prevDist * (1.0 - decay);
            }
        }
    } else {
        result = CubeReset > 0.0 ? vec4(0.0) : textureLod(samplerCube(t_capture, POINT_S), dir, 0.0) * (1.0 - CubeFade);
        outDist = CubeReset > 0.0 ? 0.0 : textureLod(samplerCube(t_captureDepth, POINT_S), dir, 0.0).r;
    }

    if (onScreen) {
        // A cube texel covers a patch of many screen pixels: average a 2 x 2 bilinear grid across it.
        vec2 du = ToScreen(WorldToViewDir(FaceDirection(CubeFace, st + vec2(2.0 / CubeSize, 0.0)))) - uv;
        vec2 dv = ToScreen(WorldToViewDir(FaceDirection(CubeFace, st + vec2(0.0, 2.0 / CubeSize)))) - uv;
        vec3 sum = vec3(0.0);
        float distSum = 0.0;
        float found = 0.0;
        for (int y = 0; y < 2; y++) {
            for (int x = 0; x < 2; x++) {
                vec2 at = uv + du * ((float(x) - 0.5) * 0.5) + dv * ((float(y) - 0.5) * 0.5);
                float tapZ = readDepthLod(at);
                bool usable = all(greaterThan(at, vec2(0.0))) && all(lessThan(at, cb.renderScale.xy)) && !IsWeapon(at) && tapZ > 40.0 && (SkyFallback >= -0.5 || tapZ < farZ * 0.98);
                vec3 c = linearize(textureLod(sampler2D(t_rendered, LINEAR_S), at, 0.0).rgb);
                float brightest = max(c.r, max(c.g, c.b));
                sum += usable ? c * min(1.0, 8.0 / max(brightest, 1.0e-4)) : vec3(0.0);
                distSum += usable ? clamp(tapZ, 16.0, 16384.0) : 0.0;
                found += usable ? 1.0 : 0.0;
            }
        }
        if (found > 0.0) {
            vec2 edge = min(suv, 1.0 - suv);
            float blend = CaptureBlend * saturate(min(edge.x, edge.y) * 20.0) * found / 4.0;
            result = mix(result, vec4(sum / found, 1.0), blend);
            float screenDist = distSum / found;
            outDist = outDist > 1.0 ? mix(outDist, screenDist, blend) : screenDist;
        }
    }
    o_color = result;
    o_depth = vec4(outDist, 0.0, 0.0, 1.0);
}
