// Portable test. No game, SDK, NVIDIA libraries or device needed.
#define FRAMEWARP_MATH_ONLY
#include "../src/FrameWarp.h"
#include "../src/FrameWarpProjection.h"

#include <cassert>
#include <cstdio>
#include <limits>

using namespace FrameWarp;

namespace
{
	void Store(const Mat3& m, float* dst)
	{
		constexpr int index[]{ 0, 1, 3 };
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j) dst[4 * index[j] + index[i]] = static_cast<float>(m.m[i][j]);
		dst[10] = 1;
	}

	double Map(double u, const Border& band, int axis, bool inverse)
	{
		const auto i = u < 0.5 ? axis : axis + 2;
		const double dist = u < 0.5 ? u : 1.0 - u;
		const double r = std::max(0.0, band.width[i] - dist);
		const double k = (inverse ? -1. : 1.) * band.curvature[i];
		return u + (u < 0.5 ? 1.0 : -1.0) * k * r * r / (1.0 + k * r);
	}

	Mat3 Camera(double sx, double aspect, double elevation)
	{
		const double c = std::cos(elevation), s = std::sin(elevation);
		return { { { 0., -sx, 0. }, { -s * sx * aspect, 0., c * sx * aspect }, { c, 0., s } } };
	}

	void Test(double sx, double aspect, double elevation, double yaw, double pitch)
	{
		const Mat3 clip = Camera(sx, aspect, elevation);
		Mat3 h, turn, inv;
		assert(FitTurn(clip, yaw, pitch, h, turn));
		assert(Invert(h, inv));
		float pair[32]{};
		Store(h, pair);
		Store(inv, pair + 16);
		Projection map;
		assert(MakeProjection(pair, 2560, static_cast<unsigned>(2560 / aspect), false, 0.1f, map));
		for (int iy = -6; iy <= 6; ++iy) {
			for (int ix = -6; ix <= 6; ++ix) {
				const auto dot = [&](int i) { return (h.m[i][0] * ix + h.m[i][1] * iy) / 6.0 + h.m[i][2]; };
				for (int axis = 0; axis < 2; ++axis) {
					const double q = 0.5 + (axis ? -0.5 : 0.5) * dot(axis) / dot(2);
					const double src = Map(q, map.border, axis, false);
					assert(src >= -1e-6 && src <= 1.0 + 1e-6);
					assert(Map(q + 1e-5, map.border, axis, false) > src);
					assert(std::abs(Map(src, map.border, axis, true) - q) < 1e-6);
					if (!ix && !iy) assert(src == q);
				}
			}
		}
	}
}

int main()
{
	unsigned cases = 0;
	for (double sx : { 0.45, 0.64, 1.0, 1.32, 3.0, 8.0, 20.0 })
		for (double aspect : { 1.25, 1.6, 16.0 / 9.0, 21.0 / 9.0, 32.0 / 9.0 })
			for (double elevation : { -1.38, -0.40, 0.0, 0.26, 1.38 })
				for (double yaw : { -0.12, -0.013, 0.0, 0.013, 0.12 })
					for (double pitch : { -0.12, -0.005, 0.0, 0.005, 0.12 }) {
						Test(sx, aspect, elevation, yaw, pitch);
						++cases;
					}
	// Preserve the full 0.12-radian horizontal turn at a wide gameplay FOV.
	const Mat3 clip = Camera(0.64, 1.60, 0.26);
	Mat3 h, turn, unbounded;
	assert(FitTurn(clip, -0.12, 0, h, turn) && Homography(clip, -0.12, 0, unbounded));
	assert(h.m[0][2] == unbounded.m[0][2]);
	float bad[32]{};
	Projection active;
	assert(!MakeProjection(bad, 2560, 1600, false, 0.1f, active));
	bad[15] = 1;
	bad[0] = std::numeric_limits<float>::quiet_NaN();
	assert(!MakeProjection(bad, 2560, 1600, false, 0.1f, active));
	active.active = true;
	GuideHistory history{ active, 5, 10, 1706, 1066 };
	assert(history.Previous(6, 11, 1706, 1066).active);
	assert(!history.Previous(7, 11, 1706, 1066).active);
	assert(!history.Previous(6, 14, 1706, 1066).active);
	assert(!history.Previous(6, 11, 1505, 941).active);
	std::printf("Passed %u camera cases and history checks.\n", cases);
}
