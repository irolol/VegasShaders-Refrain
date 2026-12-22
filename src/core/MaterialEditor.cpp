#include "MaterialEditor.h"
#include "EyeMesh.h"
#include "DdsTranscode.h"
#include "MenuWidgets.h"
#include "Paths.h"
#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace MaterialEditor {
namespace {

// ---- Small String & Math Utilities -------------------------------------------------------------------------------------------

std::string ToLower(std::string s) {
	for (char& c : s) c = (char)std::tolower((unsigned char)c);
	return s;
}

uint32_t Fnv1a32(const std::string& s) {
	uint32_t h = 2166136261u;
	for (unsigned char c : s) {
		h ^= c;
		h *= 16777619u;
	}
	return h;
}

std::string FileNameOf(const std::string& path) {
	const size_t sl = path.find_last_of("\\/");
	return sl == std::string::npos ? path : path.substr(sl + 1);
}

bool ContainsNoCase(const char* hay, const char* needle) {
	if (!hay || !needle || !needle[0]) return false;
	const size_t nlen = strlen(needle);
	for (const char* p = hay; *p; ++p) {
		if (_strnicmp(p, needle, nlen) == 0) return true;
	}
	return false;
}

bool FileExists(const std::string& path) {
	const DWORD attr = GetFileAttributesA(path.c_str());
	return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

// Validates that a relative save target stays within Data\textures\ without path traversal or drive prefixes.
bool IsSafeTexturesSubpath(const std::string& relOrDataPath) {
	if (relOrDataPath.empty() || relOrDataPath.find(':') != std::string::npos) return false;
	if (relOrDataPath[0] == '\\' || relOrDataPath[0] == '/') return false;
	std::string norm = relOrDataPath;
	for (char& c : norm) if (c == '/') c = '\\';
	std::string low = ToLower(norm);
	if (low.compare(0, 14, "data\\textures\\") != 0 && low.compare(0, 9, "textures\\") != 0) return false;
	size_t i = 0;
	while (i <= norm.size()) {
		size_t next = norm.find('\\', i);
		if (next == std::string::npos) next = norm.size();
		const size_t len = next - i;
		if ((len == 1 && norm[i] == '.') || (len == 2 && norm[i] == '.' && norm[i + 1] == '.')) return false;
		i = next + 1;
	}
	return true;
}

bool ContainsWhitespace(const std::string& s) {
	for (unsigned char c : s) {
		if (isspace(c)) return true;
	}
	return false;
}

bool WriteBytesAtomic(const std::string& diskPath, const char* data, size_t size) {
	const std::string tmpPath = diskPath + ".tmp";
	{
		std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
		if (!out || (size > 0 && !out.write(data, (std::streamsize)size))) {
			DeleteFileA(tmpPath.c_str());
			return false;
		}
		out.flush();
		if (!out) {
			out.close();
			DeleteFileA(tmpPath.c_str());
			return false;
		}
	}
	if (!MoveFileExA(tmpPath.c_str(), diskPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
		DeleteFileA(tmpPath.c_str());
		return false;
	}
	return true;
}

// Resolves a relative "Data\..." path cleanly against the game root directory when relative.
std::string ResolveGamePath(const std::string& p) {
	if (p.empty()) return p;
	if ((p.size() >= 2 && p[1] == ':') || p[0] == '\\' || p[0] == '/') return p;
	const std::string& root = Paths::GameRoot();
	if (root.empty()) return p;
	return root + "\\" + p;
}

// ---- Target Part & Scene Discovery -------------------------------------------------------------------------------------------

struct TargetPart {
	std::string meshName;
	std::string normDiffuse;
	std::string rawDiffuse;
	std::string normNormal;
	std::string normEnvMask;
	bool        hasSpecular = true;
	bool        hasEnvMap = false;
	float       envMapScale = 0.0f;
	float       glossiness = 20.0f;
	IDirect3DTexture9* diffD3D = nullptr;
	IDirect3DTexture9* normD3D = nullptr;
	IDirect3DTexture9* envMaskD3D = nullptr;

	TargetPart() = default;
	~TargetPart() { ReleaseTex(); }
	TargetPart(const TargetPart& o) { CopyFrom(o); }
	TargetPart& operator=(const TargetPart& o) { if (this != &o) { ReleaseTex(); CopyFrom(o); } return *this; }
	TargetPart(TargetPart&& o) noexcept { MoveFrom(o); }
	TargetPart& operator=(TargetPart&& o) noexcept { if (this != &o) { ReleaseTex(); MoveFrom(o); } return *this; }

	void ReleaseTex() {
		if (diffD3D) { diffD3D->Release(); diffD3D = nullptr; }
		if (normD3D) { normD3D->Release(); normD3D = nullptr; }
		if (envMaskD3D) { envMaskD3D->Release(); envMaskD3D = nullptr; }
	}
private:
	void CopyFrom(const TargetPart& o) {
		meshName = o.meshName; normDiffuse = o.normDiffuse; rawDiffuse = o.rawDiffuse;
		normNormal = o.normNormal; normEnvMask = o.normEnvMask;
		hasSpecular = o.hasSpecular; hasEnvMap = o.hasEnvMap; envMapScale = o.envMapScale; glossiness = o.glossiness;
		diffD3D = o.diffD3D; if (diffD3D) diffD3D->AddRef();
		normD3D = o.normD3D; if (normD3D) normD3D->AddRef();
		envMaskD3D = o.envMaskD3D; if (envMaskD3D) envMaskD3D->AddRef();
	}
	void MoveFrom(TargetPart& o) noexcept {
		meshName = std::move(o.meshName); normDiffuse = std::move(o.normDiffuse); rawDiffuse = std::move(o.rawDiffuse);
		normNormal = std::move(o.normNormal); normEnvMask = std::move(o.normEnvMask);
		hasSpecular = o.hasSpecular; hasEnvMap = o.hasEnvMap; envMapScale = o.envMapScale; glossiness = o.glossiness;
		diffD3D = o.diffD3D; o.diffD3D = nullptr;
		normD3D = o.normD3D; o.normD3D = nullptr;
		envMaskD3D = o.envMaskD3D; o.envMaskD3D = nullptr;
	}
};

struct RmaosParams {
	bool  uniformOverride = false;
	float roughScale = 1.0f;
	float roughBias = 0.0f;
	float roughMin = 0.02f;
	float roughMax = 1.00f;
	float metalScale = 1.0f;
	float metalBias = 0.0f;
	float aoStrength = 1.0f;
	float specF0Scale = 1.0f;
	int   saveFormat = 0; // 0 = DXT5/BC3, 1 = RGBA8 uncompressed
	int   saveRes = 0;    // 0 = Native, 1 = 1024, 2 = 512, 3 = 256
};

struct CpuRgbaImage {
	uint32_t width = 0;
	uint32_t height = 0;
	std::vector<uint8_t> rgba; // RGBA8 interleaved (4 bytes/pixel)
	std::string sourceDesc;
	bool valid() const { return width > 0 && height > 0 && rgba.size() == (size_t)width * height * 4u; }
};

struct ModalState {
	bool        openRequested = false;
	bool        isRuleSave = false;
	std::string targetPath;
	std::string detailLine;
	bool        hasLooseFileOnDisk = false;
	bool        hasBsaOnly = false;
	std::string pendingNormPath;
	MaterialRules::Rule pendingRule;
	RmaosParams pendingRmaosParams;
};

enum class TargetOrigin { None = 0, EquippedWeapon = 1, ScenePick = 2 };

struct EditorState {
	bool                    useEquippedWeapon = false;
	TargetOrigin            origin = TargetOrigin::None;
	std::string             objectLabel;
	std::vector<TargetPart> parts;
	int                     selectedPartIdx = 0;
	bool                    applyAllParts = false;
	double                  lastWeaponPollMs = 0.0;
	UInt32                  lastWeaponFormId = 0;

	bool                    picking = false;
	int                     pickSkipFrames = 0;
	double                  pickFailMsgUntilMs = 0.0;
	bool                    menuHiddenForPick = false;

	bool                    detachedWindow = false;
	int                     editorTab = 0; // 0 = _rmaos.dds Map Tuner, 1 = Material Rules

	// Mode A (MaterialRules) live state for current selected part
	MaterialRules::Rule     editRule;
	bool                    ruleIsFile = false;
	bool                    ruleHasOverride = false;
	bool                    ruleLivePreview = true;
	bool                    ruleDirty = false;
	std::unordered_set<std::string> liveRulePaths;

	// Mode B (_rmaos.dds) live state for current selected part
	MaterialEditorBridge::RmaosStatus rmaosStatus;
	RmaosParams             rmaosParams;
	bool                    rmaosPreviewActive = false;
	std::string             loadedRmaosPath;
	CpuRgbaImage            baseFull;
	CpuRgbaImage            basePreview; // max 256x256 for zero-lag live dragging
	struct PreviewGpuEntry {
		IDirect3DTexture9* tex = nullptr;
		uint32_t           w = 0;
		uint32_t           h = 0;
	};
	std::unordered_map<std::string, PreviewGpuEntry> previewGpuByPath;
	std::unordered_set<std::string> livePreviewPaths;

	// Blit helpers for D3DPOOL_DEFAULT / AssetBank stub readback
	IDirect3DPixelShader9*  copyPs = nullptr;
	IDirect3DStateBlock9*   copyStateBlock = nullptr;

	// Feedback & confirmation modal
	std::string             statusMsg;
	bool                    statusIsError = false;
	double                  statusUntilMs = 0.0;
	ModalState              modal;
};

static EditorState S;

double NowMs() {
	static LARGE_INTEGER freq = {};
	if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
	LARGE_INTEGER now = {};
	QueryPerformanceCounter(&now);
	return 1000.0 * (double)now.QuadPart / (double)freq.QuadPart;
}

void SetStatus(const std::string& msg, bool isError = false, double durationMs = 6000.0) {
	S.statusMsg = msg;
	S.statusIsError = isError;
	S.statusUntilMs = NowMs() + durationMs;
}

bool IsBodyOrHandTexture(const std::string& normPath) {
	return normPath.find("\\characters\\") != std::string::npos ||
	       normPath.find("\\pipboy") != std::string::npos ||
	       normPath.find("pipboy") != std::string::npos;
}

IDirect3DTexture9* LiveD3DOf(const NiSourceTexture* st);

bool ExtractPartFromGeometry(NiGeometry* g, TargetPart& out) {
	if (!g || (g->m_flags & NiAVObject::NiFlags::APP_CULLED)) return false;
	BSShaderProperty* prop = (BSShaderProperty*)g->GetProperty(NiProperty::PropertyType::kType_Shade);
	if (!prop) return false;
	const UInt32 vtable = *(UInt32*)prop;
	if (vtable != 0x10AE0D0 && vtable != 0x10B9910) return false;
	if (prop->ulFlags[0] & BSShaderProperty::Landscape) return false;
	BSShaderPPLightingProperty* lighting = (BSShaderPPLightingProperty*)prop;
	NiSourceTexture* diff = lighting->ppTextures[0] ? lighting->ppTextures[0][0] : nullptr;
	if (!diff || !diff->ddsPath1 || !diff->ddsPath1[0]) return false;

	out.ReleaseTex();
	out.normDiffuse = MaterialRules::Normalize(diff->ddsPath1);
	if (out.normDiffuse.empty()) return false;
	out.rawDiffuse = diff->ddsPath1;
	out.meshName = g->m_pcName ? g->m_pcName : FileNameOf(out.normDiffuse);
	out.diffD3D = LiveD3DOf(diff);
	if (out.diffD3D) out.diffD3D->AddRef();
	NiSourceTexture* norm = (lighting->ppTextures[1] && lighting->ppTextures[1][0]) ? lighting->ppTextures[1][0] : nullptr;
	NiSourceTexture* mask = (lighting->ppTextures[5] && lighting->ppTextures[5][0]) ? lighting->ppTextures[5][0] : nullptr;
	out.normD3D = LiveD3DOf(norm);
	if (out.normD3D) out.normD3D->AddRef();
	out.envMaskD3D = LiveD3DOf(mask);
	if (out.envMaskD3D) out.envMaskD3D->AddRef();
	if (norm && norm->ddsPath1) out.normNormal = MaterialRules::Normalize(norm->ddsPath1);
	if (mask && mask->ddsPath1) out.normEnvMask = MaterialRules::Normalize(mask->ddsPath1);
	const UInt32 fl = EyeMesh::Flags(prop);
	out.hasSpecular = (fl & BSShaderProperty::Specular) != 0;
	out.hasEnvMap = (fl & (1u << BSSP_ENVIRONMENT_MAPPING)) != 0 &&
	                !(fl & ((1u << BSSP_FACEGEN) | (1u << BSSP_HAIR) | (1u << BSSP_EYE_ENVIRONMENT_MAPPING) | (1u << BSSP_WINDOW_ENVIRONMENT_MAPPING)));
	out.envMapScale = out.hasEnvMap ? std::clamp(prop->fEnvMapScale, 0.0f, 4.0f) : 0.0f;
	if (const NiMaterialProperty* mat = (const NiMaterialProperty*)g->GetProperty(NiProperty::PropertyType::kType_Material))
		out.glossiness = mat->fShine;
	return true;
}

void CollectPartsRecursive(NiAVObject* obj, bool skipBodyHands, std::unordered_set<const void*>& visited,
                           std::unordered_set<std::string>& seenPaths, std::vector<TargetPart>& out, int depth) {
	if (!obj || depth > 48 || !visited.insert(obj).second) return;
	if (obj->m_flags & NiAVObject::NiFlags::APP_CULLED) return;

	if (obj->IsGeometry()) {
		TargetPart part;
		if (ExtractPartFromGeometry((NiGeometry*)obj, part)) {
			if ((!skipBodyHands || !IsBodyOrHandTexture(part.normDiffuse)) && seenPaths.insert(part.normDiffuse).second)
				out.push_back(std::move(part));
		}
		return;
	}

	if (NiNode* node = obj->IsNiNode()) {
		if (node->IsKindOf(NiSwitchNode::ms_RTTI)) {
			const NiSwitchNode* sw = (const NiSwitchNode*)node;
			if (sw->m_iIndex >= 0 && sw->m_iIndex < (SInt32)node->m_children.end && node->m_children.data)
				CollectPartsRecursive(node->m_children.data[sw->m_iIndex], skipBodyHands, visited, seenPaths, out, depth + 1);
			return;
		}
		if (node->m_children.data && node->m_children.end > 0) {
			const UInt16 n = node->m_children.end;
			for (UInt16 i = 0; i < n; ++i)
				CollectPartsRecursive(node->m_children.data[i], skipBodyHands, visited, seenPaths, out, depth + 1);
		}
	}
}

void CollectPartsFromRoot(NiAVObject* root, bool skipBodyHands, std::vector<TargetPart>& out) {
	out.clear();
	if (!root) return;
	std::unordered_set<const void*> visited;
	std::unordered_set<std::string> seenPaths;
	CollectPartsRecursive(root, skipBodyHands, visited, seenPaths, out, 0);
}

// ---- GPU -> CPU Readback & Base _rmaos Acquisition / Synthesis --------------------------------------------------------------

bool EnsureCopyShader(IDirect3DDevice9* dev) {
	if (!dev) return false;
	if (!S.copyPs) {
		static const char* kCopySrc = "sampler2D s0 : register(s0); float4 main(float2 uv : TEXCOORD0) : COLOR0 { return tex2D(s0, uv); }";
		ID3DXBuffer* code = nullptr;
		ID3DXBuffer* errs = nullptr;
		if (SUCCEEDED(D3DXCompileShader(kCopySrc, (UINT)strlen(kCopySrc), nullptr, nullptr, "main", "ps_3_0", 0, &code, &errs, nullptr)) && code) {
			dev->CreatePixelShader((const DWORD*)code->GetBufferPointer(), &S.copyPs);
		}
		if (errs) errs->Release();
		if (code) code->Release();
	}
	if (!S.copyStateBlock) {
		dev->CreateStateBlock(D3DSBT_ALL, &S.copyStateBlock);
	}
	return S.copyPs != nullptr && S.copyStateBlock != nullptr;
}

bool BlitTextureAndReadback(IDirect3DDevice9* dev, IDirect3DTexture9* srcTex, uint32_t w, uint32_t h, CpuRgbaImage& out) {
	if (!dev || !srcTex || w == 0 || h == 0 || !EnsureCopyShader(dev)) return false;
	w = std::clamp(w, 1u, 2048u);
	h = std::clamp(h, 1u, 2048u);

	IDirect3DTexture9* rtTex = nullptr;
	IDirect3DSurface9* rtSurf = nullptr;
	IDirect3DSurface9* sysSurf = nullptr;
	if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &rtTex, nullptr)) || !rtTex ||
		FAILED(rtTex->GetSurfaceLevel(0, &rtSurf)) || !rtSurf ||
		FAILED(dev->CreateOffscreenPlainSurface(w, h, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sysSurf, nullptr)) || !sysSurf) {
		if (sysSurf) sysSurf->Release();
		if (rtSurf) rtSurf->Release();
		if (rtTex) rtTex->Release();
		return false;
	}

	IDirect3DSurface9* savedRt[4] = {};
	IDirect3DSurface9* savedDs = nullptr;
	D3DVIEWPORT9 savedVp = {};
	for (DWORD i = 0; i < 4; ++i) dev->GetRenderTarget(i, &savedRt[i]);
	dev->GetDepthStencilSurface(&savedDs);
	dev->GetViewport(&savedVp);
	S.copyStateBlock->Capture();

	bool ok = false;
	if (SUCCEEDED(dev->SetRenderTarget(0, rtSurf))) {
		for (DWORD i = 1; i < 4; ++i) dev->SetRenderTarget(i, nullptr);
		dev->SetDepthStencilSurface(nullptr);
		const D3DVIEWPORT9 vp = { 0, 0, w, h, 0.0f, 1.0f };
		dev->SetViewport(&vp);
		dev->SetRenderState(D3DRS_ZENABLE, FALSE);
		dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
		dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
		dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
		dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
		dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
		dev->SetTexture(0, srcTex);
		dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
		dev->SetVertexShader(nullptr);
		dev->SetPixelShader(S.copyPs);
		dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
		struct QuadV { float x, y, z, w, u, v; };
		const QuadV q[4] = {
			{ -0.5f,     -0.5f,     0.0f, 1.0f, 0.0f, 0.0f },
			{ (float)w - 0.5f, -0.5f, 0.0f, 1.0f, 1.0f, 0.0f },
			{ -0.5f,     (float)h - 0.5f, 0.0f, 1.0f, 0.0f, 1.0f },
			{ (float)w - 0.5f, (float)h - 0.5f, 0.0f, 1.0f, 1.0f, 1.0f },
		};
		if (SUCCEEDED(dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(QuadV)))) {
			if (SUCCEEDED(dev->GetRenderTargetData(rtSurf, sysSurf))) {
				D3DLOCKED_RECT lr = {};
				if (SUCCEEDED(sysSurf->LockRect(&lr, nullptr, D3DLOCK_READONLY)) && lr.pBits) {
					out.width = w;
					out.height = h;
					out.rgba.resize((size_t)w * h * 4u);
					for (uint32_t y = 0; y < h; ++y) {
						const uint32_t* row = (const uint32_t*)((const uint8_t*)lr.pBits + y * (size_t)lr.Pitch);
						uint8_t* dst = out.rgba.data() + (size_t)y * w * 4u;
						for (uint32_t x = 0; x < w; ++x) {
							const uint32_t px = row[x];
							dst[x * 4 + 0] = (uint8_t)((px >> 16) & 0xFF);
							dst[x * 4 + 1] = (uint8_t)((px >> 8) & 0xFF);
							dst[x * 4 + 2] = (uint8_t)(px & 0xFF);
							dst[x * 4 + 3] = (uint8_t)((px >> 24) & 0xFF);
						}
					}
					sysSurf->UnlockRect();
					ok = true;
				}
			}
		}
	}

	S.copyStateBlock->Apply();
	for (DWORD i = 0; i < 4; ++i) {
		dev->SetRenderTarget(i, savedRt[i]);
		if (savedRt[i]) savedRt[i]->Release();
	}
	dev->SetDepthStencilSurface(savedDs);
	if (savedDs) savedDs->Release();
	dev->SetViewport(&savedVp);

	sysSurf->Release();
	rtSurf->Release();
	rtTex->Release();
	return ok;
}

bool ReadD3DTextureToRgba(IDirect3DTexture9* tex, uint32_t hintW, uint32_t hintH, bool isAssetBankStub, CpuRgbaImage& out) {
	if (!tex || !TheRenderManager || !TheRenderManager->device) return false;
	IDirect3DDevice9* dev = TheRenderManager->device;
	D3DSURFACE_DESC desc = {};
	if (FAILED(tex->GetLevelDesc(0, &desc))) return false;
	const uint32_t targetW = std::clamp(isAssetBankStub && hintW > 0 ? hintW : desc.Width, 1u, 2048u);
	const uint32_t targetH = std::clamp(isAssetBankStub && hintH > 0 ? hintH : desc.Height, 1u, 2048u);

	if (!isAssetBankStub && desc.Pool != D3DPOOL_DEFAULT) {
		IDirect3DSurface9* srcSurf = nullptr;
		IDirect3DSurface9* sysSurf = nullptr;
		bool ok = false;
		if (SUCCEEDED(tex->GetSurfaceLevel(0, &srcSurf)) && srcSurf &&
			SUCCEEDED(dev->CreateOffscreenPlainSurface(targetW, targetH, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sysSurf, nullptr)) && sysSurf &&
			SUCCEEDED(D3DXLoadSurfaceFromSurface(sysSurf, nullptr, nullptr, srcSurf, nullptr, nullptr, D3DX_FILTER_BOX, 0))) {
			D3DLOCKED_RECT lr = {};
			if (SUCCEEDED(sysSurf->LockRect(&lr, nullptr, D3DLOCK_READONLY)) && lr.pBits) {
				out.width = targetW;
				out.height = targetH;
				out.rgba.resize((size_t)targetW * targetH * 4u);
				for (uint32_t y = 0; y < targetH; ++y) {
					const uint32_t* row = (const uint32_t*)((const uint8_t*)lr.pBits + y * (size_t)lr.Pitch);
					uint8_t* dst = out.rgba.data() + (size_t)y * targetW * 4u;
					for (uint32_t x = 0; x < targetW; ++x) {
						const uint32_t px = row[x];
						dst[x * 4 + 0] = (uint8_t)((px >> 16) & 0xFF);
						dst[x * 4 + 1] = (uint8_t)((px >> 8) & 0xFF);
						dst[x * 4 + 2] = (uint8_t)(px & 0xFF);
						dst[x * 4 + 3] = (uint8_t)((px >> 24) & 0xFF);
					}
				}
				sysSurf->UnlockRect();
				ok = true;
			}
		}
		if (sysSurf) sysSurf->Release();
		if (srcSurf) srcSurf->Release();
		if (ok) return true;
	}
	return BlitTextureAndReadback(dev, tex, targetW, targetH, out);
}

bool ReadDdsFileToRgba(const std::string& filePath, CpuRgbaImage& out) {
	if (!TheRenderManager || !TheRenderManager->device) return false;
	std::ifstream file(ResolveGamePath(filePath), std::ios::binary);
	if (!file) return false;
	std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	if (bytes.empty()) return false;
	char why[256] = {};
	DdsTranscode::ToLegacy(bytes, why, sizeof(why));

	D3DXIMAGE_INFO info = {};
	if (FAILED(D3DXGetImageInfoFromFileInMemory(bytes.data(), (UINT)bytes.size(), &info)) || info.Width == 0 || info.Height == 0)
		return false;
	const UINT w = (std::min)(info.Width, 2048u);
	const UINT h = (std::min)(info.Height, 2048u);
	IDirect3DTexture9* tex = nullptr;
	if (FAILED(D3DXCreateTextureFromFileInMemoryEx(TheRenderManager->device, bytes.data(), (UINT)bytes.size(),
		w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, D3DX_FILTER_BOX, D3DX_FILTER_BOX, 0, nullptr, nullptr, &tex)) || !tex)
		return false;
	D3DLOCKED_RECT lr = {};
	bool ok = false;
	if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, D3DLOCK_READONLY)) && lr.pBits) {
		out.width = w;
		out.height = h;
		out.rgba.resize((size_t)w * h * 4u);
		for (uint32_t y = 0; y < h; ++y) {
			const uint32_t* row = (const uint32_t*)((const uint8_t*)lr.pBits + y * (size_t)lr.Pitch);
			uint8_t* dst = out.rgba.data() + (size_t)y * w * 4u;
			for (uint32_t x = 0; x < w; ++x) {
				const uint32_t px = row[x];
				dst[x * 4 + 0] = (uint8_t)((px >> 16) & 0xFF);
				dst[x * 4 + 1] = (uint8_t)((px >> 8) & 0xFF);
				dst[x * 4 + 2] = (uint8_t)(px & 0xFF);
				dst[x * 4 + 3] = (uint8_t)((px >> 24) & 0xFF);
			}
		}
		tex->UnlockRect(0);
		ok = true;
	}
	tex->Release();
	return ok;
}

void DownsampleBox(const CpuRgbaImage& src, uint32_t dstW, uint32_t dstH, CpuRgbaImage& dst) {
	dst.width = dstW;
	dst.height = dstH;
	dst.rgba.resize((size_t)dstW * dstH * 4u);
	if (!src.valid()) return;
	for (uint32_t y = 0; y < dstH; ++y) {
		const uint32_t sy0 = (uint32_t)((uint64_t)y * src.height / dstH);
		const uint32_t sy1 = (std::max)(sy0 + 1u, (uint32_t)((uint64_t)(y + 1u) * src.height / dstH));
		for (uint32_t x = 0; x < dstW; ++x) {
			const uint32_t sx0 = (uint32_t)((uint64_t)x * src.width / dstW);
			const uint32_t sx1 = (std::max)(sx0 + 1u, (uint32_t)((uint64_t)(x + 1u) * src.width / dstW));
			uint32_t sum[4] = {};
			uint32_t cnt = 0;
			for (uint32_t sy = sy0; sy < sy1 && sy < src.height; ++sy) {
				for (uint32_t sx = sx0; sx < sx1 && sx < src.width; ++sx) {
					const uint8_t* p = &src.rgba[((size_t)sy * src.width + sx) * 4u];
					sum[0] += p[0]; sum[1] += p[1]; sum[2] += p[2]; sum[3] += p[3];
					++cnt;
				}
			}
			uint8_t* out = &dst.rgba[((size_t)y * dstW + x) * 4u];
			if (cnt > 0) {
				out[0] = (uint8_t)(sum[0] / cnt);
				out[1] = (uint8_t)(sum[1] / cnt);
				out[2] = (uint8_t)(sum[2] / cnt);
				out[3] = (uint8_t)(sum[3] / cnt);
			}
		}
	}
}

void SampleRgbaBilinear(const CpuRgbaImage& img, float u, float v, float out[4]) {
	if (!img.valid()) { out[0] = out[1] = out[2] = 0.5f; out[3] = 1.0f; return; }
	const float fx = std::clamp(u, 0.0f, 1.0f) * (float)(img.width - 1u);
	const float fy = std::clamp(v, 0.0f, 1.0f) * (float)(img.height - 1u);
	const uint32_t x0 = (uint32_t)fx, y0 = (uint32_t)fy;
	const uint32_t x1 = (std::min)(x0 + 1u, img.width - 1u);
	const uint32_t y1 = (std::min)(y0 + 1u, img.height - 1u);
	const float tx = fx - (float)x0, ty = fy - (float)y0;
	const uint8_t* p00 = &img.rgba[((size_t)y0 * img.width + x0) * 4u];
	const uint8_t* p10 = &img.rgba[((size_t)y0 * img.width + x1) * 4u];
	const uint8_t* p01 = &img.rgba[((size_t)y1 * img.width + x0) * 4u];
	const uint8_t* p11 = &img.rgba[((size_t)y1 * img.width + x1) * 4u];
	for (int c = 0; c < 4; ++c) {
		const float top = p00[c] + (p10[c] - p00[c]) * tx;
		const float bot = p01[c] + (p11[c] - p01[c]) * tx;
		out[c] = (top + (bot - top) * ty) / 255.0f;
	}
}

IDirect3DTexture9* LiveD3DOf(const NiSourceTexture* st) {
	if (!st || !st->rendererData || !st->rendererData->dTexture) return nullptr;
	if (st->rendererData->dTexture->GetType() != D3DRTYPE_TEXTURE) return nullptr;
	return (IDirect3DTexture9*)st->rendererData->dTexture;
}

// UNOFFICIAL 2026-12-09 (owner: load the map's own values into the editor, not neutral / last-used ones): what the loaded
// _rmaos map actually holds, measured once when it loads. The tuner's sliders start from it and show it.
struct RmaosStats {
	bool  valid = false;
	float rMean = 0.0f, rMin = 0.0f, rMax = 0.0f;	// roughness (red)
	float mMean = 0.0f, mMin = 0.0f, mMax = 0.0f;	// metalness (green)
	float aoMean = 0.0f;							// ambient occlusion (blue)
	float specMean = 0.0f;							// specular (alpha)
};
static RmaosStats sBaseStats;

RmaosStats MeasureRmaos(const uint8_t* rgba, size_t pixels, size_t stride) {
	RmaosStats s;
	if (!rgba || !pixels) return s;
	if (stride == 0) stride = 1;
	double sum[4] = {};
	uint8_t lo[2] = { 255, 255 }, hi[2] = { 0, 0 };
	size_t count = 0;
	for (size_t i = 0; i < pixels; i += stride, ++count) {
		const uint8_t* px = rgba + i * 4u;
		for (int c = 0; c < 4; ++c) sum[c] += px[c];
		for (int c = 0; c < 2; ++c) { lo[c] = (std::min)(lo[c], px[c]); hi[c] = (std::max)(hi[c], px[c]); }
	}
	if (!count) return s;
	const double k = 1.0 / (255.0 * (double)count);
	s.rMean = (float)(sum[0] * k); s.mMean = (float)(sum[1] * k); s.aoMean = (float)(sum[2] * k); s.specMean = (float)(sum[3] * k);
	s.rMin = lo[0] / 255.0f; s.rMax = hi[0] / 255.0f; s.mMin = lo[1] / 255.0f; s.mMax = hi[1] / 255.0f;
	s.valid = true;
	return s;
}

// Neutral settings for this map: its output equals the map (Min / Max at the map's own range, so nothing is clipped).
void ResetParamsToMap(RmaosParams& p) {
	const int fmt = p.saveFormat, res = p.saveRes;
	p = RmaosParams();
	p.saveFormat = fmt; p.saveRes = res;
	if (sBaseStats.valid) {
		p.roughMin = std::clamp(sBaseStats.rMin, 0.0f, 1.0f);
		p.roughMax = std::clamp(sBaseStats.rMax, p.roughMin, 1.0f);
	}
}

void AcquireBaseRmaos(const TargetPart& part) {
	S.loadedRmaosPath = part.normDiffuse;
	S.rmaosStatus = MaterialEditorBridge::QueryRmaos(part.normDiffuse);
	S.baseFull = {};
	S.basePreview = {};

	// 1. Existing loose _rmaos.dds on disk (highest priority, lossless decode)
	if (S.rmaosStatus.hasLoose && ReadDdsFileToRgba(ResolveGamePath(S.rmaosStatus.activeFile), S.baseFull)) {
		S.baseFull.sourceDesc = "Existing loose file: " + S.rmaosStatus.activeFile;
	}
	// 2. Existing BSA / loaded _rmaos texture in memory
	else if (S.rmaosStatus.liveTex &&
	         ReadD3DTextureToRgba(S.rmaosStatus.liveTex, S.rmaosStatus.assetWidth, S.rmaosStatus.assetHeight,
	                              S.rmaosStatus.isAssetBankStub, S.baseFull)) {
		S.baseFull.sourceDesc = S.rmaosStatus.hasBsa ? ("BSA sidecar: " + S.rmaosStatus.activeFile) : "Loaded _rmaos texture";
	}
	// 3. Synthesize starting base RMAOS from normal alpha (gloss), _m env mask, and diffuse luma
	else {
		CpuRgbaImage diffImg, normImg, maskImg;
		const bool haveDiff = ReadD3DTextureToRgba(part.diffD3D, 0, 0, false, diffImg);
		const bool haveNorm = ReadD3DTextureToRgba(part.normD3D, 0, 0, false, normImg);
		const bool haveMask = ReadD3DTextureToRgba(part.envMaskD3D, 0, 0, false, maskImg);

		uint32_t w = haveDiff ? diffImg.width : (haveNorm ? normImg.width : 512u);
		uint32_t h = haveDiff ? diffImg.height : (haveNorm ? normImg.height : 512u);
		w = std::clamp(w, 64u, 1024u);
		h = std::clamp(h, 64u, 1024u);
		S.baseFull.width = w;
		S.baseFull.height = h;
		S.baseFull.rgba.resize((size_t)w * h * 4u);

		for (uint32_t y = 0; y < h; ++y) {
			const float v = (y + 0.5f) / (float)h;
			for (uint32_t x = 0; x < w; ++x) {
				const float u = (x + 0.5f) / (float)w;
				float dp[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
				float np[4] = { 0.5f, 0.5f, 1.0f, 0.35f };
				float mp[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
				if (haveDiff) SampleRgbaBilinear(diffImg, u, v, dp);
				if (haveNorm) SampleRgbaBilinear(normImg, u, v, np);
				if (haveMask) SampleRgbaBilinear(maskImg, u, v, mp);

				const float diffLuma = 0.2126f * dp[0] + 0.7152f * dp[1] + 0.0722f * dp[2];
				const float gloss = np[3];
				const float rough = haveNorm
					? std::clamp(1.0f - gloss, 0.08f, 0.95f)
					: std::clamp(0.70f - 0.30f * diffLuma, 0.15f, 0.92f);

				float metal = 0.0f;
				if (haveMask) {
					metal = std::clamp(0.2126f * mp[0] + 0.7152f * mp[1] + 0.0722f * mp[2], 0.0f, 1.0f);
				} else if (part.hasEnvMap) {
					metal = std::clamp(gloss * std::clamp(part.envMapScale, 0.2f, 1.0f), 0.0f, 1.0f);
				}

				const float ao = haveDiff ? std::clamp(0.75f + 0.25f * diffLuma, 0.25f, 1.0f) : 1.0f;

				uint8_t* dst = &S.baseFull.rgba[((size_t)y * w + x) * 4u];
				dst[0] = (uint8_t)(rough * 255.0f + 0.5f);
				dst[1] = (uint8_t)(metal * 255.0f + 0.5f);
				dst[2] = (uint8_t)(ao * 255.0f + 0.5f);
				dst[3] = 255u; // GpuWorld.frag reads plainF0 = 0.04 * rmaos.a
			}
		}
		S.baseFull.sourceDesc = "Synthesized from diffuse/normal/_m maps (no existing _rmaos.dds)";
	}

	const uint32_t pw = (std::min)(S.baseFull.width, 256u);
	const uint32_t ph = (std::min)(S.baseFull.height, 256u);
	DownsampleBox(S.baseFull, pw, ph, S.basePreview);
	// Measured on the full map (min / max too: the preview's averaging would narrow the range), every pixel up to ~1M.
	const size_t fullPx = (size_t)S.baseFull.width * S.baseFull.height;
	sBaseStats = S.baseFull.valid() ? MeasureRmaos(S.baseFull.rgba.data(), fullPx, (std::max)((size_t)1, fullPx / (size_t)1048576u)) : RmaosStats();
}

void GradeRgba(const CpuRgbaImage& src, const RmaosParams& p, std::vector<uint8_t>& outRgba) {
	const size_t n = (size_t)src.width * src.height;
	outRgba.resize(n * 4u);
	const float rMin = (std::min)(p.roughMin, p.roughMax);
	const float rMax = (std::max)(p.roughMin, p.roughMax);
	const float spec = std::clamp(p.specF0Scale, 0.0f, 1.0f);
	for (size_t i = 0; i < n; ++i) {
		const uint8_t* sp = &src.rgba[i * 4u];
		float r, m, ao;
		if (p.uniformOverride) {
			r = std::clamp(p.roughBias, rMin, rMax);
			m = std::clamp(p.metalBias, 0.0f, 1.0f);
			ao = std::clamp(1.0f - (1.0f - (float)sp[2] / 255.0f) * p.aoStrength, 0.0f, 1.0f);
		} else {
			r = std::clamp((sp[0] / 255.0f) * p.roughScale + p.roughBias, rMin, rMax);
			m = std::clamp((sp[1] / 255.0f) * p.metalScale + p.metalBias, 0.0f, 1.0f);
			ao = std::clamp(1.0f + ((sp[2] / 255.0f) - 1.0f) * p.aoStrength, 0.0f, 1.0f);
		}
		uint8_t* dp = &outRgba[i * 4u];
		dp[0] = (uint8_t)(r * 255.0f + 0.5f);
		dp[1] = (uint8_t)(m * 255.0f + 0.5f);
		dp[2] = (uint8_t)(ao * 255.0f + 0.5f);
		dp[3] = (uint8_t)(spec * (sp[3] / 255.0f) * 255.0f + 0.5f);
	}
}

void ReleasePreviewGpuFor(const std::string& normPath) {
	auto it = S.previewGpuByPath.find(normPath);
	if (it == S.previewGpuByPath.end()) return;
	if (it->second.tex) it->second.tex->Release();
	S.previewGpuByPath.erase(it);
}

void UpdateLiveRmaosPreview(const std::string& normPath) {
	if (normPath.empty() || !TheRenderManager || !TheRenderManager->device) return;
	if (S.loadedRmaosPath != normPath || !S.basePreview.valid()) {
		if (S.selectedPartIdx >= 0 && S.selectedPartIdx < (int)S.parts.size() && S.parts[S.selectedPartIdx].normDiffuse == normPath)
			AcquireBaseRmaos(S.parts[S.selectedPartIdx]);
	}
	if (S.loadedRmaosPath != normPath || !S.basePreview.valid()) return;

	const uint32_t w = S.basePreview.width, h = S.basePreview.height;
	EditorState::PreviewGpuEntry& pe = S.previewGpuByPath[normPath];
	if (!pe.tex || pe.w != w || pe.h != h) {
		if (pe.tex) {
			pe.tex->Release();
			pe.tex = nullptr;
		}
		if (FAILED(TheRenderManager->device->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &pe.tex, nullptr)) || !pe.tex)
			return;
		pe.w = w;
		pe.h = h;
	}

	std::vector<uint8_t> graded;
	GradeRgba(S.basePreview, S.rmaosParams, graded);
	D3DLOCKED_RECT lr = {};
	if (SUCCEEDED(pe.tex->LockRect(0, &lr, nullptr, 0)) && lr.pBits) {
		for (uint32_t y = 0; y < h; ++y) {
			uint32_t* dst = (uint32_t*)((uint8_t*)lr.pBits + y * (size_t)lr.Pitch);
			const uint8_t* src = graded.data() + (size_t)y * w * 4u;
			for (uint32_t x = 0; x < w; ++x) {
				dst[x] = ((uint32_t)src[x * 4 + 3] << 24) |
				         ((uint32_t)src[x * 4 + 0] << 16) |
				         ((uint32_t)src[x * 4 + 1] << 8)  |
				         ((uint32_t)src[x * 4 + 2]);
			}
		}
		pe.tex->UnlockRect(0);
	}

	MaterialEditorBridge::SetLiveRmaosPreview(normPath, pe.tex);
	S.livePreviewPaths.insert(normPath);
	S.rmaosPreviewActive = true;
}

// ---- DDS Mipmap Chain + BC3/RGBA8 Encoder ------------------------------------------------------------------------------------

void WriteU32LE(uint8_t* dst, uint32_t v) { memcpy(dst, &v, 4); }

void BuildDdsBytes(const CpuRgbaImage& src, const RmaosParams& p, std::vector<char>& outDds) {
	uint32_t cap = 4096u;
	if (p.saveRes == 1) cap = 1024u;
	else if (p.saveRes == 2) cap = 512u;
	else if (p.saveRes == 3) cap = 256u;

	CpuRgbaImage sized;
	if (src.width > cap || src.height > cap) {
		const float scale = (std::min)((float)cap / (float)src.width, (float)cap / (float)src.height);
		const uint32_t tw = (std::max)(4u, ((uint32_t)(src.width * scale) + 3u) & ~3u);
		const uint32_t th = (std::max)(4u, ((uint32_t)(src.height * scale) + 3u) & ~3u);
		DownsampleBox(src, tw, th, sized);
	} else {
		sized = src;
	}
	if (p.saveFormat == 0 && ((sized.width & 3u) != 0 || (sized.height & 3u) != 0)) {
		const uint32_t aw = (std::max)(4u, (sized.width + 3u) & ~3u);
		const uint32_t ah = (std::max)(4u, (sized.height + 3u) & ~3u);
		CpuRgbaImage aligned;
		DownsampleBox(sized, aw, ah, aligned);
		sized = std::move(aligned);
	}

	CpuRgbaImage mip0;
	mip0.width = sized.width;
	mip0.height = sized.height;
	GradeRgba(sized, p, mip0.rgba);

	std::vector<CpuRgbaImage> mips;
	mips.push_back(std::move(mip0));
	while (mips.back().width > 1u || mips.back().height > 1u) {
		const CpuRgbaImage& prev = mips.back();
		const uint32_t nw = (std::max)(1u, prev.width >> 1);
		const uint32_t nh = (std::max)(1u, prev.height >> 1);
		CpuRgbaImage next;
		next.width = nw;
		next.height = nh;
		next.rgba.resize((size_t)nw * nh * 4u);
		for (uint32_t y = 0; y < nh; ++y) {
			const uint32_t y0 = (std::min)(y * 2u, prev.height - 1u);
			const uint32_t y1 = (std::min)(y * 2u + 1u, prev.height - 1u);
			for (uint32_t x = 0; x < nw; ++x) {
				const uint32_t x0 = (std::min)(x * 2u, prev.width - 1u);
				const uint32_t x1 = (std::min)(x * 2u + 1u, prev.width - 1u);
				const uint8_t* p00 = &prev.rgba[((size_t)y0 * prev.width + x0) * 4u];
				const uint8_t* p10 = &prev.rgba[((size_t)y0 * prev.width + x1) * 4u];
				const uint8_t* p01 = &prev.rgba[((size_t)y1 * prev.width + x0) * 4u];
				const uint8_t* p11 = &prev.rgba[((size_t)y1 * prev.width + x1) * 4u];
				uint8_t* dp = &next.rgba[((size_t)y * nw + x) * 4u];
				for (int c = 0; c < 4; ++c) dp[c] = (uint8_t)(((uint32_t)p00[c] + p10[c] + p01[c] + p11[c] + 2u) >> 2);
			}
		}
		mips.push_back(std::move(next));
	}

	const bool useBc3 = (p.saveFormat == 0);
	size_t payloadBytes = 0;
	for (const auto& m : mips) {
		if (useBc3) payloadBytes += (size_t)((m.width + 3u) / 4u) * ((m.height + 3u) / 4u) * 16u;
		else        payloadBytes += (size_t)m.width * m.height * 4u;
	}

	outDds.assign(128u + payloadBytes, 0);
	uint8_t* hdr = (uint8_t*)outDds.data();
	memcpy(hdr, "DDS ", 4);
	uint8_t* d = hdr + 4;
	WriteU32LE(d + 0, 124u); // dwSize
	const uint32_t flags = 0x1u | 0x2u | 0x4u | 0x1000u | 0x20000u | (useBc3 ? 0x80000u : 0x8u); // CAPS|H|W|PF|MIPMAP|LINEARSIZE/PITCH
	WriteU32LE(d + 4, flags);
	WriteU32LE(d + 8, mips[0].height);
	WriteU32LE(d + 12, mips[0].width);
	const uint32_t pitchOrLinear = useBc3
		? ((mips[0].width + 3u) / 4u) * ((mips[0].height + 3u) / 4u) * 16u
		: mips[0].width * 4u;
	WriteU32LE(d + 16, pitchOrLinear);
	WriteU32LE(d + 24, (uint32_t)mips.size()); // dwMipMapCount
	uint8_t* pf = d + 72;
	WriteU32LE(pf + 0, 32u);
	if (useBc3) {
		WriteU32LE(pf + 4, 0x4u); // DDPF_FOURCC
		memcpy(pf + 8, "DXT5", 4);
	} else {
		WriteU32LE(pf + 4, 0x41u); // DDPF_RGB | DDPF_ALPHAPIXELS
		WriteU32LE(pf + 12, 32u);
		WriteU32LE(pf + 16, 0x00FF0000u);
		WriteU32LE(pf + 20, 0x0000FF00u);
		WriteU32LE(pf + 24, 0x000000FFu);
		WriteU32LE(pf + 28, 0xFF000000u);
	}
	WriteU32LE(d + 104, 0x1000u | 0x400000u | 0x8u); // TEXTURE | MIPMAP | COMPLEX

	uint8_t* dst = hdr + 128;
	for (const auto& m : mips) {
		if (useBc3) {
			const uint32_t bxCount = (m.width + 3u) / 4u;
			const uint32_t byCount = (m.height + 3u) / 4u;
			for (uint32_t by = 0; by < byCount; ++by) {
				for (uint32_t bx = 0; bx < bxCount; ++bx) {
					uint8_t px[16][4];
					for (uint32_t py = 0; py < 4u; ++py) {
						const uint32_t sy = (std::min)(by * 4u + py, m.height - 1u);
						for (uint32_t pxIdx = 0; pxIdx < 4u; ++pxIdx) {
							const uint32_t sx = (std::min)(bx * 4u + pxIdx, m.width - 1u);
							const uint8_t* sp = &m.rgba[((size_t)sy * m.width + sx) * 4u];
							px[py * 4u + pxIdx][0] = sp[0];
							px[py * 4u + pxIdx][1] = sp[1];
							px[py * 4u + pxIdx][2] = sp[2];
							px[py * 4u + pxIdx][3] = sp[3];
						}
					}
					DdsTranscode::EncodeBC3(px, dst);
					dst += 16;
				}
			}
		} else {
			for (uint32_t y = 0; y < m.height; ++y) {
				for (uint32_t x = 0; x < m.width; ++x) {
					const uint8_t* sp = &m.rgba[((size_t)y * m.width + x) * 4u];
					const uint32_t bgra = ((uint32_t)sp[3] << 24) | ((uint32_t)sp[0] << 16) | ((uint32_t)sp[1] << 8) | (uint32_t)sp[2];
					WriteU32LE(dst, bgra);
					dst += 4;
				}
			}
		}
	}
}

bool WriteRmaosToDiskAndHotReload(const std::string& normPath, const std::string& targetRelOrAbs, const RmaosParams& params, bool makeBackup) {
	if (!IsSafeTexturesSubpath(targetRelOrAbs)) {
		SetStatus("Refusing unsafe output path outside Data\\textures\\: " + targetRelOrAbs, true);
		return false;
	}
	if (S.loadedRmaosPath != normPath || !S.baseFull.valid()) {
		if (S.selectedPartIdx >= 0 && S.selectedPartIdx < (int)S.parts.size() && S.parts[S.selectedPartIdx].normDiffuse == normPath)
			AcquireBaseRmaos(S.parts[S.selectedPartIdx]);
	}
	if (S.loadedRmaosPath != normPath || !S.baseFull.valid()) {
		SetStatus("Could not acquire source pixels for " + normPath, true);
		return false;
	}

	const std::string diskPath = ResolveGamePath(targetRelOrAbs);
	std::error_code ec;
	const std::filesystem::path fsPath(diskPath);
	if (fsPath.has_parent_path()) std::filesystem::create_directories(fsPath.parent_path(), ec);

	if (makeBackup && FileExists(diskPath)) {
		CopyFileA(diskPath.c_str(), (diskPath + ".bak").c_str(), FALSE);
	}

	std::vector<char> ddsBytes;
	BuildDdsBytes(S.baseFull, params, ddsBytes);
	if (!WriteBytesAtomic(diskPath, ddsBytes.data(), ddsBytes.size())) {
		SetStatus("Failed to write file: " + diskPath, true);
		return false;
	}

	if (!MaterialEditorBridge::CommitSavedRmaos(normPath, targetRelOrAbs, ddsBytes)) {
		SetStatus("Saved file to disk, but live GPU hot-reload failed for " + targetRelOrAbs, true);
		return false;
	}
	ReleasePreviewGpuFor(normPath);
	S.livePreviewPaths.erase(normPath);
	S.rmaosPreviewActive = false;
	S.rmaosStatus = MaterialEditorBridge::QueryRmaos(normPath);
	SetStatus("Saved & applied _rmaos map: " + targetRelOrAbs);
	return true;
}

// ---- MaterialRules.txt Inspection & Atomic Update ----------------------------------------------------------------------------

std::vector<std::string> TokenizeRuleLine(std::string line) {
	const size_t hash = line.find('#');
	if (hash != std::string::npos) line.erase(hash);
	std::vector<std::string> words;
	size_t i = 0;
	while (i < line.size()) {
		while (i < line.size() && isspace((unsigned char)line[i])) ++i;
		size_t j = i;
		while (j < line.size() && !isspace((unsigned char)line[j])) ++j;
		if (j > i) words.push_back(line.substr(i, j - i));
		i = j;
	}
	return words;
}

bool MaterialsTxtHasFileRule(const std::string& filePath, const std::string& normPath) {
	std::ifstream in(filePath, std::ios::binary);
	if (!in) return false;
	std::string line;
	while (std::getline(in, line)) {
		const std::vector<std::string> words = TokenizeRuleLine(line);
		if (words.size() >= 3 && ToLower(words[0]) == "file") {
			if (MaterialRules::Normalize(words[1].c_str()) == normPath) return true;
		}
	}
	return false;
}

std::string FormatClassLine(const std::string& className, const MaterialRules::Rule& r) {
	static const char* const kMetals[] = { "guess", "mask", "full", "off" };
	static const char* const kSss[] = { "none", "leaf", "cloth", "wax", "marble", "snow", "flesh", "plastic" };
	const char* mStr = (r.Metal >= 0 && r.Metal <= 3) ? kMetals[r.Metal] : "guess";
	const char* sStr = (r.Sss >= 0 && r.Sss <= 7) ? kSss[r.Sss] : "none";
	char buf[512];
	if (r.RoughMin >= 0.0f && r.RoughMax >= 0.0f) {
		const float mn = (std::min)(r.RoughMin, r.RoughMax);
		const float mx = (std::max)(r.RoughMin, r.RoughMax);
		snprintf(buf, sizeof(buf),
			"class %s metal=%s strength=%.2f rough=%.2f-%.2f reflections=%.2f authored=%s sss=%s",
			className.c_str(), mStr, std::clamp(r.Strength, 0.0f, 1.0f), mn, mx,
			std::clamp(r.Reflections, 0.0f, 2.0f), r.ReplaceAuthored ? "replace" : "keep", sStr);
	} else {
		snprintf(buf, sizeof(buf),
			"class %s metal=%s strength=%.2f reflections=%.2f authored=%s sss=%s",
			className.c_str(), mStr, std::clamp(r.Strength, 0.0f, 1.0f),
			std::clamp(r.Reflections, 0.0f, 2.0f), r.ReplaceAuthored ? "replace" : "keep", sStr);
	}
	return std::string(buf);
}

bool WriteRuleToMaterialsTxt(const std::string& normPath, const MaterialRules::Rule& r, bool makeBackup) {
	if (normPath.empty() || ContainsWhitespace(normPath)) {
		SetStatus("Cannot save MaterialRules 'file' line: texture path contains whitespace (" + normPath + ")", true);
		return false;
	}
	const std::string matPath = MaterialEditorBridge::MaterialsFilePath();
	char clsBuf[32];
	snprintf(clsBuf, sizeof(clsBuf), "ed_%08x", Fnv1a32(normPath));
	const std::string customClass(clsBuf);

	std::vector<std::string> lines;
	bool hasBanner = false;
	{
		std::ifstream in(matPath, std::ios::binary);
		std::string line;
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.find("[MaterialEditor]") != std::string::npos) hasBanner = true;
			const std::vector<std::string> words = TokenizeRuleLine(line);
			if (words.size() >= 2 && ToLower(words[0]) == "class" && ToLower(words[1]) == customClass) continue;
			if (words.size() >= 3 && ToLower(words[0]) == "file" && MaterialRules::Normalize(words[1].c_str()) == normPath) continue;
			lines.push_back(std::move(line));
		}
	}

	if (makeBackup && FileExists(matPath)) {
		CopyFileA(matPath.c_str(), (matPath + ".bak").c_str(), FALSE);
	}

	while (!lines.empty() && lines.back().empty()) lines.pop_back();
	if (!hasBanner) {
		if (!lines.empty()) lines.push_back("");
		lines.push_back("# [MaterialEditor] Custom per-texture rules added in-game");
	}
	lines.push_back(FormatClassLine(customClass, r));
	lines.push_back("file " + normPath + " " + customClass);

	std::error_code ec;
	const std::filesystem::path fsMat(matPath);
	if (fsMat.has_parent_path()) std::filesystem::create_directories(fsMat.parent_path(), ec);

	std::ostringstream doc;
	for (const std::string& l : lines) doc << l << "\r\n";
	const std::string content = doc.str();
	if (!WriteBytesAtomic(matPath, content.data(), content.size())) {
		SetStatus("Failed to write rules file: " + matPath, true);
		return false;
	}

	MaterialEditorBridge::ClearLiveRuleOverride(normPath);
	S.liveRulePaths.erase(normPath);
	MaterialEditorBridge::ReloadMaterialRulesFromDisk();
	S.ruleHasOverride = false;
	S.ruleIsFile = true;
	S.ruleDirty = false;
	SetStatus("Saved rule to " + FileNameOf(matPath) + " for " + FileNameOf(normPath));
	return true;
}

// ---- Viewport Raycast Picker -------------------------------------------------------------------------------------------------

bool RaySphereHit(const NiPoint3& orig, const NiPoint3& dir, const NiPoint3& center, float radius, float& outTMin) {
	const NiPoint3 oc = { orig.x - center.x, orig.y - center.y, orig.z - center.z };
	const float b = oc.x * dir.x + oc.y * dir.y + oc.z * dir.z;
	const float c = oc.x * oc.x + oc.y * oc.y + oc.z * oc.z - radius * radius;
	if (c <= 0.0f) { outTMin = 0.0f; return true; }
	if (b > 0.0f) return false;
	const float disc = b * b - c;
	if (disc < 0.0f) return false;
	outTMin = (std::max)(0.0f, -b - sqrtf(disc));
	return true;
}

bool RayTriangleHit(const NiPoint3& orig, const NiPoint3& dir,
                    const NiPoint3& v0, const NiPoint3& v1, const NiPoint3& v2, float& outT) {
	const NiPoint3 e1 = { v1.x - v0.x, v1.y - v0.y, v1.z - v0.z };
	const NiPoint3 e2 = { v2.x - v0.x, v2.y - v0.y, v2.z - v0.z };
	const NiPoint3 p = dir.Cross(e2);
	const float det = e1.Dot(p);
	if (fabsf(det) < 1e-7f) return false;
	const float invDet = 1.0f / det;
	const NiPoint3 tv = { orig.x - v0.x, orig.y - v0.y, orig.z - v0.z };
	const float u = tv.Dot(p) * invDet;
	if (u < 0.0f || u > 1.0f) return false;
	const NiPoint3 q = tv.Cross(e1);
	const float v = dir.Dot(q) * invDet;
	if (v < 0.0f || u + v > 1.0f) return false;
	const float t = e2.Dot(q) * invDet;
	if (t <= 1.0e-3f) return false;
	outT = t;
	return true;
}

// UNOFFICIAL 2026-12-08: true when the geometry keeps CPU-side triangles TestGeometryExact can read (a miss there is a real miss).
bool CanTestExact(NiGeometry* g) {
	const NiGeometryData* gd = g ? g->geomData : nullptr;
	if (!gd || !gd->m_pkVertex || gd->m_usVertices < 3) return false;
	const NiGeometryBufferData* bd = gd->m_pkBuffData;
	if (!bd || !bd->IndexArray || bd->IndexCount < 3 || bd->TriCount == 0) return false;
	return bd->PrimitiveType == D3DPT_TRIANGLELIST || bd->PrimitiveType == D3DPT_TRIANGLESTRIP;
}

// Distant LOD meshes (land and object LOD) are not editable PBR targets and are huge: never let them win a pick.
bool IsLodPart(const TargetPart& part) {
	return part.normDiffuse.compare(0, 13, "textures\\lod\\") == 0 || part.normDiffuse.find("\\lod\\") != std::string::npos;
}

bool TestGeometryExact(NiGeometry* g, const NiPoint3& rayOrig, const NiPoint3& rayDir, float maxDist, float& outT) {
	const NiGeometryData* gd = g ? g->geomData : nullptr;
	if (!gd || !gd->m_pkVertex || gd->m_usVertices < 3) return false;
	const NiGeometryBufferData* bd = gd->m_pkBuffData;
	if (!bd || !bd->IndexArray || bd->IndexCount < 3 || bd->TriCount == 0) return false;

	const float scale = fabsf(g->m_worldTransform.scale) > 1e-6f ? g->m_worldTransform.scale : 1.0f;
	const float invScale = 1.0f / scale;
	const NiMatrix33& r = g->m_worldTransform.rot;
	const NiPoint3& p = g->m_worldTransform.pos;
	const NiPoint3 d = { rayOrig.x - p.x, rayOrig.y - p.y, rayOrig.z - p.z };
	const NiPoint3 locOrig = {
		(r.data[0][0] * d.x + r.data[1][0] * d.y + r.data[2][0] * d.z) * invScale,
		(r.data[0][1] * d.x + r.data[1][1] * d.y + r.data[2][1] * d.z) * invScale,
		(r.data[0][2] * d.x + r.data[1][2] * d.y + r.data[2][2] * d.z) * invScale
	};
	const NiPoint3 locDir = {
		(r.data[0][0] * rayDir.x + r.data[1][0] * rayDir.y + r.data[2][0] * rayDir.z) * invScale,
		(r.data[0][1] * rayDir.x + r.data[1][1] * rayDir.y + r.data[2][1] * rayDir.z) * invScale,
		(r.data[0][2] * rayDir.x + r.data[1][2] * rayDir.y + r.data[2][2] * rayDir.z) * invScale
	};

	const NiPoint3* verts = gd->m_pkVertex;
	const UInt16 vc = gd->m_usVertices;
	const UInt16* idx = bd->IndexArray;
	const UInt32 ic = bd->IndexCount;
	float best = maxDist;
	bool hit = false;

	if (bd->PrimitiveType == D3DPT_TRIANGLELIST) {
		const UInt32 tris = (std::min)(bd->TriCount, ic / 3u);
		for (UInt32 t = 0; t < tris; ++t) {
			const UInt16 i0 = idx[t * 3 + 0], i1 = idx[t * 3 + 1], i2 = idx[t * 3 + 2];
			if (i0 >= vc || i1 >= vc || i2 >= vc) continue;
			float dist = 0.0f;
			if (RayTriangleHit(locOrig, locDir, verts[i0], verts[i1], verts[i2], dist) && dist < best) {
				best = dist;
				hit = true;
			}
		}
	} else if (bd->PrimitiveType == D3DPT_TRIANGLESTRIP) {
		const UInt32 arrays = (bd->ArrayLengths && bd->NumArrays > 0) ? bd->NumArrays : 1u;
		UInt32 start = 0;
		for (UInt32 a = 0; a < arrays && start + 2u < ic; ++a) {
			const UInt32 len = (bd->ArrayLengths && bd->NumArrays > 0) ? bd->ArrayLengths[a] : ic;
			for (UInt32 k = 2u; k < len && start + k < ic; ++k) {
				const UInt16 i0 = idx[start + k - 2], i1 = idx[start + k - 1], i2 = idx[start + k];
				if (i0 == i1 || i1 == i2 || i0 == i2) continue;
				if (i0 >= vc || i1 >= vc || i2 >= vc) continue;
				float dist = 0.0f;
				if (RayTriangleHit(locOrig, locDir, verts[i0], verts[i1], verts[i2], dist) && dist < best) {
					best = dist;
					hit = true;
				}
			}
			start += len;
		}
	}
	if (hit) outT = best;
	return hit;
}

// UNOFFICIAL 2026-12-08: counts for the log line a failed pick writes, and whether grouping nodes' bounding spheres may prune
// (the second pass ignores them, in case the game left a parent's bound stale; owner: no object could be picked, in or out).
struct PickStats { UInt32 nodes = 0, pruned = 0, culled = 0, geoms = 0, editable = 0, exact = 0, sphere = 0; };
static PickStats sPick;
static bool sPickPruneNodes = true;

void RaycastSceneNode(NiAVObject* obj, const NiPoint3& orig, const NiPoint3& dir, const NiAVObject* fpRoot,
                      std::unordered_set<const void*>& visited, NiGeometry*& bestExact, float& bestExactT,
                      NiGeometry*& bestSphere, float& bestSphereT, int depth) {
	if (!obj || depth > 48 || !visited.insert(obj).second) return;
	sPick.nodes++;
	if (obj == fpRoot || (obj->m_flags & NiAVObject::NiFlags::APP_CULLED)) { sPick.culled++; return; }

	const bool isGeom = obj->IsGeometry();
	if ((sPickPruneNodes || isGeom) && obj->m_kWorldBound && obj->m_kWorldBound->Radius > 0.01f) {
		float sphereT = 0.0f;
		if (!RaySphereHit(orig, dir, obj->m_kWorldBound->Center, obj->m_kWorldBound->Radius, sphereT) || sphereT >= bestExactT) {
			sPick.pruned++;
			// a geometry's own sphere may be stale too: on the second pass it still gets the triangle test below
			if (!isGeom || sPickPruneNodes) return;
		}
	}

	if (isGeom) {
		NiGeometry* g = (NiGeometry*)obj;
		sPick.geoms++;
		TargetPart probe;
		if (ExtractPartFromGeometry(g, probe) && !IsLodPart(probe)) {
			sPick.editable++;
			float t = 0.0f;
			// UNOFFICIAL 2026-12-08: geometry with CPU triangles is judged by its triangles only (a miss is a miss). Only skinned or
			// triangle-less geometry falls back to its bounding sphere, ranked by the ray's closest approach to the centre, so a big
			// sphere the camera stands inside (entry distance 0) no longer beats everything (owner: every click picked one LOD piece).
			if (!g->skinInstance && CanTestExact(g)) {
				if (TestGeometryExact(g, orig, dir, bestExactT, t)) {
					sPick.exact++;
					bestExact = g;
					bestExactT = t;
				}
			} else if (g->m_kWorldBound && g->m_kWorldBound->Radius > 0.01f) {
				const NiBound* b = g->m_kWorldBound;
				float sphereEntryT = 0.0f;
				if (RaySphereHit(orig, dir, b->Center, b->Radius, sphereEntryT)) {
					const float along = (b->Center.x - orig.x) * dir.x + (b->Center.y - orig.y) * dir.y + (b->Center.z - orig.z) * dir.z;
					// (2026-12-09 audit) centre behind the camera: rank by where the ray leaves the sphere, not 0, so it cannot beat real hits
					const float rankT = (along >= 0.0f) ? (std::max)(sphereEntryT, along) : along + b->Radius;
					if (rankT < bestSphereT) {
						sPick.sphere++;
						bestSphere = g;
						bestSphereT = rankT;
					}
				}
			}
		}
		return;
	}

	if (NiNode* node = obj->IsNiNode()) {
		if (node->IsKindOf(NiSwitchNode::ms_RTTI)) {
			const NiSwitchNode* sw = (const NiSwitchNode*)node;
			if (sw->m_iIndex >= 0 && sw->m_iIndex < (SInt32)node->m_children.end && node->m_children.data)
				RaycastSceneNode(node->m_children.data[sw->m_iIndex], orig, dir, fpRoot, visited, bestExact, bestExactT, bestSphere, bestSphereT, depth + 1);
			return;
		}
		if (node->m_children.data && node->m_children.end > 0) {
			const UInt16 n = node->m_children.end;
			for (UInt16 i = 0; i < n; ++i)
				RaycastSceneNode(node->m_children.data[i], orig, dir, fpRoot, visited, bestExact, bestExactT, bestSphere, bestSphereT, depth + 1);
		}
	}
}

bool TryPickSceneObjectUnderCursor() {
	NiCamera* cam = WorldSceneGraph ? WorldSceneGraph->camera : nullptr;
	if (!cam) return false;
	const ImGuiIO& io = ImGui::GetIO();
	if (io.DisplaySize.x <= 1.0f || io.DisplaySize.y <= 1.0f) return false;

	const NiMatrix33& axes = cam->m_worldTransform.rot;
	const NiPoint3 fwd  = { axes.data[0][0], axes.data[1][0], axes.data[2][0] };
	const NiPoint3 up   = { axes.data[0][1], axes.data[1][1], axes.data[2][1] };
	const NiPoint3 side = { axes.data[0][2], axes.data[1][2], axes.data[2][2] };
	const NiPoint3 orig = cam->m_worldTransform.pos;

	const float ndcX = 2.0f * (io.MousePos.x / io.DisplaySize.x) - 1.0f;
	const float ndcY = 1.0f - 2.0f * (io.MousePos.y / io.DisplaySize.y);
	const float width = cam->Frustum.Right - cam->Frustum.Left;
	const float height = cam->Frustum.Top - cam->Frustum.Bottom;
	const float sumX = cam->Frustum.Right + cam->Frustum.Left;
	const float sumY = cam->Frustum.Top + cam->Frustum.Bottom;
	const float vx = 0.5f * (ndcX * width + sumX);
	const float vy = 0.5f * (ndcY * height + sumY);

	NiPoint3 dir = {
		side.x * vx + up.x * vy + fwd.x,
		side.y * vx + up.y * vy + fwd.y,
		side.z * vx + up.z * vy + fwd.z
	};
	if (dir.Unitize() <= 0.0f) return false;

	NiNode* root = (NiNode*)BSShaderManager::GetShadowSceneNode(BSShaderManager::BSSM_SSN_WORLD);
	if (!root) root = WorldSceneGraph;
	if (!root) return false;

	const NiAVObject* fpRoot = Player ? Player->firstPersonNiNode : nullptr;
	NiGeometry* bestExact = nullptr;
	NiGeometry* bestSphere = nullptr;
	float bestExactT = 16000.0f;
	float bestSphereT = 16000.0f;
	// UNOFFICIAL 2026-12-08: one full walk of the scene graph (WorldSceneGraph: the world's ShadowSceneNode is below it) that trusts
	// no grouping node's bounding sphere: the log showed the world node's own bound is stale, so pruning by bounds dropped the
	// whole scene at the root on every click. About 15-19 thousand nodes per click. (pass 0 = the old pruning walk, kept off.)
	for (int pass = 1; pass < 2; ++pass) {
		sPick = PickStats();
		sPickPruneNodes = pass == 0;
		NiNode* walkRoot = (pass == 1 && WorldSceneGraph) ? WorldSceneGraph : root;
		std::unordered_set<const void*> visited;
		RaycastSceneNode(walkRoot, orig, dir, fpRoot, visited, bestExact, bestExactT, bestSphere, bestSphereT, 0);
		Logger::Log("Material editor pick: %s (%u nodes, %u culled, %u geometries, %u editable, %u triangle hits, %u bound-only hits)",
			(bestExact || bestSphere) ? "found one" : "found nothing", sPick.nodes, sPick.culled, sPick.geoms, sPick.editable, sPick.exact, sPick.sphere);
	}
	sPickPruneNodes = true;

	NiGeometry* hitGeo = (bestSphere && (!bestExact || bestSphereT < bestExactT)) ? bestSphere : bestExact;
	if (hitGeo) {
		TargetPart named;
		if (ExtractPartFromGeometry(hitGeo, named))
			Logger::Log("Material editor pick: %s '%s' (%s) at %.0f units", hitGeo == bestExact ? "triangle hit" : "bound-only hit",
				hitGeo->m_pcName ? hitGeo->m_pcName : "?", named.normDiffuse.c_str(), hitGeo == bestExact ? bestExactT : bestSphereT);
	}
	if (!hitGeo) {
		Logger::Log("Material editor pick: nothing under the cursor at %.0f,%.0f of %.0fx%.0f; camera %.0f %.0f %.0f, ray %.2f %.2f %.2f, frustum %.3f %.3f %.3f %.3f",
			io.MousePos.x, io.MousePos.y, io.DisplaySize.x, io.DisplaySize.y, orig.x, orig.y, orig.z, dir.x, dir.y, dir.z,
			cam->Frustum.Left, cam->Frustum.Right, cam->Frustum.Top, cam->Frustum.Bottom);
		return false;
	}

	TargetPart hitPart;
	if (!ExtractPartFromGeometry(hitGeo, hitPart)) return false;

	// Climb to the nearest BSFadeNode parent (typical Fallout object root) so multi-part props appear together.
	NiAVObject* collectRoot = hitGeo;
	NiAVObject* walk = hitGeo->m_parent;
	for (int hop = 0; walk && hop < 4 && walk != root && walk != WorldSceneGraph; ++hop, walk = walk->m_parent) {
		if (walk->IsFadeNode()) {
			collectRoot = walk;
			break;
		}
	}

	CollectPartsFromRoot(collectRoot, false, S.parts);
	if (S.parts.empty()) S.parts.push_back(hitPart);

	S.useEquippedWeapon = false;
	S.origin = TargetOrigin::ScenePick;
	S.objectLabel = (collectRoot->m_pcName && collectRoot->m_pcName[0]) ? collectRoot->m_pcName : hitPart.meshName;
	S.selectedPartIdx = 0;
	for (int i = 0; i < (int)S.parts.size(); ++i) {
		if (S.parts[i].normDiffuse == hitPart.normDiffuse) {
			S.selectedPartIdx = i;
			break;
		}
	}
	S.loadedRmaosPath.clear();
	S.ruleDirty = false;
	return true;
}

// ---- Selection Sync & Equipped Weapon Polling --------------------------------------------------------------------------------

void SyncStateForSelectedPart() {
	if (S.selectedPartIdx < 0 || S.selectedPartIdx >= (int)S.parts.size()) return;
	const TargetPart& part = S.parts[S.selectedPartIdx];
	if (S.loadedRmaosPath != part.normDiffuse) {
		AcquireBaseRmaos(part);
		ResetParamsToMap(S.rmaosParams);	// 2026-12-09: from the map's own range, not the last part's settings
		S.rmaosPreviewActive = S.livePreviewPaths.count(part.normDiffuse) != 0;
		S.ruleDirty = false;
		MaterialEditorBridge::QueryRule(part.normDiffuse, part.meshName.c_str(), S.editRule, S.ruleIsFile, S.ruleHasOverride);
		if (S.editRule.RoughMin < 0.0f || S.editRule.RoughMax < 0.0f) {
			// Give sensible starting roughness sliders if the matched rule leaves rough unspecified.
		}
	}
}

void RefreshEquippedWeapon(bool force) {
	const double now = NowMs();
	if (!force && now - S.lastWeaponPollMs < 250.0) return;
	S.lastWeaponPollMs = now;
	if (!Player) {
		S.parts.clear();
		S.objectLabel.clear();
		return;
	}

	const bool inFirstPerson = Player->IsDrawnFirstPerson();
	NiAVObject* weaponRoot = nullptr;
	if (inFirstPerson) {
		if (Player->firstPersonSkinInfo && Player->firstPersonSkinInfo->WeaponNode)
			weaponRoot = Player->firstPersonSkinInfo->WeaponNode;
		if (!weaponRoot && Player->firstPersonNiNode)
			weaponRoot = Player->firstPersonNiNode->GetObjectByName("Weapon");
	} else if (Player->GetNode()) {
		weaponRoot = Player->GetNode()->GetObjectByName("Weapon");
	}

	std::vector<TargetPart> nextParts;
	if (weaponRoot) CollectPartsFromRoot(weaponRoot, true, nextParts);

	const UInt32 curForm = (Player->firstPersonSkinInfo && Player->firstPersonSkinInfo->WeaponForm)
		? *(const UInt32*)((const UInt8*)Player->firstPersonSkinInfo->WeaponForm + 0xC) : 0u;

	bool changed = force || (curForm != S.lastWeaponFormId) || (nextParts.size() != S.parts.size());
	if (!changed) {
		for (size_t i = 0; i < nextParts.size(); ++i) {
			if (nextParts[i].normDiffuse != S.parts[i].normDiffuse) { changed = true; break; }
		}
	}
	if (changed) {
		std::string prevNorm = (S.selectedPartIdx >= 0 && S.selectedPartIdx < (int)S.parts.size()) ? S.parts[S.selectedPartIdx].normDiffuse : "";
		S.lastWeaponFormId = curForm;
		S.parts = std::move(nextParts);
		S.origin = TargetOrigin::EquippedWeapon;
		S.objectLabel = S.parts.empty() ? "No weapon mesh drawn (draw your weapon)" : "Equipped Weapon";
		S.selectedPartIdx = 0;
		for (int i = 0; i < (int)S.parts.size(); ++i) {
			if (S.parts[i].normDiffuse == prevNorm) { S.selectedPartIdx = i; break; }
		}
		const std::string nextNorm = (!S.parts.empty() && S.selectedPartIdx >= 0 && S.selectedPartIdx < (int)S.parts.size()) ? S.parts[S.selectedPartIdx].normDiffuse : "";
		if (prevNorm.empty() || nextNorm != prevNorm) S.loadedRmaosPath.clear();
	}
	SyncStateForSelectedPart();
}

// ---- ImGui Controls ----------------------------------------------------------------------------------------------------------

void ApplyRuleToTargets(const MaterialRules::Rule& rule) {
	if (!S.ruleLivePreview) return;
	if (S.applyAllParts) {
		for (const TargetPart& tp : S.parts) {
			MaterialEditorBridge::SetLiveRuleOverride(tp.normDiffuse, rule);
			S.liveRulePaths.insert(tp.normDiffuse);
		}
	} else if (S.selectedPartIdx >= 0 && S.selectedPartIdx < (int)S.parts.size()) {
		const std::string& path = S.parts[S.selectedPartIdx].normDiffuse;
		MaterialEditorBridge::SetLiveRuleOverride(path, rule);
		S.liveRulePaths.insert(path);
	}
	S.ruleHasOverride = true;
}

void DrawOverwriteConfirmationModal() {
	if (S.modal.openRequested) {
		ImGui::OpenPopup("Confirm Overwrite##mat_ed_overwrite");
		S.modal.openRequested = false;
	}
	if (const ImGuiViewport* vp = ImGui::GetMainViewport()) {
		ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	}
	ImGui::SetNextWindowSize(ImVec2(480.0f, 0.0f), ImGuiCond_Appearing);
	if (!ImGui::BeginPopupModal("Confirm Overwrite##mat_ed_overwrite", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;

	if (S.modal.isRuleSave) {
		ImGui::TextWrapped("An explicit 'file' material rule for this texture already exists in:");
		ImGui::TextColored(ImVec4(0.95f, 0.80f, 0.35f, 1.0f), "%s", S.modal.targetPath.c_str());
		ImGui::Spacing();
		ImGui::TextWrapped("Texture: %s", S.modal.pendingNormPath.c_str());
		ImGui::Spacing();
		ImGui::TextWrapped("Do you want to overwrite the existing rule?");
	} else if (S.modal.hasLooseFileOnDisk) {
		ImGui::TextWrapped("An _rmaos texture file already exists on disk:");
		ImGui::TextColored(ImVec4(0.95f, 0.80f, 0.35f, 1.0f), "%s", S.modal.targetPath.c_str());
		ImGui::Spacing();
		ImGui::TextWrapped("Do you want to overwrite this existing map?");
	} else {
		ImGui::TextWrapped("A BSA archive already contains an _rmaos sidecar for this texture:");
		ImGui::TextColored(ImVec4(0.95f, 0.80f, 0.35f, 1.0f), "%s", S.modal.targetPath.c_str());
		ImGui::Spacing();
		ImGui::TextWrapped("Saving a loose file here will override the BSA map (the BSA itself is untouched). Proceed?");
	}

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	if (ImGui::Button("Overwrite", ImVec2(120.0f, 0.0f))) {
		if (S.modal.isRuleSave) WriteRuleToMaterialsTxt(S.modal.pendingNormPath, S.modal.pendingRule, false);
		else WriteRmaosToDiskAndHotReload(S.modal.pendingNormPath, S.modal.targetPath, S.modal.pendingRmaosParams, false);
		ImGui::CloseCurrentPopup();
	}
	if (S.modal.hasLooseFileOnDisk) {
		ImGui::SameLine();
		if (ImGui::Button("Backup (.bak) & Overwrite", ImVec2(190.0f, 0.0f))) {
			if (S.modal.isRuleSave) WriteRuleToMaterialsTxt(S.modal.pendingNormPath, S.modal.pendingRule, true);
			else WriteRmaosToDiskAndHotReload(S.modal.pendingNormPath, S.modal.targetPath, S.modal.pendingRmaosParams, true);
			ImGui::CloseCurrentPopup();
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Cancel", ImVec2(100.0f, 0.0f))) {
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}

void DrawRmaosTunerTab(const TargetPart& part) {
	if (TheShaderManager && TheShaderManager->Shaders.PBR) {
		PBRShaders* pbr = TheShaderManager->Shaders.PBR;
		if (!MaterialEditorBridge::IsRmaosCompiled()) {
			ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "[Shaders.PBR.Rmaos] Enabled is off at startup (compile needed for shaders to sample _rmaos maps).");
		} else if (!pbr->RmaosSettings.On) {
			ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.25f, 1.0f), "RMAOS map sampling is currently switched OFF.");
			ImGui::SameLine();
			if (ImGui::SmallButton("Enable RMAOS Maps")) {
				TheSettingManager->SetSetting("Shaders.PBR.Rmaos", "On", true);
				TheSettingManager->LoadSettings();
			}
		}
		if (!pbr->RmaosSettings.MetalFromMap) {
			ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.25f, 1.0f), "MetalFromMap is OFF (metalness channel ignored until enabled).");
			ImGui::SameLine();
			if (ImGui::SmallButton("Enable MetalFromMap")) {
				TheSettingManager->SetSetting("Shaders.PBR.Rmaos", "MetalFromMap", true);
				TheSettingManager->LoadSettings();
			}
		}
	}

	ImGui::TextDisabled("Source: %s", S.baseFull.valid() ? S.baseFull.sourceDesc.c_str() : "unavailable");
	ImGui::TextDisabled("Target file: %s (%ux%u)",
		S.rmaosStatus.canonicalSaveFile.c_str(), S.baseFull.width, S.baseFull.height);

	// Presets
	ImGui::Spacing();
	if (sBaseStats.valid) {
		ImGui::Text("This map: roughness %.2f (%.2f - %.2f), metalness %.2f (%.2f - %.2f), AO %.2f, specular %.2f",
			sBaseStats.rMean, sBaseStats.rMin, sBaseStats.rMax, sBaseStats.mMean, sBaseStats.mMin, sBaseStats.mMax, sBaseStats.aoMean, sBaseStats.specMean);
		if (S.basePreview.valid()) {
			static std::vector<uint8_t> graded;
			GradeRgba(S.basePreview, S.rmaosParams, graded);
			const RmaosStats g = MeasureRmaos(graded.data(), (size_t)S.basePreview.width * S.basePreview.height, 1);
			ImGui::TextDisabled("With these settings: roughness %.2f (%.2f - %.2f), metalness %.2f (%.2f - %.2f), AO %.2f, specular %.2f",
				g.rMean, g.rMin, g.rMax, g.mMean, g.mMin, g.mMax, g.aoMean, g.specMean);
		}
	}
	ImGui::TextUnformatted("Quick Presets:");
	auto applyPreset = [&](float rScale, float rBias, float rMin, float rMax, float mScale, float mBias, float ao, bool uniform) {
		S.rmaosParams.uniformOverride = uniform;
		S.rmaosParams.roughScale = rScale;
		S.rmaosParams.roughBias = rBias;
		S.rmaosParams.roughMin = rMin;
		S.rmaosParams.roughMax = rMax;
		S.rmaosParams.metalScale = mScale;
		S.rmaosParams.metalBias = mBias;
		S.rmaosParams.aoStrength = ao;
		UpdateLiveRmaosPreview(part.normDiffuse);
	};
	if (ImGui::SmallButton("Reset")) {	// 2026-12-09: back to the map as it is (its own range), not a fixed 0.02 - 1
		ResetParamsToMap(S.rmaosParams);
		UpdateLiveRmaosPreview(part.normDiffuse);
	}
	ImGui::SameLine();
	if (ImGui::SmallButton("Chrome"))      applyPreset(0.35f, -0.25f, 0.03f, 0.22f, 0.0f, 1.0f, 1.0f, false);
	ImGui::SameLine();
	if (ImGui::SmallButton("Blued Steel")) applyPreset(0.65f, -0.10f, 0.14f, 0.48f, 0.5f, 0.55f, 1.0f, false);
	ImGui::SameLine();
	if (ImGui::SmallButton("Gunmetal"))    applyPreset(0.85f, 0.0f, 0.20f, 0.65f, 0.7f, 0.30f, 1.0f, false);
	ImGui::SameLine();
	if (ImGui::SmallButton("Painted"))     applyPreset(0.90f, 0.05f, 0.22f, 0.72f, 0.2f, 0.05f, 1.0f, false);
	ImGui::SameLine();
	if (ImGui::SmallButton("Matte Wood"))  applyPreset(1.15f, 0.18f, 0.45f, 0.95f, 0.0f, 0.0f, 1.0f, false);

	ImGui::Spacing();
	bool changed = false;
	if (ImGui::Checkbox("Uniform flat override (ignore base pixel detail)##rm_uni", &S.rmaosParams.uniformOverride)) {
		changed = true;
		// 2026-12-09: the flat values start at the map's own averages, and going back to per-pixel starts from the map again
		// (the bias fields hold absolute values in flat mode: kept, they shifted the whole map when it was switched off).
		if (S.rmaosParams.uniformOverride) {
			S.rmaosParams.roughBias = sBaseStats.valid ? sBaseStats.rMean : 0.5f;
			S.rmaosParams.metalBias = sBaseStats.valid ? sBaseStats.mMean : 0.0f;
			S.rmaosParams.roughMin = 0.02f; S.rmaosParams.roughMax = 1.0f;
		} else {
			const float ao = S.rmaosParams.aoStrength, sp = S.rmaosParams.specF0Scale;
			ResetParamsToMap(S.rmaosParams);
			S.rmaosParams.aoStrength = ao; S.rmaosParams.specF0Scale = sp;
		}
	}

	if (S.rmaosParams.uniformOverride) {
		if (S.rmaosParams.roughBias < 0.02f) S.rmaosParams.roughBias = 0.02f;
		changed |= ImGui::SliderFloat("Roughness##rm_ub", &S.rmaosParams.roughBias, 0.02f, 1.00f, "%.2f");
		changed |= ImGui::SliderFloat("Metalness##rm_mb", &S.rmaosParams.metalBias, 0.00f, 1.00f, "%.2f");
	} else {
		// 2026-12-09: Average = the map's mean roughness after Scale and the shift (Bias underneath): it starts at the map's own
		// value. Scale stretches round that average and keeps it.
		const float rMean0 = sBaseStats.valid ? sBaseStats.rMean : 0.5f;
		float rAvg = rMean0 * S.rmaosParams.roughScale + S.rmaosParams.roughBias;
		if (ImGui::SliderFloat("Roughness Scale (contrast)##rm_rs", &S.rmaosParams.roughScale, 0.00f, 2.50f, "%.2f")) {
			S.rmaosParams.roughBias = rAvg - rMean0 * S.rmaosParams.roughScale;
			changed = true;
		}
		if (ImGui::SliderFloat("Roughness Average##rm_rb", &rAvg, 0.00f, 1.00f, "%.2f")) {
			S.rmaosParams.roughBias = rAvg - rMean0 * S.rmaosParams.roughScale;
			changed = true;
		}
		changed |= ImGui::SliderFloat("Roughness Min##rm_rmn",  &S.rmaosParams.roughMin, 0.00f, 1.00f, "%.2f");
		changed |= ImGui::SliderFloat("Roughness Max##rm_rmx",  &S.rmaosParams.roughMax, 0.00f, 1.00f, "%.2f");
		if (S.rmaosParams.roughMin > S.rmaosParams.roughMax) S.rmaosParams.roughMax = S.rmaosParams.roughMin;
		const float mMean0 = sBaseStats.valid ? sBaseStats.mMean : 0.0f;
		float mAvg = mMean0 * S.rmaosParams.metalScale + S.rmaosParams.metalBias;
		if (ImGui::SliderFloat("Metalness Scale (contrast)##rm_ms", &S.rmaosParams.metalScale, 0.00f, 2.50f, "%.2f")) {
			S.rmaosParams.metalBias = mAvg - mMean0 * S.rmaosParams.metalScale;
			changed = true;
		}
		if (ImGui::SliderFloat("Metalness Average##rm_mb2", &mAvg, 0.00f, 1.00f, "%.2f")) {
			S.rmaosParams.metalBias = mAvg - mMean0 * S.rmaosParams.metalScale;
			changed = true;
		}
	}
	changed |= ImGui::SliderFloat("AO Strength##rm_ao",       &S.rmaosParams.aoStrength, 0.00f, 2.00f, "%.2f");
	changed |= ImGui::SliderFloat("Specular Scale (F0)##rm_sp", &S.rmaosParams.specF0Scale, 0.00f, 1.00f, "%.2f");

	if (changed) {
		UpdateLiveRmaosPreview(part.normDiffuse);
	}

	ImGui::Spacing();
	const char* fmts[] = { "DXT5 / BC3 (Compressed + Mips)", "RGBA8 (Uncompressed + Mips)" };
	const char* ress[] = { "Native Source Resolution", "Cap 1024", "Cap 512", "Cap 256" };
	ImGui::SetNextItemWidth(220.0f);
	ImGui::Combo("DDS Format##rm_fmt", &S.rmaosParams.saveFormat, fmts, IM_ARRAYSIZE(fmts));
	ImGui::SameLine();
	ImGui::SetNextItemWidth(160.0f);
	ImGui::Combo("##rm_res", &S.rmaosParams.saveRes, ress, IM_ARRAYSIZE(ress));

	ImGui::Spacing();
	if (ImGui::Button("Preview Live##rm_prev")) {
		UpdateLiveRmaosPreview(part.normDiffuse);
	}
	ImGui::SameLine();
	if (ImGui::Button("Revert Preview##rm_rev")) {
		MaterialEditorBridge::ClearLiveRmaosPreview(part.normDiffuse);
		ReleasePreviewGpuFor(part.normDiffuse);
		S.livePreviewPaths.erase(part.normDiffuse);
		S.rmaosPreviewActive = false;
		SetStatus("Reverted live _rmaos preview.");
	}
	ImGui::SameLine();
	if (ImGui::Button("Save _rmaos.dds to Disk##rm_save")) {
		const std::string targetPath = S.rmaosStatus.canonicalSaveFile;
		if (targetPath.empty()) {
			SetStatus("Cannot resolve save path for " + part.normDiffuse, true);
		} else {
			const bool looseExists = FileExists(ResolveGamePath(targetPath));
			const bool bsaExists = S.rmaosStatus.hasBsa;
			if (looseExists || bsaExists) {
				S.modal = ModalState();
				S.modal.openRequested = true;
				S.modal.isRuleSave = false;
				S.modal.targetPath = targetPath;
				S.modal.hasLooseFileOnDisk = looseExists;
				S.modal.hasBsaOnly = !looseExists && bsaExists;
				S.modal.pendingNormPath = part.normDiffuse;
				S.modal.pendingRmaosParams = S.rmaosParams;
			} else {
				WriteRmaosToDiskAndHotReload(part.normDiffuse, targetPath, S.rmaosParams, false);
			}
		}
	}
}

void DrawMaterialRulesTab(const TargetPart& part) {
	if (TheShaderManager && TheShaderManager->Shaders.PBR && !TheShaderManager->Shaders.PBR->MaterialRulesSettings.Enabled) {
		ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.25f, 1.0f), "[Shaders.PBR.MaterialRules] Enabled is OFF.");
		ImGui::SameLine();
		if (ImGui::SmallButton("Enable Material Rules")) {
			TheSettingManager->SetSetting("Shaders.PBR.MaterialRules", "Enabled", true);
			TheSettingManager->LoadSettings();
		}
	}

	ImGui::TextDisabled("Active class: %s%s",
		S.editRule.Name.empty() ? "default" : S.editRule.Name.c_str(),
		S.ruleHasOverride ? " (Live Preview)" : (S.ruleIsFile ? " (Explicit file rule)" : " (Inherited rule)"));

	bool changed = false;
	if (ImGui::Checkbox("Live Preview in Viewport##mr_live", &S.ruleLivePreview)) {
		if (!S.ruleLivePreview) {
			for (const std::string& p : S.liveRulePaths) MaterialEditorBridge::ClearLiveRuleOverride(p);
			S.liveRulePaths.clear();
			S.ruleHasOverride = false;
		} else {
			ApplyRuleToTargets(S.editRule);
		}
	}

	static const char* const kMetalItems[] = { "guess (colour/env)", "mask (_m / guess)", "full (always metal)", "off (never metal)" };
	int metalIdx = (int)S.editRule.Metal;
	if (ImGui::Combo("Metal Mode##mr_metal", &metalIdx, kMetalItems, IM_ARRAYSIZE(kMetalItems))) {
		S.editRule.Metal = (MaterialRules::Metal)metalIdx;
		changed = true;
	}
	if (S.editRule.Metal != MaterialRules::MetalOff) {
		changed |= ImGui::SliderFloat("Metal Strength##mr_str", &S.editRule.Strength, 0.0f, 1.0f, "%.2f");
	}

	bool hasRough = (S.editRule.RoughMin >= 0.0f && S.editRule.RoughMax >= 0.0f);
	if (ImGui::Checkbox("Override Roughness Range##mr_hr", &hasRough)) {
		if (hasRough) { S.editRule.RoughMin = 0.25f; S.editRule.RoughMax = 0.55f; }
		else          { S.editRule.RoughMin = -1.0f; S.editRule.RoughMax = -1.0f; }
		changed = true;
	}
	if (hasRough) {
		changed |= ImGui::SliderFloat("Roughness Min##mr_rmin", &S.editRule.RoughMin, 0.02f, 1.00f, "%.2f");
		changed |= ImGui::SliderFloat("Roughness Max##mr_rmax", &S.editRule.RoughMax, 0.02f, 1.00f, "%.2f");
		if (S.editRule.RoughMin > S.editRule.RoughMax) S.editRule.RoughMax = S.editRule.RoughMin;
	}

	changed |= ImGui::SliderFloat("Reflections##mr_refl", &S.editRule.Reflections, 0.00f, 2.00f, "%.2f");

	int authoredIdx = S.editRule.ReplaceAuthored ? 1 : 0;
	static const char* const kAuthored[] = { "keep (respect normal alpha/gloss)", "replace (force rule roughness)" };
	if (ImGui::Combo("Authored Specular##mr_auth", &authoredIdx, kAuthored, IM_ARRAYSIZE(kAuthored))) {
		S.editRule.ReplaceAuthored = (authoredIdx == 1);
		changed = true;
	}

	static const char* const kSss[] = { "none", "leaf", "cloth", "wax", "marble", "snow", "flesh", "plastic" };
	int sssIdx = std::clamp(S.editRule.Sss, 0, 7);
	if (ImGui::Combo("Subsurface (SSS)##mr_sss", &sssIdx, kSss, IM_ARRAYSIZE(kSss))) {
		S.editRule.Sss = sssIdx;
		changed = true;
	}

	if (changed) {
		S.ruleDirty = true;
		ApplyRuleToTargets(S.editRule);
	}

	ImGui::Spacing();
	if (ImGui::Button("Revert Live Rule##mr_rev")) {
		for (const std::string& p : S.liveRulePaths) MaterialEditorBridge::ClearLiveRuleOverride(p);
		S.liveRulePaths.clear();
		MaterialEditorBridge::QueryRule(part.normDiffuse, part.meshName.c_str(), S.editRule, S.ruleIsFile, S.ruleHasOverride);
		S.ruleDirty = false;
		SetStatus("Reverted live material rule.");
	}
	ImGui::SameLine();
	if (ImGui::Button("Save Rule to VegasShaders.materials.txt##mr_save")) {
		const std::string matFile = MaterialEditorBridge::MaterialsFilePath();
		const bool alreadyExists = MaterialsTxtHasFileRule(matFile, part.normDiffuse);
		if (alreadyExists) {
			S.modal = ModalState();
			S.modal.openRequested = true;
			S.modal.isRuleSave = true;
			S.modal.targetPath = matFile;
			S.modal.hasLooseFileOnDisk = true;
			S.modal.pendingNormPath = part.normDiffuse;
			S.modal.pendingRule = S.editRule;
		} else {
			if (WriteRuleToMaterialsTxt(part.normDiffuse, S.editRule, false) && S.applyAllParts) {
				for (const TargetPart& tp : S.parts) {
					if (tp.normDiffuse != part.normDiffuse && S.liveRulePaths.count(tp.normDiffuse)) {
						MaterialEditorBridge::ClearLiveRuleOverride(tp.normDiffuse);
						S.liveRulePaths.erase(tp.normDiffuse);
					}
				}
			}
		}
	}
}

void DrawEditorBody(bool insideFloating) {
	if (S.useEquippedWeapon && !S.modal.openRequested && !ImGui::IsPopupOpen("Confirm Overwrite##mat_ed_overwrite"))
		RefreshEquippedWeapon(false);

	// 1. Target Selection Row
	if (ImGui::Checkbox("Select Equipped Weapon##mated_eq", &S.useEquippedWeapon)) {
		if (S.useEquippedWeapon) {
			S.picking = false;
			RefreshEquippedWeapon(true);
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Pick Object in Scene##mated_pick")) {
		S.useEquippedWeapon = false;
		S.picking = true;
		S.pickSkipFrames = 2;
		S.menuHiddenForPick = true;
	}
	ImGui::SameLine();
	if (ImGui::SmallButton(insideFloating ? "Dock in Menu##mated_dock" : "Pop Out##mated_pop")) {
		S.detachedWindow = !insideFloating;
	}

	if (S.parts.empty()) {
		ImGui::Spacing();
		ImGui::TextDisabled("%s", S.useEquippedWeapon
			? "No equipped first-person weapon geometry found. Draw a weapon or click 'Pick Object in Scene'."
			: "Check 'Select Equipped Weapon' or click 'Pick Object in Scene' to inspect and edit PBR materials.");
		return;
	}

	ImGui::Text("Target: %s (%d texture%s)", S.objectLabel.c_str(), (int)S.parts.size(), S.parts.size() == 1 ? "" : "s");

	// Part / texture dropdown
	if (S.selectedPartIdx >= (int)S.parts.size()) S.selectedPartIdx = 0;
	// UNOFFICIAL 2026-12-08: mesh names go through PartLabel: ImGui stops drawing a label at "##" and a line break pushes it out of
	// the box (owner: the drop-down stayed blank for the equipped weapon while the Diffuse line below showed its texture).
	auto PartLabel = [](const TargetPart& part, bool fullPath) {
		std::string name = part.meshName;
		for (char& c : name) if ((unsigned char)c < 32) c = ' ';
		for (size_t at = name.find("##"); at != std::string::npos; at = name.find("##", at)) name.replace(at, 2, "# ");
		const size_t first = name.find_first_not_of(' ');
		name = first == std::string::npos ? std::string() : name.substr(first);
		if (name.empty()) name = "(unnamed)";
		std::string path = fullPath ? part.normDiffuse : FileNameOf(part.normDiffuse);
		for (size_t at = path.find("##"); at != std::string::npos; at = path.find("##", at)) path.replace(at, 2, "# ");
		return name + "  [" + path + "]";
	};
	std::string previewLabel = PartLabel(S.parts[S.selectedPartIdx], false);
	ImGui::SetNextItemWidth(-1.0f);
	if (ImGui::BeginCombo("##mated_part", previewLabel.c_str())) {
		for (int i = 0; i < (int)S.parts.size(); ++i) {
			const bool isSel = (i == S.selectedPartIdx);
			std::string item = PartLabel(S.parts[i], true);
			ImGui::PushID(i);
			const bool picked = ImGui::Selectable(item.c_str(), isSel);
			ImGui::PopID();
			if (picked) {
				S.selectedPartIdx = i;
				S.loadedRmaosPath.clear();
				SyncStateForSelectedPart();
			}
			if (isSel) ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	}
	const TargetPart& curPart = S.parts[S.selectedPartIdx];
	ImGui::TextDisabled("Diffuse: %s", curPart.normDiffuse.c_str());

	if (S.parts.size() > 1) {
		ImGui::Checkbox("Apply live Material Rules to all parts of this object##mated_all", &S.applyAllParts);
	}

	ImGui::Spacing();
	if (ImGui::BeginTabBar("##mated_tabs")) {
		if (ImGui::BeginTabItem("_rmaos.dds Map Tuner & Saver")) {
			S.editorTab = 0;
			DrawRmaosTunerTab(curPart);
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Material Rules (VegasShaders.materials.txt)")) {
			S.editorTab = 1;
			DrawMaterialRulesTab(curPart);
			ImGui::EndTabItem();
		}
		ImGui::EndTabBar();
	}

	if (!S.statusMsg.empty() && NowMs() < S.statusUntilMs) {
		ImGui::Spacing();
		ImGui::TextColored(S.statusIsError ? ImVec4(1.0f, 0.4f, 0.35f, 1.0f) : ImVec4(0.45f, 0.92f, 0.55f, 1.0f),
			"%s", S.statusMsg.c_str());
	}
}

} // namespace

// ---- Public Interface --------------------------------------------------------------------------------------------------------

void DrawPanel() {
	ImGui::PushID("MaterialEditorPanel");
	if (S.detachedWindow) {
		ImGui::TextDisabled("Material & Map Editor is popped out into a floating window.");
		ImGui::SameLine();
		if (ImGui::SmallButton("Dock Back Here")) S.detachedWindow = false;
	} else {
		DrawEditorBody(false);
	}
	ImGui::PopID();
}

void DrawOverlayAndFloating() {
	if (S.picking) {
		ImDrawList* dl = ImGui::GetForegroundDrawList();
		const ImGuiIO& io = ImGui::GetIO();
		const char* banner = (NowMs() < S.pickFailMsgUntilMs)
			? "No editable object under cursor - Left-click an object  |  Right-click / ESC to cancel"
			: "PBR Scene Pick Mode - Left-click any object in the world  |  Right-click / ESC to cancel";
		const ImVec2 sz = ImGui::CalcTextSize(banner);
		const float cx = io.DisplaySize.x * 0.5f;
		dl->AddRectFilled(ImVec2(cx - sz.x * 0.5f - 16.0f, 18.0f), ImVec2(cx + sz.x * 0.5f + 16.0f, 44.0f),
			IM_COL32(14, 18, 24, 225), 6.0f);
		dl->AddRect(ImVec2(cx - sz.x * 0.5f - 16.0f, 18.0f), ImVec2(cx + sz.x * 0.5f + 16.0f, 44.0f),
			IM_COL32(235, 195, 95, 220), 6.0f);
		dl->AddText(ImVec2(cx - sz.x * 0.5f, 24.0f), IM_COL32(245, 232, 185, 255), banner);

		// Crosshair highlight at cursor
		dl->AddCircle(io.MousePos, 9.0f, IM_COL32(245, 210, 100, 230), 20, 1.5f);

		if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
			S.picking = false;
			S.menuHiddenForPick = false;
			return;
		}
		if (S.pickSkipFrames > 0) {
			S.pickSkipFrames--;
			return;
		}
		if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !io.WantCaptureMouse) {
			if (TryPickSceneObjectUnderCursor()) {
				S.picking = false;
				S.menuHiddenForPick = false;
				SyncStateForSelectedPart();
				SetStatus("Picked object: " + S.objectLabel);
			} else {
				S.pickFailMsgUntilMs = NowMs() + 2000.0;
			}
		}
		return;
	}

	if (S.detachedWindow) {
		ImGui::SetNextWindowSize(ImVec2(480.0f, 520.0f), ImGuiCond_FirstUseEver);
		bool open = true;
		if (ImGui::Begin("PBR Material & Map Editor###NVR_MaterialEditor", &open)) {
			DrawEditorBody(true);
		}
		ImGui::End();
		if (!open) S.detachedWindow = false;
	}

	DrawOverwriteConfirmationModal();
}

bool IsPicking() {
	return S.picking;
}

bool IsDetached() {
	return S.detachedWindow;
}

void OnDeviceLost() {
	MaterialEditorBridge::ClearAllLiveRmaosPreviews();
	S.livePreviewPaths.clear();
	S.rmaosPreviewActive = false;
	for (TargetPart& tp : S.parts) tp.ReleaseTex();
	for (auto& kv : S.previewGpuByPath) {
		if (kv.second.tex) kv.second.tex->Release();
	}
	S.previewGpuByPath.clear();
	if (S.copyPs) { S.copyPs->Release(); S.copyPs = nullptr; }
	if (S.copyStateBlock) { S.copyStateBlock->Release(); S.copyStateBlock = nullptr; }
}

} // namespace MaterialEditor
