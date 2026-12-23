// UNOFFICIAL 2026-11-02 SpecularFromMap ([Shaders.PBR.Rmaos], on unless RMAOS_SPEC_OFF): the _rmaos map's alpha is the "specular level"
// of the Community Shaders True PBR layout, a multiplier on a non-metal's 0.04 reflectance (white = 0.04, as without it; metal takes
// its colour as before). Before PBR.hlsl, which reads PBR_DIELECTRIC_F0. RmaosRead sets RmaosSpecular; without a map it stays 1.
// Not in the 6-lamp interior shader (NVR_SLOT_TIGHT: at the slot count the driver refuses): 0.04 there, as before.
#if defined(RMAOS) && !defined(RMAOS_SPEC_OFF) && !defined(NVR_SLOT_TIGHT)
#define RMAOS_SPEC
static float RmaosSpecular = 1.0f;
#define PBR_DIELECTRIC_F0 (0.04f * RmaosSpecular)
#endif

// UNOFFICIAL 2026-11-05 VanillaBridge ([Shaders.PBR.Main] VanillaBridge, restart: VANILLA_BRIDGE_ON; VanillaBridgeAmount live, TESR_PBRData.x).
// The game draws an object's highlight as Blinn-Phong: mask x (N.H)^n x the light, where the mask is the normal map's alpha (a
// highlight STRENGTH, not a gloss map) and n the mesh's glossiness (NiMaterialProperty, the game's Toggles.z). NVR drew every
// highlight with GGX at F0 0.04 and a roughness of (1 - mask) or a material class's: the mask set the WIDTH, n was dropped and the
// strength was fixed, so authored glints (power armour, polished metal; n 30-100, mask 0.3-0.7) became faint wide sheens. The
// bridge gives the GGX highlight the authored one's width, peak and energy instead (derivation and measurements: effects\PBR\README.md):
//   width: Blinn-Phong (N.H)^n ~ exp(-n t^2 / 2) is the Beckmann lobe of alpha^2 = 2 / (n + 2) (Walter et al. 2007). GGX at that
//          alpha, peak matched (below), has 0.77-0.91 of Blinn-Phong's half width and 1.04-1.20 x its energy for n 2-200 (GGX: a
//          narrower core, longer tails). An exact energy match would need alpha^2 = (1.7-1.9) / (n + 2) and narrows the core to 0.73;
//          the least-squares shape fit is (1.9-2.6) / (n + 2): 2 sits between them.
//   peak:  GGX lit and seen head-on returns D(1) x F x Vis x N.L x pi = F / (4 alpha^2) of the light (Vis = 1/4, both Smith terms),
//          the game's returns mask: F0 = 4 alpha^2 x mask = 8 mask / (n + 2) (at most 1). Normalised Blinn-Phong would need
//          (n + 8) / (8 pi); the game's lobe is not normalised, which is why F0 falls as n rises: a sharp lobe of the same peak holds
//          less energy.
//   mask:  used as it is, not decoded: with linear lighting the game's gamma-space sum (albedo + mask) x light is matched on
//          average over albedo 0.05-0.6 and mask 0.05-1 (mean error +0.004 of full scale; decoding the mask: -0.14).
// Only the highlight takes the bridged F0; the diffuse keeps the dielectric's (1 - F) share (PBR.hlsl PBR_SPEC_FRESNEL), so surfaces
// keep their diffuse light. Metal keeps the bridged strength, tinted by its colour's hue. Where the mask is (nearly) 0 the game drew
// no highlight and the old roughness and F0 fill the gap (BridgeT ramps over mask 0-0.04): matte surfaces are unchanged. An _rmaos map
// (RMAOS_ACTIVE) decides on its own, as before; a material class with authored=replace (MaterialRules.h) keeps its rule's look.
// Compiled in only where the template defines NVR_VANILLA_BRIDGE (the highlight-drawing object and parallax pixel shaders that know n);
// VanillaBridgeAmount 0 gives the old values exactly (lerp by 0).
#ifdef NVR_VANILLA_BRIDGE
static float BridgeT = 0.0f;		// how much the vanilla data decides this pixel's highlight (BridgeSetup)
static float BridgeF0 = 0.04f;		// the authored highlight's reflectance, 8 mask / (n + 2)
static float BridgeRough = 1.0f;	// its roughness, (2 / (n + 2))^(1/4) (GGX() takes roughness^4 = alpha^2)
static float BridgeTMap = 0.0f;	// VanillaBridgeOverMaps: BridgeT where an _rmaos map is active (applied after the map's roughness)
static float BridgeRoughW = 0.0f;
#define BRIDGE_OVER_MAP(r) lerp((r), BridgeRough, BridgeTMap)
#ifndef PBR_DIELECTRIC_F0
    #define PBR_DIELECTRIC_F0 0.04f
#endif
// The highlight's F0 (before Reflectivity): the old one where BridgeT is 0, the authored strength where it is 1 (metal: tinted by
// its colour's hue, normalised to its brightest channel, so the strength stays the authored one).
// UNOFFICIAL 2026-11-06 VanillaBridgeDielectricMax ([Shaders.PBR.Main], restart: VANILLA_BRIDGE_DIELECTRIC_MAX, defined only below 1;
// report: cliffs and other rough stone very shiny). Matching the game's peak gives F0 = 8 mask / (n + 2): a WIDE authored lobe (low
// glossiness n, about 10 on many meshes) with a bright mask (or a normal map with no alpha, which reads as 1) came out at F0 0.3-0.7 on
// rock, concrete, wood and plaster, near a metal's, spread over a broad sheen. Non-metal surfaces reflect 2-8 % head-on, so the non-metal
// share of the bridged strength is capped there; metal keeps the full authored strength (power armour's glints are its metal share).
// Sharp authored glints (high n) are under the cap anyway (n 100, mask 0.5: 0.04), so they are unchanged.
// UNOFFICIAL 2026-11-20: keep conductor F0 physically tied to baseColor (matching deferred passes) instead of dividing out luminance
// via hue = baseColor / max(baseColor) * BridgeF0, which made dark/blued weapon metals 5x-20x brighter than physical F0 and blew out
// viewmodel specular to desaturated gray/white when turning toward a light source.
float3 BridgeSpecF0(float3 baseColor, float metal) {
    const float3 plain = lerp(PBR_DIELECTRIC_F0, baseColor, metal);
    #ifdef VANILLA_BRIDGE_DIELECTRIC_MAX
        return lerp(plain, lerp(min(BridgeF0, VANILLA_BRIDGE_DIELECTRIC_MAX).xxx, baseColor, metal), BridgeT);
    #else
        return lerp(plain, lerp(BridgeF0.xxx, baseColor, metal), BridgeT);
    #endif
}
#define PBR_SPEC_F0(baseColor, metal) BridgeSpecF0((baseColor), (metal))
#else
#define BRIDGE_OVER_MAP(r) (r)
#endif
#ifdef __INTELLISENSE__
    #include "Pointlights.hlsl"
    #include "PBR.hlsl"
    #include "SkyAmbient.hlsl"
#else
    #include "includes/Pointlights.hlsl"	// vanillaAtt
    #include "includes/PBR.hlsl"	// PBR, PBRSun, PBRDiffuse, PBRSpecular ...
    #include "includes/SkyAmbient.hlsl"	// SkyAmbientRadiance
#endif

// UNOFFICIAL linear lighting (Includes/LinearLight.hlsl): where a template defines LINEAR_LIGHTING the sky's colour is decoded
// too (LinColor); otherwise LinColor returns it unchanged.
#ifdef __INTELLISENSE__
    #include "LinearLight.hlsl"
#else
    #include "includes/LinearLight.hlsl"
#endif
#define LinSky(c) LinColor(c)

float4 TESR_PBRData : register(c32);	// x VanillaBridgeAmount (2026-11-05; was the unused Metallicness), y roughness scale, z light scale, w ambient scale
float4 TESR_PassRedirect : register(c210);	// UNOFFICIAL ExactPassSums (core/PassSums.h): x 1 = this added pass draws into NVR's buffer, linear
float4 TESR_PBRExtraData : register(c33);	// x saturation, y sky strength, z sky directionality, w metal fade distance
#if !defined(NVR_SLOT_TIGHT)
float4 NVR_OuterLodClip : register(c95);	// UNOFFICIAL OuterRingLod: camera-relative XY rect (minX, minY, maxX, maxY) clipping overlapping Object LOD
#endif
// UNOFFICIAL 2026-10-17 LinearPreDecode (ObjectTemplate.hlsl LIN_PREDECODED): the strengths LinScale would decode per pixel, decoded
// once per frame on the CPU (PBR.cpp); otherwise the same LinScale calls as before.
// UNOFFICIAL 2026-11-23 DecoupleGlowMaps: w carries linear GlowScale + 1e-4 (> 0 when on; 0 = legacy additive glow at 1.0x).
float4 TESR_LinearScales : register(c168); // x LinScale(TESR_PBRData.z), y LinScale(TESR_PBRData.w), z LinScale(TESR_PBRExtraData.y), w GlowScale
#ifdef LIN_PREDECODED
#define LIN_SCALE_LIGHT TESR_LinearScales.x
#define LIN_SCALE_AMBIENT TESR_LinearScales.y
#define LIN_SCALE_SKY TESR_LinearScales.z
#else
#define LIN_SCALE_LIGHT LinScale(TESR_PBRData.z)
#define LIN_SCALE_AMBIENT LinScale(TESR_PBRData.w)
#define LIN_SCALE_SKY LinScale(SKY_AMBIENT_STRENGTH)
#endif
float GlowDecoupleMask(float3 glowRaw) {
    return TESR_LinearScales.w > 0.0f ? saturate(max(glowRaw.r, max(glowRaw.g, glowRaw.b))) : 0.0f;
}
float GlowScaleFactor() {
    return TESR_LinearScales.w > 0.0f ? max(TESR_LinearScales.w - 1e-4f, 0.0f) : 1.0f;
}

// UNOFFICIAL material rules ([Shaders.PBR.MaterialRules], core/MaterialRules.h): the class of the texture being drawn, from
// the editable table NewVegasReloaded.dll.materials.txt, written by NVR before each object (Render.cpp MaterialRulesDraw).
// Read only where MATERIAL_RULES is defined (ObjectTemplate). While TESR_MaterialRule.x is 0 (rules off, or no rule for
// the texture) every function below returns exactly what it did without the rules.
#ifdef MATERIAL_RULES
float4 TESR_MaterialRule  : register(c197); // x: 1 a rule applies, y: metal strength (0 = none), z: 2 = all metal (else the guess), w: reflections multiplier
float4 TESR_MaterialRough : register(c198); // x/y: roughness where the highlight mask is full / bare (x < 0: the global roughness), z: 1 DebugView
float4 TESR_MaterialTint  : register(c199); // rgb: the class's DebugView colour
#endif

// UNOFFICIAL 2026-10-14 _rmaos maps ([Shaders.PBR.Rmaos], Render.cpp RmaosDraw): where a texture has a <name>_rmaos.dds (the
// Community Shaders "True PBR" layout: r roughness, g metallic, b ambient occlusion with white = none, a specular level), NVR binds
// it on s2 (no object shader samples s2, and the game binds nothing there for objects) and sets NVR_Rmaos.x for the draw. The
// map's roughness and metal then replace the guesses from the normal map's alpha and the colour, and its occlusion darkens the
// ambient light. RmaosRead samples it once at the top of main (derivatives); everything below reads RmaosValue. Defined only
// in ObjectTemplate's pixel shaders, and only when on at startup (RMAOS_ON); while NVR_Rmaos.x is 0 every function returns
// exactly what it did before.
#ifdef RMAOS
float4 NVR_Rmaos : register(c220); // x: 1 = this draw has an _rmaos map on s2, y: occlusion strength, z: DebugView (1 roughness, 2 metal, 3 occlusion, 4 which objects have one), w: 1 = metal from the map (MetalFromMap)
sampler2D NVR_RmaosMap : register(s2);
static float4 RmaosValue = float4(1.0f, 0.0f, 1.0f, 1.0f);
// UNOFFICIAL 2026-11-09 FromGameData ([Shaders.PBR.EnvMaps] FromGameData, restart: ENV_FROM_DATA_ON; per draw NVR_EnvData, Render.cpp
// RmaosDraw). A tester: reflections on characters and buildings should follow the game's own env-map data, not the mod's metal guess from
// grey colour and gloss. The game marks the surfaces it gives a mirror shine (BSShaderProperty flag Environment_Mapping) with a strength
// (the env-map scale) and, where the artist made one, a mask (texture slot 5, the "_m" texture; its env pass reads it on s3). On, that
// data decides how much of a pixel is metal (mirror-like): flag + mask = strength x the mask per pixel; flag, no mask = strength x
// (NoMask: 1 the whole surface, 0 the normal map's alpha, as the game's own env pass does without a mask); no flag = no metal at all,
// whatever the colour; an _rmaos map still decides (its green, as MetalFromMap). The mask is bound on s2 (the _rmaos map's stage: a draw
// with a map never needs the mask). Eyes and windows keep their own rules (the eye variant; glass). Off (x 0): the metal guess as before.
#if defined(ENV_FROM_DATA_ON) && ENV_FROM_DATA_ON
#define ENV_FROM_DATA
float4 NVR_EnvData : register(c94);	// x 1 = on for this draw, y the env-map strength (0 = no flag), z 1 = the _m mask on s2, w NoMask share. c94: the only kind of hole
// left below c224 (ps_3_0's limit; an audit of every object-shader variant's register table, 2026-11-09): only the land shaders use it
// (TESR_TerrainParallaxIso, uploaded when a land shader binds), so RmaosDraw writes it before every object draw, never cached.
// The mask is kept in RmaosValue.g (only bound on a draw without a map, so that never holds the map then): no temp register of its own
// (the interior lamp-shadow records of SLS2026/2027/2034/2036 are at the 32-temp limit; a separate value took them past it).
// ENV_NO_MASK (ObjectTemplate.hlsl: the 4+ lamp SPECULAR interior records, SLS2034-2036): even that read takes them past the limit, so
// there a flagged surface always takes the no-mask rule (NoMask), mask or not.
#ifdef ENV_NO_MASK
    #define ENV_HAS_MASK false
#else
    #define ENV_HAS_MASK (NVR_EnvData.z > 0.5f)
#endif
#endif
// UNOFFICIAL 2026-10-18 FadeIn (pbrpop, [Shaders.PBR.Rmaos] FadeIn): x below 1 = the map arrived a moment ago: its values blend in
// from what the object had without it (x = the map's share), so a map that arrives while the object is in view does not pop. x = 1:
// exactly the map, as before; 0: no map.
#define RMAOS_ACTIVE (NVR_Rmaos.x > 0.0f)
#ifdef RMAOS_NO_FADE
    #define RMAOS_FADING false	// (the includer's shader is near its slot limit: the map comes in at once there)
#else
    #define RMAOS_FADING (NVR_Rmaos.x < 1.0f)
#endif

// UNOFFICIAL 2026-10-18 per-weather RoughnessScale / MetalnessScale for the maps ([Shaders.PBR.Main/Rain/Night/NightRain/Interiors],
// PBRShaders::UpdateConstants; idea from Physically-Based-Reloaded (Balebandro), GPL-3.0, commit c1415cb8). TESR_PBRMath (PBR.hlsl)
// z = MetalnessScale - 1, w = RoughnessScale - 1, so a register never written (0) and the neutral 1.0 defaults leave the map's
// values exactly as read (x + x * 0 = x); the map's own values are in 0-1, so the saturate changes nothing there either.
// RoughnessScale is 1-2 (rougher only, never above 1), MetalnessScale 0-1. AOScale needs no shader change (c220.y, RmaosDraw).
// 2026-11-04 micro-shadowing ([Shaders.PBR.MicroShadow], off by default; compiled in only when on at startup: MICRO_SHADOW_ON).
// A normal map's bumps never shadow themselves, so cracks and crevices look painted on. Naughty Dog's micro-shadowing (Uncharted 4,
// The Last of Us Part II) darkens the direct light where the material's own ambient occlusion says the surface sits in a crevice,
// more as the light comes in at a grazing angle: saturate(|N.L| + 2 AO^2 - 1) per light. The occlusion is the _rmaos map's blue
// channel; without a map (or with the feature off) the factor is exactly 1. Strength blends it in (c194.x).
// UNOFFICIAL 2026-11-27 (restored after v1.1.7-test2 rebase): compiled into deferred lighting-free records only (the same test as FD_SV_RECORD
// below), which record the SUN's micro-shadow for DeferredSun (FDSunVisMicro): main-view deferred sun is unchanged while forward/GlassExterior/Fallback
// object shaders free temp registers and fit inside ps_3_0's 32-temp limit.
#if defined(RMAOS) && defined(MICRO_SHADOW_ON) && MICRO_SHADOW_ON && defined(NVR_LIGHT_DEFERRED) && defined(CAPTURED_NORMALS_ON) && CAPTURED_NORMALS_ON >= 4
#define MICRO_SHADOW_ACTIVE
float4 TESR_MicroShadow : register(c194);	// x strength (0: none, 1: the map as it is, up to 3: its crevices that much deeper), y Bounce
static float MicroShadowAO = 1.0f;	// the map's occlusion at this pixel, toward 1 by (1 - strength); set in RmaosRead
float MicroShadowTerm(float3 N, float3 L) {
    // UNOFFICIAL 2026-11-12 Bounce (TESR_MicroShadow.y; the owner: cranked up, the crevices "appear to be pure black"): a crevice is never
    // without light, its walls throw some of the light around it back in. The shadowed share keeps Bounce of the light (0 = as before).
    const float shade = saturate(abs(dot(N, normalize(L))) + 2.0f * MicroShadowAO * MicroShadowAO - 1.0f);
    return MicroShadowAO >= 1.0f ? 1.0f : shade + (1.0f - shade) * TESR_MicroShadow.y;
}
// MICRO_SHADOW(N, L) is a factor with its own "*": "x * MICRO_SHADOW(N, L) y". Off it expands to nothing at all, so the compiled
// shaders stay byte-identical (a literal 1.0f factor reordered the compiler's constant pool in four parallax shaders).
#define MICRO_SHADOW(N, L) MicroShadowTerm((N), (L)) *
#endif

void RmaosRead(float2 uv) {
    float2 dx = ddx(uv), dy = ddy(uv);
    [branch] if (RMAOS_ACTIVE) {
        RmaosValue = tex2Dgrad(NVR_RmaosMap, uv, dx, dy);
        #if !defined(NVR_LIGHT_DEFERRED)
            // Deferred compute passes apply RoughnessScale / MetalnessScale uniformly across all surfaces; keep G-buffer unscaled.
            RmaosValue.rg = saturate(RmaosValue.rg + RmaosValue.rg * TESR_PBRMath.wz);
        #endif
        #if defined(MATERIAL_RULES) && !defined(NVR_SLOT_TIGHT)
            if (TESR_MaterialRule.x > 0.0f && TESR_MaterialRule.y <= 0.0f) {
                if (RmaosValue.g > 0.10f && RmaosValue.g < 0.62f && TESR_MaterialRough.x > 0.0f)
                    RmaosValue.r = max(RmaosValue.r, TESR_MaterialRough.x * 0.85f);
                RmaosValue.g *= smoothstep(0.58f, 0.75f, RmaosValue.g);
            }
        #endif
        #ifdef RMAOS_SPEC
            RmaosSpecular = RMAOS_FADING ? lerp(1.0f, RmaosValue.a, NVR_Rmaos.x) : RmaosValue.a;	// (FadeIn: from the plain 0.04)
        #endif
        #ifdef MICRO_SHADOW_ACTIVE
            // 2026-11-04 (user: "no visible change between 0-1 or 1-2"): the formula only bites below an occlusion of about 0.7, and
            // generated maps are mostly lighter; Strength above 1 deepens the map's occlusion (2: twice as far from white) before it.
            MicroShadowAO = saturate(1.0f - (1.0f - RmaosValue.b) * TESR_MicroShadow.x * max(NVR_Rmaos.y, 0.0f) * (RMAOS_FADING ? NVR_Rmaos.x : 1.0f));
        #endif
    }
    #ifndef ENV_NO_MASK
        #if defined(ENV_FROM_DATA) && defined(MATERIAL_RULES) && !defined(NVR_SLOT_TIGHT)
        [branch] if (NVR_EnvData.z > 0.5f || (TESR_MaterialRule.x > 0.0f && TESR_MaterialRule.z > 1.25f && TESR_MaterialRule.z < 1.75f))
            RmaosValue.g = tex2Dgrad(NVR_RmaosMap, uv, dx, dy).r;	// UNOFFICIAL 2026-11-09 FromGameData / MetalMask: _m mask on s2
        #elif defined(ENV_FROM_DATA)
        [branch] if (NVR_EnvData.z > 0.5f) RmaosValue.g = tex2Dgrad(NVR_RmaosMap, uv, dx, dy).r;	// UNOFFICIAL 2026-11-09 FromGameData: the _m mask (no map then)
        #elif defined(MATERIAL_RULES) && !defined(NVR_SLOT_TIGHT)
        [branch] if (TESR_MaterialRule.x > 0.0f && TESR_MaterialRule.z > 1.25f && TESR_MaterialRule.z < 1.75f)
            RmaosValue.g = tex2Dgrad(NVR_RmaosMap, uv, dx, dy).r;
        #endif
    #endif
}

// The ambient light's share the map's occlusion leaves (1 without a map).
float RmaosAmbient() {
    return RMAOS_ACTIVE ? lerp(1.0f, RmaosValue.b, RMAOS_FADING ? saturate(NVR_Rmaos.y) * NVR_Rmaos.x : saturate(NVR_Rmaos.y)) : 1.0f;
}

// DebugView: the map's roughness, metal or occlusion in grey; 4: objects with a map in green, others dim grey.
float3 RmaosDebug(float3 color, float3 albedo) {
    [branch] if (NVR_Rmaos.z > 0.5f) {
        #ifdef ONLY_LIGHT
            return 0.0f;
        #else
            float dim = luma(albedo) * 0.35f;
            if (NVR_Rmaos.z > 3.5f) return RMAOS_ACTIVE ? lerp(dim.xxx, float3(0.1f, 0.9f, 0.2f), 0.6f) : dim.xxx;
            if (!RMAOS_ACTIVE) return dim.xxx;
            float value = NVR_Rmaos.z < 1.5f ? RmaosValue.r : NVR_Rmaos.z < 2.5f ? RmaosValue.g : RmaosValue.b;
            return value.xxx;
        #endif
    }
    return color;
}
#else
float RmaosAmbient() { return 1.0f; }
float3 RmaosDebug(float3 color, float3 albedo) { return color; }
#endif
#ifndef MICRO_SHADOW
#define MICRO_SHADOW(N, L)	// micro-shadowing off (or no _rmaos maps): nothing, the lights exactly as before
#endif

// UNOFFICIAL 2026-11-16 fd-sunvis (Includes/DeferredPixel.hlsl FDSunVisCode; docs/next/FD-SUN-RESULTS.md section 4): the GBufferV2
// lighting-free records (LAMPS_DEFERRED 2) compute the share of the sun the forward record would have let through besides the cascades
// (canopy PROJ_SHADOW / STBB, the parallax self-shadow, the _rmaos micro-shadow) and the highlight's F0, for DeferredSun. Live switches
// from [Shaders.ShadowsExteriors.Deferred] ride in TESR_MicroShadow's spare z / w (PBR.cpp; a register no object or parallax shader uses
// for anything else, declared here when micro-shadowing is not compiled in), 0 = on (a register never written keeps them all on):
//   z = CanopyShadow off + 2 x MicroShadow off,  w = ParallaxShadow off
// Only in those records: every other shader compiles exactly as before.
#if defined(NVR_LIGHT_DEFERRED) && defined(CAPTURED_NORMALS_ON) && CAPTURED_NORMALS_ON >= 4
    #ifndef MICRO_SHADOW_ACTIVE
        float4 TESR_MicroShadow : register(c194);
    #endif
    #define FD_SV_RECORD
    // the game's canopy shadow on the sun (sunAndProj before the cascades: lerp(1, its map, its mask), or STBB's 0.85), as one share
    float FDSunVisCanopy(float3 sunAndProj) { return frac(TESR_MicroShadow.z * 0.5f) < 0.25f ? dot(saturate(sunAndProj), float3(0.2126f, 0.7152f, 0.0722f)) : 1.0f; }
    float FDSunVisSelf(float self) { return TESR_MicroShadow.w < 0.5f ? self : 1.0f; }
    #ifdef MICRO_SHADOW_ACTIVE
        float FDSunVisMicro(float3 N, float3 L) { return TESR_MicroShadow.z < 1.5f ? MicroShadowTerm(N, L) : 1.0f; }
    #else
        #define FDSunVisMicro(N, L) 1.0f
    #endif
    // the non-metal highlight's F0 the record would have lit the sun with (BridgeSpecF0 / PBR_SPEC_FRESNEL's, before Reflectivity): the
    // bridged authored strength, else the dielectric's (0.04, or 0.04 x the _rmaos map's specular level). Metal's tinted strength is not kept.
    #ifdef NVR_VANILLA_BRIDGE
        #define FD_SV_F0 BridgeSpecF0((0.0f).xxx, 0.0f).x
    #else
        #define FD_SV_F0 (PBR_DIELECTRIC_F0)
    #endif
#endif

// UNOFFICIAL 2026-10-20 MaterialAware reflections ([Shaders.Reflections.Main] MaterialAware, core/ReflMaterial.h): the first
// (opaque) pass of an object with an _rmaos map leaves its roughness and metal in the scene's alpha for the Reflections effect.
// D3D9 cannot draw into a second target with the game's MSAA on, so the scene's own alpha (fp16) carries it:
// 2 + 0.25 x metal (4 steps) + 0.24 x roughness, always 2 or more where the game writes 0-1. NVR sets c212.x per pass
// (core/ReflMaterial.h): 1 only for the first passes of opaque, untested objects with a map, in the world scene; never for a
// blended pass (its alpha weighs its colour). The world scene keeps blended passes off the alpha (separate alpha blend ZERO/ONE).
// Only alpha 1 is replaced (an object that fades keeps its own). Compiled in only when MaterialAware is on at startup
// (REFL_MATERIAL_ON, with RMAOS_ON); otherwise the shaders are exactly what they were. Kept to a few instructions: the 6-lamp
// interior shader (SLS2035) is near the slot count the driver refuses.
#if (defined(RMAOS) || defined(MATERIAL_RULES)) && defined(REFL_MATERIAL_ON) && REFL_MATERIAL_ON
float4 NVR_ReflMaterial : register(c212); // yz: the reflections' roughness = the map's/rule's x y + z (RoughnessOverrides: 1, 0 = material's) // x: 1 = this pass leaves its material in the alpha (pinned clear of every other object-shader constant; NVR_, not TESR_: ShaderRecord re-uploads every TESR_ constant when the shader binds, after the pass hook set it)
float ReflMaterialAlpha(float alpha, float surfRough, float surfMetal) {
    #ifdef RMAOS
        const bool hasRmaos = RMAOS_ACTIVE;
    #else
        const bool hasRmaos = false;
    #endif
    // (the material's own roughness: the shader's, after SpecularAA, would bring back its whole computation into the shaders without a highlight)
    // Metal only above 0.6 on _rmaos maps (the generated maps guess metal from grey colours, up to ~0.6: grey marble and concrete came out half metal).
    #ifdef NVR_SLOT_TIGHT
        const float metal = 0.0f;   // the 6-lamp interior shader (SLS2035) sits at the slot count the driver refuses (run 2026-10-21 01:51: refused at +7)
    #elif defined(RMAOS)
        float metal = hasRmaos ? floor(saturate(RmaosValue.g * 2.5f - 1.5f) * 3.0f + 0.5f) : floor(saturate(surfMetal) * 3.0f + 0.5f);
    #else
        float metal = floor(saturate(surfMetal) * 3.0f + 0.5f);
    #endif
    // RoughnessOverrides (core/ReflMaterial.h): y, z = 1, 0 keep the material's roughness, 0, r give r.
    #ifdef RMAOS
        float rawRough = hasRmaos ? RmaosValue.r : surfRough;
    #else
        float rawRough = surfRough;
    #endif
    float roughness = saturate(rawRough * NVR_ReflMaterial.y + NVR_ReflMaterial.z);
    float encoded = 2.0f + metal * 0.25f + roughness * 0.24f;
    return lerp(alpha, encoded, NVR_ReflMaterial.x * (alpha >= 0.999f ? 1.0f : 0.0f));
}
#else
#define ReflMaterialAlpha(alpha, surfRough, surfMetal) (alpha)
#endif

// MaterialRules / _rmaos surfaces marked reflective (glossy rule with rough <= 0.50 & reflections >= 0.50, or _rmaos) promote GBufferV2 specular bit even on non-SPECULAR meshes.
float ObjectRuleSpecBit() {
    #ifdef RMAOS
        if (RMAOS_ACTIVE) return 16.0f;
    #endif
    #ifdef MATERIAL_RULES
        if (TESR_MaterialRule.x > 0.5f && TESR_MaterialRule.w >= 0.50f && TESR_MaterialRough.x >= 0.0f && TESR_MaterialRough.x <= 0.50f) return 16.0f;
    #endif
    return 0.0f;
}

// UNOFFICIAL 2026-11-05 VanillaBridge (see the top of this file): this pixel's authored highlight, from the normal map's alpha
// (mask) and the mesh's glossiness (shine: Toggles.z, or PSLightColor[1].w in the 4+ lamp OPT shaders). Call once per pixel before
// getRoughness / getMetalRoughness and the lighting, after RmaosRead.
#ifdef NVR_VANILLA_BRIDGE
void BridgeSetup(float mask, float shine) {
    const float n = clamp(shine, 2.0f, 2048.0f);	// (2: F0 = mask; the game's own default glossiness when a mesh has none is in range)
    const float a2 = 2.0f / (n + 2.0f);
    BridgeRough = saturate(max(sqrt(sqrt(a2)), 0.043f) * TESR_PBRData.y);	// [Shaders.PBR.*] Roughness scales it as it scaled the old one
    BridgeF0 = min(4.0f * a2 * saturate(mask), 1.0f);
    // TESR_PBRData.x: VanillaBridgeAmount, + 2 with VanillaBridgeOverMaps (PBR.cpp). Mask below 0.04: no highlight authored, the old look fills the gap.
    const bool overMaps = TESR_PBRData.x > 1.5f;
    float t = saturate(mask * 25.0f) * (overMaps ? TESR_PBRData.x - 2.0f : TESR_PBRData.x);
    #ifdef MATERIAL_RULES
        t = (TESR_MaterialRule.x > 0.0f && TESR_MaterialRough.w > 0.5f) ? 0.0f : t;	// the class opted out (authored=replace)
    #endif
    #ifdef RMAOS
        // the map decides (FadeIn: as it blends in), unless VanillaBridgeOverMaps: then the map keeps its occlusion (and metal), the highlight's
        // roughness and strength come from the game's data (getRoughness / getMetalRoughness apply BridgeTMap after the map's roughness)
        BridgeTMap = RMAOS_ACTIVE && overMaps ? t : 0.0f;
        t = RMAOS_ACTIVE && !overMaps ? (RMAOS_FADING ? t * (1.0f - NVR_Rmaos.x) : 0.0f) : t;
    #endif
    BridgeT = t;
    #ifdef VANILLA_BRIDGE_DIELECTRIC_MAX
        BridgeRoughW = t * saturate(VANILLA_BRIDGE_DIELECTRIC_MAX / max(2.0f * a2, 1.0e-4f));
    #else
        BridgeRoughW = t;
    #endif
}
#else
#define BridgeSetup(mask, shine)
#endif

// Roughness from the normal map's gloss (alpha), scaled by [Shaders.PBR] Roughness; a material rule or an _rmaos map overrides it.
// UNOFFICIAL 2026-11-05 VanillaBridge: where BridgeT > 0, towards the authored highlight's roughness (the rule fills only the gap).
float getRoughness(float glossAmt) {
    #ifdef RMAOS
        if (RMAOS_ACTIVE && !RMAOS_FADING) return BRIDGE_OVER_MAP(max(RmaosValue.r, 0.02f));
    #endif
    float r = saturate(max(0.043, 1 - glossAmt) * TESR_PBRData.y);
    #ifdef MATERIAL_RULES
        [flatten] if (TESR_MaterialRule.x > 0.0f && TESR_MaterialRough.x >= 0.0f)
            r = lerp(TESR_MaterialRough.x, TESR_MaterialRough.y, saturate(1.0f - glossAmt));
    #endif
    #ifdef NVR_VANILLA_BRIDGE
        #ifdef VANILLA_BRIDGE_DIELECTRIC_MAX
            #ifdef MATERIAL_RULES
                const float rSafe = (TESR_MaterialRule.x > 0.0f && TESR_MaterialRough.x >= 0.0f) ? r : max(r, min(BridgeRough, 0.40f));
            #else
                const float rSafe = max(r, min(BridgeRough, 0.40f));
            #endif
            r = lerp(rSafe, BridgeRough, BridgeRoughW);
        #else
            r = lerp(r, BridgeRough, BridgeT);
        #endif
    #endif
    #ifdef RMAOS
        if (RMAOS_ACTIVE) r = RMAOS_FADING ? lerp(r, max(RmaosValue.r, 0.02f), NVR_Rmaos.x) : max(RmaosValue.r, 0.02f);	// FadeIn
        r = BRIDGE_OVER_MAP(r);	// UNOFFICIAL 2026-11-05 VanillaBridgeOverMaps (0 weight otherwise)
    #endif
    return r;
}

// Roughness from a gloss map and the mesh's specular power: 1 without gloss, falling with log(power) where the map is glossy.
float getRoughness(float mapGloss, float meshPower){
    float sharpness = log(meshPower) / 4;
    return saturate(1 - sharpness * mapGloss);
}

// The game's highlight is weakened where the surface faces the light at a low angle (cos <= 0.2), smoothly to 0.5 x at cos 0.
float objHighlightFade(float highlight, float cosL) {
    return 0.2 >= cosL ? (highlight * saturate(cosL + 0.5)) : highlight;
}

// The game's object lighting with a precomputed falloff: Lambert, and in the SPECULAR variants a Blinn highlight that fades out
// where the surface turns from the light (ONLY_SPECULAR: the highlight alone).
float3 getVanillaLightingAtt(float3 toLight, float falloff, float3 radiance, float3 toEye, float3 N, float3 baseColor, float glossAmt, float specPower) {
    float3 L = normalize(toLight);
    float3 V = normalize(toEye);
    float3 H = normalize(L + V);
    float cosL = shades(N.xyz, L.xyz);

    #if defined(ONLY_SPECULAR) || defined(SPECULAR)
        float highlight = glossAmt * pow(abs(shades(N.xyz, H.xyz)), specPower);
    #endif
    #if defined(ONLY_SPECULAR)
        return saturate((objHighlightFade(highlight, cosL) * radiance.rgb) * falloff);
    #else
        float3 result = baseColor.rgb * cosL * radiance.rgb * falloff;
        #if defined(SPECULAR)
            result += saturate((objHighlightFade(highlight, cosL) * radiance.rgb) * falloff);
        #endif
        return result;
    #endif
}

// The same for a lamp of the given radius (the game's falloff).
float3 getVanillaLighting(float3 toLight, float radius, float3 radiance, float3 toEye, float3 N, float3 baseColor, float glossAmt, float specPower) {
    // UNOFFICIAL 2026-10-20 (LinearLight.hlsl); 2026-10-21 or LampFalloff's shape (LampFalloff.hlsl)
    float falloff = LampAtt(vanillaAtt(toLight, radius));
    return getVanillaLightingAtt(toLight, falloff, radiance, toEye, N, baseColor, glossAmt, specPower);
}

// PBR lamp term for this shader variant: the highlight alone (ONLY_SPECULAR), diffuse and highlight (SPECULAR), or diffuse only.
float3 objLampTerm(float metal, float r, float3 baseColor, float3 N, float3 V, float3 L, float3 radiance) {
    #if defined(ONLY_SPECULAR)
        return PBRSpecular(metal, r, baseColor, N, V, L, radiance);
    #elif defined(SPECULAR)
        return PBR(metal, r, baseColor, N, V, L, radiance);
    #else
        return PBRDiffuse(metal, r, baseColor, N, V, L, radiance);
    #endif
}

// A lamp of the given radius (the game's falloff), PBR. Colour scaled by Light scale, base colour by Saturation.
float3 getPointLightLighting(float3 toLight, float radius, float3 radiance, float3 toEye, float3 N, float3 baseColor, float r) {
    float3 scaled = radiance * LIN_SCALE_LIGHT;
    float3 graded = lerp(luma(baseColor), baseColor, TESR_PBRExtraData.x);
    // UNOFFICIAL 2026-10-20: the falloff decoded like the colours (LinearLight.hlsl); 2026-10-21 or LampFalloff's shape (LampFalloff.hlsl)
    float falloff = LampAtt(vanillaAtt(toLight, radius));
    return falloff * MICRO_SHADOW(N, toLight) objLampTerm(0, r, graded, N, toEye, toLight, scaled);
}

// The same with the falloff given. UNOFFICIAL: metal, the share of the pixel that is metal (getDerivedMetallic below; 0 elsewhere).
float3 getPointLightLightingAtt(float3 toLight, float falloff, float3 radiance, float3 toEye, float3 N, float3 baseColor, float r, float metal) {
    float3 scaled = radiance * LIN_SCALE_LIGHT;
    float3 graded = lerp(luma(baseColor), baseColor, TESR_PBRExtraData.x);
    float shaped = LampAtt(falloff);	// UNOFFICIAL 2026-10-20 / 2026-10-21, as above
    return shaped * MICRO_SHADOW(N, toLight) objLampTerm(metal, r, graded, N, toEye, toLight, scaled);
}

float3 getPointLightLightingAtt(float3 toLight, float falloff, float3 radiance, float3 toEye, float3 N, float3 baseColor, float r) {
    return getPointLightLightingAtt(toLight, falloff, radiance, toEye, N, baseColor, r, 0.0f);
}

// The sun, PBR with the sun's disc for the highlight (the diffuse-only variant takes plain PBRDiffuse).
float3 getSunLighting(float3 toSun, float3 radiance, float3 toEye, float3 N, float3 baseColor, float r, float metal) {
    float3 scaled = radiance * LIN_SCALE_LIGHT;
    float3 graded = lerp(luma(baseColor), baseColor, TESR_PBRExtraData.x);
    #if defined(ONLY_SPECULAR)
        return MICRO_SHADOW(N, toSun) PBRSunSpecular(metal, r, graded, N, toEye, toSun, scaled);
    #elif defined(SPECULAR)
        return MICRO_SHADOW(N, toSun) PBRSun(metal, r, graded, N, toEye, toSun, scaled);
    #else
        return MICRO_SHADOW(N, toSun) PBRDiffuse(metal, r, graded, N, toEye, toSun, scaled);
    #endif
}

float3 getSunLighting(float3 toSun, float3 radiance, float3 toEye, float3 N, float3 baseColor, float r) {
    return getSunLighting(toSun, radiance, toEye, N, baseColor, r, 0.0f);
}

// UNOFFICIAL 2026-11-14 DeferredSun (Shaders/DeferredSun.hlsl): getSunLighting above with its variant chosen per pixel, for a pass that
// lights pixels of both kinds of record: specular > 0.5 = the SPECULAR variants' PBRSun, else the plain ones' PBRDiffuse (the
// ONLY_SPECULAR highlight passes have no deferred record). Same scale, saturation and micro-shadow; keep the two in step (tests/fd_sun_math
// checks them against each other). No template calls it: the templates compile exactly as before.
// UNOFFICIAL 2026-11-16 fd-sunvis: FD_SUN_SPEC_FADE (the includer's per-pixel value, DeferredSun.hlsl) = SpecularFade's highlight fade on
// the specular model: PBR.hlsl's PBR_SPEC_FADE form of PBRSun (the highlight x f, the diffuse slid to (1 - metal) x colour / pi by 1 - f)
// is lerp((1 - metal) x colour x N.L x light, PBRSun without the fade, f).
float3 getSunLightingModel(float specular, float3 toSun, float3 radiance, float3 toEye, float3 N, float3 baseColor, float r, float metal) {
    float3 scaled = radiance * LIN_SCALE_LIGHT;
    float3 graded = lerp(luma(baseColor), baseColor, TESR_PBRExtraData.x);
    [branch] if (specular > 0.5f) {
#ifdef FD_SUN_SPEC_FADE
        const float3 sunLit = PBRSun(metal, r, graded, N, toEye, toSun, scaled);
        return MICRO_SHADOW(N, toSun) lerp((1.0f - metal) * graded * shades(normalize(N), normalize(toSun)) * scaled, sunLit, FD_SUN_SPEC_FADE);
#else
        return MICRO_SHADOW(N, toSun) PBRSun(metal, r, graded, N, toEye, toSun, scaled);
#endif
    }
    return MICRO_SHADOW(N, toSun) PBRDiffuse(metal, r, graded, N, toEye, toSun, scaled);
}

// UNOFFICIAL 2026-11-16 fd-sunvis (the deferred passes' one roughness decode: DeferredSun.hlsl, DeferredLamps.hlsl, FlashlightDeferred.hlsl):
// the roughness a record lit with, from the G-buffer's COLOR2.b (Includes/CapturedNormals.hlsl): 0 .. 1 as written; -3 .. -2 the path
// tracer's "no highlight" code (CapturedNoHighlight: -2 - roughness); -1 (none: a record that lit nothing) and anything else, the foliage
// records' 2 + sun weight (Includes/FoliageDeferred.hlsl) among them, as fully rough.
float GBufferRoughness(float b) {
    return b >= 0.0f && b <= 1.0f ? b : (b <= -1.99f && b >= -3.01f) ? -2.0f - b : 1.0f;
}

#ifdef NVR_FOLD
// UNOFFICIAL 2026-10-21 FoldHighlights (ObjectTemplate.hlsl): the lamps' and the sun's light as the one-pass shaders give it (SPECULAR:
// the PBR diffuse with its highlight, metal), for the light-only and extra-lamp passes, whatever variant they are.
float3 getPointLightLightingAttFull(float3 lightDir, float att, float3 lightColor, float3 viewDir, float3 normal, float3 albedo, float roughness, float metallic) {
    lightColor = lightColor * LIN_SCALE_LIGHT;
    albedo = lerp(luma(albedo), albedo, TESR_PBRExtraData.x);
    att = LampAtt(att);
    return att * MICRO_SHADOW(normal, lightDir) PBR(metallic, roughness, albedo, normal, viewDir, lightDir, lightColor);
}

float3 getSunLightingFull(float3 lightDir, float3 lightColor, float3 viewDir, float3 normal, float3 albedo, float roughness, float metallic) {
    lightColor = lightColor * LIN_SCALE_LIGHT;
    albedo = lerp(luma(albedo), albedo, TESR_PBRExtraData.x);
    return MICRO_SHADOW(normal, lightDir) PBRSun(metallic, roughness, albedo, normal, viewDir, lightDir, lightColor);
}
#endif



// [_Main.Develop.Main], via Debug.cpp UpdateSettings. c135: c132 is TESR_ShadowBlur.
// Populated even with Shaders.Debug disabled -- Debug has no per-frame UpdateConstants.
float4 TESR_DebugVar : register(c135);

// --- Hemisphere skylight ------------------------------------------------------------------
// Additive upper-sky term on top of the weather ambient, weighted by w = (1 + N.up) / 2.
// w must stay linear in the dot product: that is the exact cosine-weighted form factor.
// [Shaders.PBR.*] SkylightingScale. No separate toggle: 0 disables the term.
#define SKY_AMBIENT_STRENGTH (TESR_PBRExtraData.y)	// sky term at full view of the sky

// The game's ambient, scaled by Ambient scale (and an _rmaos map's occlusion).
float3 getAmbientLighting(float3 gameAmbient, float3 baseColor) {
    return gameAmbient * LIN_SCALE_AMBIENT * baseColor * RmaosAmbient();
}

// The same plus the sky term along the geometric world normal.
float3 getAmbientLighting(float3 gameAmbient, float3 baseColor, float3 geoNormalWS, float normalKnown) {
    float3 flatAmbient = gameAmbient * LIN_SCALE_AMBIENT;

    // AmbientScale (TESR_PBRData.w) scales the weather ambient above but not this: the sky is a
    // second, independent light source, so SkylightingScale is its only strength knob and it
    // survives AmbientScale = 0.
    float3 skyTerm = 0.0f;
    [branch] if (LIN_SCALE_SKY > 0.0f && normalKnown > 0.0f)
        skyTerm = LinSky(SkyAmbientRadiance(geoNormalWS, TESR_PBRExtraData.z)) * LIN_SCALE_SKY;

    // normalKnown is 0 under a vanilla vertex shader, which carries no world position.
    return (flatAmbient + skyTerm) * baseColor * RmaosAmbient();
}

// ---- Metal (UNOFFICIAL) ----------------------------------------------------------------------------------------------
// New Vegas has no metalness map, so every object was lit as a dielectric: a white 4 % highlight over full diffuse. Bare
// metal -- guns above all -- read as plastic: white highlights in the sun, matte in the shade, where nothing reflected
// its surroundings. The normal map's alpha is a highlight-STRENGTH mask, not a gloss map: a gun's body is mostly near 0
// (the 10mm pistol's median is 0.06) with its edges and worn spots painted high, so it cannot find the metal alone.
// Metal is guessed per pixel instead: grey (unsaturated) colour counts as metal, partly, and the mask makes it fully
// metal and polished. [Shaders.PBR.Metal] sets the strength separately for the first-person model and for the world
// (PBRShaders swaps them round the first-person pass; World 0 leaves the world as it was). docs/derived-metallicness.md.
float4 TESR_PBRMetal     : register(c34); // x: strength this pass (0 off), y: metal share of grey parts the mask leaves bare, z/w: colour saturation where metal starts/stops being ruled out
float4 TESR_PBRMetalLook : register(c36); // x: roughness of bare metal, y: of fully masked (polished) metal, z: sky reflection strength, w: 1 debug view

float getMetalMask(float specMask) {
    return smoothstep(0.05f, 0.45f, specMask);
}

// This draw's metal strength: [Shaders.PBR.Metal] for the pass, or the material rule's (0 for a class that is never metal).
// Uniform over the draw, so the metal branches on it stay cheap.
float getMetalStrength() {
    #ifdef RMAOS
        if (RMAOS_ACTIVE) return TESR_PBRMetal.x > 0.0f ? 1.0f : 0.0f;	// respects MetalOn / FirstPerson / World == 0; otherwise 1:1 authored _rmaos metallic
    #endif
    #if defined(ENV_FROM_DATA) && defined(NVR_SLOT_TIGHT)
        return NVR_EnvData.y * TESR_PBRMetal.x;	// UNOFFICIAL 2026-11-09 FromGameData (slot-tight SLS2035: the game's data only, see getDerivedMetallic)
    #elif defined(ENV_FROM_DATA)
        if (NVR_EnvData.x > 0.5f) return NVR_EnvData.y * TESR_PBRMetal.x;	// UNOFFICIAL 2026-11-09 FromGameData: no env-map flag, no metal
    #endif
    #ifdef MATERIAL_RULES
        if (TESR_MaterialRule.x > 0.0f) return TESR_MaterialRule.y;
    #endif
    return TESR_PBRMetal.x;
}

float getDerivedMetallicGuess(float specMask, float greyness) {
    #ifdef MATERIAL_RULES
        // A rule's "full" metal (chrome, brass) is metal whatever its colour; "mask" reads _m.r; otherwise the guess at the rule's strength.
        [branch] if (TESR_MaterialRule.x > 0.0f) {
            #if defined(RMAOS) && !defined(ENV_NO_MASK) && !defined(NVR_SLOT_TIGHT)
            if (TESR_MaterialRule.z > 1.25f && TESR_MaterialRule.z < 1.75f) return saturate(RmaosValue.g * TESR_MaterialRule.y);
            #endif
            return TESR_MaterialRule.z > 1.75f ? TESR_MaterialRule.y : saturate(greyness * lerp(TESR_PBRMetal.y, 1.0f, getMetalMask(specMask)) * TESR_MaterialRule.y);
        }
    #endif
    return saturate(greyness * lerp(TESR_PBRMetal.y, 1.0f, getMetalMask(specMask)) * TESR_PBRMetal.x);
}

float getDerivedMetallic(float specMask, float3 albedo) {
    float peak = max(max(albedo.r, albedo.g), albedo.b);
    float chroma = (peak - min(min(albedo.r, albedo.g), albedo.b)) / max(peak, 0.001f);
    float greyness = 1.0f - smoothstep(TESR_PBRMetal.z, max(TESR_PBRMetal.w, TESR_PBRMetal.z + 0.001f), chroma);
    #ifdef RMAOS
        // UNOFFICIAL 2026-10-28 MetalFromMap (c220 w): only then the map's metal. a tester: "metal in pbr doesn't seem to do anything anymore" --
        // NVR's generated maps carry the metal guess baked at World 0.5, so on every object with a map the Metal sliders did nothing.
        [branch] if (RMAOS_ACTIVE && NVR_Rmaos.w > 0.5f) return RMAOS_FADING ? lerp(getDerivedMetallicGuess(specMask, greyness), RmaosValue.g, NVR_Rmaos.x) : RmaosValue.g;
    #endif
    #if defined(ENV_FROM_DATA) && defined(NVR_SLOT_TIGHT)
        // the 6-lamp OPT shader (SLS2035) sits at the slot count a driver refused (+7 slots, 2026-10-21): there the game's data REPLACES the
        // guess while FromGameData is compiled in (the live switch off = no metal on its objects; restart for the guess there)
        const float envMetal = saturate(NVR_EnvData.y * (ENV_HAS_MASK ? RmaosValue.g : lerp(specMask, 1.0f, NVR_EnvData.w))) * TESR_PBRMetal.x;
        return RMAOS_ACTIVE ? (RMAOS_FADING ? lerp(envMetal, RmaosValue.g, NVR_Rmaos.x) : RmaosValue.g) : envMetal;
    #endif
    #ifdef ENV_FROM_DATA
        // UNOFFICIAL 2026-11-09 FromGameData (see NVR_EnvData): the game's env-map data, the colour not looked at; a map's metal over it
        [branch] if (NVR_EnvData.x > 0.5f) {
            const float envMetal = saturate(NVR_EnvData.y * (ENV_HAS_MASK ? RmaosValue.g : lerp(specMask, 1.0f, NVR_EnvData.w))) * TESR_PBRMetal.x;
            return RMAOS_ACTIVE ? (RMAOS_FADING ? lerp(envMetal, RmaosValue.g, NVR_Rmaos.x) : RmaosValue.g) : envMetal;
        }
    #endif
    return getDerivedMetallicGuess(specMask, greyness);
}

// The metal fades out with distance, from 60% of TESR_PBRExtraData.w to all of it (w 0: never). PBRShaders keeps w short of
// where the game starts dropping objects' highlights: beyond it the game draws them without, and the metal went at once.
float getMetalFade(float3 cameraRelativePos) {
    return TESR_PBRExtraData.w > 0.0f ? 1.0f - smoothstep(0.6f * TESR_PBRExtraData.w, TESR_PBRExtraData.w, length(cameraRelativePos)) : 1.0f;
}

// Metal's roughness: satin where the mask is bare, polished where it is painted (the mask is no gloss map, see above).
float getMetalRoughness(float specMask) {
    #ifdef RMAOS
        if (RMAOS_ACTIVE && !RMAOS_FADING) return BRIDGE_OVER_MAP(max(RmaosValue.r, 0.02f));
    #endif
    float roughness = lerp(TESR_PBRMetalLook.x, TESR_PBRMetalLook.y, getMetalMask(specMask));
    #ifdef MATERIAL_RULES
        // A rule's roughness range: its bare end where the mask is bare, its polished end where the mask is painted.
        [flatten] if (TESR_MaterialRule.x > 0.0f && TESR_MaterialRough.x >= 0.0f)
            roughness = lerp(TESR_MaterialRough.y, TESR_MaterialRough.x, getMetalMask(specMask));
    #endif
    #ifdef NVR_VANILLA_BRIDGE
        roughness = lerp(roughness, min(roughness, BridgeRough), BridgeT * getMetalMask(specMask));	// UNOFFICIAL 2026-11-05 VanillaBridge: sharpen polished metal without flattening matte rust
    #endif
    #ifdef RMAOS
        if (RMAOS_ACTIVE) roughness = RMAOS_FADING ? lerp(roughness, max(RmaosValue.r, 0.02f), NVR_Rmaos.x) : max(RmaosValue.r, 0.02f);	// FadeIn
        roughness = BRIDGE_OVER_MAP(roughness);	// UNOFFICIAL 2026-11-05 VanillaBridgeOverMaps (0 weight otherwise)
    #endif
    return roughness;
}

// The metal's reflections of its surroundings, times the rule's (1 without one). Authored _rmaos assets bypass MaterialRules overrides.
float getMaterialReflections() {
    #ifdef RMAOS
        if (RMAOS_ACTIVE && RmaosValue.g > 0.65f) return 1.0f;
    #endif
    #ifdef MATERIAL_RULES
        if (TESR_MaterialRule.x > 0.0f) return TESR_MaterialRule.w;
    #endif
    return 1.0f;
}

// [Shaders.PBR.MaterialRules] DebugView: each class in its colour over a dim grey image, textures without a rule grey.
// Passes that only add lamp light add nothing while it is on.
float3 MaterialRulesDebug(float3 color, float3 albedo) {
    #ifdef MATERIAL_RULES
        [branch] if (TESR_MaterialRough.z > 0.5f) {
            #ifdef ONLY_LIGHT
                return 0.0f.xxx;
            #else
                float dim = luma(albedo) * 0.35f;
                return TESR_MaterialRule.x > 0.0f ? lerp(dim.xxx, TESR_MaterialTint.rgb, 0.7f) : dim.xxx;
            #endif
        }
    #endif
    return color;
}

// The split-sum environment response EnvBRDFApprox now lives in PBR.hlsl (UNOFFICIAL 2026-10-25: the skin shader's sky
// reflection takes it too, and the skin cannot include this file).

// The sky's light along a direction of world up component z, averaged round the horizon (the object shaders know which
// way is up per pixel, not the compass bearing): SkyAmbientRadiance's scale and encoding. Mode 0: the spherical harmonic
// terms that do not depend on the bearing.
float3 SkyAmbientElevation(float z) {
    #if SKYLIGHTING_MODE == 1
        return SkyAmbientRadiance(float3(sqrt(saturate(1.0f - z * z)), 0.0f, z), TESR_PBRExtraData.z);
    #else
        float3 E = TESR_SkyIrradianceObjects[0].rgb + TESR_SkyIrradianceObjects[2].rgb * z + TESR_SkyIrradianceObjects[6].rgb * (3.0f * z * z - 1.0f);
        return sqrt(max(E, 0.0f));
    #endif
}

// UNOFFICIAL SharpSky: the reflected view in world space, for SkyAmbientSharpened. Its bearing is the reflection of the geometric
// normal (worldPos is camera-relative, so the view ray is its direction); its height is upReflect, so the normal map's bumps still
// show. The tangent frame carries no world bearing, so a bump does not turn the sky sideways.
float3 getMetalSkyDirection(float3 worldPos, float3 worldNormal, float upReflect) {
    float3 r = reflect(normalize(worldPos), worldNormal);
    float horizontal = length(r.xy);
    float2 bearing = horizontal > 1e-4f ? r.xy / horizontal : float2(1.0f, 0.0f);
    return float3(bearing * sqrt(saturate(1.0f - upReflect * upReflect)), upReflect);
}

// Dielectric split-sum environment reflectance (Karis EnvBRDFApprox with F0 = ReflectivityF0(PBR_DIELECTRIC_F0)):
// used for _rmaos dielectrics so non-metallic paints/wood/polymers get proper roughness-filtered sky/cube specular and diffuse (1 - kS) energy balance.
float getDielectricEnvBRDF(float roughness, float NdotV) {
    const float dielF0 = ReflectivityF0Rough(PBR_DIELECTRIC_F0.xxx, roughness).x;
    const float4 k0 = float4(-1.0f, -0.0275f, -0.572f, 0.022f);
    const float4 k1 = float4(1.0f, 0.0425f, 1.04f, -0.04f);
    const float4 mixed = roughness * k0 + k1;
    const float bias0 = min(mixed.x * mixed.x, exp2(-9.28f * NdotV)) * mixed.x + mixed.y;
    const float2 scaleBias = float2(-1.04f, 1.04f) * bias0 + mixed.zw;
    const float smoothF = 1.0f - saturate(roughness);
    float ks = saturate(dielF0 * scaleBias.x + scaleBias.y * (smoothF * smoothF) * saturate(50.0f * dielF0));
    if (TESR_PBRExtraData.y <= 1.0e-4f)
        ks *= smoothstep(0.58f, 0.16f, roughness) * (0.35f * saturate(1.0f + TESR_PBRMath.y));
    return ks;
}

// Unified surface IBL for metallic conductors and authored (_rmaos) dielectrics: the weather ambient and the sky along the
// reflected view (roughness-blended between diffuse irradiance along worldNormal and sharp directional sky along the reflection),
// weighted by multi-scatter-compensated split-sum EnvBRDF and optional live cubemap.
float3 getSurfaceIBL(float3 ambient, float3 f0, float roughness, float NdotV, float upReflect, float skyValid,
                     float3 worldPos, float3 worldNormal, float3 coatWorldNormal, float coatNdotV,
                     float metallic, float dielKS) {
    float3 metalF0 = f0;
    float metalRough = roughness;
    float3 pearlF90 = 1.0f.xxx;
    #if !defined(NVR_SLOT_TIGHT) && !defined(NVR_PEARL_AMBIENT_LEAN)
        [branch] if (metallic > 0.0f && TESR_SharpSky.z > 0.001f) {
            float pearl = saturate(TESR_SharpSky.z);
            float omv = saturate(1.0f - NdotV);
            float graze = pow(omv, 1.15f);
            float3 c = saturate(metalF0);
            float fMax = max(c.r, max(c.g, c.b));
            float fMin = min(c.r, min(c.g, c.b));
            float sat = (fMax - fMin) / max(fMax, 1.0e-4f);
            float satMask = smoothstep(0.10f, 0.40f, sat);
            float ang = -0.95f * pearl * (0.20f + 0.80f * graze);
            float ca = cos(ang), sa = sin(ang);
            const float3 k = 0.57735027f.xxx;
            float3 hueShifted = c * ca + cross(k, c) * sa + k * dot(k, c) * (1.0f - ca);
            float3 filmWave = 0.50f + 0.50f * cos(omv * 5.2f + float3(0.0f, 2.094395f, 4.18879f));
            float lum = max(dot(c, float3(0.2126f, 0.7152f, 0.0722f)), 0.14f);
            float3 thinFilm = lerp(c, lum * (0.35f + 1.15f * filmWave), saturate(0.22f + 0.78f * graze));
            metalF0 = lerp(metalF0, saturate(lerp(thinFilm, hueShifted, satMask)), pearl);
            float pTop = max(metalF0.r, max(metalF0.g, metalF0.b));
            pearlF90 = lerp(1.0f.xxx, saturate(metalF0 / max(pTop, 0.25f)), pearl * 0.75f);
        }
    #endif
    float skySharpness = 1.0f - saturate(metalRough);
    skySharpness *= skySharpness;
    const float skyZ = lerp(worldNormal.z, upReflect, skySharpness);
    float indoorHemi = (skyValid > 0.0f && TESR_PBRExtraData.y <= 1.0e-4f)
        ? (0.55f + 0.45f * saturate(skyZ * 0.5f + 0.5f))
        : 1.0f;
    float3 localEnv = ambient * (LIN_SCALE_AMBIENT * indoorHemi);
    [branch] if (LIN_SCALE_SKY > 0.0f && skyValid > 0.0f) {
        float3 sky = SkyAmbientElevation(skyZ);
        [branch] if (TESR_SharpSky.x > 0.0f) {
            float3 skySharp = SkyAmbientSharpened(getMetalSkyDirection(worldPos, worldNormal, upReflect), sky);
            sky = lerp(sky, skySharp, skySharpness);
        }
        localEnv += LinSky(sky) * LIN_SCALE_SKY;
    }
    float3 env = localEnv;
    #ifdef NVR_LIVE_CUBE
    [branch] if (TESR_EnvCube.x > 0.0f && skyValid > 0.0f && metallic > 0.20f) {
        float4 live = LiveCube(getMetalSkyDirection(worldPos, worldNormal, upReflect), metalRough);
        float3 liveLin = LinSky(live.rgb);
        liveLin /= 1.0f + max(liveLin.r, max(liveLin.g, liveLin.b)) * 0.25f;
        float localLum = dot(localEnv, float3(0.2126f, 0.7152f, 0.0722f));
        float liveLum = dot(liveLin, float3(0.2126f, 0.7152f, 0.0722f));
        // (2026-11-27 cube-visible) at most 2.5 x the local light, eased to 2.5 x CubeStrength above 1 (TESR_EnvCube.w = 1 / max(k, 1)):
        // a metal in shade keeps from glowing with a bright cube, but bright windows and lamps in it stay visible.
        const bool isIndoorIbl = TESR_PBRExtraData.y <= 1.0e-4f;
        float occW = isIndoorIbl ? lerp(1.0f, 0.88f, smoothstep(0.40f, 0.85f, metallic)) : 0.88f;
        float occ = lerp(1.0f, saturate((localLum * (isIndoorIbl ? 1.4f : 2.5f)) / max(liveLum * TESR_EnvCube.w, 1.0e-4f)), occW);
        env = lerp(localEnv, liveLin * occ, TESR_EnvCube.x * live.a);
    }
    #endif
    float3 iblOut = (1.0f - metallic) * dielKS * env;
    [branch] if (metallic > 0.0f) {
    #if !defined(NVR_SLOT_TIGHT)
        const float4 k0 = float4(-1.0f, -0.0275f, -0.572f, 0.022f);
        const float4 k1 = float4(1.0f, 0.0425f, 1.04f, -0.04f);
        float4 mixed = metalRough * k0 + k1;
        float bias0 = min(mixed.x * mixed.x, exp2(-9.28f * NdotV)) * mixed.x + mixed.y;
        float2 scaleBias = float2(-1.04f, 1.04f) * bias0 + mixed.zw;
        float ess = max(scaleBias.x + scaleBias.y, 0.15f);
        float3 msBoost = min(1.0f + metalF0 * (1.0f / ess - 1.0f), 2.0f);
        float f0Top = max(metalF0.r, max(metalF0.g, metalF0.b));
        float3 metalHue = saturate(metalF0 / max(f0Top, 0.18f));
        float3 baseF90 = lerp(metalHue, 1.0f.xxx, 0.35f);
        float smoothM = saturate(1.0f - metalRough);
        float f90Boost = (smoothM * smoothM) * smoothstep(0.03f, 0.25f, f0Top);
        pearlF90 = lerp(metalF0, max(pearlF90 * baseF90, metalF0), f90Boost);
        float3 totalRefl = (metalF0 * scaleBias.x + pearlF90 * max(scaleBias.y, 0.0f)) * msBoost * env;
        if (TESR_PBRExtraData.y <= 1.0e-4f)
            totalRefl *= smoothstep(0.82f, 0.28f, metalRough);
        [branch] if (TESR_SharpSky.y > 0.001f) {
            totalRefl *= CandyCoatAbsorption(metalF0, coatNdotV, TESR_SharpSky.y, 1.0f);
            float coatO = 1.0f - saturate(coatNdotV);
            float coatO2 = coatO * coatO;
            float coatF = (0.04f + 0.96f * (coatO2 * coatO2 * coatO)) * saturate(TESR_SharpSky.y);
            #if !defined(NVR_COAT_LEAN)
                float3 coatLocalEnv = localEnv;
                float coatUp = upReflect;
                [branch] if (skyValid > 0.0f) {
                    coatUp = reflect(normalize(worldPos), coatWorldNormal).z;
                    float3 coatSky = SkyAmbientElevation(coatUp);
                    [branch] if (TESR_SharpSky.x > 0.0f)
                        coatSky = SkyAmbientSharpened(getMetalSkyDirection(worldPos, coatWorldNormal, coatUp), coatSky);
                    coatLocalEnv = ambient * LIN_SCALE_AMBIENT + LinSky(coatSky) * LIN_SCALE_SKY;
                }
                float3 coatEnv = coatLocalEnv;
                #ifdef NVR_LIVE_CUBE
                [branch] if (TESR_EnvCube.x > 0.0f && skyValid > 0.0f) {
                    float4 coatLive = LiveCube(getMetalSkyDirection(worldPos, coatWorldNormal, coatUp), 0.06f);
                    float3 coatLin = LinSky(coatLive.rgb);
                    coatLin /= 1.0f + max(coatLin.r, max(coatLin.g, coatLin.b)) * 0.25f;
                    float coatLocLum = dot(coatLocalEnv, float3(0.2126f, 0.7152f, 0.0722f));
                    float coatLiveLum = dot(coatLin, float3(0.2126f, 0.7152f, 0.0722f));
                    float coatOcc = lerp(1.0f, saturate((coatLocLum * 2.5f) / max(coatLiveLum * TESR_EnvCube.w, 1.0e-4f)), 0.88f);
                    coatEnv = lerp(coatLocalEnv, coatLin * coatOcc, TESR_EnvCube.x * coatLive.a);
                }
                #endif
                totalRefl = totalRefl * (1.0f - coatF) + coatEnv * (coatF * 1.15f);
            #else
                totalRefl = totalRefl * (1.0f - coatF) + env * (coatF * 1.15f);
            #endif
        }
        iblOut += metallic * totalRefl * TESR_PBRMetalLook.z * getMaterialReflections();
    #else
        iblOut += metallic * EnvBRDFApprox(metalF0, metalRough, NdotV) * env * TESR_PBRMetalLook.z * getMaterialReflections();
    #endif
    }
    return iblOut * RmaosAmbient();
}

float3 getMetalAmbient(float3 ambient, float3 f0, float roughness, float NdotV, float upReflect, float skyValid,
                       float3 worldPos, float3 worldNormal, float3 coatWorldNormal, float coatNdotV) {
    return getSurfaceIBL(ambient, f0, roughness, NdotV, upReflect, skyValid, worldPos, worldNormal, coatWorldNormal, coatNdotV, 1.0f, 0.0f);
}
