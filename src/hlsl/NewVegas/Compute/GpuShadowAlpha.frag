// Alpha-tested sun shadow fragment shader (matches ShadowMap.pso.hlsl with SHADOW_FIXED_MODE == 3).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuShadowAlpha.frag.spv GpuShadowAlpha.frag
#version 450
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 0) uniform sampler u_samplers[4];
layout(set = 0, binding = 1) uniform texture2D u_textures[];

layout(location = 0) in vec2 v_clipZW;
layout(location = 1) in vec2 v_uv;
layout(location = 2) flat in uint v_texSlot;

layout(location = 0) out vec4 o_color;

void main() {
    if (v_texSlot != 0u) {
        float a = texture(sampler2D(u_textures[nonuniformEXT(v_texSlot)], u_samplers[0]), v_uv).a;
        if (a < 0.5) discard;
    }
    o_color = vec4(v_clipZW.x / v_clipZW.y, 0.0, 0.0, 1.0);
}
