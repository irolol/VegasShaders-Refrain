#ifndef MATERIAL_PAYLOAD_GLSL
#define MATERIAL_PAYLOAD_GLSL

// Tier 3 thin full-res RGBA8_UNORM MaterialPayload sidecar:
//   R = metal8   [0, 1]
//   G = rough8   [0, 1]
//   B = rmaosAO8 [0, 1] (1.0 when no _rmaos.b authored AO is present)
//   A = F0_254   (0 = unpopulated sentinel; 1..255 = F0 in [0.000, 0.254] in exact 0.001 increments)
const float kMatPayloadMaxF0 = 0.254;
const float kMatPayloadSentinel = 0.5 / 255.0;

bool HasMaterialPayload(vec4 raw) {
    return raw.a > kMatPayloadSentinel;
}

vec4 EncodeMaterialPayload(float metal, float rough, float rmaosAO, float f0) {
    float r = clamp(metal, 0.0, 1.0);
    float g = clamp(rough, 0.0, 1.0);
    float b = clamp(rmaosAO, 0.0, 1.0);
    float f0Norm = clamp(f0 / kMatPayloadMaxF0, 0.0, 1.0);
    float a = (1.0 + floor(f0Norm * 254.0 + 0.5)) / 255.0;
    return vec4(r, g, b, a);
}

void DecodeMaterialPayload(vec4 raw, out float metal, out float rough, out float rmaosAO, out float f0) {
    metal = clamp(raw.r, 0.0, 1.0);
    rough = clamp(raw.g, 0.0, 1.0);
    rmaosAO = clamp(raw.b, 0.0, 1.0);
    float q = clamp(raw.a * 255.0 - 1.0, 0.0, 254.0);
    f0 = (q / 254.0) * kMatPayloadMaxF0;
}

#endif
