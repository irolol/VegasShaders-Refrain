#pragma once
// UNOFFICIAL 2026-12-06 (1.10-assetbank): zero-dependency legacy + DX10 DDS parser & mip-cap helper.
// Supports BC1 (DXT1), BC2 (DXT3), BC3 (DXT5), BC5 (ATI2), BC7 (DXGI 98/99), RGBA8 (28/29), BGRA8 (87/91).

namespace NvrDds {

enum ExpandMode : uint8_t {
	ExpandNone = 0,
	ExpandBGR24,
	ExpandRGB24,
	ExpandR5G6B5,
	ExpandA1R5G5B5,
	ExpandA4R4G4B4,
	ExpandL8,
	ExpandA8L8,
};

struct ParsedDds {
	uint32_t       vkFormat = 0;         // base UNORM VkFormat (e.g. VK_FORMAT_BC7_UNORM_BLOCK)
	bool           fileIsSrgb = false;
	bool           allowSrgbView = false;
	bool           blockCompressed = false;
	ExpandMode     expand = ExpandNone;
	uint32_t       srcBytesPerPixel = 4;
	uint32_t       blockBytes = 4;       // bytes per 4x4 block (if BC) or per output pixel
	uint32_t       width = 0;
	uint32_t       height = 0;
	uint32_t       mipLevels = 0;
	const uint8_t* payload = nullptr;
	size_t         payloadBytes = 0;
	size_t         dstPayloadBytes = 0;
	struct Mip {
		uint32_t width;
		uint32_t height;
		size_t   offset;   // relative to payload (source)
		size_t   bytes;    // source bytes
		size_t   dstOffset;// relative to staging destination
		size_t   dstBytes; // destination bytes
	};
	std::vector<Mip> mips;
};

inline uint32_t PickVkSrgbCounterpart(uint32_t vkFmt) {
	switch (vkFmt) {
		case VK_FORMAT_BC1_RGB_UNORM_BLOCK:  return VK_FORMAT_BC1_RGB_SRGB_BLOCK;
		case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
		case VK_FORMAT_BC2_UNORM_BLOCK:      return VK_FORMAT_BC2_SRGB_BLOCK;
		case VK_FORMAT_BC3_UNORM_BLOCK:      return VK_FORMAT_BC3_SRGB_BLOCK;
		case VK_FORMAT_BC7_UNORM_BLOCK:      return VK_FORMAT_BC7_SRGB_BLOCK;
		case VK_FORMAT_R8G8B8A8_UNORM:       return VK_FORMAT_R8G8B8A8_SRGB;
		case VK_FORMAT_B8G8R8A8_UNORM:       return VK_FORMAT_B8G8R8A8_SRGB;
		default:                             return VK_FORMAT_UNDEFINED;
	}
}

inline size_t CalcLevelBytes(uint32_t w, uint32_t h, bool bc, uint32_t blockBytes) {
	if (bc) {
		uint32_t bw = (w + 3u) / 4u;
		uint32_t bh = (h + 3u) / 4u;
		return (size_t)bw * (size_t)bh * (size_t)blockBytes;
	}
	return (size_t)w * (size_t)h * (size_t)blockBytes;
}

inline bool Parse(const std::vector<uint8_t>& file, uint32_t minMip, uint32_t maxDim, ParsedDds& out) {
	out = {};
	if (file.size() < 128) return false;
	uint32_t magic = 0;
	memcpy(&magic, file.data(), 4);
	if (magic != 0x20534444u) return false; // "DDS "

	uint32_t height = 0, width = 0, mipCount = 0;
	uint32_t pfFlags = 0, pfFourCC = 0, pfRgbBits = 0, pfRMask = 0, pfGMask = 0, pfBMask = 0, pfAMask = 0;
	memcpy(&height,    file.data() + 12, 4);
	memcpy(&width,     file.data() + 16, 4);
	memcpy(&mipCount,  file.data() + 28, 4);
	memcpy(&pfFlags,   file.data() + 80, 4);
	memcpy(&pfFourCC,  file.data() + 84, 4);
	memcpy(&pfRgbBits, file.data() + 88, 4);
	memcpy(&pfRMask,   file.data() + 92, 4);
	memcpy(&pfGMask,   file.data() + 96, 4);
	memcpy(&pfBMask,   file.data() + 100, 4);
	memcpy(&pfAMask,   file.data() + 104, 4);
	if (!width || !height || width > 16384 || height > 16384) return false;
	if (!mipCount) mipCount = 1;

	size_t headerSize = 128;
	uint32_t vkFmt = 0;
	bool fileSrgb = false;
	bool bc = false;
	ExpandMode expand = ExpandNone;
	uint32_t srcBpp = 4;
	uint32_t blockBytes = 4;

	auto mapDxgi = [&](uint32_t dxgi) -> bool {
		switch (dxgi) {
			case 98: vkFmt = VK_FORMAT_BC7_UNORM_BLOCK; bc = true; blockBytes = 16; return true;
			case 99: vkFmt = VK_FORMAT_BC7_UNORM_BLOCK; bc = true; blockBytes = 16; fileSrgb = true; return true;
			case 70: case 71: vkFmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; bc = true; blockBytes = 8; return true;
			case 72: vkFmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; bc = true; blockBytes = 8; fileSrgb = true; return true;
			case 73: case 74: vkFmt = VK_FORMAT_BC2_UNORM_BLOCK; bc = true; blockBytes = 16; return true;
			case 75: vkFmt = VK_FORMAT_BC2_UNORM_BLOCK; bc = true; blockBytes = 16; fileSrgb = true; return true;
			case 76: case 77: vkFmt = VK_FORMAT_BC3_UNORM_BLOCK; bc = true; blockBytes = 16; return true;
			case 78: vkFmt = VK_FORMAT_BC3_UNORM_BLOCK; bc = true; blockBytes = 16; fileSrgb = true; return true;
			case 79: case 80: vkFmt = VK_FORMAT_BC4_UNORM_BLOCK; bc = true; blockBytes = 8; return true;
			case 82: case 83: vkFmt = VK_FORMAT_BC5_UNORM_BLOCK; bc = true; blockBytes = 16; return true;
			case 27: case 28: vkFmt = VK_FORMAT_R8G8B8A8_UNORM; bc = false; blockBytes = 4; return true;
			case 29: vkFmt = VK_FORMAT_R8G8B8A8_UNORM; bc = false; blockBytes = 4; fileSrgb = true; return true;
			case 87: case 88: vkFmt = VK_FORMAT_B8G8R8A8_UNORM; bc = false; blockBytes = 4; return true;
			case 90: case 91: vkFmt = VK_FORMAT_B8G8R8A8_UNORM; bc = false; blockBytes = 4; fileSrgb = true; return true;
			default: return false;
		}
	};

	if ((pfFlags & 0x4u) && pfFourCC == 0x30315844u) { // "DX10"
		if (file.size() < 148) return false;
		headerSize = 148;
		uint32_t dxgiFmt = 0, resDim = 0, arraySize = 0;
		memcpy(&dxgiFmt,   file.data() + 128, 4);
		memcpy(&resDim,    file.data() + 132, 4);
		memcpy(&arraySize, file.data() + 140, 4);
		if (resDim != 3u || arraySize > 1u) return false; // 2D non-array only
		if (!mapDxgi(dxgiFmt)) return false;
	} else if (pfFlags & 0x4u) {
		switch (pfFourCC) {
			case 0x31545844u: vkFmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; bc = true; blockBytes = 8; break;  // DXT1
			case 0x33545844u: vkFmt = VK_FORMAT_BC2_UNORM_BLOCK;      bc = true; blockBytes = 16; break; // DXT3
			case 0x35545844u: vkFmt = VK_FORMAT_BC3_UNORM_BLOCK;      bc = true; blockBytes = 16; break; // DXT5
			case 0x31495441u: case 0x55344342u: // ATI1 / BC4U
				vkFmt = VK_FORMAT_BC4_UNORM_BLOCK; bc = true; blockBytes = 8; break;
			case 0x32495441u: case 0x55354342u: // ATI2 / BC5U
				vkFmt = VK_FORMAT_BC5_UNORM_BLOCK; bc = true; blockBytes = 16; break;
			default: return false;
		}
	} else if ((pfFlags & 0x40u) && pfRgbBits == 32) {
		if (pfRMask == 0x00FF0000u && pfGMask == 0x0000FF00u && pfBMask == 0x000000FFu)
			vkFmt = VK_FORMAT_B8G8R8A8_UNORM;
		else if (pfRMask == 0x000000FFu && pfGMask == 0x0000FF00u && pfBMask == 0x00FF0000u)
			vkFmt = VK_FORMAT_R8G8B8A8_UNORM;
		else return false;
		bc = false; srcBpp = 4; blockBytes = 4;
	} else if ((pfFlags & 0x40u) && pfRgbBits == 24) {
		if (pfRMask == 0x00FF0000u && pfGMask == 0x0000FF00u && pfBMask == 0x000000FFu) {
			vkFmt = VK_FORMAT_B8G8R8A8_UNORM;
			expand = ExpandBGR24;
		} else if (pfRMask == 0x000000FFu && pfGMask == 0x0000FF00u && pfBMask == 0x00FF0000u) {
			vkFmt = VK_FORMAT_R8G8B8A8_UNORM;
			expand = ExpandRGB24;
		} else {
			return false;
		}
		bc = false; srcBpp = 3; blockBytes = 4;
	} else if ((pfFlags & 0x40u) && pfRgbBits == 16) {
		vkFmt = VK_FORMAT_B8G8R8A8_UNORM;
		if (pfRMask == 0xF800u && pfGMask == 0x07E0u && pfBMask == 0x001Fu) expand = ExpandR5G6B5;
		else if (pfRMask == 0x7C00u && pfGMask == 0x03E0u && pfBMask == 0x001Fu) expand = ExpandA1R5G5B5;
		else if (pfRMask == 0x0F00u && pfGMask == 0x00F0u && pfBMask == 0x000Fu) expand = ExpandA4R4G4B4;
		else return false;
		bc = false; srcBpp = 2; blockBytes = 4;
	} else if (pfFlags & 0x20000u) {
		vkFmt = VK_FORMAT_B8G8R8A8_UNORM;
		if (pfRgbBits == 8) { expand = ExpandL8; srcBpp = 1; }
		else if (pfRgbBits == 16) { expand = ExpandA8L8; srcBpp = 2; }
		else return false;
		bc = false; blockBytes = 4;
	} else {
		return false;
	}

	uint32_t skipMips = minMip;
	if (maxDim > 0) {
		uint32_t tw = width, th = height, m = 0;
		while (m < skipMips && (tw > 4 || th > 4)) {
			tw = tw > 1 ? tw >> 1 : 1;
			th = th > 1 ? th >> 1 : 1;
			m++;
		}
		while (m + 1 < mipCount && (tw > maxDim || th > maxDim)) {
			uint32_t nw = tw > 1 ? tw >> 1 : 1;
			uint32_t nh = th > 1 ? th >> 1 : 1;
			if (bc && (nw < 4 || nh < 4)) break;
			tw = nw; th = nh;
			m++;
		}
		skipMips = m;
	}
	if (skipMips >= mipCount) skipMips = mipCount - 1;

	size_t cursor = headerSize;
	uint32_t w = width, h = height;
	const uint32_t srcUnitBytes = bc ? blockBytes : srcBpp;
	for (uint32_t m = 0; m < skipMips; m++) {
		size_t lv = CalcLevelBytes(w, h, bc, srcUnitBytes);
		if (cursor + lv > file.size()) return false;
		cursor += lv;
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
	}

	out.vkFormat         = vkFmt;
	out.fileIsSrgb       = fileSrgb;
	out.allowSrgbView    = (PickVkSrgbCounterpart(vkFmt) != VK_FORMAT_UNDEFINED);
	out.blockCompressed  = bc;
	out.expand           = expand;
	out.srcBytesPerPixel = srcBpp;
	out.blockBytes       = blockBytes;
	out.width            = w;
	out.height           = h;
	out.payload          = file.data() + cursor;

	size_t rel = 0;
	size_t dstRel = 0;
	for (uint32_t m = skipMips; m < mipCount; m++) {
		size_t lv = CalcLevelBytes(w, h, bc, srcUnitBytes);
		if (cursor + rel + lv > file.size()) {
			if (out.mips.empty()) return false;
			break;
		}
		size_t dstLv = CalcLevelBytes(w, h, bc, blockBytes);
		out.mips.push_back(ParsedDds::Mip { w, h, rel, lv, dstRel, dstLv });
		rel += lv;
		dstRel += dstLv;
		if (w == 1 && h == 1) break;
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
	}
	out.mipLevels       = (uint32_t)out.mips.size();
	out.payloadBytes    = rel;
	out.dstPayloadBytes = dstRel;
	return !out.mips.empty();
}

inline void CopyExpandedToStaging(const ParsedDds& dds, uint8_t* dst) {
	if (dds.expand == ExpandNone) {
		memcpy(dst, dds.payload, dds.payloadBytes);
		return;
	}
	for (const ParsedDds::Mip& m : dds.mips) {
		const uint8_t* s = dds.payload + m.offset;
		uint8_t* d = dst + m.dstOffset;
		const size_t pxCount = (size_t)m.width * (size_t)m.height;
		switch (dds.expand) {
			case ExpandBGR24:
			case ExpandRGB24:
				for (size_t i = 0; i < pxCount; i++, s += 3, d += 4) {
					d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255u;
				}
				break;
			case ExpandR5G6B5:
				for (size_t i = 0; i < pxCount; i++, s += 2, d += 4) {
					const uint16_t v = (uint16_t)s[0] | ((uint16_t)s[1] << 8);
					const uint8_t r = (uint8_t)((v >> 11) & 31u);
					const uint8_t g = (uint8_t)((v >> 5) & 63u);
					const uint8_t b = (uint8_t)(v & 31u);
					d[0] = (uint8_t)((b << 3) | (b >> 2));
					d[1] = (uint8_t)((g << 2) | (g >> 4));
					d[2] = (uint8_t)((r << 3) | (r >> 2));
					d[3] = 255u;
				}
				break;
			case ExpandA1R5G5B5:
				for (size_t i = 0; i < pxCount; i++, s += 2, d += 4) {
					const uint16_t v = (uint16_t)s[0] | ((uint16_t)s[1] << 8);
					const uint8_t r = (uint8_t)((v >> 10) & 31u);
					const uint8_t g = (uint8_t)((v >> 5) & 31u);
					const uint8_t b = (uint8_t)(v & 31u);
					d[0] = (uint8_t)((b << 3) | (b >> 2));
					d[1] = (uint8_t)((g << 3) | (g >> 2));
					d[2] = (uint8_t)((r << 3) | (r >> 2));
					d[3] = (v & 0x8000u) ? 255u : 0u;
				}
				break;
			case ExpandA4R4G4B4:
				for (size_t i = 0; i < pxCount; i++, s += 2, d += 4) {
					const uint16_t v = (uint16_t)s[0] | ((uint16_t)s[1] << 8);
					d[0] = (uint8_t)((v & 0xFu) * 17u);
					d[1] = (uint8_t)(((v >> 4) & 0xFu) * 17u);
					d[2] = (uint8_t)(((v >> 8) & 0xFu) * 17u);
					d[3] = (uint8_t)(((v >> 12) & 0xFu) * 17u);
				}
				break;
			case ExpandL8:
				for (size_t i = 0; i < pxCount; i++, s += 1, d += 4) {
					d[0] = s[0]; d[1] = s[0]; d[2] = s[0]; d[3] = 255u;
				}
				break;
			case ExpandA8L8:
				for (size_t i = 0; i < pxCount; i++, s += 2, d += 4) {
					d[0] = s[0]; d[1] = s[0]; d[2] = s[0]; d[3] = s[1];
				}
				break;
			default:
				break;
		}
	}
}

} // namespace NvrDds
