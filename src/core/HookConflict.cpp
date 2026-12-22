// UNOFFICIAL 2026-11-28: Dynamic runtime xNVSE plugin hook-conflict detector (HookConflict.h).
#include "HookConflict.h"
#include "InstallCheck.h"
#include "SettingManager.h"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace HookConflict {

namespace {

	enum class Domain : unsigned char {
		FrameRender,
		ImageSpacePost,
		ShadersPasses,
		ShadowsSkyFog,
		WaterReflections,
		D3D9Device,
		ExtraCamera,
		NonGraphics,
	};

	const char* DomainName(Domain d) {
		switch (d) {
		case Domain::FrameRender:      return "Frame / World Render";
		case Domain::ImageSpacePost:   return "ImageSpace / Post-Process";
		case Domain::ShadersPasses:    return "Shaders / Draw Passes";
		case Domain::ShadowsSkyFog:    return "Shadows / Sky / Fog";
		case Domain::WaterReflections: return "Water / Reflections";
		case Domain::D3D9Device:       return "D3D9 Device";
		case Domain::ExtraCamera:      return "Extra Camera";
		case Domain::NonGraphics:      return "Game / UI";
		}
		return "Rendering";
	}

	struct WatchSite {
		SIZE_T addr;
		bool isVtableSlot;
		Domain domain;
		const char* label;
	};

	// Verified FalloutNV.exe graphics/rendering pipeline functions, call sites, and vtable slots.
	static const WatchSite kWatchlist[] = {
		// Frame / World Render
		{ 0x008706B0, false, Domain::FrameRender, "DrawWorld" },
		{ 0x00870BD0, false, Domain::FrameRender, "DrawWorldStandard" },
		{ 0x00873200, false, Domain::FrameRender, "DrawScene" },
		{ 0x00875110, false, Domain::FrameRender, "MTRender1stPerson" },
		{ 0x00874920, false, Domain::FrameRender, "DrawWorld_Refraction" },
		{ 0x00870F23, false, Domain::FrameRender, "DrawWorld/Refraction call" },
		{ 0x00B650C0, false, Domain::FrameRender, "RenderBlended" },
		{ 0x00B6BA20, false, Domain::FrameRender, "RenderScenePreResolveDepth" },
		{ 0x00874180, false, Domain::FrameRender, "DrawScene/PreResolveDepth call" },
		{ 0x00B6B930, false, Domain::FrameRender, "RenderScenePostResolveDepth" },
		{ 0x008741DB, false, Domain::FrameRender, "DrawScene/PostResolveDepth call" },
		{ 0x00B6B610, false, Domain::FrameRender, "BSRenderedTexture::Create" },

		// ImageSpace / Depth / DoF / Post-Process
		{ 0x00871220, false, Domain::ImageSpacePost, "DepthOfField::DoDepth" },
		{ 0x008732C5, false, Domain::ImageSpacePost, "DrawScene/DoDepth call" },
		{ 0x0087330C, false, Domain::ImageSpacePost, "DrawScene/DoDepth call 2" },
		{ 0x00870E4F, false, Domain::ImageSpacePost, "DrawWorld/DoDepth call" },
		{ 0x00875E40, false, Domain::ImageSpacePost, "DrawWorld_DoDepth" },
		{ 0x00870FBD, false, Domain::ImageSpacePost, "DrawWorldStandard/DoDepth call" },
		{ 0x008746D0, false, Domain::ImageSpacePost, "Add1stPersonToDepthBuffer" },
		{ 0x00870ED0, false, Domain::ImageSpacePost, "DrawWorld/1stPersonDepth call" },
		{ 0x00875FD0, false, Domain::ImageSpacePost, "DrawWorld_ImageSpace" },
		{ 0x008710E4, false, Domain::ImageSpacePost, "DrawWorld/ImageSpace call" },
		{ 0x00B55AC0, false, Domain::ImageSpacePost, "ProcessImageSpaceShaders" },
		{ 0x00B97550, false, Domain::ImageSpacePost, "ImageSpaceManager::RenderEffect" },
		{ 0x010780FC, true,  Domain::ImageSpacePost, "FOPipboyManager::RenderPostProcess" },

		// Shaders & Draw Passes
		{ 0x0086D500, false, Domain::ShadersPasses, "InitializeRenderer" },
		{ 0x00BE0FE0, false, Domain::ShadersPasses, "CreateVertexShader" },
		{ 0x00BE1750, false, Domain::ShadersPasses, "CreatePixelShader" },
		{ 0x00B4F710, false, Domain::ShadersPasses, "SetShaderPackage" },
		{ 0x00BE1F90, false, Domain::ShadersPasses, "SetShaders" },
		{ 0x00E910A0, false, Domain::ShadersPasses, "SetSamplerState" },
		{ 0x00B98E80, false, Domain::ShadersPasses, "RenderPassStandard" },
		{ 0x00B99110, false, Domain::ShadersPasses, "RenderPassSkinned" },
		{ 0x00B994F0, false, Domain::ShadersPasses, "RenderPassImmediately" },
		{ 0x00B639E0, false, Domain::ShadersPasses, "RenderGeometryGroup" },
		{ 0x010EE63C, true,  Domain::ShadersPasses, "NiDX9Renderer::Do_EndFrame" },
		{ 0x010EE648, true,  Domain::ShadersPasses, "NiDX9Renderer::Do_SetCameraData" },
		{ 0x010EE670, true,  Domain::ShadersPasses, "NiDX9Renderer::Do_OnlyRenderShape" },
		{ 0x010EE674, true,  Domain::ShadersPasses, "NiDX9Renderer::Do_OnlyRenderTristrips" },
		{ 0x010BB9EC, true,  Domain::ShadersPasses, "SkinShader::PrepareGeometry" },
		{ 0x010BBA0C, true,  Domain::ShadersPasses, "SkinShader::PostGeometry" },
		{ 0x010B89E0, true,  Domain::ShadersPasses, "TallGrassShader::SetupGeometry" },

		// Shadows, Sky & Fog
		{ 0x00871290, false, Domain::ShadowsSkyFog, "DrawWorld_UpdateOffscreenBuffers" },
		{ 0x00870C3C, false, Domain::ShadowsSkyFog, "DrawWorld/OffscreenBuffers call" },
		{ 0x00B55520, false, Domain::ShadowsSkyFog, "BSShaderManager::GetFogProperty" },
		{ 0x010AFE94, true,  Domain::ShadowsSkyFog, "SkyShader::UpdateConstants" },
		{ 0x00642860, false, Domain::ShadowsSkyFog, "Sun::StartSunOcclusion" },
		{ 0x00873258, false, Domain::ShadowsSkyFog, "DrawScene/SunOcclusion call" },
		{ 0x006426A0, false, Domain::ShadowsSkyFog, "Sun::CalculateSunGlare" },
		{ 0x0087440F, false, Domain::ShadowsSkyFog, "DrawScene/SunGlare call" },

		// Water & Reflections
		{ 0x008727D0, false, Domain::WaterReflections, "DrawWorld/UpdateWater" },
		{ 0x00870C29, false, Domain::WaterReflections, "DrawWorld/UpdateWater call" },
		{ 0x004E1BC0, false, Domain::WaterReflections, "RenderReflections" },
		{ 0x0045CD80, false, Domain::WaterReflections, "GetWaterHeightLOD" },
		{ 0x004E62E0, false, Domain::WaterReflections, "IsWaterNodeVisible" },

		// Extra camera (cooperative by default)
		{ 0x00B6BEE0, false, Domain::ExtraCamera, "BSShaderUtil::AccumulateScene" },
		{ 0x00B6C0D0, false, Domain::ExtraCamera, "BSShaderUtil::RenderScene" },
	};

	struct InstalledSite {
		SIZE_T addr;
		SIZE_T count;
		bool isDetour;
		std::string label;
	};

	struct PluginFinding {
		std::string dllName;
		std::vector<Domain> domains;
		std::vector<std::string> examples;	// e.g. "ProcessImageSpaceShaders @ 00B55AC0"
		bool hardConflict = false;
	};

	std::mutex gMutex;
	std::vector<InstalledSite> gInstalledSites;
	std::unordered_set<SIZE_T> gInstalledSeen;
	std::unordered_map<std::string, PluginFinding> gFindings;	// key: lowercased dllName
	std::string gLastPublishedDigest;

	std::string ToLower(std::string s) {
		for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
		return s;
	}

	void GetModuleBounds(HMODULE mod, SIZE_T& outStart, SIZE_T& outEnd) {
		outStart = 0;
		outEnd = 0;
		if (!mod) return;
		const auto* base = reinterpret_cast<const unsigned char*>(mod);
		const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE) return;
		outStart = reinterpret_cast<SIZE_T>(base);
		outEnd = outStart + static_cast<SIZE_T>(nt->OptionalHeader.SizeOfImage);
	}

	bool InGameExe(SIZE_T addr) {
		static const auto bounds = []() {
			SIZE_T s = 0, e = 0;
			GetModuleBounds(GetModuleHandleA(nullptr), s, e);
			if (!s || e <= s) { s = 0x00400000; e = 0x01200000; }
			return std::pair<SIZE_T, SIZE_T>(s, e);
		}();
		return addr >= bounds.first && addr < bounds.second;
	}

	bool InSelfDll(SIZE_T addr) {
		static const auto bounds = []() {
			SIZE_T s = 0, e = 0;
			GetModuleBounds(reinterpret_cast<HMODULE>(&__ImageBase), s, e);
			return std::pair<SIZE_T, SIZE_T>(s, e);
		}();
		return bounds.first != 0 && addr >= bounds.first && addr < bounds.second;
	}

	bool IsReadable(SIZE_T addr, size_t len) {
		if (addr < 0x10000) return false;
		MEMORY_BASIC_INFORMATION mbi = {};
		if (!VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) return false;
		if (mbi.State != MEM_COMMIT) return false;
		if (mbi.Protect == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD)) return false;
		const SIZE_T regionStart = reinterpret_cast<SIZE_T>(mbi.BaseAddress);
		const SIZE_T regionEnd = regionStart + mbi.RegionSize;
		return addr >= regionStart && addr + len <= regionEnd;
	}

	// Decodes common 32-bit x86 branch/trampoline stubs at `addr`; returns 0 if none matched.
	SIZE_T DecodeBranch(SIZE_T addr) {
		if (!IsReadable(addr, 2)) return 0;
		const UInt8* b = reinterpret_cast<const UInt8*>(addr);

		// E8 rel32 (call) / E9 rel32 (jmp)
		if ((b[0] == 0xE8 || b[0] == 0xE9) && IsReadable(addr, 5)) {
			const SInt32 rel = *reinterpret_cast<const SInt32*>(addr + 1);
			return addr + 5 + static_cast<SIZE_T>(rel);
		}
		// EB rel8 (short jmp — e.g. hotpatch EB F9 into E9 at addr-5)
		if (b[0] == 0xEB) {
			const SInt8 rel = *reinterpret_cast<const SInt8*>(addr + 1);
			return addr + 2 + static_cast<SIZE_T>(rel);
		}
		// FF 25 imm32 (jmp dword ptr [imm32]) / FF 15 imm32 (call dword ptr [imm32])
		if (b[0] == 0xFF && (b[1] == 0x25 || b[1] == 0x15) && IsReadable(addr, 6)) {
			const SIZE_T slot = *reinterpret_cast<const UInt32*>(addr + 2);
			if (IsReadable(slot, 4)) return *reinterpret_cast<const UInt32*>(slot);
			return 0;
		}
		// 68 imm32 C3 (push imm32; ret)
		if (b[0] == 0x68 && IsReadable(addr, 6) && b[5] == 0xC3) {
			return *reinterpret_cast<const UInt32*>(addr + 1);
		}
		// B8 imm32 FF E0 (mov eax, imm32; jmp eax)
		if (b[0] == 0xB8 && IsReadable(addr, 7) && b[5] == 0xFF && b[6] == 0xE0) {
			return *reinterpret_cast<const UInt32*>(addr + 1);
		}
		return 0;
	}

	bool ResolveForeignNvsePlugin(SIZE_T target, std::string& outDllName) {
		SIZE_T cur = target;
		for (int hop = 0; hop < 4; hop++) {
			if (!cur || InGameExe(cur) || InSelfDll(cur)) return false;

			HMODULE mod = nullptr;
			if (GetModuleHandleExA(
					GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCSTR>(cur), &mod) && mod) {
				char path[MAX_PATH * 2] = {};
				const DWORD len = GetModuleFileNameA(mod, path, sizeof(path));
				if (len == 0) return false;
				const std::string full(path, len);
				const std::string low = ToLower(full);
				if (low.find("\\nvse\\plugins\\") == std::string::npos) return false;
				if (low.find("\\nvse\\plugins\\vsdxvk\\") != std::string::npos ||
					low.find("\\nvse\\plugins\\vegasshaders\\") != std::string::npos) {
					return false;
				}

				const size_t slash = full.find_last_of("\\/");
				std::string name = slash == std::string::npos ? full : full.substr(slash + 1);
				const std::string nameLow = ToLower(name);
				if (nameLow == "vegasshaders.dll" || nameLow == "newvegasreloaded.dll" ||
					nameLow == "znvrautotest.dll" || nameLow == "nvrautotest.dll" ||
					nameLow == "d3d9.dll" || nameLow == "dxgi.dll" || nameLow == "d3d11.dll") {
					return false;
				}
				outDllName = std::move(name);
				return true;
			}

			// Executable heap/VirtualAlloc trampoline: follow one more branch if present.
			const SIZE_T next = DecodeBranch(cur);
			if (!next || next == cur) return false;
			cur = next;
		}
		return false;
	}

	Domain ClassifyAddress(SIZE_T addr, const char* label, const char*& outSiteName) {
		for (const WatchSite& w : kWatchlist) {
			if (w.addr == addr) {
				outSiteName = w.label;
				return w.domain;
			}
		}
		const std::string s = label ? ToLower(label) : std::string();
		outSiteName = (label && *label) ? label : "rendering hook";
		if (s.find("accumulate") != std::string::npos || s.find("renderscene") != std::string::npos)
			return Domain::ExtraCamera;
		if (s.find("imagespace") != std::string::npos || s.find("dof") != std::string::npos || s.find("pipboy") != std::string::npos)
			return Domain::ImageSpacePost;
		if (s.find("water") != std::string::npos || s.find("refl") != std::string::npos)
			return Domain::WaterReflections;
		if (s.find("shadow") != std::string::npos || s.find("sky") != std::string::npos || s.find("fog") != std::string::npos || s.find("sun") != std::string::npos)
			return Domain::ShadowsSkyFog;
		if (s.find("shader") != std::string::npos || s.find("renderpass") != std::string::npos || s.find("grass") != std::string::npos ||
			s.find("skin") != std::string::npos || s.find("cloth") != std::string::npos || s.find("particle") != std::string::npos ||
			s.find("endframe") != std::string::npos || s.find("cameradata") != std::string::npos || s.find("onlyrender") != std::string::npos ||
			s.find("deferred") != std::string::npos || s.find("sampler") != std::string::npos || s.find("renderer") != std::string::npos)
			return Domain::ShadersPasses;
		if (s.find("render") != std::string::npos || s.find("1stperson") != std::string::npos || s.find("firstperson") != std::string::npos)
			return Domain::FrameRender;
		return Domain::NonGraphics;
	}

	bool IsCooperativeException(const std::string& dllName, Domain domain, SIZE_T addr, bool hardConflict) {
		const std::string low = ToLower(dllName);
		if (low == "nvse_stewie_tweaks.dll") return true;
		if (hardConflict) return false;
		if (domain == Domain::ExtraCamera) return true;
		if (low == "lodflickerfix.dll" || low == "vanillaplusterrain.dll")
			return true;
		if ((low == "fallout shader loader.dll" || low == "shaderloader.dll") &&
			(addr == 0x00BE0FE0 || addr == 0x00BE1750 || addr == 0x00B4F710))
			return true;
		return false;
	}

	void RecordObservationLocked(const std::string& dllName, Domain domain, SIZE_T addr, const char* siteName, bool hardConflict) {
		if (IsCooperativeException(dllName, domain, addr, hardConflict)) return;
		if (domain == Domain::NonGraphics && !hardConflict) return;

		const std::string key = ToLower(dllName);
		PluginFinding& f = gFindings[key];
		if (f.dllName.empty()) f.dllName = dllName;
		if (hardConflict) f.hardConflict = true;

		if (std::find(f.domains.begin(), f.domains.end(), domain) == f.domains.end())
			f.domains.push_back(domain);

		char buf[192];
		if (addr != 0)
			sprintf_s(buf, "%s @ %08X", (siteName && *siteName) ? siteName : "hook", static_cast<unsigned>(addr));
		else
			sprintf_s(buf, "%s", (siteName && *siteName) ? siteName : "hook");
		const std::string ex(buf);
		if (std::find(f.examples.begin(), f.examples.end(), ex) == f.examples.end())
			f.examples.push_back(ex);
	}

	void InspectSiteLocked(SIZE_T addr, bool isVtableSlot, Domain domain, const char* siteName, bool isPostOverwrite) {
		if (isVtableSlot) {
			if (!IsReadable(addr, 4)) return;
			const SIZE_T slotTarget = *reinterpret_cast<const UInt32*>(addr);
			std::string dll;
			if (ResolveForeignNvsePlugin(slotTarget, dll)) {
				RecordObservationLocked(dll, domain, addr, siteName, isPostOverwrite);
				return;
			}
			// A plugin may also inline-detour the game method sitting inside the vtable slot.
			if (InGameExe(slotTarget)) {
				const SIZE_T detourTarget = DecodeBranch(slotTarget);
				if (detourTarget && ResolveForeignNvsePlugin(detourTarget, dll)) {
					RecordObservationLocked(dll, domain, addr, siteName, false);
				}
			}
			return;
		}

		const SIZE_T target = DecodeBranch(addr);
		if (!target) return;
		std::string dll;
		if (ResolveForeignNvsePlugin(target, dll)) {
			RecordObservationLocked(dll, domain, addr, siteName, isPostOverwrite);
		}
	}

	void ScanLocked(IDirect3DDevice9* device) {
		// 1. Check whether any site VS patched earlier was overwritten afterwards by a later plugin.
		for (const InstalledSite& s : gInstalledSites) {
			const char* siteName = nullptr;
			const Domain domain = ClassifyAddress(s.addr, s.label.c_str(), siteName);
			const bool vtableSlot = (s.count == 4 && s.addr >= 0x00FDF000);
			// Treat post-install vtable or non-detour call/jump replacement as hard overwrite;
			// Detours entry detours on graphics functions still warn even when chained.
			const bool hardOverwrite = vtableSlot || !s.isDetour;
			InspectSiteLocked(s.addr, vtableSlot, domain, siteName, hardOverwrite);
		}

		// 2. Scan the verified FNV graphics/rendering pipeline watchlist.
		for (const WatchSite& w : kWatchlist) {
			InspectSiteLocked(w.addr, w.isVtableSlot, w.domain, w.label, false);
		}

		// 3. Scan key IDirect3DDevice9 COM vtable slots (both direct swaps and inline detours on the target).
		if (device && IsReadable(reinterpret_cast<SIZE_T>(device), 4)) {
			void** vt = *reinterpret_cast<void***>(device);
			if (vt && IsReadable(reinterpret_cast<SIZE_T>(vt), 108 * sizeof(void*))) {
				struct DeviceSlot { unsigned index; const char* name; };
				static const DeviceSlot kDeviceSlots[] = {
					{ 16,  "IDirect3DDevice9::Reset" },
					{ 17,  "IDirect3DDevice9::Present" },
					{ 29,  "IDirect3DDevice9::CreateDepthStencilSurface" },
					{ 34,  "IDirect3DDevice9::StretchRect" },
					{ 37,  "IDirect3DDevice9::SetRenderTarget" },
					{ 39,  "IDirect3DDevice9::SetDepthStencilSurface" },
					{ 41,  "IDirect3DDevice9::BeginScene" },
					{ 42,  "IDirect3DDevice9::EndScene" },
					{ 82,  "IDirect3DDevice9::DrawIndexedPrimitive" },
					{ 92,  "IDirect3DDevice9::SetVertexShader" },
					{ 107, "IDirect3DDevice9::SetPixelShader" },
				};
				for (const DeviceSlot& ds : kDeviceSlots) {
					const SIZE_T fnAddr = reinterpret_cast<SIZE_T>(vt[ds.index]);
					std::string dll;
					if (ResolveForeignNvsePlugin(fnAddr, dll)) {
						RecordObservationLocked(dll, Domain::D3D9Device, fnAddr, ds.name, false);
						continue;
					}
					const SIZE_T branch = DecodeBranch(fnAddr);
					if (branch && ResolveForeignNvsePlugin(branch, dll)) {
						RecordObservationLocked(dll, Domain::D3D9Device, fnAddr, ds.name, false);
					}
				}
			}
		}
	}

	struct PublishedEntry {
		InstallCheck::Level level;
		std::string title;
		std::string fix;
		std::string logLine;
	};

	void BuildAndPublish() {
		std::vector<PublishedEntry> entries;
		std::string digest;
		const bool ignoreSoft = TheSettingManager && TheSettingManager->GetSettingI("Main.Main.Misc", "IgnorePluginConflicts") != 0;

		{
			std::lock_guard<std::mutex> lock(gMutex);
			std::vector<const PluginFinding*> sorted;
			sorted.reserve(gFindings.size());
			for (const auto& kv : gFindings) sorted.push_back(&kv.second);
			std::sort(sorted.begin(), sorted.end(), [](const PluginFinding* a, const PluginFinding* b) {
				if (a->hardConflict != b->hardConflict) return a->hardConflict > b->hardConflict;
				return ToLower(a->dllName) < ToLower(b->dllName);
			});

			for (const PluginFinding* f : sorted) {
				std::string domList;
				for (size_t i = 0; i < f->domains.size(); i++) {
					if (i) domList += ", ";
					domList += DomainName(f->domains[i]);
				}
				std::string exList;
				const size_t shown = (std::min)(f->examples.size(), static_cast<size_t>(3));
				for (size_t i = 0; i < shown; i++) {
					if (i) exList += ", ";
					exList += f->examples[i];
				}
				if (f->examples.size() > shown) {
					exList += " (+" + std::to_string(f->examples.size() - shown) + " more)";
				}

				const InstallCheck::Level level = f->hardConflict
					? InstallCheck::Level::Problem
					: (ignoreSoft ? InstallCheck::Level::Info : InstallCheck::Level::Warning);

				std::string title = (f->hardConflict ? "Hook conflict with xNVSE plugin " : "Potential graphics conflict: ") +
					f->dllName + " hooks " + domList;
				std::string fix = (f->hardConflict
					? f->dllName + " blocked or overwrote Vegas Shaders' hook(s): "
					: f->dllName + " installs runtime hooks in Vegas Shaders' rendering path (") +
					exList + (f->hardConflict ? ". " : "). ") +
					"Disable or remove " + f->dllName + " in Mod Organizer 2 / Vortex (or Data\\NVSE\\Plugins) if visuals, RenderScale, DoF, water, or shadows break.";
				const std::string dllLow = ToLower(f->dllName);
				if (dllLow.find("dof-fix") != std::string::npos || dllLow.find("doffix") != std::string::npos) {
					fix += " Uninstall the whole Depth of Field Fix mod or also delete Data\\Shaders\\Loose\\ISDOF.pso and ISDOF.vso (leaving those loose shaders behind without DoF-Fix.dll blurs NPC faces in dialogue).";
				}

				std::string logLine = "HOOKCONFLICT " + f->dllName +
					(f->hardConflict ? " [HARD]: " : ": ") + domList + " | " + exList;

				digest += std::to_string(static_cast<int>(level)) + "|" + title + "|" + exList + "\n";
				entries.push_back({ level, std::move(title), std::move(fix), std::move(logLine) });
			}

			if (digest == gLastPublishedDigest) return;
			gLastPublishedDigest = digest;
		}

		InstallCheck::ClearGroup("hookconflicts");
		for (const PublishedEntry& e : entries) {
			Logger::Log("%s", e.logLine.c_str());
			InstallCheck::Note(e.level, "hookconflicts", e.title, e.fix);
		}
	}
}

void OnPrePatchSite(SIZE_T address, SIZE_T count, const char* label) {
	if (address < 0x00401000 || address >= 0x01183000) return;

	std::lock_guard<std::mutex> lock(gMutex);
	if (gInstalledSeen.insert(address).second) {
		const bool isDetour = (count == 8 && label && *label);
		gInstalledSites.push_back({ address, count, isDetour, label ? label : "" });
	}
	const bool isVtableSlot = (count == 4 && address >= 0x00FDF000);
	const char* siteName = nullptr;
	const Domain domain = ClassifyAddress(address, label, siteName);
	InspectSiteLocked(address, isVtableSlot, domain, siteName, false);
}

void OnDetourFailed(SIZE_T target, const char* name, bool critical) {
	std::string dll;
	const SIZE_T branch = DecodeBranch(target);
	if (!branch || !ResolveForeignNvsePlugin(branch, dll)) {
		dll = "unknown plugin";
	}
	const char* siteName = nullptr;
	const Domain domain = ClassifyAddress(target, name, siteName);

	std::lock_guard<std::mutex> lock(gMutex);
	RecordObservationLocked(dll, domain, target, siteName ? siteName : name, true);
	(void)critical;
}

void OnSiteMismatch(SIZE_T site, const char* what, bool skipped) {
	const SIZE_T branch = DecodeBranch(site);
	std::string dll;
	if (!branch || !ResolveForeignNvsePlugin(branch, dll)) {
		if (!skipped) return;
		return;
	}
	const char* siteName = nullptr;
	const Domain domain = ClassifyAddress(site, what, siteName);

	std::lock_guard<std::mutex> lock(gMutex);
	RecordObservationLocked(dll, domain, site, siteName ? siteName : what, skipped);
}

void ScanPostLoad() {
	{
		std::lock_guard<std::mutex> lock(gMutex);
		ScanLocked(nullptr);
	}
	BuildAndPublish();
}

void ScanDeferredInit(IDirect3DDevice9* device) {
	{
		std::lock_guard<std::mutex> lock(gMutex);
		ScanLocked(device);
	}
	BuildAndPublish();
}

}
