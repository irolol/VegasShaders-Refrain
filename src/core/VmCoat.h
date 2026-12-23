#pragma once
#include <d3d9.h>
#include <d3dx9.h>
#include <cstring>

// Multi-layer weapon & armor finish capture (<stem>_coat.dds sidecars loaded by RmaosDraw).
// When an opaque depth-writing draw (world 3rd-person or viewmodel 1st-person) has a loaded _coat.dds,
// DIPHook re-issues the draw at ZFUNC = EQUAL into CoatTex (R=clearcoat, G=flakeCov, B=pearlescence, A=flakeSharpness)
// and FlakeTex (RG=Jacobian tangent perturbation vector * tiltMag, B=captured camera distance from CapNormMap, A=seed).
namespace VmCoat {

	inline IDirect3DTexture9* CurrentCoatTex = nullptr;
	inline IDirect3DTexture9* CoatTex = nullptr;
	inline IDirect3DSurface9* CoatSurf = nullptr;
	inline IDirect3DTexture9* FlakeTex = nullptr;
	inline IDirect3DSurface9* FlakeSurf = nullptr;
	inline IDirect3DPixelShader9* WritePS = nullptr;
	inline IDirect3DStateBlock9* RestoreSB = nullptr;
	inline IDirect3DStateBlock9* ApplySB = nullptr;
	inline UINT TexW = 0, TexH = 0;
	inline bool WorldDrawn = false, VmDrawn = false, ClearedThisFrame = false, Failed = false, LoggedOnce = false;
	inline UInt32 ValidFrame = 0xFFFFFFFFu;

	inline void BeginWorldSpan(UInt32 frame) {
		WorldDrawn = false;
		VmDrawn = false;
		ClearedThisFrame = false;
		ValidFrame = frame;
	}

	inline void BeginViewModelSpan(UInt32 frame) {
		VmDrawn = false;
		if (ValidFrame != frame) {
			WorldDrawn = false;
			ClearedThisFrame = false;
			ValidFrame = frame;
		}
	}

	inline bool HasWorldData(UINT w, UINT h) {
		return !Failed && WorldDrawn && CoatTex && FlakeTex && TexW == w && TexH == h;
	}

	inline bool HasVmData(UINT w, UINT h) {
		return !Failed && VmDrawn && CoatTex && FlakeTex && TexW == w && TexH == h;
	}

	inline bool HasAnyData(UINT w, UINT h) {
		return !Failed && (WorldDrawn || VmDrawn) && CoatTex && FlakeTex && TexW == w && TexH == h;
	}

	inline void ReleaseTargets() {
		if (CoatSurf) { CoatSurf->Release(); CoatSurf = nullptr; }
		if (CoatTex) { CoatTex->Release(); CoatTex = nullptr; }
		if (FlakeSurf) { FlakeSurf->Release(); FlakeSurf = nullptr; }
		if (FlakeTex) { FlakeTex->Release(); FlakeTex = nullptr; }
		TexW = TexH = 0;
	}

	inline void Release() {
		ReleaseTargets();
		if (ApplySB) { ApplySB->Release(); ApplySB = nullptr; }
		if (RestoreSB) { RestoreSB->Release(); RestoreSB = nullptr; }
		if (WritePS) { WritePS->Release(); WritePS = nullptr; }
		WorldDrawn = false;
		VmDrawn = false;
		ClearedThisFrame = false;
	}

	inline bool Ensure(IDirect3DDevice9* d, UINT w, UINT h) {
		if (Failed || !d || !w || !h) return false;
		if (!WritePS) {
			static const char* kPS =
				"sampler2D CoatMap : register(s0);\n"
				"sampler2D CapNormMap : register(s1);\n"
				"float4 Params : register(c0);\n"
				"float4 InvSize : register(c1);\n"
				"struct PS_OUT { float4 coat : COLOR0; float4 flake : COLOR1; };\n"
				"float2 Hash22(float2 p) {\n"
				"    float3 p3 = frac(float3(p.xyx) * float3(0.1031f, 0.1030f, 0.0973f));\n"
				"    p3 += dot(p3, p3.yzx + 33.33f);\n"
				"    return frac((p3.xx + p3.yz) * p3.zy);\n"
				"}\n"
				"PS_OUT main(float2 uv : TEXCOORD0, float2 vpos : VPOS) {\n"
				"    PS_OUT o;\n"
				"    float4 c = tex2D(CoatMap, uv);\n"
				"    float2 duvdx = ddx(uv);\n"
				"    float2 duvdy = ddy(uv);\n"
				"    float uvPix = max(length(duvdx), length(duvdy));\n"
				"    float2 p1 = uv * Params.x;\n"
				"    float2 ip1 = floor(p1), fp1 = frac(p1);\n"
				"    float bestD = 8.0f;\n"
				"    float2 bestId = ip1, bestRnd = 0.5f;\n"
				"    [unroll] for (int dy = -1; dy <= 1; dy++) {\n"
				"        [unroll] for (int dx = -1; dx <= 1; dx++) {\n"
				"            float2 nb = float2((float)dx, (float)dy);\n"
				"            float2 id = ip1 + nb;\n"
				"            float2 rnd = Hash22(id);\n"
				"            float2 diff = nb + (0.14f + 0.72f * rnd) - fp1;\n"
				"            float d2 = dot(diff, diff);\n"
				"            if (d2 < bestD) { bestD = d2; bestId = id; bestRnd = rnd; }\n"
				"        }\n"
				"    }\n"
				"    float2 h1 = Hash22(bestId + float2(17.3f, 53.7f));\n"
				"    float ang1 = h1.x * 6.2831853f;\n"
				"    float rad1 = pow(max(h1.y, 1.0e-4f), 0.65f);\n"
				"    float shape1 = smoothstep(0.32f, 0.15f, bestD);\n"
				"    float active1 = step(0.28f, bestRnd.y);\n"
				"    float aa1 = 1.0f - smoothstep(0.85f, 2.20f, uvPix * Params.x);\n"
				"    float2 tilt1 = float2(cos(ang1), sin(ang1)) * rad1;\n"
				"    float2 id2 = floor(uv * Params.y);\n"
				"    float2 h2 = Hash22(id2 + float2(91.1f, 29.4f));\n"
				"    float ang2 = h2.x * 6.2831853f;\n"
				"    float rad2 = sqrt(h2.y);\n"
				"    float active2 = step(0.42f, h2.y);\n"
				"    float aa2 = 1.0f - smoothstep(0.75f, 2.00f, uvPix * Params.y);\n"
				"    float2 tilt2 = float2(cos(ang2), sin(ang2)) * (rad2 * 0.85f);\n"
				"    bool use1 = (shape1 * active1 * aa1) > 0.25f;\n"
				"    float2 tiltUV = use1 ? tilt1 : tilt2;\n"
				"    float tiltLen = length(tiltUV);\n"
				"    float flakeCov = use1 ? (shape1 * aa1) : (active2 * aa2 * 0.72f);\n"
				"    float det = duvdx.x * duvdy.y - duvdy.x * duvdx.y;\n"
				"    float invDet = abs(det) > 1.0e-12f ? (1.0f / det) : 0.0f;\n"
				"    float2 w = float2(duvdy.y * tiltUV.x - duvdy.x * tiltUV.y,\n"
				"                     -duvdx.y * tiltUV.x + duvdx.x * tiltUV.y) * invDet;\n"
				"    float wLen = length(w);\n"
				"    float2 wDir = wLen > 1.0e-6f ? (w / wLen) : float2(0.0f, 0.0f);\n"
				"    float tiltMag = saturate(tiltLen) * Params.z * (c.g > 0.002f && flakeCov > 0.02f ? 1.0f : 0.0f);\n"
				"    float seed = use1 ? bestRnd.x : h2.x;\n"
				"    float coatDist = InvSize.z > 0.5f ? tex2D(CapNormMap, (vpos + 0.5f) * InvSize.xy).b : 0.0f;\n"
				"    o.coat = float4(saturate(c.r), saturate(c.g * flakeCov), saturate(c.b), saturate(c.a));\n"
				"    o.flake = float4(wDir * tiltMag, coatDist, seed);\n"
				"    return o;\n"
				"}\n";
			ID3DXBuffer* code = nullptr;
			ID3DXBuffer* errors = nullptr;
			if (FAILED(D3DXCompileShader(kPS, (UINT)std::strlen(kPS), NULL, NULL, "main", "ps_3_0", 0, &code, &errors, NULL)) || !code ||
				FAILED(d->CreatePixelShader((const DWORD*)code->GetBufferPointer(), &WritePS))) {
				Logger::Log("[ERROR] VmCoat: pixel shader failed to compile (%s)", errors ? (const char*)errors->GetBufferPointer() : "?");
				Failed = true;
			}
			if (errors) errors->Release();
			if (code) code->Release();
			if (Failed) return false;
		}
		if (TexW != w || TexH != h || !CoatTex || !CoatSurf || !FlakeTex || !FlakeSurf) {
			ReleaseTargets();
			if (FAILED(d->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &CoatTex, NULL)) || !CoatTex ||
				FAILED(CoatTex->GetSurfaceLevel(0, &CoatSurf)) || !CoatSurf ||
				FAILED(d->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &FlakeTex, NULL)) || !FlakeTex ||
				FAILED(FlakeTex->GetSurfaceLevel(0, &FlakeSurf)) || !FlakeSurf) {
				Logger::Log("[ERROR] VmCoat: failed to allocate %ux%u coat/flake targets", w, h);
				ReleaseTargets();
				Failed = true;
				return false;
			}
			TexW = w;
			TexH = h;
		}
		return true;
	}

	template <typename DrawFn>
	inline void CaptureDraw(IDirect3DDevice9* d, IDirect3DTexture9* capNormTex, bool isVm, DrawFn&& drawFn) {
		if (Failed || !CurrentCoatTex || !d) return;
		DWORD zWrite = 0, blend = 0, colorWrite = 0, zEnable = 0;
		d->GetRenderState(D3DRS_ZWRITEENABLE, &zWrite);
		d->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
		d->GetRenderState(D3DRS_COLORWRITEENABLE, &colorWrite);
		d->GetRenderState(D3DRS_ZENABLE, &zEnable);
		if (!zWrite || blend || !(colorWrite & 7) || zEnable == D3DZB_FALSE) return;

		IDirect3DSurface9* rt0 = nullptr;
		if (FAILED(d->GetRenderTarget(0, &rt0)) || !rt0) return;
		D3DSURFACE_DESC t = {};
		const bool okDesc = SUCCEEDED(rt0->GetDesc(&t));
		if (!okDesc || t.MultiSampleType != D3DMULTISAMPLE_NONE || !Ensure(d, t.Width, t.Height)) {
			rt0->Release();
			return;
		}

		if (!ClearedThisFrame) {
			d->ColorFill(CoatSurf, NULL, D3DCOLOR_ARGB(0, 0, 0, 0));
			d->ColorFill(FlakeSurf, NULL, D3DCOLOR_ARGB(0, 0, 0, 0));
			ClearedThisFrame = true;
		}

		IDirect3DSurface9* savedRt[4] = { rt0, nullptr, nullptr, nullptr };
		for (DWORD i = 1; i < 4; i++) d->GetRenderTarget(i, &savedRt[i]);
		D3DVIEWPORT9 vp = {};
		d->GetViewport(&vp);

		IDirect3DBaseTexture9* savedTex0 = nullptr;
		IDirect3DBaseTexture9* savedTex1 = nullptr;
		d->GetTexture(0, &savedTex0);
		d->GetTexture(1, &savedTex1);

		if (!RestoreSB) {
			if (SUCCEEDED(d->BeginStateBlock())) {
				d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
				d->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
				d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
				d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
				d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
				d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
				d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
				d->SetRenderState(D3DRS_COLORWRITEENABLE1, 0xF);
				d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
				for (DWORD s = 0; s < 2; s++) {
					d->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
					d->SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
					d->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
					d->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
					d->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
					d->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
				}
				d->SetPixelShader(nullptr);
				const float dummy8[8] = {};
				d->SetPixelShaderConstantF(0, dummy8, 2);
				if (FAILED(d->EndStateBlock(&RestoreSB))) RestoreSB = nullptr;
			}
		}
		if (!ApplySB) {
			if (SUCCEEDED(d->BeginStateBlock())) {
				d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
				d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
				d->SetRenderState(D3DRS_ZFUNC, D3DCMP_EQUAL);
				d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
				d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
				d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
				d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
				d->SetRenderState(D3DRS_COLORWRITEENABLE1, 0xF);
				d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
				d->SetPixelShader(WritePS);
				d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
				d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
				d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
				d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
				d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
				d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
				d->SetSamplerState(1, D3DSAMP_MINFILTER, D3DTEXF_POINT);
				d->SetSamplerState(1, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
				d->SetSamplerState(1, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
				d->SetSamplerState(1, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
				d->SetSamplerState(1, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
				d->SetSamplerState(1, D3DSAMP_SRGBTEXTURE, FALSE);
				if (FAILED(d->EndStateBlock(&ApplySB))) ApplySB = nullptr;
			}
		}
		if (!RestoreSB || !ApplySB) {
			if (savedTex0) savedTex0->Release();
			if (savedTex1) savedTex1->Release();
			for (DWORD i = 0; i < 4; i++) {
				if (savedRt[i]) savedRt[i]->Release();
			}
			return;
		}
		RestoreSB->Capture();

		d->SetRenderTarget(0, CoatSurf);
		d->SetRenderTarget(1, FlakeSurf);
		d->SetRenderTarget(2, nullptr);
		d->SetRenderTarget(3, nullptr);
		d->SetViewport(&vp);

		ApplySB->Apply();
		d->SetTexture(0, CurrentCoatTex);
		const bool useCapNorm = !isVm && capNormTex != nullptr;
		d->SetTexture(1, useCapNorm ? capNormTex : nullptr);

		const float params[8] = {
			520.0f, 1150.0f, 0.90f, 0.0f,
			1.0f / (float)t.Width, 1.0f / (float)t.Height, useCapNorm ? 1.0f : 0.0f, 0.0f
		};
		d->SetPixelShaderConstantF(0, params, 2);

		drawFn();

		RestoreSB->Apply();
		d->SetTexture(0, savedTex0);
		if (savedTex0) savedTex0->Release();
		d->SetTexture(1, savedTex1);
		if (savedTex1) savedTex1->Release();
		for (DWORD i = 0; i < 4; i++) {
			d->SetRenderTarget(i, savedRt[i]);
			if (savedRt[i]) savedRt[i]->Release();
		}
		d->SetViewport(&vp);

		if (isVm) VmDrawn = true;
		else WorldDrawn = true;
		if (!LoggedOnce) {
			LoggedOnce = true;
			Logger::Log("UNOFFICIAL VmCoat: active (%ux%u)", TexW, TexH);
		}
	}
}
