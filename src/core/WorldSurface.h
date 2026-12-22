#pragma once

// UNOFFICIAL 2026-11-24 WorldSurface (Shaders/WorldSurface.hlsl): world-space micro-detail grain and physical
// weathering (Mojave crevice dust, exposed metal rust, waterline dampness/mud/algae, and mossy rock growth)
// applied to static geometry (class 1) and terrain (class 4) at the end of DeferredSpan, right before
// DeferredSun / DeferredLamps / FlashlightDeferred. Modifies both the G-buffer (COLOR1 albedo, COLOR2 material/normal)
// and the baked ambient in COLOR0 so every light source, shadow, and reflection reacts naturally.

#include <algorithm>
#include <cmath>
#include <cstring>
#include "GpuProfiler.h"
#include "CapturedNormals.h"
#include "DeferredDepth.h"
#include "DeferredRenderer.h"
#include "DeferredWetness.h"	// UNOFFICIAL 2026-11-27: the land's height code in the material target
#include "FootPrints.h"		// UNOFFICIAL 2026-12-09 Footprints: the player's prints pressed into outdoor land (sand)
#include "DxvkCompute.h"
#include "LinearScene.h"
#include "PassSums.h"
#include "RtLightUnits.h"
#include "ShaderRecord.h"

namespace WorldSurface {

	inline ShaderRecordPixel* Pass = nullptr;
	inline bool PassFailed = false;
	inline IDirect3DTexture9* CopyTex[3] = {};
	inline IDirect3DSurface9* Copy[3] = {};
	inline D3DFORMAT CopyFmt[3] = {};
	inline UINT CopyW = 0, CopyH = 0;
	inline IDirect3DStateBlock9* State = nullptr;
	inline float RainWetness = 0.0f;
	inline double LastTime = -1.0;

	// UNOFFICIAL 2026-11-27: Vulkan Compute WorldSurface (Compute\WorldSurface.spv).
	// Eliminates 2 of 3 full-res FP16 StretchRect copies (keeping only Copy[1] for +/-2 px Albedo neighbor reads),
	// the 3-MRT D3D9 pass, and StateBlock capture/restore.
	inline ID3D9NvrExtPipeline* ComputePipeline = nullptr;
	inline ID3D9NvrExtBuffer* ComputeUbo = nullptr;
	inline IDirect3DTexture9* ComputeRt0DummyTex = nullptr;
	inline IDirect3DSurface9* ComputeRt0DummySurf = nullptr;
	inline bool ComputeTried = false, ComputeFailed = false;
	inline unsigned long long StatCompute = 0;

	struct ComputePush {
		UINT pointSampler;
		UINT noiseSampler;
		UINT landOut;	// 1: deferred wetness keeps the land's height in the material fraction
		UINT pad1;
	};
	struct ComputeConstants {
		int   viewport[4];   // 0: box.left, box.top, box.w, box.h
		int   texSize[4];    // 1: t.Width, t.Height, 0, 0
		float cam[6][4];     // 2..7: DeferredDepth::Frame[0..5]
		float world[4];      // 8: xyz = camPos, w = isExterior
		float weights[4];    // 9: detail, dust, rust, moss
		float water[4];      // 10: waterRelZ, waterline, rainWetness, DebugView
		float fade[4];       // 11: fadeStart, fadeEnd, detailEnd, isSnow
		float gamma[4];      // 12: gamma, 1/gamma, isLinear, depthMode
		float ambient[4];    // 13: flat outdoor ambient, skyScale
		float skySH[9][4];   // 14..22: TESR_SkyIrradianceObjects[0..8]
		// UNOFFICIAL 2026-12-09 Footprints (core/FootPrints.h): the player's prints in outdoor land
		float sunDir[4];     // 23: toSun.xyz, w = sun weight
		float sandInfo[4];   // 24: x = prints, y = the sole image's span, z = 0, w = 1: prints only (the rest of the pass is off)
		float sandBound[4];  // 25: xy = a circle round the prints (relative to the camera), z = its radius
		float sandPos[32][4];  // 26..57: xyz = the ankle (relative to the camera), w = heading (atan2 yaw)
		float sandMeta[32][4]; // 58..89: x = foot (0 left, 1 right), y = strength, z = scale, w = 1: the sole read from the boot
	};
	static_assert(sizeof(ComputeConstants) == 90 * 16, "WorldSurface ComputeConstants layout mismatch");

	inline void ReleaseCopies() {
		for (int i = 0; i < 3; i++) {
			if (Copy[i]) { Copy[i]->Release(); Copy[i] = nullptr; }
			if (CopyTex[i]) { CopyTex[i]->Release(); CopyTex[i] = nullptr; }
			CopyFmt[i] = D3DFMT_UNKNOWN;
		}
		CopyW = CopyH = 0;
	}

	inline bool EnsureAlbedoCopy(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT fmt) {
		if (CopyTex[1] && Copy[1] && CopyW == w && CopyH == h && CopyFmt[1] == fmt) return true;
		ReleaseCopies();
		if (FAILED(d->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &CopyTex[1], NULL)) ||
			FAILED(CopyTex[1]->GetSurfaceLevel(0, &Copy[1]))) {
			ReleaseCopies();
			Logger::Log("[ERROR] UNOFFICIAL WorldSurface: could not create Albedo copy target (%ux%u)", w, h);
			return false;
		}
		CopyFmt[1] = fmt;
		CopyW = w; CopyH = h;
		return true;
	}

	inline bool EnsureComputeReady(IDirect3DDevice9* d) {
		if (ComputeFailed) return false;
		if (!DxvkCompute::PassesOnRect() || !DxvkCompute::Available() || DxvkCompute::KeptOnD3D9("WorldSurface")) return false;
		if (TheSettingManager->GetSettingI("Main.Main.Performance", "NvrDxvkDeferred") == 0) return false;
		if (!ComputePipeline) {
			if (ComputeTried) return false;
			ComputeTried = true;
			static const NVR_EXT_BINDING_DESC kBindings[] = {
				{ 1, 0, NVR_EXT_BIND_SAMPLED_IMAGE,  0, NVR_EXT_VIEW_2D, FALSE, 0 }, // t_albedoCopy
				{ 1, 1, NVR_EXT_BIND_SAMPLED_IMAGE,  1, NVR_EXT_VIEW_2D, FALSE, 0 }, // t_normals
				{ 1, 2, NVR_EXT_BIND_SAMPLED_IMAGE,  2, NVR_EXT_VIEW_2D, FALSE, 0 }, // t_depth
				{ 1, 3, NVR_EXT_BIND_SAMPLED_IMAGE,  3, NVR_EXT_VIEW_3D, FALSE, 0 }, // t_noise
				{ 1, 4, NVR_EXT_BIND_STORAGE_IMAGE,  4, NVR_EXT_VIEW_2D, TRUE,  0 }, // i_scene
				{ 1, 5, NVR_EXT_BIND_STORAGE_IMAGE,  5, NVR_EXT_VIEW_2D, TRUE,  0 }, // i_albedo
				{ 1, 6, NVR_EXT_BIND_STORAGE_IMAGE,  6, NVR_EXT_VIEW_2D, TRUE,  0 }, // i_material
				{ 1, 7, NVR_EXT_BIND_SAMPLED_IMAGE,  7, NVR_EXT_VIEW_2D, FALSE, 0 }, // t_footShapes (2026-12-09 Footprints)
				{ 2, 0, NVR_EXT_BIND_UNIFORM_BUFFER, 0, NVR_EXT_VIEW_2D, FALSE, 0 }, // Constants
				{ 0, 0, NVR_EXT_BIND_SAMPLER,        0, NVR_EXT_VIEW_2D, FALSE, 0 }, // pointSampler
				{ 0, 0, NVR_EXT_BIND_SAMPLER,        1, NVR_EXT_VIEW_2D, FALSE, 4 }, // noiseSampler
			};
			ComputePipeline = DxvkCompute::CreatePipeline("WorldSurface", kBindings, _countof(kBindings), sizeof(ComputePush), true);
			if (ComputePipeline) ComputeUbo = DxvkCompute::CreateBuffer(sizeof(ComputeConstants), NVR_EXT_BUFFER_UNIFORM | NVR_EXT_BUFFER_TRANSFER_DST, "WorldSurface UBO");
			if (!ComputePipeline || !ComputeUbo) {
				DxvkCompute::Drop(ComputePipeline);
				DxvkCompute::Drop(ComputeUbo);
				ComputeFailed = true;
				Logger::Log("[WARNING] UNOFFICIAL WorldSurface: Compute\\WorldSurface.spv could not be set up; using D3D9 pass");
				return false;
			}
			Logger::Log("UNOFFICIAL WorldSurface: Vulkan compute path ready (Compute\\WorldSurface.spv)");
		}
		if (!ComputeRt0DummySurf) {
			if (FAILED(d->CreateTexture(1, 1, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &ComputeRt0DummyTex, NULL)) ||
				FAILED(ComputeRt0DummyTex->GetSurfaceLevel(0, &ComputeRt0DummySurf))) {
				ComputeFailed = true;
				return false;
			}
		}
		return true;
	}

	inline bool TryApplyCompute(IDirect3DDevice9* d, IDirect3DSurface9* target, const D3DSURFACE_DESC& t,
		const D3DSURFACE_DESC& aDesc, const D3DSURFACE_DESC& mDesc, const D3DVIEWPORT9& vp, const RECT& box,
		IDirect3DTexture9* depthTex, IDirect3DBaseTexture9* noiseVol, const ComputeConstants& cb) {
		if (t.Format != D3DFMT_A16B16G16R16F || aDesc.Format != D3DFMT_A16B16G16R16F || mDesc.Format != D3DFMT_A16B16G16R16F) return false;
		if (!EnsureComputeReady(d)) return false;
		if (!EnsureAlbedoCopy(d, t.Width, t.Height, aDesc.Format)) return false;

		ID3D9NvrExt* ext = DxvkCompute::Extension();
		ID3D9NvrExtSampler* pointSamp = DxvkCompute::PointClamp();
		ID3D9NvrExtSampler* noiseSamp = DxvkCompute::MipSampler(false, NVR_EXT_ADDRESS_WRAP);
		if (!noiseSamp) noiseSamp = DxvkCompute::LinearWrap();
		if (!ext || !pointSamp || !noiseSamp) return false;
		if (FAILED(ext->UpdateBuffer(ComputeUbo, 0, sizeof(cb), &cb))) return false;

		const UINT w = (UINT)(box.right - box.left);
		const UINT h = (UINT)(box.bottom - box.top);

		static GpuTimer computeTimer("World surface detail (compute)");
		GpuProfileScope gpu(computeTimer, d);

		d->StretchRect(CapturedNormals::AlbedoSurface, &box, Copy[1], &box, D3DTEXF_NONE);

		IDirect3DBaseTexture9* depthBind = depthTex
			? static_cast<IDirect3DBaseTexture9*>(depthTex)
			: static_cast<IDirect3DBaseTexture9*>(CapturedNormals::Texture);
		NVR_EXT_RESOURCE_BINDING bindings[] = {
			{ 0, NVR_EXT_BIND_SAMPLED_IMAGE,  CopyTex[1],                       0, 0, 0, FALSE },
			{ 1, NVR_EXT_BIND_SAMPLED_IMAGE,  CapturedNormals::Texture,         0, 0, 0, FALSE },
			{ 2, NVR_EXT_BIND_SAMPLED_IMAGE,  depthBind,                        0, 0, 0, FALSE },
			{ 3, NVR_EXT_BIND_SAMPLED_IMAGE,  noiseVol,                         0, 0, 0, FALSE },
			{ 4, NVR_EXT_BIND_STORAGE_IMAGE,  target,                           0, 0, 0, FALSE },
			{ 5, NVR_EXT_BIND_STORAGE_IMAGE,  CapturedNormals::AlbedoSurface,   0, 0, 0, FALSE },
			{ 6, NVR_EXT_BIND_STORAGE_IMAGE,  CapturedNormals::MaterialSurface, 0, 0, 0, FALSE },
			{ 7, NVR_EXT_BIND_SAMPLED_IMAGE,  FootPrints::ShapeTexture ? static_cast<IDirect3DBaseTexture9*>(FootPrints::ShapeTexture) : static_cast<IDirect3DBaseTexture9*>(ComputeRt0DummyTex), 0, 0, 0, FALSE },
			{ 0, NVR_EXT_BIND_UNIFORM_BUFFER, ComputeUbo,                       0, 0, sizeof(cb), FALSE },
			{ 0, NVR_EXT_BIND_SAMPLER,        pointSamp,                        0, 0, 0, FALSE },
			{ 1, NVR_EXT_BIND_SAMPLER,        noiseSamp,                        0, 0, 0, FALSE },
		};
		ComputePush push = {};
		push.landOut = DeferredWetness::CompiledIn() ? 1u : 0u;
		NVR_EXT_DISPATCH_DESC dispatch = {};
		dispatch.pPipeline = ComputePipeline;
		dispatch.BindingCount = _countof(bindings);
		dispatch.pBindings = bindings;
		dispatch.pPushData = &push;
		dispatch.PushDataSize = sizeof(push);
		dispatch.GroupsX = (w + 7u) / 8u;
		dispatch.GroupsY = (h + 7u) / 8u;
		dispatch.GroupsZ = 1u;

		DxvkCompute::PreLoad(bindings, _countof(bindings));
		d->SetRenderTarget(0, ComputeRt0DummySurf);
		const HRESULT hr = ext->Dispatch(&dispatch);
		d->SetRenderTarget(0, target);
		d->SetViewport(&vp);
		if (FAILED(hr)) {
			ComputeFailed = true;
			Logger::Log("[WARNING] UNOFFICIAL WorldSurface: compute dispatch failed (%08lX); falling back to D3D9 pass", hr);
			return false;
		}
		StatCompute++;
		return true;
	}

	inline UINT BitDepth(D3DFORMAT f) {
		switch (f) {
		case D3DFMT_A16B16G16R16F:
		case D3DFMT_A16B16G16R16:
		case D3DFMT_G32R32F:
			return 64;
		case D3DFMT_A32B32G32R32F:
			return 128;
		case D3DFMT_A8R8G8B8:
		case D3DFMT_X8R8G8B8:
		case D3DFMT_A2R10G10B10:
		case D3DFMT_A2B10G10R10:
		case D3DFMT_G16R16F:
		case D3DFMT_R32F:
			return 32;
		default:
			return 0;
		}
	}

	inline bool EnsureCopies(IDirect3DDevice9* d, UINT w, UINT h, const D3DFORMAT fmts[3]) {
		if (CopyTex[0] && CopyTex[1] && CopyTex[2] && CopyW == w && CopyH == h &&
			CopyFmt[0] == fmts[0] && CopyFmt[1] == fmts[1] && CopyFmt[2] == fmts[2]) return true;
		ReleaseCopies();
		for (int i = 0; i < 3; i++) {
			if (FAILED(d->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, fmts[i], D3DPOOL_DEFAULT, &CopyTex[i], NULL)) ||
				FAILED(CopyTex[i]->GetSurfaceLevel(0, &Copy[i]))) {
				ReleaseCopies();
				Logger::Log("[ERROR] UNOFFICIAL WorldSurface: could not create copy targets (%ux%u): world surface detail disabled", w, h);
				PassFailed = true;
				return false;
			}
			CopyFmt[i] = fmts[i];
		}
		CopyW = w; CopyH = h;
		return true;
	}

	inline void Load() {
		if (!CapturedNormals::V2CompiledIn() || Pass || PassFailed) return;
		ShaderTemplate tmpl = {};
		tmpl.Name = "WorldSurface";
		static D3DXMACRO overrides[3] = {
			{ "CAPTURED_NORMALS_ON", "4" },
			{ "GBUFFER_V2", "1" },
			{ NULL, NULL }
		};
		Pass = (ShaderRecordPixel*)ShaderRecord::LoadShader("WorldSurface.pso", NULL, tmpl, "Deferred\\WorldSurface\\", overrides);
		if (Pass) {
			Pass->ClearSamplers = false;
			Logger::Log("UNOFFICIAL WorldSurface: loaded (Shaders\\WorldSurface.hlsl)");
		} else {
			PassFailed = true;
			Logger::Log("[ERROR] UNOFFICIAL WorldSurface: Shaders\\WorldSurface.hlsl did not load: world surface detail disabled");
		}
	}

	inline void Apply(IDirect3DDevice9* d) {
		if (!d || !DeferredRenderer::Live || !CapturedNormals::V2Compiled || !CapturedNormals::Drawn) return;
		if (!CapturedNormals::AlbedoSurface || !CapturedNormals::MaterialSurface || !CapturedNormals::Texture) return;
		if (!TheSettingManager || !TheShaderManager) return;

		// UNOFFICIAL 2026-12-09 Footprints: the player's prints in outdoor land run through this pass even with it off (then the pass
		// does nothing else, and only near the prints)
		float sandPos[32][4] = {}, sandMeta[32][4] = {};
		int sandN = 0;
		{
			const auto& gs0 = TheShaderManager->GameState;
			FootPrints::Update(d);
			const D3DXVECTOR4& c0 = TheRenderManager->CameraPosition;
			const float cam0[3] = { c0.x, c0.y, c0.z };
			if (gs0.isExterior && !gs0.isSnow && _finite(c0.x) && _finite(c0.y) && _finite(c0.z)) sandN = FootPrints::SandPrints(cam0, sandPos, sandMeta, 32);
		}
		const bool wsOn = TheSettingManager->GetSettingI("Shaders.WorldSurface.Status", "Enabled") != 0 &&
			(TheShaderManager->GameState.isExterior || TheSettingManager->GetSettingI("Shaders.WorldSurface.Main", "Interiors") != 0);
		if (!wsOn && sandN == 0) return;

		const float strength = wsOn ? (std::max)(0.0f, TheSettingManager->GetSettingF("Shaders.WorldSurface.Main", "Strength")) : 0.0f;
		if (strength <= 1.0e-4f && sandN == 0) return;

		const float detail    = (std::max)(0.0f, TheSettingManager->GetSettingF("Shaders.WorldSurface.Main", "Detail")) * strength;
		const float dust      = TheSettingManager->GetSettingI("Shaders.WorldSurface.Dust", "Enabled") != 0
			? (std::max)(0.0f, TheSettingManager->GetSettingF("Shaders.WorldSurface.Dust", "Strength")) * strength : 0.0f;
		const float rust      = TheSettingManager->GetSettingI("Shaders.WorldSurface.Rust", "Enabled") != 0
			? (std::max)(0.0f, TheSettingManager->GetSettingF("Shaders.WorldSurface.Rust", "Strength")) * strength : 0.0f;
		const float waterline = TheSettingManager->GetSettingI("Shaders.WorldSurface.Waterline", "Enabled") != 0
			? (std::max)(0.0f, TheSettingManager->GetSettingF("Shaders.WorldSurface.Waterline", "Strength")) * strength : 0.0f;
		const float moss      = TheSettingManager->GetSettingI("Shaders.WorldSurface.Moss", "Enabled") != 0
			? (std::max)(0.0f, TheSettingManager->GetSettingF("Shaders.WorldSurface.Moss", "Strength")) * strength : 0.0f;
		const int debug       = wsOn ? TheSettingManager->GetSettingI("Shaders.WorldSurface.Main", "DebugView") : 0;
		const float maxDist   = std::clamp(TheSettingManager->GetSettingF("Shaders.WorldSurface.Main", "Distance"), 200.0f, 10000.0f);

		const bool sandOnly = detail <= 1.0e-4f && dust <= 1.0e-4f && rust <= 1.0e-4f && waterline <= 1.0e-4f && moss <= 1.0e-4f && debug == 0;
		if (sandOnly && sandN == 0) return;

		IDirect3DBaseTexture9* noiseVol = TheTextureManager
			? TheTextureManager->GetFileTexture("Data\\Textures\\Effects\\NoiseVolume.dds", TextureRecord::TextureRecordType::VolumeBuffer)
			: nullptr;
		if (!noiseVol) {
			static bool warnedNoise = false;
			if (!warnedNoise) {
				warnedNoise = true;
				Logger::Log("[ERROR] UNOFFICIAL WorldSurface: Data\\Textures\\Effects\\NoiseVolume.dds could not be loaded; pass skipped");
			}
			return;
		}

		IDirect3DSurface9* target = nullptr;
		if (FAILED(d->GetRenderTarget(0, &target)) || !target) return;
		D3DSURFACE_DESC t = {}, aDesc = {}, mDesc = {};
		if (FAILED(target->GetDesc(&t)) || FAILED(CapturedNormals::AlbedoSurface->GetDesc(&aDesc)) ||
			FAILED(CapturedNormals::MaterialSurface->GetDesc(&mDesc))) {
			target->Release();
			return;
		}
		const UINT bppT = BitDepth(t.Format), bppA = BitDepth(aDesc.Format), bppM = BitDepth(mDesc.Format);
		if (t.Width != aDesc.Width || t.Height != aDesc.Height || t.Width != mDesc.Width || t.Height != mDesc.Height ||
			t.MultiSampleType != D3DMULTISAMPLE_NONE || aDesc.MultiSampleType != D3DMULTISAMPLE_NONE || mDesc.MultiSampleType != D3DMULTISAMPLE_NONE ||
			bppT == 0 || bppT != bppA || bppT != bppM) {
			target->Release();
			return;
		}

		const bool linearDepth = DeferredDepth::EnsureLinear(d);
		const bool rawDepth = !linearDepth && DeferredDepth::Ready() && DeferredDepth::Texture != nullptr;
		if (!DeferredDepth::Ready() && !linearDepth) DeferredDepth::FillFrame(d);

		IDirect3DTexture9* depthTex = nullptr;
		float depthMode = 0.0f;
		D3DXVECTOR4 camFrame[6] = {};
		memcpy(camFrame, DeferredDepth::Frame, sizeof(camFrame));
		if (linearDepth && DeferredDepth::LinearTexture) {
			depthTex = DeferredDepth::LinearTexture;
			depthMode = 1.0f;
		} else if (rawDepth) {
			depthTex = DeferredDepth::Texture;
			depthMode = 2.0f;
		} else if (TheTextureManager && TheTextureManager->DepthTexture && TheRenderManager) {
			D3DSURFACE_DESC dDesc = {};
			if (SUCCEEDED(TheTextureManager->DepthTexture->GetLevelDesc(0, &dDesc)) && dDesc.Width > 0 && dDesc.Height > 0) {
				TheRenderManager->ResolveDepthBuffer(TheTextureManager->DepthTexture);
				depthTex = TheTextureManager->DepthTexture;
				depthMode = 2.0f;
				camFrame[5].z = 1.0f / (float)dDesc.Width;
				camFrame[5].w = 1.0f / (float)dDesc.Height;
			}
		}
		if (camFrame[5].z <= 0.0f || camFrame[5].w <= 0.0f) {
			camFrame[5].z = 1.0f / (float)t.Width;
			camFrame[5].w = 1.0f / (float)t.Height;
		}
		D3DVIEWPORT9 savedVp = {}; d->GetViewport(&savedVp);
		D3DVIEWPORT9 vp = {}; RenderRect::ResolveSceneViewport(d, false, false, vp);
		RECT box = {
			(std::max)(0L, (LONG)vp.X),
			(std::max)(0L, (LONG)vp.Y),
			(std::min)((LONG)t.Width, (LONG)(vp.X + vp.Width)),
			(std::min)((LONG)t.Height, (LONG)(vp.Y + vp.Height))
		};
		if (box.right <= box.left || box.bottom <= box.top) { target->Release(); return; }

		const double now = TheFrameRateManager ? TheFrameRateManager->Time : 0.0;
		const float dt = (LastTime >= 0.0 && now > LastTime && now - LastTime < 2.0) ? (float)(now - LastTime) : 0.0f;
		LastTime = now;
		const auto& gs = TheShaderManager->GameState;
		if (gs.isExterior && gs.isRainy) RainWetness = (std::min)(1.0f, RainWetness + dt / 15.0f);
		else RainWetness = (std::max)(0.0f, RainWetness - dt / 45.0f);

		const D3DXVECTOR4& camPos = TheRenderManager->CameraPosition;
		const float world[4] = {
			_finite(camPos.x) ? camPos.x : 0.0f,
			_finite(camPos.y) ? camPos.y : 0.0f,
			_finite(camPos.z) ? camPos.z : 0.0f,
			gs.isExterior ? 1.0f : 0.0f
		};
		const float weights[4] = { detail, dust, rust, moss };
		float waterRelZ = -100000.0f;
		{
			auto wIt = TheShaderManager->FindConstant("TESR_WaterSettings");
			if (wIt != TheShaderManager->ConstantsTable.end() && wIt->second) {
				const float wh = wIt->second->x;
				if (_finite(wh) && fabsf(wh) < 50000.0f && _finite(camPos.z)) waterRelZ = wh - camPos.z;
			}
		}
		const float water[4] = { waterRelZ, waterline, RainWetness, debug ? 1.0f : 0.0f };
		const float fade[4] = { maxDist * 0.65f, maxDist, (std::min)(maxDist * 0.70f, 1500.0f), gs.isSnow ? 1.0f : 0.0f };
		const float gamma = LinearScene::Gamma > 1.0f ? LinearScene::Gamma : 2.2f;
		const float gammaVec[4] = { gamma, 1.0f / gamma, LinearScene::Linear ? 1.0f : 0.0f, depthMode };

		D3DXVECTOR4 sh[9] = {};
		D3DXVECTOR4 amb = { 0.0f, 0.0f, 0.0f, 0.0f };
		if (gs.isExterior) {
			const D3DXVECTOR4& sa = TheShaderManager->ShaderConst.sunAmbient;
			const D3DXVECTOR3 flat = RtLightUnits::DecodeColor(sa.x, sa.y, sa.z, RtLightUnits::AmbientScale());
			amb = D3DXVECTOR4(flat.x, flat.y, flat.z, RtLightUnits::SkyScale());
			auto found = TheShaderManager->FindConstant("TESR_SkyIrradianceObjects");
			if (found != TheShaderManager->ConstantsTable.end() && found->second) memcpy(sh, found->second, sizeof(sh));
		}

		{
			ComputeConstants cb = {};
			cb.viewport[0] = (int)box.left; cb.viewport[1] = (int)box.top;
			cb.viewport[2] = (int)(box.right - box.left); cb.viewport[3] = (int)(box.bottom - box.top);
			cb.texSize[0] = (int)t.Width; cb.texSize[1] = (int)t.Height;
			memcpy(cb.cam, camFrame, sizeof(cb.cam));
			memcpy(cb.world, world, sizeof(cb.world));
			memcpy(cb.weights, weights, sizeof(cb.weights));
			memcpy(cb.water, water, sizeof(cb.water));
			memcpy(cb.fade, fade, sizeof(cb.fade));
			memcpy(cb.gamma, gammaVec, sizeof(cb.gamma));
			memcpy(cb.ambient, &amb.x, sizeof(cb.ambient));
			memcpy(cb.skySH, sh, sizeof(cb.skySH));
			if (sandN > 0) {
				const D3DXVECTOR4& sd = TheShaderManager->ShaderConst.SunDir;
				cb.sunDir[0] = sd.x; cb.sunDir[1] = sd.y; cb.sunDir[2] = sd.z;
				cb.sunDir[3] = gs.isExterior ? std::clamp(TheShaderManager->ShaderConst.SunAmount.x, 0.0f, 1.0f) : 0.0f;
				float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
				for (int i = 0; i < sandN; i++) {
					minX = (std::min)(minX, sandPos[i][0]); maxX = (std::max)(maxX, sandPos[i][0]);
					minY = (std::min)(minY, sandPos[i][1]); maxY = (std::max)(maxY, sandPos[i][1]);
				}
				cb.sandInfo[0] = (float)sandN; cb.sandInfo[1] = FootPrints::Span; cb.sandInfo[3] = sandOnly ? 1.0f : 0.0f;
				cb.sandBound[0] = 0.5f * (minX + maxX); cb.sandBound[1] = 0.5f * (minY + maxY);
				cb.sandBound[2] = 0.5f * sqrtf((maxX - minX) * (maxX - minX) + (maxY - minY) * (maxY - minY)) + 32.0f;
				memcpy(cb.sandPos, sandPos, sizeof(cb.sandPos));
				memcpy(cb.sandMeta, sandMeta, sizeof(cb.sandMeta));
			}
			if (TryApplyCompute(d, target, t, aDesc, mDesc, savedVp, box, depthTex, noiseVol, cb)) {
				target->Release();
				return;
			}
		}

		if (!Pass || PassFailed || sandOnly || !wsOn) { target->Release(); return; }	// (2026-12-09: the prints are compute only)
		const D3DFORMAT copyFmts[3] = { t.Format, aDesc.Format, mDesc.Format };
		if (!EnsureCopies(d, t.Width, t.Height, copyFmts)) { target->Release(); return; }
		if (!State && FAILED(d->CreateStateBlock(D3DSBT_ALL, &State))) { target->Release(); return; }

		static GpuTimer timer("World surface detail");
		GpuProfileScope gpu(timer, d);

		d->StretchRect(target, &box, Copy[0], &box, D3DTEXF_NONE);
		d->StretchRect(CapturedNormals::AlbedoSurface, &box, Copy[1], &box, D3DTEXF_NONE);
		d->StretchRect(CapturedNormals::MaterialSurface, &box, Copy[2], &box, D3DTEXF_NONE);

		IDirect3DSurface9* extra[3] = {};
		for (DWORD i = 1; i < 4; i++) d->GetRenderTarget(i, &extra[i - 1]);
		State->Capture();

		d->SetRenderTarget(0, target);
		d->SetRenderTarget(1, CapturedNormals::AlbedoSurface);
		d->SetRenderTarget(2, CapturedNormals::MaterialSurface);
		d->SetRenderTarget(3, nullptr);

		const D3DVIEWPORT9 full = { 0, 0, t.Width, t.Height, 0.0f, 1.0f };
		d->SetViewport(&full);

		const struct { D3DRENDERSTATETYPE s; DWORD v; } kStates[] = {
			{ D3DRS_ZENABLE, D3DZB_FALSE }, { D3DRS_ZWRITEENABLE, FALSE },
			{ D3DRS_STENCILENABLE, FALSE }, { D3DRS_TWOSIDEDSTENCILMODE, FALSE },
			{ D3DRS_ALPHATESTENABLE, FALSE }, { D3DRS_ALPHABLENDENABLE, FALSE },
			{ D3DRS_SEPARATEALPHABLENDENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE },
			{ D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_CLIPPLANEENABLE, 0 },
			{ D3DRS_FOGENABLE, FALSE }, { D3DRS_SRGBWRITEENABLE, FALSE },
			{ D3DRS_COLORWRITEENABLE, 0xF }, { D3DRS_COLORWRITEENABLE1, 0xF },
			{ D3DRS_COLORWRITEENABLE2, 0xF }, { D3DRS_COLORWRITEENABLE3, 0 }
		};
		for (const auto& k : kStates) d->SetRenderState(k.s, k.v);

		d->SetVertexShader(nullptr);
		d->SetPixelShader(Pass->ShaderHandle);
		d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
		d->SetTexture(0, CopyTex[0]);
		d->SetTexture(1, CopyTex[1]);
		d->SetTexture(2, CopyTex[2]);
		d->SetTexture(3, CapturedNormals::Texture);
		d->SetTexture(4, depthTex);
		for (DWORD s = 0; s < 5; s++) {
			d->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
			d->SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
			d->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
			d->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
			d->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
			d->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
		}
		d->SetSamplerState(4, D3DSAMP_MIPMAPLODBIAS, 0);

		d->SetTexture(5, noiseVol);
		d->SetSamplerState(5, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		d->SetSamplerState(5, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
		d->SetSamplerState(5, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
		d->SetSamplerState(5, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
		d->SetSamplerState(5, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
		d->SetSamplerState(5, D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);
		d->SetSamplerState(5, D3DSAMP_SRGBTEXTURE, FALSE);
		d->SetSamplerState(5, D3DSAMP_MIPMAPLODBIAS, 0);

		d->SetPixelShaderConstantF(0, &camFrame[0].x, 6);
		d->SetPixelShaderConstantF(6, world, 1);
		d->SetPixelShaderConstantF(7, weights, 1);
		d->SetPixelShaderConstantF(8, water, 1);
		d->SetPixelShaderConstantF(9, fade, 1);
		d->SetPixelShaderConstantF(10, gammaVec, 1);
		d->SetPixelShaderConstantF(11, &amb.x, 1);
		d->SetPixelShaderConstantF(12, &sh[0].x, 9);
		const float flags[4] = { DeferredWetness::CompiledIn() ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };
		d->SetPixelShaderConstantF(21, flags, 1);

		const float x0 = (float)box.left - 0.5f, y0 = (float)box.top - 0.5f;
		const float x1 = (float)box.right - 0.5f, y1 = (float)box.bottom - 0.5f;
		const float u0 = (float)box.left / t.Width, v0 = (float)box.top / t.Height;
		const float u1 = (float)box.right / t.Width, v1 = (float)box.bottom / t.Height;
		const float quad[4][6] = {
			{ x0, y0, 0.0f, 1.0f, u0, v0 },
			{ x1, y0, 0.0f, 1.0f, u1, v0 },
			{ x0, y1, 0.0f, 1.0f, u0, v1 },
			{ x1, y1, 0.0f, 1.0f, u1, v1 }
		};
		d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0]));

		d->SetRenderTarget(0, target);
		for (DWORD i = 1; i < 4; i++) {
			d->SetRenderTarget(i, extra[i - 1]);
			if (extra[i - 1]) extra[i - 1]->Release();
		}
		State->Apply();
		d->SetViewport(&savedVp);
		if (PassSums::AfterStateBlock) PassSums::AfterStateBlock(d);
		target->Release();
	}

}
