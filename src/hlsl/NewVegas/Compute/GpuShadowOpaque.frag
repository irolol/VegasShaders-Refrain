// Opaque sun shadow fragment shader (no discard -> preserves Early-Z).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuShadowOpaque.frag.spv GpuShadowOpaque.frag
#version 450

layout(location = 0) in vec2 v_clipZW;
layout(location = 1) in vec2 v_uv;
layout(location = 2) flat in uint v_texSlot;

layout(location = 0) out vec4 o_color;

void main() {
    o_color = vec4(v_clipZW.x / v_clipZW.y, 0.0, 0.0, 1.0);
}
