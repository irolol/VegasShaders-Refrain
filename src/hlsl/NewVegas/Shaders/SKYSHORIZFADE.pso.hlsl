// Night sky

uniform sampler2D TexMap : register(s0);

uniform float4 TESR_GameTime : register(c5);
uniform float4 TESR_DebugVar : register(c6);
uniform float4 TESR_SkyData : register(c7);
uniform float4 TESR_CloudData : register(c8);
uniform float4 TESR_SunPosition : register(c9);
uniform float4 TESR_SunAmount : register(c10);
uniform float4 TESR_ReciprocalResolution : register(c22);
uniform row_major float4x4 TESR_InvProjectionTransform : register(c23);
uniform row_major float4x4 TESR_InvViewTransform : register(c27);
uniform float4 TESR_RenderScale : register(c31);
uniform float4 TESR_MoonDisc : register(c33);

struct VtxAttrs {
    float2 f_tex_uv : TEXCOORD0;
    float2 f_position : VPOS;
    float f_texcoord_2 : TEXCOORD2;
    float3 f_location : TEXCOORD1;
    float4 f_color_0 : COLOR0;
};

struct VtxVaryings {
    float4 f_color_0 : COLOR0;
};

// 3D value noise: a random value in [0, 1) at each whole-number lattice point, blended between the 8 corners of the cell
// with a smoothstep curve. Output in [0, 1), mean 0.5, one lattice cell per unit. Written for Vegas Shaders (2026-11-15);
// it replaces upstream's copy of a Shadertoy noise under CC BY-NC-SA 3.0 (not GPL-compatible), with the same range and scale.
// Lattice hash: Dave Hoskins' "Hash without Sine" hash13, MIT, Copyright (c) 2014 David Hoskins (shadertoy.com/view/4djSRW).
float hash(float3 p3)
{
    p3 = frac(p3 * 0.1031);
    p3 += dot(p3, p3.zyx + 31.32);
    return frac((p3.x + p3.y) * p3.z);
}

float noise(float3 xx)
{
    float3 cell = floor(xx);
    float3 ff = frac(xx);
    ff = ff * ff * (3.0 - 2.0 * ff);
    float z0 = lerp(lerp(hash(cell), hash(cell + float3(1, 0, 0)), ff.x),
                    lerp(hash(cell + float3(0, 1, 0)), hash(cell + float3(1, 1, 0)), ff.x), ff.y);
    float z1 = lerp(lerp(hash(cell + float3(0, 0, 1)), hash(cell + float3(1, 0, 1)), ff.x),
                    lerp(hash(cell + float3(0, 1, 1)), hash(cell + float3(1, 1, 1)), ff.x), ff.y);
    return lerp(z0, z1, ff.z);
}

#include "includes/Helpers.hlsl"

VtxVaryings main(VtxAttrs pa) {
    VtxVaryings pr;

    if (TESR_SkyData.w <= 0.0f || pa.f_color_0.a <= 0.0f || pa.f_texcoord_2.x <= 0.0f) {
        clip(-1);
        pr.f_color_0 = 0.0f;
        return pr;
    }

    float4 stars_c = linearize(tex2D(TexMap, pa.f_tex_uv.xy));
    if (stars_c.a <= 0.001f) {
        clip(-1);
        pr.f_color_0 = 0.0f;
        return pr;
    }
    float4 loc_skytint = linearize(pa.f_color_0);

    float star_flicker = 0.05;
    float noise_scale = 4;
    float flicker_speed = 0.1 * TESR_CloudData.y;

    float3 eye_dir = normalize(pa.f_location);
  
    // create animated noise to modulate star brightness
    float stars_luma = smoothstep(0, 1, luma(stars_c.rgb)); // only pick the brightest areas of the sky for the flicker

    float nn = noise(noise_scale * eye_dir);
    nn *= noise((TESR_GameTime.x * flicker_speed).xxx + noise_scale * eye_dir) * 2;

    // Occlude stars behind the lunar disc without writing depth into INTZ (so VolumetricClouds stay in front of the moon).
    // TESR_MoonDisc carries the live unclamped moon direction (.xyz) and cos(angular radius) (.w; 2.0 when no moon is visible).
    float moon_mask = 1.0f;
    if (TESR_MoonDisc.w > 0.5f && TESR_MoonDisc.w < 1.5f) {
        float2 s01 = (pa.f_position + 0.5f) * TESR_ReciprocalResolution.xy * TESR_RenderScale.zw;
        float2 ndc = float2(s01.x * 2.0f - 1.0f, 1.0f - s01.y * 2.0f);
        float4 view_p = mul(float4(ndc, 0.5f, 1.0f), TESR_InvProjectionTransform);
        float3 world_dir = normalize(mul(float4(view_p.xyz / view_p.w, 0.0f), TESR_InvViewTransform).xyz);
        float moon_cos = dot(world_dir, TESR_MoonDisc.xyz);
        moon_mask = 1.0f - smoothstep(TESR_MoonDisc.w - 0.0003f, TESR_MoonDisc.w + 0.0003f, moon_cos);
        if (moon_mask <= 0.001f) {
            clip(-1);
            pr.f_color_0 = 0.0f;
            return pr;
        }
    }

    pr.f_color_0.a = (stars_c.a * loc_skytint.a) * pa.f_texcoord_2.x * TESR_SkyData.w * moon_mask;
    stars_c.rgb = stars_c.rgb * (nn * 100 * stars_luma + 1) * loc_skytint.rgb;
    stars_c.rgb = delinearize(stars_c).rgb; //delinearise
    pr.f_color_0.rgb = stars_c.rgb * moon_mask;
    return pr;
};
