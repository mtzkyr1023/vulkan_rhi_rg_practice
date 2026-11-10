#ifndef _MV_UTIL_BELT_PATH_H_
#define _MV_UTIL_BELT_PATH_H_

#include <algorithm>
#include <cmath>
#include <vector>

#include "util/math.h"
#include "util/types.h"

namespace mv
{
	namespace util
	{
		using namespace types;

		// A closed belt around a set of circles in a 2D profile plane -- the shape a
		// rubber band takes around pulleys. Shared by the game (fitting tracks
		// around road wheels at load) and the tank editor (previewing the same fit
		// live), so the two can never disagree about where the belt runs.
		//
		// Circles may have different radii: each is sampled densely and the belt is
		// the convex hull of every sample, which hugs arcs and external tangents
		// without any tangent algebra. The polyline is then resampled uniformly by
		// arc length, so a distance along the belt maps straight to an index.

		struct BeltCircle
		{
			f32 x = 0.0f;
			f32 y = 0.0f;
			f32 radius = 0.5f;
		};

		struct BeltSample
		{
			f32 x = 0.0f;
			f32 y = 0.0f;

			// Unit tangent, kept as a vector so interpolation never wraps an angle.
			f32 tx = 1.0f;
			f32 ty = 0.0f;
		};

		struct BeltPath
		{
			std::vector<BeltSample> samples;
			f32 length = 0.0f;

			bool valid() const { return samples.size() >= 3 && length > 0.0f; }
		};

		// sampleCount is the uniform resample resolution; the circles are polygonised
		// at ~15 degree steps before the hull.
		inline BeltPath buildBeltPath(const std::vector<BeltCircle>& circles, u32 sampleCount = 256)
		{
			BeltPath path;

			if (circles.size() < 2 || sampleCount < 8)
				return path;

			// --- every circle as points on its circumference ---------------------
			std::vector<math::Vec3> points;
			points.reserve(circles.size() * 24);

			for (const BeltCircle& circle : circles)
			{
				for (u32 i = 0; i < 24; i++)
				{
					const f32 angle = (f32)i / 24.0f * 6.2831853f;
					points.push_back({
						circle.x + std::cos(angle) * circle.radius,
						circle.y + std::sin(angle) * circle.radius,
						0.0f });
				}
			}

			// --- convex hull, counter-clockwise (x right, y up) ------------------
			std::sort(points.begin(), points.end(),
				[](const math::Vec3& a, const math::Vec3& b)
				{ return a.x != b.x ? a.x < b.x : a.y < b.y; });

			points.erase(std::unique(points.begin(), points.end(),
				[](const math::Vec3& a, const math::Vec3& b)
				{ return std::abs(a.x - b.x) + std::abs(a.y - b.y) < 1e-5f; }),
				points.end());

			if (points.size() < 3)
				return path;

			auto crossZ = [](const math::Vec3& o, const math::Vec3& a, const math::Vec3& b)
			{
				return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
			};

			std::vector<math::Vec3> hull;

			for (int pass = 0; pass < 2; pass++)
			{
				const size_t base = hull.size();

				for (size_t k = 0; k < points.size(); k++)
				{
					const math::Vec3& p = points[pass == 0 ? k : points.size() - 1 - k];

					while (hull.size() >= base + 2 &&
						crossZ(hull[hull.size() - 2], hull[hull.size() - 1], p) <= 1e-7f)
						hull.pop_back();

					hull.push_back(p);
				}

				hull.pop_back();
			}

			if (hull.size() < 3)
				return path;

			// --- uniform arc-length resample -------------------------------------
			std::vector<f32> cumulative(hull.size() + 1, 0.0f);

			for (size_t i = 0; i < hull.size(); i++)
			{
				const math::Vec3& a = hull[i];
				const math::Vec3& b = hull[(i + 1) % hull.size()];
				cumulative[i + 1] = cumulative[i] + std::sqrt(
					(b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y));
			}

			path.length = cumulative.back();

			if (path.length < 1e-3f)
				return path;

			path.samples.resize(sampleCount);

			for (u32 i = 0; i < sampleCount; i++)
			{
				const f32 target = path.length * (f32)i / (f32)sampleCount;

				size_t seg = 0;
				while (seg + 1 < hull.size() && cumulative[seg + 1] < target)
					seg++;

				const math::Vec3& a = hull[seg];
				const math::Vec3& b = hull[(seg + 1) % hull.size()];
				const f32 segLen = (std::max)(cumulative[seg + 1] - cumulative[seg], 1e-6f);
				const f32 t = (target - cumulative[seg]) / segLen;

				const f32 dx = b.x - a.x;
				const f32 dy = b.y - a.y;
				const f32 dLen = (std::max)(std::sqrt(dx * dx + dy * dy), 1e-6f);

				path.samples[i] = { a.x + dx * t, a.y + dy * t, dx / dLen, dy / dLen };
			}

			return path;
		}
	}
}

#endif
