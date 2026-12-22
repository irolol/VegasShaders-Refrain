// UNOFFICIAL 2026-12-09 Footprints: see FootPrints.h.
#include "FootPrints.h"
#include "ClothWind.h"		// TrianglesOf: a worn mesh's triangles (its own list, strips or the skin partitions')
#include "SkinBones.h"		// a skin's bone slots may be stale (read their names under SEH)
#include <vector>
#include <cmath>
#include <algorithm>

namespace FootPrints {

	namespace {
		const char* const kSection = "Shaders.Footprints.Main";
		const char* const kFootNames[2] = { "Bip01 L Foot", "Bip01 R Foot" };
		const char* const kToeNames[2] = { "Bip01 L Toe0", "Bip01 R Toe0" };
		constexpr int   kMaxEvents = 64;
		constexpr int   kMaxSand = 48;
		constexpr float kLift = 2.6f;		// a foot this far above its lowest point is lifted (units, 1 unit = 1.43 cm)
		constexpr float kDown = 1.1f;		// ... and back within this, it has landed
		constexpr float kMinGap = 0.16f;	// seconds between two prints of one foot

		unsigned LastFrame = 0xFFFFFFFFu;
		bool     FrameRan = false;
		double   LastTime = -1.0;

		// --- the feet ---
		NiNode*      Root = nullptr;			// the player's third-person node the bones were found in
		NiAVObject*  FootNode[2] = {};
		NiAVObject*  ToeNode[2] = {};
		double       BonesFoundAt = -1e9;
		struct FootState {
			float  low = 1e9f;			// the lowest height seen lately (above the player's feet), relaxing upwards slowly
			bool   lifted = false;
			double lastPrint = -1e9;
			float  lastH = 0.0f;
		} Feet[2];
		double   LastBoneEvent = -1e9;		// the last print made from the bones
		float    MoveX = 0.0f, MoveY = 0.0f;	// where the player was last frame
		bool     MoveSet = false;
		float    Speed = 0.0f;			// smoothed, units / s
		float    StrideAccum = 0.0f;
		int      StrideFoot = 0;
		bool     Fallback = false;
		UInt32   WorldKey = 0;

		Event    Events[kMaxEvents];
		uint32_t EventSeq = 0;
		struct SandPrint { float x, y, z, yaw; int foot; float scale; double born; };
		SandPrint Sand[kMaxSand];
		int      SandNext = 0, SandCount = 0;

		// --- the shapes ---
		double   ShapeCheckAt = -1e9;
		uint64_t ShapeSignature = 0;
		bool     ShapeValid[2] = {};
		unsigned ShapeBuilds = 0;
		bool     LogOn = false;
		unsigned EventsLogged = 0;

		float Saturate(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

		NiAVObject* FindByName(NiAVObject* root, const char* name, int depth = 0) {
			if (!root || depth > 40) return nullptr;
			const char* n = root->m_pcName;
			if (n && !_stricmp(n, name)) return root;
			NiNode* node = root->IsNiNode();
			if (!node) return nullptr;
			for (UInt16 i = 0; i < node->m_children.end; i++) {
				NiAVObject* c = node->m_children.data ? node->m_children.data[i] : nullptr;
				if (!c) continue;
				if (NiAVObject* hit = FindByName(c, name, depth + 1)) return hit;
			}
			return nullptr;
		}
		bool FindBonesSafe(NiNode* root) {
			__try {
				for (int f = 0; f < 2; f++) {
					FootNode[f] = FindByName(root, kFootNames[f]);
					ToeNode[f] = FindByName(root, kToeNames[f]);
				}
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				for (int f = 0; f < 2; f++) FootNode[f] = ToeNode[f] = nullptr;
				return false;
			}
		}
		bool ReadBonesSafe(float foot[2][3], float toe[2][3], float& scale) {
			__try {
				for (int f = 0; f < 2; f++) {
					if (!SkinBones::Live(FootNode[f]) || !SkinBones::Live(ToeNode[f])) return false;
					const NiPoint3& a = FootNode[f]->m_worldTransform.pos;
					const NiPoint3& b = ToeNode[f]->m_worldTransform.pos;
					foot[f][0] = a.x; foot[f][1] = a.y; foot[f][2] = a.z;
					toe[f][0] = b.x; toe[f][1] = b.y; toe[f][2] = b.z;
					if (!_finite(a.x) || !_finite(a.y) || !_finite(a.z) || !_finite(b.x) || !_finite(b.y) || !_finite(b.z)) return false;
				}
				scale = FootNode[0]->m_worldTransform.scale;
				if (!(scale > 0.2f && scale < 5.0f)) scale = 1.0f;
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		void Push(float x, float y, float z, float yaw, int foot, float scale, bool fromBones, double now) {
			Event& e = Events[EventSeq % kMaxEvents];
			e.seq = ++EventSeq;
			e.time = now; e.x = x; e.y = y; e.z = z; e.yaw = yaw; e.foot = foot; e.scale = scale; e.fromBones = fromBones;
			SandPrint& s = Sand[SandNext];
			s = { x, y, z, yaw, foot, scale, now };
			SandNext = (SandNext + 1) % kMaxSand;
			if (SandCount < kMaxSand) SandCount++;
		}

		void ClearPrints() {
			SandCount = 0; SandNext = 0;
			for (int f = 0; f < 2; f++) Feet[f] = FootState();
			MoveSet = false; StrideAccum = 0.0f; Speed = 0.0f;
		}

		// ---------------------------------------------------------------------------------------------------------------------
		// The soles. Every skinned mesh under the player's node that carries foot bones: its bind-pose vertices (when kept) and
		// triangles; the foot's frame from the bones' bind positions (SkinToBone: p -> s R p + t, the bone's origin is -R^T t / s).
		struct Grid { float minZ[ShapeRes * ShapeRes]; };
		struct FootFrame { float o[3]; float fwd[2]; float toe[3]; bool ok; };

		void BoneOrigin(const NiTransform& t, float out[3]) {
			const float sc = t.scale > 1e-4f ? t.scale : 1.0f;
			for (int i = 0; i < 3; i++) out[i] = -(t.rot.data[0][i] * t.pos.x + t.rot.data[1][i] * t.pos.y + t.rot.data[2][i] * t.pos.z) / sc;
		}

		void Collect(NiAVObject* obj, bool isRoot, std::vector<NiGeometry*>& out, int depth) {
			if (!obj || depth > 40 || out.size() >= 96) return;
			if (!isRoot && (obj->m_flags & NiAVObject::NiFlags::APP_CULLED)) return;	// the root is culled in first person: its parts are not
			if (obj->IsGeometry()) {
				NiGeometry* g = (NiGeometry*)obj;
				if (g->skinInstance && g->geomData) out.push_back(g);
				return;
			}
			NiNode* node = obj->IsNiNode();
			if (!node) return;
			for (UInt16 i = 0; i < node->m_children.end; i++) {
				NiAVObject* c = node->m_children.data ? node->m_children.data[i] : nullptr;
				if (c) Collect(c, false, out, depth + 1);
			}
		}
		bool CollectSafe(NiNode* root, std::vector<NiGeometry*>& out) {
			__try { Collect(root, true, out, 0); return true; }
			__except (EXCEPTION_EXECUTE_HANDLER) { out.clear(); return false; }
		}

		// The frames of both feet in this mesh's bind space; false when it has no foot bones.
		bool FramesOf(NiGeometry* g, FootFrame fr[2]) {
			const NiSkinInstance* si = g->skinInstance;
			const NiSkinData* sd = si ? si->SkinData : nullptr;
			if (!sd || !sd->BoneData || !si->BoneObjects) return false;
			bool haveFoot[2] = {}, haveToe[2] = {};
			const UInt32 count = (std::min)(sd->Bones, (UInt32)512);
			for (UInt32 b = 0; b < count; b++) {
				char name[64];
				if (!SkinBones::Name(si->BoneObjects[b], name, sizeof(name))) continue;
				for (int f = 0; f < 2; f++) {
					if (!haveFoot[f] && !_stricmp(name, kFootNames[f])) { BoneOrigin(sd->BoneData[b].SkinToBone, fr[f].o); haveFoot[f] = true; }
					if (!haveToe[f] && !_stricmp(name, kToeNames[f])) { BoneOrigin(sd->BoneData[b].SkinToBone, fr[f].toe); haveToe[f] = true; }
				}
			}
			for (int f = 0; f < 2; f++) {
				fr[f].ok = false;
				if (!haveFoot[f]) continue;
				if (!haveToe[f]) { fr[f].toe[0] = fr[f].o[0]; fr[f].toe[1] = fr[f].o[1] + 11.6f; fr[f].toe[2] = fr[f].o[2] - 5.9f; }	// vanilla
				float fx = fr[f].toe[0] - fr[f].o[0], fy = fr[f].toe[1] - fr[f].o[1];
				const float len = sqrtf(fx * fx + fy * fy);
				if (len < 1.0f) { fx = 0.0f; fy = 1.0f; } else { fx /= len; fy /= len; }	// the bind pose's forward is +y
				fr[f].fwd[0] = fx; fr[f].fwd[1] = fy;
				fr[f].ok = true;
			}
			return fr[0].ok || fr[1].ok;
		}

		// One triangle into a foot's grid (lowest z per texel), in the foot's frame (u along, v to the left).
		void Raster(Grid& grid, const float u[3], const float v[3], const float z[3]) {
			const float inv = (float)ShapeRes / Span;
			float x[3], y[3];
			for (int k = 0; k < 3; k++) { x[k] = (u[k] - SpanFwdMin) * inv - 0.5f; y[k] = (v[k] - SpanLatMin) * inv - 0.5f; }
			const int x0 = (std::max)(0, (int)floorf((std::min)({ x[0], x[1], x[2] })));
			const int x1 = (std::min)(ShapeRes - 1, (int)ceilf((std::max)({ x[0], x[1], x[2] })));
			const int y0 = (std::max)(0, (int)floorf((std::min)({ y[0], y[1], y[2] })));
			const int y1 = (std::min)(ShapeRes - 1, (int)ceilf((std::max)({ y[0], y[1], y[2] })));
			if (x0 > x1 || y0 > y1) return;
			const float area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
			if (fabsf(area) < 1e-6f) {	// seen edge-on from below (a wall of the boot): its lowest point on its texels
				const float zmin = (std::min)({ z[0], z[1], z[2] });
				for (int k = 0; k < 3; k++) {
					const int ix = (int)floorf(x[k] + 0.5f), iy = (int)floorf(y[k] + 0.5f);
					if (ix >= 0 && iy >= 0 && ix < ShapeRes && iy < ShapeRes) grid.minZ[iy * ShapeRes + ix] = (std::min)(grid.minZ[iy * ShapeRes + ix], zmin);
				}
				return;
			}
			const float ia = 1.0f / area;
			for (int iy = y0; iy <= y1; iy++)
				for (int ix = x0; ix <= x1; ix++) {
					const float px = (float)ix, py = (float)iy;
					const float w0 = ((x[1] - px) * (y[2] - py) - (x[2] - px) * (y[1] - py)) * ia;
					const float w1 = ((x[2] - px) * (y[0] - py) - (x[0] - px) * (y[2] - py)) * ia;
					const float w2 = 1.0f - w0 - w1;
					const float e = -0.02f;	// a hair of slack so seams leave no holes
					if (w0 < e || w1 < e || w2 < e) continue;
					const float zz = w0 * z[0] + w1 * z[1] + w2 * z[2];
					float& dst = grid.minZ[iy * ShapeRes + ix];
					if (zz < dst) dst = zz;
				}
		}

		// One mesh into both grids. Returns the triangles used.
		int AddMesh(NiGeometry* g, Grid grid[2], float soleZ[2], int& keptOut) {
			FootFrame fr[2];
			if (!FramesOf(g, fr)) return 0;
			const NiGeometryData* gd = g->geomData;
			if (!(gd->m_ucKeepFlags & NiGeometryData::KEEP_XYZ) || !gd->m_pkVertex || gd->m_usVertices < 3) return -1;
			keptOut++;
			std::vector<UInt16> tris;
			const NiSkinPartition* sp = g->skinInstance->SkinPartition ? g->skinInstance->SkinPartition : (g->skinInstance->SkinData ? g->skinInstance->SkinData->SkinPartition : nullptr);
			if (!ClothWind::TrianglesOf(g, sp, tris)) return 0;
			const NiPoint3* p = gd->m_pkVertex;
			int used = 0;
			for (size_t t = 0; t + 2 < tris.size(); t += 3) {
				const NiPoint3* q[3] = { &p[tris[t]], &p[tris[t + 1]], &p[tris[t + 2]] };
				const float cx = (q[0]->x + q[1]->x + q[2]->x) / 3.0f, cy = (q[0]->y + q[1]->y + q[2]->y) / 3.0f;
				const float zmin = (std::min)({ q[0]->z, q[1]->z, q[2]->z });
				// the foot it belongs to: the nearer ankle -> toe segment (across), when below that ankle
				int best = -1; float bestD = 1e9f;
				for (int f = 0; f < 2; f++) {
					if (!fr[f].ok || zmin > fr[f].o[2] + 1.0f) continue;
					const float ax = fr[f].o[0], ay = fr[f].o[1], bx = fr[f].toe[0], by = fr[f].toe[1];
					const float abx = bx - ax, aby = by - ay, l2 = abx * abx + aby * aby;
					const float tt = l2 > 1e-4f ? Saturate(((cx - ax) * abx + (cy - ay) * aby) / l2) : 0.0f;
					const float dx = cx - (ax + abx * tt), dy = cy - (ay + aby * tt);
					const float d = dx * dx + dy * dy;
					if (d < bestD) { bestD = d; best = f; }
				}
				if (best < 0 || bestD > 14.0f * 14.0f) continue;
				const FootFrame& F = fr[best];
				float u[3], v[3], z[3];
				bool inside = true;
				for (int k = 0; k < 3; k++) {
					const float dx = q[k]->x - F.o[0], dy = q[k]->y - F.o[1];
					u[k] = dx * F.fwd[0] + dy * F.fwd[1];
					v[k] = -dx * F.fwd[1] + dy * F.fwd[0];	// left of forward
					z[k] = q[k]->z;
					if (u[k] < SpanFwdMin - 4.0f || u[k] > SpanFwdMin + Span + 4.0f || v[k] < SpanLatMin - 4.0f || v[k] > SpanLatMin + Span + 4.0f) inside = false;
				}
				if (!inside) continue;
				Raster(grid[best], u, v, z);
				soleZ[best] = (std::min)(soleZ[best], zmin);
				used++;
			}
			return used;
		}
		int AddMeshSafe(NiGeometry* g, Grid grid[2], float soleZ[2], int& kept) {
			__try { return AddMesh(g, grid, soleZ, kept); }
			__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
		}

		bool EnsureTexture(IDirect3DDevice9* d) {
			if (ShapeTexture) return true;
			if (!d || FAILED(d->CreateTexture(ShapeRes * 2, ShapeRes, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &ShapeTexture, nullptr))) {
				ShapeTexture = nullptr;
				return false;
			}
			D3DLOCKED_RECT lr = {};
			if (SUCCEEDED(ShapeTexture->LockRect(0, &lr, nullptr, 0))) {
				for (int y = 0; y < ShapeRes; y++) {
					UInt32* row = (UInt32*)((UInt8*)lr.pBits + y * lr.Pitch);
					for (int x = 0; x < ShapeRes * 2; x++) row[x] = 0xFF000000u;	// R 0 (nothing), G 0 (far outside)
				}
				ShapeTexture->UnlockRect(0);
			}
			return true;
		}

		void BuildShapes(IDirect3DDevice9* d, const std::vector<NiGeometry*>& geos) {
			static Grid grid[2];
			for (int f = 0; f < 2; f++) for (int i = 0; i < ShapeRes * ShapeRes; i++) grid[f].minZ[i] = 1e9f;
			float soleZ[2] = { 1e9f, 1e9f };
			int meshes = 0, kept = 0, used = 0, unkept = 0;
			for (NiGeometry* g : geos) {
				const int n = AddMeshSafe(g, grid, soleZ, kept);
				if (n < 0) unkept++;
				else if (n > 0) { meshes++; used += n; }
			}
			if (!EnsureTexture(d)) return;
			float value[2][ShapeRes * ShapeRes];
			bool inside[2][ShapeRes * ShapeRes];
			float area[2] = {}, minU[2] = { 1e9f, 1e9f }, maxU[2] = { -1e9f, -1e9f }, minV[2] = { 1e9f, 1e9f }, maxV[2] = { -1e9f, -1e9f };
			const float texel = Span / (float)ShapeRes;
			for (int f = 0; f < 2; f++) {
				for (int i = 0; i < ShapeRes * ShapeRes; i++) {
					const float h = grid[f].minZ[i] - soleZ[f];
					value[f][i] = grid[f].minZ[i] > 1e8f ? 0.0f : Saturate(1.0f - (h - 0.6f) / 2.4f);
					inside[f][i] = value[f][i] > 0.5f;
					if (inside[f][i]) {
						area[f] += texel * texel;
						const float u = SpanFwdMin + ((i % ShapeRes) + 0.5f) * texel, v = SpanLatMin + ((i / ShapeRes) + 0.5f) * texel;
						minU[f] = (std::min)(minU[f], u); maxU[f] = (std::max)(maxU[f], u);
						minV[f] = (std::min)(minV[f], v); maxV[f] = (std::max)(maxV[f], v);
					}
				}
				ShapeValid[f] = area[f] > 20.0f;	// at least ~40 cm^2 (a sole is ~200 units^2)
			}
			// the signed distance to the outline (texels on the far side of an edge), brute force over the edge texels
			std::vector<int> edge;
			D3DLOCKED_RECT lr = {};
			if (FAILED(ShapeTexture->LockRect(0, &lr, nullptr, 0))) return;
			for (int f = 0; f < 2; f++) {
				edge.clear();
				for (int y = 0; y < ShapeRes; y++)
					for (int x = 0; x < ShapeRes; x++) {
						const bool in = inside[f][y * ShapeRes + x];
						bool border = false;
						if (x > 0 && inside[f][y * ShapeRes + x - 1] != in) border = true;
						if (x < ShapeRes - 1 && inside[f][y * ShapeRes + x + 1] != in) border = true;
						if (y > 0 && inside[f][(y - 1) * ShapeRes + x] != in) border = true;
						if (y < ShapeRes - 1 && inside[f][(y + 1) * ShapeRes + x] != in) border = true;
						if (border && in) edge.push_back(y * ShapeRes + x);
					}
				for (int y = 0; y < ShapeRes; y++) {
					UInt32* row = (UInt32*)((UInt8*)lr.pBits + y * lr.Pitch) + f * ShapeRes;
					for (int x = 0; x < ShapeRes; x++) {
						const int i = y * ShapeRes + x;
						float dist = SdfRange;
						if (ShapeValid[f] && !edge.empty()) {
							float best = 1e9f;
							for (int e : edge) {
								const float dx = (float)(e % ShapeRes - x), dy = (float)(e / ShapeRes - y);
								best = (std::min)(best, dx * dx + dy * dy);
							}
							dist = (std::min)(SdfRange, (sqrtf(best) + 0.5f) * texel);
							if (inside[f][i]) dist = -(std::max)(0.0f, sqrtf(best) - 0.5f) * texel;
						}
						const float r = ShapeValid[f] ? value[f][i] : 0.0f;
						const float gch = Saturate(0.5f - dist / SdfRange);
						const UInt32 R = (UInt32)(r * 255.0f + 0.5f), G = (UInt32)(gch * 255.0f + 0.5f);
						row[x] = 0xFF000000u | (R << 16) | (G << 8) | R;
					}
				}
			}
			ShapeTexture->UnlockRect(0);
			ShapeBuilds++;
			ShapeData.x = ShapeValid[0] ? 1.0f : 0.0f;
			ShapeData.y = ShapeValid[1] ? 1.0f : 0.0f;
			Logger::Log("UNOFFICIAL Footprints: soles read from %d worn mesh(es) with foot bones (%d triangles; %d kept their vertices, %d did not; %u skinned parts looked at): "
				"left %s %.0f units^2 (%.1f long x %.1f wide), right %s %.0f units^2 (%.1f x %.1f)",
				meshes, used, kept, unkept, (unsigned)geos.size(),
				ShapeValid[0] ? "ok" : "none", area[0], ShapeValid[0] ? maxU[0] - minU[0] : 0.0f, ShapeValid[0] ? maxV[0] - minV[0] : 0.0f,
				ShapeValid[1] ? "ok" : "none", area[1], ShapeValid[1] ? maxU[1] - minU[1] : 0.0f, ShapeValid[1] ? maxV[1] - minV[1] : 0.0f);
		}

		void UpdateShapes(IDirect3DDevice9* d, NiNode* root, double now) {
			if (now - ShapeCheckAt < 0.5) return;
			ShapeCheckAt = now;
			std::vector<NiGeometry*> geos;
			if (!root || !CollectSafe(root, geos)) return;
			uint64_t sig = 1469598103934665603ull;
			for (NiGeometry* g : geos) {
				sig = (sig ^ (uint64_t)(uintptr_t)g->geomData) * 1099511628211ull;
				sig = (sig ^ (uint64_t)(uintptr_t)g->skinInstance) * 1099511628211ull;
			}
			if (sig == ShapeSignature && ShapeTexture) return;
			ShapeSignature = sig;
			BuildShapes(d, geos);
		}

		void UpdateFeet(double now, float dt) {
			if (!Player) return;
			NiNode* root = Player->GetNode();
			if (root != Root || now - BonesFoundAt > 5.0) {
				if (root != Root) { for (int f = 0; f < 2; f++) Feet[f] = FootState(); }
				Root = root;
				BonesFoundAt = now;
				if (!root || !FindBonesSafe(root)) { for (int f = 0; f < 2; f++) FootNode[f] = ToeNode[f] = nullptr; }
			}
			const float px = Player->pos.x, py = Player->pos.y, pz = Player->pos.z;
			if (!_finite(px) || !_finite(py) || !_finite(pz)) return;
			// teleports and worldspace changes
			TESWorldSpace* ws = Player->GetWorldSpace();
			const UInt32 key = ws ? (UInt32)(uintptr_t)ws : (Player->parentCell ? (UInt32)(uintptr_t)Player->parentCell : 0u);
			float moved = 0.0f;
			if (MoveSet) moved = sqrtf((px - MoveX) * (px - MoveX) + (py - MoveY) * (py - MoveY));
			if (key != WorldKey || moved > 400.0f) { WorldKey = key; ClearPrints(); }
			if (MoveSet && dt > 1e-4f) Speed += 0.2f * (moved / dt - Speed);
			MoveX = px; MoveY = py; MoveSet = true;

			float foot[2][3], toe[2][3], scale = 1.0f;
			const bool bones = FootNode[0] && FootNode[1] && ToeNode[0] && ToeNode[1] && ReadBonesSafe(foot, toe, scale);
			const float facing = FacingYaw(Player->rot.z);
			if (bones) {
				for (int f = 0; f < 2; f++) {
					FootState& s = Feet[f];
					// the foot's height: the lower of the ankle and the toe, each above where it rests
					const float h = (std::min)(foot[f][2] - pz - 6.0f * scale, toe[f][2] - pz - 1.2f * scale);
					s.low = (std::min)(s.low + 0.8f * dt, h);	// slow upward relax: slopes and stairs
					const float above = h - s.low;
					s.lastH = above;
					if (above > kLift) s.lifted = true;
					else if (s.lifted && above < kDown && now - s.lastPrint > kMinGap) {
						s.lifted = false;
						s.lastPrint = now;
						float fx = toe[f][0] - foot[f][0], fy = toe[f][1] - foot[f][1];
						const float len = sqrtf(fx * fx + fy * fy);
						const float yaw = len > 1.0f ? atan2f(fy, fx) : facing;
						Push(foot[f][0], foot[f][1], pz, yaw, f, scale, true, now);
						LastBoneEvent = now;
						Fallback = false;
						if (LogOn && EventsLogged < 400) {
							EventsLogged++;
							Logger::Log("UNOFFICIAL Footprints: %s foot down at %.0f %.0f %.0f, heading %.0f deg (facing %.0f, %s person, speed %.0f)",
								f ? "right" : "left", foot[f][0], foot[f][1], pz, yaw * 57.2958f, facing * 57.2958f,
								Player->IsDrawnThirdPerson() ? "third" : "first", Speed);
						}
					}
				}
			}
			// the stride fallback: moving and the legs have not stepped for a while (first person without a walking body, a skeleton
			// without these bones): a print each stride, the heading = the facing, the feet beside the path
			const bool moving = Speed > 25.0f && moved < 400.0f;
			if (moving && now - LastBoneEvent > 1.2) {
				if (!Fallback) {
					Fallback = true; StrideAccum = 0.0f;
					if (LogOn) Logger::Log("UNOFFICIAL Footprints: the feet do not step (%s, %s person): one print per stride, heading = facing",
						bones ? "bones found" : "no foot bones", Player->IsDrawnThirdPerson() ? "third" : "first");
				}
				StrideAccum += moved;
				const float stride = std::clamp(Speed * 0.36f, 30.0f, 100.0f) * 0.5f;	// one foot each half stride
				if (StrideAccum >= stride) {
					StrideAccum = 0.0f;
					const int f = StrideFoot; StrideFoot ^= 1;
					float x = px, y = py;
					if (bones && Player->IsDrawnThirdPerson()) { x = foot[f][0]; y = foot[f][1]; }	// (first person: the body's bones may not move)
					else {
						const float side = f == 0 ? 1.0f : -1.0f;	// left of the facing
						x += -sinf(facing) * 5.0f * side;	// left of the facing (cos, sin) is (-sin, cos)
						y += cosf(facing) * 5.0f * side;
					}
					Push(x, y, pz, facing, f, scale, false, now);
				}
			}
		}
	}

	float FacingYaw(float rotZ) {
		return 1.5707963f - rotZ;
	}

	bool Enabled() {
		return TheSettingManager && TheSettingManager->GetSettingI(kSection, "Enabled") != 0;
	}

	bool ShapesOn() {
		return Enabled() && TheSettingManager->GetSettingI(kSection, "Shape") != 0 && (ShapeValid[0] || ShapeValid[1]) && ShapeTexture;
	}

	bool SandOn() {
		return Enabled() && TheSettingManager->GetSettingI(kSection, "Sand") != 0;
	}

	void Update(IDirect3DDevice9* device) {
		const unsigned frame = TheFrameRateManager ? TheFrameRateManager->FrameNumber : 0;
		if (frame == LastFrame) return;
		LastFrame = frame;
		if (!Enabled() || !Player) { ShapeData.w = 0.0f; return; }
		LogOn = TheSettingManager->GetSettingI(kSection, "Log") != 0;
		const double now = TheFrameRateManager ? TheFrameRateManager->Time : 0.0;
		const float dt = (LastTime >= 0.0 && now > LastTime && now - LastTime < 0.5) ? (float)(now - LastTime) : 0.0f;
		LastTime = now;
		UpdateFeet(now, dt);
		if (TheSettingManager->GetSettingI(kSection, "Shape") != 0) UpdateShapes(device, Player->GetNode(), now);
		const bool shapes = TheSettingManager->GetSettingI(kSection, "Shape") != 0 && ShapeTexture;
		ShapeData.x = shapes && ShapeValid[0] ? 1.0f : 0.0f;
		ShapeData.y = shapes && ShapeValid[1] ? 1.0f : 0.0f;
		ShapeData.z = Span;
		ShapeData.w = 1.0f;
	}

	uint32_t Collect(uint32_t since, Event* out, int max, int& count) {
		count = 0;
		const uint32_t first = EventSeq > (uint32_t)kMaxEvents ? EventSeq - kMaxEvents + 1 : 1;
		for (uint32_t s = (std::max)(since + 1, first); s <= EventSeq && count < max; s++) {
			const Event& e = Events[(s - 1) % kMaxEvents];
			if (e.seq == s) out[count++] = e;
		}
		return EventSeq;
	}

	int SandPrints(const float* camPos, float (*pos)[4], float (*meta)[4], int max) {
		if (!SandOn()) return 0;
		const double now = TheFrameRateManager ? TheFrameRateManager->Time : 0.0;
		const float fade = std::clamp(TheSettingManager->GetSettingF(kSection, "SandFadeSeconds"), 5.0f, 3600.0f);
		const float strength = std::clamp(TheSettingManager->GetSettingF(kSection, "SandStrength"), 0.0f, 3.0f);
		int n = 0;
		for (int k = 0; k < SandCount && n < max; k++) {
			const SandPrint& s = Sand[(SandNext - 1 - k + kMaxSand * 2) % kMaxSand];
			const float age = (float)(now - s.born);
			const float life = 1.0f - Saturate(age / fade);
			if (life <= 0.0f) continue;
			pos[n][0] = s.x - camPos[0]; pos[n][1] = s.y - camPos[1]; pos[n][2] = s.z - camPos[2]; pos[n][3] = s.yaw;
			meta[n][0] = (float)s.foot; meta[n][1] = strength * life * life * (3.0f - 2.0f * life);
			meta[n][2] = s.scale; meta[n][3] = (ShapeValid[s.foot] && TheSettingManager->GetSettingI(kSection, "Shape") != 0) ? 1.0f : 0.0f;
			n++;
		}
		return n;
	}
}
