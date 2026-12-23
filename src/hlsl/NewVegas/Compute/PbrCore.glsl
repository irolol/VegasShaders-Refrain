// PBR v2 (2026-12-01, docs/next/PBR-V2.md): the one BRDF the deferred compute passes share (DeferredSun.comp, DeferredLamps.comp,
// FlashlightDeferred.comp). Before it, each pass carried its own copy of the Karis 2013 separable-Smith highlight with a
// (1 - F(L.H)) Lambert diffuse and a metal-only multi-scatter patch.
//
//   Highlight   GGX (Walter 2007) x height-correlated Smith visibility (Heitz 2014 eq. 99, as Hammon 2017 writes it) x Schlick
//               Fresnel with F90 = 1.
//   Multi-scatter  the highlight is scaled by 1 + F0 (1 / Ess - 1) (Kulla and Conty 2017 as Lagarde/Filament apply it), with
//               Ess = A + B read from the table (src/core/PbrDfgLut.h, which the DLL copies into the pass's constants;
//               the includer defines PBR_DFG(i) as its entry i, e.g. cb.pbrDfg[i].xyz). Metals and non-metals alike.
//   Diffuse     the share the highlight does not send back, kD = (1 - metal)(1 - (F0 A + B)(1 + F0 (1 / Ess - 1))), on the
//               Chan 2018 shape (rough-surface retro-reflection, flatter terminator on smooth ones), divided by that shape's
//               own albedo (table .z) so the lobe returns exactly kD.
//   So a white surface under white light returns 1 at every roughness and view angle (tests/furnace/v2/furnace2.cpp runs this
//   file on the CPU and prints the table).
//   Lamps with a size  Karis 2013 representative point for a sphere, and the highlight scaled by (alpha / alpha')^2 with
//               alpha' = saturate(alpha + radius / (2 distance)); the sun is the same with its angular radius.
//
// Every value here is "times pi", as the passes use it: the caller multiplies the result by the light's colour.
// Written in the subset of GLSL that is also C++ (no swizzles, no out parameters), so the furnace test includes it as it is.
#ifndef PBR_CORE_GLSL
#define PBR_CORE_GLSL

const float kPbrMinAlpha = 0.002;

float PbrPow5(float x) {
    float x2 = x * x;
    return x2 * x2 * x;
}

// normalize() of a zero vector is NaN (V = -L, or a light at the surface point): this gives a zero vector instead.
vec3 PbrNormalize(vec3 v) { return v * inversesqrt(max(dot(v, v), 1.0e-12)); }

float PbrAlpha(float rough) { return max(rough * rough, kPbrMinAlpha); }

// Table read, bilinear. x, y: split-sum A, B. z: 1 / albedo of the diffuse shape.
vec3 PbrDfg(float NdotV, float rough) {
    float u = sqrt(clamp(NdotV, 0.0, 1.0)) * 31.0;
    float v = clamp(rough, 0.0, 1.0) * 31.0;
    int u0 = int(u);
    int v0 = int(v);
    int u1 = min(u0 + 1, 31);
    int v1 = min(v0 + 1, 31);
    float fu = u - float(u0);
    float fv = v - float(v0);
    vec3 lo = mix(PBR_DFG(v0 * 32 + u0), PBR_DFG(v0 * 32 + u1), fu);
    vec3 hi = mix(PBR_DFG(v1 * 32 + u0), PBR_DFG(v1 * 32 + u1), fu);
    return mix(lo, hi, fv);
}

// What a pixel needs for every light, worked out once.
struct PbrSurf {
    vec3  diffuse;    // albedo x kD x (1 / the diffuse shape's albedo)
    vec3  f0;
    vec3  specScale;  // multi-scatter: 1 + F0 (1 / Ess - 1)
    vec3  envSpec;    // the highlight's whole directional albedo, multi-scatter in: what an even environment sends back
    float alpha;
    float a2;
    float NdotV;
    float visVBase;   // sqrt(NdotV^2 * (1 - a2) + a2)
    float f90;        // Lagarde 2014 micro-occlusion grazing damping (1.0 when F0 >= 0.02)
    float chanFdV;    // hoisted Chan 2018 view term
    float chanFdMix;  // hoisted Chan 2018 roughness mix
    float chanFbScale;// hoisted Chan 2018 backscatter scale
    float chanFbExp;  // hoisted Chan 2018 backscatter exponent
};

// f0: the head-on reflectance already mixed for metal (mix(dielectricF0, metalColour, metal)), so a pass can tint or scale it.
PbrSurf PbrSetup(vec3 albedo, vec3 f0, float metal, float rough, float NdotVraw) {
    PbrSurf s;
    s.NdotV = clamp(NdotVraw, 1.0e-4, 1.0);
    s.alpha = PbrAlpha(rough);
    s.a2 = s.alpha * s.alpha;
    s.f0 = f0;
    s.f90 = clamp(50.0 * max(f0.x, max(f0.y, f0.z)), 0.0, 1.0);
    s.visVBase = sqrt(s.NdotV * s.NdotV * (1.0 - s.a2) + s.a2);
    float g = clamp((1.0 / 18.0) * log2(2.0 / s.a2 - 1.0), 0.0, 1.0);
    s.chanFdV = 1.0 - 0.75 * PbrPow5(1.0 - s.NdotV);
    s.chanFdMix = clamp(2.2 * g - 0.5, 0.0, 1.0);
    s.chanFbScale = (34.5 * g - 59.0) * g + 24.5;
    s.chanFbExp = -max(73.2 * g - 21.2, 8.9);
    vec3 dfg = PbrDfg(s.NdotV, rough);
    float ess = max(dfg.x + dfg.y, 1.0e-3);
    s.specScale = vec3(1.0) + f0 * (1.0 / ess - 1.0);
    s.envSpec = (f0 * dfg.x + vec3(s.f90 * dfg.y)) * s.specScale;
    vec3 kD = max(vec3(1.0) - s.envSpec, vec3(0.0)) * (1.0 - metal);
    s.diffuse = albedo * kD * dfg.z;
    return s;
}

// Chan 2018 ("Material Advances in Call of Duty: WWII") diffuse shape, times pi, using hoisted per-pixel scalars.
float PbrDiffuseShapeSurf(PbrSurf s, float NdotL, float VdotH, float NdotH) {
    float f0 = VdotH + PbrPow5(1.0 - VdotH);
    float fdL = 1.0 - 0.75 * PbrPow5(1.0 - NdotL);
    float fd = mix(f0, s.chanFdV * fdL, s.chanFdMix);
    float fb = s.chanFbScale * VdotH * exp2(s.chanFbExp * sqrt(NdotH));
    return max(fd + fb, 0.0);
}

// Chan 2018 diffuse shape, times pi (unhoisted signature preserved for direct/standalone callers).
float PbrDiffuseShape(float a2, float NdotV, float NdotL, float VdotH, float NdotH) {
    float g = clamp((1.0 / 18.0) * log2(2.0 / a2 - 1.0), 0.0, 1.0);
    float f0 = VdotH + PbrPow5(1.0 - VdotH);
    float fdV = 1.0 - 0.75 * PbrPow5(1.0 - NdotV);
    float fdL = 1.0 - 0.75 * PbrPow5(1.0 - NdotL);
    float fd = mix(f0, fdV * fdL, clamp(2.2 * g - 0.5, 0.0, 1.0));
    float fb = ((34.5 * g - 59.0) * g + 24.5) * VdotH * exp2(-max(73.2 * g - 21.2, 8.9) * sqrt(NdotH));
    return max(fd + fb, 0.0);
}

// Highlight for a light direction, times pi, without N.L. areaNorm: (alpha / alpha')^2 for a light with a size, else 1.
// sinNH2: 1 - N.H^2 taken from the cross product, which keeps its precision where N.H is within a few bits of 1 (a smooth
// surface's peak; 1 - N.H * N.H in 32-bit floats loses it there).
vec3 PbrSpecularLobe(PbrSurf s, float NdotL, float NdotH, float sinNH2, float VdotH, float areaNorm) {
    float d = sinNH2 + s.a2 * NdotH * NdotH;
    float dPi = s.a2 / max(d * d, 1.0e-13);
    float visV = NdotL * s.visVBase;
    float visL = s.NdotV * sqrt(NdotL * NdotL * (1.0 - s.a2) + s.a2);
    float vis = 0.5 / max(visV + visL, 1.0e-7);
    vec3 fres = s.f0 + (vec3(s.f90) - s.f0) * PbrPow5(1.0 - VdotH);
    return fres * s.specScale * (dPi * vis * areaNorm);
}

// Horizon & Lagarde 2014 Specular Occlusion helpers for IBL (Phase 4).
float PbrHorizonOcc(vec3 R, vec3 Nw) {
    float h = clamp(1.0 + 1.3 * dot(R, Nw), 0.0, 1.0);
    return h * h;
}
float PbrSpecularOcc(float NdotV, float ao, float rough) {
    return clamp(pow(NdotV + ao, exp2(-16.0 * rough - 1.0)) - 1.0 + ao, 0.0, 1.0);
}

// The two lobes of one light, each already times its N.L. Lspec: the direction the highlight is taken from (L itself for a
// point light, the representative point for one with a size).
struct PbrLobes {
    vec3 diffuse;
    vec3 specular;
};

PbrLobes PbrDirectLobes(PbrSurf s, vec3 N, vec3 V, vec3 L, vec3 Lspec, float areaNorm) {
    PbrLobes o;
    o.diffuse = vec3(0.0);
    o.specular = vec3(0.0);
    float NdotL = dot(N, L);
    if (NdotL > 0.0) {
        vec3 H = PbrNormalize(V + L);
        float NdotH = clamp(dot(N, H), 0.0, 1.0);
        float VdotH = clamp(dot(V, H), 0.0, 1.0);
        o.diffuse = s.diffuse * (PbrDiffuseShapeSurf(s, min(NdotL, 1.0), VdotH, NdotH) * NdotL);
    }
    float NdotLs = dot(N, Lspec);
    if (NdotLs > 0.0) {
        vec3 Hs = PbrNormalize(V + Lspec);
        float NdotHs = clamp(dot(N, Hs), 0.0, 1.0);
        float VdotHs = clamp(dot(V, Hs), 0.0, 1.0);
        vec3 NxH = cross(N, Hs);
        o.specular = PbrSpecularLobe(s, min(NdotLs, 1.0), NdotHs, dot(NxH, NxH), VdotHs, areaNorm) * NdotLs;
    }
    return o;
}

vec3 PbrDirect(PbrSurf s, vec3 N, vec3 V, vec3 L) {
    PbrLobes o = PbrDirectLobes(s, N, V, L, L, 1.0);
    return o.diffuse + o.specular;
}

// Diffuse alone (a surface the game draws without a highlight keeps none): the Chan shape with kD = 1 - metal.
vec3 PbrDiffuseOnly(vec3 albedo, float metal, float rough, vec3 N, vec3 V, vec3 L) {
    float NdotL = dot(N, L);
    if (!(NdotL > 0.0)) return vec3(0.0);
    float NdotV = clamp(dot(N, V), 1.0e-4, 1.0);
    float alpha = PbrAlpha(rough);
    vec3 H = PbrNormalize(V + L);
    float shape = PbrDiffuseShape(alpha * alpha, NdotV, min(NdotL, 1.0), clamp(dot(V, H), 0.0, 1.0), clamp(dot(N, H), 0.0, 1.0));
    return albedo * ((1.0 - metal) * PbrDfg(NdotV, rough).z * shape * NdotL);
}

// Karis 2013 representative point of a sphere light: the point of the sphere closest to the mirror ray. toLight: surface to
// the light's centre, not normalised.
vec3 PbrSphereSpecDir(vec3 N, vec3 V, vec3 toLight, float radius) {
    vec3 r = reflect(-V, N);
    vec3 centerToRay = r * dot(toLight, r) - toLight;
    float len = sqrt(max(dot(centerToRay, centerToRay), 1.0e-12));
    return PbrNormalize(toLight + centerToRay * clamp(radius / len, 0.0, 1.0));
}

// (alpha / alpha')^2 for a light that spans sinHalfAngle (radius / distance for a sphere, the angular radius for the sun).
float PbrAreaNorm(float alpha, float sinHalfAngle) {
    float ratio = alpha / clamp(alpha + 0.5 * sinHalfAngle, 1.0e-4, 1.0);
    return ratio * ratio;
}

vec3 PbrDirectSphere(PbrSurf s, vec3 N, vec3 V, vec3 toLight, float dist, float radius) {
    vec3 L = toLight * (1.0 / dist);
    PbrLobes o = PbrDirectLobes(s, N, V, L, PbrSphereSpecDir(N, V, toLight, radius), PbrAreaNorm(s.alpha, radius / dist));
    return o.diffuse + o.specular;
}

// The sun: a disc of angular radius sunRadius (radians). L: to its centre, normalised.
PbrLobes PbrSunLobes(PbrSurf s, vec3 N, vec3 V, vec3 L, float sunRadius) {
    return PbrDirectLobes(s, N, V, L, PbrSphereSpecDir(N, V, L, sunRadius), PbrAreaNorm(s.alpha, sunRadius));
}

// Charlie cloth sheen (Estevez & Kulla 2017, times pi) + Neubelt visibility.
float PbrCharlieD(float alpha, float NdotH) {
    float invA = 1.0 / max(alpha, 0.02);
    float cos2h = NdotH * NdotH;
    float sin2h = max(1.0 - cos2h, 0.0078125);
    return (2.0 + invA) * pow(sin2h, invA * 0.5) * 0.5;
}

float PbrSheenNeubeltV(float NdotV, float NdotL) {
    return 1.0 / max(4.0 * (NdotL + NdotV - NdotL * NdotV), 1.0e-5);
}

float PbrSheenDirAlbedo(float cosTheta, float alpha) {
    float x = 1.0 - clamp(cosTheta, 0.0, 1.0);
    float x2 = x * x;
    float t = clamp(alpha, 0.02, 1.0);
    float e0 = mix(0.05, 0.24, t);
    return clamp(e0 + (0.65 - e0) * (x2 * x), 0.0, 0.85);
}

float PbrClothSheenAtten(vec3 sheenCol, float sheenRough, float NdotV, float NdotL) {
    float alpha = clamp(sheenRough * sheenRough, 0.04, 1.0);
    float maxC = max(sheenCol.x, max(sheenCol.y, sheenCol.z));
    float eMax = max(PbrSheenDirAlbedo(NdotV, alpha), PbrSheenDirAlbedo(NdotL, alpha));
    return clamp(1.0 - maxC * eMax, 0.0, 1.0);
}

vec3 PbrClothSheenLobe(vec3 sheenCol, float sheenRough, vec3 N, vec3 V, vec3 L) {
    float NdotL = dot(N, L);
    if (!(NdotL > 0.0)) return vec3(0.0);
    float NdotV = clamp(dot(N, V), 1.0e-4, 1.0);
    vec3 H = PbrNormalize(V + L);
    float NdotH = clamp(dot(N, H), 0.0, 1.0);
    float alpha = clamp(sheenRough * sheenRough, 0.04, 1.0);
    float dPi = PbrCharlieD(alpha, NdotH);
    float vis = PbrSheenNeubeltV(NdotV, min(NdotL, 1.0));
    return sheenCol * (dPi * vis * NdotL);
}

// Unified dielectric coat (GGX + height-correlated Smith + Schlick Fresnel, times pi).
float PbrCoatFresnel(float coatF0, float VdotH) {
    return coatF0 + (1.0 - coatF0) * PbrPow5(1.0 - clamp(VdotH, 0.0, 1.0));
}

float PbrCoatViewTransmittance(float coatF0, float coatWeight, float NdotV) {
    return clamp(1.0 - clamp(coatWeight, 0.0, 1.0) * PbrCoatFresnel(coatF0, clamp(NdotV, 0.0, 1.0)), 0.0, 1.0);
}

float PbrCoatLobeH(float coatF0, float coatRough, float NdotVraw, float NdotLraw, float NdotH, float sinNH2, float VdotH, float areaNorm) {
    if (!(NdotLraw > 0.0)) return 0.0;
    float NdotV = clamp(NdotVraw, 1.0e-4, 1.0);
    float NdotL = min(NdotLraw, 1.0);
    float alpha = PbrAlpha(coatRough);
    float a2 = alpha * alpha;
    float d = sinNH2 + a2 * NdotH * NdotH;
    float dPi = a2 / max(d * d, 1.0e-13);
    float visV = NdotL * sqrt(NdotV * NdotV * (1.0 - a2) + a2);
    float visL = NdotV * sqrt(NdotL * NdotL * (1.0 - a2) + a2);
    float vis = 0.5 / max(visV + visL, 1.0e-7);
    float Fc = PbrCoatFresnel(coatF0, VdotH);
    return Fc * dPi * vis * areaNorm * NdotLraw;
}

float PbrCoatLobe(float coatF0, float coatRough, float NdotVraw, vec3 Nc, vec3 V, vec3 Lspec, float areaNorm) {
    float NdotL = dot(Nc, Lspec);
    if (!(NdotL > 0.0)) return 0.0;
    vec3 H = PbrNormalize(V + Lspec);
    float NdotH = clamp(dot(Nc, H), 0.0, 1.0);
    float VdotH = clamp(dot(V, H), 0.0, 1.0);
    vec3 NxH = cross(Nc, H);
    return PbrCoatLobeH(coatF0, coatRough, NdotVraw, NdotL, NdotH, dot(NxH, NxH), VdotH, areaNorm);
}

#endif
