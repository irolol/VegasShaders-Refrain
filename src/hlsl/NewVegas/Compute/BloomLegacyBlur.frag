// BloomLegacy passes 2 and 3 (BlurPass, horizontal then vertical) as Vulkan passes (needs NVR DXVK): Effects/BloomLegacy.fx.hlsl
// line for line. effects/BloomLegacy.cpp ExtRender; the offset mask is (1,0) for the first and (0,1) for the second.
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "Common.glsl"

layout(set = 1, binding = 0) uniform texture2D t_rendered;   // TESR_RenderedBuffer (LINEAR, CLAMP)

layout(push_constant) uniform Push {
    vec4 reciprocalResolution;  // 0: TESR_ReciprocalResolution
    vec2 offsetMask;            // 16: OffsetMaskH (1, 0) or OffsetMaskV (0, 1)
    uint samplerIndex;          // 24: LINEAR, CLAMP
} pc;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 o_color;

void main() {
    const vec2 stepDir = pc.reciprocalResolution.xy * pc.offsetMask;
    // Hardware bilinear fusion of the 13-tap symmetric Gaussian into 7 linear taps:
    // center (0.199471) + paired offsets (1+2), (3+4), (5+6).
    const float w12 = 0.176033 + 0.120985;
    const float o12 = (1.0 * 0.176033 + 2.0 * 0.120985) / w12;
    const float w34 = 0.064759 + 0.026995;
    const float o34 = (3.0 * 0.064759 + 4.0 * 0.026995) / w34;
    const float w56 = 0.008764 + 0.002216;
    const float o56 = (5.0 * 0.008764 + 6.0 * 0.002216) / w56;

    vec3 color = texture(sampler2D(t_rendered, NVR_SAMPLER(pc.samplerIndex)), uv).rgb * 0.199471;
    color += (texture(sampler2D(t_rendered, NVR_SAMPLER(pc.samplerIndex)), uv + stepDir * o12).rgb
            + texture(sampler2D(t_rendered, NVR_SAMPLER(pc.samplerIndex)), uv - stepDir * o12).rgb) * w12;
    color += (texture(sampler2D(t_rendered, NVR_SAMPLER(pc.samplerIndex)), uv + stepDir * o34).rgb
            + texture(sampler2D(t_rendered, NVR_SAMPLER(pc.samplerIndex)), uv - stepDir * o34).rgb) * w34;
    color += (texture(sampler2D(t_rendered, NVR_SAMPLER(pc.samplerIndex)), uv + stepDir * o56).rgb
            + texture(sampler2D(t_rendered, NVR_SAMPLER(pc.samplerIndex)), uv - stepDir * o56).rgb) * w56;

    o_color = vec4(color, 1.0);
}
