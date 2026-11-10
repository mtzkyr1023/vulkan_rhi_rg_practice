// Rescales the height buffer so it spans exactly [0, 1].
//
// Separate from the pass that produced it because the extremes are not known until every
// texel has been evaluated, and a dispatch is the only barrier available between the two.

#define MV_CUSTOM_PUSH_CONSTANTS
#include "common.hlsli"
#include "terrain.hlsli"

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] TerrainConstants terrain;
#else
ConstantBuffer<TerrainConstants> terrain : register(b0, space9);
#endif

RWStructuredBuffer<float> heights : register(u0, space0);
StructuredBuffer<uint>    range   : register(t1, space0);

// The coast modulation's lattice noise: duplicated verbatim from
// applyEdgeFalloff in terrain.cpp -- both build paths must sink the same
// shoreline.
float mvCoastHash(uint x, uint y, uint seed)
{
	uint h = x * 374761393u + y * 668265263u + seed * 2246822519u;
	h = (h ^ (h >> 13)) * 1274126177u;
	h ^= (h >> 16);

	return float(h & 0xFFFFu) / 65535.0f;
}

float mvCoastValueNoise(float x, float y, uint seed)
{
	const float fx = floor(x);
	const float fy = floor(y);

	const uint ix = uint(int(fx));
	const uint iy = uint(int(fy));

	float tx = x - fx;
	float ty = y - fy;

	tx = tx * tx * (3.0f - 2.0f * tx);
	ty = ty * ty * (3.0f - 2.0f * ty);

	const float top = lerp(mvCoastHash(ix, iy, seed), mvCoastHash(ix + 1u, iy, seed), tx);
	const float bottom = lerp(mvCoastHash(ix, iy + 1u, seed), mvCoastHash(ix + 1u, iy + 1u, seed), tx);

	return lerp(top, bottom, ty);
}

float mvCoastNoise(float u, float v, uint seed)
{
	return 0.65f * mvCoastValueNoise(u * 3.0f, v * 3.0f, seed)
		+ 0.35f * mvCoastValueNoise(u * 6.0f, v * 6.0f, seed + 1u);
}

[numthreads(64, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
	const uint count = terrain.fieldSize * terrain.fieldSize;

	if (id.x >= count)
		return;

	const float lowest = mvDecodeHeight(range[0]);
	const float highest = mvDecodeHeight(~range[1]);

	const float span = highest - lowest;

	// A constant field has no range to stretch; flattening it to the middle is the only
	// answer that does not divide by zero.
	float height = (span > 1e-6f) ? saturate((heights[id.x] - lowest) / span) : 0.5f;

	// The island mask, after the range is settled so edgeDepth means the same
	// normalised height it does on the CPU path: land sinks under the sea
	// before any map border can show itself as a cliff. The shape mirrors
	// applyEdgeFalloff in terrain.cpp verbatim: a rounded-square superellipse
	// distance (no corner creases), a quintic ease (no slope kinks at either
	// end of the fade), and a target that keeps descending to the rim (no
	// bright underwater plateau printing through the water).
	if (terrain.edgeFalloffStart < 0.99f)
	{
		const float u = (float(id.x % terrain.fieldSize) + 0.5f) / float(terrain.fieldSize);
		const float v = (float(id.x / terrain.fieldSize) + 0.5f) / float(terrain.fieldSize);

		const float px = abs(u * 2.0f - 1.0f);
		const float py = abs(v * 2.0f - 1.0f);
		const float px3 = px * px * px;
		const float py3 = py * py * py;
		const float border = pow(px3 * px3 + py3 * py3, 1.0f / 6.0f);

		const float wobble =
			(mvCoastNoise(u, v, terrain.noise.seed ^ 0x9e3779b9u) - 0.5f) * 2.0f * terrain.edgeCoastNoise;
		const float start = clamp(terrain.edgeFalloffStart + wobble, 0.05f, 0.98f);

		float t = saturate((border - start) / (0.995f - start));
		t = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);

		const float target = lerp(terrain.edgeDepth, 0.0f, t);

		height = lerp(height, target, t);
	}

	heights[id.x] = height;
}
