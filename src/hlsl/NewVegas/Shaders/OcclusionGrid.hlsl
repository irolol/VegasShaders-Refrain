// UNOFFICIAL 2026-11-29 Occlusion ([Main.Main.Performance] Occlusion, core/Occlusion.h; docs/DESIGN.md "Occlusion culling"): the occluder
// grid. One pixel of the small target per 8 x 8 pixels (read with a 1 pixel ring around them) of the world's part of the screen. From the world's linear view z
// (TESR_DeferredDepthLinear, R32F, made at the main opaque list's end) and the G-buffer's COLOR3 (a = 2 on actors), each cell keeps
//   x: the FARTHEST view z of its pixels that may hide things (actor pixels and empty sky count as "nothing in front": 1e30),
//   y: the NEAREST view z of all its pixels (actors included),
//   z: the FARTHEST view z with actors counted (only the false-cull check reads it: that frame, an NPC hid what was behind it).
// Anything whose nearest point lies beyond x hides behind the cell everywhere in it. Read back by the CPU a few frames later.
// Each row of 8 reads is unrolled (issued at once; a fully dynamic loop cost 0.34 ms on an RTX 4070 Ti SUPER at 1080p, 2026-11-29;
// all 64 unrolled exceed ps_3_0's temp registers, X4505).

float4 OG_Size : register(c0);		// x rect width, y rect height (the world's part of the texture, pixels), z 1 / texture width, w 1 / texture height
float4 OG_Cell : register(c1);		// z 1 = COLOR3 bound
sampler2D OG_Depth : register(s0);	// TESR_DeferredDepthLinear (R32F view z), POINT, CLAMP
sampler2D OG_Normals : register(s1);	// TESR_CapturedNormalsBuffer (COLOR3), POINT, CLAMP

static const float kNothing = 1.0e30f;

float4 main(float2 vpos : VPOS) : COLOR0 {
    // the cell's 8 x 8 pixels and the ring of 1 pixel around them (10 x 10): TAA / DLSS jitter moves the picture by up to half a pixel a
    // frame, and at a grazing angle that half pixel changes the ground's depth in a cell by hundreds of units (bench 2026-11-30: the 8 x 8
    // grid wrongly hid about 1 flat object a frame on the Strip, a few pixels of it)
    const float2 first = floor(vpos) * 8.0f - 1.0f;
    const float2 last = OG_Size.xy - 1.0f;	// pixels past the rect's edge read its last row / column (CLAMP within the rect)
    float farthest = 0.0f, nearest = kNothing, farthestAll = 0.0f;
    // Two rows at a time, sampling OG_Normals per pixel so actor edges never leak static occluder depth into neighbors.
    [loop] for (int j = 0; j < 10; j += 2) {
        [unroll] for (int i = 0; i < 10; i += 2) {
            const float2 block = first + float2(i, j);
            [unroll] for (int k = 0; k < 4; k++) {
                const float2 px = clamp(block + float2(k == 1 || k == 3 ? 1.0f : 0.0f, k >= 2 ? 1.0f : 0.0f), 0.0f, last);
                const float2 uv = (px + 0.5f) * OG_Size.zw;
                const float kind = OG_Cell.z > 0.5f ? tex2Dlod(OG_Normals, float4(uv, 0.0f, 0.0f)).a : 0.0f;
                const bool actor = kind > 1.5f;	// actors never hide anything
                float z = tex2Dlod(OG_Depth, float4(uv, 0.0f, 0.0f)).x;
                z = (z > 0.0f && z < 1.0e7f) ? z : kNothing;	// cleared depth (sky) or a bad value: nothing there
                nearest = min(nearest, z);
                farthestAll = max(farthestAll, z);
                farthest = max(farthest, actor ? kNothing : z);
            }
        }
    }
    return float4(farthest, nearest, farthestAll, 1.0f);
}
