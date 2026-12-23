// UNOFFICIAL lit particles (Shaders.Particles, off by default): vanilla NOLIGHTTEXVC.pso, the unlit "texture x vertex
// colour" pixel shader, ported as is (fog modes included) with one addition: behind the particle vertex shaders
// (NOLIGHT016/017.vso, which write the sentinel) the colour is lit before the fog -- ambient and point lights from the
// vertex shader, the sun through its shadow here (Includes/ParticleLight.hlsl). Glows, muzzle flashes and lamp cards
// use this pixel shader with the game's own vertex shaders; SetShadersHook gives those draws the game's pixel shader
// back (D3D9 cannot pair this ps_3_0 shader with a vs_2_0 one), so they are untouched.

#define RT_SUN_FORWARD_OFF   // s15 is used by SoftParticle.hlsl (TESR_ParticleDepth); particles use ParticleVolumetricShadow, not RtSunForward
#include "includes/Shadow.hlsl"
#define PARTICLE_SUN_PHASE   // UNOFFICIAL 2026-11-09: the sun phase (smoke, dust; not the blood decals on characters)
#include "includes/ParticleLight.hlsl"

float4 MaterialColor : register(c0);
float4 Toggles : register(c1);  // x: fog fades to black (premultiplied), y: fog fades to white (additive)
float4 FogColor : register(c2);
float4 NVR_OuterLodClip : register(c95);

sampler2D DiffuseMap : register(s0);

#include "includes/SoftParticle.hlsl"   // UNOFFICIAL 2026-11-04 soft particles

struct PS_INPUT {
    float4 uv : TEXCOORD0;             // xy: texture, z: alpha scale, w: fog
    float4 color : COLOR0;
    float4 shadowWorldPos : TEXCOORD1; // from NOLIGHT016/017.vso only
    float4 vertexLight : TEXCOORD2;
    float4 depthSize : TEXCOORD3;      // x: view depth, y: the particle's size (0: not soft), zw: raw quad UV
    float2 screenPos : VPOS;
};

struct PS_OUTPUT {
    float4 color_0 : COLOR0;
};

PS_OUTPUT main(PS_INPUT IN) {
    PS_OUTPUT OUT;

    if (NVR_OuterLodClip.x > 0.0f) {
        float dOuter = (NVR_OuterLodClip.x - length(IN.shadowWorldPos.xy)) * NVR_OuterLodClip.y;
        if (dOuter >= 1.0f) {
            clip(-1.0f);
        } else if (dOuter > 0.0f) {
            float2 pIgn = floor(IN.screenPos.xy) + NVR_OuterLodClip.z;
            float nIgn = frac(52.9829189f * frac(dot(pIgn, float2(0.06711056f, 0.00583715f))));
            if (nIgn < dOuter) clip(-1.0f);
        }
    }

    const float3 dPx = ddx(IN.shadowWorldPos.xyz);
    const float3 dPy = ddy(IN.shadowWorldPos.xyz);
    const float2 dQx = ddx(IN.depthSize.zw);
    const float2 dQy = ddy(IN.depthSize.zw);

    float4 base = tex2D(DiffuseMap, IN.uv.xy) * IN.color * MaterialColor;
    // Particles (vertexLight.w 1) always; falloff cards (NOLIGHT006, w 2) only when blended normally -- the glowing
    // ones (muzzle and impact flashes, sparks) are additive, which the game marks with the fade-to-black fog mode.
    const bool normallyBlended = Toggles.x < 0.5f && Toggles.y < 0.5f;
    [branch] if (SHADOW_VS_PRESENT(IN.shadowWorldPos.w) && (IN.vertexLight.w < 1.5f || normallyBlended)) {
        if (normallyBlended) {
            // Deepen fluorescent cherry-red blood spray mist particles into dark horror crimson (leaves additive flashes/smoke untouched)
            const float redDom = saturate((base.r - max(base.g, base.b) * 1.8f - 0.12f) * 3.5f);
            base.rgb = lerp(base.rgb, pow(max(base.rgb, 0.0f), 1.65f) * float3(0.45f, 0.16f, 0.14f), redDom * TESR_ParticleData.x);
        }
        const bool isBillboard = IN.vertexLight.w < 1.5f;
        float3 shadowPos = IN.shadowWorldPos.xyz;
        if (isBillboard) {
            const float det = dQx.x * dQy.y - dQx.y * dQy.x;
            if (abs(det) > 1.0e-7f) {
                const float invDet = 1.0f / det;
                const float3 Eu = (dPx * dQy.y - dPy * dQx.y) * invDet;
                const float3 Ev = (dPy * dQx.x - dPx * dQy.x) * invDet;
                const float2 dq = IN.depthSize.zw - 0.5f;
                const float3 off = dq.x * Eu + dq.y * Ev;
                const float maxOff = IN.depthSize.y > 0.0f ? max(IN.depthSize.y, 16.0f) * 2.0f : 128.0f;
                if (dot(off, off) <= maxOff * maxOff) shadowPos -= off;
            }
        }
        base.rgb *= ParticleLight(IN.vertexLight.rgb, IN.shadowWorldPos.xyz, shadowPos, IN.depthSize.y, isBillboard);
    }

    float fog = IN.uv.w;
    float3 fogged = lerp(base.rgb, FogColor.rgb, fog);
    float3 premultiplied = base.rgb * (1.0f - fog);
    float3 additive = lerp(base.rgb, 1.0f, saturate(fog * 1.5f));
    OUT.color_0.rgb = lerp(lerp(fogged, premultiplied, Toggles.x), additive, Toggles.y);
    OUT.color_0.a = base.a * IN.uv.z;
    OUT.color_0.a *= SoftParticleFade(IN.screenPos, IN.depthSize.xy);   // UNOFFICIAL 2026-11-04 soft particles
    return OUT;
}
