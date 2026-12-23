#pragma once

#include <d3d9.h>
#include <cstdint>
#include <string>
#include <vector>

#include "MaterialRules.h"

class NiSourceTexture;

// UNOFFICIAL: In-game PBR Material & _rmaos Map Editor bridge + ImGui UI (MaterialEditor.cpp / Render.cpp).
// Allows selecting the equipped weapon or click-picking any object in the scene, then live-editing
// MaterialRules (saving to VegasShaders.materials.txt) or grading/synthesizing & saving _rmaos.dds maps.

namespace MaterialEditorBridge {
	struct RmaosStatus {
		bool               hasLoose = false;
		bool               hasBsa = false;
		std::string        activeFile;
		std::string        canonicalSaveFile;
		IDirect3DTexture9* liveTex = nullptr;
		bool               isAssetBankStub = false;
		uint32_t           assetWidth = 0;
		uint32_t           assetHeight = 0;
	};

	bool        QueryRule(const std::string& normPath, const char* meshName, MaterialRules::Rule& outRule, bool& outIsFileRule, bool& outHasLiveOverride, const MaterialRules::MeshSignals* signals = nullptr);
	void        SetLiveRuleOverride(const std::string& normPath, const MaterialRules::Rule& rule);
	void        ClearLiveRuleOverride(const std::string& normPath);
	void        ClearAllLiveRuleOverrides();
	void        ReloadMaterialRulesFromDisk();

	RmaosStatus QueryRmaos(const std::string& normPath);
	bool        SetLiveRmaosPreview(const std::string& normPath, IDirect3DTexture9* previewTex);
	void        ClearLiveRmaosPreview(const std::string& normPath);
	void        ClearAllLiveRmaosPreviews();
	bool        CommitSavedRmaos(const std::string& normPath, const std::string& fullFilePath, const std::vector<char>& ddsBytes);

	std::string MaterialsFilePath();
	bool        IsRmaosCompiled();
}

namespace MaterialEditor {
	void DrawPanel();
	void DrawOverlayAndFloating();
	void DrawDebugLegend();
	bool IsPicking();
	bool IsDetached();
	void OnDeviceLost();
}
