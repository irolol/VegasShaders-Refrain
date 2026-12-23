#pragma once
// UNOFFICIAL 2026-12-06 (1.10-assetbank): self-contained FNV BSA v104 reader + loose-file loader.
// Included by NvrAssetServer.inl inside anonymous namespace. Zero external dependencies.

namespace NvrBsa {

struct Bits {
	const uint8_t* p;
	const uint8_t* end;
	uint32_t       buffer = 0;
	int            count = 0;

	void Fill() { while (count <= 24 && p < end) { buffer |= (uint32_t)*p++ << count; count += 8; } }
	bool Need(int n) { if (count < n) Fill(); return count >= n; }
	uint32_t Take(int n) { uint32_t v = buffer & ((1u << n) - 1u); buffer >>= n; count -= n; return v; }
};

struct Huffman {
	static const int FastBits = 9;
	uint16_t fast[1 << FastBits];
	uint16_t counts[16];
	uint16_t symbols[288];

	bool Build(const uint8_t* lengths, int n) {
		memset(counts, 0, sizeof(counts));
		memset(fast, 0, sizeof(fast));
		for (int s = 0; s < n; s++) counts[lengths[s]]++;
		counts[0] = 0;
		uint16_t offsets[16] = {};
		for (int len = 1; len < 16; len++) offsets[len] = offsets[len - 1] + counts[len - 1];
		for (int s = 0; s < n; s++) if (lengths[s]) symbols[offsets[lengths[s]]++] = (uint16_t)s;
		int code = 0, next[16] = {};
		for (int len = 1; len < 16; len++) { code = (code + counts[len - 1]) << 1; next[len] = code; }
		for (int s = 0; s < n; s++) {
			const int len = lengths[s];
			if (!len || len > FastBits) continue;
			int c = next[len]++, reversed = 0;
			for (int i = 0; i < len; i++) { reversed = (reversed << 1) | (c & 1); c >>= 1; }
			for (int fill = reversed; fill < (1 << FastBits); fill += 1 << len) fast[fill] = (uint16_t)((s << 4) | len);
		}
		return true;
	}

	int Decode(Bits& bits) const {
		bits.Fill();
		const uint16_t entry = fast[bits.buffer & ((1 << FastBits) - 1)];
		if (entry) {
			const int len = entry & 15;
			if (bits.count < len) return -1;
			bits.Take(len);
			return entry >> 4;
		}
		int code = 0, first = 0, index = 0;
		for (int len = 1; len < 16; len++) {
			if (!bits.Need(1)) return -1;
			code |= (int)bits.Take(1);
			const int c = counts[len];
			if (code - c < first) return symbols[index + (code - first)];
			index += c;
			first += c;
			first <<= 1;
			code <<= 1;
		}
		return -1;
	}
};

inline int InflateBlock(Bits& bits, const Huffman& literals, const Huffman& distances, std::vector<uint8_t>& out, size_t limit) {
	static const uint16_t LengthBase[29]   = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
	static const uint8_t  LengthExtra[29]  = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
	static const uint16_t DistanceBase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
	static const uint8_t  DistanceExtra[30]= { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
	for (;;) {
		const int symbol = literals.Decode(bits);
		if (symbol < 0) return -1;
		if (symbol < 256) { out.push_back((uint8_t)symbol); }
		else if (symbol == 256) return 1;
		else {
			const int l = symbol - 257;
			if (l >= 29 || !bits.Need(LengthExtra[l])) return -1;
			const size_t length = LengthBase[l] + bits.Take(LengthExtra[l]);
			const int d = distances.Decode(bits);
			if (d < 0 || d >= 30 || !bits.Need(DistanceExtra[d])) return -1;
			const size_t distance = DistanceBase[d] + bits.Take(DistanceExtra[d]);
			if (distance > out.size()) return -1;
			const size_t from = out.size() - distance;
			for (size_t i = 0; i < length; i++) out.push_back(out[from + i]);
		}
		if (limit && out.size() >= limit) return 0;
	}
}

inline bool Inflate(const uint8_t* in, size_t inSize, std::vector<uint8_t>& out, size_t expectedOut = 0) {
	if (inSize < 2) return false;
	const uint8_t cmf = in[0], flg = in[1];
	if ((cmf & 15) != 8 || ((cmf << 8) | flg) % 31 != 0 || (flg & 0x20)) return false;
	if (expectedOut) out.reserve(expectedOut);
	Bits bits { in + 2, in + inSize };
	static Huffman fixedLiterals, fixedDistances;
	static std::once_flag fixedOnce;
	std::call_once(fixedOnce, [&]() {
		uint8_t lengths[288];
		for (int i = 0; i < 288; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
		fixedLiterals.Build(lengths, 288);
		for (int i = 0; i < 30; i++) lengths[i] = 5;
		fixedDistances.Build(lengths, 30);
	});
	Huffman literals, distances;
	for (;;) {
		if (!bits.Need(3)) return false;
		const bool last = bits.Take(1) != 0;
		const uint32_t type = bits.Take(2);
		int result;
		if (type == 0) {
			bits.Take(bits.count & 7);
			if (!bits.Need(16)) return false;
			const uint32_t length = bits.Take(16);
			if (!bits.Need(16)) return false;
			const uint32_t inverse = bits.Take(16);
			if ((length ^ 0xFFFFu) != inverse) return false;
			uint32_t left = length;
			while (left && bits.count >= 8) { out.push_back((uint8_t)bits.Take(8)); left--; }
			if ((size_t)(bits.end - bits.p) < left) return false;
			out.insert(out.end(), bits.p, bits.p + left);
			bits.p += left;
			result = 1;
		}
		else if (type == 1) result = InflateBlock(bits, fixedLiterals, fixedDistances, out, 0);
		else if (type == 2) {
			if (!bits.Need(14)) return false;
			const int literalCount = (int)bits.Take(5) + 257, distanceCount = (int)bits.Take(5) + 1, codeCount = (int)bits.Take(4) + 4;
			static const uint8_t order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
			uint8_t codeLengths[19] = {};
			for (int i = 0; i < codeCount; i++) { if (!bits.Need(3)) return false; codeLengths[order[i]] = (uint8_t)bits.Take(3); }
			Huffman codes;
			codes.Build(codeLengths, 19);
			uint8_t lengths[320] = {};
			for (int i = 0; i < literalCount + distanceCount;) {
				const int symbol = codes.Decode(bits);
				if (symbol < 0) return false;
				if (symbol < 16) { lengths[i++] = (uint8_t)symbol; continue; }
				int repeat = 0;
				uint8_t value = 0;
				if (symbol == 16) { if (!i || !bits.Need(2)) return false; value = lengths[i - 1]; repeat = 3 + (int)bits.Take(2); }
				else if (symbol == 17) { if (!bits.Need(3)) return false; repeat = 3 + (int)bits.Take(3); }
				else { if (!bits.Need(7)) return false; repeat = 11 + (int)bits.Take(7); }
				if (i + repeat > literalCount + distanceCount) return false;
				while (repeat--) lengths[i++] = value;
			}
			literals.Build(lengths, literalCount);
			distances.Build(lengths + literalCount, distanceCount);
			result = InflateBlock(bits, literals, distances, out, 0);
		}
		else return false;
		if (result < 0) return false;
		if (last) return true;
	}
}

inline std::string NormalizeRelPath(const char* s) {
	std::string out;
	if (!s) return out;
	while (*s == '/' || *s == '\\') s++;
	out.reserve(strlen(s));
	for (; *s; s++) {
		char c = *s;
		if (c == '\\') c = '/';
		else if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
		if (c == '/' && !out.empty() && out.back() == '/') continue;
		out.push_back(c);
	}
	if (out.rfind("data/", 0) == 0) out.erase(0, 5);
	return out;
}

inline std::wstring Utf8ToWide(const std::string& s) {
	if (s.empty()) return std::wstring();
	int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
	std::wstring w(n > 0 ? n : 0, 0);
	if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
	return w;
}

struct BsaEntry {
	uint32_t offset;
	uint32_t sizeRaw;   // lower 30 bits = payload size; bit 30 toggles defaultCompressed
};

struct BsaArchive {
	std::string name;
	HANDLE file = INVALID_HANDLE_VALUE;
	uint32_t flags = 0;
	uint32_t version = 0;
	std::unordered_map<std::string, BsaEntry> entries;
	mutable std::mutex readMutex;
};

struct AssetFilesystem {
	std::string dataDir;
	std::vector<std::unique_ptr<BsaArchive>> archives;

	~AssetFilesystem() {
		for (auto& a : archives)
			if (a && a->file != INVALID_HANDLE_VALUE) CloseHandle(a->file);
	}

	static bool ReadExact(HANDLE f, uint64_t offset, void* dst, uint32_t bytes) {
		OVERLAPPED ov = {};
		ov.Offset     = uint32_t(offset & 0xFFFFFFFFull);
		ov.OffsetHigh = uint32_t(offset >> 32);
		DWORD got = 0;
		return ReadFile(f, dst, bytes, &got, &ov) && got == bytes;
	}

	bool LoadBsa(const std::string& bsaRelPath) {
		std::string norm = NormalizeRelPath(bsaRelPath.c_str());
		std::string full = dataDir + "\\" + norm;
		for (char& c : full) if (c == '/') c = '\\';
		HANDLE f = CreateFileW(Utf8ToWide(full).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE) return false;

		struct BsaHeader {
			uint32_t magic;
			uint32_t version;
			uint32_t folderOffset;
			uint32_t archiveFlags;
			uint32_t folderCount;
			uint32_t fileCount;
			uint32_t totalFolderNameLen;
			uint32_t totalFileNameLen;
			uint32_t fileFlags;
		} hdr = {};
		if (!ReadExact(f, 0, &hdr, sizeof(hdr)) || hdr.magic != 0x00415342u
		 || (hdr.version != 104u && hdr.version != 103u)
		 || hdr.folderCount > 262144u || hdr.fileCount > 2000000u) {
			CloseHandle(f);
			return false;
		}

		// Folder records (16B each) + per-folder name/file records + trailing filename string table
		const size_t folderTableBytes = (size_t)hdr.folderCount * 16u;
		const size_t fileBlocksBytes  = (size_t)hdr.folderCount + (size_t)hdr.totalFolderNameLen
		                              + (size_t)hdr.fileCount * 16u + (size_t)hdr.totalFileNameLen;
		if (fileBlocksBytes > 256u * 1024u * 1024u) { CloseHandle(f); return false; }

		std::vector<uint8_t> buf(folderTableBytes + fileBlocksBytes);
		if (!ReadExact(f, hdr.folderOffset, buf.data(), (uint32_t)buf.size())) {
			CloseHandle(f);
			return false;
		}

		struct FolderRec { uint64_t hash; uint32_t count; uint32_t offset; };
		const FolderRec* folders = reinterpret_cast<const FolderRec*>(buf.data());
		const uint8_t* ptr = buf.data() + folderTableBytes;
		const uint8_t* end = buf.data() + buf.size();

		struct RawItem { std::string folder; BsaEntry entry; };
		std::vector<RawItem> items;
		items.reserve(hdr.fileCount);

		const bool hasDirNames  = (hdr.archiveFlags & 0x0001u) != 0;
		const bool hasFileNames = (hdr.archiveFlags & 0x0002u) != 0;
		if (!hasFileNames) { CloseHandle(f); return false; }

		for (uint32_t fi = 0; fi < hdr.folderCount; fi++) {
			std::string folderName;
			if (hasDirNames) {
				if (ptr >= end) { CloseHandle(f); return false; }
				uint8_t len = *ptr++;
				if (ptr + len > end) { CloseHandle(f); return false; }
				size_t strLen = len;
				while (strLen > 0 && ptr[strLen - 1] == 0) strLen--;
				folderName = NormalizeRelPath(std::string(reinterpret_cast<const char*>(ptr), strLen).c_str());
				ptr += len;
			}
			struct FileRec { uint64_t hash; uint32_t size; uint32_t offset; };
			const size_t recBytes = (size_t)folders[fi].count * sizeof(FileRec);
			if (ptr + recBytes > end) { CloseHandle(f); return false; }
			const FileRec* recs = reinterpret_cast<const FileRec*>(ptr);
			ptr += recBytes;
			for (uint32_t j = 0; j < folders[fi].count; j++)
				items.push_back(RawItem { folderName, BsaEntry { recs[j].offset, recs[j].size } });
		}

		auto arc = std::make_unique<BsaArchive>();
		arc->name    = bsaRelPath;
		arc->file    = f;
		arc->flags   = hdr.archiveFlags;
		arc->version = hdr.version;
		arc->entries.reserve(items.size());

		for (size_t i = 0; i < items.size(); i++) {
			if (ptr >= end) { CloseHandle(f); return false; }
			const char* s = reinterpret_cast<const char*>(ptr);
			const size_t maxRem = size_t(end - ptr);
			const void* nul = memchr(s, 0, maxRem);
			if (!nul) { CloseHandle(f); return false; }
			const size_t len = size_t(reinterpret_cast<const char*>(nul) - s);
			std::string fn(s, len);
			ptr += len + 1;
			std::string fullRel = items[i].folder.empty() ? NormalizeRelPath(fn.c_str())
			                                              : items[i].folder + "/" + NormalizeRelPath(fn.c_str());
			arc->entries.emplace(std::move(fullRel), items[i].entry);
		}
		archives.push_back(std::move(arc));
		return true;
	}

	bool ReadLoose(const std::string& normRel, std::vector<uint8_t>& out) const {
		std::string full = dataDir + "\\" + normRel;
		for (char& c : full) if (c == '/') c = '\\';
		HANDLE f = CreateFileW(Utf8ToWide(full).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE) return false;
		LARGE_INTEGER sz = {};
		if (!GetFileSizeEx(f, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (256ll << 20)) {
			CloseHandle(f);
			return false;
		}
		out.resize((size_t)sz.QuadPart);
		DWORD got = 0;
		const BOOL ok = ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size();
		CloseHandle(f);
		if (!ok) out.clear();
		return ok == TRUE;
	}

	bool ReadFromBsa(const BsaArchive& arc, const BsaEntry& e, std::vector<uint8_t>& out) const {
		uint32_t rawBytes = e.sizeRaw & 0x3FFFFFFFu;
		if (!rawBytes || rawBytes > (256u << 20)) return false;
		std::vector<uint8_t> raw(rawBytes);
		{
			std::lock_guard<std::mutex> lk(arc.readMutex);
			if (!ReadExact(arc.file, e.offset, raw.data(), rawBytes)) return false;
		}

		const uint8_t* p = raw.data();
		size_t left = raw.size();
		if (arc.version >= 104u && (arc.flags & 0x0100u)) {
			if (left < 1u) return false;
			uint8_t embeddedLen = *p++;
			left--;
			if (left < embeddedLen) return false;
			p += embeddedLen;
			left -= embeddedLen;
		}

		const bool defaultComp = (arc.flags & 0x0004u) != 0;
		const bool compressed = ((e.sizeRaw & 0x40000000u) != 0) ? !defaultComp : defaultComp;
		if (!compressed) {
			out.assign(p, p + left);
			return true;
		}
		if (left < 4u) return false;
		uint32_t uncompSize = 0;
		memcpy(&uncompSize, p, 4);
		p += 4;
		left -= 4;
		if (uncompSize == 0 || uncompSize > (256u << 20)) return false;
		out.clear();
		return Inflate(p, left, out, uncompSize) && out.size() == uncompSize;
	}

	bool AssetExists(const std::string& relPath) const {
		const std::string norm = NormalizeRelPath(relPath.c_str());
		if (norm.empty()) return false;
		std::string full = dataDir + "\\" + norm;
		for (char& c : full) if (c == '/') c = '\\';
		const DWORD attr = GetFileAttributesW(Utf8ToWide(full).c_str());
		if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) return true;
		for (auto it = archives.rbegin(); it != archives.rend(); ++it) {
			if ((*it)->entries.find(norm) != (*it)->entries.end()) return true;
		}
		return false;
	}

	bool ReadAsset(const char* relPath, bool preferLoose, bool allowBsa, std::vector<uint8_t>& out, const char** sourceTag = nullptr) const {
		std::string norm = NormalizeRelPath(relPath);
		if (norm.empty()) return false;
		if (preferLoose && ReadLoose(norm, out)) {
			if (sourceTag) *sourceTag = "loose";
			return true;
		}
		if (allowBsa) {
			for (size_t i = archives.size(); i > 0; i--) {
				const auto& arc = *archives[i - 1];
				auto it = arc.entries.find(norm);
				if (it != arc.entries.end() && ReadFromBsa(arc, it->second, out)) {
					if (sourceTag) *sourceTag = arc.name.c_str();
					return true;
				}
			}
		}
		if (!preferLoose && ReadLoose(norm, out)) {
			if (sourceTag) *sourceTag = "loose";
			return true;
		}
		return false;
	}
};

} // namespace NvrBsa
