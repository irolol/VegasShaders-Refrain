#pragma once
#include <string.h>	// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x): memcpy (UploadShadowBonesGather; this header is also built alone by tests/shadow_bones.cpp)

// Each shadow bone occupies three float4 registers, starting at register 9.
// Merge consecutive source bones without copying or changing palette order.
// Device is templated so the exact upload path can also run against a test sink.
template <class DeviceType>
void UploadShadowBones(DeviceType* Device, const float* Matrices,
                       const unsigned short* BoneMap, unsigned int BoneCount) {

	if (!BoneCount) return;
	if (!BoneMap) {
		Device->SetVertexShaderConstantF(9, Matrices, BoneCount * 3);
		return;
	}
	for (unsigned int First = 0; First < BoneCount;) {
		unsigned int End = First + 1;
		while (End < BoneCount &&
		       static_cast<unsigned int>(BoneMap[End]) ==
		           static_cast<unsigned int>(BoneMap[End - 1]) + 1) {
			++End;
		}
		Device->SetVertexShaderConstantF(9 + First * 3,
		    Matrices + BoneMap[First] * 12, (End - First) * 3);
		First = End;
	}
}

// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x, shadow-bones-one-upload): the palette of a partition whose bone map is 2 or more runs,
// gathered in map order and sent in ONE call. Out of line, so the 3,936-byte buffer is on this frame only (no stack probe in the caller).
template <class DeviceType>
__declspec(noinline) void UploadShadowBonesGather(DeviceType* Device, const float* Matrices,
                                                  const unsigned short* BoneMap, unsigned int BoneCount) {
	float gathered[82 * 12];
	for (unsigned int i = 0; i < BoneCount; i++)
		memcpy(gathered + i * 12, Matrices + BoneMap[i] * 12, 12 * sizeof(float));
	Device->SetVertexShaderConstantF(9, gathered, BoneCount * 3);
}

// UNOFFICIAL 2026-11-30 LeanHooks (engine-cpu-2x, shadow-bones-one-upload): UploadShadowBones with ONE call per partition. Exact: today's run
// [First, End) writes registers 9+3*First .. 9+3*End-1 from Matrices + BoneMap[First]*12, contiguous because BoneMap[i] = BoneMap[First] + (i - First)
// in a run, so register block i ends as Matrices block BoneMap[i] for every i, each written once, lowest first, with no draw or read between the
// calls; the single call writes the same blocks with the same bytes. One run: today's call itself. No bone, no map, no palette, or a palette
// past c255 (82 bones: a run there is clamped by DXVK and refused by native D3D9, call by call): UploadShadowBones as today. Returns the runs
// (0 when it fell back to UploadShadowBones), for the F10 count of calls it saved.
template <class DeviceType>
unsigned int UploadShadowBonesLean(DeviceType* Device, const float* Matrices,
                                   const unsigned short* BoneMap, unsigned int BoneCount) {
	if (!BoneCount || !BoneMap || !Matrices || BoneCount > 82) {
		UploadShadowBones(Device, Matrices, BoneMap, BoneCount);
		return 0;
	}
	unsigned int runs = 1;
	for (unsigned int i = 1; i < BoneCount; i++)
		if (static_cast<unsigned int>(BoneMap[i]) != static_cast<unsigned int>(BoneMap[i - 1]) + 1) runs++;
	if (runs == 1) Device->SetVertexShaderConstantF(9, Matrices + BoneMap[0] * 12, BoneCount * 3);	// today's one call
	else UploadShadowBonesGather(Device, Matrices, BoneMap, BoneCount);
	return runs;
}
