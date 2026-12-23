// UNOFFICIAL: the environment-map pass ("chrome" reflections on guns, glass, metal props), replacing the game's
// SLS2050/SLS2051 vertex shaders and SLS2057/SLS2058 pixel shaders (src/effects/PBR.h). It is drawn on top of the
// object's own lighting: the object's cube map, along the reflected view, times its mask (the normal map's alpha or a
// custom mask) and the material's strength.
//
// The game's version adds that cube map at the same brightness whatever the light, with no reaction to it: a gun
// gleamed like chrome in a pitch-dark cave and looked the same at noon. Here it is first worked out exactly as the game
// did, then scaled by the light round the object ([Shaders.PBR.EnvMaps]): the ambient light and the sky along the
// reflected view, the same light the object shaders use (Object.hlsl getAmbientLighting). Lighting 0 gives the game's
// look. Where the first-person metal look is on (Object.hlsl getMetalAmbient), the metal already reflects its
// surroundings, so this pass is turned down there (WithMetal) rather than adding the reflection twice.
//
// VS: SLS2050 (and SLS2051, SKIN): the cube-space (world-aligned, camera-centred) tangent frame in TEXCOORD1-3 .xyz
//     -- tangent and binormal scaled by 0.1, as the game does, which flattens the normal map's bumps tenfold in the
//     reflection -- the view direction in their .w, the fog's visibility in TEXCOORD4.x, the vertex colour in COLOR0.
// PS: SLS2057, and SLS2058 (NEGATE_VIEW: the game's twin, which reads the view the other way round).
// Both stages must be shader model 3 together (D3D9 rejects a 2.x shader paired with a 3.0 one), so all four are
// replaced; SLS2050/2051 are the only game vertex shaders with this output layout.

#include "includes/Helpers.hlsl"	// shared code

#if defined(VS)	// vertex shader

struct VS_INPUT {	// the vertex stream
    float4 posOS : POSITION;
    float2 texc : TEXCOORD0;
    float3 normalOS : NORMAL;
    float3 tangentOS : TANGENT;
    float3 binormalOS : BINORMAL;
    float4 vcolor : COLOR0;
#ifdef SKIN	// skinned mesh
    float3 boneWeights : BLENDWEIGHT;
    float4 boneIndices : BLENDINDICES;
#endif
};

struct VS_OUTPUT {	// vertex to pixel
    float4 clipPos : POSITION;
    float2 texc : TEXCOORD0;
    float4 frameX : TEXCOORD1;   // cube-space x of axisT * 0.1, axisB * 0.1, axisN; w: toEye x
    float4 frameY : TEXCOORD2;   // ... y
    float4 frameZ : TEXCOORD3;   // ... z
    float2 fog : TEXCOORD4;      // x: 1 - fog, y: distance to the camera (the metal's fade, below)
    float3 rel : TEXCOORD5;      // UNOFFICIAL 2026-11-04 camera-relative world position (cube space: world-aligned, camera-centred) for EnvLightFade
    float3 vcolor : COLOR0;
};

#ifndef SKIN	// not: skinned mesh
    row_major float4x4 ModelViewProj : register(c0);	// object to clip space
    float4 ObjToCubeSpace[3] : register(c8);
#else
    #include "includes/SkinHelpers.hlsl"	// shared code
    #include "includes/PipboyFit.hlsl"	// UNOFFICIAL 2026-11-03 PipboyFit
    row_major float4x4 SkinModelViewProj : register(c1);	// bone space to clip space
    float4 ObjToCubeSpace[3] : register(c9);    // the game's SkinToCubeSpace
    float4 Bones[54] : register(c44);	// three rows a bone
#endif
float4 FogParam : register(c14);	// x fog far, y fog range, z fog power

VS_OUTPUT main(VS_INPUT vin) {
    VS_OUTPUT vout;
    float4 pos = vin.posOS;
    #ifndef SKIN	// not: skinned mesh
        float3 axisT = vin.tangentOS, axisB = vin.binormalOS, axisN = vin.normalOS;
        vout.clipPos = mul(ModelViewProj, pos);
    #else
        float4 boneOff = vin.boneIndices.zyxw * 765.01001;
        float4 boneW = vin.boneWeights.xyzz;
        boneW.w = 1 - weight(vin.boneWeights.xyz);
        float3x3 tbn = BonesTransformTBN(Bones, boneOff, boneW, vin.tangentOS, vin.binormalOS, vin.normalOS);
        float3 axisT = tbn[0], axisB = tbn[1], axisN = tbn[2];
        pos.w = 1;
        pos.xyz = BonesTransformPosition(Bones, boneOff, boneW, pos);
        pos.xyz = PipboyFitPosition(pos.xyz, boneOff, boneW);	// UNOFFICIAL 2026-11-03 PipboyFit (includes/PipboyFit.hlsl)
        vout.clipPos = mul(SkinModelViewProj, pos);
    #endif
    axisT *= 0.1f;
    axisB *= 0.1f;
    vout.frameX.xyz = float3(dot(axisT, ObjToCubeSpace[0].xyz), dot(axisB, ObjToCubeSpace[0].xyz), dot(axisN, ObjToCubeSpace[0].xyz));
    vout.frameY.xyz = float3(dot(axisT, ObjToCubeSpace[1].xyz), dot(axisB, ObjToCubeSpace[1].xyz), dot(axisN, ObjToCubeSpace[1].xyz));
    vout.frameZ.xyz = float3(dot(axisT, ObjToCubeSpace[2].xyz), dot(axisB, ObjToCubeSpace[2].xyz), dot(axisN, ObjToCubeSpace[2].xyz));
    // The toEye: from the vertex to the camera, which sits at cube space's origin.
    float3 toVertex = float3(dot(ObjToCubeSpace[0], pos), dot(ObjToCubeSpace[1], pos), dot(ObjToCubeSpace[2], pos));
    float3 toEye = normalize(-toVertex);
    vout.frameX.w = toEye.x;
    vout.frameY.w = toEye.y;
    vout.frameZ.w = toEye.z;
    // Fog as the object shaders work it out (ObjectTemplate.hlsl), reversed depth included; the game's own shader used
    // the clip pos as it was.
    float3 fogEye = vout.clipPos.xyz;
    #ifdef REVERSED_DEPTH	// NVR's reversed depth buffer
        fogEye.z = vout.clipPos.w - fogEye.z;
    #endif
    vout.fog.x = 1 - pow(1 - saturate((FogParam.x - length(fogEye)) / FogParam.y), FogParam.z);
    vout.fog.y = length(toVertex);
    vout.rel = toVertex;
    vout.texc = vin.texc;
    vout.vcolor = vin.vcolor.rgb;
    return vout;
}

#elif defined(PS)

#include "includes/SkyAmbient.hlsl"	// shared code
#if defined(LINEAR_LIGHTING_ON) && LINEAR_LIGHTING_ON
    #define LINEAR_LIGHTING
#endif
#include "includes/LinearLight.hlsl"	// UNOFFICIAL 2026-11-27 LinearSceneOut for linear world blending
// UNOFFICIAL CubeReflections: compiled in only when one of the CubeReflections settings is above 0 at startup (LIVE_CUBE from
// ShaderRecord::LoadShader), so that otherwise this pass is exactly what it was. s10 is free here (this pass reads s0, s1, s3).
#ifndef LIVE_CUBE
    #define LIVE_CUBE 0
#endif
#if LIVE_CUBE
    #include "includes/LiveCube.hlsl"
#endif

// UNOFFICIAL 2026-11-12 ReplaceForward (below, at TESR_ReflReplace): compiled in unless the includer defines it 0
#ifndef REFL_REPLACE_FORWARD
    #define REFL_REPLACE_FORWARD 1
#endif

struct PS_INPUT {	// vertex to pixel
    float2 texc : TEXCOORD0;
    float4 frameX : TEXCOORD1_centroid;
    float4 frameY : TEXCOORD2_centroid;
    float4 frameZ : TEXCOORD3_centroid;
    float2 fog : TEXCOORD4;
    float3 rel : TEXCOORD5;
    float3 vcolor : COLOR0;
#if REFL_REPLACE_FORWARD
    float2 vpos : VPOS;          // UNOFFICIAL 2026-11-12 ReplaceForward: the pixel (D3D9: whole numbers at pixel centres)
#endif
};

sampler2D NormalMap : register(s0);	// passes without the colour texture take the normal map first
samplerCUBE EnvironmentCubeMap : register(s1);
sampler2D CustomEnvMask : register(s3);
float4 AmbientColor : register(c1);      // rgb: the ambient light, a: the material's alpha (all the game's version used)
float4 EnvToggles : register(c27);       // x: tint by the vertex colour, z: reflection strength, w: 1 = custom mask, 0 = the normal map's alpha

float4 TESR_PBRData : register(c32);     // w: AmbientScale
float4 TESR_PBRExtraData : register(c33); // y: SkylightingScale, z: SkylightingDirectionality, w: where the metal has faded out
float4 TESR_PBRMetal : register(c34);    // x: the metal look's strength for this pass (Object.hlsl)
float4 TESR_PBREnv : register(c35);      // x: Lighting (0 the game's fixed brightness, 1 by the light), y: Strength, z: WithMetal, w: Reflectivity - 1 (PBR.cpp, 0 = as before)
// UNOFFICIAL 2026-11-04 EnvLightFade (core/EnvLightFade.h, set per env pass of a BSS2_Envmap_Light_Fade asset; 0 otherwise): [0] x -1 = on (a positive x is the object shaders' NVR_FlashLamp), y the game's
// per-object fade F (already in AmbientColor.a), z the sun's luminance, w the lamp's; [1] the lamp, camera-relative, w its reach;
// [2] the flashlight's beam axis, w cos of its outer edge; [3] x cos of its full-strength edge, y 1 = the lamp is the flashlight's
float4 EnvLightFade[4] : register(c28);
// UNOFFICIAL 2026-11-20: up to 2 additional active point lights for smooth multi-lamp crossblending at night (core/EnvLightFade.h):
// [0]/[1] xyz camera-relative lamp pos, w reach; luminances packed in EnvLightFade[3].zw (c31.zw, since FNV zeroes c39).
float4 EnvLightFadeExtra[2] : register(c37);
// UNOFFICIAL 2026-11-12 [Shaders.Reflections.Main] ReplaceForward (effects/Reflections/README.md "Replace, not add"): where the Reflections
// effect answered this pixel's reflection last frame (TESR_ReflectionsBuffer's alpha: the screen, the rays, its cube / grid / sky), this
// pass leaves that share of its cube map out, so the surface shows ONE reflection; where it had no answer (alpha 0: nothing reflects
// there, or the ray found nothing) the game's cube map stays, as the probe. TESR_ReflReplace (Reflections.cpp UpdateWaterConstants,
// core/ReflMaterial.h): x the share (0: off, or not the main scene: the branch is not taken and the picture is exactly as before); y 0 (the
// world scene): last frame's pixel is where the surface WAS (TESR_ReflReplaceReproject, camera-relative world -> that frame's clip space,
// pre-scaled into its RenderScale rect, as the RT water's), zw the largest uv to read (off that frame's picture: its nearest edge); y 1 (the
// first-person scene, which moves with the camera): the same screen place, zw one pixel of the scene target in UV. 2026-11-24: by the same
// screen place in the world too, a pan read where last frame a robot or a sign stood (alpha 0) and put the road's whole cube map back:
// bright copies of every outline trailing across the road (player handoff 2026-11-23). c36, c146-c149 and s11 are free in this pass (it
// reads c1, c27-c35, c37-c38, the sky's c136-c145, c190; s0, s1, s3, s10). A build that wants the pass byte for byte as before can define
// REFL_REPLACE_FORWARD 0 (as LIVE_CUBE).
#if REFL_REPLACE_FORWARD
float4 TESR_ReflReplace : register(c36);
row_major float4x4 TESR_ReflReplaceReproject : register(c146);
float4 TESR_ReflReplaceTexel : register(c150);
// One line (ShaderTextureValue::GetSamplerStateString reads the states only to the end of the register's line).
sampler2D TESR_ReflectionsBuffer : register(s11) = sampler_state { ADDRESSU = CLAMP; ADDRESSV = CLAMP; MAGFILTER = LINEAR; MINFILTER = LINEAR; MIPFILTER = NONE; };
#endif

float4 main(PS_INPUT pin) : COLOR0 {
    // The game's reflection, as it worked it out.
    float4 nmap = tex2D(NormalMap, pin.texc);
    float3 toEye = float3(pin.frameX.w, pin.frameY.w, pin.frameZ.w);
    #ifdef NEGATE_VIEW
        toEye = -toEye;
    #endif
    toEye = normalize(toEye);
    float3 nTS = normalize((nmap.xyz - 0.5f) * 2.0f);
    float3 N = normalize(float3(dot(nTS, pin.frameX.xyz), dot(nTS, pin.frameY.xyz), dot(nTS, pin.frameZ.xyz)));
    float3 reflected = 2.0f * dot(N, toEye) * N - toEye * dot(N, N);
    float3 refl = texCUBE(EnvironmentCubeMap, reflected).rgb;
    const float envAlpha = (EnvLightFade[0].x < -1.5f) ? EnvLightFade[0].y : AmbientColor.a;
    refl *= lerp(nmap.a, tex2D(CustomEnvMask, pin.texc).x, EnvToggles.w) * EnvToggles.z * envAlpha;
    refl = EnvToggles.x > 0.0f ? refl * pin.vcolor : refl;

    // UNOFFICIAL: by the light round the object -- the ambient light and the sky along the reflected view (cube space is
    // world-aligned), scaled as the object shaders scale them.
    // UNOFFICIAL SharpSky: that sky along the reflected toEye, sharper when [Shaders.PBR.Metal] SharpSky is on (SkyAmbient.hlsl).
    float3 skyReflected = SkyAmbientRadiance(normalize(reflected), TESR_PBRExtraData.z);
    [branch] if (TESR_SharpSky.x > 0.0f) skyReflected = SkyAmbientSharpened(normalize(reflected), skyReflected);
    float3 surroundings = AmbientColor.rgb * TESR_PBRData.w + skyReflected * TESR_PBRExtraData.y;
    // UNOFFICIAL 2026-10-13: never brighter than the game's own (at most 1). Indoors the ambient light can be high enough
    // that ambient x AmbientScale x Strength came to 2-3, and the reflection on the casinos' marble walls (env-mapped, with a
    // mask) was drawn at 1.5-3 times the game's: a pale sheen that the PBR-darkened walls under it showed up, sweeping across
    // them as the player moved (the user: "goes away with PBR off"). Dimmer in the dark, as before.
    refl *= min(lerp((1.0f).xxx, surroundings * TESR_PBREnv.y, TESR_PBREnv.x), 1.0f);
    #if LIVE_CUBE
    // UNOFFICIAL CubeReflections ([Shaders.PBR.EnvMaps]): what the camera actually saw round it along the reflected toEye
    // (includes/LiveCube.hlsl, already lit, so not scaled by the light again) in place of the game's painted cube map, as
    // far as the live cube has seen that direction. Through the same mask and strength.
    const float envMaskVal = lerp(nmap.a, tex2Dlod(CustomEnvMask, float4(pin.texc, 0.0f, 0.0f)).x, EnvToggles.w);
    [branch] if (TESR_EnvCube.y > 0.0f) {
        float4 live = LiveCube(reflected, lerp(0.42f, 0.06f, saturate(envMaskVal)));
        float livePeak = max(live.r, max(live.g, live.b));
        [flatten] if (livePeak > 0.85f) {
            float excess = livePeak - 0.85f;
            live.rgb *= (0.85f + 0.40f * (excess / (excess + 0.40f))) / livePeak;
        }
        float3 liveColor = live.rgb * (envMaskVal * EnvToggles.z * envAlpha);
        liveColor = EnvToggles.x > 0.0f ? liveColor * pin.vcolor : liveColor;
        refl = lerp(refl, liveColor, TESR_EnvCube.y * live.a);
    }
    #endif
    // Less where the metal look already reflects the surroundings, and back in full where it has faded out with distance
    // (Object.hlsl getMetalFade, by TESR_PBRExtraData.w).
    float metalFade = TESR_PBRExtraData.w > 0.0f ? 1.0f - smoothstep(0.6f * TESR_PBRExtraData.w, TESR_PBRExtraData.w, pin.fog.y) : 1.0f;
    refl *= lerp(1.0f, TESR_PBREnv.z, saturate(TESR_PBRMetal.x) * metalFade);
    refl *= 1.0f + TESR_PBREnv.w;  // UNOFFICIAL 2026-10-25 [Shaders.PBR.Main] Reflectivity
    #if REFL_REPLACE_FORWARD
    // UNOFFICIAL 2026-11-12 ReplaceForward (above): less by what the Reflections composite shows here instead (last frame's coverage)
    // P3 fix: clamp off-edge reprojected UVs into the previous RenderScale rect and dilate coverage on disocclusions to prevent silhouette ghosting.
    [branch] if (TESR_ReflReplace.x > 0.0f) {
        float2 lastUV = (pin.vpos + 0.5f) * TESR_ReflReplace.zw;   // first person: the same screen place
        float inside = 1.0f;
        const bool isWorld = TESR_ReflReplace.y < 0.5f;
        [branch] if (isWorld) {   // the world (2026-11-24): where this surface was last frame
            const float4 clip = mul(float4(pin.rel, 1.0f), TESR_ReflReplaceReproject);
            lastUV = clip.xy / max(clip.w, 1.0e-4f) * float2(0.5f, -0.5f) + 0.5f;
            inside = clip.w > 0.0f ? 1.0f : 0.0f;
            lastUV = clamp(lastUV, TESR_ReflReplaceTexel.zw, TESR_ReflReplace.zw);
        }
        float cov = saturate(tex2Dlod(TESR_ReflectionsBuffer, float4(lastUV, 0.0f, 0.0f)).a);
        [branch] if (inside > 0.5f && cov < 0.99f) {
            const float2 uvMin = TESR_ReflReplaceTexel.zw;
            const float2 uvMax = isWorld ? TESR_ReflReplace.zw : (1.0f - TESR_ReflReplaceTexel.zw);
            const float2 step2 = TESR_ReflReplaceTexel.xy * 2.0f;
            cov = max(cov, saturate(tex2Dlod(TESR_ReflectionsBuffer, float4(clamp(lastUV + float2( step2.x,  0.0f), uvMin, uvMax), 0.0f, 0.0f)).a));
            cov = max(cov, saturate(tex2Dlod(TESR_ReflectionsBuffer, float4(clamp(lastUV + float2(-step2.x,  0.0f), uvMin, uvMax), 0.0f, 0.0f)).a));
            cov = max(cov, saturate(tex2Dlod(TESR_ReflectionsBuffer, float4(clamp(lastUV + float2( 0.0f,  step2.y), uvMin, uvMax), 0.0f, 0.0f)).a));
            cov = max(cov, saturate(tex2Dlod(TESR_ReflectionsBuffer, float4(clamp(lastUV + float2( 0.0f, -step2.y), uvMin, uvMax), 0.0f, 0.0f)).a));
            [branch] if (isWorld) {
                const float2 step6 = TESR_ReflReplaceTexel.xy * 6.0f;
                cov = max(cov, saturate(tex2Dlod(TESR_ReflectionsBuffer, float4(clamp(lastUV + float2( step6.x,  step6.y), uvMin, uvMax), 0.0f, 0.0f)).a));
                cov = max(cov, saturate(tex2Dlod(TESR_ReflectionsBuffer, float4(clamp(lastUV + float2(-step6.x,  step6.y), uvMin, uvMax), 0.0f, 0.0f)).a));
                cov = max(cov, saturate(tex2Dlod(TESR_ReflectionsBuffer, float4(clamp(lastUV + float2( step6.x, -step6.y), uvMin, uvMax), 0.0f, 0.0f)).a));
                cov = max(cov, saturate(tex2Dlod(TESR_ReflectionsBuffer, float4(clamp(lastUV + float2(-step6.x, -step6.y), uvMin, uvMax), 0.0f, 0.0f)).a));
            }
        }
        refl *= 1.0f - TESR_ReflReplace.x * inside * cov;
    }
    #endif
    // UNOFFICIAL 2026-11-04 EnvLightFade: the lamp's share per pixel, a smooth fall to its reach (and the flashlight's cone), in place of the
    // game's one value for the whole object (its distance to the object's centre, a straight 1 - d/r)
    [branch] if (EnvLightFade[0].x < -0.5f && EnvLightFade[0].y > 1.0e-4f) {
        const float3 toPixel = pin.rel - EnvLightFade[1].xyz;
        const float share2 = dot(toPixel, toPixel) / (EnvLightFade[1].w * EnvLightFade[1].w);
        const float window = saturate(1.0f - share2);
        float lampFade = EnvLightFade[0].w * window * window;
        [flatten] if (EnvLightFade[3].y > 0.5f) {
            const float cone = smoothstep(EnvLightFade[2].w, EnvLightFade[3].x, dot(toPixel, EnvLightFade[2].xyz) * rsqrt(max(dot(toPixel, toPixel), 1.0f)));
            lampFade *= cone * cone;
        }
        [flatten] if (EnvLightFade[3].z > 0.0f && EnvLightFadeExtra[0].w > 1.0f) {
            const float3 tp1 = pin.rel - EnvLightFadeExtra[0].xyz;
            const float w1 = saturate(1.0f - dot(tp1, tp1) / (EnvLightFadeExtra[0].w * EnvLightFadeExtra[0].w));
            lampFade += EnvLightFade[3].z * w1 * w1;
        }
        [flatten] if (EnvLightFade[3].w > 0.0f && EnvLightFadeExtra[1].w > 1.0f) {
            const float3 tp2 = pin.rel - EnvLightFadeExtra[1].xyz;
            const float w2 = saturate(1.0f - dot(tp2, tp2) / (EnvLightFadeExtra[1].w * EnvLightFadeExtra[1].w));
            lampFade += EnvLightFade[3].w * w2 * w2;
        }
        refl *= (EnvLightFade[0].x < -1.5f)
            ? max(EnvLightFade[0].z, lampFade)
            : min(max(EnvLightFade[0].z, lampFade) / EnvLightFade[0].y, 64.0f);
    }
    refl = max(refl, 0.0f);
    float reflPeak = max(refl.r, max(refl.g, refl.b));
    [flatten] if (reflPeak > 1.0f) {
        float reflExcess = reflPeak - 1.0f;
        refl *= (1.0f + 0.75f * (reflExcess / (reflExcess + 0.75f))) / reflPeak;
    }
    return float4(LinearSceneOut(refl * pin.fog.x), 1.0f);
}

#endif
