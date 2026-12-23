// Bindless GBufferV2 + FoliageDeferred SpeedTree leaf fragment shader (Step 1).
// Mirrors STLEAF2001.pso.hlsl + Includes/Leaf.hlsl + Includes/FoliageDeferred.hlsl.
// Build: glslangValidator -V --target-env vulkan1.2 -o GpuLeaf.frag.spv GpuLeaf.frag
#version 450
#extension GL_EXT_nonuniform_qualifier : require

struct GpuLeafFrame {
    vec4  vpRows[4];
    vec4  camWorldPos;     // w = linearSceneOut (0/1)
    vec4  viewport;        // z = linearGamma, w = invLinearGamma
    vec4  ambientColor;    // w = fogEnabled
    vec4  diffuseColor;
    vec4  fogColor;        // rgb = stored fog color, w = shadowFormatZ
    vec4  fogParams;       // x = fogStart, y = invFogRange, z = fogPower, w = mipBias
    vec4  sunDirWorld;
    vec4  translucency;    // w = alphaHashLive (0/1)
    vec4  alphaHash;       // x = mode, y = noiseOffset, z = edgeWidth+16*style, w = farCoverage
    vec4  leafStorm;
    vec4  plantWind[3];
    vec4  rockParams;
    vec4  rustleParams;
    vec4  windMatrixes[16];
    vec4  skySH[9];
    vec4  misc;            // w = debugMode
};

struct GpuLeafInstance {
    vec4  row0;
    vec4  row1;
    vec4  row2;
    vec4  camRightModel;   // w = alphaRef
    vec4  camUpModel;      // w = fadeAlpha
    vec4  sunDirModel;
    uvec4 geom;            // w = flags (bits 0..1 clampUV, bit 2 alphaTest, bit 3 hasSun)
    uvec4 tex;             // x = diffSlot
};

layout(set = 0, binding = 0) uniform sampler u_samplers[4];
layout(set = 0, binding = 1) uniform texture2D u_textures[];

layout(set = 1, binding = 0, std430) readonly buffer FrameBuf    { GpuLeafFrame f; };
layout(set = 1, binding = 1, std430) readonly buffer InstanceBuf { GpuLeafInstance instances[]; };

layout(location = 0) in vec3 v_worldPos;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec3 v_sunStored;
layout(location = 3) in vec3 v_ambStored;
layout(location = 4) in float v_fogAmt;
layout(location = 5) flat in uint v_instIdx;

layout(location = 0) out vec4 o_color;
layout(location = 1) out vec4 o_albedo;
layout(location = 2) out vec4 o_material;
layout(location = 3) out vec4 o_normal;

vec3 LinColor(vec3 c, float gamma) {
    return (gamma > 1.0) ? pow(max(c, vec3(0.0)), vec3(gamma)) : c;
}
vec3 LinEncode(vec3 c, float gamma, float invGamma) {
    return (gamma > 1.0) ? pow(max(c, vec3(0.0)), vec3(invGamma)) : c;
}
vec2 OctEncode(vec3 n) {
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1.0e-6);
    vec2 e = n.xy;
    if (n.z < 0.0) e = (1.0 - abs(e.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return e;
}

vec4 SampleLeafTexGrad(uint texSlot, uint smpIdx, vec2 uv, vec2 gx, vec2 gy) {
    if (smpIdx == 0u) return textureGrad(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[0]), uv, gx, gy);
    if (smpIdx == 1u) return textureGrad(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[1]), uv, gx, gy);
    if (smpIdx == 2u) return textureGrad(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[2]), uv, gx, gy);
    return textureGrad(sampler2D(u_textures[nonuniformEXT(texSlot)], u_samplers[3]), uv, gx, gy);
}

void main() {
    // Hoist derivatives before discard
    const vec3 dp1 = dFdx(v_worldPos);
    const vec3 dp2 = dFdy(v_worldPos);
    const vec2 duv1 = dFdx(v_uv);
    const vec2 duv2 = dFdy(v_uv);

    const GpuLeafInstance inst = instances[v_instIdx];
    const uint flags = inst.geom.w;
    const uint smpIdx = flags & 3u;
    const bool alphaTest = (flags & 4u) != 0u;
    const float mipBias = f.fogParams.w;
    const float gradScale = exp2(mipBias);

    vec4 albedo = vec4(1.0);
    if (inst.tex.x != 0u) {
        albedo = SampleLeafTexGrad(inst.tex.x, smpIdx, v_uv, duv1 * gradScale, duv2 * gradScale);
    }

    if (alphaTest) {
        const float alphaRef = (inst.camRightModel.w > 0.0) ? inst.camRightModel.w : 0.35;
        float cutAlpha = (albedo.a > alphaRef) ? 1.0 : 0.0;
        if (f.translucency.w > 0.5 && f.alphaHash.x > 0.5) {
            const float alphaFw = fwidth(albedo.a);
            const float style = floor(f.alphaHash.z * (1.0 / 16.0));
            const float width = max(alphaFw * max(f.alphaHash.z - 16.0 * style, 1.0), 0.06);
            const float coverage = clamp((albedo.a - alphaRef) / width + 0.5, 0.0, 1.0);
            if (coverage >= 0.996) {
                cutAlpha = 1.0;
            } else if (coverage <= 0.004) {
                cutAlpha = 0.0;
            } else {
                const vec2 vpos = gl_FragCoord.xy - vec2(0.5);
                const vec2 p = vpos + (style < 0.5 ? f.alphaHash.y : 0.0) + vec2(37.0);
                const float noise = fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))) + (style < 0.5 ? 0.0 : f.alphaHash.y));
                cutAlpha = (coverage > noise) ? 1.0 : 0.0;
            }
        }
        if (cutAlpha < 0.5) discard;
    }

    if (inst.camUpModel.w < 0.999) {
        const vec2 fadePos = gl_FragCoord.xy - vec2(0.5);
        const float ign = fract(52.9829189 * fract(dot(fadePos, vec2(0.06711056, 0.00583715))));
        if ((1.0 - ign) >= inst.camUpModel.w) discard;
    }

    const float gamma = f.viewport.z;
    const float invGamma = f.viewport.w;
    const vec3 a = clamp(LinColor(albedo.rgb, gamma), 0.0, 1.0);
    const vec3 rest = LinColor(v_ambStored, gamma);
    const vec3 sun  = LinColor(v_sunStored, gamma);

    // Exact FoliageDeferred leaf encoding (Includes/DeferredPixel.hlsl + Includes/FoliageDeferred.hlsl)
    const float keepQ = floor(clamp(1.0 - v_fogAmt, 0.0, 1.0) * 1023.0 + 0.5) / 1023.0;
    const float leafCode = 16.0 + floor(keepQ * 1023.0 + 0.5) / 64.0;
    const float sunLuma = dot(sun, vec3(0.2126, 0.7152, 0.0722));
    const float sunCode = 2.0 + ((gamma > 1.0 && sunLuma > 0.0) ? pow(sunLuma, invGamma) : max(sunLuma, 0.0));

    vec3 outColor = mix(LinEncode(a * rest, gamma, invGamma), f.fogColor.rgb, 1.0 - keepQ);
    const int dbgMode = int(f.misc.w + 0.5);
    if (dbgMode == 1 || dbgMode == 2) {
        outColor = vec3(0.20, 0.90, 0.55);
    }
    if (f.camWorldPos.w > 0.5 && gamma > 1.0) {
        outColor = pow(max(outColor, vec3(0.0)), vec3(gamma));
    }

    vec3 faceN = cross(dp1, dp2);
    const float fLen2 = dot(faceN, faceN);
    faceN = (fLen2 > 1.0e-12) ? (faceN * inversesqrt(fLen2)) : vec3(0.0, 0.0, 1.0);
    if (dot(faceN, v_worldPos) > 0.0) faceN = -faceN;
    const vec2 octN = OctEncode(faceN);
    const float dist = min(length(v_worldPos), 65000.0);

    o_color    = vec4(outColor, 1.0);
    o_albedo   = vec4(a, 1.0);
    o_material = vec4(5.0, leafCode, sunCode, 1.0);
    o_normal   = vec4(octN.x, octN.y, dist, 1.0);
}
