#include "Exposure.h"
#include "../../core/DxvkCompute.h"	// UNOFFICIAL 2026-10-23 (NVR DXVK)
#include "../../core/MixCheck.h"
#include "../../core/RenderRect.h"
#include <algorithm>

void ExposureEffect::UpdateConstants() {
	TheShaderManager->avglumaRequired = true; // the screen average must be computed this frame

	bool stale = TheSettingManager->SettingsChanged || TheShaderManager->GameState.isDayTimeChanged;
	if (!stale) return;

	const ExposureSettingsStruct& s = Settings;
	ShaderManager* sm = TheShaderManager;
	Constants.Data.x = sm->GetTransitionValue(s.Main.MinBrightness, s.Night.MinBrightness, s.Interiors.MinBrightness);
	Constants.Data.y = sm->GetTransitionValue(s.Main.MaxBrightness, s.Night.MaxBrightness, s.Interiors.MaxBrightness);
	Constants.Data.z = sm->GetTransitionValue(s.Main.DarkAdaptSpeed, s.Night.DarkAdaptSpeed, s.Interiors.DarkAdaptSpeed);
	Constants.Data.w = sm->GetTransitionValue(s.Main.LightAdaptSpeed, s.Night.LightAdaptSpeed, s.Interiors.LightAdaptSpeed);
	// UNOFFICIAL GT7 adaptation (Mode 1): its own strengths, blended by the time of day like the values above.
	Constants.GT7.x = sm->GetTransitionValue(s.Main.GT7AutoExposure, s.Night.GT7AutoExposure, s.Interiors.GT7AutoExposure);
	Constants.GT7.y = sm->GetTransitionValue(s.Main.GT7WhiteBalance, s.Night.GT7WhiteBalance, s.Interiors.GT7WhiteBalance);
	Constants.GT7.z = sm->GetTransitionValue(s.Main.GT7WeatherLight, s.Night.GT7WeatherLight, s.Interiors.GT7WeatherLight);
	Constants.GT7.w = (float)s.Mode;
	Constants.Floor = D3DXVECTOR4(sm->GetTransitionValue(s.Main.MinMeteredLuma, s.Night.MinMeteredLuma, s.Interiors.MinMeteredLuma), 0.0f, 0.0f, 0.0f);
}

// Fills one brightness group from its settings section.
static void ReadExposureGroup(const char* section, ExposureEffect::ValuesStruct& out) {
	SettingManager* cfg = TheSettingManager;
	out.MinBrightness = cfg->GetSettingF(section, "MinBrightness");
	out.MaxBrightness = cfg->GetSettingF(section, "MaxBrightness");
	out.DarkAdaptSpeed = cfg->GetSettingF(section, "DarkAdaptSpeed");
	out.LightAdaptSpeed = cfg->GetSettingF(section, "LightAdaptSpeed");
	{
		SettingManager::Configuration::ConfigNode node;
		out.MinMeteredLuma = cfg->Config.FillNode(&node, section, "MinMeteredLuma") ? std::clamp(node.FloatValue, 0.0f, 0.5f) : 0.0f;
	}
	out.GT7AutoExposure = std::clamp(cfg->GetSettingF(section, "AdaptExposure"), 0.0f, 1.0f);	// UNOFFICIAL GT7 adaptation (Mode 1)
	out.GT7WhiteBalance = std::clamp(cfg->GetSettingF(section, "AdaptWhiteBalance"), 0.0f, 1.0f);
	out.GT7WeatherLight = std::clamp(cfg->GetSettingF(section, "AdaptWeatherLight"), 0.0f, 1.0f);
}

void ExposureEffect::UpdateSettings(){
	ReadExposureGroup("Shaders.Exposure.Main", Settings.Main);
	ReadExposureGroup("Shaders.Exposure.Night", Settings.Night);
	ReadExposureGroup("Shaders.Exposure.Interiors", Settings.Interiors);

	// UNOFFICIAL 2026-10-26: histogram trimming (both percentages are capped at 90)
	const char* main = "Shaders.Exposure.Main";
	Settings.Histogram = TheSettingManager->GetSettingI(main, "Histogram") != 0;
	Settings.HistogramLowPercent = std::clamp(TheSettingManager->GetSettingF(main, "HistogramLowPercent"), 0.0f, 90.0f);
	Settings.HistogramHighPercent = std::clamp(TheSettingManager->GetSettingF(main, "HistogramHighPercent"), 0.0f, 90.0f);
	Settings.Mode = std::clamp(TheSettingManager->GetSettingI(main, "Mode"), 0, 1);	// UNOFFICIAL GT7 adaptation
}

void ExposureEffect::RegisterConstants() {
	TheShaderManager->RegisterConstant("TESR_ExposureData", &Constants.Data);
	TheShaderManager->RegisterConstant("TESR_GT7AdaptData", &Constants.GT7);	// UNOFFICIAL GT7 adaptation (Effects/Includes/GT7Adaptation.hlsl)
	TheShaderManager->RegisterConstant("TESR_ExposureFloor", &Constants.Floor);
}

// UNOFFICIAL 2026-11-15 fpnative-fix (Exposure.h): the same tests EffectRecord::Render makes before it draws.
void ExposureEffect::Render(IDirect3DDevice9* Device, IDirect3DSurface9* Target, IDirect3DSurface9* Rendered, UINT techniqueIndex, bool ClearTarget, IDirect3DSurface9* Source) {
	if (Enabled && Effect && ShouldRender()) DrawnFrame = TheFrameRateManager->FrameNumber;
	EffectRecord::Render(Device, Target, Rendered, techniqueIndex, ClearTarget, Source);
}

// UNOFFICIAL 2026-10-23 (NVR DXVK): Exposure.frag / ExposureCompute.comp.
bool ExposureEffect::ExtRender(IDirect3DDevice9* Device, IDirect3DSurface9* RenderTarget, IDirect3DSurface9* RenderedSurface, UINT techniqueIndex, bool ClearRenderTarget, IDirect3DSurface9* SourceBuffer) {
	if (techniqueIndex != 0) return false;	// (technique 1, the GT7 adaptation, has no Vulkan port: it draws its D3D9 pass)
	if (!compFailed && DxvkCompute::PassesOnRect()) {
		FrameChain& chain = TheShaderManager->Chain;
		const bool inChain = chain.Owns(RenderTarget, RenderedSurface);
		IDirect3DBaseTexture9* avgLuma = TheShaderManager->Effects.AvgLuma ? TheShaderManager->Effects.AvgLuma->Textures.AvgLumaTexture : nullptr;
		if (inChain && avgLuma) {
			const bool inPlace = (TheTextureManager->RenderedSurface == RenderTarget);
			IDirect3DSurface9* dstSurf = inPlace ? TheTextureManager->RenderedSurface : chain.Output();
			D3DSURFACE_DESC dstDesc = {};
			if (dstSurf && SUCCEEDED(dstSurf->GetDesc(&dstDesc)) &&
				dstDesc.Format == D3DFMT_A16B16G16R16F && dstDesc.MultiSampleType == D3DMULTISAMPLE_NONE) {
				if (!compTried) {
					compTried = true;
					static const NVR_EXT_BINDING_DESC kBindings[] = {
						{ 1, 0, NVR_EXT_BIND_SAMPLED_IMAGE, 0, NVR_EXT_VIEW_2D, FALSE, 0 },
						{ 1, 1, NVR_EXT_BIND_SAMPLED_IMAGE, 1, NVR_EXT_VIEW_2D, FALSE, 0 },
						{ 1, 2, NVR_EXT_BIND_STORAGE_IMAGE, 2, NVR_EXT_VIEW_2D, FALSE, 0 },
					};
					compPipe = DxvkCompute::CreatePipeline("ExposureCompute", kBindings, _countof(kBindings), 32, false);
					if (!compPipe) compFailed = true;
				}
				if (!compFailed && !compDummySurf) {
					if (FAILED(Device->CreateTexture(1, 1, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &compDummyTex, NULL)) ||
						FAILED(compDummyTex->GetSurfaceLevel(0, &compDummySurf))) {
						compFailed = true;
					}
				}
				if (!compFailed && compPipe && compDummySurf) {
					const UINT aw = RenderRect::Active() ? RenderRect::Width(dstDesc.Width) : dstDesc.Width;
					const UINT ah = RenderRect::Active() ? RenderRect::Height(dstDesc.Height) : dstDesc.Height;
					struct CompPush {
						D3DXVECTOR4 exposureData;
						INT32 activeW, activeH;
						UINT32 inPlace;
						float minMeteredLuma;
					} push = { Constants.Data, (INT32)aw, (INT32)ah, inPlace ? 1u : 0u, Constants.Floor.x };
					static_assert(sizeof(CompPush) == 32, "ExposureCompute push mismatch");
					NVR_EXT_RESOURCE_BINDING bindings[] = {
						{ 0, NVR_EXT_BIND_SAMPLED_IMAGE, inPlace ? avgLuma : TheTextureManager->RenderedTexture, 0, 0, 0, FALSE },
						{ 1, NVR_EXT_BIND_SAMPLED_IMAGE, avgLuma, 0, 0, 0, FALSE },
						{ 2, NVR_EXT_BIND_STORAGE_IMAGE, dstSurf, 0, 0, 0, FALSE },
					};
					NVR_EXT_DISPATCH_DESC d = {};
					d.pPipeline = compPipe;
					d.BindingCount = _countof(bindings);
					d.pBindings = bindings;
					d.pPushData = &push;
					d.PushDataSize = sizeof(push);
					d.GroupsX = (aw + 7u) / 8u;
					d.GroupsY = (ah + 7u) / 8u;
					d.GroupsZ = 1u;

					MixCheck::SetPass(Name);
					DxvkCompute::PreLoad(bindings, _countof(bindings));
					Device->SetRenderTarget(0, compDummySurf);
					const HRESULT hr = DxvkCompute::Extension()->Dispatch(&d);
					Device->SetRenderTarget(0, RenderTarget);
					if (SUCCEEDED(hr)) {
						if (!inPlace) chain.Commit();
						MixCheck::NoteWrite(dstSurf, MixCheck::kVulkan);
						static bool sLogged = false;
						if (!sLogged) {
							sLogged = true;
							Logger::Log("UNOFFICIAL Exposure: runs as chain-aware Vulkan compute (in-place / direct-to-GameTarget).");
						}
						return true;
					}
					compFailed = true;
				}
			}
		}
	}
	struct Push { D3DXVECTOR4 exposureData; UInt32 samplerIndex; float minMeteredLuma; UInt32 pad[2]; } push = {};
	push.exposureData = Constants.Data;
	push.minMeteredLuma = Constants.Floor.x;
	IDirect3DBaseTexture9* textures[] = { TheTextureManager->RenderedTexture, TheShaderManager->Effects.AvgLuma ? TheShaderManager->Effects.AvgLuma->Textures.AvgLumaTexture : nullptr };
	return ExtTexturePass(Device, RenderTarget, RenderedSurface, SourceBuffer, extPass, "Exposure", textures, _countof(textures), &push, sizeof(push), 16);
}
