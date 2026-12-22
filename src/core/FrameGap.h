#pragma once
// UNOFFICIAL 2026-12-09 FrameGap (diagnostic, log only; docs/HITCH-STUDY-2026-12-09.md table 10 on the report-settings branch).
// Since 10-27 the owner's FNVProbe logs show ~20 visible hitches an hour (median 51 ms) charged to "ScriptLocals::ClearOptimizations".
// That game function (0x005A9D60) only resets three thread-locals; the probe charges a span up to its next stamp, and in normal play
// the next one (MemoryPool::SortFreeBlocks, menus / every 45 s only) is not reached, so the time is the rest of OnIdle, WinMain's
// message loop and whatever runs between frames. The bench slots (no input, windowed) never show it.
//
// This measures exactly that gap and splits it:
// - mark B: the game's call of ScriptLocals::ClearOptimizations at 0x0086EE94 (where the probe's span starts);
// - mark A: WinMain's call of TESMain::OnIdle at 0x0086B3E3 (the next frame's start);
// - inside the gap, on the main thread only: PeekMessageA, TranslateMessage, DispatchMessageA and Sleep (FalloutNV.exe's imports,
//   wrapped in its import table; whatever was there before, another plugin's hook included, is called on), and the game window's
//   procedure as Vegas Shaders sees it (our part, and everything below CallWindowProc: DXVK's window hook, the game's own, plugins
//   that subclassed before us).
// A gap of GapLogMs or more gets one "FRAME GAP" line (at most 4 a second), with the parts and what is left unaccounted, so each line
// can be matched by wall clock to a probe HITCH line. Mark stubs are naked functions inside this DLL (FNVProbe then reports the site
// as "chained ... VegasShaders.dll" and keeps its stamp). Cost: two clock reads per frame, two per wrapped call.
#include <windows.h>
#include "../base/SafeWrite.h"
#include "../base/Logger.h"

namespace FrameGap {
	constexpr double GapLogMs = 20.0;
	constexpr UInt32 kSiteFrameStart = 0x0086B3E3, kExpectFrameStart = 0x0086E650;	// WinMain -> TESMain::OnIdle
	constexpr UInt32 kSiteClearOpt = 0x0086EE94, kExpectClearOpt = 0x005A9D60;		// OnIdle -> ScriptLocals::ClearOptimizations

	inline DWORD MainThread = 0;
	inline double MsPerTick = 0.0;
	inline UInt32 NextFrameStart = 0, NextClearOpt = 0;	// where the two calls went before (the game, or another plugin's stub)
	inline bool InGap = false;
	inline LARGE_INTEGER GapStart = {};
	inline double LastLogMs = -1e9;
	inline UInt32 Suppressed = 0;

	struct Part { double ms; UInt32 calls; };
	inline Part Peek{}, Translate{}, Dispatch{}, SleepPart{}, OursProc{}, BelowProc{};
	inline UINT SlowMsg = 0; inline double SlowMs = 0.0, SlowOurs = 0.0, SlowBelow = 0.0; inline const char* SlowIn = "";
	inline const char* InApi = "outside the message calls";
	inline int ProcDepth = 0;

	// the first 600 frames' call counts, to prove every wrapper fires
	inline UInt32 Frames = 0, CntPeek = 0, CntDispatch = 0, CntTranslate = 0, CntSleep = 0, CntProc = 0, CntGap = 0;

	typedef BOOL (WINAPI* PeekFn)(LPMSG, HWND, UINT, UINT, UINT);
	typedef BOOL (WINAPI* TranslateFn)(const MSG*);
	typedef LRESULT (WINAPI* DispatchFn)(const MSG*);
	typedef void (WINAPI* SleepFn)(DWORD);
	inline PeekFn OrigPeek = nullptr; inline TranslateFn OrigTranslate = nullptr; inline DispatchFn OrigDispatch = nullptr; inline SleepFn OrigSleep = nullptr;

	inline double Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (double)t.QuadPart * MsPerTick; }
	inline bool Main() { return MainThread && GetCurrentThreadId() == MainThread; }

	inline const char* MsgName(UINT m) {
		switch (m) {
		case WM_INPUT: return "WM_INPUT"; case WM_MOUSEMOVE: return "WM_MOUSEMOVE"; case WM_SETCURSOR: return "WM_SETCURSOR";
		case WM_ACTIVATE: return "WM_ACTIVATE"; case WM_ACTIVATEAPP: return "WM_ACTIVATEAPP"; case WM_SETFOCUS: return "WM_SETFOCUS";
		case WM_KILLFOCUS: return "WM_KILLFOCUS"; case WM_TIMER: return "WM_TIMER"; case WM_PAINT: return "WM_PAINT";
		case WM_KEYDOWN: return "WM_KEYDOWN"; case WM_KEYUP: return "WM_KEYUP"; case WM_CHAR: return "WM_CHAR";
		case WM_SYSKEYDOWN: return "WM_SYSKEYDOWN"; case WM_NCHITTEST: return "WM_NCHITTEST"; case WM_WINDOWPOSCHANGED: return "WM_WINDOWPOSCHANGED";
		case WM_WINDOWPOSCHANGING: return "WM_WINDOWPOSCHANGING"; case WM_SIZE: return "WM_SIZE"; case WM_MOVE: return "WM_MOVE";
		case WM_DISPLAYCHANGE: return "WM_DISPLAYCHANGE"; case WM_DEVICECHANGE: return "WM_DEVICECHANGE"; case WM_INPUT_DEVICE_CHANGE: return "WM_INPUT_DEVICE_CHANGE";
		case WM_LBUTTONDOWN: return "WM_LBUTTONDOWN"; case WM_LBUTTONUP: return "WM_LBUTTONUP"; case WM_MOUSEWHEEL: return "WM_MOUSEWHEEL";
		case WM_NULL: return "WM_NULL"; case WM_USER: return "WM_USER";
		default: return m >= WM_USER ? "WM_USER+" : "";
		}
	}

	// ---- the window procedure (ImGuiManager.cpp's OverlayWndProc calls these) ----
	inline double ProcEnter() { if (!InGap || !Main()) return -1.0; ProcDepth++; return Now(); }
	inline void ProcSplit(double t0, double& t1) { if (t0 >= 0.0) t1 = Now(); }
	inline void ProcLeave(UINT msg, double t0, double t1) {
		if (t0 < 0.0) return;
		ProcDepth--;
		const double t2 = Now();
		if (t1 < 0.0) t1 = t2;	// returned before calling on
		const double ours = t1 - t0, below = t2 - t1, all = t2 - t0;
		CntProc++;
		if (ProcDepth > 0) return;	// a nested call is inside the outer one's numbers
		OursProc.ms += ours; OursProc.calls++;
		BelowProc.ms += below; BelowProc.calls++;
		if (all > SlowMs) { SlowMs = all; SlowMsg = msg; SlowOurs = ours; SlowBelow = below; SlowIn = InApi; }
	}

	// ---- the wrapped imports ----
	inline BOOL WINAPI HookPeek(LPMSG m, HWND h, UINT a, UINT b, UINT r) {
		if (!InGap || !Main()) return OrigPeek(m, h, a, b, r);
		const char* was = InApi; InApi = "PeekMessage";
		const double t = Now(); const BOOL res = OrigPeek(m, h, a, b, r); Peek.ms += Now() - t; Peek.calls++; CntPeek++;
		InApi = was; return res;
	}
	inline BOOL WINAPI HookTranslate(const MSG* m) {
		if (!InGap || !Main()) return OrigTranslate(m);
		const char* was = InApi; InApi = "TranslateMessage";
		const double t = Now(); const BOOL res = OrigTranslate(m); Translate.ms += Now() - t; Translate.calls++; CntTranslate++;
		InApi = was; return res;
	}
	inline LRESULT WINAPI HookDispatch(const MSG* m) {
		if (!InGap || !Main()) return OrigDispatch(m);
		const char* was = InApi; InApi = "DispatchMessage";
		const UInt32 procsBefore = CntProc;
		const double t = Now(); const LRESULT res = OrigDispatch(m); const double d = Now() - t;
		Dispatch.ms += d; Dispatch.calls++; CntDispatch++;
		if (CntProc == procsBefore && d > SlowMs && m) { SlowMs = d; SlowMsg = m->message; SlowOurs = 0.0; SlowBelow = d; SlowIn = "DispatchMessage (not through our window procedure)"; }
		InApi = was; return res;
	}
	inline void WINAPI HookSleep(DWORD ms) {
		if (!InGap || !Main()) { OrigSleep(ms); return; }
		const double t = Now(); OrigSleep(ms); SleepPart.ms += Now() - t; SleepPart.calls++; CntSleep++;
	}

	// ---- the two marks ----
	inline void ResetParts() {
		Peek = Translate = Dispatch = SleepPart = OursProc = BelowProc = Part{};
		SlowMsg = 0; SlowMs = SlowOurs = SlowBelow = 0.0; SlowIn = ""; ProcDepth = 0;
	}
	static void __stdcall OnClearOpt() {	// mark B: the probe's span starts here
		ResetParts();
		InGap = true;
		LARGE_INTEGER t; QueryPerformanceCounter(&t); GapStart = t;
	}
	static void __stdcall OnFrameStart() {	// mark A: the next frame
		if (!InGap) return;
		InGap = false;
		const double now = Now();
		const double gap = now - (double)GapStart.QuadPart * MsPerTick;
		CntGap++;
		if (++Frames == 600)
			Logger::Log("UNOFFICIAL FrameGap: 600 frames measured: PeekMessage %u calls, TranslateMessage %u, DispatchMessage %u, Sleep (main thread) %u, "
				"the window procedure %u (in the gaps between frames; 0 for one of them = that call does not come through the exe's imports)",
				CntPeek, CntTranslate, CntDispatch, CntSleep, CntProc);
		if (gap < GapLogMs) return;
		if (now - LastLogMs < 250.0) { Suppressed++; return; }
		LastLogMs = now;
		const double accounted = Peek.ms + Translate.ms + Dispatch.ms + SleepPart.ms;
		DWORD pid = 0; HWND fg = GetForegroundWindow(); if (fg) GetWindowThreadProcessId(fg, &pid);
		const char* name = MsgName(SlowMsg);
		Logger::Log("FRAME GAP %.1f ms between frames (%s): PeekMessage %.1f ms (%u), TranslateMessage %.1f ms (%u), DispatchMessage %.1f ms (%u), "
			"Sleep %.1f ms (%u); window procedure: ours %.1f ms, below it %.1f ms (%u messages); slowest message 0x%04X%s%s %.1f ms in %s "
			"(ours %.1f, below %.1f); unaccounted %.1f ms%s",
			gap, pid == GetCurrentProcessId() ? "focused" : "NOT focused",
			Peek.ms, Peek.calls, Translate.ms, Translate.calls, Dispatch.ms, Dispatch.calls, SleepPart.ms, SleepPart.calls,
			OursProc.ms, BelowProc.ms, OursProc.calls, SlowMsg, *name ? " " : "", name, SlowMs, *SlowIn ? SlowIn : "-", SlowOurs, SlowBelow,
			gap - accounted, Suppressed ? " (lines held back since the last: see the count)" : "");
		if (Suppressed) { Logger::Log("FRAME GAP: %u more gaps of %.0f ms or more in the last 250 ms+ were not logged", Suppressed, GapLogMs); Suppressed = 0; }
	}

	__declspec(naked) static void StubFrameStart() {
		__asm {
			pushad
			pushfd
			call OnFrameStart
			popfd
			popad
			jmp dword ptr [NextFrameStart]
		}
	}
	__declspec(naked) static void StubClearOpt() {
		__asm {
			pushad
			pushfd
			call OnClearOpt
			popfd
			popad
			jmp dword ptr [NextClearOpt]
		}
	}

	inline bool PatchCall(UInt32 site, UInt32 expect, UInt32& next, void* stub, const char* what) {
		const UInt8* at = (const UInt8*)site;
		if (at[0] != 0xE8) { Logger::Log("UNOFFICIAL FrameGap: %08X (%s) is not a call (byte %02X): not measured", site, what, at[0]); return false; }
		const UInt32 target = (UInt32)GetRelJumpAddr(site);
		HMODULE mod = nullptr;
		if (target != expect && !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)target, &mod)) {
			Logger::Log("UNOFFICIAL FrameGap: %08X (%s) calls %08X, not the game's %08X nor a loaded module: not measured", site, what, target, expect);
			return false;
		}
		next = target;
		WriteRelCall(site, (SIZE_T)stub);
		return true;
	}

	// Name-based: the entry whose import name matches, whatever it points to now.
	inline void* WrapImport(const char* dllName, const char* func, void* hook) {
		const UInt8* base = (const UInt8*)GetModuleHandleA(nullptr);
		const auto* nt = (const IMAGE_NT_HEADERS32*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
		const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		if (!dir.VirtualAddress) return nullptr;
		for (const auto* imp = (const IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; imp++) {
			if (_stricmp((const char*)(base + imp->Name), dllName) || !imp->OriginalFirstThunk || !imp->FirstThunk) continue;
			const auto* names = (const IMAGE_THUNK_DATA32*)(base + imp->OriginalFirstThunk);
			auto* iat = (IMAGE_THUNK_DATA32*)(base + imp->FirstThunk);
			for (; names->u1.AddressOfData; names++, iat++) {
				if (names->u1.Ordinal & IMAGE_ORDINAL_FLAG32) continue;
				const auto* byName = (const IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
				if (strcmp((const char*)byName->Name, func)) continue;
				void* previous = (void*)(uintptr_t)iat->u1.Function;
				DWORD old = 0;
				if (!VirtualProtect(&iat->u1.Function, 4, PAGE_READWRITE, &old)) return nullptr;
				iat->u1.Function = (DWORD)(uintptr_t)hook;
				DWORD dummy = 0; VirtualProtect(&iat->u1.Function, 4, old, &dummy);
				return previous;
			}
		}
		return nullptr;
	}

	// From NVSEPlugin_Load (the game's main thread, before its first frame).
	inline void Install() {
		LARGE_INTEGER f; QueryPerformanceFrequency(&f); MsPerTick = 1000.0 / (double)f.QuadPart;
		MainThread = GetCurrentThreadId();
		OrigPeek = (PeekFn)WrapImport("USER32.dll", "PeekMessageA", (void*)&HookPeek);
		OrigTranslate = (TranslateFn)WrapImport("USER32.dll", "TranslateMessage", (void*)&HookTranslate);
		OrigDispatch = (DispatchFn)WrapImport("USER32.dll", "DispatchMessageA", (void*)&HookDispatch);
		OrigSleep = (SleepFn)WrapImport("KERNEL32.dll", "Sleep", (void*)&HookSleep);
		const bool a = PatchCall(kSiteFrameStart, kExpectFrameStart, NextFrameStart, (void*)&StubFrameStart, "WinMain -> TESMain::OnIdle");
		const bool b = a && PatchCall(kSiteClearOpt, kExpectClearOpt, NextClearOpt, (void*)&StubClearOpt, "OnIdle -> ScriptLocals::ClearOptimizations");
		Logger::Log("UNOFFICIAL FrameGap: %s (gaps of %.0f ms or more between frames logged as FRAME GAP); wrapped PeekMessageA %s, "
			"TranslateMessage %s, DispatchMessageA %s, Sleep %s; marks %08X -> %08X, %08X -> %08X",
			a && b ? "on" : "OFF (a mark could not be set)", GapLogMs, OrigPeek ? "yes" : "NO", OrigTranslate ? "yes" : "NO",
			OrigDispatch ? "yes" : "NO", OrigSleep ? "yes" : "NO", kSiteFrameStart, NextFrameStart, kSiteClearOpt, NextClearOpt);
	}
}
