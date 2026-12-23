#pragma once

#include "ShaderTemplate.h"
#include <mutex>
#include <unordered_set>
#include <atomic>	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x): ShaderOwnership::Gen
#include "LeanHooks.h"	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x): ShaderOwnership::OursLean

// How LoadShader treats the compiled-shader cache.
enum ShaderCompileType { AlwaysOff, AlwaysOn, RecompileChanged, RecompileInMenu, RecompileAbsent };

// One constant or sampler a shader reads, as found in its constant table.
class ShaderValue {
public:
	ShaderValue() {}
	virtual ~ShaderValue() {}

	std::string	Name;
	UInt32		RegisterIndex, RegisterCount;
};

// A float/vector constant; Value points at the CPU-side data it is fed from.
class ShaderFloatValue : public ShaderValue {
public:
	ShaderFloatValue() : Value(nullptr) {}
	~ShaderFloatValue() override {}

	void				GetValueFromConstantTable();	// fills Value from the current effect/shader constants

	D3DXVECTOR4*		Value;	D3DXPARAMETER_TYPE Type;
};

// A sampler; Texture is resolved from TexturePath or the TESR_ name.
class ShaderTextureValue : public ShaderValue {
public:
	ShaderTextureValue() : Texture(nullptr) {}
	~ShaderTextureValue() override { delete Texture; Texture = nullptr; }
	ShaderTextureValue(const ShaderTextureValue&) = delete;
	ShaderTextureValue& operator=(const ShaderTextureValue&) = delete;

	void				GetSamplerStateString(ID3DXBuffer* Source, UINT32 SamplerIndex);	void GetTextureRecord();

	std::string							SamplerString, TexturePath;
	TextureRecord*						Texture;	TextureRecord::TextureRecordType Type;
};

// Shared part of game-shader records and effect records: their constant/sampler tables.
class ShaderProgram {
public:
	ShaderProgram();
	virtual ~ShaderProgram();

	virtual void			SetCT() = 0;
	virtual void			CreateCT(ID3DXBuffer* Source, ID3DXConstantTable* Table) = 0;

	static void				ReportError(HRESULT Hr);
	static bool				FileExists(const char* FilePath);
	static bool				CheckPreprocessResult(const char* CachedPath, ID3DXBuffer* Source);
	static std::string		PortableSource(ID3DXBuffer* Source);
	static uint64_t			HashBinary(const void* Data, size_t Size);
	static std::string		FormatSidecarWithHash(const std::string& SourceText, const void* BinData, size_t BinSize);
	static bool				ParseSidecarHash(const std::string& Cached, std::string& OutSourceText, uint64_t& OutHash, size_t& OutSize);
	static bool				WriteCachePair(const std::string& BinaryPath, const void* BinData, size_t BinSize, const std::string& PreprocessedPath, const std::string& SourceText);
	static bool				CheckCacheEntry(const char* PreprocessedPath, const char* BinaryPath, const std::string& ExpectedText, bool RequireShaderShape = false, ID3DXBuffer** OutBinary = nullptr);
	// UNOFFICIAL 2026-11-10 shipped shader cache (ShaderRecord.cpp): a stale or missing cache entry is filled from the release's own
	// read-only copy (...\CacheShipped\) when that one was made from exactly this source. True = the cache entry is now fresh.
	static bool				SeedFromShipped(const char* PreprocessedPath, const char* CompiledPath, const std::string& Text, bool RequireShaderShape = false);
	static long				ShippedSeeds();
	// UNOFFICIAL 2026-11-16: makes every missing level of a folder path (CreateDirectoryA makes only the last one).
	static void				CreateFolders(const std::string& Path);
	// UNOFFICIAL 2026-11-17 fast-restart (ShaderRecord.cpp): a record with the clouds' lookup that did not compile is remembered by its exact
	// preprocessed text (<cache entry>.hlsl.nocloud), so the next start goes straight to its build without the lookup.
	static bool				KnownCloudFailure(const std::string& PreprocessedPath, ID3DXBuffer* Source);
	static void				NoteCloudFailure(const std::string& PreprocessedPath, ID3DXBuffer* Source);
	// UNOFFICIAL 2026-11-24 fd-complete (docs/next/FD-COMPLETE.md P3): any record whose compile FAILED with a compiler error is remembered the
	// same way (<cache entry>.hlsl.failed: a header line, then the exact text), so the next start does not spend seconds compiling the same
	// text again (players: the outdoor glass records' NoCloud builds, 5 s each at every start). 0 = not known, 1 = failed, 2 = failed out of
	// temp registers (X4505: the fallback ladders read that). Any change to the text (a setting, a new build) compiles it again.
	static int				KnownFailure(const std::string& PreprocessedPath, ID3DXBuffer* Source);
	static void				NoteFailure(const std::string& PreprocessedPath, ID3DXBuffer* Source, const char* Messages);

	// Drops the cached IDirect3DTexture9* for a named sampler so that SetCT re-resolves it
	// on the next draw. MUST be called on every consumer of a texture that is released and
	// recreated -- see ShaderManager::ClearShaderSamplers. Lives on ShaderProgram rather
	// than EffectRecord because game shaders need it too.
	void					ClearSampler(const char* SamplerName, size_t NameLength);
	static void				ClearAllSamplers(const char* SamplerName, size_t NameLength);
	static void				ForgetAllTexture(IDirect3DBaseTexture9* Texture);

	// Tables built by CreateCT: an array and its length for each kind.
	ShaderFloatValue*		FloatShaderValues;		UInt32 FloatShaderValuesCount;
	ShaderTextureValue*		TextureShaderValues;	UInt32 TextureShaderValuesCount;
};

// A replacement for one of the game's own vertex/pixel shaders.
class ShaderRecord : public ShaderProgram {
public:
	ShaderRecord();
	~ShaderRecord() override;

	void					SetCT() override;
	void					CreateCT(ID3DXBuffer* Source, ID3DXConstantTable* Table) override;
	virtual void			SetShaderConstantF(UInt32 FirstRegister, D3DXVECTOR4* Data, UInt32 Count) = 0;

	// CacheSubPath: the cache subfolder when it is not SubPath (an Interior record compiled from the main source);
	// Overrides: defines that win over the global ones ShaderRecord adds (NULL-terminated).
	static void				BuildDefines(ShaderTemplate& Template, const D3DXMACRO* Overrides);	// UNOFFICIAL: the defines LoadShader compiles with
	static ShaderRecord*	LoadShader(const char* Name, const char* SubPath, ShaderTemplate Template = ShaderTemplate{},
		const char* CacheSubPath = nullptr, const D3DXMACRO* Overrides = nullptr);
	static void				LogCompileTimes();	// UNOFFICIAL 2026-11-11: once, the start's slowest game-shader compiles (ShaderPrecompile.h; log only)

	const char*				Name;
	bool					HasRenderedBuffer, HasDepthBuffer;
	bool					HasTerrainBlendDepth = false;	// UNOFFICIAL: the land shaders with terrain blending compiled in (Terrain.h)
	bool					IsLand = false;			// 2026-11-12 compiled from TerrainTemplate (Puddles ObjectPuddles off, TerrainBlend compute gate)
	bool					HasDisplaceDepth = false;		// UNOFFICIAL 2026-10-27: land pixel shaders with displacement ObjectBlend's s6 (Terrain.h)
	bool					ClearSamplers;
	bool					PointShadowForward = false;	// UNOFFICIAL: compiled with INTERIOR_SHADOWS (PointShadowForward.h)
	bool					IsLandLight = false;			// UNOFFICIAL 2026-10-25: a land pixel shader reading the game's SunDir in c18 (LandLight.h)
	bool					CloudSunReg = false;
	bool					CloudSunFoliage = false;		// UNOFFICIAL 2026-11-16 fast-restart: ... and it is a grass or SpeedTree leaf pixel shader (its strength follows PlantShadows)			// UNOFFICIAL 2026-11-04 ForwardCloudShadows: declares NVR_CloudSun (c169, pixel) or NVR_CloudSunVS (c240-c241, vertex)
	unsigned char			DisplaceFamily = 0;			// UNOFFICIAL 2026-10-28: registered for tessellation under this family (DxvkCompute::DisplaceBind)
};

class ShaderRecordVertex : public ShaderRecord {
public:
	ShaderRecordVertex(const char* RecordName);
	~ShaderRecordVertex() override;

	void					SetShaderConstantF(UInt32 FirstRegister, D3DXVECTOR4* Data, UInt32 Count) override;

	IDirect3DVertexShader9*	ShaderHandle;
};

class ShaderRecordPixel : public ShaderRecord {
public:
	ShaderRecordPixel(const char* RecordName);
	~ShaderRecordPixel() override;

	void					SetShaderConstantF(UInt32 FirstRegister, D3DXVECTOR4* Data, UInt32 Count) override;
	int						PuddleDataRegister();	// 2026-11-12 TESR_PuddleData's register in this record, -1 none (cached)

	IDirect3DPixelShader9*	ShaderHandle;
	int						PuddleDataReg = -2;		// -2 not looked up yet

	static ShaderRecordPixel* Current;	// 2026-11-12 the record NiD3DPixelShaderEx::SetupShader put on the device last (null: the game's shader)
};

// Index into NiD3D*ShaderEx::ShaderProg: which variant of a replaced game shader.
enum ShaderRecordType { Default, Exterior, Interior };

// The game's shader objects, extended with our replacement records (members live in GameNi.h).
class NiD3DVertexShaderEx : public NiD3DVertexShader {
public:
	void					SetupShader(IDirect3DVertexShader9* BoundHandle);
	void					DisposeShader();
	ShaderRecordVertex*		GetShaderRecord(ShaderRecordType Variant);
	static void __fastcall	Free(NiD3DVertexShaderEx* Shader);
};

// UNOFFICIAL 2026-10-22 MarkShaders (test only, ShaderRecord.cpp NiD3DPixelShaderEx::SetupShader): SLS pixel shader range drawn magenta; 0 = off.
inline int MarkShadersFrom = 0, MarkShadersTo = 0, MarkShadersFamily = 0, MarkShadersVanilla = 0, MarkShadersVsFrom = 0, MarkShadersVsTo = 0;
// UNOFFICIAL 2026-10-27 [Shaders.PBR.Main] GameShaderEyes (SetShadersHook, Render.cpp): eyeballs drawn with the game's own shaders.
inline bool GameShaderEyes = true;
// UNOFFICIAL 2026-11-09 [Shaders.PBR.Main] EyeShaderOld (A/B, Render.cpp GameEyes): true = the eyes as before 11-09 (the game's own shaders
// while LinearScene is off, the mod's ordinary object shader while it is on); false (default) = the eye variant (ObjectTemplate.hlsl NVR_EYE).
inline bool EyeShaderOld = false;
// UNOFFICIAL 2026-11-09 [Shaders.PBR.Main] GameShadersInMenus (SetShadersHook, Render.cpp): 3D menu views (casino tables, slots,
// caravan, lockpick, character creation / surgery, etc.) drawn with the game's own shaders (Pip-Boy kept on PBR).
inline bool GameShadersInMenus = true;
// UNOFFICIAL 2026-11-21: TESMain::DrawWorldMenu3D call hook active (Render.cpp Menu3DGuard).
inline bool Menu3DGuardInstalled = false;

// 2026-11-03 (white env-mapped objects with Real Time Reflections, three testers): NVR keeps its own fields INSIDE the game's shader
// objects (Enabled, ShaderProg[3], ShaderHandleBackup: GameNi.h NiD3DShaderProgram), filled in by the CreateVertexShader /
// CreatePixelShader hooks (ShaderIO.cpp PrepareNewShader). A shader another plugin makes some other way -- Real Time Reflections
// swaps its own env-map pixel shaders (made through Fallout Shader Loader) into the game's passes -- never went through them, so
// those slots hold whatever the game keeps there: SetupShader copied that "backup" over the real handle on every draw (NVR on or
// off), and the env pass drew with no pixel shader (flat white). Only shaders this plugin prepared are touched now; any other one
// is left exactly as its owner set it, and named once in the log.
namespace ShaderOwnership {
	inline std::unordered_set<const void*> Prepared;
	inline std::mutex Lock;
	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x, bind-name-flags-and-handle-sets (c), its ShaderOwnership part): Prepared's generation,
	// moved under Lock by every change of Prepared (whatever LeanHooks is: a new atomic only), so a slot of OursLean taken at generation g
	// holds Prepared's answer for as long as the generation is g.
	inline std::atomic<unsigned> Gen{ 1 };
	inline void Mark(const void* shader) { std::lock_guard<std::mutex> hold(Lock); Prepared.insert(shader); Gen.fetch_add(1, std::memory_order_release); }
	inline void Forget(const void* shader) { std::lock_guard<std::mutex> hold(Lock); Prepared.erase(shader); Gen.fetch_add(1, std::memory_order_release); }
	inline bool Ours(const void* shader) { std::lock_guard<std::mutex> hold(Lock); return Prepared.count(shader) != 0; }
	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x): Ours through a direct-mapped table of the frame thread's (keyed by the shader OBJECT,
	// tagged with Gen as read under Lock with the answer): a slot whose shader and generation match answers without the lock and the set;
	// a miss asks under Lock as Ours does. Only the frame thread reads or writes the table (MaySetUp below); the Free hooks keep Ours.
	struct OursSlot { const void* shader; unsigned gen; bool ours; };
	inline OursSlot OursSlots[4096] = {};
	inline bool OursLean(const void* shader) {
		OursSlot& slot = OursSlots[((unsigned)(((uintptr_t)shader >> 4) * 2654435761u)) >> 20];
		if (slot.shader == shader && slot.gen == Gen.load(std::memory_order_acquire)) {
			if (LeanHooks::Sample(LeanHooks::CheckOwner)) LeanHooks::Count(LeanHooks::CheckOwner, slot.ours == Ours(shader));
			return slot.ours;
		}
		bool ours; unsigned gen;
		{ std::lock_guard<std::mutex> hold(Lock); ours = Prepared.count(shader) != 0; gen = Gen.load(std::memory_order_relaxed); }
		slot.shader = shader; slot.gen = gen; slot.ours = ours;
		return ours;
	}
	// true when NVR may set this shader up; false (named in the log the first time) for another plugin's
	inline bool MaySetUp(const void* shader, const char* kind) {
		if (LeanHooks::On && LeanHooks::OnFrameThread() ? OursLean(shader) : Ours(shader)) return true;	// (2026-11-30 LeanHooks: OursLean = Ours)
		static std::unordered_set<const void*> named;
		if (named.size() < 64 && named.insert(shader).second)
			Logger::Log("UNOFFICIAL shaders: a %s shader Vegas Shaders did not make is in a game pass (another plugin's, e.g. Real Time Reflections): left as its owner set it", kind);
		return false;
	}
}

class NiD3DPixelShaderEx : public NiD3DPixelShader {
public:
	void					SetupShader(IDirect3DPixelShader9* BoundHandle);
	void					DisposeShader();
	ShaderRecordPixel*		GetShaderRecord(ShaderRecordType Variant);
	static void __fastcall	Free(NiD3DPixelShaderEx* Shader);
};