// Reflections technique 6 (Filter, one face of one mip level per draw) as a Vulkan pass: Effects/Reflections.fx.hlsl FilterPS.
// Mips >= 1 use Karis 2013 importance-sampled GGX filtering so roughness maps cleanly to mip levels for PBR v2 IBL & SSR.
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "Reflections.glsl"

float RadicalInverseVdC(uint bits) {
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10;
}

vec2 Hammersley(uint i, uint N) {
    return vec2(float(i) / float(N), RadicalInverseVdC(i));
}

void main() {
    vec2 vpos = floor(gl_FragCoord.xy);
    vec2 st = (vpos + 0.5) / CubeSize * 2.0 - 1.0;
    vec3 dir = FaceDirection(CubeFace, st);
    if (CubeMip < 0.5) { o_color = textureLod(samplerCube(t_captureNew, LINEAR_S), dir, 0.0); return; }

    vec3 N = normalize(dir);
    float maxMip = max(CubeLastMip, 5.0);
    float roughness = clamp(CubeMip / maxMip, 0.04, 1.0);
    float a = roughness * roughness;
    float a2 = a * a;

    vec3 up = abs(N.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
    vec3 T = normalize(cross(up, N));
    vec3 B = cross(N, T);

    uint sampleCount = CubeMip < 2.5 ? 12u : (CubeMip < 4.5 ? 16u : 20u);
    float baseSize = max(CubeSize * exp2(CubeMip), 1.0);
    float saTexel = 4.0 * 3.14159265 / (6.0 * baseSize * baseSize);
    vec3 sumRgb = vec3(0.0);
    float sumA = 0.0;
    float totalWeight = 0.0;
    for (uint i = 0u; i < sampleCount; i++) {
        vec2 xi = Hammersley(i, sampleCount);
        float phi = 6.28318530718 * xi.x;
        float cosTheta = sqrt((1.0 - xi.y) / (1.0 + (a2 - 1.0) * xi.y));
        float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
        vec3 H = normalize(T * (cos(phi) * sinTheta) + B * (sin(phi) * sinTheta) + N * cosTheta);
        vec3 L = normalize(2.0 * dot(N, H) * H - N);
        float NdotL = dot(N, L);
        if (NdotL > 0.0) {
            float NdotH = max(cosTheta, 1.0e-4);
            float dDenom = NdotH * NdotH * (a2 - 1.0) + 1.0;
            float D = a2 / (3.14159265 * dDenom * dDenom);
            float pdf = max(D * 0.25, 1.0e-4);
            float saSample = 1.0 / (float(sampleCount) * pdf);
            float mipLevel = clamp(0.5 * log2(saSample / saTexel) + 0.5, 0.0, maxMip);
            vec4 s = textureLod(samplerCube(t_captureNew, MIP_S), L, mipLevel);
            sumRgb += Tame(s.rgb) * NdotL;
            sumA += s.a * NdotL;
            totalWeight += NdotL;
        }
    }
    float invW = 1.0 / max(totalWeight, 1.0e-4);
    o_color = vec4(Untame(sumRgb * invW), sumA * invW);
}
