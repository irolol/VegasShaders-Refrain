// AAA PBR DOF Pass 3a (Vulkan GPU-Driven Indirect Geometry VS): Expands each extracted HDR highlight sprite
// into a tight camera-facing quad covering its physical aperture bokeh disc (plus diffraction/aberration pad).
// Uses ID3D9NvrExtGeometryScene::DrawGeometryScene with pIndirectArgs (VkDrawIndirectCommand written on GPU
// by DepthOfFieldPbrPrefilter.comp). No samplers or push constants in vertex stage per NvrDxvkExt contract.
//
// Build: glslangValidator -V --target-env vulkan1.1 -S vert -o DepthOfFieldPbrScatterVS.spv DepthOfFieldPbrScatter.vert
#version 450

struct PbrBokehSprite {
    vec2  posHalf;
    float cocFull;
    float depthM;
    vec3  energy;
    float highlight;
    vec2  screenUV;
    vec2  pad;
};

layout(set = 0, binding = 1, std430) readonly buffer SpriteBuf {
    PbrBokehSprite sprites[];
};

layout(set = 0, binding = 2, std140) uniform PbrDofUniforms {
    mat4 viewTransform;
    mat4 projTransform;
    mat4 prevViewTransform;
    vec4 prevProjection;
    vec4 cameraDelta;
    vec4 res;
    vec4 halfRes;
    vec4 tileRes;
    vec4 lens;
    vec4 focus;
    vec4 depthCfg;
    vec4 jitter;
    vec4 weapon;
    vec4 pipboy;
    vec4 aperture;
    vec4 optics;
    vec4 aberrations;
    vec4 hdr;
    vec4 quality;
    vec4 distant;
    vec4 worldRect;
} u;

layout(location = 0) out vec2  o_local;     // normalized disc coordinates (|p| = 1 on nominal bokeh edge)
layout(location = 1) flat out vec3  o_energy;
layout(location = 2) flat out float o_cocFull;
layout(location = 3) flat out float o_depthM;
layout(location = 4) flat out float o_highlight;
layout(location = 5) flat out vec2  o_screenUV;

const vec2 kQuad[6] = vec2[6](
    vec2(-1.0, -1.0), vec2( 1.0, -1.0), vec2( 1.0,  1.0),
    vec2(-1.0, -1.0), vec2( 1.0,  1.0), vec2(-1.0,  1.0)
);

void main() {
    uint maxSpr = uint(max(u.quality.y * u.cameraDelta.w, 64.0));
    if (uint(gl_InstanceIndex) >= maxSpr) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        return;
    }

    PbrBokehSprite s = sprites[gl_InstanceIndex];
    float rHalf = abs(s.cocFull) * 0.5;
    if (rHalf < 0.75 || dot(s.energy, vec3(1.0)) <= 1.0e-5) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        return;
    }

    // Clamp max scatter quad radius safely so fillrate stays bounded on giant macro blurs.
    float maxQuadR = max(u.lens.w * 0.55, 8.0);
    rHalf = min(rHalf, maxQuadR);

    // Pad quad slightly for AA edge, chromatic aberration rim, bokeh distortion & optional diffraction spikes.
    float padScale = 1.15 + u.aberrations.y * 0.14 + abs(u.aberrations.w) * 0.25 + ((u.hdr.w > 0.05) ? 0.65 : 0.0);
    vec2 corner = kQuad[gl_VertexIndex % 6];
    vec2 local = corner * padScale;

    vec2 pxPos = s.posHalf + local * rHalf;
    vec2 ndc = (pxPos * u.halfRes.zw) * 2.0 - 1.0;

    gl_Position = vec4(ndc, 0.0, 1.0);
    o_local     = local;
    o_energy    = s.energy;
    o_cocFull   = s.cocFull;
    o_depthM    = s.depthM;
    o_highlight = s.highlight;
    o_screenUV  = s.screenUV;
}
