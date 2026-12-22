#pragma once
// UNOFFICIAL 2026-12-06 (1.10-assetbank): 64-bit ESM/ESP static world placement walker.
// Scans active load-order plugins for STAT/MSTT/SCOL definitions and target WRLD exterior REFRs,
// honoring RecordDeleted, RecordDisabled, XESP enable-parent, and load-order overrides, then buckets into 4096-unit cells.
// Included inside anonymous namespace in NvrAssetServer.inl (reuses NvrBsa::Inflate and NvrBsa::Utf8ToWide).

namespace NvrEsm {

constexpr uint32_t kRecCompressed = 0x00040000u;
constexpr uint32_t kRecDeleted    = 0x00000020u;
constexpr uint32_t kRecDisabled   = 0x00000800u;

inline uint32_t Tag(const char* s) {
	return (uint32_t)(uint8_t)s[0] | ((uint32_t)(uint8_t)s[1] << 8)
	     | ((uint32_t)(uint8_t)s[2] << 16) | ((uint32_t)(uint8_t)s[3] << 24);
}

inline std::string LowerAscii(const std::string& s) {
	std::string r = s;
	for (char& c : r) c = (char)std::tolower((unsigned char)c);
	return r;
}

inline bool SameName(const std::string& a, const std::string& b) {
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); i++)
		if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
	return true;
}

struct Header {
	uint32_t type, size, label, groupType;
};

class Reader {
public:
	explicit Reader(const std::string& pathUtf8) {
		file = CreateFileW(NvrBsa::Utf8ToWide(pathUtf8).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) return;
		LARGE_INTEGER sz = {};
		if (!GetFileSizeEx(file, &sz) || sz.QuadPart <= 0) {
			CloseHandle(file);
			file = INVALID_HANDLE_VALUE;
			return;
		}
		fileSize = (uint64_t)sz.QuadPart;
		buffer.resize(1u << 18);
	}
	~Reader() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
	bool Ok() const { return file != INVALID_HANDLE_VALUE; }
	uint64_t Size() const { return fileSize; }

	bool Read(uint64_t pos, void* dst, size_t n) {
		if (pos + n > fileSize) return false;
		if (n == 0) return true;
		if (pos >= winStart && pos + n <= winStart + winLen) {
			memcpy(dst, &buffer[(size_t)(pos - winStart)], n);
			return true;
		}
		auto readAt = [&](uint64_t off, void* out, DWORD bytes) -> bool {
			OVERLAPPED ov = {};
			ov.Offset     = (DWORD)(off & 0xFFFFFFFFull);
			ov.OffsetHigh = (DWORD)(off >> 32);
			DWORD got = 0;
			return ReadFile(file, out, bytes, &got, &ov) && got == bytes;
		};
		if (n > buffer.size()) return readAt(pos, dst, (DWORD)n);

		OVERLAPPED ov = {};
		ov.Offset     = (DWORD)(pos & 0xFFFFFFFFull);
		ov.OffsetHigh = (DWORD)(pos >> 32);
		DWORD got = 0;
		const DWORD toRead = (DWORD)std::min<uint64_t>(buffer.size(), fileSize - pos);
		if (!ReadFile(file, buffer.data(), toRead, &got, &ov) || got < n) {
			winStart = 0; winLen = 0;
			return false;
		}
		winStart = pos;
		winLen   = got;
		memcpy(dst, buffer.data(), n);
		return true;
	}

	bool ReadHeader(uint64_t pos, Header& h) {
		uint32_t raw[6];
		if (!Read(pos, raw, 24)) return false;
		h.type = raw[0]; h.size = raw[1]; h.label = raw[2]; h.groupType = raw[3];
		return true;
	}

private:
	HANDLE file = INVALID_HANDLE_VALUE;
	uint64_t fileSize = 0;
	std::vector<uint8_t> buffer;
	uint64_t winStart = 0;
	size_t winLen = 0;
};

inline bool RecordData(Reader& file, uint64_t pos, const Header& h, std::vector<uint8_t>& raw, std::vector<uint8_t>& data) {
	if (h.size > (64u << 20)) return false;
	raw.resize(h.size);
	if (h.size && !file.Read(pos + 24, raw.data(), h.size)) return false;
	if (!(h.label & kRecCompressed)) { data.swap(raw); return true; }
	if (h.size < 4) return false;
	uint32_t unpacked = 0;
	memcpy(&unpacked, raw.data(), 4);
	if (unpacked > (64u << 20)) return false;
	data.clear();
	return NvrBsa::Inflate(raw.data() + 4, h.size - 4, data, unpacked);
}

inline const uint8_t* FindSub(const std::vector<uint8_t>& data, uint32_t type, uint32_t& size) {
	size_t p = 0;
	uint32_t longSize = 0;
	while (p + 6 <= data.size()) {
		uint32_t t; uint16_t s;
		memcpy(&t, &data[p], 4);
		memcpy(&s, &data[p + 4], 2);
		p += 6;
		uint32_t n = s;
		if (longSize) { n = longSize; longSize = 0; }
		if (t == Tag("XXXX") && s == 4 && p + 4 <= data.size()) { memcpy(&longSize, &data[p], 4); p += 4; continue; }
		if (n > data.size() - p) return nullptr;
		if (t == type) { size = n; return &data[p]; }
		p += n;
	}
	return nullptr;
}

inline bool IsFilteredVisualModel(const std::string& edidLow, const std::string& modLow) {
	if (modLow.empty() || modLow.size() < 5) return true;
	if (modLow.compare(modLow.size() - 4, 4, ".nif") != 0) return true;
	// Precise path/marker filters only — avoid bare substrings like "dust" (matches "industrial"),
	// "plane" (matches "airplane"/hangars), "water" (matches "watertower"), or "beam" (matches "steelbeam").
	static const char* const kSkipPath[] = {
		"\\effects\\", "\\fx\\", "\\markers\\", "\\water\\", "\\mps\\",
		"\\imposter\\", "_imposter", "imposter.nif", "lightpollution", "fxglow",
		"editormarker", "xmarker", "triggerbox", "portalbox", "collision",
		"occluder", "occlusion", "navmesh", "roombound", "multibound",
		"lightcone", "godray", "_lod.nif", "lod.nif", "invisible", "tripwire"
	};
	for (const char* s : kSkipPath) {
		if (modLow.find(s) != std::string::npos) return true;
	}
	static const char* const kSkipEdid[] = {
		"editormarker", "xmarker", "trigger", "occluder", "occlusion",
		"roombound", "multibound", "portalbox", "soundmarker", "radiationmarker",
		"imposter", "lightpoll", "fxglow"
	};
	for (const char* s : kSkipEdid) {
		if (edidLow.find(s) != std::string::npos) return true;
	}
	return false;
}

inline std::string NormalizeMeshPath(const std::string& rawModl) {
	std::string s = LowerAscii(rawModl);
	for (char& c : s) if (c == '/') c = '\\';
	while (!s.empty() && s.front() == '\\') s.erase(s.begin());
	if (s.compare(0, 7, "meshes\\") != 0) s = "meshes\\" + s;
	return s;
}

inline void EulerXYZ(float rx, float ry, float rz, float m[3][3]) {
	const float cx = cosf(rx), sx = sinf(rx);
	const float cy = cosf(ry), sy = sinf(ry);
	const float cz = cosf(rz), sz = sinf(rz);
	m[0][0] = cy * cz;                 m[0][1] = cy * sz;                 m[0][2] = -sy;
	m[1][0] = sx * sy * cz - cx * sz;  m[1][1] = sx * sy * sz + cx * cz;  m[1][2] = sx * cy;
	m[2][0] = cx * sy * cz + sx * sz;  m[2][1] = cx * sy * sz - sx * cz;  m[2][2] = cx * cy;
}

inline void MatrixToEulerXYZ(const float m[3][3], float& rx, float& ry, float& rz) {
	const float sy = std::clamp(-m[0][2], -1.0f, 1.0f);
	ry = asinf(sy);
	if (fabsf(m[0][2]) < 0.99999f) {
		rx = atan2f(m[1][2], m[2][2]);
		rz = atan2f(m[0][1], m[0][0]);
	} else {
		rx = atan2f(-m[2][1], m[1][1]);
		rz = 0.0f;
	}
}

struct ScolPart {
	uint32_t statFid;
	float    pos[3];
	float    rot[3];
	float    scale;
};

struct ScolDef {
	std::vector<ScolPart> parts;
};

struct AltTex {
	std::string nodeNameLow;
	uint32_t    txstFid = 0;
	int32_t     index3D = 0;
};

struct OuterPlacement {
	std::string nifPath;
	float    pos[3];
	float    rot[3];
	float    scale;
	uint32_t refFid;
	uint32_t baseFid = 0;
	uint32_t xespParentFid;
	uint32_t xespFlags;
	uint32_t waterFid = 0;
	bool     isTree = false;
	bool     isBush = false;
	bool     isSpt  = false;
	bool     isWater = false;
};

struct WatrColors {
	float shallow[3] = { 52.0f / 255.0f, 75.0f / 255.0f, 66.0f / 255.0f };
	float deep[3]    = { 22.0f / 255.0f, 41.0f / 255.0f, 34.0f / 255.0f };
};

struct CellWaterInfo {
	bool     hasWater        = false;
	bool     hasCustomHeight = false;
	float    waterZ          = 0.0f;
	uint32_t waterFid        = 0;
};

struct SptDef {
	std::string billboardTex;
	std::string fallbackTex;
	float       width = 175.0f;
	float       height = 175.0f;
	bool        isBush = true;
};

struct GrasDef {
	std::string nifPath;
	uint8_t  density = 20;
	uint8_t  minSlope = 0;
	uint8_t  maxSlope = 90;
	float    heightRange = 0.2f;
};

struct TexPair {
	std::string diff;
	std::string norm;
	std::string envMask;
	std::string glow;
};

struct LandLoc {
	uint32_t pluginIdx = 0;
	uint64_t pos       = 0;
	Header   header    = {};
};

struct LandQuadData {
	TexPair  layers[4];
	uint32_t layerFids[4] = {};
	uint8_t  weights[289][4];
};

struct CellLandData {
	float        heights[33][33];
	float        normals[33][33][3];
	uint8_t      vclr[33][33][3];
	LandQuadData quads[4];
};

inline std::string NormalizeLandTexPath(const std::string& raw) {
	std::string s = LowerAscii(raw);
	for (char& c : s) if (c == '/') c = '\\';
	while (!s.empty() && s.front() == '\\') s.erase(s.begin());
	if (s.rfind("data\\", 0) == 0) s.erase(0, 5);
	if (!s.empty() && s.rfind("textures\\", 0) != 0) s.insert(0, "textures\\");
	return s;
}

inline std::string DeriveNormalTexPath(const std::string& diff) {
	if (diff.size() < 5) return {};
	if (diff.compare(diff.size() - 4, 4, ".dds") == 0)
		return diff.substr(0, diff.size() - 4) + "_n.dds";
	return {};
}

struct WorldCatalog {
	std::string worldFile;
	uint32_t    worldId = 0;
	bool        ready = false;
	uint32_t    statCount = 0;
	uint32_t    scolCount = 0;
	uint32_t    refCount = 0;
	uint32_t    landCount = 0;
	std::string dataDirCached;
	std::vector<std::string> pluginsCached;
	std::vector<std::vector<uint32_t>> masterMapsCached;
	std::unordered_map<uint32_t, TexPair> ltexTextures;
	std::unordered_map<uint32_t, TexPair> txstMap;
	std::unordered_map<uint32_t, std::vector<AltTex>> formAltTex;
	std::unordered_map<uint32_t, GrasDef> grasDefs;
	std::unordered_map<uint32_t, std::vector<uint32_t>> ltexGrasses;
	std::unordered_map<std::string, SptDef> sptDefs;
	std::unordered_map<int64_t, std::vector<LandLoc>> landLocs;
	std::unordered_map<int64_t, std::vector<OuterPlacement>> cells;
	std::unordered_map<uint32_t, WatrColors> watrMap;
	std::unordered_map<int64_t, CellWaterInfo> cellWater;
	bool     hasDefaultWater = false;
	float    defaultWaterZ   = -2300.0f;
	uint32_t defaultWaterFid = 0;

	static int64_t CellKey(int32_t cx, int32_t cy) {
		return ((int64_t)cx << 32) | (uint32_t)cy;
	}

	void ResolveWaterColors(uint32_t watrFid, float outShallow[3], float outDeep[3]) const {
		WatrColors def;
		const WatrColors* wc = &def;
		if (watrFid) {
			auto it = watrMap.find(watrFid);
			if (it != watrMap.end()) wc = &it->second;
		}
		if (wc == &def && defaultWaterFid) {
			auto it = watrMap.find(defaultWaterFid);
			if (it != watrMap.end()) wc = &it->second;
		}
		for (int i = 0; i < 3; i++) {
			outShallow[i] = wc->shallow[i];
			outDeep[i]    = wc->deep[i];
		}
	}

	bool GetCellWater(int32_t cx, int32_t cy, float& outZ, float outShallow[3], float outDeep[3], bool& outIsDefault) const {
		auto it = cellWater.find(CellKey(cx, cy));
		const CellWaterInfo* cwPtr = nullptr;
		if (it != cellWater.end()) {
			if (!it->second.hasWater) return false;
			cwPtr = &it->second;
		} else if (!hasDefaultWater) {
			return false;
		}
		if (cwPtr && cwPtr->hasCustomHeight) {
			outZ = cwPtr->waterZ;
			outIsDefault = false;
		} else if (hasDefaultWater) {
			outZ = defaultWaterZ;
			outIsDefault = true;
		} else {
			return false;
		}
		ResolveWaterColors(cwPtr ? cwPtr->waterFid : 0u, outShallow, outDeep);
		return true;
	}

	void Clear() {
		worldFile.clear();
		worldId = 0;
		ready = false;
		statCount = scolCount = refCount = landCount = 0;
		dataDirCached.clear();
		pluginsCached.clear();
		masterMapsCached.clear();
		ltexTextures.clear();
		txstMap.clear();
		formAltTex.clear();
		grasDefs.clear();
		ltexGrasses.clear();
		sptDefs.clear();
		landLocs.clear();
		cells.clear();
		watrMap.clear();
		cellWater.clear();
		hasDefaultWater = false;
		defaultWaterZ   = -2300.0f;
		defaultWaterFid = 0;
	}

	bool Scan(const std::string& dataDir, const std::vector<std::string>& plugins, const std::string& targetWorldFile, uint32_t targetWorldId) {
		Clear();
		worldFile = targetWorldFile;
		worldId   = targetWorldId;
		dataDirCached = dataDir;
		pluginsCached = plugins;
		masterMapsCached.resize(plugins.size());

		std::unordered_map<std::string, uint32_t> pluginByName;
		for (uint32_t i = 0; i < (uint32_t)plugins.size(); i++)
			pluginByName[LowerAscii(plugins[i])] = i;

		struct RawRef {
			uint32_t refFid = 0;
			uint32_t baseFid = 0;
			float    pos[3] = {};
			float    rot[3] = {};
			float    scale = 1.0f;
			uint32_t xespParentFid = 0;
			uint32_t xespFlags = 0;
		};
		std::unordered_map<uint32_t, std::string> statModels;
		std::unordered_map<uint32_t, uint8_t>     treeFids;
		std::unordered_map<uint32_t, uint32_t>    pwatWaterFids;
		std::unordered_map<uint32_t, ScolDef>     scolDefs;
		std::unordered_map<uint32_t, TexPair>     txstTextures;
		std::unordered_map<uint32_t, uint32_t>    ltexToTxst;
		std::unordered_map<uint32_t, TexPair>     ltexDirect;
		std::unordered_map<uint32_t, WatrColors>  watrColors;
		std::unordered_map<uint32_t, RawRef>      rawRefsById;

		std::vector<uint8_t> raw, data;
		const uint32_t tagSTAT = Tag("STAT"), tagMSTT = Tag("MSTT"), tagSCOL = Tag("SCOL"), tagTREE = Tag("TREE");
		const uint32_t tagACTI = Tag("ACTI"), tagDOOR = Tag("DOOR"), tagCONT = Tag("CONT"), tagFURN = Tag("FURN"), tagLIGH = Tag("LIGH"), tagTERM = Tag("TERM"), tagTACT = Tag("TACT");
		const uint32_t tagTXST = Tag("TXST"), tagLTEX = Tag("LTEX"), tagGRAS = Tag("GRAS");
		const uint32_t tagWATR = Tag("WATR"), tagPWAT = Tag("PWAT");
		const uint32_t tagWRLD = Tag("WRLD"), tagCELL = Tag("CELL"), tagLAND = Tag("LAND"), tagREFR = Tag("REFR");

		for (uint32_t pIdx = 0; pIdx < (uint32_t)plugins.size(); pIdx++) {
			Reader file(dataDir + "\\" + plugins[pIdx]);
			if (!file.Ok()) continue;

			Header th;
			if (!file.ReadHeader(0, th) || th.type != Tag("TES4") || !RecordData(file, 0, th, raw, data)) continue;
			std::vector<std::string> masters;
			for (size_t p = 0; p + 6 <= data.size(); ) {
				uint32_t t; uint16_t s;
				memcpy(&t, &data[p], 4);
				memcpy(&s, &data[p + 4], 2);
				p += 6;
				if (p + s > data.size()) break;
				if (t == Tag("MAST")) masters.emplace_back((const char*)&data[p], strnlen((const char*)&data[p], s));
				p += s;
			}
			std::vector<uint32_t> masterToGlobal(masters.size(), pIdx);
			for (size_t m = 0; m < masters.size(); m++) {
				auto it = pluginByName.find(LowerAscii(masters[m]));
				if (it != pluginByName.end()) masterToGlobal[m] = it->second;
			}
			masterMapsCached[pIdx] = masterToGlobal;

			auto canon = [&](uint32_t rawFid) -> uint32_t {
				const uint32_t mod = rawFid >> 24;
				const uint32_t g   = (mod < masterToGlobal.size()) ? masterToGlobal[mod] : pIdx;
				return (g << 24) | (rawFid & 0x00FFFFFFu);
			};

			auto isTargetWorld = [&](uint32_t rawWorldFid) -> bool {
				const uint32_t mod = rawWorldFid >> 24;
				const std::string& owner = (mod < masters.size()) ? masters[mod] : plugins[pIdx];
				return (rawWorldFid & 0x00FFFFFFu) == targetWorldId && SameName(owner, targetWorldFile);
			};

			auto parseTopStatic = [&](auto& self, uint64_t pos, uint64_t end, uint32_t expectTag) -> void {
				while (pos + 24 <= end) {
					Header h;
					if (!file.ReadHeader(pos, h)) return;
					if (h.type == Tag("GRUP")) {
						if (h.size < 24) return;
						self(self, pos + 24, pos + h.size, expectTag);
						pos += h.size;
						continue;
					}
					if (h.type == expectTag) {
						const uint32_t fid = canon(h.groupType);
						if (h.label & kRecDeleted) {
							statModels.erase(fid);
							treeFids.erase(fid);
							pwatWaterFids.erase(fid);
							formAltTex.erase(fid);
							scolDefs.erase(fid);
							txstTextures.erase(fid);
							ltexToTxst.erase(fid);
							ltexDirect.erase(fid);
							ltexGrasses.erase(fid);
							grasDefs.erase(fid);
							watrColors.erase(fid);
						} else if (RecordData(file, pos, h, raw, data)) {
							if (expectTag == tagWATR) {
								uint32_t dsz = 0;
								const uint8_t* dnam = FindSub(data, Tag("DNAM"), dsz);
								if (dnam && dsz >= 52) {
									WatrColors wc;
									wc.shallow[0] = (float)dnam[40] / 255.0f;
									wc.shallow[1] = (float)dnam[41] / 255.0f;
									wc.shallow[2] = (float)dnam[42] / 255.0f;
									wc.deep[0]    = (float)dnam[44] / 255.0f;
									wc.deep[1]    = (float)dnam[45] / 255.0f;
									wc.deep[2]    = (float)dnam[46] / 255.0f;
									watrColors[fid] = wc;
								}
							} else if (expectTag == tagPWAT) {
								uint32_t msz = 0, wsz = 0;
								const uint8_t* modl = FindSub(data, Tag("MODL"), msz);
								std::string md = (modl && msz > 0) ? LowerAscii(std::string((const char*)modl, strnlen((const char*)modl, msz))) : std::string();
								if (md.size() >= 5 && md.compare(md.size() - 4, 4, ".nif") == 0) {
									statModels[fid] = NormalizeMeshPath(md);
									uint32_t wfid = 0;
									const uint8_t* wnam = FindSub(data, Tag("WNAM"), wsz);
									if (wnam && wsz >= 4) {
										uint32_t rw = 0; memcpy(&rw, wnam, 4);
										wfid = canon(rw);
									}
									pwatWaterFids[fid] = wfid;
									treeFids.erase(fid);
									formAltTex.erase(fid);
								}
							} else if (expectTag == tagTXST) {
								uint32_t dsz = 0, nsz = 0, msz = 0, gsz = 0;
								const uint8_t* tx00 = FindSub(data, Tag("TX00"), dsz);
								const uint8_t* tx01 = FindSub(data, Tag("TX01"), nsz);
								const uint8_t* tx02 = FindSub(data, Tag("TX02"), msz);
								const uint8_t* tx03 = FindSub(data, Tag("TX03"), gsz);
								if (tx00 && dsz > 1) {
									TexPair tp;
									tp.diff = NormalizeLandTexPath(std::string((const char*)tx00, strnlen((const char*)tx00, dsz)));
									if (tx01 && nsz > 1)
										tp.norm = NormalizeLandTexPath(std::string((const char*)tx01, strnlen((const char*)tx01, nsz)));
									if (tx02 && msz > 1)
										tp.envMask = NormalizeLandTexPath(std::string((const char*)tx02, strnlen((const char*)tx02, msz)));
									if (tx03 && gsz > 1)
										tp.glow = NormalizeLandTexPath(std::string((const char*)tx03, strnlen((const char*)tx03, gsz)));
									if (tp.norm.empty()) tp.norm = DeriveNormalTexPath(tp.diff);
									if (!tp.diff.empty()) txstTextures[fid] = std::move(tp);
								}
							} else if (expectTag == tagGRAS) {
								uint32_t msz = 0, dsz = 0;
								const uint8_t* modl = FindSub(data, Tag("MODL"), msz);
								if (modl && msz > 1) {
									GrasDef gd;
									gd.nifPath = NormalizeMeshPath(LowerAscii(std::string((const char*)modl, strnlen((const char*)modl, msz))));
									const uint8_t* gdSub = FindSub(data, Tag("DATA"), dsz);
									if (gdSub && dsz >= 20) {
										gd.density  = gdSub[0];
										gd.minSlope = gdSub[1];
										gd.maxSlope = gdSub[2];
										memcpy(&gd.heightRange, gdSub + 16, 4);
										gd.heightRange = std::clamp(gd.heightRange, 0.0f, 1.0f);
									}
									if (!gd.nifPath.empty()) grasDefs[fid] = std::move(gd);
								}
							} else if (expectTag == tagLTEX) {
								uint32_t tsz = 0, isz = 0;
								const uint8_t* tnam = FindSub(data, Tag("TNAM"), tsz);
								if (tnam && tsz >= 4) {
									uint32_t rawTx = 0; memcpy(&rawTx, tnam, 4);
									ltexToTxst[fid] = canon(rawTx);
								} else {
									const uint8_t* icon = FindSub(data, Tag("ICON"), isz);
									if (icon && isz > 1) {
										TexPair tp;
										tp.diff = NormalizeLandTexPath(std::string((const char*)icon, strnlen((const char*)icon, isz)));
										tp.norm = DeriveNormalTexPath(tp.diff);
										if (!tp.diff.empty()) ltexDirect[fid] = std::move(tp);
									}
								}
								// Scan all GNAM (grass FormID) subrecords on this LTEX
								std::vector<uint32_t> gList;
								size_t gp = 0; uint32_t glong = 0;
								const uint32_t tagGNAM = Tag("GNAM");
								while (gp + 6 <= data.size()) {
									uint32_t t; uint16_t s;
									memcpy(&t, &data[gp], 4); memcpy(&s, &data[gp + 4], 2); gp += 6;
									uint32_t n = glong ? glong : s; glong = 0;
									if (t == Tag("XXXX") && s == 4 && gp + 4 <= data.size()) { memcpy(&glong, &data[gp], 4); gp += 4; continue; }
									if (n > data.size() - gp) break;
									if (t == tagGNAM && n >= 4) {
										uint32_t rawG = 0; memcpy(&rawG, &data[gp], 4);
										if (rawG) gList.push_back(canon(rawG));
									}
									gp += n;
								}
								if (!gList.empty()) ltexGrasses[fid] = std::move(gList);
								else ltexGrasses.erase(fid);
							} else if (expectTag == tagSCOL) {
								ScolDef def;
								size_t p = 0;
								uint32_t longSz = 0;
								uint32_t curStat = 0;
								while (p + 6 <= data.size()) {
									uint32_t t; uint16_t s;
									memcpy(&t, &data[p], 4);
									memcpy(&s, &data[p + 4], 2);
									p += 6;
									uint32_t n = longSz ? longSz : s;
									longSz = 0;
									if (t == Tag("XXXX") && s == 4 && p + 4 <= data.size()) { memcpy(&longSz, &data[p], 4); p += 4; continue; }
									if (n > data.size() - p) break;
									if (t == Tag("ONAM") && n >= 4) {
										uint32_t r = 0; memcpy(&r, &data[p], 4);
										curStat = canon(r);
									} else if (t == Tag("DATA") && curStat != 0) {
										for (size_t k = 0; k + 28 <= n; k += 28) {
											ScolPart part;
											part.statFid = curStat;
											memcpy(part.pos, &data[p + k], 12);
											memcpy(part.rot, &data[p + k + 12], 12);
											memcpy(&part.scale, &data[p + k + 24], 4);
											if (part.scale <= 0.0f) part.scale = 1.0f;
											def.parts.push_back(part);
										}
									}
									p += n;
								}
								if (!def.parts.empty()) scolDefs[fid] = std::move(def);
								else scolDefs.erase(fid);
							} else {
								uint32_t esz = 0, msz = 0;
								const uint8_t* edid = FindSub(data, Tag("EDID"), esz);
								const uint8_t* modl = FindSub(data, Tag("MODL"), msz);
								std::string ed = (edid && esz > 0) ? LowerAscii(std::string((const char*)edid, strnlen((const char*)edid, esz))) : std::string();
								std::string md = (modl && msz > 0) ? LowerAscii(std::string((const char*)modl, strnlen((const char*)modl, msz))) : std::string();
								if (expectTag == tagTREE && md.size() >= 5 && md.compare(md.size() - 4, 4, ".spt") == 0) {
									std::string stem = md.substr(0, md.size() - 4);
									const size_t slash = stem.find_last_of("\\/");
									if (slash != std::string::npos) stem = stem.substr(slash + 1);
									if (!stem.empty()) {
										SptDef sd = {};
										uint32_t bsz = 0, isz = 0;
										const uint8_t* bnam = FindSub(data, Tag("BNAM"), bsz);
										if (bnam && bsz >= 8) {
											float wh[2] = {};
											memcpy(wh, bnam, 8);
											if (std::isfinite(wh[0]) && wh[0] > 1.0f) sd.width  = std::clamp(wh[0], 32.0f, 2500.0f);
											if (std::isfinite(wh[1]) && wh[1] > 1.0f) sd.height = std::clamp(wh[1], 32.0f, 2500.0f);
										}
										const uint8_t* icon = FindSub(data, Tag("ICON"), isz);
										if (icon && isz > 1) {
											std::string ic = LowerAscii(std::string((const char*)icon, strnlen((const char*)icon, isz)));
											for (char& c : ic) if (c == '/') c = '\\';
											while (!ic.empty() && ic.front() == '\\') ic.erase(ic.begin());
											if (!ic.empty()) {
												sd.fallbackTex = (ic.compare(0, 9, "textures\\") == 0)
													? ic
													: ("textures\\trees\\leaves\\" + ic);
											}
										}
										sd.billboardTex = "textures\\trees\\billboards\\" + stem + ".dds";
										sd.isBush = (ed.find("bush") != std::string::npos
											|| ed.find("shrub") != std::string::npos
											|| ed.find("undergrowth") != std::string::npos
											|| stem.find("bush") != std::string::npos
											|| stem.find("shrub") != std::string::npos
											|| stem.find("undergrowth") != std::string::npos
											|| sd.height <= 340.0f);
										const std::string key = "spt:" + stem;
										statModels[fid] = key;
										sptDefs[key] = std::move(sd);
										treeFids[fid] = (uint8_t)((sd.isBush ? 2u : 1u) | 4u);
										formAltTex.erase(fid);
									} else {
										statModels.erase(fid);
										treeFids.erase(fid);
										formAltTex.erase(fid);
									}
								} else if (!IsFilteredVisualModel(ed, md)) {
									const std::string normMd = NormalizeMeshPath(md);
									statModels[fid] = normMd;
									const bool badBushWord = (normMd.find("bushulk") != std::string::npos
										|| normMd.find("ambush") != std::string::npos
										|| normMd.find("planter") != std::string::npos
										|| ed.find("bushulk") != std::string::npos
										|| ed.find("ambush") != std::string::npos
										|| ed.find("planter") != std::string::npos);
									const bool hasBushHint = normMd.find("creosote") != std::string::npos
										|| normMd.find("yucca") != std::string::npos
										|| normMd.find("mesquite") != std::string::npos
										|| normMd.find("cactus") != std::string::npos
										|| normMd.find("agave") != std::string::npos
										|| normMd.find("bramble") != std::string::npos
										|| normMd.find("fern") != std::string::npos
										|| normMd.find("sage") != std::string::npos
										|| normMd.find("tobacco") != std::string::npos
										|| normMd.find("tumbleweed") != std::string::npos
										|| normMd.find("brocflower") != std::string::npos
										|| normMd.find("xander") != std::string::npos
										|| normMd.find("datura") != std::string::npos
										|| normMd.find("horsenettle") != std::string::npos
										|| normMd.find("jalapeno") != std::string::npos
										|| normMd.find("buffalogourd") != std::string::npos
										|| normMd.find("shrub") != std::string::npos
										|| normMd.find("scrub") != std::string::npos
										|| normMd.find("undergrowth") != std::string::npos
										|| normMd.find("\\plants\\") != std::string::npos
										|| normMd.find("\\foliage\\") != std::string::npos
										|| ed.find("creosote") != std::string::npos
										|| ed.find("yucca") != std::string::npos
										|| ed.find("mesquite") != std::string::npos
										|| ed.find("cactus") != std::string::npos
										|| ed.find("agave") != std::string::npos
										|| (!badBushWord && (normMd.find("bush") != std::string::npos || ed.find("bush") != std::string::npos));
									const bool isTallTree = !hasBushHint && ((expectTag == tagTREE)
										|| normMd.find("\\trees\\") != std::string::npos
										|| normMd.find("joshua") != std::string::npos
										|| normMd.find("pinyon") != std::string::npos
										|| normMd.find("palm") != std::string::npos);
									const uint8_t tf = hasBushHint ? 2u : (isTallTree ? 1u : 0u);
									if (tf != 0u) treeFids[fid] = tf;
									else treeFids.erase(fid);
									// Parse MODS (Alternate Textures -> TXST overrides for billboards, rocks, buildings)
									uint32_t modsSz = 0;
									const uint8_t* mods = FindSub(data, Tag("MODS"), modsSz);
									if (mods && modsSz >= 4) {
										uint32_t cnt = 0;
										memcpy(&cnt, mods, 4);
										size_t mp = 4;
										std::vector<AltTex> alts;
										for (uint32_t ai = 0; ai < cnt && ai < 64u && mp + 4 <= modsSz; ai++) {
											uint32_t nlen = 0;
											memcpy(&nlen, mods + mp, 4); mp += 4;
											if (nlen > 512u || mp + nlen + 8 > modsSz) break;
											AltTex at;
											at.nodeNameLow = LowerAscii(std::string((const char*)(mods + mp), strnlen((const char*)(mods + mp), nlen)));
											mp += nlen;
											uint32_t rawTx = 0;
											memcpy(&rawTx, mods + mp, 4); mp += 4;
											memcpy(&at.index3D, mods + mp, 4); mp += 4;
											at.txstFid = canon(rawTx);
											if (at.txstFid) alts.push_back(std::move(at));
										}
										if (!alts.empty()) formAltTex[fid] = std::move(alts);
										else formAltTex.erase(fid);
									} else {
										formAltTex.erase(fid);
									}
								} else {
									statModels.erase(fid);
									treeFids.erase(fid);
									formAltTex.erase(fid);
								}
							}
						}
					}
					pos += 24 + (uint64_t)h.size;
				}
			};

			auto walkChildren = [&](auto& self, uint64_t pos, uint64_t end, bool haveCell, int32_t cellX, int32_t cellY, uint32_t cellId) -> void {
				while (pos + 24 <= end) {
					Header h;
					if (!file.ReadHeader(pos, h)) return;
					if (h.type == Tag("GRUP")) {
						if (h.size < 24) return;
						const int32_t gtype = (int32_t)h.groupType;
						if (gtype == 4 || gtype == 5)
							self(self, pos + 24, pos + h.size, false, 0, 0, 0);
						else if (gtype == 6)
							self(self, pos + 24, pos + h.size, haveCell && (h.label == cellId), cellX, cellY, cellId);
						else if (gtype == 8 || gtype == 9)
							self(self, pos + 24, pos + h.size, haveCell, cellX, cellY, cellId);
						pos += h.size;
						continue;
					}
					if (h.type == tagCELL) {
						cellId = h.groupType;
						haveCell = false;
						if (!(h.label & kRecDeleted) && RecordData(file, pos, h, raw, data)) {
							uint32_t xsz = 0;
							const uint8_t* xclc = FindSub(data, Tag("XCLC"), xsz);
							if (xclc && xsz >= 8) {
								int32_t xy[2] = {};
								memcpy(xy, xclc, 8);
								if (xy[0] >= -1024 && xy[0] <= 1024 && xy[1] >= -1024 && xy[1] <= 1024) {
									cellX = xy[0];
									cellY = xy[1];
									haveCell = true;
									auto [itCw, insertedCw] = cellWater.emplace(CellKey(cellX, cellY), CellWaterInfo{});
									CellWaterInfo& cw = itCw->second;
									if (insertedCw) cw.hasWater = true; // exterior cells inherit world water unless DATA clears bit 0x02
									uint32_t csz = 0, wsz = 0, wfsz = 0;
									const uint8_t* cdata = FindSub(data, Tag("DATA"), csz);
									if (cdata && csz >= 1) cw.hasWater = (cdata[0] & 0x02u) != 0u;
									const uint8_t* xclw = FindSub(data, Tag("XCLW"), wsz);
									if (xclw && wsz >= 4) {
										float wz = 0.0f; memcpy(&wz, xclw, 4);
										if (std::isfinite(wz) && fabsf(wz) < 1.0e9f) {
											cw.hasCustomHeight = true;
											cw.waterZ = wz;
										}
									}
									const uint8_t* xcwt = FindSub(data, Tag("XCWT"), wfsz);
									if (xcwt && wfsz >= 4) {
										uint32_t wf = 0; memcpy(&wf, xcwt, 4);
										cw.waterFid = canon(wf);
									}
								}
							}
						}
					} else if (h.type == tagLAND && haveCell) {
						const int64_t ck = CellKey(cellX, cellY);
						if (h.label & kRecDeleted) landLocs.erase(ck);
						else landLocs[ck].push_back(LandLoc { pIdx, pos, h });
					} else if (h.type == tagREFR) {
						const uint32_t refFid = canon(h.groupType);
						if (h.label & (kRecDeleted | kRecDisabled)) {
							rawRefsById.erase(refFid);
						} else if (RecordData(file, pos, h, raw, data)) {
							uint32_t nsz = 0, dsz = 0, ssz = 0, xsz = 0, xpsz = 0;
							if (FindSub(data, Tag("XPRM"), xpsz) || ((h.label & 0x00000400u) != 0u && FindSub(data, Tag("XSRF"), xpsz))) {
								rawRefsById.erase(refFid);
								pos += 24 + (uint64_t)h.size;
								continue;
							}
							const uint8_t* nameSub = FindSub(data, Tag("NAME"), nsz);
							const uint8_t* dataSub = FindSub(data, Tag("DATA"), dsz);
							if (nameSub && nsz >= 4 && dataSub && dsz >= 24) {
								uint32_t rawBase = 0;
								memcpy(&rawBase, nameSub, 4);
								const uint32_t baseFid = canon(rawBase);

								float posRot[6];
								memcpy(posRot, dataSub, 24);
								float scale = 1.0f;
								const uint8_t* xscl = FindSub(data, Tag("XSCL"), ssz);
								if (xscl && ssz >= 4) memcpy(&scale, xscl, 4);
								scale = std::clamp(scale, 0.05f, 20.0f);

								uint32_t xespParent = 0, xespFlags = 0;
								const uint8_t* xesp = FindSub(data, Tag("XESP"), xsz);
								if (xesp && xsz >= 5) {
									uint32_t rawPar = 0;
									memcpy(&rawPar, xesp, 4);
									xespParent = canon(rawPar);
									xespFlags  = xesp[4];
								}

								RawRef rr = {};
								rr.refFid        = refFid;
								rr.baseFid       = baseFid;
								rr.pos[0]        = posRot[0]; rr.pos[1] = posRot[1]; rr.pos[2] = posRot[2];
								rr.rot[0]        = posRot[3]; rr.rot[1] = posRot[4]; rr.rot[2] = posRot[5];
								rr.scale         = scale;
								rr.xespParentFid = xespParent;
								rr.xespFlags     = xespFlags;
								rawRefsById[refFid] = rr;
							}
						}
					}
					pos += 24 + (uint64_t)h.size;
				}
			};

			uint64_t pos = 24 + (uint64_t)th.size;
			while (pos + 24 <= file.Size()) {
				Header gh;
				if (!file.ReadHeader(pos, gh) || gh.type != Tag("GRUP") || gh.size < 24) break;
				if (gh.groupType == 0) {
					if (gh.label == tagSTAT || gh.label == tagMSTT || gh.label == tagSCOL || gh.label == tagTREE ||
					    gh.label == tagACTI || gh.label == tagDOOR || gh.label == tagCONT || gh.label == tagFURN || gh.label == tagLIGH ||
					    gh.label == tagTERM || gh.label == tagTACT ||
					    gh.label == tagTXST || gh.label == tagLTEX || gh.label == tagGRAS ||
					    gh.label == tagWATR || gh.label == tagPWAT) {
						parseTopStatic(parseTopStatic, pos + 24, pos + gh.size, gh.label);
					} else if (gh.label == tagWRLD) {
						for (uint64_t p = pos + 24, end = pos + gh.size; p + 24 <= end; ) {
							Header w;
							if (!file.ReadHeader(p, w)) break;
							if (w.type == Tag("GRUP")) {
								if (w.size < 24) break;
								if ((int32_t)w.groupType == 1 && isTargetWorld(w.label))
									walkChildren(walkChildren, p + 24, p + w.size, false, 0, 0, 0);
								p += w.size;
							} else {
								if (w.type == tagWRLD && !(w.label & kRecDeleted) && isTargetWorld(w.groupType) &&
								    RecordData(file, p, w, raw, data)) {
									uint32_t dsz = 0, n2sz = 0, n3sz = 0;
									const uint8_t* dnam = FindSub(data, Tag("DNAM"), dsz);
									if (dnam && dsz >= 8) {
										float defH[2] = {};
										memcpy(defH, dnam, 8);
										if (std::isfinite(defH[1]) && fabsf(defH[1]) < 1.0e9f) {
											hasDefaultWater = true;
											defaultWaterZ   = defH[1];
										}
									}
									const uint8_t* nam2 = FindSub(data, Tag("NAM2"), n2sz);
									if (nam2 && n2sz >= 4) {
										uint32_t wf = 0; memcpy(&wf, nam2, 4);
										defaultWaterFid = canon(wf);
									}
									if (!defaultWaterFid) {
										const uint8_t* nam3 = FindSub(data, Tag("NAM3"), n3sz);
										if (nam3 && n3sz >= 4) {
											uint32_t wf = 0; memcpy(&wf, nam3, 4);
											defaultWaterFid = canon(wf);
										}
									}
								}
								p += 24 + (uint64_t)w.size;
							}
						}
					}
				}
				pos += gh.size;
			}
		}

		watrMap = std::move(watrColors);
		txstMap = std::move(txstTextures);
		for (const auto& kv : ltexDirect) ltexTextures[kv.first] = kv.second;
		for (const auto& kv : ltexToTxst) {
			auto it = txstMap.find(kv.second);
			if (it != txstMap.end()) ltexTextures[kv.first] = it->second;
		}
		landCount = (uint32_t)landLocs.size();
		statCount = (uint32_t)statModels.size();
		scolCount = (uint32_t)scolDefs.size();
		// Pass 2: resolve surviving REFRs against final load-order winning STAT/MSTT/SCOL definitions
		auto emitPlacement = [&](OuterPlacement&& pl) {
			const int32_t cx = (int32_t)floorf(pl.pos[0] / 4096.0f);
			const int32_t cy = (int32_t)floorf(pl.pos[1] / 4096.0f);
			if (cx < -1024 || cx > 1024 || cy < -1024 || cy > 1024) return;
			cells[CellKey(cx, cy)].push_back(std::move(pl));
			refCount++;
		};
		for (const auto& kv : rawRefsById) {
			const RawRef& rr = kv.second;
			auto itStat = statModels.find(rr.baseFid);
			if (itStat != statModels.end()) {
				OuterPlacement pl = {};
				pl.nifPath = itStat->second;
				memcpy(pl.pos, rr.pos, 12);
				memcpy(pl.rot, rr.rot, 12);
				pl.scale = rr.scale;
				pl.refFid = rr.refFid;
				pl.baseFid = rr.baseFid;
				pl.xespParentFid = rr.xespParentFid;
				pl.xespFlags = rr.xespFlags;
				auto itTf = treeFids.find(rr.baseFid);
				const uint8_t tf = (itTf != treeFids.end()) ? itTf->second : 0u;
				pl.isTree = (tf & 1u) != 0u;
				pl.isBush = (tf & 2u) != 0u;
				pl.isSpt  = (tf & 4u) != 0u;
				auto itPw = pwatWaterFids.find(rr.baseFid);
				if (itPw != pwatWaterFids.end()) {
					pl.isWater  = true;
					pl.waterFid = itPw->second;
				}
				emitPlacement(std::move(pl));
			} else {
				auto itScol = scolDefs.find(rr.baseFid);
				if (itScol == scolDefs.end()) continue;
				float rP[3][3];
				EulerXYZ(rr.rot[0], rr.rot[1], rr.rot[2], rP);
				for (const ScolPart& sp : itScol->second.parts) {
					auto itPartModel = statModels.find(sp.statFid);
					if (itPartModel == statModels.end()) continue;
					float rL[3][3], rW[3][3];
					EulerXYZ(sp.rot[0], sp.rot[1], sp.rot[2], rL);
					for (int r = 0; r < 3; r++)
						for (int c = 0; c < 3; c++)
							rW[r][c] = rP[r][0]*rL[0][c] + rP[r][1]*rL[1][c] + rP[r][2]*rL[2][c];
					OuterPlacement pl = {};
					pl.nifPath = itPartModel->second;
					for (int i = 0; i < 3; i++)
						pl.pos[i] = rr.pos[i] + rr.scale * (rP[i][0]*sp.pos[0] + rP[i][1]*sp.pos[1] + rP[i][2]*sp.pos[2]);
					MatrixToEulerXYZ(rW, pl.rot[0], pl.rot[1], pl.rot[2]);
					pl.scale = std::clamp(rr.scale * sp.scale, 0.05f, 20.0f);
					pl.refFid = rr.refFid;
					pl.baseFid = sp.statFid;
					pl.xespParentFid = rr.xespParentFid;
					pl.xespFlags = rr.xespFlags;
					auto itTf = treeFids.find(sp.statFid);
					const uint8_t tf = (itTf != treeFids.end()) ? itTf->second : 0u;
					pl.isTree = (tf & 1u) != 0u;
					pl.isBush = (tf & 2u) != 0u;
					pl.isSpt  = (tf & 4u) != 0u;
					emitPlacement(std::move(pl));
				}
			}
		}
		ready = true;
		return true;
	}

	bool ReadCellLand(int32_t cx, int32_t cy, CellLandData& out) const {
		auto it = landLocs.find(CellKey(cx, cy));
		if (it == landLocs.end() || it->second.empty()) return false;

		std::vector<uint8_t> raw, data;
		uint32_t vhgtSz = 0;
		const uint8_t* vhgt = nullptr;
		size_t chosenIdx = 0;
		for (size_t i = it->second.size(); i > 0; i--) {
			const LandLoc& cand = it->second[i - 1];
			if (cand.pluginIdx >= pluginsCached.size()) continue;
			Reader file(dataDirCached + "\\" + pluginsCached[cand.pluginIdx]);
			if (!file.Ok()) continue;
			if (!RecordData(file, cand.pos, cand.header, raw, data)) continue;
			vhgt = FindSub(data, Tag("VHGT"), vhgtSz);
			if (vhgt && vhgtSz >= 4u + 33u * 33u) { chosenIdx = i - 1; break; }
			vhgt = nullptr;
		}
		if (!vhgt) return false;
		const LandLoc& loc = it->second[chosenIdx];

		uint32_t vnmlSz = 0, vclrSz = 0;
		const uint8_t* vnml = FindSub(data, Tag("VNML"), vnmlSz);
		if (vnml && vnmlSz < 33u * 33u * 3u) vnml = nullptr;
		const uint8_t* vclr = FindSub(data, Tag("VCLR"), vclrSz);
		if (vclr && vclrSz < 33u * 33u * 3u) vclr = nullptr;

		float offset = 0.0f;
		memcpy(&offset, vhgt, 4);
		const int8_t* steps = reinterpret_cast<const int8_t*>(vhgt + 4);
		float rowStart = offset;
		for (int r = 0; r < 33; r++) {
			rowStart += (float)steps[r * 33];
			float v = rowStart;
			for (int c = 0; c < 33; c++) {
				if (c > 0) v += (float)steps[r * 33 + c];
				out.heights[r][c] = v * 8.0f;
				if (vclr) {
					const size_t vi = ((size_t)r * 33u + (size_t)c) * 3u;
					out.vclr[r][c][0] = vclr[vi + 0];
					out.vclr[r][c][1] = vclr[vi + 1];
					out.vclr[r][c][2] = vclr[vi + 2];
				} else {
					out.vclr[r][c][0] = 255u;
					out.vclr[r][c][1] = 255u;
					out.vclr[r][c][2] = 255u;
				}
			}
		}

		for (int r = 0; r < 33; r++) {
			for (int c = 0; c < 33; c++) {
				float nx = 0.0f, ny = 0.0f, nz = 1.0f;
				if (vnml) {
					const size_t vi = ((size_t)r * 33u + (size_t)c) * 3u;
					nx = (float)(int8_t)vnml[vi + 0] / 127.0f;
					ny = (float)(int8_t)vnml[vi + 1] / 127.0f;
					nz = (float)(int8_t)vnml[vi + 2] / 127.0f;
				} else {
					const int c0 = (c > 0) ? c - 1 : c, c1 = (c < 32) ? c + 1 : c;
					const int r0 = (r > 0) ? r - 1 : r, r1 = (r < 32) ? r + 1 : r;
					const float dhdx = (out.heights[r][c1] - out.heights[r][c0]) / (float)((c1 - c0) * 128);
					const float dhdy = (out.heights[r1][c] - out.heights[r0][c]) / (float)((r1 - r0) * 128);
					nx = -dhdx; ny = -dhdy; nz = 1.0f;
				}
				const float len = sqrtf(nx * nx + ny * ny + nz * nz);
				if (len > 1.0e-5f) { nx /= len; ny /= len; nz /= len; }
				else { nx = 0.0f; ny = 0.0f; nz = 1.0f; }
				out.normals[r][c][0] = nx;
				out.normals[r][c][1] = ny;
				out.normals[r][c][2] = nz;
			}
		}

		const auto& mmap = masterMapsCached[loc.pluginIdx];
		auto canon = [&](uint32_t rawFid) -> uint32_t {
			const uint32_t mod = rawFid >> 24;
			const uint32_t g   = (mod < mmap.size()) ? mmap[mod] : loc.pluginIdx;
			return (g << 24) | (rawFid & 0x00FFFFFFu);
		};

		struct AlphaLayer {
			uint16_t layerIdx = 0;
			uint32_t ltexFid  = 0;
			float    alpha[289] = {};
		};
		uint32_t baseLtex[4] = {};
		std::vector<AlphaLayer> quadAlphas[4];
		int curQuad = -1;
		int curAlphaIdx = -1;

		size_t p = 0;
		uint32_t longSz = 0;
		const uint32_t tagBTXT = Tag("BTXT"), tagATXT = Tag("ATXT"), tagVTXT = Tag("VTXT");
		while (p + 6 <= data.size()) {
			uint32_t t; uint16_t s;
			memcpy(&t, &data[p], 4);
			memcpy(&s, &data[p + 4], 2);
			p += 6;
			uint32_t n = longSz ? longSz : s;
			longSz = 0;
			if (t == Tag("XXXX") && s == 4 && p + 4 <= data.size()) { memcpy(&longSz, &data[p], 4); p += 4; continue; }
			if (n > data.size() - p) break;

			if (t == tagBTXT && n >= 8) {
				uint32_t rawTex = 0; memcpy(&rawTex, &data[p], 4);
				const uint8_t q = data[p + 4];
				if (q < 4u) baseLtex[q] = canon(rawTex);
				curQuad = -1; curAlphaIdx = -1;
			} else if (t == tagATXT && n >= 8) {
				uint32_t rawTex = 0; uint16_t layerIdx = 0;
				memcpy(&rawTex, &data[p], 4);
				const uint8_t q = data[p + 4];
				memcpy(&layerIdx, &data[p + 6], 2);
				if (q < 4u) {
					AlphaLayer al = {};
					al.layerIdx = layerIdx;
					al.ltexFid  = canon(rawTex);
					quadAlphas[q].push_back(al);
					curQuad = (int)q;
					curAlphaIdx = (int)quadAlphas[q].size() - 1;
				} else {
					curQuad = -1; curAlphaIdx = -1;
				}
			} else if (t == tagVTXT && curQuad >= 0 && curAlphaIdx >= 0) {
				AlphaLayer& al = quadAlphas[curQuad][curAlphaIdx];
				for (size_t k = 0; k + 8 <= n; k += 8) {
					uint16_t posIdx = 0; float opacity = 0.0f;
					memcpy(&posIdx, &data[p + k], 2);
					memcpy(&opacity, &data[p + k + 4], 4);
					if (posIdx < 289u) al.alpha[posIdx] = std::clamp(opacity, 0.0f, 1.0f);
				}
			}
			p += n;
		}

		const TexPair fallbackTex { "textures\\landscape\\nv_dirt01.dds", "textures\\landscape\\nv_dirt01_n.dds" };
		auto resolveLtex = [&](uint32_t fid) -> TexPair {
			auto lit = ltexTextures.find(fid);
			if (lit != ltexTextures.end() && !lit->second.diff.empty()) return lit->second;
			return fallbackTex;
		};

		for (int q = 0; q < 4; q++) {
			auto& alphas = quadAlphas[q];
			std::sort(alphas.begin(), alphas.end(), [](const AlphaLayer& a, const AlphaLayer& b) {
				return a.layerIdx < b.layerIdx;
			});

			const size_t numLayers = 1u + alphas.size();
			std::vector<uint32_t> fids(numLayers);
			fids[0] = baseLtex[q];
			for (size_t li = 0; li < alphas.size(); li++) fids[li + 1u] = alphas[li].ltexFid;

			std::vector<float> w(numLayers * 289u, 0.0f);
			for (size_t v = 0; v < 289u; v++) w[v] = 1.0f;
			for (size_t li = 0; li < alphas.size(); li++) {
				for (size_t v = 0; v < 289u; v++) {
					const float a = alphas[li].alpha[v];
					if (a <= 0.0f) continue;
					const float keep = 1.0f - a;
					for (size_t prev = 0; prev <= li; prev++) w[prev * 289u + v] *= keep;
					w[(li + 1u) * 289u + v] = a;
				}
			}

			// Rank layers by total weight across the 289 vertices and pick top 4
			std::vector<std::pair<float, size_t>> ranked(numLayers);
			for (size_t li = 0; li < numLayers; li++) {
				float sum = 0.0f;
				for (size_t v = 0; v < 289u; v++) sum += w[li * 289u + v];
				ranked[li] = { sum, li };
			}
			std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });

			const size_t keepCount = (std::min<size_t>)(numLayers, 4u);
			size_t picked[4] = { 0, 0, 0, 0 };
			for (size_t k = 0; k < 4u; k++) {
				if (k < keepCount && ranked[k].first > 1.0e-4f) {
					picked[k] = ranked[k].second;
					out.quads[q].layers[k] = resolveLtex(fids[picked[k]]);
					out.quads[q].layerFids[k] = fids[picked[k]];
				} else {
					picked[k] = SIZE_MAX;
					out.quads[q].layers[k] = {};
					out.quads[q].layerFids[k] = 0u;
				}
			}
			if (picked[0] == SIZE_MAX) {
				picked[0] = 0;
				out.quads[q].layers[0] = resolveLtex(fids[0]);
				out.quads[q].layerFids[0] = fids[0];
			}

			for (size_t v = 0; v < 289u; v++) {
				float vw[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				float sum = 0.0f;
				for (size_t k = 0; k < 4u; k++) {
					if (picked[k] != SIZE_MAX) {
						vw[k] = w[picked[k] * 289u + v];
						sum += vw[k];
					}
				}
				if (sum <= 1.0e-5f) { vw[0] = 1.0f; sum = 1.0f; }
				for (size_t k = 0; k < 4u; k++) {
					out.quads[q].weights[v][k] = (uint8_t)std::clamp((int)lroundf((vw[k] / sum) * 255.0f), 0, 255);
				}
			}
		}
		return true;
	}
};

} // namespace NvrEsm
