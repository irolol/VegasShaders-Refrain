#pragma once

// Pure, dependency-free verdict and Present-vs-DXVK-CS attribution helpers for DeepProbe.
// Shared between src/core/DeepProbe.h and tests/audit_stability_tests.cpp.
//
// Why: DXVK's TimedWaitTicks (presentWaitMs) only measures DXVK's internal frame-latency wait,
// NOT vkQueuePresentKHR / driver / VSync / overlay waits inside IDirect3DDevice9::Present, and
// DXVK's CsIdleUs does not tick while blocked inside Present. Subtracting the external Present
// stall avoids misclassifying Present/VSync/driver-limited frames as "100% DXVK CS bound".

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace DeepProbeVerdict {

	struct AdjustedDxvk {
		double extPresentMs = 0.0;
		double netDxvkWorkMs = 0.0;
		double netCsBusyMs = 0.0;
		double gpuBusyPct = -1.0;
		double rawCsBusyPct = -1.0;
		double netCsBusyPct = -1.0;
	};

	struct VerdictInput {
		unsigned frames = 0;
		double avgMs = 0.0;
		double updateMs = 0.0;
		double renderCpuMs = 0.0;
		double presentMs = 0.0;
		double gpuVegasMs = 0.0;
		double totalScriptSelfMs = 0.0;
		double totalScriptCallsPerFrame = 0.0;
		double topScriptModSelfMs = 0.0;
		double pluginsMs = 0.0;
		double vegasCpuMs = 0.0;
		unsigned censusTotalDraws = 0;
		unsigned activeLights = 0;

		bool dxvkValid = false;
		double dxvkFrameMs = 0.0;
		double dxvkGpuBusyMs = 0.0;
		double dxvkCsBusyMs = 0.0;
		double dxvkWorkMs = 0.0;
		double dxvkPresentWaitMs = 0.0;
		double dxvkDraws = 0.0;
		double dxvkBarriers = 0.0;

		bool gpuClkValid = false;
		unsigned avgGpuClkMHz = 0;
		int gpuPstate = -1;
	};

	inline AdjustedDxvk ComputePresentAdjustedDxvk(const VerdictInput& in) {
		AdjustedDxvk adj;
		if (!in.dxvkValid) return adj;
		adj.extPresentMs = (std::max)(0.0, in.presentMs - in.dxvkPresentWaitMs);
		adj.netDxvkWorkMs = (std::max)(0.0, in.dxvkWorkMs - adj.extPresentMs);
		adj.netCsBusyMs = (std::max)(0.0, in.dxvkCsBusyMs - adj.extPresentMs);
		if (in.dxvkFrameMs > 0.0) {
			adj.gpuBusyPct = 100.0 * in.dxvkGpuBusyMs / in.dxvkFrameMs;
			adj.rawCsBusyPct = 100.0 * in.dxvkCsBusyMs / in.dxvkFrameMs;
			adj.netCsBusyPct = 100.0 * adj.netCsBusyMs / in.dxvkFrameMs;
		}
		return adj;
	}

	inline bool IsDownclocked(const VerdictInput& in) {
		return in.gpuClkValid && in.avgGpuClkMHz > 0 && in.avgGpuClkMHz < 1400 &&
			(in.gpuPstate > 0 || (in.dxvkValid && in.dxvkGpuBusyMs > 5.0));
	}

	inline std::string FormatThrottleMask(unsigned mask) {
		if (!mask) return "none";
		std::string out;
		auto add = [&](const char* s) {
			if (!out.empty()) out += "|";
			out += s;
		};
		if (mask & 0x00000001u) add("thermal");
		if (mask & 0x00000002u) add("power");
		if (mask & 0x00000004u) add("ac_batt");
		if (mask & 0x00000008u) add("api");
		if (mask & 0x00000010u) add("insuff_power");
		if (mask & 0x80000000u) add("unknown");
		if (out.empty()) {
			char buf[24];
			snprintf(buf, sizeof(buf), "0x%X", mask);
			out = buf;
		}
		return out;
	}

	inline std::string ClassifyVerdict(const VerdictInput& in, AdjustedDxvk* outAdj = nullptr) {
		const AdjustedDxvk adj = ComputePresentAdjustedDxvk(in);
		if (outAdj) *outAdj = adj;

		char vbuf[640];
		if (in.avgMs <= 0.0) {
			snprintf(vbuf, sizeof(vbuf), "Too few frames collected (%u) to diagnose.", in.frames);
			return vbuf;
		}

		if (in.dxvkValid && adj.gpuBusyPct >= 80.0 && in.dxvkGpuBusyMs >= in.renderCpuMs) {
			snprintf(vbuf, sizeof(vbuf),
				"GPU-bound (DXVK GPU busy %.1f / %.1f ms = %.0f%%; Vegas Shaders GPU %.1f ms/f, DXVK CS %.1f ms/f, Game Render CPU %.1f ms/f).",
				in.dxvkGpuBusyMs, in.dxvkFrameMs, adj.gpuBusyPct, in.gpuVegasMs, in.dxvkCsBusyMs, in.renderCpuMs);
		}
		else if (in.presentMs > 4.0 &&
			(in.presentMs > 0.30 * in.avgMs || (in.presentMs > in.renderCpuMs && in.presentMs > in.updateMs)) &&
			(!in.dxvkValid || adj.gpuBusyPct < 75.0)) {
			if (in.dxvkValid) {
				snprintf(vbuf, sizeof(vbuf),
					"Present / VSync / frame-cap / driver-wait limited (Present %.1f ms/f, GPU busy %.1f ms/f = %.0f%% vs Update %.1f + Render CPU %.1f ms; est net CS %.1f ms/f).",
					in.presentMs, in.dxvkGpuBusyMs, adj.gpuBusyPct, in.updateMs, in.renderCpuMs, adj.netCsBusyMs);
			} else {
				snprintf(vbuf, sizeof(vbuf),
					"GPU / VSync / Present-limited: %.1f ms/f spent in Present/GPU wait vs %.1f ms Game Update + %.1f ms Render CPU (Vegas Shaders GPU ~%.1f ms).",
					in.presentMs, in.updateMs, in.renderCpuMs, in.gpuVegasMs);
			}
		}
		else if (in.dxvkValid && adj.netCsBusyPct >= 70.0 && adj.netCsBusyMs > in.renderCpuMs) {
			if (adj.extPresentMs >= 1.0) {
				snprintf(vbuf, sizeof(vbuf),
					"DXVK command-thread bound (net CS %.1f ms/f = %.0f%%, raw %.1f ms/f; %.0f draws, %.0f barriers; GPU busy %.1f ms/f).",
					adj.netCsBusyMs, adj.netCsBusyPct, in.dxvkCsBusyMs, in.dxvkDraws, in.dxvkBarriers, in.dxvkGpuBusyMs);
			} else {
				snprintf(vbuf, sizeof(vbuf),
					"DXVK command-thread bound (CS busy %.1f ms/f = %.0f%%; %.0f draws, %.0f barriers; GPU busy %.1f ms/f).",
					in.dxvkCsBusyMs, adj.rawCsBusyPct, in.dxvkDraws, in.dxvkBarriers, in.dxvkGpuBusyMs);
			}
		}
		else if (in.totalScriptSelfMs > 3.5 || in.topScriptModSelfMs > 2.0) {
			snprintf(vbuf, sizeof(vbuf),
				"Script-heavy CPU bottleneck: %.2f ms/f inside scripts (%.0f calls/frame), Update %.1f ms + Render %.1f ms (Vegas Shaders CPU ~%.1f ms).",
				in.totalScriptSelfMs, in.totalScriptCallsPerFrame, in.updateMs, in.renderCpuMs, in.vegasCpuMs);
		}
		else if (in.pluginsMs > 3.5) {
			snprintf(vbuf, sizeof(vbuf),
				"Native DLL / NVSE plugin CPU bottleneck: %.1f ms/f exclusive inside third-party DLLs, Update %.1f ms + Render %.1f ms (Vegas Shaders CPU ~%.1f ms).",
				in.pluginsMs, in.updateMs, in.renderCpuMs, in.vegasCpuMs);
		}
		else if (in.renderCpuMs > in.updateMs && in.renderCpuMs > 8.0) {
			snprintf(vbuf, sizeof(vbuf),
				"CPU Draw-Call / Culling / Render submission bottleneck: Game Render CPU %.1f ms/f (%u draws, %u active lights), Game Update %.1f ms/f (Vegas Shaders CPU ~%.1f ms, GPU ~%.1f ms).",
				in.renderCpuMs, in.censusTotalDraws, in.activeLights, in.updateMs, in.vegasCpuMs, in.gpuVegasMs);
		}
		else {
			char db[64] = {};
			if (in.dxvkValid) snprintf(db, sizeof(db), " (GPU busy %.1f ms)", in.dxvkGpuBusyMs);
			snprintf(vbuf, sizeof(vbuf),
				"CPU Update %.1f ms/f | Render CPU %.1f ms/f | Present %.1f ms/f | Scripts %.2f ms/f | VS CPU ~%.1f ms | VS GPU %.1f ms/f%s",
				in.updateMs, in.renderCpuMs, in.presentMs, in.totalScriptSelfMs, in.vegasCpuMs, in.gpuVegasMs, db);
		}

		std::string res = vbuf;
		if (IsDownclocked(in)) {
			char wbuf[128];
			snprintf(wbuf, sizeof(wbuf), " [WARNING: GPU downclocked to %u MHz (P%d)]", in.avgGpuClkMHz, in.gpuPstate);
			res += wbuf;
		}
		return res;
	}

} // namespace DeepProbeVerdict
