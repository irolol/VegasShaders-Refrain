#pragma once

// UNOFFICIAL 2026-11-28: Dynamic runtime xNVSE plugin hook-conflict detector.
// Instead of maintaining a fixed DLL blocklist, inspects where loaded \NVSE\Plugins\*.dll modules
// hook in FalloutNV.exe and IDirect3DDevice9 at runtime (pre-patch, on detour/byte mismatch,
// post-load overwrite/watchlist scan, and DeferredInit device-vtable scan) and surfaces grouped
// per-plugin warnings in the main-menu Install check banner, Help > Install check, BugReport(), and log.

struct IDirect3DDevice9;

namespace HookConflict {
	// Called right before Vegas Shaders writes a site in .text or .rdata (SafeWrite NoteHookSite).
	void OnPrePatchSite(SIZE_T address, SIZE_T count, const char* label);

	// Called when DetourAttach / DetourTransactionCommit fails on a game function.
	void OnDetourFailed(SIZE_T target, const char* name, bool critical);

	// Called when SiteIs / CallChecked finds unexpected bytes at an exe patch site.
	void OnSiteMismatch(SIZE_T site, const char* what, bool skipped);

	// Called at kMessage_PostLoad (after all xNVSE plugins finished NVSEPlugin_Load, before D3D9 init).
	void ScanPostLoad();

	// Called at kMessage_DeferredInit (main menu ready, after D3D9 device creation & PostLoad hooks).
	void ScanDeferredInit(IDirect3DDevice9* device);
}
