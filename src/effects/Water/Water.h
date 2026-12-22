#pragma once

class WaterShaders : public ShaderCollection
{
public:
	WaterShaders() : ShaderCollection("Water") { ZeroMemory(&Constants, sizeof(Constants)); causticsStrength = 0.0f; };	// UNOFFICIAL 2026-12-09 (audit Q6): read before the first exterior fills them (a session begun indoors)

	struct WaterStruct {
		D3DXVECTOR4		waterCoefficients, waveParams, waterVolume, waterSettings, shorelineParams;
	};

	struct WaterConstants {
		WaterStruct		Default, Placed;
		D3DXVECTOR4		Fog, deepColor, shallowColor, LODColor;
	};
	WaterConstants		Constants;

	float	causticsStrength;

	void	UpdateConstants();
	void	RegisterConstants();
	void	UpdateSettings();
};
