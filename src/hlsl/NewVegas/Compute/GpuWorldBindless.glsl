// Shared bindless texture, parallax, parallax self-shadow, and coat-flake helpers
// for GpuWorld.frag, GpuWorldPayload.frag, and GpuWorldCoat.frag.
// Include AFTER declaring u_samplers[4], u_textures[], and FrameBuf f.

vec4 sampleBindless(uint texSlot, uint smpIdx, vec2 uv, float bias) {
    if (smpIdx == 0u) return texture(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[0]), uv, bias);
    if (smpIdx == 1u) return texture(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[1]), uv, bias);
    if (smpIdx == 2u) return texture(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[2]), uv, bias);
    return texture(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[3]), uv, bias);
}

vec4 sampleBindlessGrad(uint texSlot, uint smpIdx, vec2 uv, vec2 gx, vec2 gy) {
    if (smpIdx == 0u) return textureGrad(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[0]), uv, gx, gy);
    if (smpIdx == 1u) return textureGrad(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[1]), uv, gx, gy);
    if (smpIdx == 2u) return textureGrad(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[2]), uv, gx, gy);
    return textureGrad(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[3]), uv, gx, gy);
}

vec2 computeParallaxUV(
    vec3 worldPos, vec3 smoothN, vec3 dp1, vec3 dp2, vec2 duv1, vec2 duv2,
    vec2 uv0, vec2 gx, vec2 gy, uint hSlot, uint smpIdx, out float outHeight
) {
    outHeight = -1.0;
    const float viewDist = length(worldPos);
    const float farness = clamp(viewDist / 2048.0, 0.0, 1.0);
    if (farness >= 1.0) return uv0;

    const vec3 dp2perp = cross(dp2, smoothN);
    const vec3 dp1perp = cross(smoothN, dp1);
    const vec3 t = dp2perp * duv1.x + dp1perp * duv2.x;
    const vec3 b = dp2perp * duv1.y + dp1perp * duv2.y;
    const float invmax = inversesqrt(max(max(dot(t, t), dot(b, b)), 1.0e-30));
    const vec3 eyeW = safeNormalize(-worldPos, vec3(0.0, 0.0, 1.0));
    vec3 eyeTS = vec3(-dot(eyeW, t) * invmax, -dot(eyeW, b) * invmax, dot(eyeW, smoothN));
    if (eyeTS.z <= 0.05) return uv0;
    eyeTS = safeNormalize(eyeTS, vec3(0.0, 0.0, 1.0));

    const float strength = (1.0 - farness * farness) * (1.0 - smoothstep(0.75, 1.0, farness));
    const float fullDepth = 0.1 * f.parallaxData.x;
    const float L = sqrt(min(dot(gx, gx), dot(gy, gy)));
    const float spanUV = length(eyeTS.xy) * fullDepth * strength;
    if (spanUV < 1.25 * L) return uv0;

    const bool liteMode = (f.parallaxData.w > 0.5);
    const float stepCap = liteMode ? 8.0 : 16.0;
    const float halfDepth = fullDepth * 0.5;
    int stepsLeft = int((stepCap * (1.0 - farness)) + 0.5);
    stepsLeft = clamp(((stepsLeft + 3) / 4) * 4, 4, int(stepCap));
    if (spanUV < 6.0 * L) stepsLeft = 4;

    const int stepsAll = stepsLeft;
    float layerH = 1.0 / float(stepsLeft);
    vec2 uvPerLayer = eyeTS.xy * fullDepth * layerH;
    vec2 lastUV = eyeTS.xy * halfDepth + uv0;
    float lastRay = 1.0;
    float lastSurf = 1.0;
    vec2 ptHit = vec2(0.0);
    vec2 ptPrev = vec2(0.0);
    bool finished = false;
    bool refining = false;

    while (stepsLeft > 0 && !finished) {
        const vec2 uv1 = lastUV - uvPerLayer;
        const vec2 uv2 = lastUV - 2.0 * uvPerLayer;
        const vec2 uv3 = lastUV - 3.0 * uvPerLayer;
        const vec2 uv4 = lastUV - 4.0 * uvPerLayer;
        const vec4 rayAt = vec4(lastRay) - vec4(1.0, 2.0, 3.0, 4.0) * layerH;
        const vec4 surfAt = vec4(
            sampleBindlessGrad(hSlot, smpIdx, uv1, gx, gy).r,
            sampleBindlessGrad(hSlot, smpIdx, uv2, gx, gy).r,
            sampleBindlessGrad(hSlot, smpIdx, uv3, gx, gy).r,
            sampleBindlessGrad(hSlot, smpIdx, uv4, gx, gy).r);
        const bvec4 hits = greaterThanEqual(surfAt, rayAt);
        if (any(hits)) {
            vec2 hitUV = uv0;
            if (hits.w) { hitUV = uv3;    ptHit = vec2(rayAt.w, surfAt.w); ptPrev = vec2(rayAt.z, surfAt.z); }
            if (hits.z) { hitUV = uv2;    ptHit = vec2(rayAt.z, surfAt.z); ptPrev = vec2(rayAt.y, surfAt.y); }
            if (hits.y) { hitUV = uv1;    ptHit = vec2(rayAt.y, surfAt.y); ptPrev = vec2(rayAt.x, surfAt.x); }
            if (hits.x) { hitUV = lastUV; ptHit = vec2(rayAt.x, surfAt.x); ptPrev = vec2(lastRay, lastSurf); }
            if (refining || liteMode) {
                finished = true;
            } else {
                refining = true;
                lastUV = hitUV;
                lastRay = ptPrev.x;
                lastSurf = ptPrev.y;
                stepsLeft = stepsAll;
                layerH /= float(stepsLeft);
                uvPerLayer /= float(stepsLeft);
            }
        } else {
            lastUV = uv4;
            lastRay = rayAt.w;
            lastSurf = surfAt.w;
            stepsLeft -= 4;
        }
    }

    if (liteMode && finished) {
        const float gapA = ptPrev.x - ptPrev.y;
        const float gapB = ptHit.x - ptHit.y;
        const float gapSpan = gapA - gapB;
        const float xing = (gapSpan == 0.0) ? ptHit.x : (ptHit.x * gapA - ptPrev.x * gapB) / gapSpan;
        const float xingSurf = sampleBindlessGrad(hSlot, smpIdx, eyeTS.xy * ((1.0 - xing) * -fullDepth + halfDepth) + uv0, gx, gy).r;
        if (xingSurf >= xing) ptHit = vec2(xing, xingSurf);
        else ptPrev = vec2(xing, xingSurf);
    }

    const float gapAbove = ptPrev.x - ptPrev.y;
    const float gapBelow = ptHit.x - ptHit.y;
    const float span = gapAbove - gapBelow;
    const float depthT = (span == 0.0) ? 0.0 : (ptHit.x * gapAbove - ptPrev.x * gapBelow) / span;
    const float shift = (1.0 - depthT) * -fullDepth + halfDepth;
    const vec2 outUV = mix(uv0, eyeTS.xy * shift + uv0, strength);
    outHeight = sampleBindlessGrad(hSlot, smpIdx, outUV, gx, gy).r;
    return outUV;
}

float computeParallaxShadow(
    vec3 worldPos, vec3 smoothN, vec3 dp1, vec3 dp2, vec2 duv1, vec2 duv2,
    vec2 objUV, vec2 gx, vec2 gy, uint hSlot, uint smpIdx, float baseH
) {
    const float pomDepth = 0.1 * f.parallaxData.x;
    const float fadeEnd = f.parallaxData.z;
    if (pomDepth <= 0.0 || fadeEnd <= 0.0) return 1.0;

    const float nearness = 1.0 - length(worldPos) / fadeEnd;
    if (nearness <= 0.0) return 1.0;

    const vec3 dp2perp = cross(dp2, smoothN);
    const vec3 dp1perp = cross(smoothN, dp1);
    const vec3 t = dp2perp * duv1.x + dp1perp * duv2.x;
    const vec3 b = dp2perp * duv1.y + dp1perp * duv2.y;
    const float invmax = inversesqrt(max(max(dot(t, t), dot(b, b)), 1.0e-30));
    const vec3 sunW = safeNormalize(f.sunDir.xyz, vec3(0.0, 0.0, 1.0));
    const vec3 lightTS = safeNormalize(vec3(-dot(sunW, t) * invmax, -dot(sunW, b) * invmax, dot(sunW, smoothN)), vec3(0.0, 0.0, 1.0));
    if (lightTS.z <= 0.01) return 1.0;

    const vec2 rayUV = lightTS.xy * pomDepth;
    const float L2 = min(dot(gx, gx), dot(gy, gy));
    if (dot(rayUV, rayUV) < 2.25 * L2) return 1.0;

    const float h0 = (baseH >= 0.0) ? baseH : sampleBindlessGrad(hSlot, smpIdx, objUV, gx, gy).r;
    vec4 hRay = vec4(sampleBindlessGrad(hSlot, smpIdx, objUV + rayUV, gx, gy).r);
    if (nearness > 0.25)
        hRay.y = mix(hRay.x, sampleBindlessGrad(hSlot, smpIdx, objUV + rayUV * 0.5, gx, gy).r, clamp((nearness - 0.25) * 5.0, 0.0, 1.0));
    if (nearness > 0.5)
        hRay.z = mix(hRay.y, sampleBindlessGrad(hSlot, smpIdx, objUV + rayUV * (1.0 / 3.0), gx, gy).r, clamp((nearness - 0.5) * 5.0, 0.0, 1.0));
    if (nearness > 0.75)
        hRay.w = mix(hRay.z, sampleBindlessGrad(hSlot, smpIdx, objUV + rayUV * 0.25, gx, gy).r, clamp((nearness - 0.75) * 5.0, 0.0, 1.0));

    const float occ = dot(max(vec4(0.0), hRay - vec4(h0)), vec4(1.0)) * 2.0;
    return 1.0 - clamp(occ, 0.0, 1.0) * nearness * smoothstep(0.0, 0.25, nearness);
}

void evalCoatFlakes(
    uint coatSlot, vec2 uv, vec2 duvdx, vec2 duvdy, vec2 gx, vec2 gy, vec3 worldPos,
    out vec4 outCoat, out vec4 outFlake
) {
    const vec4 c = sampleBindlessGrad(coatSlot, 0u, uv, gx, gy);
    const float uvPix = max(length(duvdx), length(duvdy));

    const float p1Scale = 520.0;
    const float p2Scale = 1150.0;
    const float pTiltMax = 0.90;

    const vec2 p1 = uv * p1Scale;
    const vec2 ip1 = floor(p1);
    const vec2 fp1 = fract(p1);
    float bestD = 8.0;
    vec2 bestId = ip1;
    vec2 bestRnd = vec2(0.5);
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            const vec2 nb = vec2(float(dx), float(dy));
            const vec2 id = ip1 + nb;
            const vec2 rnd = coatHash22(id);
            const vec2 diff = nb + (0.14 + 0.72 * rnd) - fp1;
            const float d2 = dot(diff, diff);
            if (d2 < bestD) { bestD = d2; bestId = id; bestRnd = rnd; }
        }
    }
    const vec2 h1 = coatHash22(bestId + vec2(17.3, 53.7));
    const float ang1 = h1.x * 6.2831853;
    const float rad1 = pow(max(h1.y, 1.0e-4), 0.65);
    const float shape1 = smoothstep(0.32, 0.15, bestD);
    const float active1 = step(0.28, bestRnd.y);
    const float aa1 = 1.0 - smoothstep(0.85, 2.20, uvPix * p1Scale);
    const vec2 tilt1 = vec2(cos(ang1), sin(ang1)) * rad1;

    const vec2 id2 = floor(uv * p2Scale);
    const vec2 h2 = coatHash22(id2 + vec2(91.1, 29.4));
    const float ang2 = h2.x * 6.2831853;
    const float rad2 = sqrt(h2.y);
    const float active2 = step(0.42, h2.y);
    const float aa2 = 1.0 - smoothstep(0.75, 2.00, uvPix * p2Scale);
    const vec2 tilt2 = vec2(cos(ang2), sin(ang2)) * (rad2 * 0.85);

    const bool use1 = (shape1 * active1 * aa1) > 0.25;
    const vec2 tiltUV = use1 ? tilt1 : tilt2;
    const float tiltLen = length(tiltUV);
    const float flakeCov = use1 ? (shape1 * aa1) : (active2 * aa2 * 0.72);

    const float det = duvdx.x * duvdy.y - duvdy.x * duvdx.y;
    const float invDet = abs(det) > 1.0e-12 ? (1.0 / det) : 0.0;
    const vec2 w = vec2(duvdy.y * tiltUV.x - duvdy.x * tiltUV.y,
                       -duvdx.y * tiltUV.x + duvdx.x * tiltUV.y) * invDet;
    const float wLen = length(w);
    const vec2 wDir = wLen > 1.0e-6 ? (w / wLen) : vec2(0.0);
    const float tiltMag = clamp(tiltLen, 0.0, 1.0) * pTiltMax * ((c.g > 0.002 && flakeCov > 0.02) ? 1.0 : 0.0);
    const float seed = use1 ? bestRnd.x : h2.x;
    const float coatDist = min(length(worldPos), 65000.0);

    outCoat  = vec4(clamp(c.r, 0.0, 1.0), clamp(c.g * flakeCov, 0.0, 1.0), clamp(c.b, 0.0, 1.0), clamp(c.a, 0.0, 1.0));
    outFlake = vec4(wDir * tiltMag, coatDist, seed);
}
