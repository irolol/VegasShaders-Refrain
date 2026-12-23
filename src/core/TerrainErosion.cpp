#include "TerrainErosion.h"

namespace TerrainErosion {

	static const char* kSection = "Shaders.Terrain.Erosion";
	static D3DXVECTOR4 sData = {};	// x gully depth (0 off), y widest gully spacing (units), z gully floor darkening
	static D3DXVECTOR4 sRange = {};	// x near distance, y far distance, z near strength, w far detail
	static D3DXVECTOR4 sOuterTerrainClip = D3DXVECTOR4(0.0f, 0.0f, 0.0f, 0.0f);

	void Initialize() {
		TheShaderManager->RegisterConstant("TESR_TerrainErosionData", &sData);
		TheShaderManager->RegisterConstant("TESR_TerrainErosionRange", &sRange);
		TheShaderManager->RegisterConstant("TESR_OuterTerrainClip", &sOuterTerrainClip);
	}

	void SetOuterTerrainClip(const float rect[4]) {
		if (rect) {
			sOuterTerrainClip.x = rect[0];
			sOuterTerrainClip.y = rect[1];
			sOuterTerrainClip.z = rect[2];
			sOuterTerrainClip.w = rect[3];
		} else {
			sOuterTerrainClip = D3DXVECTOR4(0.0f, 0.0f, 0.0f, 0.0f);
		}
	}

	void Update() {
		sData.x = 0.0f;
		if (!TheSettingManager || TheSettingManager->GetSettingI(kSection, "Enabled") == 0) return;
		sData.x = std::clamp(TheSettingManager->GetSettingF(kSection, "Depth"), 0.0f, 4.0f);
		sData.y = std::clamp(TheSettingManager->GetSettingF(kSection, "Spacing"), 128.0f, 16384.0f);
		sData.z = std::clamp(TheSettingManager->GetSettingF(kSection, "GullyDarkening"), 0.0f, 1.0f);
		sRange.x = std::clamp(TheSettingManager->GetSettingF(kSection, "NearDistance"), 0.0f, 200000.0f);
		sRange.y = max(std::clamp(TheSettingManager->GetSettingF(kSection, "FarDistance"), 0.0f, 400000.0f), sRange.x + 1.0f);
		sRange.z = std::clamp(TheSettingManager->GetSettingF(kSection, "NearStrength"), 0.0f, 1.0f);
		sRange.w = std::clamp(TheSettingManager->GetSettingF(kSection, "FarDetail"), 0.0f, 1.0f);
	}
}
