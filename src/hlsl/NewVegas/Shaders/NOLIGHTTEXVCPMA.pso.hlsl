// UNOFFICIAL lit premultiplied-alpha particles (Shaders.Particles): vanilla NOLIGHTTEXVCPMA.pso, ported like NOLIGHTTEXVC.pso
// so blood mist and smoke drawn with premultiplied alpha take scene ambient, point lights and sun shadow cleanly while additive
// glow particles (near-zero alpha) stay bright and unlit.

#define RT_SUN_FORWARD_OFF
#include "includes/Shadow.hlsl"
#define PARTICLE_SUN_PHASE
#include "includes/ParticleLight.hlsl"

float4 MaterialColor : register(c0);
float4 Toggles : register(c1);
float4 FogColor : register(c2);

sampler2D DiffuseMap : register(s0);

#include "includes/SoftParticle.hlsl"

struct PS_INPUT {
    float4 uv : TEXCOORD0;             // xy: texture, z: alpha scale, w: fog
    float4 color : COLOR0;
    float4 shadowWorldPos : TEXCOORD1; // from NOLIGHT016/017/018/019.vso
    float4 vertexLight : TEXCOORD2;
    float4 depthSize : TEXCOORD3;      // x: view depth, y: particle size (0: not soft), zw: raw quad UV
    float2 screenPos : VPOS;
};

struct PS_OUTPUT {
    float4 color_0 : COLOR0;
};

PS_OUTPUT main(PS_INPUT IN) {
    PS_OUTPUT OUT;

    const float3 dPx = ddx(IN.shadowWorldPos.xyz);
    const float3 dPy = ddy(IN.shadowWorldPos.xyz);
    const float2 dQx = ddx(IN.depthSize.zw);
    const float2 dQy = ddy(IN.depthSize.zw);

    float4 base = tex2D(DiffuseMap, IN.uv.xy) * IN.color * MaterialColor;
    [branch] if (SHADOW_VS_PRESENT(IN.shadowWorldPos.w)) {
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
        const float opaqueFactor = saturate(base.a * 4.0f);
        const float redDom = saturate((base.r - max(base.g, base.b) * 1.8f - 0.12f) * 3.5f);
        base.rgb = lerp(base.rgb, pow(max(base.rgb, 0.0f), 1.65f) * float3(0.45f, 0.16f, 0.14f), redDom * opaqueFactor * TESR_ParticleData.x);
        const float3 pLight = ParticleLight(IN.vertexLight.rgb, IN.shadowWorldPos.xyz, shadowPos, IN.depthSize.y, isBillboard);
        base.rgb *= lerp(1.0f, pLight, opaqueFactor);
    }

    float alpha = base.a * IN.uv.z * SoftParticleFade(IN.screenPos, IN.depthSize.xy);
    float fog = IN.uv.w;
    OUT.color_0.rgb = base.rgb * (1.0f - fog) * alpha;
    OUT.color_0.a = 1.0f;
    return OUT;
}
