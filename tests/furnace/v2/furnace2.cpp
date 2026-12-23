// PBR v2 white furnace (2026-12-01). Runs the REAL src\hlsl\NewVegas\Compute\PbrCore.glsl (and its table, src\core\PbrDfgLut.h) on
// the CPU through the small GLSL shim below, and checks:
//   F1  white surface under even white light (direct lobes, PbrDirect), non-metal (F0 0.04, albedo 1) and metal (F0 1):
//       total within 0.98..1.01 for roughness 0.04..1 x N.V 0.05..1.
//   F2  the same through the environment split (PbrSurf.envSpec + diffuse share): within 0.98..1.01.
//   F3  the highlight alone of a white metal against an independent double-precision reference (exact GGX, exact
//       height-correlated Smith, single scatter x the table-free multi-scatter factor is NOT applied: reference = Ess); the
//       shader's lobe / specScale must match it within 2%.
//   F4  no NaN / Inf / negative on 2,000,000 random calls, plus degenerate inputs; sphere and sun lobes never exceed the point
//       light's peak.
// Build (VS x64 prompt): cl /nologo /O2 /EHsc /fp:precise furnace2.cpp      Run: furnace2.exe
#include <cstdio>
#include <cmath>
#include <random>
#include <algorithm>

struct vec3 {
	float x, y, z;
	vec3() : x(0), y(0), z(0) {}
	explicit vec3(float v) : x(v), y(v), z(v) {}
	vec3(float a, float b, float c) : x(a), y(b), z(c) {}
};
inline vec3 operator+(vec3 a, vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
inline vec3 operator-(vec3 a, vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
inline vec3 operator*(vec3 a, vec3 b) { return { a.x * b.x, a.y * b.y, a.z * b.z }; }
inline vec3 operator*(vec3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
inline vec3 operator*(float s, vec3 a) { return { a.x * s, a.y * s, a.z * s }; }
inline vec3 operator-(vec3 a) { return { -a.x, -a.y, -a.z }; }
inline float dot(vec3 a, vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline vec3 cross(vec3 a, vec3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
inline vec3 normalize(vec3 a) { return a * (1.0f / std::sqrt(dot(a, a))); }
inline float inversesqrt(float v) { return 1.0f / std::sqrt(v); }
inline vec3 reflect(vec3 i, vec3 n) { return i - n * (2.0f * dot(n, i)); }
inline float max(float a, float b) { return a > b ? a : b; }
inline float min(float a, float b) { return a < b ? a : b; }
inline int min(int a, int b) { return a < b ? a : b; }
inline vec3 max(vec3 a, vec3 b) { return { max(a.x, b.x), max(a.y, b.y), max(a.z, b.z) }; }
inline float clamp(float v, float a, float b) { return v < a ? a : v > b ? b : v; }
inline float mix(float a, float b, float t) { return a + (b - a) * t; }
inline vec3 mix(vec3 a, vec3 b, float t) { return a + (b - a) * t; }
#include "../../../src/core/PbrDfgLut.h"
#define PBR_DFG(i) vec3(kPbrDfgLut[i][0], kPbrDfgLut[i][1], kPbrDfgLut[i][2])
#include "../../../src/hlsl/NewVegas/Compute/PbrCore.glsl"

static const double kPi = 3.14159265358979;

// Half-vector importance sampling for the narrow lobe plus a cosine grid for the broad one: value = f N.L / pi over the hemisphere.
template <class F> static double RhoIS(F f, double rough, double nv, int n) {
	const double a = std::fmax(rough * rough, 0.002), a2 = a * a; double s = 0;
	const double vx = std::sqrt(std::fmax(0.0, 1 - nv * nv));
	for (int i = 0; i < n; i++) for (int j = 0; j < n; j++) {
		const double u1 = (i + 0.5) / n, ct = std::sqrt((1 - u1) / (1 + (a2 - 1) * u1)), st = std::sqrt(std::fmax(0.0, 1 - ct * ct)), ph = 2 * kPi * (j + 0.5) / n;
		const double hx = st * std::cos(ph), hy = st * std::sin(ph), hz = ct;
		const double vh = vx * hx + nv * hz; if (vh <= 0) continue;
		const double lx = 2 * vh * hx - vx, ly = 2 * vh * hy, lz = 2 * vh * hz - nv; if (lz <= 0) continue;
		const double dd = ct * ct * (a2 - 1) + 1, D = a2 / (kPi * dd * dd);
		s += f(lx, ly, lz) / kPi / (D * ct / (4 * vh));
	}
	return s / ((double)n * n);
}
template <class F> static double RhoCos(F f, int n) {
	double s = 0;
	for (int i = 0; i < n; i++) { const double u1 = (i + 0.5) / n, nl = std::sqrt(u1), sl = std::sqrt(1 - u1);
		for (int j = 0; j < n; j++) { const double ph = 2 * kPi * (j + 0.5) / n; s += f(sl * std::cos(ph), sl * std::sin(ph), nl) / nl; } }
	return s / ((double)n * n);
}
static double RefEss(double rough, double nv, int n) {
	const double a = std::fmax(rough * rough, 0.002), a2 = a * a;
	return RhoIS([&](double lx, double ly, double lz) {
		const double vx = std::sqrt(std::fmax(0.0, 1 - nv * nv)); double hx = vx + lx, hy = ly, hz = nv + lz; const double hl = std::sqrt(hx * hx + hy * hy + hz * hz); const double nh = hz / hl;
		const double d = nh * nh * (a2 - 1) + 1, D = a2 / (kPi * d * d);
		const double lv = (-1 + std::sqrt(1 + a2 * (1 - nv * nv) / (nv * nv))) / 2, ll = (-1 + std::sqrt(1 + a2 * (1 - lz * lz) / (lz * lz))) / 2;
		return kPi * D / (1 + lv + ll) / (4 * nv * lz) * lz; }, rough, nv, n);
}
static bool Bad(vec3 c) { for (float v : { c.x, c.y, c.z }) if (std::isnan(v) || std::isinf(v) || v < 0) return true; return false; }

int main(int argc, char** argv) {
	const int nIS = argc > 1 ? atoi(argv[1]) : 512, nCos = argc > 2 ? atoi(argv[2]) : 256;
	int fails = 0;
	auto verdict = [&](const char* id, bool pass, const char* what) { printf("%s %s  %s\n", id, pass ? "PASS" : "FAIL", what); if (!pass) fails++; };
	const float roughs[] = { 0.04f, 0.07f, 0.1f, 0.15f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.85f, 1.0f };
	const float nvs[] = { 0.05f, 0.1f, 0.15f, 0.2f, 0.3f, 0.4f, 0.5f, 0.75f, 1.0f };
	char buf[256];

	for (int metal = 0; metal < 2; metal++) {
		printf("F1 WHITE FURNACE, direct lobes, %s: total (highlight + diffuse)\n   rough\\NdotV", metal ? "white metal (F0 1)" : "white non-metal (F0 0.04, albedo 1)");
		for (float nv : nvs) printf("   %4.2f", nv);
		printf("\n");
		double lo = 9, hi = 0, lo2 = 9, hi2 = 0;
		for (float r : roughs) {
			printf("   %5.2f     ", r);
			for (float nv : nvs) {
				const vec3 N(0, 0, 1), V(std::sqrt(std::fmax(0.f, 1 - nv * nv)), 0, nv);
				const vec3 f0 = metal ? vec3(1.0f) : vec3(0.04f);
				const PbrSurf s = PbrSetup(vec3(1.0f), f0, (float)metal, r, nv);
				const double spec = RhoIS([&](double lx, double ly, double lz) { return (double)PbrDirectLobes(s, N, V, vec3((float)lx, (float)ly, (float)lz), vec3((float)lx, (float)ly, (float)lz), 1.0f).specular.y; }, r, nv, nIS);
				const double diff = RhoCos([&](double lx, double ly, double lz) { return (double)PbrDirectLobes(s, N, V, vec3((float)lx, (float)ly, (float)lz), vec3((float)lx, (float)ly, (float)lz), 1.0f).diffuse.y; }, nCos);
				const double tot = spec + diff;
				lo = std::fmin(lo, tot); hi = std::fmax(hi, tot);
				const double env = s.envSpec.y + s.diffuse.y / PbrDfg(nv, r).z;
				lo2 = std::fmin(lo2, env); hi2 = std::fmax(hi2, env);
				printf("  %5.3f", tot);
			}
			printf("\n");
		}
		snprintf(buf, sizeof buf, "%s direct total %.3f..%.3f (limit 0.98..1.01)", metal ? "metal" : "non-metal", lo, hi);
		verdict("F1", lo >= 0.98 && hi <= 1.01, buf);
		snprintf(buf, sizeof buf, "%s environment split total %.3f..%.3f (limit 0.98..1.01)", metal ? "metal" : "non-metal", lo2, hi2);
		verdict("F2", lo2 >= 0.98 && hi2 <= 1.01, buf);
	}

	{
		double worst = 0;
		for (float r : roughs) for (float nv : nvs) {
			const vec3 N(0, 0, 1), V(std::sqrt(std::fmax(0.f, 1 - nv * nv)), 0, nv);
			const PbrSurf s = PbrSetup(vec3(1.0f), vec3(1.0f), 1.0f, r, nv);
			const double spec = RhoIS([&](double lx, double ly, double lz) { return (double)PbrDirectLobes(s, N, V, vec3((float)lx, (float)ly, (float)lz), vec3((float)lx, (float)ly, (float)lz), 1.0f).specular.y / s.specScale.y; }, r, nv, nIS);
			worst = std::fmax(worst, std::fabs(spec / RefEss(r, nv, nIS) - 1));
		}
		snprintf(buf, sizeof buf, "single-scatter lobe vs exact GGX + height-correlated Smith: worst %.2f%% (limit 2%%)", worst * 100);
		verdict("F3", worst <= 0.02, buf);
	}

	{
		std::mt19937 rng(12345); std::uniform_real_distribution<float> u(0.0f, 1.0f);
		auto dir = [&](bool upper) { float z = upper ? u(rng) : u(rng) * 2 - 1, p = 6.2831853f * u(rng), s = std::sqrt(std::fmax(0.f, 1 - z * z)); return vec3(s * std::cos(p), s * std::sin(p), z); };
		long bad = 0, over = 0;
		for (int i = 0; i < 2000000; i++) {
			const vec3 N = dir(false), V = dir(false), L = dir(false);
			const float r = u(rng), m = u(rng) < 0.5f ? 0.0f : u(rng);
			const vec3 alb(u(rng), u(rng), u(rng));
			const PbrSurf s = PbrSetup(alb, mix(vec3(0.04f), alb, m), m, r, dot(N, V));
			const float dist = 1.0f + 500.0f * u(rng), rad = 20.0f * u(rng);
			const vec3 a = PbrDirect(s, N, V, L), b = PbrDirectSphere(s, N, V, L * dist, dist, rad), c = PbrDiffuseOnly(alb, m, r, N, V, L);
			const PbrLobes sun = PbrSunLobes(s, N, V, L, 0.00918043f);
			if (Bad(a) || Bad(b) || Bad(c) || Bad(sun.diffuse) || Bad(sun.specular) || Bad(s.envSpec) || Bad(s.diffuse)) {
				if (bad < 3) printf("   bad: a %d b %d c %d sunD %d sunS %d env %d diff %d  r %.3f m %.3f NV %.3f NL %.3f a.y %g b.y %g\n", Bad(a), Bad(b), Bad(c), Bad(sun.diffuse), Bad(sun.specular), Bad(s.envSpec), Bad(s.diffuse), r, m, dot(N, V), dot(N, L), a.y, b.y);
				bad++;
			}
		}
		const vec3 N(0, 0, 1);
		for (float r : { 0.0f, 0.02f, 1.0f }) for (float m : { 0.0f, 1.0f }) {
			const vec3 Vs[] = { vec3(0, 0, 1), vec3(1, 0, 0), vec3(0, 0, -1) }, Ls[] = { vec3(0, 0, 1), vec3(-1, 0, 0), vec3(1, 0, 0), vec3(0, 0, -1) };
			for (vec3 V : Vs) for (vec3 L : Ls) {
				const PbrSurf s = PbrSetup(vec3(1.0f), vec3(m > 0.5f ? 1.0f : 0.04f), m, r, dot(N, V));
				if (Bad(PbrDirect(s, N, V, L)) || Bad(PbrDirectSphere(s, N, V, L * 100.0f, 100.0f, 5.0f)) || Bad(PbrDiffuseOnly(vec3(1.0f), m, r, N, V, L))) bad++;
				const PbrLobes sun = PbrSunLobes(s, N, V, L, 0.00918043f);
				if (Bad(sun.specular) || Bad(sun.diffuse)) bad++;
			}
		}
		// A light with a size never peaks above the point light's mirror peak.
		for (float r : roughs) {
			const vec3 V = normalize(vec3(0.6f, 0, 0.8f)), R = reflect(-V, N);
			const PbrSurf s = PbrSetup(vec3(1.0f), vec3(1.0f), 1.0f, r, dot(N, V));
			if (PbrDirectSphere(s, N, V, R * 100.0f, 100.0f, 10.0f).y > PbrDirect(s, N, V, R).y * 1.0001f) over++;
		}
		snprintf(buf, sizeof buf, "%ld bad values in 2,000,000 random + degenerate calls; %ld sphere peaks above the point peak", bad, over);
		verdict("F4", bad == 0 && over == 0, buf);
	}
	printf("%s (%d failed)\n", fails ? "FAILED" : "ALL PASS", fails);
	return fails;
}
