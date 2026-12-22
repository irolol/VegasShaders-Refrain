// Alpha-tested + dithered sun shadow caster fragment shader for GPU-driven vanilla grass cards (1.9-gpuworld).
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuGrassCardShadow.frag.spv GpuGrassCardShadow.frag
#version 450
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 0) uniform sampler u_samplers[4];
layout(set = 0, binding = 1) uniform texture2D u_textures[];

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec2 v_depthAndFade;
layout(location = 2) flat in uint v_texSlot;

layout(location = 0) out vec4 o_color;

void main() {
    if (v_texSlot != 0u) {
        const float a = texture(sampler2D(u_textures[nonuniformEXT(v_texSlot)], u_samplers[0]), v_uv).a;
        if (a < 0.4) discard;
    }
    const float dither = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    if (v_depthAndFade.y < dither) discard;
    o_color = vec4(v_depthAndFade.x, 0.0, 0.0, 1.0);
}
