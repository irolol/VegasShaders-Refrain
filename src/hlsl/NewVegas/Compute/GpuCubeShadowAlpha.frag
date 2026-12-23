// Alpha-tested point-light cube shadow fragment shader (matches ShadowCubeMap.pso.hlsl alpha < 0.2).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuCubeShadowAlpha.frag.spv GpuCubeShadowAlpha.frag
#version 450
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 0) uniform sampler u_samplers[4];
layout(set = 0, binding = 1) uniform texture2D u_textures[];

layout(push_constant) uniform CubeShadowPush {
    vec4  vpRows[4];
    vec4  lightPosRange;
    uvec4 meta;
} pc;

layout(location = 0) in vec3 v_toLight;
layout(location = 1) in vec2 v_uv;
layout(location = 2) flat in uint v_texSlot;

layout(location = 0) out vec4 o_color;

void main() {
    if (v_texSlot != 0u) {
        float a = texture(sampler2D(u_textures[nonuniformEXT(v_texSlot)], u_samplers[0]), v_uv).a;
        if (a < 0.2) discard;
    }
    float d = length(v_toLight) * pc.lightPosRange.w;
    o_color = vec4(d, d, d, d);
}
