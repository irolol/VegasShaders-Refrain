// AAA Physically Based Depth of Field (Vulkan Compute + GPU-Driven Indirect Hybrid Gather/Scatter).
// Shared std140 UBO, compact push constants, thin-lens camera optics (focal length, f-stop, sensor size,
// crop factor, lens breathing, exact magnification), viewmodel/ADS/Pip-Boy masks, reversible HDR knee,
// analytical aperture diaphragm SDF (blades, curvature, rotation, anamorphic squeeze, two-circle cat-eye
// pupil clipping, bokeh distortion, energy-normalized spherical aberration, onion rings, axial LoCA,
// and Fraunhofer aperture diffraction).
#include "Common.glsl"

// Shared UBO (480 bytes exact, std140, set = 2, binding = 0)
layout(set = 2, binding = 0, std140) uniform PbrDofUniforms {
    mat4 viewTransform;       // 0:   current camera view matrix
    mat4 projTransform;       // 64:  current unjittered projection matrix
    mat4 prevViewTransform;   // 128: previous frame view matrix
    vec4 prevProjection;      // 192: x = prevProj._11, y = prevProj._22, z = objMotionValid (0/1), w = temporalWeight (0..0.95)
    vec4 cameraDelta;         // 208: xyz = camPos - prevCamPos, w = dynamicScale (0.5..1.0)
    vec4 res;                 // 224: xy = full (W, H), zw = inv full (1/W, 1/H)
    vec4 halfRes;             // 240: xy = half (hW, hH), zw = inv half (1/hW, 1/hH)
    vec4 tileRes;             // 256: xy = tile (tW, tH), zw = inv tile (1/tW, 1/tH)
    vec4 lens;                // 272: x = focalLength (m), y = effective f-stop N, z = effective sensorWidth (m), w = maxCoC (full-res px)
    vec4 focus;               // 288: x = smoothAlpha, y = minFocus (m), z = maxFocus (m), w = manualFocus (m, <=0 auto)
    vec4 depthCfg;            // 304: x = world nearZ, y = farZ, z = vmNearZ, w = reversedDepth (1/0)
    vec4 jitter;              // 320: xy = post-resolve depth jitter UV, z = nearBlurScale, w = farBlurScale
    vec4 weapon;              // 336: x = hipWeaponBlur, y = adsBlend, z = adsWeaponBlur, w = adsClearRadius
    vec4 pipboy;              // 352: x = pipboyBlend, y = pipboyBlur, z = pipboyFocus (m), w = flags bitmask
    vec4 aperture;            // 368: x = blades (0 or 5..9), y = bladeCurvature (0..1), z = apertureRotation (rad), w = anamorphicSqueeze (1..2)
    vec4 optics;              // 384: x = catEye (0..1), y = pupilClipping (0..1), z = opticalVignetting (0..1), w = lensBreathing (0..1)
    vec4 aberrations;         // 400: x = sphericalAberration (-1..1), y = chromaticAberration (0..1), z = onionRing (0..1), w = bokehDistortion (-0.5..0.5)
    vec4 hdr;                 // 416: x = highlightBoost (0..2), y = scatterThreshold (0.4..4.0), z = scatterIntensity (0..3), w = diffraction (0..1)
    vec4 quality;             // 432: x = preset (0=Perf, 1=High, 2=Cinematic), y = maxSprites, z = focusDeadband (diopters), w = frameIndex (0..63)
    vec4 distant;             // 448: x = distantStart, y = distantEnd, z = distantStrength, w = aspectRatio (W/H)
    vec4 worldRect;           // 464: xy = raw world depth active rect scale, zw = raw vm depth active rect scale
} u;

// Compact push constants (32 bytes)
layout(push_constant) uniform PbrDofPush {
    uint  linearIdx;          // 0:  LINEAR / CLAMP sampler heap index
    uint  pointIdx;           // 4:  POINT / CLAMP sampler heap index
    uint  passMode;           // 8:  sub-pass / DebugView (0..12)
    uint  flags;              // 12: auxiliary flags
    uint  dimX;               // 16: dispatch width
    uint  dimY;               // 20: dispatch height
    float aux0;               // 24
    float aux1;               // 28
} pc;

// Shared SSBO structs (std430)
struct PbrFocusData {
    float focusMeters;        // smoothed focus distance (m)
    float focusDiopter;       // smoothed 1/focusMeters (m^-1)
    float prevFocusMeters;    // previous frame focus distance (m)
    float focusVelocity;      // |deltaDiopter| (for temporal attenuation on focus racks)
    float targetMeters;       // raw autofocus target (m)
    float effectiveFocal;     // focal length after lens breathing (m)
    float magnification;      // optical magnification m = f_eff / (S1 - f_eff)
    float pad0;
};

struct PbrBokehSprite {
    vec2  posHalf;            // half-res pixel center
    float cocFull;            // signed CoC in full-res px (<0 near, >0 far)
    float depthM;             // linear depth in meters
    vec3  energy;             // extracted linear HDR RGB radiance
    float highlight;          // normalized highlight strength [0..1]
    vec2  screenUV;           // screen UV [0..1] for off-axis optics
    vec2  pad;
}; // 48 bytes

#define PBR_LINEAR NVR_SAMPLER(pc.linearIdx)
#define PBR_POINT  NVR_SAMPLER(pc.pointIdx)

const float UnitsPerMeter = 70.0;
const float MetersPerUnit = 1.0 / 70.0;
const float PI            = 3.14159265359;
const float TWO_PI        = 6.28318530718;

// Unpack u.pipboy.w bitmask cleanly (bit0=firstPerson, bit1=distantBlur, bit2=resetFocus, bit3=resetTemporal, bit4=scatterEnabled)
uint PbrFlags()           { return uint(u.pipboy.w + 0.5); }
bool FlagFirstPerson()    { return (PbrFlags() & 1u)  != 0u; }
bool FlagDistantBlur()    { return (PbrFlags() & 2u)  != 0u; }
bool FlagResetFocus()     { return (PbrFlags() & 4u)  != 0u; }
bool FlagResetTemporal()  { return (PbrFlags() & 8u)  != 0u; }
bool FlagScatterEnabled() { return (PbrFlags() & 16u) != 0u; }

float PbrViewZFromRaw(float raw, float nearZ, float farZ) {
    float span = farZ - nearZ;
    float vz = u.depthCfg.w > 0.5
        ? (nearZ * farZ / max(nearZ + raw * span, 1.0e-6))
        : (nearZ * farZ / max(farZ - raw * span, 1.0e-6));
    return clamp(vz, nearZ, farZ);
}

bool PbrIsViewModelRaw(float vmRaw) {
    return u.depthCfg.w > 0.5 ? (vmRaw > 0.0) : (vmRaw < 0.99999);
}

// Reconstruct linear world depth (game units) from CombineDepth (R32F) and raw ViewModel depth (INTZ).
void PbrSampleDepth(texture2D t_combinedDepth, texture2D t_vmDepth, vec2 uv,
                    out float depthUnits, out bool isVm, out float vmUnits) {
    vec2 duv = clamp(uv - u.jitter.xy, vec2(0.0), vec2(1.0));
    depthUnits = textureLod(sampler2D(t_combinedDepth, PBR_POINT), duv, 0.0).x * u.depthCfg.y;
    vec2 vuv = clamp(duv * u.worldRect.zw, vec2(0.0), max(u.worldRect.zw, vec2(1.0e-4)));
    float vmRaw = textureLod(sampler2D(t_vmDepth, PBR_POINT), vuv, 0.0).x;
    isVm = PbrIsViewModelRaw(vmRaw);
    vmUnits = isVm ? PbrViewZFromRaw(vmRaw, max(u.depthCfg.z, 1.0e-3), u.depthCfg.y) : u.depthCfg.y;
}

// Effective focal length with physical internal-focusing lens breathing:
// At close focus distance S1, effective focal length shifts subtly: f_eff = f / (1 + breathing * f / (S1 - f)).
float PbrEffectiveFocal(float fBase, float focusMeters) {
    float S1 = max(focusMeters, fBase + 0.08);
    float mBase = fBase / max(S1 - fBase, 0.05);
    return fBase / (1.0 + u.optics.w * mBase);
}

// Exact thin-lens signed optical Circle of Confusion in full-resolution pixels:
//   c_sensor = A * m * (S2 - S1) / S2,  where A = f_eff / N,  m = f_eff / (S1 - f_eff)
//   cocPx    = (c_sensor / W_sensor_eff) * W_screen
//   coc < 0: foreground (near-field); coc > 0: background (far-field); coc = 0: in-focus.
float PbrComputeSignedCoC(vec2 uv, float depthUnits, bool isVm, float vmUnits, float focusMeters) {
    float N = max(u.lens.y, 0.7);
    float maxCoC = max(u.lens.w, 1.0);
    float pipBlend = saturate(u.pipboy.x);

    // 1. Pip-Boy open: 3D Pip-Boy & arm stay 100% razor-sharp; world blurs behind at arm's length.
    if (pipBlend > 0.001 && isVm) {
        return 0.0;
    }

    float effFocus = mix(focusMeters, u.pipboy.z, pipBlend);
    float f = PbrEffectiveFocal(u.lens.x, effFocus);
    float S1 = max(effFocus, f + 0.05);
    float A = f / N;                               // entrance pupil diameter (m)
    float m = f / max(S1 - f, 1.0e-4);             // thin-lens optical magnification
    float sensorScale = u.res.x / max(u.lens.z, 0.001);

    // 2. First-person weapon & hands (non-Pip-Boy):
    if (isVm && FlagFirstPerson()) {
        float ads = saturate(u.weapon.y);
        float wBlur = mix(u.weapon.x, u.weapon.z, ads);
        if (wBlur <= 0.001) return 0.0;

        float vmMeters = max(vmUnits * MetersPerUnit, 0.05);
        float cocM = (A * m) * ((vmMeters - S1) / vmMeters);
        float cocPx = cocM * sensorScale;
        // WeaponBlur / AdsWeaponBlur have dedicated 0..1 sliders independent of world NearBlur.
        cocPx = min(cocPx, 0.0) * wBlur;

        if (ads > 0.001) {
            float centerDist = length((uv - vec2(0.5)) * vec2(u.distant.w, 1.0));
            float clearR = max(u.weapon.w, 0.02);
            float sightGuard = smoothstep(clearR * 0.55, clearR * 1.45, centerDist);
            cocPx *= mix(1.0, sightGuard, ads);
        }
        return clamp(cocPx, -maxCoC, 0.0);
    }

    // 3. World pixel: exact thin-lens optical CoC.
    float pixelMeters = max(depthUnits * MetersPerUnit, 0.05);
    float cocM = (A * m) * ((pixelMeters - S1) / pixelMeters);
    float cocPx = cocM * sensorScale;

    float farMul  = mix(u.jitter.w, u.jitter.w * u.pipboy.y, pipBlend);
    float nearMul = mix(u.jitter.z, u.jitter.z * u.pipboy.y, pipBlend);
    cocPx *= (cocPx < 0.0) ? nearMul : farMul;

    // Optional DistantBlur floor for far terrain/LOD (skips sky pixels at farZ).
    if (FlagDistantBlur() && u.distant.z > 0.001 && depthUnits < u.depthCfg.y * 0.995) {
        float distT = saturate((depthUnits - u.distant.x) / max(u.distant.y - u.distant.x, 1.0));
        float distCoC = distT * distT * 3.5 * u.distant.z * (u.res.y / 1080.0);
        cocPx = max(cocPx, distCoC);
    }

    return clamp(cocPx, -maxCoC, maxCoC);
}

// Reversible rational HDR knee (Jimenez/Frostbite style):
//   Forward: L_hdr = L / (1 - k * min(L, 0.98))
//   Inverse: L_ldr = L_hdr / (1 + k * L_hdr)
// Preserves flat walls & sky 100% identically while giving bright lamps/neon physical HDR bokeh energy!
float PbrHdrKneeK() {
    return saturate(u.hdr.x * 0.44); // HighlightBoost 0..2 -> k in [0..0.88] (up to ~8.3x highlight energy)
}

vec3 PbrExpandHDR(vec3 lin) {
    lin = max(lin, vec3(0.0));
    float k = PbrHdrKneeK();
    if (k <= 0.001) return lin;
    float L = luma(lin);
    float denom = max(1.0 - k * min(L, 0.98), 0.08);
    return lin / denom;
}

vec3 PbrCompressHDR(vec3 hdr) {
    hdr = max(hdr, vec3(0.0));
    float k = PbrHdrKneeK();
    if (k <= 0.001) return hdr;
    float L = luma(hdr);
    return hdr / (1.0 + k * L);
}

// Karis reversible luma weight for firefly-free prefiltering.
float PbrKarisWeight(vec3 c) {
    return 1.0 / (1.0 + luma(max(c, vec3(0.0))));
}

// Interleaved Gradient Noise (Jimenez 2014) animated across frames for temporal convergence.
float PbrIGN(vec2 pixel) {
    pixel += mod(u.quality.w, 64.0) * 5.588238;
    return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}

vec2 PbrRotate2D(vec2 p, float a) {
    float c = cos(a), s = sin(a);
    return vec2(c * p.x - s * p.y, s * p.x + c * p.y);
}

// Physical aperture diaphragm distance in normalized disc space (0 at center, 1 on aperture boundary).
// Incorporates: custom blade count (0=circle, 5..9=polygon), blade curvature (0=straight..1=round),
// aperture rotation, anamorphic squeeze, optical bokeh distortion, and two-circle cat-eye pupil clipping!
float PbrApertureSDF(vec2 p, vec2 screenUV, out float pupilVis) {
    // 1. Anamorphic horizontal squeeze: squeeze > 1 compresses X so bokeh becomes a tall cinematic oval.
    float sq = max(u.aperture.w, 1.0);
    p.x *= sq;

    // 2. Optical bokeh distortion toward frame borders (radial pincushion/barrel warp).
    vec2 fromCenter = (screenUV - vec2(0.5)) * 2.0;
    float edgeR = length(fromCenter);
    vec2 radAxis = (edgeR > 0.001) ? (fromCenter / edgeR) : vec2(1.0, 0.0);
    float distAmt = u.aberrations.w;
    if (abs(distAmt) > 0.001 && edgeR > 0.02) {
        float proj = dot(p, radAxis);
        vec2 tang = p - radAxis * proj;
        float warp = 1.0 + distAmt * 0.45 * saturate(edgeR * edgeR);
        p = radAxis * (proj * warp) + tang / max(warp, 0.5);
    }

    // 3. Cat's-eye radial compression + two-circle mechanical pupil clipping (entrance/exit barrel intersection).
    float wideOpen = saturate((5.6 - u.lens.y) / 4.2); // stronger when wide open (f/1.4-2.8), fades stopped down
    float catAmt = u.optics.x * (0.45 + 0.55 * wideOpen);
    if (catAmt > 0.001 && edgeR > 0.02) {
        float radialSqueeze = 1.0 / max(1.0 - catAmt * 0.40 * saturate(edgeR * edgeR), 0.35);
        float proj = dot(p, radAxis);
        p += radAxis * (proj * (radialSqueeze - 1.0));
    }

    pupilVis = 1.0;
    float clipAmt = u.optics.y * (0.45 + 0.55 * wideOpen);
    if (clipAmt > 0.001 && edgeR > 0.04) {
        float shift = clipAmt * 0.58 * saturate(edgeR);
        float dClip = length(p + radAxis * shift);
        pupilVis = smoothstep(1.04, 0.90, dClip);
    }

    // 4. Rotate into diaphragm blade frame & evaluate curved polygonal distance.
    vec2 pr = PbrRotate2D(p, u.aperture.z);
    float r = length(pr);
    float blades = u.aperture.x;
    if (blades >= 4.5) {
        float sector = TWO_PI / blades;
        float halfSector = 0.5 * sector;
        float a = mod(atan(pr.y, pr.x) + TWO_PI, sector) - halfSector;
        float dPoly = r * cos(a) / max(cos(halfSector), 0.25);
        // Blade curvature blends smoothly from crisp straight polygon (0) to circular diaphragm (1).
        return mix(dPoly, r, saturate(u.aperture.y));
    }
    return r;
}

// Effective normalized area of the configured aperture relative to a unit circle (for energy conservation).
float PbrApertureAreaFactor() {
    float blades = u.aperture.x;
    float unitArea = PI;
    if (blades >= 4.5) {
        float polyArea = 0.5 * blades * sin(TWO_PI / blades);
        unitArea = mix(polyArea, PI, saturate(u.aperture.y));
    }
    return unitArea / max(u.aperture.w, 1.0);
}

// Energy-normalized spherical aberration & onion-ring radial kernel profile on normalized radius d in [0..1].
// Preserves integral(2*r*f(r) dr, 0..1) == 1.0 so bokeh discs never darken or brighten artificially.
float PbrBokehRadialProfile(float d, float signedCoC, float radiusPx) {
    float sa = u.aberrations.x;
    // Physically realistic: near-field exhibits subtle opposing spherical aberration to far-field.
    float effSA = (signedCoC >= 0.0) ? sa : (-sa * 0.45);
    float d2 = d * d;
    float prof = 1.0;
    if (effSA > 0.001) {
        // Overcorrected: crisp bright rim, softer center (exact unit integral)
        prof = (1.0 - 0.65 * effSA) + 1.30 * effSA * d2;
    } else if (effSA < -0.001) {
        // Undercorrected: creamy bright center, soft Gaussian-like edge (exact unit integral)
        float t = -effSA;
        prof = (1.0 + 0.85 * t) - 1.70 * t * d2;
    }
    prof = max(prof, 0.08);

    // Concentric aspheric onion-ring modulation (only visible on out-of-focus discs > 3 px)
    float onionAmt = u.aberrations.z * smoothstep(3.0, 9.0, radiusPx);
    if (onionAmt > 0.001) {
        float env = smoothstep(0.10, 0.30, d) * smoothstep(1.0, 0.86, d);
        prof *= 1.0 + onionAmt * 0.28 * sin(d * 25.13274) * env;
    }
    return max(prof, 0.04);
}

// Fraunhofer aperture-blade diffraction spikes for bright highlights.
// Even blade count N produces N spikes; odd blade count N produces 2*N spikes, rotated with the diaphragm.
float PbrDiffractionSpike(vec2 p, float highlightStr) {
    float diff = u.hdr.w;
    if (diff <= 0.001 || highlightStr <= 0.05) return 0.0;
    vec2 pr = PbrRotate2D(p, u.aperture.z);
    float r = length(pr);
    if (r < 0.15 || r > 2.6) return 0.0;
    float blades = u.aperture.x;
    float spikes = (blades < 4.5) ? 6.0 : ((mod(floor(blades + 0.5), 2.0) < 0.5) ? blades : (2.0 * blades));
    float angle = atan(pr.y, pr.x);
    float ray = abs(cos(angle * 0.5 * spikes));
    float sharpRay = pow(ray, 20.0);
    // Diffraction strengthens physically as aperture stops down (higher f-number)
    float fStopScale = 0.45 + 0.55 * smoothstep(2.0, 8.0, u.lens.y);
    float falloff = exp(-max(r - 0.55, 0.0) * 1.45) * smoothstep(0.15, 0.55, r);
    return sharpRay * falloff * diff * fStopScale * highlightStr * 0.95;
}

// Map concentric disk sample (r in [0..1], theta in [0..2*pi)) for gather pass with full physical aperture optics.
vec2 PbrGatherApertureOffset(float r, float theta, vec2 uv, out float tapWeight) {
    float rotTheta = theta + u.aperture.z;
    float rad = r;
    float blades = u.aperture.x;
    if (blades >= 4.5) {
        float sector = TWO_PI / blades;
        float halfSector = 0.5 * sector;
        float a = mod(theta, sector) - halfSector;
        float polyScale = cos(halfSector) / max(cos(a), 0.25);
        rad *= mix(polyScale, 1.0, saturate(u.aperture.y));
    }
    vec2 dir = vec2(cos(rotTheta), sin(rotTheta)) * rad;

    // Anamorphic squeeze: compress horizontal axis for tall oval bokeh
    dir.x /= max(u.aperture.w, 1.0);

    // Off-axis cat's-eye compression, pupil clipping & optical bokeh distortion
    vec2 fromCenter = (uv - vec2(0.5)) * 2.0;
    float edgeR = length(fromCenter);
    tapWeight = 1.0;
    if (edgeR > 0.03) {
        vec2 radAxis = fromCenter / edgeR;
        float wideOpen = saturate((5.6 - u.lens.y) / 4.2);

        float catAmt = u.optics.x * (0.45 + 0.55 * wideOpen);
        if (catAmt > 0.001) {
            float squeeze = 1.0 - catAmt * 0.40 * saturate(edgeR * edgeR);
            float proj = dot(dir, radAxis);
            dir += radAxis * (proj * (squeeze - 1.0));
        }

        float clipAmt = u.optics.y * (0.45 + 0.55 * wideOpen);
        if (clipAmt > 0.001) {
            float shift = clipAmt * 0.58 * saturate(edgeR);
            float dClip = length(dir + radAxis * shift);
            tapWeight *= smoothstep(1.06, 0.88, dClip);
        }

        float distAmt = u.aberrations.w;
        if (abs(distAmt) > 0.001) {
            float proj = dot(dir, radAxis);
            vec2 tang = dir - radAxis * proj;
            float warp = 1.0 / max(1.0 + distAmt * 0.45 * saturate(edgeR * edgeR), 0.5);
            dir = radAxis * (proj * warp) + tang / max(warp, 0.5);
        }
    }
    return dir;
}

// Reproject current pixel's world position (with optional ObjectMotion delta) into previous frame UV.
// Matches FSRPrep.comp / TAA.glsl line-for-line.
vec3 PbrViewRayWorld(vec2 uv) {
    vec3 v = vec3(u.viewTransform[0][2], u.viewTransform[1][2], u.viewTransform[2][2]);
    v += (1.0 / u.projTransform[0][0] * (2.0 * uv.x - 1.0)) * vec3(u.viewTransform[0][0], u.viewTransform[1][0], u.viewTransform[2][0]);
    v += (-1.0 / u.projTransform[1][1] * (2.0 * uv.y - 1.0)) * vec3(u.viewTransform[0][1], u.viewTransform[1][1], u.viewTransform[2][1]);
    return v;
}

vec2 PbrReprojectUV(vec2 uv, float depthUnits, vec3 objDelta, out bool valid) {
    vec3 camVec = PbrViewRayWorld(uv) * depthUnits;
    if (u.prevProjection.z > 0.5) {
        camVec -= objDelta;
    }
    vec3 fromPrev = camVec + u.cameraDelta.xyz;
    vec3 prevRight   = vec3(u.prevViewTransform[0][0], u.prevViewTransform[1][0], u.prevViewTransform[2][0]);
    vec3 prevUp      = vec3(u.prevViewTransform[0][1], u.prevViewTransform[1][1], u.prevViewTransform[2][1]);
    vec3 prevForward = vec3(u.prevViewTransform[0][2], u.prevViewTransform[1][2], u.prevViewTransform[2][2]);
    float viewZ = dot(fromPrev, prevForward);
    if (viewZ <= 1.0e-3) {
        valid = false;
        return uv;
    }
    vec2 ndc = vec2(dot(fromPrev, prevRight) * u.prevProjection.x,
                    dot(fromPrev, prevUp) * u.prevProjection.y) / viewZ;
    vec2 prevUV = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    valid = all(greaterThanEqual(prevUV, vec2(0.001))) && all(lessThanEqual(prevUV, vec2(0.999)));
    return prevUV;
}

// YCoCg color space helpers for artifact-free temporal neighborhood variance clamping.
vec3 PbrRgbToYCoCg(vec3 c) {
    float Co = c.r - c.b;
    float t  = c.b + Co * 0.5;
    float Cg = c.g - t;
    float Y  = t + Cg * 0.5;
    return vec3(Y, Co, Cg);
}

vec3 PbrYCoCgToRgb(vec3 ycc) {
    float t = ycc.x - ycc.z * 0.5;
    float g = ycc.z + t;
    float b = t - ycc.y * 0.5;
    float r = b + ycc.y;
    return max(vec3(r, g, b), vec3(0.0));
}
