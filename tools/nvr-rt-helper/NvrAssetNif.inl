#pragma once
// UNOFFICIAL 2026-12-06 (1.10-assetbank): 64-bit Gamebryo NIF 20.2.0.7 (bsver 34) static mesh extractor.
// Produces 64-byte NvrGpuWorldVertex + uint32 triangle-list indices + diffuse/normal/glow texture paths & shader flags.
// Included inside anonymous namespace in NvrAssetServer.inl.

namespace NvrNif {

constexpr uint32_t kGwFlagTwoSided  = 0x0001u;
constexpr uint32_t kGwFlagAlphaTest = 0x0002u;
constexpr uint32_t kGwFlagSpecular  = 0x0004u;
constexpr uint32_t kGwFlagClampU    = 0x0010u;
constexpr uint32_t kGwFlagClampV    = 0x0020u;
constexpr uint32_t kGwFlagHasTan    = 0x0040u;
constexpr uint32_t kGwFlagHasVColor = 0x1000u;
constexpr uint32_t kGwFlagEnvMapped = 0x4000u;
constexpr uint32_t kGwFlagHasGlow   = 0x8000u;

struct Reader {
	const uint8_t* d = nullptr;
	size_t len = 0;
	size_t p = 0;

	bool Ok(size_t n) const { return p <= len && n <= (len - p); }
	uint8_t U8() { return Ok(1) ? d[p++] : 0; }
	uint16_t U16() { if (!Ok(2)) { p = len; return 0; } uint16_t v; memcpy(&v, d + p, 2); p += 2; return v; }
	int32_t I32() { if (!Ok(4)) { p = len; return -1; } int32_t v; memcpy(&v, d + p, 4); p += 4; return v; }
	uint32_t U32() { if (!Ok(4)) { p = len; return 0; } uint32_t v; memcpy(&v, d + p, 4); p += 4; return v; }
	float F32() { if (!Ok(4)) { p = len; return 0.0f; } float v; memcpy(&v, d + p, 4); p += 4; return v; }
	void Skip(size_t n) { p = Ok(n) ? (p + n) : len; }

	std::string SizedString() {
		uint32_t n = U32();
		if (n == 0 || !Ok(n)) { if (n && !Ok(n)) p = len; return {}; }
		std::string s(reinterpret_cast<const char*>(d + p), n);
		while (!s.empty() && s.back() == '\0') s.pop_back();
		p += n;
		return s;
	}
};

struct Xform {
	float r[3][3] = { {1,0,0}, {0,1,0}, {0,0,1} };
	float t[3]    = { 0,0,0 };
	float s       = 1.0f;
};

inline Xform Compose(const Xform& a, const Xform& b) {
	Xform o;
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++)
			o.r[i][j] = a.r[i][0]*b.r[0][j] + a.r[i][1]*b.r[1][j] + a.r[i][2]*b.r[2][j];
		o.t[i] = a.t[i] + a.s * (a.r[i][0]*b.t[0] + a.r[i][1]*b.t[1] + a.r[i][2]*b.t[2]);
	}
	o.s = a.s * b.s;
	return o;
}

inline void TransformPt(const Xform& xf, const float v[3], float out[3]) {
	for (int i = 0; i < 3; i++)
		out[i] = xf.t[i] + xf.s * (xf.r[i][0]*v[0] + xf.r[i][1]*v[1] + xf.r[i][2]*v[2]);
}

inline void TransformDir(const Xform& xf, const float v[3], float out[3]) {
	float x = xf.r[0][0]*v[0] + xf.r[0][1]*v[1] + xf.r[0][2]*v[2];
	float y = xf.r[1][0]*v[0] + xf.r[1][1]*v[1] + xf.r[1][2]*v[2];
	float z = xf.r[2][0]*v[0] + xf.r[2][1]*v[1] + xf.r[2][2]*v[2];
	float l = sqrtf(x*x + y*y + z*z);
	if (l > 1.0e-6f) { float inv = 1.0f / l; x *= inv; y *= inv; z *= inv; }
	else { x = 0.0f; y = 0.0f; z = 1.0f; }
	out[0] = x; out[1] = y; out[2] = z;
}

struct ParsedSubmesh {
	std::vector<NvrGpuWorldVertex> vertices;
	std::vector<uint32_t>          indices;
	float bmin[3] = { 1e30f, 1e30f, 1e30f };
	float bmax[3] = { -1e30f, -1e30f, -1e30f };
	float emit[3] = { 0.0f, 0.0f, 0.0f };
	float specPower = 10.0f;
	float alphaRef = 0.0f;
	float envMapScale = 0.0f;
	uint32_t flags = 0;
	int32_t nifShapeIdx = -1;
	std::string nodeName;
	std::string diffuseTex;
	std::string normalTex;
	std::string glowTex;
	std::string envMaskTex;
};

struct NifFile {
	const uint8_t* data = nullptr;
	size_t len = 0;
	uint32_t bsver = 0;
	std::vector<std::string> blockTypes;
	std::vector<uint32_t> blockOffs;
	std::vector<uint32_t> blockSizes;
	std::vector<std::string> strings;

	Reader BlockReader(int32_t idx) const {
		if (idx < 0 || (size_t)idx >= blockOffs.size()) return {};
		return { data + blockOffs[idx], blockSizes[idx], 0 };
	}
	const std::string& BlockType(int32_t idx) const {
		static const std::string empty;
		return (idx >= 0 && (size_t)idx < blockTypes.size()) ? blockTypes[idx] : empty;
	}
	std::string StringAt(int32_t idx) const {
		return (idx >= 0 && (size_t)idx < strings.size()) ? strings[idx] : std::string();
	}
};

struct AvHeader {
	std::string name;
	Xform xf;
	uint32_t flags = 0;
	std::vector<int32_t> props;
};

inline bool ReadAvObject(const NifFile& nif, Reader& r, AvHeader& out) {
	int32_t nameIdx = r.I32();
	out.name = nif.StringAt(nameIdx);
	uint32_t nExtra = r.U32();
	if (nExtra > 4096u) return false;
	r.Skip(4u * nExtra);
	r.I32(); // controller
	out.flags = r.U32(); // bsver > 26 uses uint32 flags
	for (int i = 0; i < 3; i++) out.xf.t[i] = r.F32();
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 3; j++)
			out.xf.r[i][j] = r.F32();
	out.xf.s = r.F32();
	uint32_t nProps = r.U32();
	if (nProps > 64u) return false;
	out.props.resize(nProps);
	for (uint32_t i = 0; i < nProps; i++) out.props[i] = r.I32();
	r.I32(); // collision
	return r.Ok(0);
}

inline std::string LowerBackslash(const std::string& in) {
	std::string s;
	s.reserve(in.size());
	for (char c : in) {
		if (c == '/') s.push_back('\\');
		else s.push_back((char)std::tolower((unsigned char)c));
	}
	while (!s.empty() && s.front() == '\\') s.erase(s.begin());
	return s;
}

inline std::string NormalizeTexRel(std::string tp) {
	tp = LowerBackslash(tp);
	if (tp.rfind("data\\", 0) == 0) tp.erase(0, 5);
	if (!tp.empty() && tp.rfind("textures\\", 0) != 0)
		tp.insert(0, "textures\\");
	return tp;
}

inline bool HasBadNodeName(const std::string& name) {
	if (name.empty()) return false;
	std::string low = LowerBackslash(name);
	return low.find("editormarker") != std::string::npos
	    || low.find("marker") != std::string::npos
	    || low.find("collision") != std::string::npos
	    || low.find("occluder") != std::string::npos
	    || low.find("shadowvolume") != std::string::npos
	    || low.find("navcut") != std::string::npos;
}

inline bool ExtractStatic(const std::vector<uint8_t>& bytes, std::vector<ParsedSubmesh>& out) {
	out.clear();
	if (bytes.size() < 64) return false;
	const uint8_t* nl = (const uint8_t*)memchr(bytes.data(), '\n', std::min<size_t>(bytes.size(), 96));
	if (!nl) return false;

	Reader hr{ bytes.data(), bytes.size(), (size_t)(nl - bytes.data()) + 1 };
	hr.Skip(4 + 1); // version u32, endian u8
	uint32_t userVer = hr.U32();
	uint32_t numBlocks = hr.U32();
	uint32_t bsver = hr.U32();
	if ((userVer != 11u && userVer != 12u) || bsver != 34u || numBlocks == 0 || numBlocks > 65536u)
		return false;

	for (int i = 0; i < 3; i++) {
		uint8_t sl = hr.U8();
		hr.Skip(sl);
	}

	uint16_t numTypes = hr.U16();
	if (numTypes == 0 || numTypes > 4096u) return false;
	std::vector<std::string> typeNames(numTypes);
	for (uint16_t i = 0; i < numTypes; i++) typeNames[i] = hr.SizedString();

	std::vector<uint16_t> typeIdx(numBlocks);
	for (uint32_t i = 0; i < numBlocks; i++) typeIdx[i] = hr.U16();
	std::vector<uint32_t> sizes(numBlocks);
	for (uint32_t i = 0; i < numBlocks; i++) sizes[i] = hr.U32();

	uint32_t numStrings = hr.U32();
	hr.U32(); // max string length
	if (numStrings > 131072u) return false;
	std::vector<std::string> strings(numStrings);
	for (uint32_t i = 0; i < numStrings; i++) strings[i] = hr.SizedString();

	uint32_t numGroups = hr.U32();
	if (numGroups > 65536u) return false;
	hr.Skip(4u * numGroups);
	if (hr.p > bytes.size()) return false;

	NifFile nif;
	nif.data = bytes.data();
	nif.len  = bytes.size();
	nif.bsver = bsver;
	nif.strings = std::move(strings);
	nif.blockTypes.resize(numBlocks);
	nif.blockOffs.resize(numBlocks);
	nif.blockSizes = std::move(sizes);

	size_t curOff = hr.p;
	for (uint32_t i = 0; i < numBlocks; i++) {
		if (typeIdx[i] >= numTypes || curOff + nif.blockSizes[i] > bytes.size()) return false;
		nif.blockTypes[i] = typeNames[typeIdx[i]];
		nif.blockOffs[i]  = (uint32_t)curOff;
		curOff += nif.blockSizes[i];
	}

	int32_t shapeCounter = 0;
	// UNOFFICIAL 2026-12-07: a visit budget. A well-formed NIF is a tree (each block is reached once). A broken one whose nodes
	// share a child was walked once per path: up to 2^40 visits (the depth limit), which stalled the asset server for the session.
	uint64_t visitsLeft = (uint64_t)numBlocks * 4ull + 64ull;
	auto walk = [&](auto& self, int32_t idx, const Xform& parentXf, int depth) -> void {
		if (idx < 0 || (uint32_t)idx >= numBlocks || depth > 40) return;
		if (!visitsLeft) return;
		visitsLeft--;
		const std::string& btype = nif.BlockType(idx);

		// Skip collision / portals / billboards (walk BSMultiBoundNode & BSOrderedNode as normal NiNodes)
		if (btype.compare(0, 3, "bhk") == 0 || btype == "NiPortal" || btype == "NiBillboardNode")
			return;

		const bool isGeom = (btype == "NiTriShape" || btype == "NiTriStrips" || btype == "BSSegmentedTriShape");
		const bool isNode = (!isGeom && btype.find("Node") != std::string::npos);
		if (!isGeom && !isNode) return;

		Reader r = nif.BlockReader(idx);
		AvHeader av;
		if (!ReadAvObject(nif, r, av)) return;
		int32_t thisShapeIdx = -1;
		if (isGeom) thisShapeIdx = shapeCounter++;
		if ((av.flags & 0x1u) || HasBadNodeName(av.name)) return; // hidden or editor/marker

		Xform worldXf = (depth == 0) ? Xform{} : Compose(parentXf, av.xf);

		if (isNode) {
			uint32_t nChild = r.U32();
			if (nChild > 4096u) return;
			if (btype == "NiLODNode" || btype == "BSRangeNode") {
				std::vector<int32_t> valid;
				valid.reserve(nChild);
				for (uint32_t i = 0; i < nChild; i++) {
					int32_t c = r.I32();
					if (c >= 0) valid.push_back(c);
				}
				if (valid.size() >= 2) {
					const size_t before = out.size();
					self(self, valid[0], worldXf, depth + 1);
					if (out.size() == before)
						self(self, valid[1], worldXf, depth + 1);
				} else if (!valid.empty()) {
					self(self, valid[0], worldXf, depth + 1);
				}
				return;
			}
			const bool firstChildOnly = (btype == "NiSwitchNode");
			for (uint32_t i = 0; i < nChild; i++) {
				int32_t c = r.I32();
				if (firstChildOnly && i > 0) continue;
				self(self, c, worldXf, depth + 1);
			}
			return;
		}

		// Geometry leaf
		int32_t dataIdx = r.I32();
		int32_t skinIdx = r.I32();
		if (skinIdx >= 0 || dataIdx < 0) return;
		const std::string& dtype = nif.BlockType(dataIdx);
		if (dtype != "NiTriShapeData" && dtype != "NiTriStripsData") return;

		// Read material & shader properties on this geometry
		bool haveShader = false, skipDraw = false, useVColor = false, isWaterProp = false;
		bool twoSided = false, alphaTest = false, alphaBlend = false, specular = false, clampU = false, clampV = false;
		bool envMapped = false;
		bool isDecal = false, zWrite = true;
		float alphaRef = 0.0f, envMapScale = 0.0f;
		float emit[3] = { 0, 0, 0 }, specPower = 10.0f;
		std::string diffTex, normTex, glowTex, envMaskTex, legacyGrassTex;

		for (int32_t pIdx : av.props) {
			const std::string& ptype = nif.BlockType(pIdx);
			Reader pr = nif.BlockReader(pIdx);
			if (ptype == "NiMaterialProperty") {
				pr.I32(); uint32_t ne = pr.U32(); pr.Skip(4u * ne); pr.I32();
				pr.Skip(12); // Specular color (3 floats)
				float er = pr.F32(), eg = pr.F32(), eb = pr.F32();
				float gloss = pr.F32(), alpha = pr.F32(), emitMult = pr.F32();
				if (alpha < 0.25f) { skipDraw = true; break; }
				const float mult = std::isfinite(emitMult) ? std::clamp(emitMult, 0.0f, 4.0f) : 0.0f;
				emit[0] = std::isfinite(er) ? std::clamp(er * mult, 0.0f, 4.0f) : 0.0f;
				emit[1] = std::isfinite(eg) ? std::clamp(eg * mult, 0.0f, 4.0f) : 0.0f;
				emit[2] = std::isfinite(eb) ? std::clamp(eb * mult, 0.0f, 4.0f) : 0.0f;
				specPower = gloss;
			} else if (ptype == "NiAlphaProperty") {
				pr.I32(); uint32_t ne = pr.U32(); pr.Skip(4u * ne); pr.I32();
				uint16_t aflags = pr.U16();
				uint8_t aref = pr.U8();
				alphaBlend = (aflags & 0x0001u) != 0;
				const bool aTest = (aflags & 0x0200u) != 0;
				if (aTest) {
					alphaTest = true;
					alphaRef = (float)aref / 255.0f;
				}
			} else if (ptype == "NiStencilProperty") {
				pr.I32(); uint32_t ne = pr.U32(); pr.Skip(4u * ne); pr.I32();
				uint16_t sflags = pr.U16();
				if (((sflags >> 10) & 3u) == 3u) twoSided = true; // DRAW_BOTH
			} else if (ptype == "BSShaderPPLightingProperty") {
				pr.I32(); uint32_t ne = pr.U32(); pr.Skip(4u * ne); pr.I32();
				pr.U16(); // bssp flags
				pr.U32(); // shaderType
				uint32_t sf1 = pr.U32();
				uint32_t sf2 = pr.U32();
				float envScale = pr.F32(); // envMapScale
				uint32_t clampMode = pr.U32();
				int32_t texSetIdx = pr.I32();
				// Skip refraction, fire refraction, eye/hair/facegen (decals checked after loop against ZWrite/alphaBlend)
				const uint32_t badSf1 = (1u << 10) | (1u << 15) | (1u << 16) | (1u << 17) | (1u << 18);
				if (sf1 & badSf1) { skipDraw = true; break; }
				if (sf1 & ((1u << 26) | (1u << 27))) isDecal = true;
				if ((sf2 & 0x1u) == 0u) zWrite = false;
				if (sf1 & 0x1u) specular = true;
				if ((sf1 & (1u << 7)) && !(sf1 & ((1u << 16) | (1u << 17) | (1u << 18)))) {
					envMapped = true;
					envMapScale = envScale;
				}
				if (sf2 & 0x10u) twoSided = true;
				if (sf2 & 0x20u) useVColor = true;
				clampU = (clampMode & 2u) == 0u;
				clampV = (clampMode & 1u) == 0u;
				if (nif.BlockType(texSetIdx) == "BSShaderTextureSet") {
					Reader tr = nif.BlockReader(texSetIdx);
					uint32_t tcnt = tr.U32();
					for (uint32_t t = 0; t < std::min<uint32_t>(tcnt, 8u); t++) {
						std::string tp = NormalizeTexRel(tr.SizedString());
						if (t == 0) diffTex = tp;
						else if (t == 1) normTex = tp;
						else if (t == 2) glowTex = tp;
						else if (t == 5) envMaskTex = tp;
					}
				}
				if (sf2 & 0x100000u) normTex.clear();
				haveShader = true;
			} else if (ptype == "BSShaderNoLightingProperty") {
				pr.I32(); uint32_t ne = pr.U32(); pr.Skip(4u * ne); pr.I32();
				pr.U16(); pr.U32();
				uint32_t sf1 = pr.U32();
				uint32_t sf2 = pr.U32();
				pr.F32();
				uint32_t clampMode = pr.U32();
				std::string tex = NormalizeTexRel(pr.SizedString());
				const uint32_t badSf1 = (1u << 15) | (1u << 16) | (1u << 26) | (1u << 27);
				if (sf1 & badSf1) { skipDraw = true; break; }
				if ((sf2 & 0x1u) == 0u) zWrite = false;
				if (sf2 & 0x10u) twoSided = true;
				if (sf2 & 0x20u) useVColor = true;
				clampU = (clampMode & 2u) == 0u;
				clampV = (clampMode & 1u) == 0u;
				diffTex = tex;
				haveShader = true;
			} else if (ptype == "WaterShaderProperty") {
				diffTex = "textures\\water\\water_nrm.dds";
				haveShader = true;
				twoSided = false;
				isWaterProp = true;
			} else if (ptype == "TallGrassShaderProperty") {
				// Standard Fallout 3 / NV GRAS .nif shader block (no clampMode before SizedString)
				pr.I32(); uint32_t ne = pr.U32(); pr.Skip(4u * ne); pr.I32();
				pr.U16(); pr.U32(); // bssp flags, shaderType
				pr.U32(); pr.U32(); // sf1, sf2
				pr.F32();           // envMapScale
				std::string tex = LowerBackslash(pr.SizedString());
				if (!tex.empty()) {
					if (tex.rfind("textures\\", 0) != 0) tex.insert(0, "textures\\");
					diffTex = tex;
					haveShader = true;
					twoSided = true;
					alphaTest = true;
					useVColor = true;
					if (alphaRef <= 0.0f) alphaRef = 0.35f;
				}
			} else if (ptype == "NiTexturingProperty") {
				// Used by GRAS .nif meshes (base texture -> NiSourceTexture -> string table path).
				// Defer applying fallback flags until after av.props loop so an earlier NiTexturingProperty
				// cannot clobber BSShaderNoLightingProperty alpha/blend decisions.
				pr.I32(); uint32_t ne = pr.U32(); pr.Skip(4u * ne); pr.I32();
				while (pr.Ok(4)) {
					int32_t cand = 0;
					memcpy(&cand, pr.d + pr.p, 4);
					if (cand >= 0 && nif.BlockType(cand) == "NiSourceTexture") {
						Reader sr = nif.BlockReader(cand);
						sr.I32(); uint32_t sne = sr.U32(); sr.Skip(4u * sne); sr.I32();
						uint8_t useExt = sr.U8();
						if (useExt) {
							int32_t strIdx = sr.I32();
							if (strIdx >= 0 && (size_t)strIdx < nif.strings.size()) {
								std::string tp = LowerBackslash(nif.strings[strIdx]);
								if (!tp.empty()) {
									if (tp.rfind("textures\\", 0) != 0) tp.insert(0, "textures\\");
									legacyGrassTex = std::move(tp);
								}
							}
						}
						break;
					}
					pr.p++;
				}
			}
		}

		if (!haveShader && !legacyGrassTex.empty()) {
			diffTex = std::move(legacyGrassTex);
			haveShader = true;
			twoSided = true;
			alphaTest = true;
			useVColor = true;
			if (alphaRef <= 0.0f) alphaRef = 0.35f;
		}
		if (!isWaterProp && !zWrite) skipDraw = true;
		if (alphaBlend && (!alphaTest || alphaRef <= 0.01f) && !isWaterProp) skipDraw = true;
		if (isDecal && (!zWrite || (alphaBlend && !alphaTest))) skipDraw = true;
		if (skipDraw || !haveShader || diffTex.empty()) return;

		// Read geometry data block
		Reader dr = nif.BlockReader(dataIdx);
		dr.I32(); // groupId
		const uint16_t nv = dr.U16();
		dr.U8(); // keepFlags
		dr.U8(); // compressFlags
		if (nv == 0) return;

		const uint8_t hasVerts = dr.U8();
		if (!hasVerts) return;
		std::vector<float> pos(3u * nv);
		for (uint16_t i = 0; i < nv; i++) {
			pos[3u*i + 0] = dr.F32();
			pos[3u*i + 1] = dr.F32();
			pos[3u*i + 2] = dr.F32();
		}

		const uint16_t vflags = dr.U16();
		const uint8_t hasNorms = dr.U8();
		std::vector<float> norms(3u * nv, 0.0f);
		std::vector<float> tans(3u * nv, 0.0f);
		bool hasTan = false;
		if (hasNorms) {
			for (uint16_t i = 0; i < nv; i++) {
				norms[3u*i + 0] = dr.F32();
				norms[3u*i + 1] = dr.F32();
				norms[3u*i + 2] = dr.F32();
			}
			if (vflags & 4096u) {
				hasTan = true;
				for (uint16_t i = 0; i < nv; i++) {
					tans[3u*i + 0] = dr.F32();
					tans[3u*i + 1] = dr.F32();
					tans[3u*i + 2] = dr.F32();
				}
				dr.Skip(12u * nv); // bitangents
			}
		} else {
			for (uint16_t i = 0; i < nv; i++) norms[3u*i + 2] = 1.0f;
		}

		dr.Skip(16); // center + radius
		const uint8_t hasColors = dr.U8();
		std::vector<uint32_t> colors(nv, 0xFFFFFFFFu);
		float maxRgb = 0.0f;
		float minRgb = 1.0f;
		if (hasColors) {
			for (uint16_t i = 0; i < nv; i++) {
				float cr = std::clamp(dr.F32(), 0.0f, 1.0f);
				float cg = std::clamp(dr.F32(), 0.0f, 1.0f);
				float cb = std::clamp(dr.F32(), 0.0f, 1.0f);
				float ca = std::clamp(dr.F32(), 0.0f, 1.0f);
				maxRgb = std::max(maxRgb, std::max(cr, std::max(cg, cb)));
				minRgb = std::min(minRgb, std::min(cr, std::min(cg, cb)));
				uint32_t ir = (uint32_t)(cr * 255.0f + 0.5f);
				uint32_t ig = (uint32_t)(cg * 255.0f + 0.5f);
				uint32_t ib = (uint32_t)(cb * 255.0f + 0.5f);
				uint32_t ia = (uint32_t)(ca * 255.0f + 0.5f);
				colors[i] = (ia << 24) | (ir << 16) | (ig << 8) | ib;
			}
		}

		const uint16_t uvSets = (vflags & 0x3Fu);
		std::vector<float> uvs(2u * nv, 0.0f);
		if (uvSets > 0) {
			for (uint16_t i = 0; i < nv; i++) {
				uvs[2u*i + 0] = dr.F32();
				uvs[2u*i + 1] = dr.F32();
			}
			if (uvSets > 1u) dr.Skip(8u * nv * (uvSets - 1u));
		}

		dr.U16(); // consistencyFlags
		dr.I32(); // additionalData
		const uint16_t ntri = dr.U16();
		std::vector<uint32_t> indices;

		if (dtype == "NiTriShapeData") {
			dr.U32(); // numTrianglePoints
			if (!dr.U8()) return;
			indices.reserve((size_t)ntri * 3u);
			for (uint16_t t = 0; t < ntri; t++) {
				uint16_t a = dr.U16(), b = dr.U16(), c = dr.U16();
				if (a < nv && b < nv && c < nv) {
					indices.push_back(a); indices.push_back(b); indices.push_back(c);
				}
			}
		} else {
			uint16_t nstrips = dr.U16();
			std::vector<uint16_t> slens(nstrips);
			for (uint16_t s = 0; s < nstrips; s++) slens[s] = dr.U16();
			if (!dr.U8()) return;
			indices.reserve((size_t)ntri * 3u);
			for (uint16_t s = 0; s < nstrips; s++) {
				uint16_t L = slens[s];
				std::vector<uint16_t> strip(L);
				for (uint16_t k = 0; k < L; k++) strip[k] = dr.U16();
				for (uint16_t k = 0; k + 2 < L; k++) {
					uint16_t a = strip[k], b = strip[k + 1], c = strip[k + 2];
					if (a == b || b == c || a == c || a >= nv || b >= nv || c >= nv) continue;
					if ((k & 1u) == 0u) { indices.push_back(a); indices.push_back(b); indices.push_back(c); }
					else                 { indices.push_back(a); indices.push_back(c); indices.push_back(b); }
				}
			}
		}
		if (indices.empty()) return;

		// Check winding flip from node-local transform determinant
		const auto& rr = worldXf.r;
		const float det = rr[0][0]*(rr[1][1]*rr[2][2] - rr[1][2]*rr[2][1])
		                - rr[0][1]*(rr[1][0]*rr[2][2] - rr[1][2]*rr[2][0])
		                + rr[0][2]*(rr[1][0]*rr[2][1] - rr[1][1]*rr[2][0]);
		if (det * worldXf.s < 0.0f) {
			for (size_t i = 0; i + 2 < indices.size(); i += 3) std::swap(indices[i + 1], indices[i + 2]);
		}

		ParsedSubmesh sub;
		sub.vertices.resize(nv);
		for (uint16_t i = 0; i < nv; i++) {
			float wp[3], wn[3], wt[3] = { 1, 0, 0 };
			TransformPt(worldXf, &pos[3u*i], wp);
			TransformDir(worldXf, &norms[3u*i], wn);
			if (hasTan) {
				TransformDir(worldXf, &tans[3u*i], wt);
			} else {
				float up[3] = { fabsf(wn[2]) < 0.9f ? 0.0f : 1.0f, 0.0f, fabsf(wn[2]) < 0.9f ? 1.0f : 0.0f };
				wt[0] = wn[1]*up[2] - wn[2]*up[1];
				wt[1] = wn[2]*up[0] - wn[0]*up[2];
				wt[2] = wn[0]*up[1] - wn[1]*up[0];
				float l = sqrtf(wt[0]*wt[0] + wt[1]*wt[1] + wt[2]*wt[2]);
				if (l > 1.0e-5f) { wt[0] /= l; wt[1] /= l; wt[2] /= l; }
			}
			for (int k = 0; k < 3; k++) {
				sub.bmin[k] = std::min(sub.bmin[k], wp[k]);
				sub.bmax[k] = std::max(sub.bmax[k], wp[k]);
			}
			NvrGpuWorldVertex& gv = sub.vertices[i];
			gv.posU[0] = wp[0]; gv.posU[1] = wp[1]; gv.posU[2] = wp[2]; gv.posU[3] = uvs[2u*i + 0];
			gv.normV[0] = wn[0]; gv.normV[1] = wn[1]; gv.normV[2] = wn[2]; gv.normV[3] = uvs[2u*i + 1];
			gv.tanSign[0] = wt[0]; gv.tanSign[1] = wt[1]; gv.tanSign[2] = wt[2]; gv.tanSign[3] = hasTan ? 1.0f : 0.0f;
			gv.extra[0] = colors[i];
			gv.extra[1] = 0; gv.extra[2] = 0; gv.extra[3] = 0;
		}
		sub.indices = std::move(indices);
		sub.emit[0] = emit[0]; sub.emit[1] = emit[1]; sub.emit[2] = emit[2];
		sub.specPower   = specPower;
		sub.alphaRef    = alphaRef;
		sub.envMapScale = envMapScale;
		if (twoSided)  sub.flags |= kGwFlagTwoSided;
		if (alphaTest) sub.flags |= kGwFlagAlphaTest;
		if (specular)  sub.flags |= kGwFlagSpecular;
		if (clampU)    sub.flags |= kGwFlagClampU;
		if (clampV)    sub.flags |= kGwFlagClampV;
		if (hasTan)    sub.flags |= kGwFlagHasTan;
		const bool validVColor = hasColors && (useVColor || maxRgb >= 0.05f) && (minRgb < 0.996f);
		if (validVColor) sub.flags |= kGwFlagHasVColor;
		if (envMapped) sub.flags |= kGwFlagEnvMapped;
		if (!glowTex.empty()) sub.flags |= kGwFlagHasGlow;
		sub.nifShapeIdx = thisShapeIdx;
		sub.nodeName = av.name;
		for (char& ch : sub.nodeName) ch = (char)std::tolower((unsigned char)ch);
		sub.diffuseTex = std::move(diffTex);
		sub.normalTex  = std::move(normTex);
		sub.glowTex    = std::move(glowTex);
		sub.envMaskTex = std::move(envMaskTex);
		out.push_back(std::move(sub));
	};

	walk(walk, 0, Xform{}, 0);
	return !out.empty();
}

} // namespace NvrNif
