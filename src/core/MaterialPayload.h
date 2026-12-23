#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#ifndef MATERIAL_PAYLOAD_CPU_ONLY
#include <d3d9.h>
#include "CapturedNormals.h"
#include "DxvkCompute.h"
#include "RenderRect.h"
#endif

// Tier 3 thin full-res RGBA8_UNORM MaterialPayload sidecar:
//   R = metal8, G = rough8, B = rmaosAO8, A = F0_254 (0 sentinel, 1..255 = [0.000, 0.254])
namespace MaterialPayload {

	constexpr float kMaxF0 = 0.254f;

	struct DecodedPayload {
		float metal   = 0.0f;
		float rough   = 1.0f;
		float rmaosAO = 1.0f;
		float f0      = 0.04f;
		bool  valid   = false;
	};

	inline void EncodeRgba8(float metal, float rough, float rmaosAO, float f0, uint8_t outRgba[4]) {
		auto toByte = [](float v) -> uint8_t {
			const float c = std::clamp(v, 0.0f, 1.0f);
			return static_cast<uint8_t>(std::floor(c * 255.0f + 0.5f));
		};
		outRgba[0] = toByte(metal);
		outRgba[1] = toByte(rough);
		outRgba[2] = toByte(rmaosAO);
		const float f0Norm = std::clamp(f0 / kMaxF0, 0.0f, 1.0f);
		outRgba[3] = static_cast<uint8_t>(1.0f + std::floor(f0Norm * 254.0f + 0.5f));
	}

	inline DecodedPayload DecodeRgba8(const uint8_t rgba[4]) {
		DecodedPayload out;
		if (rgba[3] == 0u) return out;
		out.valid   = true;
		out.metal   = static_cast<float>(rgba[0]) / 255.0f;
		out.rough   = static_cast<float>(rgba[1]) / 255.0f;
		out.rmaosAO = static_cast<float>(rgba[2]) / 255.0f;
		out.f0      = (static_cast<float>(rgba[3] - 1u) / 254.0f) * kMaxF0;
		return out;
	}

#ifndef MATERIAL_PAYLOAD_CPU_ONLY
	inline bool EnsureFillPipeline() {
		if (CapturedNormals::PayloadFillPipe) return true;
		if (CapturedNormals::PayloadFillTried || CapturedNormals::PayloadFillFailed) return false;
		if (!DxvkCompute::Available() || !DxvkCompute::PassesOnRect()) return false;
		CapturedNormals::PayloadFillTried = true;
		static const NVR_EXT_BINDING_DESC kBindings[] = {
			{ 1, 0, NVR_EXT_BIND_SAMPLED_IMAGE, 0, NVR_EXT_VIEW_2D, FALSE, 0 }, // t_scene
			{ 1, 1, NVR_EXT_BIND_SAMPLED_IMAGE, 1, NVR_EXT_VIEW_2D, FALSE, 0 }, // t_material
			{ 1, 2, NVR_EXT_BIND_SAMPLED_IMAGE, 2, NVR_EXT_VIEW_2D, FALSE, 0 }, // t_normals
			{ 1, 3, NVR_EXT_BIND_SAMPLED_IMAGE, 3, NVR_EXT_VIEW_2D, FALSE, 0 }, // t_albedo
			{ 1, 4, NVR_EXT_BIND_SAMPLED_IMAGE, 4, NVR_EXT_VIEW_2D, FALSE, 0 }, // t_wetFilm
			{ 1, 5, NVR_EXT_BIND_STORAGE_IMAGE, 5, NVR_EXT_VIEW_2D, TRUE,  0 }, // i_payload
		};
		CapturedNormals::PayloadFillPipe = DxvkCompute::CreatePipeline("MaterialPayloadFill", kBindings, _countof(kBindings), 16u, true);
		if (!CapturedNormals::PayloadFillPipe) {
			CapturedNormals::PayloadFillFailed = true;
			Logger::Log("[WARNING] MaterialPayload: Compute\\MaterialPayloadFill.spv failed to load; falling back to G-buffer decode");
			return false;
		}
		return true;
	}

	inline bool DispatchFill(IDirect3DDevice9* d, IDirect3DSurface9* sceneSurf, IDirect3DBaseTexture9* auxTex, bool syncWetnessOnly, bool allowSceneAlphaAo, bool overwriteVmOnly = false, bool reversedZ = true) {
		if (!d || !CapturedNormals::PayloadCompiled || !CapturedNormals::MaterialPayloadSurface || !CapturedNormals::MaterialTexture || !CapturedNormals::Texture || !CapturedNormals::AlbedoTexture)
			return false;
		if (!EnsureFillPipeline()) return false;

		IDirect3DSurface9* rt0 = nullptr;
		if (FAILED(d->GetRenderTarget(0, &rt0)) || !rt0) return false;
		IDirect3DSurface9* srcScene = sceneSurf ? sceneSurf : rt0;
		D3DSURFACE_DESC desc = {};
		if (FAILED(CapturedNormals::MaterialPayloadSurface->GetDesc(&desc)) || desc.Width == 0u || desc.Height == 0u) {
			rt0->Release();
			return false;
		}
		const UINT aw = RenderRect::Active() ? RenderRect::Width(desc.Width) : desc.Width;
		const UINT ah = RenderRect::Active() ? RenderRect::Height(desc.Height) : desc.Height;

		IDirect3DBaseTexture9* dummyTex = CapturedNormals::Texture;
		const NVR_EXT_RESOURCE_BINDING bindings[] = {
			{ 0, NVR_EXT_BIND_SAMPLED_IMAGE, srcScene ? (IUnknown*)srcScene : (IUnknown*)dummyTex, 0, 0, 0, FALSE },
			{ 1, NVR_EXT_BIND_SAMPLED_IMAGE, CapturedNormals::MaterialTexture, 0, 0, 0, FALSE },
			{ 2, NVR_EXT_BIND_SAMPLED_IMAGE, CapturedNormals::Texture,         0, 0, 0, FALSE },
			{ 3, NVR_EXT_BIND_SAMPLED_IMAGE, CapturedNormals::AlbedoTexture,   0, 0, 0, FALSE },
			{ 4, NVR_EXT_BIND_SAMPLED_IMAGE, auxTex ? (IUnknown*)auxTex : (IUnknown*)dummyTex, 0, 0, 0, FALSE },
			{ 5, NVR_EXT_BIND_STORAGE_IMAGE, CapturedNormals::MaterialPayloadSurface, 0, 0, 0, FALSE },
		};
		const UINT flags = (syncWetnessOnly ? 1u : 0u)
		                 | (CapturedNormals::V2Compiled ? 2u : 0u)
		                 | (allowSceneAlphaAo ? 4u : 0u)
		                 | (overwriteVmOnly ? 8u : 0u)
		                 | (reversedZ ? 16u : 0u);
		const UINT push[4] = { aw, ah, flags, 0u };

		NVR_EXT_DISPATCH_DESC disp = {};
		disp.pPipeline    = CapturedNormals::PayloadFillPipe;
		disp.BindingCount = _countof(bindings);
		disp.pBindings    = bindings;
		disp.pPushData    = push;
		disp.PushDataSize = sizeof(push);
		disp.GroupsX      = (aw + 7u) / 8u;
		disp.GroupsY      = (ah + 7u) / 8u;
		disp.GroupsZ      = 1u;

		if (!CapturedNormals::PayloadDummySurf) {
			if (FAILED(d->CreateRenderTarget(1, 1, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &CapturedNormals::PayloadDummySurf, NULL)))
				CapturedNormals::PayloadDummySurf = nullptr;
		}
		if (!CapturedNormals::PayloadDummySurf) {
			rt0->Release();
			return false;
		}
		D3DVIEWPORT9 vp = {};
		d->GetViewport(&vp);
		const bool unbindRt0 = (srcScene == rt0);
		if (unbindRt0) d->SetRenderTarget(0, CapturedNormals::PayloadDummySurf);
		DxvkCompute::PreLoad(bindings, _countof(bindings));
		const HRESULT hr = DxvkCompute::Extension()->Dispatch(&disp);
		if (unbindRt0) {
			d->SetRenderTarget(0, rt0);
			d->SetViewport(&vp);
		}
		rt0->Release();
		if (SUCCEEDED(hr)) CapturedNormals::PayloadDrawn = true;
		return SUCCEEDED(hr);
	}

	inline void FillRemaining(IDirect3DDevice9* d, IDirect3DSurface9* sceneSurf, bool allowSceneAlphaAo) {
		DispatchFill(d, sceneSurf, nullptr, false, allowSceneAlphaAo, false, true);
	}

	inline void RefreshViewModel(IDirect3DDevice9* d, IDirect3DSurface9* sceneSurf, IDirect3DBaseTexture9* vmDepthTex, bool reversedZ, bool allowSceneAlphaAo) {
		if (!vmDepthTex) {
			FillRemaining(d, sceneSurf, allowSceneAlphaAo);
			return;
		}
		DispatchFill(d, sceneSurf, vmDepthTex, false, allowSceneAlphaAo, true, reversedZ);
	}

	inline void SyncWetness(IDirect3DDevice9* d, IDirect3DBaseTexture9* wetFilmTex) {
		if (!CapturedNormals::PayloadDrawn || !wetFilmTex) return;
		DispatchFill(d, nullptr, wetFilmTex, true, false, false, true);
	}
#endif

} // namespace MaterialPayload
