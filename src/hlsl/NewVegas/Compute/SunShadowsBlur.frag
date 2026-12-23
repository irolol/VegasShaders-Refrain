// SunShadows' contact-shadow blurs as a Vulkan pass: Effects/SunShadows.fx.hlsl, line for line. pc.pass 0: DepthBlurKeep with
// OffsetMaskH, 1: DepthBlurKeep with OffsetMaskV (both: TESR_ShadowScreenSpaceData.y, 3500, SSS_MAXDEPTH), 2: FinalContactBlur.
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "SunShadows.glsl"

void main() {
    vec2 ruv = toRectUV(uv);
    vec2 OffsetMask = pc.pass == 0u ? vec2(1.0, 0.0) : vec2(0.0, 1.0);
    vec4 shadow = DepthBlurKeep(ruv, OffsetMask, cb.screenSpaceData.y, 3500.0, SSS_MAXDEPTH);
    if (pc.pass != 2u) { o_color = shadow; return; }

    // FinalContactBlur
    if (readDepthLod(ruv) > SSS_MAXDEPTH) { o_color = shadow; return; }
    float sExp = max(cb.screenSpaceData.w, 0.0);
    o_color = sExp < 1.0e-4 ? vec4(1.0) : mix(vec4(0.0), pow(max(shadow, vec4(1.0e-6)), vec4(sExp)), greaterThan(shadow, vec4(0.0)));
}
