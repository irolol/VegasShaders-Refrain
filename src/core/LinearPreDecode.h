#pragma once

// UNOFFICIAL 2026-10-17 LinearPreDecode ([Shaders.PBR.Linear] PreDecode, needs a restart).
//
// With linear lighting on, every lit-object pixel decoded the same per-draw colour constants again: pow(colour, gamma) for the
// ambient (c1) and each light colour (PSLightColor, c3-c12), up to 8 colours = 48 quarter-rate log/exp per pixel in the 6-lamp
// shaders. Measured in the frame replay (evidence\objects-LOG.md L-O5): ~80% of linear lighting's cost indoors (0.47 of 0.59 ms)
// and ~40% at noon. Here they are decoded ONCE, on the CPU: the game's own registers stay exactly as the game sets them, and a
// decoded copy of c1 and c3-c12 goes to c64 and c66-c75 (copy register = 63 + game register; free in every ObjectTemplate pixel
// shader), which the shaders compiled with LIN_PREDECODED (ObjectTemplate.hlsl) read instead. Whenever such a shader is bound
// (or a state block / reset leaves one bound) the game's c1-c12 are read back from the device and every copy that does not
// match is remade; while it stays bound, the game's new values get their copies as they are set. (A first version tracked the
// game's values from its uploads only and lost them after state blocks: stale copies, a darker picture in game, L-O7.) Shaders register here when created (ShaderRecord::LoadShader)
// and leave when released; the hooks are core/ConstantFilter.h's (frame thread only). The CPU's powf and the GPU's pow
// (exp2(log2)) differ in the last bits only.
#include <d3d9.h>
#include <cmath>
#include <cstring>
#include <unordered_set>
#include "LeanHooks.h"	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x): Decoded / Tracked below are kept only while it is on

namespace LinearPreDecode {

	enum { Last = 12, CopyBase = 63, CopyFirst = 64, CopyLast = 75 };
	inline std::unordered_set<const void*> Shaders;	// pixel shaders compiled with LIN_PREDECODED
	inline float Gamma = 1.0f;					// [Shaders.PBR.Linear] Gamma as the shaders use it (TESR_LinearLighting.x), live
	inline bool SoftenAmbientChroma = false;	// UNOFFICIAL 2026-12-01 PBR v2 interiors: soften c1 cell ambient chroma from c^gamma toward c^1.23
	inline bool CopySoftenAmbientChroma = false;
	inline bool Active = false;					// a LIN_PREDECODED shader is bound
	inline bool CopiesValid = false;			// c64-c75 hold the decoded copies of every known game value, made with CopyGamma
	inline float CopyGamma = 1.0f;
	inline float Source[Last + 1][4] = {};		// the game value each copy in c64-c75 was made from
	inline bool SourceKnown[Last + 1] = {};
	inline unsigned StatReadFailures = 0;
	inline unsigned StatChecks = 0, StatMismatches = 0;	// F10 self-check (ConstantFilter.h PreDecodeCheck)
	inline unsigned StatCopies = 0, StatRefreshes = 0;
	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x), only kept while LeanHooks is on (ConstantFilter.h PreDecodeRestore): the copy made from
	// Source[r] and the gamma it was decoded with, and Tracked = Source[] equals the device's c1, c3-c12 since the last successful refresh
	// (cleared by any write to c0-c12 the hooks did not follow, a failed read-back, a state block / reset resync, a shader-set change).
	inline float Decoded[Last + 1][4] = {};
	inline float DecodedGamma[Last + 1] = {};
	inline bool DecodedSoftenAmbientChroma[Last + 1] = {};
	inline bool Tracked = false;

	inline bool Decodes(UINT r) { return r == 1 || (r >= 3 && r <= Last); }

	inline void SoftenChromaPreserveLuma(float* rgb, float power) {
		const float r = rgb[0] > 0.0f ? rgb[0] : 0.0f;
		const float g = rgb[1] > 0.0f ? rgb[1] : 0.0f;
		const float b = rgb[2] > 0.0f ? rgb[2] : 0.0f;
		const float lum = r * 0.2126f + g * 0.7152f + b * 0.0722f;
		if (lum <= 1.0e-6f) { rgb[0] = r; rgb[1] = g; rgb[2] = b; return; }
		const float sr = powf(r, power), sg = powf(g, power), sb = powf(b, power);
		const float sLum = sr * 0.2126f + sg * 0.7152f + sb * 0.0722f;
		const float scale = sLum > 1.0e-6f ? (lum / sLum) : 1.0f;
		rgb[0] = sr * scale;
		rgb[1] = sg * scale;
		rgb[2] = sb * scale;
	}

	inline void Decode(float* out, const float* in, float gamma) {
		for (int c = 0; c < 3; c++) out[c] = gamma > 1.0f ? powf(in[c] > 0.0f ? in[c] : 0.0f, gamma) : in[c];	// LinColor
		out[3] = in[3];
	}

	// UNOFFICIAL 2026-10-21 PreDecodeCache ([Main.Main.Performance], cpulimits; bench\deep-roadmap\CPU-LIMITS.md): a lamp-rich interior
	// makes ~28,000 decoded copies per frame (the Ultra-Luxe), three powf each, and the CPU sampler put ~6 % of the main thread there.
	// The colours repeat (the same lamps light many objects), so each channel value's powf result is kept in a small table keyed by
	// the value's exact bits: a hit returns exactly what powf returned for it before, so the copies are bit for bit the same.
	// The table empties when the gamma changes. Decode (above) stays the reference: the F10 self-check decodes with it, so it also
	// checks the table against powf.
	inline bool UseCache = false;	// the setting, read each frame (ConstantFilter::BeginFrame)
	struct PowEntry { UInt32 key; float value; };
	inline PowEntry PowTable[4096];
	inline float PowTableGamma = -1.0f;
	inline unsigned StatPowLookups = 0, StatPowMisses = 0;

	inline float CachedPow(float x, float gamma) {
		if (gamma != PowTableGamma) { memset(PowTable, 0xFF, sizeof(PowTable)); PowTableGamma = gamma; }	// key 0xFFFFFFFF (a NaN) = empty
		UInt32 bits;
		memcpy(&bits, &x, sizeof(bits));
		UInt32 h = (bits ^ (bits >> 16)) * 0x45D9F3Bu;
		h ^= h >> 16;
		PowEntry& e = PowTable[h & 4095];
		StatPowLookups++;
		if (e.key == bits) return e.value;
		StatPowMisses++;
		const float y = powf(x, gamma);
		e.key = bits;
		e.value = y;
		return y;
	}

	// Decode's result, through the table when PreDecodeCache is on (x is never NaN here: the clamp turns a NaN into 0).
	inline void DecodeFast(float* out, const float* in, float gamma) {
		if (!UseCache || gamma <= 1.0f) { Decode(out, in, gamma); return; }
		for (int c = 0; c < 3; c++) out[c] = CachedPow(in[c] > 0.0f ? in[c] : 0.0f, gamma);
		out[3] = in[3];
	}

	inline void DecodeReg(UINT r, float* out, const float* in, float gamma) {
		Decode(out, in, gamma);
		if (r == 1 && SoftenAmbientChroma && gamma > 1.0f) SoftenChromaPreserveLuma(out, 0.56f);
	}

	inline void DecodeRegFast(UINT r, float* out, const float* in, float gamma) {
		DecodeFast(out, in, gamma);
		if (r == 1 && SoftenAmbientChroma && gamma > 1.0f) SoftenChromaPreserveLuma(out, 0.56f);
	}

	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x): KeepDecoded stores a copy just decoded with Gamma (ConstantFilter.h Add / PreDecodeCopy,
	// lean only); a shader-set change ends Tracked (lean only: no write before the next refresh is trusted for the restore).
	inline void KeepDecoded(UINT r, const float* d) { memcpy(Decoded[r], d, sizeof(float) * 4); DecodedGamma[r] = Gamma; DecodedSoftenAmbientChroma[r] = SoftenAmbientChroma; }
	inline void Register(const void* shader) { if (shader) Shaders.insert(shader); if (LeanHooks::On) Tracked = false; }
	inline void Unregister(const void* shader) { if (shader) Shaders.erase(shader); if (LeanHooks::On) Tracked = false; }
	inline bool Is(const void* shader) { return shader && !Shaders.empty() && Shaders.count(shader) != 0; }
}
