#pragma once
// UNOFFICIAL 2026-12-06 (1.10-assetbank): Opt-in 64-bit Vulkan proxy offload for large static world .dds textures (Phase 4).
// Keeps FalloutNV.exe 32-bit VA free when running 2K/4K modded world texture packs:
//   - Observes static world BSShaderPPLightingProperty / Lighting30ShaderProperty textures (>= TextureOffloadMinDim).
//   - Streams full mip chain into 64-bit VRAM via AssetBank (NvrRtHelper.exe --asset-server).
//   - Replaces NiDX9TextureData::dTexture with a 1x1 D3D9 stub + DXVK SetTextureOverride + COM OffloadLease lifetime tie.
//   - Strictly excludes UI/menus, FaceGen/characters/actors, landscape/terrain, cubemaps, dynamic/RT/CPU-locked textures.

#include <d3d9.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AssetBank.h"
#include "../NewVegas/nvse/Game.h"
#include "../NewVegas/nvse/GameNi.h"
#include "../NewVegas/Managers.h"
#include "../core/SettingManager.h"

namespace GpuDrivenWorld { void ForgetSourceTexture(IDirect3DBaseTexture9* dTex); }
namespace OuterRingLod { bool IsStreamingHot(); }

namespace TextureOffload {

namespace detail {

	// {6F2D8C9A-4B1E-4A7F-915C-3E8210D4A801}
	static const GUID kOffloadLeaseGuid = {
		0x6f2d8c9au, 0x4b1eu, 0x4a7fu, { 0x91u, 0x5cu, 0x3eu, 0x82u, 0x10u, 0xd4u, 0xa8u, 0x01u }
	};

	struct ReadyImage {
		ID3D9NvrExtSharedImage* image = nullptr;
		uint64_t remoteId   = 0;
		uint32_t width      = 0;
		uint32_t height     = 0;
		uint32_t vkFormat   = 0;
		uint64_t vramBytes  = 0;
		uint32_t readyFrame = 0;
	};

	struct InFlightReq {
		uint64_t    reqId = 0;
		std::string normPath;
	};

	struct RetiredOrig {
		IDirect3DBaseTexture9* orig = nullptr;
		uint32_t retireFrame = 0;
	};

	inline bool ShutdownRegistered = false;
	inline bool ShuttingDown       = false;
	inline bool Enabled            = false;
	inline uint32_t MinDim         = 1024u;
	inline uint32_t CurrentFrame   = 0u;
	inline ID3D9NvrExtAsset* AssetExt = nullptr;

	inline std::unordered_set<const IDirect3DBaseTexture9*> OffloadedStubs;
	inline std::unordered_set<const IDirect3DBaseTexture9*> SkippedOrigs;
	inline std::unordered_map<std::string, ReadyImage>      ReadyByPath;
	inline std::unordered_set<std::string>                  InFlightPaths;
	inline std::unordered_set<std::string>                  FailedPaths;
	inline std::vector<InFlightReq>                         InFlight;
	inline std::vector<RetiredOrig>                         RetiredOrigs;

	inline uint32_t TotalOffloadedCount = 0u;
	inline uint64_t TotalOffloadedBytes = 0u;
	inline std::atomic<uint64_t> LiveOffloadedBytes{ 0u };
	inline std::atomic<uint32_t> LiveOffloadedCount{ 0u };
	inline bool LoggedBudgetCap = false;
	inline std::mutex ForgetMutex;
	inline std::vector<IDirect3DBaseTexture9*> PendingForgetStubs;

	class OffloadLease final : public IUnknown {
	public:
		OffloadLease(ID3D9NvrExtSharedImage* img, uint64_t remId, IDirect3DBaseTexture9* stub, uint64_t vramBytes)
			: m_image(img), m_remoteId(remId), m_stubPtr(stub), m_vramBytes(vramBytes) {}

		void MarkTracked() { m_tracked = true; }

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
			if (!ppv) return E_POINTER;
			if (IsEqualIID(riid, IID_IUnknown)) {
				*ppv = static_cast<IUnknown*>(this);
				AddRef();
				return S_OK;
			}
			*ppv = nullptr;
			return E_NOINTERFACE;
		}

		ULONG STDMETHODCALLTYPE AddRef() override {
			return (ULONG)InterlockedIncrement(&m_refs);
		}

		ULONG STDMETHODCALLTYPE Release() override {
			const LONG r = InterlockedDecrement(&m_refs);
			if (r == 0) {
				delete this;
				return 0;
			}
			return (ULONG)r;
		}

	private:
		~OffloadLease() {
			if (m_tracked) {
				uint64_t cur = LiveOffloadedBytes.load(std::memory_order_relaxed);
				while (cur > 0u) {
					const uint64_t next = (cur > m_vramBytes) ? (cur - m_vramBytes) : 0u;
					if (LiveOffloadedBytes.compare_exchange_weak(cur, next, std::memory_order_relaxed)) break;
				}
				uint32_t cnt = LiveOffloadedCount.load(std::memory_order_relaxed);
				while (cnt > 0u) {
					if (LiveOffloadedCount.compare_exchange_weak(cnt, cnt - 1u, std::memory_order_relaxed)) break;
				}
			}
			if (!ShuttingDown && m_stubPtr) {
				std::lock_guard<std::mutex> lk(ForgetMutex);
				PendingForgetStubs.push_back(m_stubPtr);
			}
			if (m_image) {
				m_image->Release();
				m_image = nullptr;
			}
			if (m_remoteId && AssetBank::IsReady()) {
				AssetBank::ReleaseRemoteResource(m_remoteId);
				m_remoteId = 0;
			}
		}

		volatile LONG           m_refs = 1;
		ID3D9NvrExtSharedImage* m_image = nullptr;
		uint64_t                m_remoteId = 0;
		IDirect3DBaseTexture9*  m_stubPtr = nullptr;
		uint64_t                m_vramBytes = 0;
		bool                    m_tracked = false;
	};

	inline void GetBudgetCaps(uint64_t& maxBytes, uint32_t& maxLiveCount) {
		const uint32_t vramMB = AssetBank::GetDeviceLocalVramMB();
		const bool hasSlabs = AssetBank::SupportsSlabs();
		if (vramMB > 0u && vramMB <= 8704u) {
			maxBytes = hasSlabs ? (1024ull << 20) : (512ull << 20);
			maxLiveCount = hasSlabs ? 1024u : 320u;
		} else if (vramMB <= 12800u) {
			maxBytes = 2048ull << 20;
			maxLiveCount = hasSlabs ? 1536u : 1024u;
		} else {
			maxBytes = 4096ull << 20;
			maxLiveCount = hasSlabs ? 3072u : 2048u;
		}
	}

	inline void ReadSettings() {
		Enabled = false;
		MinDim  = 1024u;
		if (!TheSettingManager) return;

		SettingManager::Configuration::ConfigNode node;
		if (TheSettingManager->Config.FillNode(&node, "Main.Main.Performance", "TextureOffload"))
			Enabled = node.BoolValue;
		if (TheSettingManager->Config.FillNode(&node, "Main.Main.Performance", "TextureOffloadMinDim"))
			MinDim = (uint32_t)std::clamp(node.IntValue, 512, 4096);
		if (Enabled) {
			const bool rtExt = TheSettingManager->Config.FillNode(&node, "Main.Main.RayTracing", "RTExteriors") && node.BoolValue;
			const bool rtInt = TheSettingManager->Config.FillNode(&node, "Main.Main.RayTracing", "RTInteriors") && node.BoolValue;
			const bool hitTex = !TheSettingManager->Config.FillNode(&node, "Main.Main.RayTracing", "HitTextures") || node.BoolValue;
			if ((rtExt || rtInt) && hitTex) {
				Enabled = false;
				static bool sLoggedRtGuard = false;
				if (!sLoggedRtGuard) {
					sLoggedRtGuard = true;
					Logger::Log("UNOFFICIAL TextureOffload: paused while RayTracing HitTextures is active (1x1 stubs break RT HitTextures sampling)");
				}
			}
		}
	}

	inline std::string NormalizeTexPath(const char* raw) {
		if (!raw || !raw[0]) return {};
		std::string s = raw;
		for (char& c : s) {
			if (c == '/') c = '\\';
			else c = (char)std::tolower((unsigned char)c);
		}
		while (!s.empty() && s.front() == '\\') s.erase(s.begin());
		if (s.rfind("data\\", 0) == 0) s.erase(0, 5);
		if (s.rfind("textures\\", 0) != 0) s.insert(0, "textures\\");
		if (s.size() < 5 || s.compare(s.size() - 4, 4, ".dds") != 0) return {};
		return s;
	}

	inline bool HasAnySubstr(const std::string& hay, std::initializer_list<const char*> needles) {
		for (const char* n : needles) {
			if (hay.find(n) != std::string::npos) return true;
		}
		return false;
	}

	inline bool IsPathAllowed(const std::string& p) {
		if (p.empty() || p.size() >= 256u) return false;
		// UI / menus / fonts / Pip-Boy / map
		if (HasAnySubstr(p, {
			"interface\\", "menus\\", "fonts\\", "pipboy", "loading", "hud\\", "cursor", "shared\\", "map\\"
		})) return false;
		// FaceGen / characters / actors / creatures / skin / hair / eyes / gear
		if (HasAnySubstr(p, {
			"characters\\", "actors\\", "creatures\\", "facegen", "\\head", "eyes", "hair",
			"skin", "armor\\", "clothes", "hand", "body", "face", "beard", "brow", "teeth", "mouth"
		})) return false;
		// Landscape / terrain / LOD / sky / water / FX / decals / particles / PBR sidecars
		if (HasAnySubstr(p, {
			"landscape\\", "terrain\\", "lod\\", "sky\\", "water\\", "effects\\",
			"blood", "decal", "particles", "_rmaos.dds", "_coat.dds"
		})) return false;
		return true;
	}

	inline bool IsSurfaceEligible(IDirect3DBaseTexture9* orig, uint32_t minDim) {
		if (!orig || orig->GetType() != D3DRTYPE_TEXTURE) return false;
		IDirect3DTexture9* tex2d = static_cast<IDirect3DTexture9*>(orig);
		D3DSURFACE_DESC desc = {};
		if (FAILED(tex2d->GetLevelDesc(0u, &desc))) return false;
		if (desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC)) return false;
		if (desc.Pool == D3DPOOL_SYSTEMMEM || desc.Pool == D3DPOOL_SCRATCH) return false;
		if (desc.Width <= 1u && desc.Height <= 1u) return false;
		if ((std::max)(desc.Width, desc.Height) < minDim) return false;
		return true;
	}

	inline void ClearTextureFromStages(IDirect3DDevice9* dev, IDirect3DBaseTexture9* orig) {
		if (TheRenderManager && TheRenderManager->renderState) {
			for (UInt32 s = 0; s < 8u; s++) {
				if (TheRenderManager->renderState->GetTexture(s) == orig)
					TheRenderManager->renderState->SetTexture(s, nullptr);
			}
		}
		if (dev) {
			for (DWORD s = 0; s < 8u; s++) {
				IDirect3DBaseTexture9* bound = nullptr;
				if (SUCCEEDED(dev->GetTexture(s, &bound)) && bound) {
					if (bound == orig) dev->SetTexture(s, nullptr);
					bound->Release();
				}
			}
		}
	}

	inline void DrainCompletions() {
		for (size_t i = 0; i < InFlight.size(); ) {
			AssetBank::CompletionItem item = {};
			if (!AssetBank::TryTakeCompletion(InFlight[i].reqId, item)) {
				i++;
				continue;
			}
			std::string path = std::move(InFlight[i].normPath);
			InFlight[i] = std::move(InFlight.back());
			InFlight.pop_back();
			InFlightPaths.erase(path);

			if (item.comp.status == 0 && item.image && item.comp.width > 1u && item.comp.height > 1u) {
				auto existing = ReadyByPath.find(path);
				if (existing != ReadyByPath.end()) {
					if (existing->second.image) existing->second.image->Release();
					if (existing->second.remoteId && AssetBank::IsReady())
						AssetBank::ReleaseRemoteResource(existing->second.remoteId);
				}
				ReadyImage ri = {};
				ri.image      = item.image;
				ri.remoteId   = item.comp.resourceId;
				ri.width      = item.comp.width;
				ri.height     = item.comp.height;
				ri.vkFormat   = item.comp.vkFormat;
				ri.vramBytes  = item.comp.allocationSize ? item.comp.allocationSize : item.comp.bufferSize;
				ri.readyFrame = CurrentFrame;
				ReadyByPath[std::move(path)] = ri;
			} else {
				if (item.image) item.image->Release();
				if (item.comp.resourceId && AssetBank::IsReady())
					AssetBank::ReleaseRemoteResource(item.comp.resourceId);
				FailedPaths.insert(std::move(path));
			}
		}
		for (auto it = ReadyByPath.begin(); it != ReadyByPath.end(); ) {
			if ((uint32_t)(CurrentFrame - it->second.readyFrame) > 180u) {
				if (it->second.image) it->second.image->Release();
				if (it->second.remoteId && AssetBank::IsReady())
					AssetBank::ReleaseRemoteResource(it->second.remoteId);
				it = ReadyByPath.erase(it);
			} else {
				++it;
			}
		}
	}

	inline void DrainPendingForgets() {
		std::vector<IDirect3DBaseTexture9*> toForget;
		{
			std::lock_guard<std::mutex> lk(ForgetMutex);
			toForget.swap(PendingForgetStubs);
		}
		for (IDirect3DBaseTexture9* p : toForget) {
			GpuDrivenWorld::ForgetSourceTexture(p);
			OffloadedStubs.erase(p);
		}
	}

	inline void RetireExpiredOriginals(uint32_t frameId) {
		for (size_t i = 0; i < RetiredOrigs.size(); ) {
			if ((int32_t)(frameId - RetiredOrigs[i].retireFrame) >= 0) {
				if (RetiredOrigs[i].orig) RetiredOrigs[i].orig->Release();
				RetiredOrigs[i] = RetiredOrigs.back();
				RetiredOrigs.pop_back();
			} else {
				i++;
			}
		}
	}

} // namespace detail

	inline void Shutdown() {
		detail::ShuttingDown = true;
		{
			std::lock_guard<std::mutex> lk(detail::ForgetMutex);
			detail::PendingForgetStubs.clear();
		}

		for (auto& kv : detail::ReadyByPath) {
			if (kv.second.image) kv.second.image->Release();
			if (kv.second.remoteId && AssetBank::IsReady())
				AssetBank::ReleaseRemoteResource(kv.second.remoteId);
		}
		detail::ReadyByPath.clear();
		for (const detail::InFlightReq& r : detail::InFlight) {
			AssetBank::CancelRequest(r.reqId);
		}
		detail::InFlight.clear();
		detail::InFlightPaths.clear();
		detail::FailedPaths.clear();
		detail::LiveOffloadedBytes.store(0u, std::memory_order_relaxed);
		detail::LiveOffloadedCount.store(0u, std::memory_order_relaxed);
		detail::LoggedBudgetCap = false;

		for (const detail::RetiredOrig& ro : detail::RetiredOrigs) {
			if (ro.orig) ro.orig->Release();
		}
		detail::RetiredOrigs.clear();
		detail::OffloadedStubs.clear();
		detail::SkippedOrigs.clear();
		detail::AssetExt = nullptr;
	}

	inline void BeginFrame(IDirect3DDevice9* dev, uint32_t frameId) {
		(void)dev;
		detail::CurrentFrame = frameId;
		detail::DrainPendingForgets();
		detail::RetireExpiredOriginals(frameId);
		detail::ReadSettings();
		if (!detail::Enabled || !AssetBank::IsReady()) return;

		if (!detail::ShutdownRegistered) {
			detail::ShutdownRegistered = true;
			AssetBank::RegisterShutdownCallback(Shutdown);
		}
		detail::ShuttingDown = false;
		if (!detail::AssetExt) detail::AssetExt = AssetBank::GetAssetExt();
		if (!detail::AssetExt) return;

		detail::DrainCompletions();
	}

	inline void ObserveWorldTexture(IDirect3DDevice9* dev, NiSourceTexture* tex) {
		if (!detail::Enabled || !AssetBank::IsReady() || !detail::AssetExt || !dev || !tex) return;
		NiDX9TextureData* rd = tex->GetDX9RendererData();
		if (!rd || !rd->dTexture) return;

		IDirect3DBaseTexture9* orig = rd->dTexture;
		if (detail::OffloadedStubs.count(orig) || detail::SkippedOrigs.count(orig)) return;

		auto markSkip = [&](const IDirect3DBaseTexture9* ptr) {
			if (detail::SkippedOrigs.size() >= 8192u) detail::SkippedOrigs.clear();
			detail::SkippedOrigs.insert(ptr);
		};

		const std::string normPath = detail::NormalizeTexPath(tex->ddsPath1);
		if (!detail::IsPathAllowed(normPath) || detail::FailedPaths.count(normPath)) {
			markSkip(orig);
			return;
		}

		// Check if 64-bit AssetBank already streamed this path into VRAM
		auto rit = detail::ReadyByPath.find(normPath);
		if (rit != detail::ReadyByPath.end()) {
			const detail::ReadyImage ri = rit->second;
			if (!detail::IsSurfaceEligible(orig, detail::MinDim)) {
				markSkip(orig);
				return;
			}

			IDirect3DTexture9* stub = nullptr;
			if (FAILED(dev->CreateTexture(1u, 1u, 1u, 0u, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &stub, nullptr)) || !stub)
				return;

			if (FAILED(detail::AssetExt->SetTextureOverride(stub, ri.image))) {
				stub->Release();
				if (ri.image) ri.image->Release();
				if (ri.remoteId) AssetBank::ReleaseRemoteResource(ri.remoteId);
				detail::ReadyByPath.erase(rit);
				detail::FailedPaths.insert(normPath);
				return;
			}

			detail::OffloadLease* lease = new detail::OffloadLease(ri.image, ri.remoteId, stub, ri.vramBytes);
			if (FAILED(stub->SetPrivateData(detail::kOffloadLeaseGuid, static_cast<IUnknown*>(lease), sizeof(IUnknown*), D3DSPD_IUNKNOWN))) {
				lease->Release();
				stub->Release();
				detail::ReadyByPath.erase(rit);
				detail::FailedPaths.insert(normPath);
				return;
			}
			lease->MarkTracked();
			detail::LiveOffloadedCount.fetch_add(1u, std::memory_order_relaxed);
			detail::LiveOffloadedBytes.fetch_add(ri.vramBytes, std::memory_order_relaxed);
			lease->Release(); // DXVK ComPrivateData now owns its reference on the stub

			detail::ClearTextureFromStages(dev, orig);
			GpuDrivenWorld::ForgetSourceTexture(orig);

			// Swap rendererData->dTexture in place while preserving rd->width / rd->height / rd->Levels
			rd->dTexture = stub;
			detail::RetiredOrigs.push_back({ orig, detail::CurrentFrame + 4u });
			detail::OffloadedStubs.insert(stub);
			detail::ReadyByPath.erase(rit);

			detail::TotalOffloadedCount++;
			detail::TotalOffloadedBytes += ri.vramBytes;
			if (detail::TotalOffloadedCount <= 24u || (detail::TotalOffloadedCount % 50u) == 0u) {
				Logger::Log("UNOFFICIAL TextureOffload: %s (%ux%u vkFmt=%u, %.1f KB 64-bit VRAM, 1x1 stub, live=%u/%.1f MB total=%u/%.1f MB)",
					normPath.c_str(), ri.width, ri.height, ri.vkFormat,
					(double)ri.vramBytes / 1024.0,
					detail::LiveOffloadedCount.load(std::memory_order_relaxed),
					(double)detail::LiveOffloadedBytes.load(std::memory_order_relaxed) / (1024.0 * 1024.0),
					detail::TotalOffloadedCount, (double)detail::TotalOffloadedBytes / (1024.0 * 1024.0));
			}
			return;
		}

		uint64_t vramBudget = 0ull, vramUsage = 0ull;
		double vramFrac = 0.0;
		if (AssetBank::GetVramBudget(vramBudget, vramUsage) && vramBudget > 0ull)
			vramFrac = (double)vramUsage / (double)vramBudget;
		if (vramFrac >= 1.00) {
			if (!detail::LoggedBudgetCap) {
				detail::LoggedBudgetCap = true;
				Logger::Log("UNOFFICIAL TextureOffload: VRAM usage %.1f%% >= 100%% (%.0f/%.0f MB) - pausing new offloads",
					vramFrac * 100.0, (double)vramUsage / (1024.0 * 1024.0), (double)vramBudget / (1024.0 * 1024.0));
			}
			return;
		}

		uint64_t maxBytes = 0;
		uint32_t maxLiveCount = 0;
		detail::GetBudgetCaps(maxBytes, maxLiveCount);
		const uint64_t liveBytes = detail::LiveOffloadedBytes.load(std::memory_order_relaxed);
		const uint32_t liveCount = detail::LiveOffloadedCount.load(std::memory_order_relaxed)
			+ (uint32_t)detail::ReadyByPath.size() + (uint32_t)detail::InFlight.size();
		if (liveBytes < (maxBytes * 85ull) / 100ull && liveCount < (maxLiveCount * 85u) / 100u && vramFrac < 0.94)
			detail::LoggedBudgetCap = false;
		if (liveBytes >= maxBytes || liveCount >= maxLiveCount) {
			if (!detail::LoggedBudgetCap) {
				detail::LoggedBudgetCap = true;
				Logger::Log("UNOFFICIAL TextureOffload: budget cap reached (live=%u/%u textures, %.1f/%.1f MB VRAM) - pausing new offloads until old textures release",
					liveCount, maxLiveCount, (double)liveBytes / (1024.0 * 1024.0), (double)maxBytes / (1024.0 * 1024.0));
			}
			return;
		}

		const size_t maxInFlight = OuterRingLod::IsStreamingHot() ? 4u : 64u;
		if (detail::InFlightPaths.count(normPath) || detail::InFlight.size() >= maxInFlight) return;
		if (!detail::IsSurfaceEligible(orig, detail::MinDim)) {
			markSkip(orig);
			return;
		}

		NvrAssetRequest req = {};
		req.op     = NVR_ASSET_OP_LOAD_TEXTURE;
		req.flags  = NVR_ASSET_TEX_ALLOW_BSA | NVR_ASSET_TEX_PREFER_LOOSE;
		req.maxDim = 0u; // full resolution (e.g. 2K/4K modded texture)
		strncpy_s(req.relPath, sizeof(req.relPath), normPath.c_str(), _TRUNCATE);
		const uint64_t reqId = AssetBank::SubmitRequest(req);
		if (reqId) {
			detail::InFlightPaths.insert(normPath);
			detail::InFlight.push_back({ reqId, normPath });
		}
	}

} // namespace TextureOffload
