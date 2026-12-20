#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

// A late turn can expose part of the screen for which the game never drew a sample.
// Fit each side separately in *source* UV. Leave the centre, including the aiming
// ray, untouched. Keep the inverse so a motion vector can end in the preceding view.
namespace FrameWarp
{
	struct Border
	{
		std::array<float, 4> width{};  // left, top, right, bottom
		std::array<float, 4> curvature{};
	};

	struct Projection
	{
		using Matrix = std::array<float, 16>;
		static constexpr Matrix identity{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
		Matrix toRender = identity;
		Matrix toDisplay = identity;
		Border border;
		float nearest = 0;
		bool active = false;
		bool orbit = false;
	};

	// NVIDIA takes row vectors and two row-major matrices. With the eye stationary
	// its depth is 0.5. With a moving eye use the far field for the outside border.
	// For positive w the extrema of each projected coordinate are at the corners.
	inline bool MakeProjection(const float* a_pair, std::uint32_t a_width, std::uint32_t a_height,
		bool a_orbit, float a_nearest, Projection& a_result)
	{
		if (!a_pair || !a_width || !a_height || !std::isfinite(a_nearest)) return false;
		Projection map;
		for (unsigned i = 0; i < 32; ++i)
			if (!std::isfinite(a_pair[i])) return false;
		std::copy_n(a_pair, 16, map.toRender.begin());
		std::copy_n(a_pair + 16, 16, map.toDisplay.begin());
		map.orbit = a_orbit;
		map.nearest = a_orbit ? 0.0f : std::clamp(a_nearest, 0.0f, 1.0f);
		const auto& m = map.toRender;
		const float z = a_orbit ? 1.0f : 0.5f;
		std::array<float, 4> extra{};
		for (float y : { -1.0f, 1.0f }) {
			for (float x : { -1.0f, 1.0f }) {
				const auto axis = [&](int j) { return x * m[j] + y * m[4 + j] + z * m[8 + j] + m[12 + j]; };
				const float w = axis(3);
				if (!(w > 1e-5f)) return false;
				const float u = 0.5f + 0.5f * axis(0) / w;
				const float v = 0.5f - 0.5f * axis(1) / w;
				if (!std::isfinite(u) || !std::isfinite(v)) return false;
				extra[0] = std::max(extra[0], -u);
				extra[1] = std::max(extra[1], -v);
				extra[2] = std::max(extra[2], u - 1.0f);
				extra[3] = std::max(extra[3], v - 1.0f);
			}
		}
		for (unsigned i = 0; i < 4; ++i) {
			const float d = extra[i];
			// The edge of the valid region is dithered over roughly 32 pixels
			// per 2160 pixels of output width. Include that band for small turns.
			const float aspect = (i & 1) ? static_cast<float>(a_width) / a_height : 1.0f;
			const float w = std::min(0.30f, 0.045f * aspect + 1.45f * d);
			map.border.width[i] = w;
			// Distance r into the band maps to r/(1+k*r). At r=0 its
			// derivative is 1, at r=w+d it lands on w, and it never folds.
			map.border.curvature[i] = d / (w * (w + d));
		}
		map.active = true;
		a_result = map;
		return true;
	}

	struct GuideHistory
	{
		Projection last;
		std::uint32_t serial = 0, token = 0, width = 0, height = 0;

		Projection Previous(std::uint32_t a_serial, std::uint32_t a_token, std::uint32_t a_width, std::uint32_t a_height) const
		{
			if (last.active && serial + 1u == a_serial && token + 1u == a_token && width == a_width && height == a_height)
				return last;
			return {};
		}
	};
}
