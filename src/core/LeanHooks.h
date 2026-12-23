#pragma once
// UNOFFICIAL 2026-11-30 engine-cpu-2x (docs/next/ENGINE-CPU-2X.md): [Main.Main.Performance] LeanHooks, live.
// One master switch for the exact, cheaper versions of Vegas Shaders' own main-thread CPU work (the constant filter's compare and thread
// test, settings reads by name, per-draw checks, lamp shadow caster checks ...). Each site keeps today's code under `!LeanHooks::On`, so
// false runs the code before 2026-11-30 exactly; true takes the lean path, which makes the same device calls with the same arguments.
// Latched once a frame on the frame thread (Render.cpp, before ConstantFilter::BeginFrame), so a menu change takes effect at the next
// frame and never inside one. Flipped: Changed is true for that one frame (sites that keep a cache of their own reset it then).
#include <intrin.h>	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x settings): __readfsdword (OnFrameThread)
#include <string.h>	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x drawchain): strncpy_s (TexSame's self-check)
#include "TestTools.h"	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x drawchain): NVR_TEST_TOOLS (TexSame's self-check)

extern "C" IMAGE_DOS_HEADER __ImageBase;	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x settings): this DLL's headers (FindRdata)

namespace LeanHooks {
	inline bool On = false;
	inline bool Changed = false;
	inline unsigned Flips = 0;
	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x settings): the frame thread's id from the TEB (fs:[24h], what GetCurrentThreadId reads
	// on x86 Windows and Wine), taken by Latch; 0 before the first frame. The caches only one thread may touch (the settings reads,
	// ShaderManager::FindConstant) are used only where OnFrameThread() holds; any other thread takes its plain path.
	inline unsigned long Thread = 0;
	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x settings): this DLL's read-only .rdata section, where the compiler puts string literals.
	// Its pages cannot be written, so a pointer into it always reads the same text: two equal such pointers name the same string. Found
	// once by Latch from the DLL's own section table (the section named exactly .rdata, not writable); none: RdataSize 0, nothing is admitted.
	inline uintptr_t RdataBegin = 0, RdataSize = 0;
	inline bool RdataLooked = false;
	inline void FindRdata() {
		RdataLooked = true;
		const BYTE* base = (const BYTE*)&__ImageBase;
		if (((const IMAGE_DOS_HEADER*)base)->e_magic != IMAGE_DOS_SIGNATURE) return;
		const IMAGE_NT_HEADERS* headers = (const IMAGE_NT_HEADERS*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
		if (headers->Signature != IMAGE_NT_SIGNATURE) return;
		const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(headers);
		for (WORD n = 0; n < headers->FileHeader.NumberOfSections; n++, section++) {
			if (memcmp(section->Name, ".rdata\0\0", IMAGE_SIZEOF_SHORT_NAME) != 0 || (section->Characteristics & IMAGE_SCN_MEM_WRITE)) continue;
			RdataBegin = (uintptr_t)base + section->VirtualAddress;
			RdataSize = section->Misc.VirtualSize;
			return;
		}
	}
	inline void Latch(bool want) {
		Changed = want != On;
		if (Changed) Flips++;
		On = want;
		Thread = __readfsdword(0x24);	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x settings)
		if (!RdataLooked) FindRdata();
	}
	__forceinline bool OnFrameThread() { return Thread != 0 && __readfsdword(0x24) == Thread; }
	__forceinline bool InRdata(const void* text) { return (uintptr_t)text - RdataBegin < RdataSize; }

	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x drawchain): the draw chain's self-checks, F10 only (F10 = GpuTimer::Enabled, set by
	// Render.cpp next to Latch): a sampled lean answer is worked out again the old way and a difference counted; the counts go out on
	// Render.cpp's "LEAN HOOKS drawchain" line. Nothing here changes a lean answer.
	inline bool F10 = false;
	enum CheckKind { CheckSpirv, CheckRule, CheckBip01, CheckAdt, CheckTex, CheckNoted, CheckOwner, CheckKinds };
	inline unsigned CheckTick[CheckKinds] = {}, Checks[CheckKinds] = {}, CheckMisses[CheckKinds] = {};
	__forceinline bool Sample(int kind) { return F10 && (++CheckTick[kind] & 63) == 0; }	// 1 in 64, F10 only
	inline void Count(int kind, bool same) { Checks[kind]++; if (!same) CheckMisses[kind]++; }

	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x drawchain, texture-path-compare-once-per-frame): the texture caches keyed by a texture's
	// address (RmaosDraw, PlantPass / PlantWind, TreeFoliagePass, ClothWind) compare the stored path at every pass, against a freed texture's
	// address taken by another. Lean: an entry whose path was compared in THIS call of RenderHook (Render.cpp) is not compared again in it.
	// The tag is TexEpoch, its own counter (not FrameNumber: extra cameras draw outside RenderHook with the last frame's number, after the
	// game's update phase may have freed textures), moved at RenderHook's entry and exit and round the extra cameras' scenes, and trusted only
	// while RenderHook runs (RenderDepth > 0): outside it every pass compares, as before. 0 is never an epoch (0 = never compared).
	// Condition: no texture a pass drew is freed and another made at its address within one RenderHook call (the game frees and loads in its
	// update phase, between frames); F10 in test builds compares on every tag hit and counts disagreements, and F10 counts the reuse events
	// seen where the tag is in force (inside RenderHook on its thread), so both counts cover the same frames.
	inline unsigned TexEpoch = 1;
	inline int RenderDepth = 0;
	inline unsigned long RenderThread = 0;	// the thread inside RenderHook (TEB id); only its passes take the tag
	inline unsigned TexReused = 0;	// F10, tag in force: full compares that found another texture at a known address (what the tag must not hide)
	inline char TexMissStored[96] = {}, TexMissNow[96] = {};	// the first tag hit whose paths differed
	inline void TexEpochBump() { if (++TexEpoch == 0) TexEpoch = 1; }
	struct RenderScope {	// RenderHook's whole body (a call on another thread while one runs is not counted: its passes compare)
		bool counted;
		RenderScope() {
			const unsigned long me = __readfsdword(0x24);
			counted = RenderDepth == 0 || RenderThread == me;
			if (counted && RenderDepth++ == 0) RenderThread = me;
			TexEpochBump();
		}
		~RenderScope() {
			if (counted && --RenderDepth == 0) RenderThread = 0;
			TexEpochBump();
		}
	};
	// The tag an entry compared now gets: 0 outside RenderHook or on another thread.
	__forceinline unsigned TexTag() { return RenderDepth > 0 && RenderThread == __readfsdword(0x24) ? TexEpoch : 0; }
	// LeanHooks on only (the caller keeps today's compare when off): true = the entry still holds this texture's path.
	template <class Stored> __forceinline bool TexSame(unsigned& tag, const Stored& stored, const char* path) {
		if (tag != 0 && tag == TexTag()) {
#if NVR_TEST_TOOLS
			if (F10) {	// every hit (both verdicts: a reuse is rare and one frame long, a sample would miss it)
				const bool same = stored == path;
				Count(CheckTex, same);
				if (!same && !TexMissStored[0]) { strncpy_s(TexMissStored, stored.c_str(), _TRUNCATE); strncpy_s(TexMissNow, path, _TRUNCATE); }
			}
#endif
			return true;
		}
		if (stored == path) { tag = TexTag(); return true; }
		if (F10 && TexTag() != 0) TexReused++;	// counted only where tag hits are checked (outside RenderHook the tag is never trusted)
		return false;
	}
}
