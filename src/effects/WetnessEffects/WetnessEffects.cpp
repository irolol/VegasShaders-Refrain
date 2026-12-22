#include <algorithm>

#include "WetnessEffects.h"
#include "../../core/ShaderFallback.h"	// UNOFFICIAL 2026-11-12 ShaderFallback (Wetness Effects left out of the shaders)
#include "../../core/RainState.h"	// UNOFFICIAL 2026-11-21 the one rain clock
#include "../../core/FrameClock.h"	// TunedClockRate

void WetnessEffectsShaders::RegisterConstants() {
	TheShaderManager->RegisterConstant("TESR_WetnessData", &Constants.Data);
	TheShaderManager->RegisterConstant("TESR_WetnessParams", &Constants.Params);
	TheShaderManager->RegisterConstant("TESR_WetnessParams2", &Constants.Params2);
	TheShaderManager->RegisterConstant("TESR_WetnessDrops", &Constants.Drops);
	TheShaderManager->RegisterConstant("TESR_WetnessRipple", &Constants.Ripple);
	TheShaderManager->RegisterConstant("TESR_WetnessCamera", &Constants.Camera);
	TheShaderManager->RegisterConstant("TESR_WetnessFlags", &Constants.Flags);
	TheShaderManager->RegisterConstant("TESR_WetnessSun", &Constants.Sun);
	TheShaderManager->RegisterConstant("TESR_WetnessHeight", &Constants.Height);
}

void WetnessEffectsShaders::UpdateSettings() {
	const char* main = "Shaders.WetnessEffects.Main";
	const char* drops = "Shaders.WetnessEffects.Raindrops";
	const char* debug = "Shaders.WetnessEffects.Debug";

	Settings.MaxRainWetness = std::clamp(TheSettingManager->GetSettingF(main, "MaxRainWetness"), 0.0f, 2.5f);
	Settings.MaxPuddleWetness = std::clamp(TheSettingManager->GetSettingF(main, "MaxPuddleWetness"), 0.0f, 6.0f);
	Settings.PuddleRadius = std::clamp(TheSettingManager->GetSettingF(main, "PuddleRadius"), 0.1f, 3.0f);
	Settings.PuddleMaxAngle = std::clamp(TheSettingManager->GetSettingF(main, "PuddleMaxAngle"), 0.6f, 1.0f);
	Settings.PuddleMinWetness = std::clamp(TheSettingManager->GetSettingF(main, "PuddleMinWetness"), 0.0f, 1.0f);
	Settings.MinRainWetness = std::clamp(TheSettingManager->GetSettingF(main, "MinRainWetness"), 0.0f, 0.9f);
	Settings.WeatherTransitionSpeed = std::clamp(TheSettingManager->GetSettingF(main, "WeatherTransitionSpeed"), 0.2f, 8.0f);
	Settings.HeightAwareness = std::clamp(TheSettingManager->GetSettingF(main, "HeightAwareness"), 0.0f, 1.0f);
	Settings.CreviceFill = std::clamp(TheSettingManager->GetSettingF(main, "CreviceFill"), 0.0f, 1.0f);
	Settings.NormalAwareness = std::clamp(TheSettingManager->GetSettingF(main, "NormalAwareness"), 0.0f, 1.0f);

	Settings.EnableRaindropFx = TheSettingManager->GetSettingI(drops, "EnableRaindropFx") != 0;
	Settings.EnableRipples = TheSettingManager->GetSettingI(drops, "EnableRipples") != 0;
	Settings.RaindropFxRange = std::clamp(TheSettingManager->GetSettingF(drops, "RaindropFxRange"), 0.0f, 4096.0f);
	Settings.RaindropGridSize = std::clamp(TheSettingManager->GetSettingF(drops, "RaindropGridSize"), 1.0f, 32.0f);
	Settings.RaindropInterval = std::clamp(TheSettingManager->GetSettingF(drops, "RaindropInterval"), 0.1f, 4.0f);
	Settings.RaindropChance = std::clamp(TheSettingManager->GetSettingF(drops, "RaindropChance"), 0.0f, 1.0f);
	Settings.RippleStrength = std::clamp(TheSettingManager->GetSettingF(drops, "RippleStrength"), 0.0f, 3.0f);
	Settings.RippleRadius = std::clamp(TheSettingManager->GetSettingF(drops, "RippleRadius"), 0.1f, 2.0f);
	Settings.RippleBreadth = std::clamp(TheSettingManager->GetSettingF(drops, "RippleBreadth"), 0.05f, 1.0f);
	Settings.RippleLifetime = std::clamp(TheSettingManager->GetSettingF(drops, "RippleLifetime"), 0.05f, 4.0f);

	Settings.WetnessOverride = TheSettingManager->GetSettingF(debug, "WetnessOverride");
	Settings.PuddleOverride = TheSettingManager->GetSettingF(debug, "PuddleOverride");
	Settings.RainOverride = TheSettingManager->GetSettingF(debug, "RainOverride");
	Settings.ShowCover = TheSettingManager->GetSettingI(debug, "ShowCover") != 0;
	SettingsRead = true;
}

static float LinearStep(float edge0, float edge1, float x) {
	return std::clamp((x - edge0) / max(edge1 - edge0, 1e-4f), 0.0f, 1.0f);
}

static bool IsRainy(TESWeather* weather) {
	return weather && weather->GetWeatherType() == TESWeather::WeatherType::kType_Rainy;
}

// UNOFFICIAL 2026-11-21 the one rain clock (core/RainState.h, which calls this once a rendered frame whether or not the collection is
// on: the Rain setting groups, skin, the heat haze, the drops and the water's rings follow it). Before, WetWorld kept a second clock with
// its own timing; this one was eased here only while the collection was on (twice a frame: UpdateConstants runs twice; kept at that speed).
void WetnessEffectsShaders::TickWeather() {
	if (!SettingsRead) return;	// (the first frame's settings pass comes first in ShaderManager::UpdateConstants)
	// (review 2026-11-21) Once a frame now, so at TunedClockRate (core/FrameClock.h): the drying, the drops' interval and the ripples were tuned
	// by eye (the owner's RaindropChance, Ripples) while this ran twice a frame; this keeps exactly that speed.
	float elapsed = std::clamp((float)TheFrameRateManager->ElapsedTime, 0.0f, 0.25f) * (float)TunedClockRate;
	bool exterior = TheShaderManager->GameState.isExterior;
	Sky* WorldSky = Tes ? Tes->sky : nullptr;

	// How rainy the weather is, as CS reads it: the current weather fading in over the transition, the
	// last one fading out. Wetness follows the rain in; puddles grow as its square and outlast it,
	// holding while the old rainy weather fades. Interiors keep the state they were entered with.
	if (exterior && WorldSky) {
		TESWeather* current = WorldSky->firstWeather;
		TESWeather* last = WorldSky->secondWeather;
		float pct = std::clamp(WorldSky->weatherPercent, 0.0f, 1.0f);

		float raining = 0.0f, wetness = 0.0f, puddles = 0.0f;
		if (IsRainy(current)) {
			float w = LinearStep(0.25f, 1.0f, pct);
			raining += w;
			wetness += w;
			puddles += w * w;
		}
		if (IsRainy(last) && last != current) {
			raining += 1.0f - LinearStep(0.0f, 0.75f, pct);
			float w = 1.0f - LinearStep(0.5f, 1.0f, pct);
			wetness += w;
			puddles += powf(max(w, 1.0f - pct), 0.25f);
		}
		raining = min(raining, 1.0f);
		wetness = min(wetness, 1.0f);
		puddles = min(puddles, 1.0f);
		// The test aids act on this clock too, as they did on WetWorld's (ShaderManager::UpdateConstants sets the game state):
		// [Shaders.Snow.Main] ForceSnow, no rain; [Shaders.Precipitations.Main] ForceRain, full rain.
		if (RainState::ForcedSnow()) raining = wetness = puddles = 0.0f;
		else if (RainState::ForcedRain()) raining = wetness = puddles = 1.0f;

		if (Settings.WetnessOverride >= 0.0f) wetness = Settings.WetnessOverride;
		if (Settings.PuddleOverride >= 0.0f) puddles = Settings.PuddleOverride;
		if (Settings.RainOverride >= 0.0f) raining = Settings.RainOverride;

		// Eased: WeatherTransitionSpeed 3 takes about 20 s to soak or dry; puddles dry three times slower.
		float rate = Settings.WeatherTransitionSpeed / 60.0f * elapsed;
		auto approach = [](float value, float target, float step) {
			return value < target ? min(target, value + step) : max(target, value - step);
		};
		Wetness = approach(Wetness, wetness, rate);
		PuddleWetness = approach(PuddleWetness, puddles, puddles > PuddleWetness ? rate : rate / 3.0f);
		Raining = approach(Raining, raining, rate * 4.0f);
		if (Settings.WetnessOverride >= 0.0f) Wetness = wetness;
		if (Settings.PuddleOverride >= 0.0f) PuddleWetness = puddles;
		if (Settings.RainOverride >= 0.0f) Raining = raining;
	}

	RainTime += elapsed;
	if (RainTime > 3600.0) RainTime -= 3600.0;   // keeps the drop hashes precise; one jump an hour

	// (also what the water shaders' rain rings read, z, whether or not the collection is on)
	Constants.Data = D3DXVECTOR4(Wetness, PuddleWetness, exterior ? Raining : 0.0f, (float)RainTime);	// (2026-12-09 audit) no rain rings on water indoors
}

void WetnessEffectsShaders::UpdateConstants() {
	RainState::Tick();	// this frame's clock (it may have run already this frame)
	// UNOFFICIAL 2026-11-12 ShaderFallback (core/ShaderFallback.h): the ground shaders had to be built without Wetness Effects (with it
	// they are too long for the driver on native Direct3D 9). Ground without it next to objects with it would be dry land under wet
	// rocks, so it is off for the session on every surface: the flag the shaders test goes to 0 (the ones still built with it skip it)
	// and the wetness reflections stand down (they read Enabled). 2026-11-21 (WetWorld removed, owner's choice): nothing draws the wet
	// ground in its place; the clock (TickWeather) still drives the drops, the water's rings and the Rain setting groups. Held every
	// time the menu switches it back on. This function is only called while Enabled, so the constants are zeroed here, once per switch.
	if (ShaderFallback::Dropped(ShaderFallback::Wetness, ShaderFallback::Land)) {
		static bool said = false;
		if (!said) {
			said = true;
			Logger::Log("[WARNING] ShaderFallback: Wetness Effects is off for this session (left out of the shaders so the ground shaders load on native Direct3D 9): "
				"no wet ground or puddles in the rain. Run the game with DXVK for rain wetness (it has no shader length limit).");
		}
		Enabled = false;
		Constants.Flags = D3DXVECTOR4(0.0f, 0.0f, 0.0f, 0.0f);
		Constants.Sun.w = 0.0f;	// (the ShowCover debug view)
		return;
	}
	bool exterior = TheShaderManager->GameState.isExterior;
	Sky* WorldSky = Tes ? Tes->sky : nullptr;
	bool on = Enabled && exterior && WorldSky;

	// No shore wetness (removed): the game lists water planes only some of the time, and its heights are no
	// guide to where the water is, so the ground near it went wet and dark, on and off with the view.
	// 2026-11-08 Puddles: standing water (or its debug view) keeps the layer on after the rain (effects/Puddles; last frame's level).
	PuddlesShaders* puddles = TheShaderManager->Shaders.Puddles;
	bool active = on && (Wetness > 0.0f || PuddleWetness > 0.0f || Raining > 0.0f || (puddles && puddles->Active()));

	Constants.Params = D3DXVECTOR4(Settings.MaxRainWetness, Settings.MaxPuddleWetness, Settings.MinRainWetness, Settings.PuddleRadius);
	Constants.Params2 = D3DXVECTOR4(Settings.PuddleMaxAngle, Settings.PuddleMinWetness, 0.0f, 0.0f);
	Constants.Drops = D3DXVECTOR4(1.0f / Settings.RaindropGridSize, 1.0f / Settings.RaindropInterval,
		Settings.RaindropChance * Raining * Raining, Settings.RaindropInterval / Settings.RippleLifetime);
	Constants.Ripple = D3DXVECTOR4(Settings.RippleStrength, Settings.RippleRadius, Settings.RippleBreadth, Settings.EnableRaindropFx ? Settings.RaindropFxRange : 0.0f);

	Constants.Camera = D3DXVECTOR4(TheRenderManager->CameraPosition.x, TheRenderManager->CameraPosition.y, TheRenderManager->CameraPosition.z, 0.0f);

	// Rain occlusion: NVR's top-down ortho depth map, asked for while anything is wet.
	float orthoTexel = 0.0f;
	ShadowsExteriorEffect* shadows = TheShaderManager->Effects.ShadowsExteriors;
	if (active && shadows) {
		TheShaderManager->orthoRequired = true;
		orthoTexel = shadows->ShadowMaps[ShadowsExteriorEffect::MapOrtho].ShadowMapInverseResolution;
	}

	Constants.Flags = D3DXVECTOR4(active ? 1.0f : 0.0f,
		0.0f,
		Settings.EnableRaindropFx && Settings.EnableRipples ? 1.0f : 0.0f,
		orthoTexel);
	Constants.Height = D3DXVECTOR4(Settings.HeightAwareness, Settings.CreviceFill, Settings.NormalAwareness, 0.0f);
	Constants.Sun = TheShaderManager->ShaderConst.SunDir;
	Constants.Sun.w = Settings.ShowCover && exterior ? 1.0f : 0.0f;

	// The debug view needs the ortho map even when nothing is wet.
	if (Settings.ShowCover && exterior && shadows && Enabled) {
		TheShaderManager->orthoRequired = true;
		Constants.Flags.w = shadows->ShadowMaps[ShadowsExteriorEffect::MapOrtho].ShadowMapInverseResolution;
	}
}
