#pragma once
// UNOFFICIAL 2026-12-09 EyeMesh (owner: Character Kit Remake's eyes): the game marks its eye meshes with Eye_Environment_Mapping
// (BSSP flag 17), and every eye rule here (the eye shader variant, GameShaderEyes, material rules, FromGameData metal, the env-pass
// skip) keyed on that flag alone. Character Kit Remake's eyes (eyelefthuman.nif etc., flags 0x82000081) drop it and use the plain
// Environment_Mapping flag, so they were lit as a shiny round object: half of each eyeball dark, and metal from the env flag.
// An eye is now a mesh with the flag OR a colour texture under characters\eyes\ (only eyes use that folder).
#include <cstring>
#include <cstdint>

namespace EyeMesh {
	inline bool PathIsEye(const char* path) {
		if (!path) return false;
		for (const char* s = path; *s; ++s) {
			if ((s[0] == 'c' || s[0] == 'C') && (_strnicmp(s, "characters\\eyes\\", 16) == 0 || _strnicmp(s, "characters/eyes/", 16) == 0))
				return true;
		}
		return false;
	}

	inline bool Is(const BSShaderProperty* prop) {
		if (!prop) return false;
		if (prop->ulFlags[0] & (1u << BSSP_EYE_ENVIRONMENT_MAPPING)) return true;
		if (!const_cast<BSShaderProperty*>(prop)->IsLightingProperty()) return false;
		const BSShaderPPLightingProperty* lighting = reinterpret_cast<const BSShaderPPLightingProperty*>(prop);
		const NiSourceTexture* diffuse = lighting->ppTextures[0] ? lighting->ppTextures[0][0] : nullptr;
		if (!diffuse || !diffuse->ddsPath1) return false;
		// Asked several times per draw (audit 12-09: a path scan per call): remember the answer per texture. Per thread, 256 slots by
		// address; a slot matches only if the texture, its path pointer and the path's first 8 bytes are the same (a freed texture's
		// address reused by another texture fails one of those).
		struct Slot { const void* tex; const char* path; char head[8]; bool eye; };
		static thread_local Slot cache[256] = {};
		const char* path = diffuse->ddsPath1;
		Slot& c = cache[(reinterpret_cast<uintptr_t>(diffuse) >> 4) & 255];
		if (c.tex == diffuse && c.path == path && strncmp(c.head, path, sizeof(c.head)) == 0) return c.eye;
		c.tex = diffuse; c.path = path; strncpy(c.head, path, sizeof(c.head)); c.eye = PathIsEye(path);
		return c.eye;
	}

	// The property's first flag word, with Eye_Environment_Mapping added for an eye that lacks it.
	inline UInt32 Flags(const BSShaderProperty* prop) {
		if (!prop) return 0u;
		const UInt32 eyeBit = 1u << BSSP_EYE_ENVIRONMENT_MAPPING;
		return prop->ulFlags[0] | ((prop->ulFlags[0] & eyeBit) ? 0u : (Is(prop) ? eyeBit : 0u));
	}
}
