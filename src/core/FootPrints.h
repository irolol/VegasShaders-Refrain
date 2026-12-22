#pragma once
// UNOFFICIAL 2026-12-09 Footprints (docs/next/FOOTPRINTS-STUDY.md; owner: "footprints shaped like our foot with the armour we wear,
// facing the way we actually walk"). One place that knows, each frame, where the player's feet land and what their soles look like:
//  - touchdown: the third-person skeleton's "Bip01 L/R Foot" (ankle) and "Bip01 L/R Toe0" (ball of the foot) world positions. A foot
//    that has been lifted (more than LiftHeight above its own lowest point) and comes back down (within DownHeight) makes one print, at
//    the ankle, heading ankle -> toe. So walking backwards, strafing and turning on the spot give prints pointing the way the FOOT points
//    (the old snow and blood prints took the heading from the last move: backwards walking left forward-pointing... toe-first prints).
//    When the legs do not step (first person, if the game does not animate the body's legs there; a skeleton without those bones) while
//    the player moves, a stride counter takes over, the prints pointing the way the player FACES.
//  - the sole: read from the worn meshes themselves, as GunFX reads a gun's triangles (GunFX.h CollectShape), but for skinned meshes:
//    each worn mesh's own bind-pose vertices and triangles (kept by the game: KEEP_XYZ, as the cloth code reads them, ClothWind.h) and
//    its foot bones' bind positions (NiSkinData SkinToBone). The triangles below the ankle near each foot, seen from below, give a
//    64 x 64 image per foot in the foot's own frame (origin the ankle, x along ankle -> toe, y to the left): R = how much it presses
//    (1 at the sole's lowest point, 0 from 3 units up), G = the signed distance to the sole's outline (0.5 - d / 16, d in units,
//    negative inside). Made again whenever the worn meshes change. No kept vertices: no shape, the readers keep their drawn boot.
// Readers: CoverMap + SnowAccumulation (snow), BloodFluid + BloodApply.comp (blood), WorldSurface.comp (sand on outdoor land).
// Settings: [Shaders.Footprints.Main].
#include <d3d9.h>
#include <cstdint>
#include <d3dx9math.h>

namespace FootPrints {

	inline constexpr int   ShapeRes = 64;
	inline constexpr float SpanFwdMin = -14.0f;	// the image's frame: x along the foot from 14 units behind the ankle ...
	inline constexpr float SpanLatMin = -20.0f;	// ... y across, 20 units either side
	inline constexpr float Span = 40.0f;			// ... 40 units square (0.625 units, about 0.9 cm, a texel)
	inline constexpr float SdfRange = 16.0f;		// G = 0.5 - d / SdfRange

	struct Event {
		uint32_t seq = 0;
		double time = 0.0;
		float  x = 0.0f, y = 0.0f, z = 0.0f;	// the ankle over the ground (z = the player's feet)
		float  yaw = 0.0f;						// atan2 of the foot's forward (ankle -> toe), radians
		int    foot = 0;						// 0 left, 1 right
		float  scale = 1.0f;
		bool   fromBones = true;				// false: the stride fallback (heading = facing)
	};

	// What the shaders read (TESR_FootShapeData): x = 1 when the left foot's shape exists, y = the same for the right, z = Span, w = 1
	// when Footprints is on.
	inline D3DXVECTOR4 ShapeData = D3DXVECTOR4(0.0f, 0.0f, Span, 0.0f);
	inline IDirect3DTexture9* ShapeTexture = nullptr;	// 128 x 64 A8R8G8B8: left foot u 0..0.5, right foot 0.5..1 (TESR_FootShapes)

	// Once per frame (repeat calls in the same frame return at once). Every reader calls it first.
	void Update(IDirect3DDevice9* device);
	bool Enabled();				// [Shaders.Footprints.Main] Enabled
	bool ShapesOn();			// Enabled and Shape and at least one foot's shape exists
	// The events newer than `since` (a sequence number; 0 = all kept), oldest first; returns the newest sequence number seen.
	uint32_t Collect(uint32_t since, Event* out, int max, int& count);
	// The player's facing as an atan2 yaw (radians): forward = (sin rot.z, cos rot.z), 0 = north, clockwise.
	float FacingYaw(float rotZ);

	// Sand (WorldSurface.comp): the recent prints, relative to the camera: [i] = (x, y, z, yaw), meta[i] = (slot 0/1, strength 0..1,
	// scale, 0). Returns how many (at most max).
	int SandPrints(const float* camPos, float (*pos)[4], float (*meta)[4], int max);
	bool SandOn();
}
