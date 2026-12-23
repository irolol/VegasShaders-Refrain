#pragma once
// UNOFFICIAL 2026-12-16: Pure C++17 math & mouse sensitivity auto-calibrator for NVIDIA Reflex 2 Frame Warp (NGX feature 15).
// No D3D9/Win32 headers so VegasShaders.dll and offline unit tests (audit_stability_tests.cpp) share the exact same math.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace FrameWarpMath {

	struct Mat4 {
		float m[4][4]; // D3DX row-major, row-vector convention: v' = v * M
	};

	inline Mat4 Identity() {
		Mat4 r = {};
		r.m[0][0] = r.m[1][1] = r.m[2][2] = r.m[3][3] = 1.0f;
		return r;
	}

	inline Mat4 Mul(const Mat4& a, const Mat4& b) {
		Mat4 r = {};
		for (int i = 0; i < 4; ++i) {
			for (int j = 0; j < 4; ++j) {
				float s = 0.0f;
				for (int k = 0; k < 4; ++k) s += a.m[i][k] * b.m[k][j];
				r.m[i][j] = s;
			}
		}
		return r;
	}

	inline Mat4 Transpose3x3(const Mat4& a) {
		Mat4 r = Identity();
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				r.m[i][j] = a.m[j][i];
		return r;
	}

	// Right-handed Rodrigues rotation in row-vector convention: v' = v * R.
	// Verified against live NGX Latewarp Vulkan hardware:
	//   axis = (0, 1, 0), angle = +0.05 rad -> (0,0,1)*R = (+sin, 0, cos) -> shifts world LEFT (-27 px @ 1080p, FOV 90)
	//   matching a camera turning RIGHT by +0.05 rad.
	inline Mat4 RotAxisRowVec(float ax, float ay, float az, float rad) {
		const float len = std::sqrt(ax * ax + ay * ay + az * az);
		if (!(len > 1.0e-5f) || !std::isfinite(rad)) return Identity();
		const float ux = ax / len, uy = ay / len, uz = az / len;
		const float c = std::cos(rad), s = std::sin(rad), t = 1.0f - c;
		// Standard column-vector Rodrigues R_col(u, -rad) transposed for row-vector v' = v * R
		// gives v' = v*c + (u x v)*s + u*(u.v)*(1-c)  [check u=(0,1,0), v=(0,0,1): u x v = (1,0,0) -> (+s, 0, c)!]
		Mat4 r = Identity();
		r.m[0][0] = t * ux * ux + c;
		r.m[0][1] = t * ux * uy + s * uz;
		r.m[0][2] = t * ux * uz - s * uy;

		r.m[1][0] = t * uy * ux - s * uz;
		r.m[1][1] = t * uy * uy + c;
		r.m[1][2] = t * uy * uz + s * ux;

		r.m[2][0] = t * uz * ux + s * uy;
		r.m[2][1] = t * uz * uy - s * ux;
		r.m[2][2] = t * uz * uz + c;
		return r;
	}

	// Builds 128-byte Latewarp.MatrixBuffer pair (M, invM) for a pure camera turn (dYawRad right, dPitchRad up).
	//   fx, fy: horizontal/vertical projection scale from projMatrix._11, projMatrix._22 (> 0)
	//   camRightZ, camUpZ, camForwardZ: world Z-up (0,0,1) expressed in camera view space (InvView._13, _23, _33)
	//   dYawRad:   positive = camera turned right (world shifts left on screen)
	//   dPitchRad: positive = camera tilted up (world shifts down on screen)
	//   maxAngleRad: angular clamp (default 0.12 rad ~= 6.9 deg)
	// Returns false if inputs are invalid or turn is effectively zero.
	inline bool BuildWarpMatrices(
		float fx, float fy,
		float camRightZ, float camUpZ, float camForwardZ,
		float dYawRad, float dPitchRad, float maxAngleRad,
		float outM[16], float outInvM[16]
	) {
		if (!outM || !outInvM) return false;
		if (!std::isfinite(fx) || !std::isfinite(fy) || fx < 0.05f || fy < 0.05f) return false;
		if (!std::isfinite(dYawRad) || !std::isfinite(dPitchRad) || !std::isfinite(maxAngleRad)) return false;

		const float mag = std::sqrt(dYawRad * dYawRad + dPitchRad * dPitchRad);
		if (mag < 1.0e-5f) return false;

		const float cap = std::clamp(maxAngleRad, 0.01f, 0.35f);
		if (mag > cap) {
			const float scale = cap / mag;
			dYawRad *= scale;
			dPitchRad *= scale;
		}

		// World Z-up expressed in view space so turning horizontally while looking steeply up/down introduces zero horizon roll.
		float ux = camRightZ, uy = camUpZ, uz = camForwardZ;
		const float uLen = std::sqrt(ux * ux + uy * uy + uz * uz);
		if (!std::isfinite(uLen) || uLen < 1.0e-4f) {
			ux = 0.0f; uy = 1.0f; uz = 0.0f;
		} else {
			ux /= uLen; uy /= uLen; uz /= uLen;
		}

		// Pitch (+dPitchRad = look UP -> center ray (0,0,1) samples old +Y: RotAxisRowVec(1,0,0, -dPitchRad) maps (0,0,1) -> (0, +sin(dPitch), cos(dPitch)))
		const Mat4 rPitch = RotAxisRowVec(1.0f, 0.0f, 0.0f, -dPitchRad);
		const Mat4 rYaw   = RotAxisRowVec(ux, uy, uz, dYawRad);
		// New-view ray -> Old-view ray: first undo pitch, then undo world-Z yaw.
		const Mat4 rNewToOld = Mul(rPitch, rYaw);
		const Mat4 rOldToNew = Transpose3x3(rNewToOld);

		// Standard LH D3D/Vulkan perspective matching Latewarp's flat 0.5f Depth (DepthInverted = 0).
		const float zn = 0.1f, zf = 1000.0f;
		const float a = zf / (zf - zn);
		const float b = (-zn * zf) / (zf - zn);
		Mat4 P = {};
		P.m[0][0] = fx;
		P.m[1][1] = fy;
		P.m[2][2] = a;
		P.m[2][3] = 1.0f;
		P.m[3][2] = b;

		Mat4 invP = {};
		invP.m[0][0] = 1.0f / fx;
		invP.m[1][1] = 1.0f / fy;
		invP.m[2][3] = 1.0f / b;
		invP.m[3][2] = 1.0f;
		invP.m[3][3] = -a / b;

		const Mat4 M    = Mul(Mul(invP, rNewToOld), P);
		const Mat4 invM = Mul(Mul(invP, rOldToNew), P);
		for (int i = 0; i < 4; ++i) {
			for (int j = 0; j < 4; ++j) {
				if (!std::isfinite(M.m[i][j]) || !std::isfinite(invM.m[i][j])) return false;
			}
		}
		std::memcpy(outM, M.m, 64);
		std::memcpy(outInvM, invM.m, 64);
		return true;
	}

	// Measures signed camera turn (dYawRad right, dPitchRad up) between two unit camera forward vectors in Z-up world space.
	// Gamebryo world: +Z up; right-handed yaw about +Z increases clockwise from top when turning right ->
	// dYawRight = atan2(prevFwd.x * curFwd.y - prevFwd.y * curFwd.x, prevFwd.x * curFwd.x + prevFwd.y * curFwd.y) with sign matched to camRight!
	// Using dot(curFwd, prevRight) and dot(curFwd, prevUp) is completely coordinate-handedness-independent!
	inline void MeasureCameraTurn(
		const float prevRight[3], const float prevUp[3], const float prevFwd[3],
		const float curFwd[3],
		float& outDYawRight, float& outDPitchUp
	) {
		const float prevPitch = std::asin(std::clamp(prevFwd[2], -1.0f, 1.0f));
		const float curPitch  = std::asin(std::clamp(curFwd[2], -1.0f, 1.0f));
		outDPitchUp = curPitch - prevPitch;

		// Project previous & current forward onto XY horizontal plane for pure world-Z yaw, signed by prevRight.
		const float pxy = std::sqrt(prevFwd[0] * prevFwd[0] + prevFwd[1] * prevFwd[1]);
		const float cxy = std::sqrt(curFwd[0] * curFwd[0] + curFwd[1] * curFwd[1]);
		if (pxy > 0.15f && cxy > 0.15f) {
			const float pfX = prevFwd[0] / pxy, pfY = prevFwd[1] / pxy;
			const float cfX = curFwd[0] / cxy,  cfY = curFwd[1] / cxy;
			const float rxy = std::sqrt(prevRight[0] * prevRight[0] + prevRight[1] * prevRight[1]);
			const float prX = rxy > 1e-4f ? prevRight[0] / rxy : 1.0f;
			const float prY = rxy > 1e-4f ? prevRight[1] / rxy : 0.0f;
			const float sinY = cfX * prX + cfY * prY;
			const float cosY = cfX * pfX + cfY * pfY;
			outDYawRight = std::atan2(sinY, cosY);
		} else {
			// Near-zenith fallback: use direct right-axis projection
			const float sinY = curFwd[0] * prevRight[0] + curFwd[1] * prevRight[1] + curFwd[2] * prevRight[2];
			const float cosY = curFwd[0] * prevFwd[0] + curFwd[1] * prevFwd[1] + curFwd[2] * prevFwd[2];
			outDYawRight = std::atan2(sinY, cosY);
		}
		(void)prevUp;
	}

	// Auto-calibrating radians-per-mouse-count estimator + camera-control freeze detector (README Trap #9).
	struct MouseCalibrator {
		float radPerCountX = 0.0f;
		float radPerCountY = 0.0f;
		uint32_t samplesX = 0;
		uint32_t samplesY = 0;
		bool cameraDriven = false;
		uint32_t frozenFrames = 0;

		void Reset() {
			radPerCountX = 0.0f;
			radPerCountY = 0.0f;
			samplesX = 0;
			samplesY = 0;
			cameraDriven = false;
			frozenFrames = 0;
		}

		void OnCutOrMenu() {
			cameraDriven = false;
			frozenFrames = 0;
		}

		// Feed frame N's consumed hardware counts (lX, lY from DirectInput) and measured camera turn (dYawRight, dPitchUp).
		// atPitchClamp: true when camera is near straight-up/straight-down pitch limit so vertical mouse motion doesn't trip freeze.
		void Observe(int64_t consumedDX, int64_t consumedDY, float actualDYawRight, float actualDPitchUp, bool allow, bool atPitchClamp = false) {
			if (!allow) {
				OnCutOrMenu();
				return;
			}
			const int64_t absX = consumedDX < 0 ? -consumedDX : consumedDX;
			const int64_t absY = consumedDY < 0 ? -consumedDY : consumedDY;
			// Ignore huge camera teleports (> 0.6 rad in one frame)
			if (std::fabs(actualDYawRight) > 0.6f || std::fabs(actualDPitchUp) > 0.6f) {
				OnCutOrMenu();
				return;
			}

			// Detect when the mouse moved meaningfully but the camera did NOT follow (dialogue, cutscene, killcam, menu lock).
			const bool xMoved = absX >= 4;
			const bool yMoved = absY >= 4;
			const bool xZero  = std::fabs(actualDYawRight) < 1.5e-4f;
			const bool yZero  = std::fabs(actualDPitchUp) < 1.5e-4f;
			if ((xMoved && xZero) || (yMoved && yZero && !xMoved && !atPitchClamp)) {
				frozenFrames++;
				cameraDriven = false;
				return;
			}

			bool updated = false;
			if (absX >= 2 && std::fabs(actualDYawRight) > 1.5e-4f) {
				const float sample = actualDYawRight / (float)consumedDX;
				if (std::isfinite(sample) && std::fabs(sample) >= 5.0e-5f && std::fabs(sample) <= 0.05f) {
					if (samplesX == 0) {
						radPerCountX = sample;
					} else {
						const float alpha = samplesX < 8 ? 0.25f : 0.10f;
						radPerCountX = radPerCountX * (1.0f - alpha) + sample * alpha;
					}
					samplesX++;
					updated = true;
				}
			}
			if (absY >= 2 && std::fabs(actualDPitchUp) > 1.5e-4f) {
				const float sample = actualDPitchUp / (float)consumedDY;
				if (std::isfinite(sample) && std::fabs(sample) >= 5.0e-5f && std::fabs(sample) <= 0.05f) {
					if (samplesY == 0) {
						radPerCountY = sample;
					} else {
						const float alpha = samplesY < 8 ? 0.25f : 0.10f;
						radPerCountY = radPerCountY * (1.0f - alpha) + sample * alpha;
					}
					samplesY++;
					updated = true;
				}
			}
			if (updated) {
				frozenFrames = 0;
				cameraDriven = true;
			}
		}

		bool PredictTurn(int64_t lateDX, int64_t lateDY, float& outDYawRight, float& outDPitchUp) const {
			if (!cameraDriven || samplesX == 0) return false;
			if (lateDX == 0 && lateDY == 0) return false;
			outDYawRight = (float)lateDX * radPerCountX;
			outDPitchUp  = (samplesY > 0) ? ((float)lateDY * radPerCountY) : 0.0f;
			if (!std::isfinite(outDYawRight) || !std::isfinite(outDPitchUp)) return false;
			return (std::fabs(outDYawRight) + std::fabs(outDPitchUp)) >= 1.0e-5f;
		}
	};

} // namespace FrameWarpMath
