// Opaque point-light cube shadow fragment shader (no discard -> preserves Early-Z).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuCubeShadowOpaque.frag.spv GpuCubeShadowOpaque.frag
#version 450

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
    float d = length(v_toLight) * pc.lightPosRange.w;
    o_color = vec4(d, d, d, d);
}
