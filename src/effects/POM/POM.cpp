#include "POM.h"

void POMShaders::RegisterConstants() {
	TheShaderManager->RegisterConstant("TESR_ParallaxData", &Constants.Data);
}

void POMShaders::UpdateSettings() {
	const bool pomOn = TheSettingManager->GetSettingI("Shaders.POM.Status", "Enabled") != 0;
	Constants.Data.x = pomOn ? TheSettingManager->GetSettingF("Shaders.POM.Main", "HeightMapScale") : 0.0f;
	Constants.Data.y = TheSettingManager->GetSettingF("Shaders.PBR.Status", "Enabled");
	Constants.Data.z = pomOn ? std::clamp(TheSettingManager->GetSettingF("Shaders.POM.Main", "ShadowsMaxDistance"), 0.0f, 8192.0f) : 0.0f;
}

// .w: [Main.Main.ReducedQuality] ParallaxLite (Parallax.hlsl), read every frame so the switch applies at once.
void POMShaders::UpdateConstants() {
	const bool pomOn = TheSettingManager->GetSettingI("Shaders.POM.Status", "Enabled") != 0;
	Constants.Data.x = pomOn ? TheSettingManager->GetSettingF("Shaders.POM.Main", "HeightMapScale") : 0.0f;
	Constants.Data.z = pomOn ? std::clamp(TheSettingManager->GetSettingF("Shaders.POM.Main", "ShadowsMaxDistance"), 0.0f, 8192.0f) : 0.0f;
	Constants.Data.w = TheSettingManager->SettingsMain.Main.ParallaxLite ? 1.0f : 0.0f;
}
