#include "ShaderRecord.h"	// (also reached through Framework.h; kept for the IDE)
#include "../effects/Puddles/PuddleMap.h"	// 2026-11-12 Puddles map mode
#include "FrameWorker.h"	// UNOFFICIAL 2026-11-03 SkyOnWorker (SetCT joins the sky's projection)
#include "LinearSceneShaders.h"	// UNOFFICIAL 2026-10-28 LinearScene
#include "CapturedNormals.h"	// UNOFFICIAL 2026-10-28 CapturedNormals
#include "DisplaceHeight.h"	// UNOFFICIAL 2026-11-01 SameHeight
#include "DxvkCompute.h"	// UNOFFICIAL 2026-10-24 (NVR DXVK phase 2)
#include "MixCheck.h"	// UNOFFICIAL 2026-10-30 NvrDxvkMixCheck
#include <atomic>
#include "PointShadowForward.h"
#include "ManyLamps.h"	// UNOFFICIAL 2026-10-27 ManyLampsOnePass
#include "DeferredLamps.h"	// UNOFFICIAL 2026-10-31 DeferredLamps
#include "DeferredRenderer.h"	// UNOFFICIAL 2026-11-14 full deferred renderer phase 2
#include "DeferredSkin.h"	// UNOFFICIAL 2026-11-15 full deferred renderer phase 4 skin ([Main.Main.Quality] DeferredSkin)
#include "DeferredTransparents.h"	// UNOFFICIAL 2026-11-15 forward+ for the blended list
#include "DeferredDistant.h"	// UNOFFICIAL 2026-11-14 DeferredDistant (DISTANT_GBUFFER for the far land)
#include "LandLamps.h"	// UNOFFICIAL 2026-10-30 LandAllLamps
#include "ShaderPrecompile.h"
#include "LateInteriors.h"	// UNOFFICIAL 2026-11-16 fast-restart (a freed shader leaves the late list)
#include "TestTools.h"	// NVR_TEST_TOOLS (FailShaders)
#include "RegisterClash.h"	// UNOFFICIAL 2026-10-31 register-clash guard (X4500)
#include <unordered_set>	// SetCT's once-only "not bound" notes
#include "GpuProfiler.h"
#include "LinearPreDecode.h"	// UNOFFICIAL 2026-10-17
#include "ReflMaterial.h"	// UNOFFICIAL 2026-10-20 MaterialAware reflections
#include "AlphaHash.h"	// UNOFFICIAL 2026-11-03 SmoothCutouts (ALPHA_HASH_ON)
#include "LandLight.h"	// UNOFFICIAL 2026-10-25 (SunFar)
#include "ForwardCloudShadows.h"	// UNOFFICIAL 2026-11-04 ForwardCloudShadows (FORWARD_CLOUD_SHADOWS)
#include "ShaderFallback.h"	// UNOFFICIAL 2026-11-12 ShaderFallback (a family too long for the driver goes without optional features)
#include "RtSunShadows.h"	// UNOFFICIAL 2026-11-13 RT sun shadows' ForwardLookup (RT_SUN_FORWARD)
#include "SunFadeDeferred.h"	// UNOFFICIAL 2026-11-15 fd-smoothsun (the forward records' SUN_CROSSFADE)
#include "GameShaderPairs.h"	// UNOFFICIAL 2026-11-13 GameShaderPairs (a freed shader leaves its list of the game's shaders)
// Small helpers for the shader loader: a template's define list is searched by name, and a held interface
// is released and cleared in one step.
namespace {
template <typename Element>
void freeArray(Element*& array) {
	delete[] array;
	array = nullptr;
}

// The Definition of the last of the template's defines named Name (null when there is none, or the last has none).
const char* lastDefinition(const ShaderTemplate& Template, const char* Name) {
	const char* found = nullptr;
	for (int d = 0; d < ShaderTemplate::kMaxDefines - 1 && Template.Defines[d].Name; d++)
		if (!strcmp(Template.Defines[d].Name, Name)) found = Template.Defines[d].Definition;
	return found;
}

bool isOne(const char* definition) {
	return definition && !strcmp(definition, "1");
}

bool hasDefine(const ShaderTemplate& Template, const char* Name) {
	for (int d = 0; d < ShaderTemplate::kMaxDefines - 1 && Template.Defines[d].Name; d++)
		if (!strcmp(Template.Defines[d].Name, Name)) return true;
	return false;
}

// UNOFFICIAL 2026-11-16 fast-restart (core/ForwardCloudShadows.h): the preprocessed source holds the clouds' lookup (Includes/Shadow.hlsl
// NVR_CloudSun, the land's NvrCloudSun, TerrainTemplate's vertex NVR_CloudSunVS, DeferredSun's): compiled into every outdoor record now.
bool cloudCodeIn(ID3DXBuffer* source) {
	if (!source) return false;
	const char* text = (const char*)source->GetBufferPointer();
	const char* end = text + source->GetBufferSize();
	static const char key[] = "NVR_CloudSun";
	static const char land[] = "NvrCloudSun";
	return std::search(text, end, key, key + sizeof(key) - 1) != end || std::search(text, end, land, land + sizeof(land) - 1) != end;
}
bool overridesName(const D3DXMACRO* overrides, const char* name) {
	for (const D3DXMACRO* o = overrides; o && o->Name; o++) if (!strcmp(o->Name, name)) return true;
	return false;
}

// Logs the compiler's messages and gives them to RegisterClash (null: nothing).
void logCompilerMessages(ID3DXBuffer* messages, const char* shaderName) {
	if (!messages) return;
	Logger::Log("%s", (char*)messages->GetBufferPointer());	// (2026-11-17: as text, not as the format: the messages quote the shader file)
	RegisterClash::Check(shaderName, (const char*)messages->GetBufferPointer());
}

// Tracks every live ShaderProgram (game collections, standalone deferred/forward+ records, and effects)
// so texture parking/recreation clears every raw cached pointer, not only ShaderCollection::ShaderProg[0..2].
struct ProgramRegistry {
	std::mutex mtx;
	std::unordered_set<ShaderProgram*> live;
};
ProgramRegistry& livePrograms() {
	static ProgramRegistry* reg = new ProgramRegistry();
	return *reg;
}
}

ShaderProgram::ShaderProgram() : FloatShaderValues(nullptr), FloatShaderValuesCount(0), TextureShaderValues(nullptr), TextureShaderValuesCount(0) {
	std::lock_guard<std::mutex> lock(livePrograms().mtx);
	livePrograms().live.insert(this);
}

ShaderProgram::~ShaderProgram() {
	{
		std::lock_guard<std::mutex> lock(livePrograms().mtx);
		livePrograms().live.erase(this);
	}
	freeArray(FloatShaderValues);
	freeArray(TextureShaderValues);
}


ShaderRecord::ShaderRecord() : HasRenderedBuffer(false), HasDepthBuffer(false), ClearSamplers(true) {}
ShaderRecord::~ShaderRecord() = default;

/*
 * Forgets a named sampler's bound texture, so the next SetCT resolves it again.
 *
 * A TextureRecord keeps a raw texture pointer and SetCT binds only while that pointer is null. A texture that was
 * released and recreated would otherwise stay dangling in each consumer, so every consumer is cleared one by one
 * (each ShaderTextureValue has its own TextureRecord; there is nothing shared to reset).
 */
void ShaderProgram::ClearSampler(const char* SamplerName, size_t NameLength) {
	for (UInt32 i = 0; i < TextureShaderValuesCount; i++) {
		ShaderTextureValue& slot = TextureShaderValues[i];
		// GetTextureRecord bails without assigning Texture when the sampler type is
		// unrecognised, so this can legitimately be null.
		if (!slot.Texture) continue;
		if (slot.Name.size() + 1 >= NameLength && memcmp(slot.Name.c_str(), SamplerName, NameLength) == 0 && slot.Texture->Texture) slot.Texture->Texture = nullptr;
	}
}

void ShaderProgram::ClearAllSamplers(const char* SamplerName, size_t NameLength) {
	if (!SamplerName || !NameLength) return;
	std::lock_guard<std::mutex> lock(livePrograms().mtx);
	for (ShaderProgram* program : livePrograms().live)
		if (program) program->ClearSampler(SamplerName, NameLength);
}

void ShaderProgram::ForgetAllTexture(IDirect3DBaseTexture9* Texture) {
	if (!Texture) return;
	std::lock_guard<std::mutex> lock(livePrograms().mtx);
	for (ShaderProgram* program : livePrograms().live) {
		if (!program) continue;
		for (UInt32 i = 0; i < program->TextureShaderValuesCount; i++) {
			TextureRecord* record = program->TextureShaderValues[i].Texture;
			if (record && record->Texture == Texture) record->Texture = nullptr;
		}
	}
}

void ShaderProgram::ReportError(HRESULT Hr) {
	static const struct { HRESULT code; const char* text; } kErrorTexts[] = {
		{ E_ABORT, "Operation aborted" }, { E_ACCESSDENIED, "Access Denied" }, { E_FAIL, "Operation Failed" },
		{ E_HANDLE, "Handle invalid" }, { E_INVALIDARG, "Argument invalid" }, { E_NOINTERFACE, "Interface invalid" },
		{ E_NOTIMPL, "Not implemented" }, { E_OUTOFMEMORY, "Out of memory" }, { E_POINTER, "Invalid pointer" },
		{ E_UNEXPECTED, "Unexpected fail" },
	};
	for (const auto& entry : kErrorTexts)
		if (Hr == entry.code) Logger::Log("%s", entry.text);
}

/*
* Whether a file is there.
*/
bool ShaderProgram::FileExists(const char* FilePath) {
	WIN32_FILE_ATTRIBUTE_DATA info = {};
	return GetFileAttributesExA(FilePath, GetFileExInfoStandard, &info) != 0;
}

/*
* True when the cached preprocessed source is present and equal to this build's.
*/
// UNOFFICIAL 2026-11-17 fast-restart (the bench, heavy settings: Wetness Effects, Puddles, MicroShadow and Terrain Blending): a record that runs
// out of temp registers with the clouds' lookup compiled in (X4505) was compiled twice (default flags, PREFER_FLOW_CONTROL) and failed again
// at EVERY start, about 5 s each on the main thread, before its build without the lookup loaded from the cache (NoCloud): a minute and more
// per start with those settings. The failing text is written next to the cache entry; while the record's text is exactly that, LoadShader
// and the compile workers go straight to the build without the lookup. Any change to the text (a setting, a new build) compiles it again.
bool ShaderProgram::KnownCloudFailure(const std::string& PreprocessedPath, ID3DXBuffer* Source) {
	return cloudCodeIn(Source) && CheckPreprocessResult((PreprocessedPath + ".nocloud").c_str(), Source);
}
void ShaderProgram::NoteCloudFailure(const std::string& PreprocessedPath, ID3DXBuffer* Source) {
	if (!cloudCodeIn(Source)) return;
	std::ofstream file(PreprocessedPath + ".nocloud", std::ios::out | std::ios::binary);
	const std::string portable = PortableSource(Source);
	file.write(portable.data(), portable.size());
}

// UNOFFICIAL 2026-11-24 fd-complete (ShaderRecord.h): a failed compile remembered by its exact text. Only a real compiler error is
// remembered ("error X...": not an empty message, as an out-of-memory D3DX call in a crowded 32-bit address space can give), never the
// register clash X4500 (RegisterClash handles that one at every start).
static const char* const kFailHeader[3] = { nullptr, "VSFAIL 1\n", "VSFAIL 2\n" };
int ShaderProgram::KnownFailure(const std::string& PreprocessedPath, ID3DXBuffer* Source) {
	if (!Source) return 0;
	std::ifstream file(PreprocessedPath + ".failed", std::ios::in | std::ios::binary);
	if (!file.is_open()) return 0;
	const std::string cached((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	for (int kind = 1; kind <= 2; kind++) {
		const size_t n = strlen(kFailHeader[kind]);
		if (cached.size() > n && !cached.compare(0, n, kFailHeader[kind]) && !cached.compare(n, std::string::npos, PortableSource(Source))) return kind;
	}
	return 0;
}
void ShaderProgram::NoteFailure(const std::string& PreprocessedPath, ID3DXBuffer* Source, const char* Messages) {
	if (!Source || !Messages || !strstr(Messages, "error X") || strstr(Messages, "X4500")) return;
	const int kind = strstr(Messages, "X4505") ? 2 : 1;
	std::ofstream file(PreprocessedPath + ".failed", std::ios::out | std::ios::binary);
	file << kFailHeader[kind];
	const std::string portable = PortableSource(Source);
	file.write(portable.data(), portable.size());
}

static bool HasValidShaderShape(const void* bytes, size_t size) {
	if (!bytes || size < 8 || (size & 3)) return false;
	DWORD first = 0, last = 0;
	memcpy(&first, bytes, 4);
	memcpy(&last, (const char*)bytes + size - 4, 4);
	return ((first >> 16) == 0xFFFF || (first >> 16) == 0xFFFE) && last == 0x0000FFFF;
}

uint64_t ShaderProgram::HashBinary(const void* Data, size_t Size) {
	uint64_t h = 14695981039346656037ULL;
	const uint8_t* p = static_cast<const uint8_t*>(Data);
	for (size_t i = 0; i < Size; i++) {
		h ^= p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

std::string ShaderProgram::FormatSidecarWithHash(const std::string& SourceText, const void* BinData, size_t BinSize) {
	char trailer[64];
	sprintf_s(trailer, "\n// VS_BIN_HASH: %016llX %zu\n",
		static_cast<unsigned long long>(HashBinary(BinData, BinSize)), BinSize);
	return SourceText + trailer;
}

bool ShaderProgram::ParseSidecarHash(const std::string& Cached, std::string& OutSourceText, uint64_t& OutHash, size_t& OutSize) {
	static const char* const kTag = "\n// VS_BIN_HASH: ";
	static const size_t kTagLen = 17;
	if (Cached.size() <= kTagLen + 18 || Cached.back() != '\n') return false;
	const size_t pos = Cached.rfind(kTag);
	if (pos == std::string::npos) return false;
	const size_t start = pos + kTagLen;
	const size_t end = Cached.size() - 1;
	if (end <= start + 17) return false;
	uint64_t hash = 0;
	for (size_t i = 0; i < 16; i++) {
		const char c = Cached[start + i];
		unsigned nibble = 0;
		if (c >= '0' && c <= '9') nibble = (unsigned)(c - '0');
		else if (c >= 'A' && c <= 'F') nibble = (unsigned)(c - 'A' + 10);
		else if (c >= 'a' && c <= 'f') nibble = (unsigned)(c - 'a' + 10);
		else return false;
		hash = (hash << 4) | nibble;
	}
	if (Cached[start + 16] != ' ') return false;
	size_t size = 0;
	if (start + 17 >= end) return false;
	for (size_t i = start + 17; i < end; i++) {
		const char c = Cached[i];
		if (c < '0' || c > '9') return false;
		const size_t next = size * 10 + (size_t)(c - '0');
		if (next < size) return false;
		size = next;
	}
	OutSourceText = Cached.substr(0, pos);
	OutHash = hash;
	OutSize = size;
	return true;
}

static bool WriteBytesChecked(const std::string& path, const void* data, size_t size) {
	if (!data || size == 0) return false;
	FILE* f = nullptr;
	if (fopen_s(&f, path.c_str(), "wb") != 0 || !f) return false;
	const size_t written = fwrite(data, 1, size, f);
	const bool flushed = fflush(f) == 0;
	const bool closed = fclose(f) == 0;
	return written == size && flushed && closed;
}

bool ShaderProgram::WriteCachePair(const std::string& BinaryPath, const void* BinData, size_t BinSize,
	const std::string& PreprocessedPath, const std::string& SourceText) {
	if (GetFileAttributesA(PreprocessedPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
		SetFileAttributesA(PreprocessedPath.c_str(), FILE_ATTRIBUTE_NORMAL);
		DeleteFileA(PreprocessedPath.c_str());
	}
	if (!WriteBytesChecked(BinaryPath, BinData, BinSize)) return false;
	const std::string sidecar = FormatSidecarWithHash(SourceText, BinData, BinSize);
	if (!WriteBytesChecked(PreprocessedPath, sidecar.data(), sidecar.size())) {
		SetFileAttributesA(PreprocessedPath.c_str(), FILE_ATTRIBUTE_NORMAL);
		DeleteFileA(PreprocessedPath.c_str());
		return false;
	}
	return true;
}

bool ShaderProgram::CheckCacheEntry(const char* PreprocessedPath, const char* BinaryPath,
	const std::string& ExpectedText, bool RequireShaderShape, ID3DXBuffer** OutBinary) {
	if (OutBinary) *OutBinary = nullptr;
	if (!PreprocessedPath || !BinaryPath || ExpectedText.empty()) return false;

	std::string cached;
	{
		std::ifstream file(PreprocessedPath, std::ios::in | std::ios::binary);
		if (!file.is_open()) return false;
		cached.assign((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	}
	std::string sourceText;
	uint64_t expectedHash = 0;
	size_t expectedSize = 0;
	if (!ParseSidecarHash(cached, sourceText, expectedHash, expectedSize)) return false;
	if (sourceText != ExpectedText || expectedSize == 0) return false;

	std::ifstream binFile(BinaryPath, std::ios::in | std::ios::binary | std::ios::ate);
	if (!binFile.is_open()) return false;
	const std::streamoff fileSize = binFile.tellg();
	if (fileSize <= 0 || static_cast<size_t>(fileSize) != expectedSize) return false;
	binFile.seekg(0, std::ios::beg);

	ID3DXBuffer* d3dxBuf = nullptr;
	std::vector<char> tmpBuf;
	char* dest = nullptr;
	if (OutBinary) {
		if (FAILED(D3DXCreateBuffer(static_cast<UINT>(expectedSize), &d3dxBuf)) || !d3dxBuf) return false;
		dest = static_cast<char*>(d3dxBuf->GetBufferPointer());
	}
	else {
		tmpBuf.resize(expectedSize);
		dest = tmpBuf.data();
	}
	binFile.read(dest, static_cast<std::streamsize>(expectedSize));
	const bool readOk = !binFile.fail() && static_cast<size_t>(binFile.gcount()) == expectedSize;
	binFile.close();

	if (!readOk || (RequireShaderShape && !HasValidShaderShape(dest, expectedSize)) ||
		HashBinary(dest, expectedSize) != expectedHash) {
		if (d3dxBuf) d3dxBuf->Release();
		return false;
	}
	if (OutBinary) *OutBinary = d3dxBuf;
	return true;
}

bool ShaderProgram::CheckPreprocessResult(const char* CachedPath, ID3DXBuffer* Source) {
	std::ifstream File(CachedPath, std::ios::in | std::ios::binary);
	if (!File.is_open()) return false;
	const std::string Cached((std::istreambuf_iterator<char>(File)), std::istreambuf_iterator<char>());
	return !Cached.empty() && Cached == PortableSource(Source);
}

// UNOFFICIAL 2026-11-10 shipped shader cache (players: "shader compiling takes 5 minutes"). Releases 1.0.2-1.0.7 shipped no cache, so the
// first start after every update compiled every shader (about 30 s on 12 threads, minutes on 4), and so did every start after a setting that
// changes the shaders was flipped and flipped back (one cache file per shader name). A release can now carry a second, read-only cache made
// with its default settings next to the live one: <Shaders or Effects>\CacheShipped\, the same layout as ...\Cache\. When the live entry
// is stale or missing and the shipped one was made from exactly this preprocessed source (the same text compare as the live cache: nothing
// is trusted by name or date), its two files are copied over the live entry and it loads as a cache hit. A separate folder because a mod
// manager's overwrite layer (MO2) keeps the player's old live cache on top of anything a release puts in ...\Cache\. No such folder (or
// renamed): nothing changes. Called from the compile worker threads too: each shader has its own files.
static std::atomic<long> gShippedSeeds{ 0 };
long ShaderProgram::ShippedSeeds() { return gShippedSeeds.load(); }

// UNOFFICIAL 2026-11-16: a cache sub-folder two levels deep (Cache\Deferred\Depth\, Cache\Deferred\Fit3\Past16Lit\) was never made,
// because CreateDirectoryA makes only the last level: the deferred passes compiled again at every start and their shipped cache
// entries could not be copied in. Every level of the path is made now (existing ones are left as they are).
void ShaderProgram::CreateFolders(const std::string& Path) {
	for (size_t at = Path.find_first_of("\\/"); at != std::string::npos; at = Path.find_first_of("\\/", at + 1))
		if (at > 0 && Path[at - 1] != ':') CreateDirectoryA(Path.substr(0, at).c_str(), NULL);
	CreateDirectoryA(Path.c_str(), NULL);
}
bool ShaderProgram::SeedFromShipped(const char* PreprocessedPath, const char* CompiledPath, const std::string& Text, bool RequireShaderShape) {
	auto shipped = [](const char* path) {
		std::string s = path;
		const size_t at = s.rfind("\\Cache\\");	// the last one (no cache sub-folder is called Cache; the game path above may hold one)
		if (at == std::string::npos) return std::string();
		s.replace(at, 7, "\\CacheShipped\\");
		return s;
	};
	const std::string pre = shipped(PreprocessedPath), bin = shipped(CompiledPath);
	if (pre.empty() || bin.empty() || Text.empty()) return false;
	std::string cached;
	{
		std::ifstream file(pre, std::ios::in | std::ios::binary);
		if (!file.is_open()) return false;
		cached.assign((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	}
	std::string shippedSource;
	uint64_t shippedHash = 0;
	size_t shippedSize = 0;
	const bool hasHash = ParseSidecarHash(cached, shippedSource, shippedHash, shippedSize);
	if (!hasHash) shippedSource = cached;
	if (shippedSource != Text) return false;

	std::ifstream binFile(bin, std::ios::in | std::ios::binary | std::ios::ate);
	if (!binFile.is_open()) return false;
	const std::streamoff binLen = binFile.tellg();
	if (binLen <= 0) return false;
	std::vector<char> binBytes(static_cast<size_t>(binLen));
	binFile.seekg(0, std::ios::beg);
	binFile.read(binBytes.data(), binLen);
	const bool binOk = !binFile.fail() && static_cast<size_t>(binFile.gcount()) == binBytes.size();
	binFile.close();
	if (!binOk) return false;
	if (RequireShaderShape && !HasValidShaderShape(binBytes.data(), binBytes.size())) return false;
	if (hasHash && (binBytes.size() != shippedSize || HashBinary(binBytes.data(), binBytes.size()) != shippedHash)) return false;

	if (!WriteCachePair(CompiledPath, binBytes.data(), binBytes.size(), PreprocessedPath, Text)) return false;
	SetFileAttributesA(CompiledPath, FILE_ATTRIBUTE_NORMAL); SetFileAttributesA(PreprocessedPath, FILE_ATTRIBUTE_NORMAL);
	gShippedSeeds++;
	return true;
}

// UNOFFICIAL: the preprocessed source as it is cached and compared. D3DX writes the full path of the top file into its
// #line directives, so a cache made in one game folder never matched another and everything compiled again; only the
// part of those paths from "\Data\" on is kept. That lets a release ship a ready cache (the compiled shaders do not depend
// on the path; the compiler itself still gets the full source, for its error messages).
std::string ShaderProgram::PortableSource(ID3DXBuffer* Source) {
	std::string Text((const char*)Source->GetBufferPointer(), Source->GetBufferSize());
	size_t At = 0;
	while ((At = Text.find("#line ", At)) != std::string::npos) {
		const size_t LineEnd = Text.find('\n', At);
		const size_t Open = Text.find('"', At);
		const size_t Close = Open == std::string::npos ? std::string::npos : Text.find('"', Open + 1);
		if (Open != std::string::npos && Close != std::string::npos && (LineEnd == std::string::npos || Close < LineEnd)) {
			std::string Path = Text.substr(Open + 1, Close - Open - 1);
			for (char& c : Path) c = (char)tolower((unsigned char)c);
			const size_t Data = Path.rfind("\\\\data\\\\");	// the path is C-escaped: two backslashes a separator
			if (Data != std::string::npos) Text.erase(Open + 1, Data + 2);
		}
		At += 6;
	}
	return Text;
}

// UNOFFICIAL 2026-11-12 ShaderFallback (core/ShaderFallback.h): once, before the first define list is made (BuildDefines calls it, so the
// parallel compile's job list already has the remembered drops). The memory's key is the whole define list as the settings alone give
// it (IgnoreDrops), plus this build: any setting that changes a shader, another cap, DXVK or a new build tries the full shaders again.
static void FallbackInit() {
	static bool started = false;
	if (started) return;
	started = true;	// (first: BuildDefines below comes back here)
	ShaderTemplate probe = {};
	ShaderFallback::IgnoreDrops = true;
	ShaderRecord::BuildDefines(probe, nullptr);
	ShaderFallback::IgnoreDrops = false;
	unsigned hash = 2166136261u;
	auto mix = [&hash](const char* text) {
		for (; text && *text; text++) hash = (hash ^ (unsigned char)*text) * 16777619u;
		hash = (hash ^ 0xFFu) * 16777619u;
	};
	for (int d = 0; d < ShaderTemplate::kMaxDefines - 1 && probe.Defines[d].Name; d++) { mix(probe.Defines[d].Name); mix(probe.Defines[d].Definition); }
	mix(__DATE__ " " __TIME__);
	ShaderFallback::Init(hash, std::string(ShadersPath) + "Cache\\");
}

// UNOFFICIAL 2026-11-12 ShaderFallback: after a drop, every default record of the family is compiled again on worker threads (as
// ShaderPrecompile does at the start: one after another on the main thread the 29 land shaders take minutes) and counted. While the
// longest is still over the cap the next feature goes too, before the device is asked again. The cache then holds the results, so
// the loads that follow (the refused shader's retry, the members ShaderManager loads again, the ones the game has not made yet) are
// cache hits. The records with their own levels (Interiors\, ExteriorLamps\) are not compiled here: their loads compile them as before.
static void FallbackPrepareFamily(const char* TemplateName) {
	const ShaderFallback::Family family = ShaderFallback::FamilyOf(TemplateName);
	if (family == ShaderFallback::Other || !TheShaderManager) return;
	for (unsigned round = 0; round <= ShaderFallback::FeatureCount; round++) {
		const auto roundStart = std::chrono::steady_clock::now();
		std::vector<ShaderPrecompile::Job*> jobs;
		for (const auto& [CollectionName, Pointer] : TheShaderManager->ShaderNames) {
			ShaderCollection* Collection = Pointer ? *Pointer : nullptr;
			if (!Collection) continue;
			for (const auto& [ShaderName, ShaderTemplateOf] : Collection->Templates()) {
				if (ShaderFallback::FamilyOf(ShaderTemplateOf.Name) != family) continue;
				ShaderPrecompile::Job* job = new ShaderPrecompile::Job();
				job->Name = std::string(ShaderName);
				ShaderPrecompile::Paths(job->Name.c_str(), NULL, NULL, ShaderTemplateOf.Name, job);
				if (!ShaderProgram::FileExists(job->Source.c_str())) { delete job; continue; }
				// The start's own job for this file (the full shader) is waited for and retired: it must neither write the cache after
				// ours nor be handed to LoadShader in place of the shorter one.
				const auto startJob = ShaderPrecompile::ByCompiledPath.find(job->Compiled);
				if (startJob != ShaderPrecompile::ByCompiledPath.end() && !startJob->second->Taken) {
					ShaderPrecompile::Job* stale = startJob->second;
					CompileProgress::WaitDone(stale->Done);
					if (stale->SourceBuffer) stale->SourceBuffer->Release();
					if (stale->ShaderBuffer) stale->ShaderBuffer->Release();
					stale->SourceBuffer = stale->ShaderBuffer = nullptr;
					stale->Taken = true;
				}
				job->Template = ShaderTemplateOf;
				ShaderRecord::BuildDefines(job->Template, nullptr);
				jobs.push_back(job);
			}
		}
		std::atomic<size_t> next{ 0 };
		const unsigned threadCount = (std::max)(1u, (std::min)(ShaderPrecompile::ThreadCount(), (unsigned)jobs.size()));
		struct FallbackCtx { std::vector<ShaderPrecompile::Job*>* jobs; std::atomic<size_t>* next; } ctx = { &jobs, &next };
		struct FallbackEntry {
			static void Run(FallbackCtx* c) {
				for (size_t at; (at = c->next->fetch_add(1)) < c->jobs->size(); ) ShaderPrecompile::Run((*c->jobs)[at]);
			}
			static unsigned __stdcall ThreadProc(void* p) { Run(static_cast<FallbackCtx*>(p)); return 0; }
		};
		std::vector<HANDLE> handles;
		std::vector<std::thread> threads;
		for (unsigned i = 0; i < threadCount; i++) {
			HANDLE h = CompileProgress::SpawnJoinableWorker(&FallbackEntry::ThreadProc, &ctx);
			if (h) handles.push_back(h);
			else threads.emplace_back(&FallbackEntry::Run, &ctx);
		}
		if (!handles.empty()) {
			WaitForMultipleObjects((DWORD)handles.size(), handles.data(), TRUE, INFINITE);
			for (HANDLE h : handles) CloseHandle(h);
		}
		for (std::thread& thread : threads) thread.join();

		unsigned longest = 0, over = 0, failed = 0;
		std::string longestName = "none";
		for (ShaderPrecompile::Job* job : jobs) {
			if (!job->Log.empty()) { Logger::Log("%s", job->Log.c_str()); RegisterClash::Check(job->Name.c_str(), job->Log.c_str()); }
			if (job->ShaderBuffer) {
				const bool vertex = strstr(job->Name.c_str(), ".vso") != nullptr;
				const unsigned slots = ShaderFallback::CountSlots((const DWORD*)job->ShaderBuffer->GetBufferPointer(), job->ShaderBuffer->GetBufferSize() / 4);
				const unsigned cap = ShaderFallback::Cap(vertex);
				if (cap && slots > cap) over++;
				if (slots > longest) { longest = slots; longestName = job->Name; }
			}
			else failed++;
			if (job->SourceBuffer) job->SourceBuffer->Release();
			if (job->ShaderBuffer) job->ShaderBuffer->Release();
			delete job;
		}
		Logger::Log("ShaderFallback: the %s shaders (%u) compiled again on %u threads in %.1f s: the longest is %s with %u instruction slots (cap %u), %u over the cap, %u did not compile",
			ShaderFallback::FamilyNames[family], (unsigned)jobs.size(), threadCount,
			std::chrono::duration<double>(std::chrono::steady_clock::now() - roundStart).count(), longestName.c_str(), longest,
			ShaderFallback::Cap(false), over, failed);
		if (!over || !ShaderFallback::DropNext(family)) break;	// they fit, or nothing is left to drop (the device's refusals then say so)
	}
	ShaderFallback::Summarize(family);
}

// UNOFFICIAL 2026-10-14: the defines every NVR game shader is compiled with (the template's, the overrides first, then the
// settings'), in its own function so ShaderPrecompile works them out the same way.
void ShaderRecord::BuildDefines(ShaderTemplate& Template, const D3DXMACRO* Overrides) {
	// Append a define to the template, keeping the array null-terminated.
	auto AppendDefine = [&Template](const char* DefineName, const char* Value) {
		D3DXMACRO* list = Template.Defines;
		int used = 0;
		constexpr int kMaxEntries = ShaderTemplate::kMaxDefines - 2;	// room for entries + null terminator
		for (; used < kMaxEntries && list[used].Name; used++)
			if (!strcmp(list[used].Name, DefineName)) return;	// an override already set it
		if (used >= kMaxEntries) {  // out of room; skip rather than overrun
			static bool warned = false;	// fixes-a #12: say so once (a dropped define = the shader compiled without that option)
			if (!warned) { warned = true; Logger::Log("[ERROR] ShaderRecord: more than %d shader defines, '%s' and any after it are dropped", kMaxEntries, DefineName); }
			return;
		}
		list[used] = { DefineName, Value };
		list[used + 1] = { NULL, NULL };	// keep the list terminated
	};

	// UNOFFICIAL 2026-11-12 ShaderFallback (core/ShaderFallback.h): the optional features this template's family is built without (it
	// was too long for the driver on native Direct3D 9) are left out below, whatever their settings say. Nothing dropped: the list as before.
	FallbackInit();
	const ShaderFallback::Family fallbackFamily = ShaderFallback::FamilyOf(Template.Name);

	// UNOFFICIAL: overrides first, so the global defines below with the same name are skipped.
	if (Overrides)
		for (const D3DXMACRO* o = Overrides; o->Name; o++) AppendDefine(o->Name, o->Definition);

	if (TheRenderManager->IsReversedDepth()) AppendDefine("REVERSED_DEPTH", "");

	// Forward sun shadows. Read straight from the setting manager rather than from the
	// ShadowsExteriors effect, because shaders can be loaded before that effect is built.
	//
	// This governs whether the forward path is compiled in at all, so that builds which do not
	// want it pay nothing for it. Whether it RUNS is a separate, runtime decision made by
	// TESR_ShadowForwardData -- see ShadowsExteriorEffect::UpdateSettings. Changing the setting
	// alters the preprocessed source, so CheckPreprocessResult recompiles on next load.
	const bool forwardShadows = TheSettingManager->GetSettingI("Shaders.ShadowsExteriors.Main", "ForwardShadows") != 0;
	AppendDefine("FORWARD_SHADOWS", forwardShadows ? "1" : "0");

	// UNOFFICIAL sun shadow cross-fade (SunSmoothing CrossFade): compiled in only when on, so that otherwise the
	// shaders are exactly what they were. Read here for the same reason as FORWARD_SHADOWS; takes effect on restart.
	// UNOFFICIAL optional contact-hardening sun shadows: compiled in only when on at startup, like SUN_CROSSFADE.
	AppendDefine("CONTACT_HARDENING", TheSettingManager->GetSettingI("Shaders.ContactHardening.Status", "Enabled") &&
		!ShaderFallback::Dropped(ShaderFallback::LandContactHardening, fallbackFamily) ? "1" : "0");	// (2026-11-12 ShaderFallback: the land's last drop)
	// UNOFFICIAL 2026-10-22 CasterReachEverywhere, a TEST switch: CharacterShadowReach's slack cap (Includes/Shadow.hlsl ShadowSlackCap)
	// compiled into every forward shader instead of the skin shaders only. Off (the default): the other shaders are exactly what they were.
	AppendDefine("SHADOW_SLACK_CAP_ALL", TheSettingManager->GetSettingI("Shaders.ShadowsExteriors.Main", "CasterReachEverywhere") ? "1" : "0");
	// UNOFFICIAL 2026-10-15: interior forward lamp shadows with smooth edges (Includes/PointShadowForward.hlsl)
	AppendDefine("POINT_SHADOW_SMOOTH", TheSettingManager->GetSettingI("Shaders.ShadowsInteriors.Forward", "SmoothEdges") ? "1" : "0");
	// UNOFFICIAL 2026-10-21 (deep/lampedge) EvenTaps: High/Ultra's extra taps spread evenly; MagnifiedSoftness above 0: lamp shadow edges
	// at least that soft where the shadow map is magnified on screen. Each defined only when on, so that off the define list and the
	// shaders are exactly what they were (the list is near its 38-entry cap: 29 + 6 template defines + these two).
	if (TheSettingManager->GetSettingI("Shaders.ShadowsInteriors.Forward", "EvenTaps"))
		AppendDefine("POINT_SHADOW_EVEN", "1");
	// TexelFilter: the lamp shadows filtered as the sun's PCF (texel-aligned quadratic B-spline); MagnifiedSoftness is not needed with it
	// (and not compiled in: the six-lamp shaders have no room for both).
	const bool texelFilter = TheSettingManager->GetSettingI("Shaders.ShadowsInteriors.Forward", "TexelFilter") != 0;
	if (texelFilter)
		AppendDefine("POINT_SHADOW_TEXEL", "1");
	else if (TheSettingManager->GetSettingF("Shaders.ShadowsInteriors.Forward", "MagnifiedSoftness") > 0.0f)
		AppendDefine("POINT_SHADOW_MAG", "1");
	// UNOFFICIAL 2026-10-28 RT lamp shadows (core/RtLampShadows.h): only when on at startup AND NVR DXVK can trace, so that otherwise
	// the define list and the shaders are exactly what they were.
	if (RtLampShadows::CompiledIn)
		AppendDefine("POINT_SHADOW_RT", "1");

	// UNOFFICIAL CubeReflections (Includes/LiveCube.hlsl): metal and the env-map pass read the live surroundings cube only when
	// compiled in, which is when either setting is above 0 at startup, so that otherwise those shaders are exactly what they were.
	AppendDefine("LIVE_CUBE", TheSettingManager->GetSettingF("Shaders.PBR.Metal", "CubeReflections") > 0.0f ||
		TheSettingManager->GetSettingF("Shaders.PBR.EnvMaps", "CubeReflections") > 0.0f ? "1" : "0");

	// UNOFFICIAL material rules (Includes/Object.hlsl, ObjectTemplate.hlsl): compiled in only when on at startup, so that
	// otherwise the object shaders are exactly what they were (the rules' branches cost 1-5% there even unused).
	AppendDefine("MATERIAL_RULES_ON", TheSettingManager->GetSettingI("Shaders.PBR.MaterialRules", "Enabled") ? "1" : "0");

	// UNOFFICIAL _rmaos maps (Includes/Object.hlsl, ObjectTemplate.hlsl, Render.cpp RmaosDraw): compiled in only when on at
	// startup, so that otherwise the object shaders are exactly what they were.
	AppendDefine("RMAOS_ON", TheSettingManager->GetSettingI("Shaders.PBR.Rmaos", "Enabled") ? "1" : "0");
	// 2026-11-04 dust on top surfaces (Includes/ObjectDust.hlsl) and micro-shadowing (Includes/Object.hlsl, needs RMAOS_ON): compiled in
	// only when on at startup, so that off the object and parallax shaders are exactly what they were.
	if (TheSettingManager->GetSettingI("Shaders.PBR.Dust", "Enabled")) AppendDefine("DUST_ON", "1");
	if (TheSettingManager->GetSettingI("Shaders.PBR.MicroShadow", "Enabled") && !ShaderFallback::Dropped(ShaderFallback::MicroShadow, fallbackFamily)) AppendDefine("MICRO_SHADOW_ON", "1");	// (2026-11-12 ShaderFallback)
	// UNOFFICIAL 2026-11-09 FromGameData (Includes/Object.hlsl NVR_EnvData, Render.cpp RmaosDraw; needs RMAOS_ON): metal from the game's env-map
	// flag, strength and mask. Defined only when on at startup, so that off the define list and the shaders are exactly as before.
	if (TheSettingManager->GetSettingI("Shaders.PBR.EnvMaps", "FromGameData")) AppendDefine("ENV_FROM_DATA_ON", "1");
	// UNOFFICIAL 2026-11-05 VanillaBridge (Includes/Object.hlsl, ObjectTemplate / ParallaxTemplate): the object highlights take the authored
	// Blinn-Phong highlight's width and strength. Defined only when on, so that off the define list and the shaders are exactly as before.
	if (TheSettingManager->GetSettingI("Shaders.PBR.Main", "VanillaBridge")) {
		AppendDefine("VANILLA_BRIDGE_ON", "1");
		// 2026-11-06 VanillaBridgeDielectricMax: the cap on the non-metal share of the bridged highlight strength (Object.hlsl BridgeSpecF0).
		// Defined only below 1 (1 = no cap, the 1.0.5 bridge exactly).
		const float dielectricMax = TheSettingManager->GetSettingF("Shaders.PBR.Main", "VanillaBridgeDielectricMax");
		if (dielectricMax > 0.0f && dielectricMax < 1.0f) {
			static char cap[24];
			sprintf_s(cap, "%.4ff", (std::max)(dielectricMax, 0.01f));
			AppendDefine("VANILLA_BRIDGE_DIELECTRIC_MAX", cap);
		}
	}
	// UNOFFICIAL 2026-11-02 SpecularFromMap (Includes/Object.hlsl): the maps' alpha (specular level) is used unless switched off; defined
	// only when off, so the define list is unchanged by default.
	if (TheSettingManager->GetSettingI("Shaders.PBR.Rmaos", "Enabled") && !TheSettingManager->GetSettingI("Shaders.PBR.Rmaos", "SpecularFromMap"))
		AppendDefine("RMAOS_SPEC_OFF", "1");
	// UNOFFICIAL 2026-10-20 MaterialAware reflections (Includes/Object.hlsl ReflMaterialAlpha, effects/Reflections.cpp): the objects' first
	// passes leave their _rmaos material in the scene's alpha. Defined only when on at startup (with the _rmaos maps): off, the define
	// list and the shaders are exactly what they were (the list is near its 34-entry cap).
	if (ReflMaterial::CompiledIn())
		AppendDefine("REFL_MATERIAL_ON", "1");

	// UNOFFICIAL 2026-12-08: HudRain moved to deferred passes (Compute\HudRainWorld.comp for world AllObjects,
	// Shaders\GearWeather.hlsl for first-person gun/arms, Compute\HudRainScreen.frag for Pip-Boy screen).
	AppendDefine("HUD_RAIN_ON", "0");

	// UNOFFICIAL linear lighting (Includes/LinearLight.hlsl: ObjectTemplate, TerrainTemplate): permanently on for DeferredRenderer = 2.
	AppendDefine("LINEAR_LIGHTING_ON", "1");
	AppendDefine("LINEAR_SCENE_ON", "1");
	// UNOFFICIAL 2026-10-28 CapturedNormals (Shaders/Includes/CapturedNormals.hlsl, core/CapturedNormals.h): permanently GBufferV2 (4).
	AppendDefine("CAPTURED_NORMALS_ON", "4");
	// UNOFFICIAL 2026-11-16 fd-batchE ([Main.Main.Quality] DeferredADFog, restart, default off; docs/next/FD-BATCH-E.md item 19): the light-only
	// base pass (AD) sends the game's fog amount and its deferred records keep 1 - that fog (ObjectTemplate.hlsl / ParallaxTemplate.hlsl
	// AD_FOG_KEEP_ON). Defined only when on, so the define lists (and the shader cache's keys) are as before with it off.
	if (CapturedNormals::AlbedoCompiledIn() && TheSettingManager->GetSettingI("Main.Main.Quality", "DeferredADFog")) AppendDefine("AD_FOG_KEEP_ON", "1");
	// UNOFFICIAL 2026-11-14 DeferredDistant (core/DeferredDistant.h, TerrainLODTemplate.hlsl): the far land writes the G-buffer. Defined for that
	// template only and only with the switch on at startup, so that otherwise every define list (and the shader cache's keys) is as before.
	if (Template.Name && !strcmp(Template.Name, "TerrainLODTemplate") && DeferredDistant::CompiledIn()) AppendDefine("DISTANT_GBUFFER", "1");
	// UNOFFICIAL 2026-11-24 fd-complete DeferredSheen ([Main.Main.Quality] DeferredSheen, restart; the roughness floor, 0 off;
	// Includes/CapturedNormals.hlsl GBV2_SPEC / GBV2_ROUGH): the Object and Parallax templates' lighting-free records give every surface a highlight.
	if (Template.Name && (!strcmp(Template.Name, "ObjectTemplate") || !strcmp(Template.Name, "ParallaxTemplate")) && DeferredRenderer::SheenCompiled()) {
		static char sheen[16] = {};
		if (!sheen[0]) snprintf(sheen, sizeof(sheen), "%.3f", DeferredRenderer::SheenFloor);
		AppendDefine("DEFERRED_SHEEN", sheen);
	}
	// UNOFFICIAL 2026-10-28 CapturedNormals also gives the land and parallax templates their smooth vertex normal for
	// the sun lookup and the sky ambient (TerrainTemplate / ParallaxTemplate CAPTURED_NORMALS_FORWARD).
	AppendDefine("CAPTURED_NORMALS_FORWARD", "1");
	// UNOFFICIAL 2026-11-12 (ptbump) CAPTURED_PT (core/CapturedNormals.h PtCodesCompiled / BumpCompiled; Includes/CapturedNormals.hlsl): the
	// MaterialBuffer's two record codes that only the path tracer reads. 1 = the object / parallax shaders can code "no highlight on this
	// mesh"; 2 = also the land shaders (up to 5 layers) write their normal-mapped normal ([Main.Main.Quality] CapturedBumpNormals,
	// restart; a missing key = on). Only with the AlbedoBuffer level, and only under the DXVK fork (the one place path tracing runs: on
	// native Direct3D 9, where these shaders sit nearest the driver's slot limit, they stay exactly as they were). Defined only then.
	{
		SettingManager::Configuration::ConfigNode bumpNode;
		const bool bumpKey = !TheSettingManager->Config.FillNode(&bumpNode, "Main.Main.Quality", "CapturedBumpNormals") || bumpNode.BoolValue;
		CapturedNormals::PtCodesCompiled = CapturedNormals::AlbedoCompiledIn() && TheRenderManager && !strncmp(TheRenderManager->D3D9RuntimeDescription(), "DXVK", 4);
		CapturedNormals::BumpCompiled = CapturedNormals::PtCodesCompiled && bumpKey;
		// UNOFFICIAL 2026-11-14 GBufferV2: the land's bump code (2) sits in g / b, where v2 has the shading normal (every family's, the land's
		// included): with v2 only the no-highlight code (1)
		if (CapturedNormals::V2CompiledIn()) CapturedNormals::BumpCompiled = false;
		if (CapturedNormals::PtCodesCompiled) AppendDefine("CAPTURED_PT", CapturedNormals::BumpCompiled ? "2" : "1");
	}
#if NVR_TEST_TOOLS
	// UNOFFICIAL 2026-10-31 LampCapsCensus ([Main.Main.Misc], development builds; Includes/PointShadowForward.hlsl LAMP_CAPS_VIEW, the lamps without a
	// shadow source as debug view 4): defined only when on at startup, so that otherwise the define list and the shaders are exactly as before.
	if (TheSettingManager->GetSettingI("Main.Main.Misc", "LampCapsCensus")) AppendDefine("LAMP_CAPS_VIEW", "1");
#endif

	// UNOFFICIAL physical sky (Includes/Atmosphere.hlsl, SKY.pso): compiled in only when on at startup, so that otherwise the
	// sky shader is exactly what it was. Its other settings are live (SkyShaders::UpdateSettings).
	AppendDefine("PHYSICAL_SKY_ON", TheSettingManager->GetSettingI("Shaders.Sky.Physical", "Enabled") ? "1" : "0");

	// UNOFFICIAL MoreLampsPerObject (Hooks.cpp patches the game's cap to match): the specular many-lamp object shaders take
	// 6 lamps instead of 3. Read at startup, like the engine patch.
	AppendDefine("SPECULAR_LAMPS6", TheSettingManager->GetSettingI("Main.Main.Misc", "MoreLampsPerObject") ? "1" : "0");
	// UNOFFICIAL 2026-10-17 LampReachSkip (ObjectTemplate.hlsl LAMP_IF, ManyLightsDirect.hlsl): each lamp's light term in a branch on
	// its attenuation, skipped where the lamp cannot reach (it adds exactly 0 there). Compile time (a live switch cost 0.6 ms indoors).
	AppendDefine("LAMP_REACH_SKIP", TheSettingManager->GetSettingI("Shaders.PBR.Main", "LampReachSkip") ? "1" : "0");
	// UNOFFICIAL 2026-10-25 DxvkLampBranches (ObjectTemplate.hlsl NO_SLOT_LIMIT): on DXVK, which has no ~3,600-slot limit, the 6-lamp
	// object shaders skip unused lamp slots, out-of-reach lamps and their shadow lookups. Native D3D9 would refuse those shaders: 0 there.
	AppendDefine("NO_SLOT_LIMIT", (TheSettingManager->GetSettingI("Shaders.PBR.Main", "DxvkLampBranches") &&
		TheRenderManager && !strncmp(TheRenderManager->D3D9RuntimeDescription(), "DXVK", 4)) ? "1" : "0");
	// UNOFFICIAL 2026-10-27 ManyLampsOnePass (core/ManyLamps.h, ObjectTemplate.hlsl MANY_LAMPS): the 4-lamp-and-up shiny object shaders take
	// up to 24 lamps from c37-c63, c76-c87 and c98-c107, lit per pixel through the surface's tangent frame. DXVK only (shader length), read at startup.
	// UNOFFICIAL 2026-10-29: 2 = LightCommonLamps (the lamps from the frame's lamp table, Includes/LightCommon.hlsl)
	AppendDefine("MANY_LAMPS_ON", ManyLamps::ShaderDefine());
	// UNOFFICIAL 2026-10-31 LampTableStandalone / TableLamps (core/ManyLamps.h, Includes/LightCommon.hlsl): the table's rows when they are not
	// what MANY_LAMPS_ON implies, and the first tile row. Defined only when on at startup (otherwise the shaders and the cache's keys are as before).
	if (ManyLamps::RowsOverride()) { static char rows[16]; sprintf_s(rows, "%u.0f", ManyLamps::TableRowsNow()); AppendDefine("LIGHT_COMMON_ROWS_N", rows); }
	if (ManyLamps::TileRowsAtStartup()) { static char row[16]; sprintf_s(row, "%u.0f", ManyLamps::TileRow()); AppendDefine("TABLE_LAMP_SHADOWS", row); }
	if (ManyLamps::ListTexelsNow() != (int)ManyLamps::ListTexels) { static char texels[16]; sprintf_s(texels, "%d.0f", ManyLamps::ListTexelsNow()); AppendDefine("LIGHT_COMMON_LIST_TEXELS", texels); }	// UNOFFICIAL 2026-10-31 DeferredLamps: 16-texel froxel lists
	// UNOFFICIAL 2026-10-30 LandAllLamps (core/LandLamps.h, TerrainTemplate.hlsl): every land shader with lamps compiled for 24. Defined only
	// when on at startup, so that otherwise the land shaders (and the cache's keys) are exactly as before.
	if (LandLamps::CompiledIn()) AppendDefine("LAND_ALL_LAMPS", "1");
	// UNOFFICIAL 2026-10-30 ShadowAtlas (core/ShadowAtlas.h, PointShadowForward.hlsl): the lamp shadows read from one octahedral atlas.
	// Defined only when on at startup (otherwise the shaders and the cache's keys are as before).
	if (PointShadowForward::AtlasWanted()) AppendDefine("POINT_SHADOW_ATLAS", "1");	// (P85: DXVK only, PointShadowForward::AtlasWanted)
	// UNOFFICIAL 2026-10-17 UnlitShadowSkip (ObjectTemplate.hlsl SunShadowWanted): no forward sun-shadow lookups on object pixels whose
	// bumped normal faces away from the sun (the sun adds exactly nothing there). Compile time, like LAMP_REACH_SKIP.
	AppendDefine("UNLIT_SHADOW_SKIP", TheSettingManager->GetSettingI("Shaders.PBR.Main", "UnlitShadowSkip") ? "1" : "0");
	// UNOFFICIAL 2026-10-18 SmithCorrelated (Includes/PBR.hlsl BRDF + SmithCorrelatedKeep; idea from Physically-Based-Reloaded (Balebandro),
	// GPL-3.0): the object and parallax pixel shaders take the exact height-correlated Smith masking term (Heitz 2014) and the coupled
	// diffuse it needs. A look change, compiled in only when on at startup, so that off the shaders are exactly what they were.
	// fixes-a #11: only 1 is on; any other value is off. The old test mode 2 (slow, and refused by the GPU in one indoor many-lamp
	// shader) is no longer reachable from the menu or the config.
	{
		const int smith = TheSettingManager->GetSettingI("Shaders.PBR.Main", "SmithCorrelated");
		AppendDefine("SMITH_CORRELATED_ON", smith == 1 ? "1" : "0");
	}
	// UNOFFICIAL 2026-10-18 SpecularFade (Includes/PBR.hlsl PBR_SPEC_FADE, core/PbrPop.h): the object shaders' highlights fade out with the
	// game's specular distance fade instead of vanishing at once where the game swaps in the shaders without one. Compiled in only when on
	// at startup (the per-draw value then switches it live: 1 = the old result exactly).
	AppendDefine("SPEC_FADE_ON", TheSettingManager->GetSettingI("Shaders.PBR.Main", "SpecularFade") ? "1" : "0");
	// UNOFFICIAL 2026-10-21 FoldHighlights (ObjectTemplate.hlsl NVR_FOLD, core/FoldHighlights.h): the light-only and extra-lamp passes of shiny
	// objects with 3+ lamps can draw their lamps' highlights (and metal) themselves, as the one-pass shaders do. Compiled in only when on at
	// startup (the per-draw switch then turns it on live: 0 = the old result exactly).
	AppendDefine("FOLD_HIGHLIGHTS_ON", TheSettingManager->GetSettingI("Shaders.PBR.Main", "FoldHighlights") ? "1" : "0");
	// UNOFFICIAL 2026-10-22 LampDistanceFix (ObjectTemplate.hlsl LAMP_ATT_SQ): the 2- and 3-lamp object shaders take each lamp's falloff from the
	// lamp vector squared per pixel (as the game's shaders do) instead of a squared distance blended from the vertices, which left big flat
	// surfaces near a lamp (rugs, floors, posters, walls) almost unlit. Compiled in only when on at startup; off = the shaders as before.
	AppendDefine("LAMP_VECTOR_ATT_ON", TheSettingManager->GetSettingI("Shaders.PBR.Main", "LampDistanceFix") ? "1" : "0");
	// UNOFFICIAL 2026-10-21 LampSums (ObjectTemplate.hlsl NVR_LAMP_SUMS, core/PassSums.h): the extra lamp passes add their light to the light-only
	// pass's in linear light (exact where one such pass covers a pixel). Compiled in only when on at startup (with linear lighting); the
	// per-run switch then turns it on live: 0 = the old result exactly.
	AppendDefine("LAMP_SUMS_ON", TheSettingManager->GetSettingI("Shaders.PBR.Main", "LampSums") ? "1" : "0");
	// UNOFFICIAL 2026-10-25 HighlightSums (ObjectTemplate.hlsl / ParallaxTemplate.hlsl NVR_LAMP_SUMS in the ONLY_SPECULAR variants, core/PassSums.h):
	// the highlight passes FoldHighlights leaves to the game (parallax objects above all) add their light in linear light the same way.
	// Compiled in only when on at startup (with linear lighting); the per-run switch then turns it on live: 0 = the old result exactly.
	AppendDefine("HIGHLIGHT_SUMS_ON", TheSettingManager->GetSettingI("Shaders.PBR.Main", "HighlightSums") ? "1" : "0");
	// UNOFFICIAL 2026-10-17 LinearPreDecode (core/LinearPreDecode.h, ObjectTemplate.hlsl LIN_PREDECODED): with linear lighting on, the lit
	// objects' colour constants are decoded once on the CPU instead of per pixel. Read at startup, like LINEAR_LIGHTING_ON.
	AppendDefine("LIN_PREDECODE_ON", TheSettingManager->GetSettingI("Shaders.PBR.Linear", "PreDecode") ? "1" : "0");
	// UNOFFICIAL 2026-10-21 LampFalloff (Includes/LampFalloff.hlsl, effects/PBR.cpp): the lamps' physically shaped falloff and MatchEverywhere,
	// compiled in only when one of the switches is on at startup (then live), and defined only then: off, the define list and every
	// shader are exactly what they were.
	// 1: the constant and MatchEverywhere only; 2: the shape too (Exterior or Interior). The interior lamp-shadow records override it
	// without Interior (ShaderManager::LoadShader, PBRShaders::LampFalloffInteriorDefine).
	if (PBRShaders::LampFalloffCompiledIn())
		AppendDefine("LAMP_FALLOFF_ON", PBRShaders::LampFalloffShapeIn() ? "2" : "1");
	// UNOFFICIAL 2026-10-29 ShadowContrast (ObjectTemplate.hlsl, effects/PBR.cpp): defined only when on at startup, so that off every
	// shader is exactly what it was.
	if (PBRShaders::ShadowContrastCompiledIn()) AppendDefine("SHADOW_CONTRAST_ON", "1");

	// UNOFFICIAL terrain blending (TerrainTemplate.hlsl, from Physically-Based-Reloaded): compiled in only when on at startup,
	// like LIVE_CUBE, so that otherwise the land shaders are exactly what they were. TextureManager makes its depth copy
	// under the same condition.
	AppendDefine("TERRAIN_BLEND", TheSettingManager->GetSettingI("Shaders.Terrain.Blending", "Enabled") &&
		!ShaderFallback::Dropped(ShaderFallback::TerrainBlend, fallbackFamily) ? "1" : "0");	// (2026-11-12 ShaderFallback)
	// UNOFFICIAL 2026-10-19 Terrain Variation (Includes/TerrainVariation.hlsl): compiled in only when on at startup, and only for the
	// first Layers blend layers (after Conor's port, 66653eea + d07ff4b9: it changes the shape of the land's sampling, not a value).
	{
		AppendDefine("TERRAIN_VARIATION", TheSettingManager->GetSettingI("Shaders.Terrain.Variation", "Enabled") &&
			!ShaderFallback::Dropped(ShaderFallback::TerrainVariation, fallbackFamily) ? "1" : "0");	// (2026-11-12 ShaderFallback)
		static char layerDefine[2] = { '3', 0 };
		layerDefine[0] = (char)('0' + std::clamp(TheSettingManager->GetSettingI("Shaders.Terrain.Variation", "Layers"), 1, 7));
		AppendDefine("TERRAIN_VARIATION_LAYERS", layerDefine);
	}
	// 2026-11-04 macro variation (Includes/TerrainMacro.hlsl): compiled in only when on at startup, like TERRAIN_VARIATION.
	AppendDefine("TERRAIN_MACRO", TheSettingManager->GetSettingI("Shaders.Terrain.Macro", "Enabled") &&
		!ShaderFallback::Dropped(ShaderFallback::TerrainMacro, fallbackFamily) ? "1" : "0");	// (2026-11-12 ShaderFallback)

	// UNOFFICIAL 2026-10-13 blood on the first-person weapon and gloves (Includes/HandBlood.hlsl, HandBlood.cpp): compiled in only
	// when on at startup, like TERRAIN_BLEND (the per-draw switch alone cost every lit object 2-5 %).
	AppendDefine("HAND_BLOOD", TheSettingManager->GetSettingI("Shaders.HandBlood.Status", "Enabled") ? "1" : "0");
	// UNOFFICIAL 2026-10-16 cloth wind (Includes/ClothWind.hlsl, core/ClothWind.h): the vertex shaders get it only when on at startup.
	AppendDefine("CLOTH_WIND_ON", TheSettingManager->GetSettingI("Shaders.Cloth.Main", "Enabled") ? "1" : "0");
	// UNOFFICIAL 2026-11-03 PipboyFit (Includes/PipboyFit.hlsl, core/PipboyFit.h): sleeves fitted under the Pip-Boy, likewise.
	AppendDefine("PIPBOY_FIT_ON", TheSettingManager->GetSettingI("Shaders.PipboyFit.Main", "Enabled") ? "1" : "0");
	// UNOFFICIAL 2026-10-20 plant wind (Includes/PlantWind.hlsl, core/PlantWind.h): the static plants' part, likewise.
	AppendDefine("PLANT_WIND_ON", TheSettingManager->GetSettingI("Shaders.Plants.Wind", "Enabled") ? "1" : "0");
	// UNOFFICIAL 2026-11-03 SmoothCutouts (Includes/AlphaHash.hlsl, core/AlphaHash.h): the hashed alpha test, compiled in only when on at
	// startup (defined only then: the define list, and so the shader cache's keys, stay as they were with it off).
	if (AlphaHash::CompiledIn()) AppendDefine("ALPHA_HASH_ON", "1");
	// UNOFFICIAL 2026-11-16 FarCoverage (Includes/AlphaHash.hlsl AlphaCutCoverage): far cut-outs keep their coverage; likewise only when on at startup.
	if (AlphaHash::CoverageCompiledIn()) AppendDefine("ALPHA_COVERAGE_ON", "1");

	// (2026-11-15 fd-smoothsun) not while the deferred sun pass carries the fade itself (core/SunFadeDeferred.h): the forward records then
	// keep their constant and sampler room (Terrain Blending, Wetness Effects, RT sun shadows' ForwardLookup) and take each step as it comes
	AppendDefine("SUN_CROSSFADE", SunFadeDeferred::ForwardCrossFade() ? "1" : "0");

	// Which skylighting model is compiled in. 0 = spherical harmonic irradiance, 1 = the older
	// single directional sample. Compile time rather than a runtime branch: ps_3_0 flattens
	// branches like this, so a runtime switch would make every lit pixel pay for BOTH paths.
	// Changing the setting alters the preprocessed source, so the cache recompiles on next load.
	AppendDefine("SKYLIGHTING_MODE",
		TheSettingManager->GetSettingI("Shaders.PBR.Main", "SkylightingMode") ? "1" : "0");

	// Shadow atlas encoding: 0 = VSM, 1 = EVSM2, 2 = EVSM4. Compile time for the same reason as
	// above -- Shadow.hlsl's GetSunShadow and ShadowMap.pso both branch on it with #if, not a
	// runtime read, since ps_3_0 would otherwise flatten all three variants into every shadowed
	// pixel. Read straight from the setting manager rather than from the ShadowsExteriors
	// effect, same reasoning as FORWARD_SHADOWS above.
	//
	// Must mirror ShadowsExteriorEffect::UpdateSettingsFromQuality's Quality -> Mode mapping:
	// Quality 0/1 -> VSM, 2 -> EVSM2, 3 -> EVSM4. Quality 4 (Custom) reads Mode directly, same
	// as UpdateSettingsFromQuality does for that case. Previously this was never defined, so it
	// silently fell back to Shadow.hlsl's own "#ifndef SHADOW_FIXED_MODE -> 2" default: every
	// shader was compiled assuming EVSM4 regardless of Quality, so GetSunShadow's
	// "TESR_ShadowFormatData.x != SHADOW_FIXED_MODE" check only ever matched at Quality 3/Full,
	// and forward shadows silently no-op'd (return unshadowed) at every other quality level.
	// UNOFFICIAL 2026-10-27: always 3 (PCF), as ShadowsExteriorEffect::UpdateSettingsFromQuality forces it (user: "force pcf from now on
	// no other options"); Quality and the old Mode setting no longer pick VSM / EVSM.
	AppendDefine("SHADOW_FIXED_MODE", "3");
	// UNOFFICIAL 2026-10-23 CharacterObjectReach: CharacterShadowReach's slack cap compiled into the object pixel shaders for the draws
	// flagged as an actor's head, hair, face mask or headgear (ObjectTemplate.hlsl, Includes/Shadow.hlsl SHADOW_SLACK_CAP_ACTOR). Defined
	// only when on, and last, so that off the list and the shaders are exactly what they were and it never pushes another define out.
	if (TheSettingManager->GetSettingI("Shaders.ShadowsExteriors.Main", "CharacterObjectReach"))
		AppendDefine("SHADOW_CHARACTER_OBJECTS", "1");
	// UNOFFICIAL 2026-10-23 CharacterShadowMap ([Shaders.ShadowsExteriors.ShadowMaps]; Includes/Shadow.hlsl CharacterMapShadow): the
	// player's own sun shadow map, read by the skin shaders and the object pixel shaders. Defined only when on, and last, as above.
	// (ShadowsExteriorEffect::RegisterTextures reads the same setting for CharacterMapCompiled.)
	if (TheSettingManager->GetSettingI("Shaders.ShadowsExteriors.ShadowMaps", "CharacterShadowMap"))
		AppendDefine("CHARACTER_SHADOW_MAP", "1");
	// UNOFFICIAL 2026-11-04 ForwardCloudShadows ([Shaders.VolumetricClouds.Main] ForwardShadows; Includes/Shadow.hlsl, core/ForwardCloudShadows.h): the
	// volumetric clouds' shadow in the surface shaders. (2026-11-16 fast-restart, docs/next/FAST-RESTART.md) No define any more: Shadow.hlsl
	// compiles it into every outdoor record and the setting switches it live, so neither it nor the clouds' own switch changes a shader's text.
	// UNOFFICIAL 2026-11-04 Wetness Effects ([Shaders.WetnessEffects.Status] Enabled at startup; Includes/Wetness.hlsl): the water layer in the
	// object, parallax and land pixel shaders. Defined only when on, and last, as above.
	// (2026-11-12 ShaderFallback: left out of every family when the land cannot carry it; WetnessEffectsShaders::UpdateConstants then
	// switches the collection off for the session, so Wet World's screen pass draws the wetness.)
	if (TheSettingManager->GetSettingI("Shaders.WetnessEffects.Status", "Enabled") && !ShaderFallback::Dropped(ShaderFallback::Wetness, fallbackFamily)) AppendDefine("WETNESS_EFFECTS", TheSettingManager->GetSettingI("Shaders.Puddles.Status", "Enabled") ? (PuddleMap::ModeAtStart() ? "3" : "2") : "1");	// (2026-11-13 fork port: 2 = Puddles compiled in, Includes/Wetness.hlsl PUDDLES_COMPILED; 3 = its map mode, effects/Puddles/PuddleMap.h)
	// UNOFFICIAL 2026-10-24 SmoothObjectNormals ([Shaders.PBR.Main], restart): the object and skin shaders' shadow lookups and sky ambient take
	// the vertex normal instead of the per-triangle one (Includes/Shadow.hlsl ShadowFacingNormal). 0: the shaders exactly as before.
	AppendDefine("OBJECT_SMOOTH_NORMALS", TheSettingManager->GetSettingI("Shaders.PBR.Main", "SmoothObjectNormals") ? "1" : "0");
	// UNOFFICIAL 2026-10-27 displacement ObjectBlend (TerrainTemplate.hlsl TESR_DisplaceDepth): with [Main.Main.Performance]
	// NvrDxvkDisplacement on at startup the land pixel shaders below 7 layers declare the scene's depth copy at s6, so the land's
	// tessellation shaders may read it (core/DxvkCompute.cpp RegisterDisplace). Defined only when on, and last, as above.
	if (TheSettingManager->GetSettingI("Main.Main.Performance", "NvrDxvkDisplacement"))
		AppendDefine("NVR_DISPLACE_DEPTH", "1");
	// UNOFFICIAL 2026-10-28 object displacement (ParallaxTemplate.hlsl NVR_DISPLACE_OBJECTS, [Shaders.POM.Displacement]): the parallax
	// objects' vertex and pixel shaders in the layout the object tessellation shaders read (fixed IO slots), under NVR DXVK only (the layout
	// carries a shadow position in COLOR1, which DXVK does not clamp). Defined only when on, and last, as above.
	if (DxvkCompute::DisplaceObjectsLayout())
		AppendDefine("NVR_DISPLACE_OBJECTS", "1");
	// UNOFFICIAL 2026-11-13 RT sun shadows' ForwardLookup (core/RtSunShadows.h; Includes/Shadow.hlsl RT_SUN_FORWARD): the sun lookup reads
	// the traced visibility in Mode 1. Only with RT sun shadows on at startup on the DXVK fork. Defined only when on, and last, as above.
	if (RtSunShadows::ForwardCompiled())
		AppendDefine("RT_SUN_FORWARD", "1");

}

void ShaderRecord::LogCompileTimes() { ShaderPrecompile::LogCompileTimes(); }	// UNOFFICIAL 2026-11-11 (ImGuiManager::Initialize)

/*
Loads a game shader by name from a subfolder (when given). It is compiled when no usable cache exists.
@returns the new record, or null when the shader is not used.
*/
// UNOFFICIAL 2026-11-18: the last compile in LoadShader failed for want of temp registers (X4505), for the caller of the NoCloud retry
static bool CompileOutOfRegisters = false;

ShaderRecord* ShaderRecord::LoadShader(const char* Name, const char* SubPath, ShaderTemplate Template, const char* CacheSubPath,
	const D3DXMACRO* Overrides) {
	CompileOutOfRegisters = false;
	TimeLogger loadClock;
	// UNOFFICIAL 2026-11-12 ShaderFallback: the template as given, for the retry without an optional feature (BuildDefines fills Template)
	const ShaderTemplate fallbackTemplate = Template;
	bool retryFallback = false;
	bool cloudRetry = false;	// UNOFFICIAL 2026-11-16 fast-restart: did not compile / was refused with the clouds' lookup: made again without it
	// UNOFFICIAL 2026-11-18 ShaderFallback for compile failures: it did not compile (here, on a worker, or known from an earlier start), and
	// whether that was X4505 (out of temp registers: the only failure a shorter shader cures; a typo in an edited include is not one). A
	// record with levels of its own (a cache sub-folder or overrides: lamp shadows, light-free, NoCloud ...) is its caller's to shorten.
	bool compileFailed = false, outOfRegisters = false, registerClash = false;
	const bool callerLevels = CacheSubPath != nullptr || Overrides != nullptr;
	ShaderPrecompile::StartOnce();	// UNOFFICIAL: the first shader starts the parallel compile (once)

	ShaderRecord* record = nullptr;
	ID3DXBuffer* source = nullptr;
	ID3DXBuffer* binary = nullptr;
	ID3DXBuffer* messages = nullptr;
	ID3DXConstantTable* table = nullptr;
	void* function = nullptr;
	const char* profile = "";

	// Folders: the shaders root, its Cache\ (plus CacheSubPath or SubPath), and the source's folder (plus SubPath).
	const std::string shadersRoot = ShadersPath;
	std::string sourceDir = shadersRoot;
	std::string cacheDir = shadersRoot + "Cache\\";
	if (SubPath) sourceDir += SubPath;
	if (CacheSubPath) {
		cacheDir += CacheSubPath;
		CreateFolders(cacheDir);	// nothing else writes there (every level: Deferred\Depth\ is two)
	}
	else if (SubPath) cacheDir += SubPath;

	const std::string sourcePath = sourceDir + (Template.Name != NULL ? Template.Name : Name) + ".hlsl";
	if (!FileExists(sourcePath.c_str())) {
		return record;
	}

	// UNOFFICIAL 2026-10-27, 2026-11-04: the game's 1POINT grass shaders (GRASS23x004-007.vso, GRASS23x001/003(TMS).pso: grass by a lamp
	// or fire) stay the game's own. NVR's took them over with [Shaders.Grass.Main] PointLights until 2026-11-04, when Physically-Based-
	// Reloaded's lamps on the grass ([Shaders.Grass.Lights], GRASS23x000TMS.pso) replaced it; its files are in VegasShaders-backups/
	// before_grass_port_20261104. Their cached builds from before are never loaded.
	if (!memcmp(Name, "GRASS23x00", 10) && (!strcmp(Name + 10, "4.vso") || !strcmp(Name + 10, "5.vso") || !strcmp(Name + 10, "6.vso") ||
		!strcmp(Name + 10, "7.vso") || !strcmp(Name + 10, "1TMS.pso") || !strcmp(Name + 10, "3TMS.pso") ||
		!strcmp(Name + 10, "1.pso") || !strcmp(Name + 10, "3.pso")))
		return record;

#if NVR_TEST_TOOLS
	// UNOFFICIAL 2026-10-30, test only (terrain flicker deep dive, docs/next/TERRAIN-FLICKER.md): [Main.Develop.Main] FailShaders, a list of
	// shader names ("SLS2132.pso,SLS2134.pso"), loads none of them, as a failed compile does (an older build's X4505 on the 6-layer
	// land): the game's own shader draws instead. Read at load (a restart). Missing key: nothing.
	{
		char fail[512];
		TheSettingManager->GetSettingS("Main.Develop.Main", "FailShaders", fail);
		const size_t length = strlen(Name);
		for (const char* f = strstr(fail, Name); f; f = strstr(f + 1, Name))
			if ((f == fail || f[-1] == ',' || f[-1] == ' ') && (f[length] == 0 || f[length] == ',' || f[length] == ' ')) {
				Logger::Log("UNOFFICIAL TEST FailShaders: %s not loaded (as a failed compile)", Name);
				return record;
			}
	}
#endif
	const std::string preprocessedPath = cacheDir + Name + ".hlsl";
	const std::string binaryPath = cacheDir + Name;

	D3DXMACRO* macros = &(Template.Defines[0]);

	BuildDefines(Template, Overrides);	// UNOFFICIAL 2026-10-14: in its own function, shared with ShaderPrecompile

	// UNOFFICIAL 2026-10-14 ParallelShaderCompile (ShaderPrecompile.h): the result a worker thread already made for this shader.
	const bool precompiled = ShaderPrecompile::Take(binaryPath.c_str(), &source, &binary, macros);	// (2026-11-16: only with the same defines)
	HRESULT preprocess = D3D_OK;
	if (!precompiled) {
		std::lock_guard<std::mutex> lock(CompileProgress::D3dxPreprocessMutex);
		preprocess = D3DXPreprocessShaderFromFileA(sourcePath.c_str(), macros, NULL, &source, &messages);
	}
	if (preprocess != D3D_OK) {
		logCompilerMessages(messages, Name);
	}
	else {
		const std::string portable = precompiled ? std::string() : PortableSource(source);
		bool recompile = false;

		if (strstr(Name, ".vso")) profile = "vs_3_0";
		else if (strstr(Name, ".pso")) profile = "ps_3_0";
		const bool pixelProfile = profile[0] == 'p';

		if (precompiled) {
			function = binary ? binary->GetBufferPointer() : NULL;
			compileFailed = !binary;	// (2026-11-18) the worker's compile failed
			CompileOutOfRegisters = outOfRegisters = compileFailed && ShaderPrecompile::TakenOutOfRegisters;
			EffectStatus::ShaderLoaded(EffectStatus::Precompiled);	// UNOFFICIAL 2026-11-01 counters
		}
		else {
			bool cacheOk = CheckCacheEntry(preprocessedPath.c_str(), binaryPath.c_str(), portable, true, &binary);
			if (!cacheOk && SeedFromShipped(preprocessedPath.c_str(), binaryPath.c_str(), portable, true)) {
				cacheOk = CheckCacheEntry(preprocessedPath.c_str(), binaryPath.c_str(), portable, true, &binary);
			}
			if (cacheOk && binary) {
				function = binary->GetBufferPointer();
				EffectStatus::ShaderLoaded(EffectStatus::CacheHit);	// UNOFFICIAL 2026-11-01
			}
			else {
				recompile = true;
			}
		}

		// (2026-11-17 fast-restart) this exact text did not compile with the clouds' lookup before: straight to the build without it (below)
		const bool knownCloudFailure = !precompiled && (recompile || !function) && !overridesName(Overrides, "FORWARD_CLOUD_SHADOWS") && KnownCloudFailure(preprocessedPath, source);
		if (knownCloudFailure) cloudRetry = compileFailed = true;
		// (2026-11-24 fd-complete) this exact text failed to compile at an earlier start: not compiled again (the fallbacks below act as then)
		const int knownFailure = !precompiled && (recompile || !function) && !knownCloudFailure ? KnownFailure(preprocessedPath, source) : 0;
		if (knownFailure) {
			compileFailed = true;
			CompileOutOfRegisters = outOfRegisters = knownFailure == 2;
			EffectStatus::ShaderLoaded(EffectStatus::CompileFailed);
			Logger::Log("UNOFFICIAL %s%s: this exact text did not compile at an earlier start (%s): not compiled again (any change to it compiles it again)",
				SubPath ? SubPath : "", Name, knownFailure == 2 ? "X4505, out of temp registers" : "a compiler error");
		}
		if (!precompiled && (recompile || !function) && !knownCloudFailure && !knownFailure) {
			// compile if option was enabled or compiled version not found
			CompileProgress::Begin();
			CompileProgress::NoteCurrent(Name);
			const auto compileStart = std::chrono::steady_clock::now();	// UNOFFICIAL 2026-11-11 (ShaderPrecompile::LogCompileTimes)
			{
				CompileProgress::CompileGate vaGate(ShaderPrecompile::ThreadCount());
				D3DXCompileShader((const char*)source->GetBufferPointer(), source->GetBufferSize(), NULL, NULL, "main", profile, NULL, &binary, &messages, NULL);
				// UNOFFICIAL 2026-10-29: D3DX ran out of ps_3_0 temp registers (X4505). Measured: the 6-layer land shaders SLS2132-2138 with terrain
				// blending and captured normals both on fail in Includes/Parallax.hlsl at flags 0 while 5 and 7 layers compile -- an allocation
				// quirk, not a real budget. Compiled again with D3DXSHADER_PREFER_FLOW_CONTROL, which keeps the same branches and fits (all 256
				// combinations of the land options at 6 layers: scratch terrain_sweep.py). Only after such a failure: every shader that compiles
				// at flags 0 keeps exactly that bytecode.
				if (!binary && messages && strstr((const char*)messages->GetBufferPointer(), "X4505")) {
					Logger::Log("UNOFFICIAL %s: out of temp registers at the default flags; compiling again with PREFER_FLOW_CONTROL", Name);
					EffectStatus::ShaderLoaded(EffectStatus::FlowControlRetry);	// UNOFFICIAL 2026-11-01
					EffectStatus::Level(Name, "compiled with PREFER_FLOW_CONTROL (X4505 at the default flags)", false);
					messages->Release(); messages = nullptr;
					if (table) { table->Release(); table = nullptr; }
					D3DXCompileShader((const char*)source->GetBufferPointer(), source->GetBufferSize(), NULL, NULL, "main", profile,
						D3DXSHADER_PREFER_FLOW_CONTROL, &binary, &messages, NULL);
				}
			}
			if (binary) CompileProgress::ShadersCompiled.fetch_add(1);
			ShaderPrecompile::MainCompiles.emplace_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compileStart).count(),
				binaryPath + (binary ? "" : " FAILED"));	// UNOFFICIAL 2026-11-11
			logCompilerMessages(messages, Name);
			EffectStatus::ShaderLoaded(binary ? EffectStatus::Compiled : EffectStatus::CompileFailed);	// UNOFFICIAL 2026-11-01
			if (!binary) {	// (2026-11-18)
				compileFailed = true;
				CompileOutOfRegisters = outOfRegisters = messages && strstr((const char*)messages->GetBufferPointer(), "X4505") != nullptr;
				registerClash = messages && strstr((const char*)messages->GetBufferPointer(), "X4500") != nullptr;
			}
			if (!binary && !registerClash) NoteFailure(preprocessedPath, source, messages ? (const char*)messages->GetBufferPointer() : nullptr);	// (2026-11-24 fd-complete)
			if (!binary && !registerClash) cloudRetry = cloudCodeIn(source) && !overridesName(Overrides, "FORWARD_CLOUD_SHADOWS");	// (2026-11-16 fast-restart)
			if (cloudRetry) NoteCloudFailure(preprocessedPath, source);	// (2026-11-17: not compiled again at the next start)
			if (!binary && !cloudRetry) EffectStatus::Level(Name, "FAILED to compile (the game's own shader draws instead)", false);
			if (binary) {
				function = binary->GetBufferPointer();
				if (!WriteCachePair(binaryPath, function, binary->GetBufferSize(), preprocessedPath, portable)) {
					Logger::Log("[WARNING] Shader cache: failed to write verified cache pair for %s", binaryPath.c_str());
				}

				if (Template.Name) Logger::Log("Shader compiled: %s using template: %s", binaryPath.c_str(), sourcePath.c_str());
				else Logger::Log("Shader compiled: %s", binaryPath.c_str());
			}
		}

		const HRESULT tableResult = function ? D3DXGetShaderConstantTableEx((const DWORD*)function, D3DXCONSTTABLE_LARGEADDRESSAWARE, &table) : E_FAIL;
		if (function && FAILED(tableResult)) {
			Logger::Log("Encountered an issue getting constant table for %s", Name); ReportError(tableResult);	// no record
		}
		else if (function) {
			D3DXCONSTANTTABLE_DESC tableDesc;
			HRESULT descResult = table->GetDesc(&tableDesc);
			ReportError(descResult);

			if (FAILED(descResult)) Logger::Log("Issues getting constants descriptions for %s", Name);
			else if (binary) {
				HRESULT created = E_FAIL;
				// UNOFFICIAL 2026-11-12 ShaderFallback: the slots as the runtime counts them (ShaderFallback.h THE COUNT). ShaderSlotCapOverride
				// (test only) refuses here what a driver with that cap would refuse; otherwise the device itself decides, below.
				const unsigned runtimeSlots = ShaderFallback::CountSlots((const DWORD*)function, D3DXGetShaderSize((const DWORD*)function) / 4);
				const bool overForcedCap = ShaderFallback::OverForcedCap(runtimeSlots, profile[0] == 'v');
				if (overForcedCap) created = D3DERR_INVALIDCALL;
				else if (profile[0] == 'v') {
					record = new ShaderRecordVertex(Name);
					// UNOFFICIAL 2026-10-27 (NVR DXVK 1.7-displace, core\DxvkCompute.h): with NvrDxvkDisplacement on at load, the land's
					// vertex shader is registered with its tessellation control shader. Off, or no NVR DXVK: nothing happens.
					record->DisplaceFamily = (unsigned char)DxvkCompute::RegisterDisplace(Name, Template.Name, Template.Defines, true, function, D3DXGetShaderSize((const DWORD*)function));
					created = TheRenderManager->device->CreateVertexShader((const DWORD*)function, &(static_cast<ShaderRecordVertex*>(record)->ShaderHandle));
				}
				else {
					record = new ShaderRecordPixel(Name);
					// UNOFFICIAL 2026-10-24 (NVR DXVK phase 2, core\DxvkCompute.h): a Compute\Replace\<Name>.spv is registered before the
					// device sees the bytecode, so DXVK binds it in this shader's place. No file, no extension: nothing happens.
					DxvkCompute::RegisterReplacement(Name, function, D3DXGetShaderSize((const DWORD*)function), Template.Name ? Template.Name : Name, macros);
					// UNOFFICIAL 2026-10-27 (NVR DXVK 1.7-displace): the land's pixel shaders with their tessellation evaluation shaders.
					record->DisplaceFamily = (unsigned char)DxvkCompute::RegisterDisplace(Name, Template.Name, Template.Defines, false, function, D3DXGetShaderSize((const DWORD*)function));
					created = TheRenderManager->device->CreatePixelShader((const DWORD*)function, &(static_cast<ShaderRecordPixel*>(record)->ShaderHandle));
					// UNOFFICIAL 2026-11-01 SameHeight (core/DisplaceHeight.h): a displaced object shader and its HeightMap sampler
					if (SUCCEEDED(created) && record->DisplaceFamily == DxvkCompute::kDisplaceObjects) {
						D3DXHANDLE height = table->GetConstantByName(NULL, "HeightMap");
						if (height) DisplaceHeight::Note(static_cast<ShaderRecordPixel*>(record)->ShaderHandle, (int)table->GetSamplerIndex(height));
					}
				}

				if (SUCCEEDED(created)) {
					record->CreateCT(source, table);
					// UNOFFICIAL 2026-10-27 displacement shadows (core/DisplaceShadows.h): the land pixel shaders and their layer counts, so the
					// land's own draws can be told apart (their per-layer height flags are taken there for the land's shadow draws).
					if (pixelProfile && Template.Name && !strcmp(Template.Name, "TerrainTemplate")) static_cast<ShaderRecordPixel*>(record)->IsLand = true;	// 2026-11-12 Puddles ObjectPuddles
					if (pixelProfile && Template.Name && !strcmp(Template.Name, "TerrainTemplate"))
						DxvkCompute::NoteLandPixelShader(static_cast<ShaderRecordPixel*>(record)->ShaderHandle, Template.Defines);
					// UNOFFICIAL 2026-10-28 LinearScene (core/LinearScene.h): the pixel shaders that can give linear light (LinearSceneOut).
					if (pixelProfile && Template.Name && (!strcmp(Template.Name, "ObjectTemplate") || !strcmp(Template.Name, "ParallaxTemplate") ||
						!strcmp(Template.Name, "SkinTemplate") || !strcmp(Template.Name, "TerrainTemplate") || !strcmp(Template.Name, "EnvTemplate"))) {
						if (isOne(lastDefinition(Template, "LINEAR_SCENE_ON"))) LinearScene::NoteCapable(static_cast<ShaderRecordPixel*>(record)->ShaderHandle);
						if (!strcmp(Template.Name, "EnvTemplate")) { }	// EnvTemplate converts for LinearScene only, not CapturedNormals G-buffer
						else {
						// UNOFFICIAL 2026-10-28 CapturedNormals (core/CapturedNormals.h): the pixel shaders that write the normal target (COLOR3).
						const char* capturedOn = lastDefinition(Template, "CAPTURED_NORMALS_ON");
						const bool writes = capturedOn && (!strcmp(capturedOn, "1") || !strcmp(capturedOn, "2") || !strcmp(capturedOn, "3") || !strcmp(capturedOn, "4"));	// (3: 2026-10-31 AlbedoBuffer; 4: 2026-11-14 GBufferV2)
						const bool writesNormal = writes && !hasDefine(Template, "DIFFUSE") && !hasDefine(Template, "ONLY_SPECULAR");
						if (writesNormal) CapturedNormals::NoteWriter(static_cast<ShaderRecordPixel*>(record)->ShaderHandle);
						if (writes) CapturedNormals::ViewEnsure(TheRenderManager->device);	// UNOFFICIAL 2026-11-14 GBufferView: compiled here, at record load (GBufferV2 only)
						// UNOFFICIAL 2026-10-29 MaterialBuffer: Object / Parallax / Terrain write it on COLOR2 (the skin templates' COLOR2 is the skin blur's)
						if (writes && Template.Name && (!strcmp(Template.Name, "ObjectTemplate") || !strcmp(Template.Name, "ParallaxTemplate") || !strcmp(Template.Name, "TerrainTemplate"))) {
							CapturedNormals::NoteMaterialWriter(static_cast<ShaderRecordPixel*>(record)->ShaderHandle);
							// UNOFFICIAL 2026-10-31 AlbedoBuffer: the same three templates write COLOR1 (the ONLY_SPECULAR records keep their highlightCopy there:
							// no writer); the ONLY_LIGHT / DIFFUSE records are counted apart (their albedo is the texture a later pass multiplies in)
							if (CapturedNormals::AlbedoCompiledIn()) {
								const bool specOnly = hasDefine(Template, "ONLY_SPECULAR");
								// (2026-11-16 fd-batchE: + the parallax light-only base pass, whose records name it AD, never ONLY_LIGHT; it writes its texture now)
								const bool lightOnly = hasDefine(Template, "ONLY_LIGHT") || hasDefine(Template, "DIFFUSE") || hasDefine(Template, "AD");
								if (!specOnly) CapturedNormals::NoteAlbedoWriter(static_cast<ShaderRecordPixel*>(record)->ShaderHandle, lightOnly);
							}
						}
						// UNOFFICIAL 2026-11-15 DeferredSkin (core/DeferredSkin.h): the skin's deferred record writes the whole G-buffer v2 (SkinTemplate.hlsl
						// SKIN_DEFERRED): the draw hook binds the material and albedo targets for it (the skin blur's are not bound for it)
						if (writes && !strcmp(Template.Name, "SkinTemplate") && hasDefine(Template, "LAMPS_DEFERRED") && CapturedNormals::AlbedoCompiledIn()) {
							CapturedNormals::NoteMaterialWriter(static_cast<ShaderRecordPixel*>(record)->ShaderHandle);
							CapturedNormals::NoteAlbedoWriter(static_cast<ShaderRecordPixel*>(record)->ShaderHandle, false);
						}
						// UNOFFICIAL 2026-11-12 CapturedCoverage (core/CapturedNormals.h CodeWriters): the records whose alpha is a code (skinned
						// gear: the normals' 2; the DeferredLamps records: the material's and the albedo's) take no part in it
						if (writes && (hasDefine(Template, "SKIN") || hasDefine(Template, "LAMPS_DEFERRED")))
							CapturedNormals::NoteCodeWriter(static_cast<ShaderRecordPixel*>(record)->ShaderHandle);
						if (writes && hasDefine(Template, "SKIN") && !hasDefine(Template, "LAMPS_DEFERRED"))
							CapturedNormals::NoteSkinCodeWriter(static_cast<ShaderRecordPixel*>(record)->ShaderHandle);
						// UNOFFICIAL 2026-10-29 ShadowContrast: the object shader's added lamp passes (DIFFUSE) give their shadows' light to it
						if (writes && PBRShaders::ShadowContrastCompiledIn() && !strcmp(Template.Name, "ObjectTemplate")) {
							if (hasDefine(Template, "DIFFUSE")) CapturedNormals::NoteContrastWriter(static_cast<ShaderRecordPixel*>(record)->ShaderHandle);
						}
						}
					}
					// UNOFFICIAL 2026-11-14 DeferredDistant (core/DeferredDistant.h): the far land's pixel shaders compiled with DISTANT_GBUFFER write all
					// three targets as the near land does (TerrainLODTemplate.hlsl); the lighting-free record's alpha is a code (CapturedCoverage: no part)
					if (pixelProfile && Template.Name && !strcmp(Template.Name, "TerrainLODTemplate") && isOne(lastDefinition(Template, "DISTANT_GBUFFER"))) {
						const char* capturedOn = lastDefinition(Template, "CAPTURED_NORMALS_ON");
						if (capturedOn && strcmp(capturedOn, "0")) {
							IDirect3DPixelShader9* handle = static_cast<ShaderRecordPixel*>(record)->ShaderHandle;
							CapturedNormals::NoteWriter(handle);
							if (strcmp(capturedOn, "1")) CapturedNormals::NoteMaterialWriter(handle);
							if (CapturedNormals::AlbedoCompiledIn()) CapturedNormals::NoteAlbedoWriter(handle, false);
							if (hasDefine(Template, "LAMPS_DEFERRED")) CapturedNormals::NoteCodeWriter(handle);
						}
					}
					// UNOFFICIAL 2026-11-12 foliage records (core/CapturedNormals.h GrassWriters / LeafWriters; audit items 1 and 9): the grass and
					// SpeedTree leaf pixel shaders (no templates) write the three records when compiled with the AlbedoBuffer level
					// (Includes/CapturedNormals.hlsl CAPTURED_FOLIAGE). The draw hook binds the targets for them; the keys are live there.
					if (pixelProfile && !Template.Name && CapturedNormals::AlbedoCompiledIn()) {
						const char* capturedOn = lastDefinition(Template, "CAPTURED_NORMALS_ON");
						if (capturedOn && (!strcmp(capturedOn, "3") || !strcmp(capturedOn, "4"))) {	// (4: 2026-11-14 GBufferV2)
							if (!_stricmp(Name, "GRASS23x000.pso") || !_stricmp(Name, "GRASS23x000TMS.pso"))
								CapturedNormals::NoteGrassWriter(static_cast<ShaderRecordPixel*>(record)->ShaderHandle);
							else if (!_stricmp(Name, "STLEAF2000.pso") || !_stricmp(Name, "STLEAF2000TMS.pso") || !_stricmp(Name, "STLEAF2001.pso") || !_stricmp(Name, "STLEAF2001TMS.pso"))
								CapturedNormals::NoteLeafWriter(static_cast<ShaderRecordPixel*>(record)->ShaderHandle);
							// UNOFFICIAL 2026-11-12 HairAndEyes (core/CapturedNormals.h BeamMarkers): the hair shaders, built at this level with
							// the mark for the deferred flashlight (SM3002 / SM3003.pso.hlsl FLASH_BEAM_MARK)
							else if (!_stricmp(Name, "SM3002.pso") || !_stricmp(Name, "SM3003.pso"))
								CapturedNormals::NoteBeamMarker(static_cast<ShaderRecordPixel*>(record)->ShaderHandle);
						}
					}
					// UNOFFICIAL 2026-10-17 LinearPreDecode (core/LinearPreDecode.h): ObjectTemplate pixel shaders compiled with linear lighting
					// and LIN_PREDECODE_ON read their colour constants already decoded; the constant hook decodes them while one is bound.
					if (pixelProfile && Template.Name && !strcmp(Template.Name, "ObjectTemplate")) {
						// (2026-10-28: the whole list; MANY_LAMPS_ON moved LIN_PREDECODE_ON one later)
						const bool linear = isOne(lastDefinition(Template, "LINEAR_LIGHTING_ON"));
						const bool predecode = isOne(lastDefinition(Template, "LIN_PREDECODE_ON"));
						if (linear && predecode) LinearPreDecode::Register(static_cast<ShaderRecordPixel*>(record)->ShaderHandle);
					}
					Logger::Log("Shader loaded: %s", binaryPath.c_str());
				}
				else {
					// UNOFFICIAL 2026-10-20 (P82 tester): which file, the device's answer and the compiler's slot count, so a report says why.
					// A shader longer than the driver takes is refused (the GTX 1070 took 3,596 slots and refused 3,820; a P82 tester's
					// RTX 4070 Ti SUPER refused the same shaders).
					unsigned slots = 0;
					ID3DXBuffer* listing = NULL;
					if (SUCCEEDED(D3DXDisassembleShader((const DWORD*)function, FALSE, NULL, &listing)) && listing) {
						const char* at = strstr((const char*)listing->GetBufferPointer(), "approximately ");
						if (at) sscanf_s(at, "approximately %u", &slots);
						listing->Release();
					}
					// UNOFFICIAL 2026-11-12 ShaderFallback: a default record's family is built again without an optional feature (the records
					// with their own levels, the lamp-shadow ones, are their callers' to shorten). [ERROR] only when the game's own shader
					// draws as a result: the line was "ERROR:", which no tool and no HEARTBEAT count picked up. D3DFail counts every one.
					const bool ownLevels = CacheSubPath != nullptr || Overrides != nullptr;
					EffectStatus::D3DFail(pixelProfile ? "CreatePixelShader refused a shader (too long for the driver)" : "CreateVertexShader refused a shader (too long for the driver)", (long)created);
					// (2026-11-16 fast-restart) the clouds' lookup goes first, before any feature or level of the caller's: without it the record is
					// exactly what it was before it was compiled in always (ForwardShadows off), and nothing visible is lost while it is off
					cloudRetry = cloudCodeIn(source) && !overridesName(Overrides, "FORWARD_CLOUD_SHADOWS");
					if (!ownLevels && !cloudRetry) retryFallback = ShaderFallback::OnRefused(Template.Name, runtimeSlots);
					Logger::Log("%s Failed to create DirectX shader for %s (%s): the device refused it (hr 0x%08X), %u instruction slots (%u as the runtime counts them, cap %u%s)%s",
						retryFallback || ownLevels || cloudRetry ? "[WARNING]" : "[ERROR]", Name, binaryPath.c_str(), (unsigned)created, slots, runtimeSlots,
						ShaderFallback::Cap(!pixelProfile), overForcedCap ? ", forced by ShaderSlotCapOverride: the device was not asked" : "",
						cloudRetry ? "; made again without the clouds' lookup (ForwardCloudShadows)" :
						retryFallback ? "; its family is built again without an optional feature (ShaderFallback)" :
						ownLevels ? "; a record with levels of its own: its caller decides" : ": the game's own shader draws instead");
					if (!retryFallback && !ownLevels && !cloudRetry) EffectStatus::Level(Name, "REFUSED by the device (too long): the game's own shader draws instead", false);
					ReportError(created);
					delete record;
					record = nullptr;
				}
			}
		}
	}

	loadClock.LogTime("ShaderRecord::LoadShader");

	// (2026-11-16 fast-restart) a worker's compile that failed comes here with no bytecode and no record: the same test
	if (!record && !retryFallback && !cloudRetry && !binary && source && !registerClash) {
		cloudRetry = cloudCodeIn(source) && !overridesName(Overrides, "FORWARD_CLOUD_SHADOWS");
		if (cloudRetry && !KnownCloudFailure(preprocessedPath, source)) NoteCloudFailure(preprocessedPath, source);	// (2026-11-17)
	}
	if (table) table->Release();
	for (ID3DXBuffer* buffer : { source, binary, messages })
		if (buffer) buffer->Release();
	// UNOFFICIAL 2026-11-16 fast-restart (core/ForwardCloudShadows.h): with the clouds' lookup it did not compile or the device refused it: the
	// same record without it (FORWARD_CLOUD_SHADOWS 0: exactly as it was built before the lookup was compiled in always), in its own cache
	// folder (Cache\NoCloud\...). If that loads, ForwardShadows works as off this session (so no surface goes without the clouds' shadow).
	if (cloudRetry) {
		std::vector<D3DXMACRO> cloudOff;
		for (const D3DXMACRO* o = Overrides; o && o->Name; o++) cloudOff.push_back(*o);
		cloudOff.push_back({ "FORWARD_CLOUD_SHADOWS", "0" });
		cloudOff.push_back({ NULL, NULL });
		const std::string sub = std::string("NoCloud\\") + (CacheSubPath ? CacheSubPath : SubPath ? SubPath : "");
		Logger::Log("[WARNING] UNOFFICIAL ForwardCloudShadows: %s%s did not %s with the clouds' lookup compiled in: made again without it", SubPath ? SubPath : "",
			Name, binary ? "load" : "compile (known from an earlier start, or now)");
		ShaderRecord* plain = LoadShader(Name, SubPath, fallbackTemplate, sub.c_str(), cloudOff.data());
		if (plain) ForwardCloudShadows::NoteMissing(Name);
		// UNOFFICIAL 2026-11-18 (a co-developer: terrain blending + Puddles on DXVK, X4505): it did not compile without the lookup either.
		// As a refused shader: its family loses the next optional feature (ShaderFallback order) and this one is made again; only when
		// nothing is left does the game's own shader draw it. (Before, the land with those settings was the game's: no feature was dropped
		// for a compile failure, and the deferred land record, made only after this one, was never tried.)
		else if (compileFailed && !callerLevels && CompileOutOfRegisters && ShaderFallback::OnCompileFailed(fallbackTemplate.Name)) {	// (the NoCloud build's own X4505)
			Logger::Log("[WARNING] %s did not compile with the clouds' lookup or without it (X4505 above: out of temp registers): its family is built again without an optional feature (ShaderFallback)", Name);
			FallbackPrepareFamily(fallbackTemplate.Name);
			return LoadShader(Name, SubPath, fallbackTemplate, CacheSubPath, Overrides);
		}
		return plain;
	}
	// (2026-11-18) the same for a record without the clouds' lookup in its source
	if (!record && !retryFallback && compileFailed && outOfRegisters && !callerLevels && ShaderFallback::OnCompileFailed(fallbackTemplate.Name)) {
		Logger::Log("[WARNING] %s did not compile (X4505 above: out of temp registers): its family is built again without an optional feature (ShaderFallback)", Name);
		retryFallback = true;
	}
	// UNOFFICIAL 2026-11-12 ShaderFallback: the device refused it and its family lost an optional feature: the family's shaders are
	// compiled again (worker threads, counted against the cap), then this one is loaded again, from the cache.
	if (retryFallback) {
		FallbackPrepareFamily(fallbackTemplate.Name);
		return LoadShader(Name, SubPath, fallbackTemplate, CacheSubPath, Overrides);
	}
	return record;
}

/**
* Builds this shader's TESR_ slots from its constant table.
* @param ShaderSource
* @param ConstantTable
*/
void ShaderRecord::CreateCT(ID3DXBuffer* ShaderSource, ID3DXConstantTable* ConstantTable) {
	D3DXCONSTANTTABLE_DESC tableDesc;
	D3DXCONSTANT_DESC constDesc;
	UINT descCount = 1;
	UInt32 floatSlot = 0;
	UInt32 texSlot = 0;

	const HRESULT descHr = ConstantTable->GetDesc(&tableDesc);
	if (FAILED(descHr)) Logger::Log("CreateCT : failed to get constants desc");
	ReportError(descHr);	// (logs nothing for success)

	//Logger::Log("CreateCT: Shader %s has %i constants", Name, ConstantTableDesc.Constants);
	//Logger::Log("%s", (const char*)ShaderSource->GetBufferPointer());

	// Count pass: the TESR_ floats and samplers, plus the two land-light markers (UNOFFICIAL 2026-10-25, LandLight.h: the game's SunDir in c18).
	bool sunDir18 = false, terrainSky = false;
	UInt32 newFloats = 0, newSamplers = 0;
	for (UINT c = 0; c < tableDesc.Constants; c++) {
		D3DXHANDLE handle = ConstantTable->GetConstant(NULL, c);
		ConstantTable->GetConstantDesc(handle, &constDesc, &descCount);
		if (!strcmp(constDesc.Name, "SunDir") && constDesc.RegisterSet == D3DXRS_FLOAT4 && constDesc.RegisterIndex == 18) sunDir18 = true;
		if (!strcmp(constDesc.Name, "TESR_TerrainSkyData")) terrainSky = true;
		if (!strcmp(constDesc.Name, "NVR_CloudSun") || !strcmp(constDesc.Name, "NVR_CloudSunVS")) CloudSunReg = true;	// UNOFFICIAL 2026-11-04 ForwardCloudShadows
		if (memcmp(constDesc.Name, "TESR_", 5) != 0) continue; // Only treat constants named with TESR prefix
		if (constDesc.RegisterSet == D3DXRS_FLOAT4) newFloats++;
		if (constDesc.RegisterSet == D3DXRS_SAMPLER) newSamplers++;
	}
	FloatShaderValuesCount += newFloats;
	TextureShaderValuesCount += newSamplers;

	IsLandLight = sunDir18 && terrainSky && Name && strstr(Name, ".pso");
	CloudSunFoliage = CloudSunReg && Name && (!_strnicmp(Name, "GRASS", 5) || !_strnicmp(Name, "STLEAF", 6));	// UNOFFICIAL 2026-11-16 fast-restart

	TimeLogger tableClock;
	// Arrays only for the kinds the shader has (a shader without TESR_ samplers keeps a null table).
	if (const UInt32 floats = FloatShaderValuesCount) FloatShaderValues = new ShaderFloatValue[floats];
	if (const UInt32 samplers = TextureShaderValuesCount) TextureShaderValues = new ShaderTextureValue[samplers];
	tableClock.LogTime("ShaderRecord::createCT Malloc");

	// Fill pass: one slot per TESR_ constant, in declaration order.
	for (UINT c = 0; c < tableDesc.Constants; c++) {
		D3DXHANDLE handle = ConstantTable->GetConstant(NULL, c);
		ConstantTable->GetConstantDesc(handle, &constDesc, &descCount);
		if (memcmp(constDesc.Name, "TESR_", 5) != 0) continue; // Only treat constants named with TESR prefix

		switch (constDesc.RegisterSet) {
		case D3DXRS_FLOAT4: {
			ShaderFloatValue& value = FloatShaderValues[floatSlot++];
			value.Name = constDesc.Name;
			value.Type = constDesc.Type;
			value.RegisterIndex = constDesc.RegisterIndex;
			value.RegisterCount = constDesc.RegisterCount;
			break;
		}
		case D3DXRS_SAMPLER: {
			ShaderTextureValue& tex = TextureShaderValues[texSlot];
			tex.Name = constDesc.Name;
			tex.Type = TextureRecord::GetTextureType(constDesc.Type);
			tex.RegisterIndex = constDesc.RegisterIndex;
			tex.RegisterCount = 1;
			tex.GetSamplerStateString(ShaderSource, constDesc.RegisterIndex);
			tex.GetTextureRecord();

			// mark this shader as needing to render depth/a buffer of the scene before the object can be rendered
			if (memcmp(constDesc.Name, "TESR_DepthBuffer", 17) == 0) HasDepthBuffer = true;
			if (memcmp(constDesc.Name, "TESR_RenderedBuffer", 20) == 0) HasRenderedBuffer = true;
			if (!strcmp(constDesc.Name, "TESR_TerrainBlendDepth")) HasTerrainBlendDepth = true;	// UNOFFICIAL terrain blending
			if (!strcmp(constDesc.Name, "TESR_DisplaceDepth")) HasDisplaceDepth = true;	// UNOFFICIAL 2026-10-27 displacement ObjectBlend

			texSlot++;
			break;
		}
		default:
			Logger::Log("Found unsupported constant type in shader constant table: %s : %d", constDesc.Name, (int)constDesc.RegisterSet);	// (2026-11-17: %d, was %s on the enum: a crash)
			break;
		}
	}

	tableClock.LogTime("ShaderRecord::createCT Done");
}


// extract info about texture from the shader source code
void ShaderTextureValue::GetSamplerStateString(ID3DXBuffer* Source, UINT32 SamplerIndex) {
	const std::string source((const char*)Source->GetBufferPointer(), Source->GetBufferSize());

	// The sampler's declaration: "register ( s<SamplerIndex> )" and the rest of its line.
	const size_t declAt = source.find("register ( s" + std::to_string(SamplerIndex) + " )");
	if (declAt == std::string::npos) return (void)Logger::Log("[ERROR] %s  cannot be binded: sampler index not found", Name.c_str());

	const size_t lineEnd = source.find("\n", declAt + 1);
	const std::string declLine = source.substr(declAt, lineEnd - declAt);

	//Only these samplers are bindable to an arbitrary texture
	const size_t angleOpen = declLine.find("<");
	const size_t angleClose = declLine.rfind(">");
	if (angleOpen != std::string::npos && angleClose != std::string::npos) {
		const std::string annotation = declLine.substr(angleOpen + 1, angleClose - angleOpen - 1);

		// find texture path
		if (annotation.find("ResourceName") != std::string::npos) {
			const size_t quoteOpen = annotation.find("\"");
			const size_t quoteClose = annotation.rfind("\"");
			std::string path = annotation.substr(quoteOpen + 1, quoteClose - 1 - quoteOpen);
			// 2026-11-17: a file under Data\Textures\, not a path out of it ("..\..\x" opened any file on the drive as a picture)
			bool inside = !path.empty() && path[0] != '\\' && path[0] != '/' && path.find(':') == std::string::npos;
			for (size_t at = path.find(".."); inside && at != std::string::npos; at = path.find("..", at + 2)) {
				const bool before = at == 0 || path[at - 1] == '\\' || path[at - 1] == '/';
				const bool after = at + 2 == path.size() || path[at + 2] == '\\' || path[at + 2] == '/';
				if (before && after) inside = false;
			}
			if (!inside) { Logger::Log("[ERROR] Sampler %s: ResourceName \"%s\" is not a file under Data\\Textures, not used", Name.c_str(), path.c_str()); path.clear(); }
			else path.insert(0, "Data\\Textures\\");
			TexturePath = path;
		}
	}

	// UNOFFICIAL 2026-10-19: the state block may run over several lines ('= sampler_state {' on the declaration's line, the states
	// and '};' below, as GunFX's VolumetricSmoke and BarrelHaze write them). Only the declaration's own line was searched, so those
	// samplers logged '[ERROR] ... Samplerstate description not found' at every start and silently ran with the default states
	// (WRAP, POINT) instead of their own (CLAMP, LINEAR for the half and quarter resolution smoke buffers).
	const size_t stateOpen = declLine.find("{");
	const size_t stateClose = declLine.rfind("}");
	if (stateOpen != std::string::npos && stateClose == std::string::npos) {
		const size_t blockStart = declAt + stateOpen;
		const size_t blockEnd = source.find("}", blockStart + 1);
		const size_t nextDeclaration = source.find("register", blockStart + 1);
		if (blockEnd != std::string::npos && (nextDeclaration == std::string::npos || blockEnd < nextDeclaration)) {
			std::string block = source.substr(blockStart + 1, blockEnd - blockStart - 1);
			for (char& c : block) if (c == '\r' || c == '\n' || c == '\t') c = ' ';
			SamplerString = block;
			return;
		}
	}
	const bool sameLineBlock = stateOpen != std::string::npos && stateClose != std::string::npos;
	if (sameLineBlock) SamplerString = declLine.substr(stateOpen + 1, stateClose - stateOpen - 1);
	else Logger::Log("[ERROR] during binding of %s : Samplerstate description not found", Name.c_str());
}


/*
* Creates the texture record for a sampler from its path and state string.
*/
void ShaderTextureValue::GetTextureRecord() {
	TimeLogger recordClock;
	if (!Type) return (void)Logger::Log("[ERROR] Sampler %s doesn't have a valid type", Name.c_str());	// Texture stays null

	TextureRecord* record = new TextureRecord();
	Texture = record;
	// A file texture is read now; game/NVR textures are found by name at the first SetCT.
	if (!TexturePath.empty()) record->Texture = TheTextureManager->GetFileTexture(TexturePath, Type);
	// The shader's own sampler_state block, when it has one, replaces the default states.
	if (!SamplerString.empty()) record->GetSamplerStates(trim(SamplerString));

	recordClock.LogTime("ShaderTextureValue::GetTextureRecord");
}


/*
* Points a float slot at its value in the shared constants table (or at a new custom one).
*/
void ShaderFloatValue::GetValueFromConstantTable() {
	auto& constants = TheShaderManager->ConstantsTable;
	const auto found = constants.find(Name);

	if (found != constants.end()) {
		Value = found->second;
	}
	else {
		Logger::Log("Custom constant found: %s", Name.c_str());
		// Not an NVR constant: a zeroed entry of its own, which SetCustomConstant can fill later.
		D3DXVECTOR4& custom = TheShaderManager->CustomConst[Name];
		custom = D3DXVECTOR4(0.0f, 0.0f, 0.0f, 0.0f);
		Value = &custom;
	}
}


/*
* Binds this shader's textures and uploads its constants.
*/
void ShaderRecord::SetCT() {
	MixCheck::SetPass(Name);	// UNOFFICIAL 2026-10-30 NvrDxvkMixCheck: the game shader the next binds and draws belong to

	// The scene so far, for shaders that read it: the current colour target copied, the depth resolved.
	if (HasRenderedBuffer) {
		IDirect3DSurface9* current = TheRenderManager->currentRTGroup->RenderTargets[0]->data->Surface;
		TheRenderManager->device->StretchRect(current, NULL, TheTextureManager->RenderedSurface, NULL, D3DTEXF_NONE);
	}
	if (HasDepthBuffer) {
		TheRenderManager->ResolveDepthBuffer(TheTextureManager->DepthTexture);
		if (SharedDrawState::WatchingDepth) SharedDrawState::DepthWrittenSinceCopy = true;
	}
	// UNOFFICIAL terrain blending: before the constants below are uploaded (it sets whether this draw blends), and the
	// first land bind of the world scene copies the depth drawn so far.
	if (HasTerrainBlendDepth && TheShaderManager->Shaders.Terrain) TheShaderManager->Shaders.Terrain->PrepareBlending();
	// UNOFFICIAL 2026-10-28 (object displacement): the fork has one tessellation state for every family, so a land or parallax-object shader
	// registered for it sends its family's state when the other's was the last sent (core/DxvkCompute.cpp DisplaceBind). The land and the
	// objects never share a pixel shader, and SetCT runs whenever the pixel shader changes.
	if (DisplaceFamily) DxvkCompute::DisplaceBind(DisplaceFamily);
	// UNOFFICIAL 2026-10-27 displacement ObjectBlend: the same copy, and whether this draw's tessellation may use it (Terrain.cpp).
	if (HasDisplaceDepth && TheShaderManager->Shaders.Terrain) TheShaderManager->Shaders.Terrain->PrepareDisplaceDepth();
	// UNOFFICIAL 2026-10-25 (LandLight.h): the light vector the last land draw lit with, then this bind's own turn.
	if (LandLight::Pending) LandLight::Read();
	if (IsLandLight) LandLight::Pending = true;
	// UNOFFICIAL 2026-11-04 ForwardCloudShadows: the clouds' constants with the shader, not only in the object pass hook: draws that do not
	// come through RenderPassStandardHook (and the land's lamp-shadow constants, c168-c172, PointShadowForward::BindTerrain) left c169 stale.
	if (CloudSunReg) ForwardCloudShadows::ForShader(TheRenderManager->device, CloudSunFoliage);

	// Pixel records start from empty stages (vertex records leave them alone); skip clearing stages we immediately rebind or already null.
	uint16_t boundStageMask = 0u;
	if (ClearSamplers) {
		for (UInt32 i = 0; i < TextureShaderValuesCount; i++) {
			const ShaderTextureValue& slot = TextureShaderValues[i];
			if (slot.Texture && slot.RegisterIndex < 16) boundStageMask |= (uint16_t)(1u << slot.RegisterIndex);
		}
		for (int stage = 0; stage < 16; stage++) {
			if (!(boundStageMask & (1u << stage)) && TheRenderManager->renderState->GetTexture(stage) != nullptr)
				TheRenderManager->renderState->SetTexture(stage, nullptr);
		}
	}

	// binds textures
	for (UInt32 i = 0; i < TextureShaderValuesCount; i++) {
		ShaderTextureValue& slot = TextureShaderValues[i];
		TextureRecord* tex = slot.Texture;
		// 2026-11-17: a sampler without a record (no valid type), or a register past the 16 stages (only a hand-made cached binary
		// can carry one): not bound. The game's own state arrays have 16 entries.
		if (!tex || slot.RegisterIndex >= 16) continue;
		if (tex->TextureRef) {
			// Always follow registered TextureManager slots (as EffectRecord::SetCT does), so a parked/swapped target
			// can never leave a dangling raw texture pointer even in standalone records.
			const bool wasNull = (tex->Texture == nullptr);
			tex->Texture = *tex->TextureRef;
			if (wasNull && tex->Texture) Logger::Log("%s : Texture %s Successfully bound", Name, slot.Name.c_str());
		}
		else if (tex->Texture == nullptr) {
			tex->BindTexture(slot.Name.c_str());
			if (tex->Texture) Logger::Log("%s : Texture %s Successfully bound", Name, slot.Name.c_str());
		}

		if (tex->Texture != nullptr) {
			TheRenderManager->renderState->SetTexture(slot.RegisterIndex, tex->Texture);

			for (int state = 1; state < SamplerStatesMax; state++) {
				if (TheRenderManager->renderState->GetSamplerState(slot.RegisterIndex, (D3DSAMPLERSTATETYPE)state) != tex->SamplerStates[state])
					TheRenderManager->SetSamplerState(slot.RegisterIndex, (D3DSAMPLERSTATETYPE)state, tex->SamplerStates[state]);
			}
		}
		else {
			// UNOFFICIAL 2026-10-17: once per shader and texture, not on every draw (each line is flushed to disk: a player's
			// log reached 450 MB, 1.5 million lines of TESR_ReflectionsEnv in 47 minutes; 95% of our own test logs).
			static std::unordered_set<const void*> warned;
			if (warned.insert(&slot).second)
				Logger::Log("%s : Texture %s was not bound (said once; it binds by itself if it appears later)", Name, slot.Name.c_str());
		}
	}

	// update constants
	for (UInt32 i = 0; i < FloatShaderValuesCount; i++) {
		ShaderFloatValue& constant = FloatShaderValues[i];

		if (constant.Value == nullptr) constant.GetValueFromConstantTable();
		if (constant.Value == nullptr) {
			Logger::Log("[Error] %s : Couldn't get value for Constant %s", Name, constant.Name.c_str());
			continue;
		}

		SkyProjection::JoinIfSky(constant.Value);	// UNOFFICIAL 2026-11-03 SkyOnWorker: the sky's results first, when this is one of them
		SetShaderConstantF(constant.RegisterIndex, constant.Value, constant.RegisterCount); // TODO: for matrices, rows and columns are inverted because of the way this works.
	}
}


// The record a replaced game shader draws with: its Exterior variant in a worldspace, its Interior one in a cell,
// else the Default one; null when it has none of those.
template <typename ShaderEx>
static auto PickRecord(ShaderEx* Shader, bool InWorldspace) {
	auto* variant = Shader->GetShaderRecord(InWorldspace ? ShaderRecordType::Exterior : ShaderRecordType::Interior);
	return variant ? variant : Shader->GetShaderRecord(ShaderRecordType::Default);
}

/*
* Hook: puts the replacement's handle in place when the game sets up a pass (the game's own when NVR is off).
*/
void NiD3DVertexShaderEx::SetupShader(IDirect3DVertexShader9* BoundHandle) {
	auto useGameShader = [this] { ShaderHandle = (IDirect3DVertexShader9*)ShaderHandleBackup; };

	// UNOFFICIAL 2026-11-04 (crash switching Effects off, always a grass pass): the grass (GRASS23x*) and SpeedTree (STLEAF/STFROND) vertex
	// shaders get a new D3D shader after the game made them, and the first is freed. ShaderHandleBackup kept that dead one, and the game's
	// shader was bound with it whenever NVR's was not (Effects off, or a shader NVR does not replace): DXVK crashed on it. A handle here that
	// is neither the kept one nor one of NVR's records was put in on the game's side: it becomes the game's shader.
	if (ShaderHandle && ShaderHandle != (IDirect3DVertexShader9*)ShaderHandleBackup) {
		bool ours = false;
		for (int slot = ShaderRecordType::Default; slot <= ShaderRecordType::Interior && !ours; slot++) {
			const ShaderRecordVertex* record = GetShaderRecord((ShaderRecordType)slot);
			ours = record && record->ShaderHandle == ShaderHandle;
		}
		if (!ours) {
			static unsigned told = 0;
			if (told++ < 40) Logger::Log("UNOFFICIAL vertex shader %s: the game's D3D shader was replaced (%p -> %p): the new one is kept as the game's", Name ? Name : "?",
				(void*)ShaderHandleBackup, (void*)ShaderHandle);
			GameShaderPairs::Forget(ShaderHandleBackup);
			ShaderHandleBackup = ShaderHandle;
			GameShaderPairs::NoteMade(Name, (IUnknown*)ShaderHandle, false);
		}
	}

	const bool isPOM = Name && !memcmp(Name, "PAR", 3);
	const bool nvrOff = (!Enabled && !isPOM) || !TheSettingManager->SettingsMain.Main.RenderEffects;
	if (nvrOff && ShaderHandleBackup) return useGameShader();

	// UNOFFICIAL 2026-10-22 MarkShaders, vanilla mode (test only): the vertex shaders SLS<VsFrom>..SLS<VsTo> as the game's own.
	if ((MarkShadersVanilla == 1 || MarkShadersVanilla == 3) && MarkShadersVsTo > 0 && ShaderHandleBackup && Name && !memcmp(Name, "SLS", 3)) {
		const int number = atoi(Name + 3);
		if (number >= MarkShadersVsFrom && number <= MarkShadersVsTo) return useGameShader();
	}

	if (ShaderRecordVertex* record = PickRecord(this, Player->GetWorldSpace() != nullptr)) {
		ShaderHandle = record->ShaderHandle;
		if (BoundHandle != ShaderHandle) record->SetCT();	// constants only when the handle changes
	}
	else if (ShaderHandleBackup) useGameShader();
}

void NiD3DVertexShaderEx::DisposeShader() {	// all three variants
	for (UInt32 slot = 0; slot < 3; slot++) {
		delete ShaderProg[slot];	// (delete of null does nothing)
		ShaderProg[slot] = NULL;
	}
}

ShaderRecordVertex* NiD3DVertexShaderEx::GetShaderRecord(ShaderRecordType Variant) {
	return static_cast<ShaderRecordVertex*>(NiD3DShaderProgram::GetShaderRecord(Variant));
}

// The game frees one of its shaders: our records go first, and the family forgets it.
void __fastcall NiD3DVertexShaderEx::Free(NiD3DVertexShaderEx* Shader) {
	// (2026-11-03) another plugin's shader: its slots are not NVR's records, nothing of NVR's to free
	if (!ShaderOwnership::Ours(Shader)) { ThisCall(0xE89B70, Shader); return; }
	ShaderOwnership::Forget(Shader);
	GameShaderPairs::Forget(Shader->ShaderHandleBackup);	// UNOFFICIAL 2026-11-13 (its handle goes with it)
	Shader->DisposeShader();
	if (ShaderCollection* family = TheShaderManager->GetShaderCollection(Shader->Name)) {
		auto& members = family->VertexShaderList;
		members.erase(std::remove(members.begin(), members.end(), Shader), members.end());
	}
	ThisCall(0xE89B70, Shader);	// the game's own free
}


/*
* Hook: picks the shader record whose handle this pass uses, and makes it current.
*/
void NiD3DPixelShaderEx::SetupShader(IDirect3DPixelShader9* BoundHandle) {
	ShaderRecordPixel::Current = nullptr;	// 2026-11-12 (Puddles first-person fix) set below when one of ours is bound
	auto useGameShader = [this] { ShaderHandle = (IDirect3DPixelShader9*)ShaderHandleBackup; };

	// UNOFFICIAL 2026-10-17 grass study, diagnostic (only while the F10 GPU profile is on, a few lines a run): the device's
	// states when a grass pixel shader is set up, to know how the game draws grass (alpha test, blend, depth, culling, coverage)
	// before its shader is changed. Read only.
	if (GpuTimer::Enabled && Name && !memcmp(Name, "GRASS", 5)) {
		static unsigned binds = 0;
		if (binds < 8 || (binds % 5000 == 0 && binds <= 50000)) {
			IDirect3DDevice9* d = TheRenderManager->device;
			DWORD s[13] = {};
			const D3DRENDERSTATETYPE k[13] = { D3DRS_ALPHATESTENABLE, D3DRS_ALPHAREF, D3DRS_ALPHAFUNC, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND,
				D3DRS_DESTBLEND, D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_ADAPTIVETESS_Y,
				D3DRS_MULTISAMPLEANTIALIAS };
			for (int i = 0; i < 13; i++) d->GetRenderState(k[i], &s[i]);
			Logger::Log("GRASS PROBE bind %u %s: alphatest %u ref %u func %u | blend %u src %u dst %u | z %u zwrite %u zfunc %u | cull %u colorwrite 0x%X | atoc 0x%08X msaa %u",
				binds, Name, s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8], s[9], s[10], s[11], s[12]);
		}
		binds++;
	}

	const bool isPOM = Name && !memcmp(Name, "PAR", 3);
	if ((!Enabled && !isPOM) || !TheSettingManager->SettingsMain.Main.RenderEffects) return useGameShader();

	// UNOFFICIAL 2026-10-22 MarkShaders (test only, [Shaders.PBR.Main] MarkShadersFrom/To, read each frame in UpdateConstants): the
	// pixel shaders SLS<from>..SLS<to> draw flat magenta, to see which shader draws a surface. ps_2_0, so any vertex shader fits.
	// Both 0 = off (the default): nothing below changes.
	if (MarkShadersTo > 0) {
		static int logged = 0;
		if (logged < 40) { logged++; Logger::Log("MarkShaders: pixel shader '%s' (range %d-%d)", Name ? Name : "(null)", MarkShadersFrom, MarkShadersTo); }
	}
	// MarkShadersFamily: 0 the SLS shaders, 1 the parallax (PAR) ones, 2 every other pixel shader (the range is ignored).
	const bool isSLS = Name && !memcmp(Name, "SLS", 3), isPAR = Name && !memcmp(Name, "PAR", 3);
	if (MarkShadersTo > 0 && Name && (MarkShadersFamily == 2 ? !isSLS && !isPAR : MarkShadersFamily == 1 ? isPAR : isSLS)) {
		const int number = atoi(Name + 3);
		if (MarkShadersFamily == 2 || (number >= MarkShadersFrom && number <= MarkShadersTo)) {
			static IDirect3DPixelShader9* magenta = nullptr;
			static bool tried = false;
			if (!tried) {
				tried = true;
				static const char src[] = "float4 main() : COLOR0 { return float4(1, 0, 1, 1); }";
				ID3DXBuffer* code = nullptr;
				if (SUCCEEDED(D3DXCompileShader(src, sizeof(src) - 1, NULL, NULL, "main", "ps_2_0", 0, &code, NULL, NULL)) && code) {
					TheRenderManager->device->CreatePixelShader((const DWORD*)code->GetBufferPointer(), &magenta);
					code->Release();
				}
				Logger::Log("MarkShaders: magenta shader %s", magenta ? "ready" : "FAILED");
			}
			if (MarkShadersVanilla == 1) return useGameShader();	// the game's own shader instead (with MarkShadersVsFrom/To for the vertex shaders that feed it)
			if (magenta && MarkShadersVanilla != 3) {	// 3: the vertex shaders only (the pixel shaders stay NVR's)
				ShaderHandle = magenta;
				return;
			}
		}
	}

	// UNOFFICIAL 2026-10-30 RT lamp shadows ExteriorForward: outdoors, the lit shader's lamp-shadow record while the traced lamps are live
	if (PointShadowForward::ExteriorActive && Player->GetWorldSpace()) {
		auto found = PointShadowForward::ExteriorRecords.find(this);
		if (found != PointShadowForward::ExteriorRecords.end()) {
			ShaderHandle = found->second->ShaderHandle;
			ShaderRecordPixel::Current = found->second;
			if (BoundHandle != ShaderHandle) found->second->SetCT();
			return;
		}
	}
	// UNOFFICIAL 2026-11-14 full deferred renderer (core/DeferredRenderer.h): every lit family's deferred record while the main list's G-buffer is
	// bound (indoors; mode 2 outdoors too once DeferredSun is ready). Off: nothing.
	if (ShaderRecordPixel* deferred = DeferredRenderer::Live ? DeferredRenderer::Choose(this, Player->GetWorldSpace() != nullptr) : nullptr) {
		ShaderHandle = deferred->ShaderHandle;
		ShaderRecordPixel::Current = deferred;
		if (BoundHandle != ShaderHandle) deferred->SetCT();
		return;
	}
	// UNOFFICIAL 2026-11-15 phase 4 skin (core/DeferredSkin.h): the skin's deferred record inside the G-buffer span. Off: nothing.
	if (ShaderRecordPixel* skin = DeferredSkin::Records.empty() ? nullptr : DeferredSkin::Choose(this, Player->GetWorldSpace() != nullptr)) {
		ShaderHandle = skin->ShaderHandle;
		ShaderRecordPixel::Current = skin;
		if (BoundHandle != ShaderHandle) skin->SetCT();
		return;
	}
	// UNOFFICIAL 2026-11-14 phase 3 foliage (core/DeferredFoliage.h): the leaf / grass deferred record inside the G-buffer span. Off: nothing.
	if (ShaderRecordPixel* foliage = DeferredFoliage::Live ? DeferredFoliage::Choose(this, Name) : nullptr) {
		ShaderHandle = foliage->ShaderHandle;
		ShaderRecordPixel::Current = foliage;
		if (BoundHandle != ShaderHandle) foliage->SetCT();
		return;
	}
	// UNOFFICIAL 2026-11-15 DeferredTransparents (core/DeferredTransparents.h): in the blended list indoors, the forward+ record (every lamp of
	// the pixel's froxel from the frame's table) while this frame's table and lists are there. Off: nothing.
	if (ShaderRecordPixel* forwardPlus = DeferredTransparents::Live ? DeferredTransparents::Choose(this) : nullptr) {
		ShaderHandle = forwardPlus->ShaderHandle;
		ShaderRecordPixel::Current = forwardPlus;
		if (BoundHandle != ShaderHandle) forwardPlus->SetCT();
		return;
	}
	const bool inWorldspace = Player->GetWorldSpace() != nullptr;
	if (ShaderRecordPixel* record = PickRecord(this, inWorldspace)) {
		ShaderHandle = record->ShaderHandle;
		ShaderRecordPixel::Current = record;
		if (BoundHandle != ShaderHandle) record->SetCT();
		if (GpuTimer::Enabled && !inWorldspace && record->PointShadowForward) InteriorRecordCensus::Count(Name, CapturedNormals::InSpan);	// (2026-11-16 fast-restart, log only)
	}
	else useGameShader();
}

// UNOFFICIAL 2026-11-16 fast-restart (core/LateInteriors.h): the Interior-record census, log only (F10 on).
namespace InteriorRecordCensus {
	static std::unordered_map<std::string, unsigned long long> ByName;
	static unsigned long long Binds = 0, InSpan = 0, Swaps = 0;
	static unsigned Frames = 0, LiveFrames = 0;
	void Count(const char* shaderName, bool inSpan) {
		Binds++;
		if (inSpan) InSpan++;
		if (shaderName) ByName[shaderName]++;
	}
	void Swap() { Swaps++; }
	void Frame(bool interior, bool rendererLive) {
		if (!GpuTimer::Enabled || !interior) { Frames = LiveFrames = 0; Binds = InSpan = Swaps = 0; ByName.clear(); return; }
		if (rendererLive) LiveFrames++;
		if (++Frames < 240) return;
		std::vector<std::pair<unsigned long long, std::string>> top;
		for (const auto& [name, n] : ByName) top.emplace_back(n, name);
		std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
		std::string names;
		for (size_t i = 0; i < top.size() && i < 16; i++) {
			char item[64]; sprintf_s(item, "%s%s %.1f", i ? ", " : "", top[i].second.c_str(), top[i].first / (double)Frames);
			names += item;
		}
		Logger::Log("INTERIOR RECORDS %u frames indoors (the deferred renderer live in %u), per frame: Interior-record binds %.1f (inside the G-buffer span %.1f, "
			"outside it %.1f), blended draws swapped to an Interior record %.2f; %u shaders bound one: %s", Frames, LiveFrames, Binds / (double)Frames,
			InSpan / (double)Frames, (Binds - InSpan) / (double)Frames, Swaps / (double)Frames, (unsigned)top.size(), names.empty() ? "none" : names.c_str());
		Frames = LiveFrames = 0; Binds = InSpan = Swaps = 0; ByName.clear();
	}
}


void NiD3DPixelShaderEx::DisposeShader() {	// all three variants
	for (UInt32 slot = 0; slot < 3; slot++) {
		delete ShaderProg[slot];	// (delete of null does nothing)
		ShaderProg[slot] = NULL;
	}
}

ShaderRecordPixel* NiD3DPixelShaderEx::GetShaderRecord(ShaderRecordType Variant) {
	return static_cast<ShaderRecordPixel*>(NiD3DShaderProgram::GetShaderRecord(Variant));
}

// As the vertex version above.
void ForgetPixelShaderSideRecords(NiD3DPixelShaderEx* Shader);	// ShaderManager.cpp

void __fastcall NiD3DPixelShaderEx::Free(NiD3DPixelShaderEx* Shader) {
	if (!ShaderOwnership::Ours(Shader)) { ThisCall(0xE89970, Shader); return; }	// (2026-11-03) as the vertex version
	ShaderOwnership::Forget(Shader);
	LateInteriors::Forget(Shader);	// UNOFFICIAL 2026-11-16 fast-restart (its lamp-shadow records are not made later)
	GameShaderPairs::Forget(Shader->ShaderHandleBackup);	// UNOFFICIAL 2026-11-13 (its handle goes with it)
	ForgetPixelShaderSideRecords(Shader);
	Shader->DisposeShader();
	if (ShaderCollection* family = TheShaderManager->GetShaderCollection(Shader->Name)) {
		auto& members = family->PixelShaderList;
		members.erase(std::remove(members.begin(), members.end(), Shader), members.end());
	}
	ThisCall(0xE89970, Shader);	// the game's own free
}

// Vertex records never clear the texture stages in SetCT; pixel records do.
ShaderRecordVertex::ShaderRecordVertex(const char* RecordName) : ShaderHandle(nullptr) { Name = RecordName; ClearSamplers = false; }
ShaderRecordPixel::ShaderRecordPixel(const char* RecordName) : ShaderHandle(nullptr) { Name = RecordName; ClearSamplers = true; }

ShaderRecordPixel* ShaderRecordPixel::Current = nullptr;

int ShaderRecordPixel::PuddleDataRegister() {
	if (PuddleDataReg == -2) {
		PuddleDataReg = -1;
		for (UInt32 i = 0; i < FloatShaderValuesCount; i++)
			if (!FloatShaderValues[i].Name.empty() && FloatShaderValues[i].Name == "TESR_PuddleData") { PuddleDataReg = (int)FloatShaderValues[i].RegisterIndex; break; }
	}
	return PuddleDataReg;
}

// UNOFFICIAL 2026-10-13: no handle when the driver refused the shader (LoadShader deletes the record then): releasing
// nothing crashed the game at startup instead of falling back to the game's own shader.
ShaderRecordVertex::~ShaderRecordVertex() { if (ShaderHandle) ShaderHandle->Release(); }
ShaderRecordPixel::~ShaderRecordPixel() {
	if (Current == this) Current = nullptr;
	LinearPreDecode::Unregister(ShaderHandle);	// UNOFFICIAL 2026-10-17 LinearPreDecode
	LinearScene::Unregister(ShaderHandle);
	CapturedNormals::ForgetHandle(ShaderHandle);
	DxvkCompute::ForgetLandPixelShader(ShaderHandle);
	if (ShaderHandle) ShaderHandle->Release();
}

void ShaderRecordVertex::SetShaderConstantF(UInt32 FirstRegister, D3DXVECTOR4* Data, UInt32 Count) {
	TheRenderManager->device->SetVertexShaderConstantF(FirstRegister, reinterpret_cast<const float*>(Data), Count);
}
void ShaderRecordPixel::SetShaderConstantF(UInt32 FirstRegister, D3DXVECTOR4* Data, UInt32 Count) {
	TheRenderManager->device->SetPixelShaderConstantF(FirstRegister, reinterpret_cast<const float*>(Data), Count);
}
