// Refreshes a slice of the irradiance probe grid: one thread per probe, a fixed
// fibonacci fan of rays per probe, each ray marched against the terrain heightfield
// the grass and the particles already read.
//
// A ray that escapes samples the environment cube -- the sky, clouds included. A ray
// that lands on the terrain returns what that patch of ground reflects: a two-line
// material heuristic (sand low, grass high, rock steep) lit by the sun where a second
// march says the sun is visible, plus a coarse sky ambient. That second-hand sunlight
// is the bounce: a probe over a sunny meadow goes green, and everything shaded by it
// follows.
//
// The fan is deliberately fixed rather than jittered: probes refresh in place with no
// history buffer, and a stable estimate that is slightly banded beats one that
// shimmers every refresh cycle.

#include "gi_common.hlsli"

// Must match GiUpdateGpuConstants in probe_grid.cpp.
struct GiUpdateConstants
{
	float3 anchor;
	uint firstProbe;

	float3 lightDirection;
	float waterLevel;

	float3 lightColor;
	float fieldWorldSize;

	float fieldHeightScale;
	uint fieldResolution;
	uint probesPerFrame;
	float _pad;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] GiUpdateConstants giu;
#else
ConstantBuffer<GiUpdateConstants> giu : register(b0, space9);
#endif

StructuredBuffer<float> groundHeights : register(t0, space0);
TextureCube<float4> sky : register(t1, space0);
SamplerState linearClamp : register(s2, space0);
RWStructuredBuffer<float4> probes : register(u3, space0);

static const float PI = 3.14159265359f;

static const uint kRays = 64;
static const uint kMarchSteps = 40;
static const float kMarchRange = 45.0f;

// The heightfield, with the same texel-centre bilinear convention the particle sim
// and the CPU sampler use.
float groundAt(float2 world)
{
	const float resolution = (float)giu.fieldResolution;

	const float2 uv = saturate(world / giu.fieldWorldSize + 0.5f);
	const float2 texel = uv * resolution - 0.5f;

	const float2 base = floor(texel);
	const float2 f = texel - base;

	const int2 c0 = clamp((int2)base, int2(0, 0), int2((int)resolution - 1, (int)resolution - 1));
	const int2 c1 = clamp((int2)base + int2(1, 1), int2(0, 0), int2((int)resolution - 1, (int)resolution - 1));

	const float h00 = groundHeights[c0.y * (int)resolution + c0.x];
	const float h10 = groundHeights[c0.y * (int)resolution + c1.x];
	const float h01 = groundHeights[c1.y * (int)resolution + c0.x];
	const float h11 = groundHeights[c1.y * (int)resolution + c1.x];

	return lerp(lerp(h00, h10, f.x), lerp(h01, h11, f.x), f.y) * giu.fieldHeightScale;
}

float3 groundNormal(float2 world)
{
	const float d = giu.fieldWorldSize / (float)giu.fieldResolution;

	const float hL = groundAt(world - float2(d, 0.0f));
	const float hR = groundAt(world + float2(d, 0.0f));
	const float hD = groundAt(world - float2(0.0f, d));
	const float hU = groundAt(world + float2(0.0f, d));

	return normalize(float3(hL - hR, 2.0f * d, hD - hU));
}

// Whether the sun reaches a point, by marching the heightfield towards it. Coarse on
// purpose: this shadows metres of bounce light, not pixels.
float sunVisibility(float3 position)
{
	const float3 toSun = -normalize(giu.lightDirection);

	if (toSun.y <= 0.02f)
		return 0.0f;

	[unroll]
	for (uint i = 0; i < 12; i++)
	{
		const float t = 1.5f + (float)i * 2.5f;
		const float3 p = position + toSun * t;

		if (p.y < groundAt(p.xz))
			return 0.0f;
	}

	return 1.0f;
}

// The terrain's material bands, re-judged from height and slope alone: close enough
// for light that has already bounced once.
float3 groundAlbedo(float worldY, float normalY)
{
	if (normalY < 0.55f)
		return float3(0.30f, 0.28f, 0.26f);

	if (worldY < giu.waterLevel + 1.5f)
		return float3(0.55f, 0.50f, 0.38f);

	return float3(0.12f, 0.20f, 0.07f);
}

[numthreads(64, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= giu.probesPerFrame)
		return;

	const uint slot = (giu.firstProbe + id.x) % kGiProbeCount;

	const int3 cell = mvGiCellOfSlot(slot);
	const float3 origin = mvGiNearestWorld(cell, giu.anchor);

	// A probe buried in the hill describes nothing a surface can see: mark it
	// invalid so the trilinear blend above ground never pulls from the dark.
	if (origin.y < groundAt(origin.xz) - 0.5f)
	{
		probes[slot * 4 + 0] = 0.0f.xxxx;
		probes[slot * 4 + 1] = 0.0f.xxxx;
		probes[slot * 4 + 2] = 0.0f.xxxx;
		probes[slot * 4 + 3] = 0.0f.xxxx;

		return;
	}

	float3 sh0 = 0.0f.xxx;
	float3 sh1x = 0.0f.xxx;
	float3 sh1y = 0.0f.xxx;
	float3 sh1z = 0.0f.xxx;

	for (uint ray = 0; ray < kRays; ray++)
	{
		// Fibonacci sphere: as even as a fixed fan gets.
		const float u = ((float)ray + 0.5f) / (float)kRays;
		const float dirY = 1.0f - 2.0f * u;
		const float radius = sqrt(saturate(1.0f - dirY * dirY));
		const float phi = (float)ray * 2.3999632f;

		const float3 dir = float3(cos(phi) * radius, dirY, sin(phi) * radius);

		// March the heightfield. Quadratic spacing: fine where a wall would be
		// close, coarse out where a miss is likely anyway.
		float3 radiance = 0.0f.xxx;
		bool hit = false;

		for (uint step = 0; step < kMarchSteps; step++)
		{
			const float linear01 = ((float)step + 0.5f) / (float)kMarchSteps;
			const float t = 0.4f + linear01 * linear01 * kMarchRange;

			const float3 p = origin + dir * t;

			// Above every possible hill and still climbing: it is sky.
			if (dir.y > 0.0f && p.y > giu.fieldHeightScale)
				break;

			if (p.y < groundAt(p.xz))
			{
				const float3 n = groundNormal(p.xz);
				const float3 albedo = groundAlbedo(p.y, n.y);

				const float ndl = saturate(dot(n, -normalize(giu.lightDirection)));
				const float3 direct = giu.lightColor * ndl * sunVisibility(p + n * 0.5f);

				// Sky irradiance stand-in: one filtered cube tap along the normal.
				const float3 skyAmbient = sky.SampleLevel(linearClamp, n, 4.0f).rgb;

				radiance = albedo * (direct / PI + skyAmbient);
				hit = true;

				break;
			}
		}

		if (!hit)
			radiance = sky.SampleLevel(linearClamp, dir, 1.0f).rgb;

		// Project onto the first two SH bands.
		sh0 += radiance * 0.282095f;
		sh1x += radiance * 0.488603f * dir.x;
		sh1y += radiance * 0.488603f * dir.y;
		sh1z += radiance * 0.488603f * dir.z;
	}

	// Monte-Carlo weight for a uniform sphere: 4 pi over the ray count.
	const float scale = 4.0f * PI / (float)kRays;

	probes[slot * 4 + 0] = float4(sh0 * scale, 1.0f);
	probes[slot * 4 + 1] = float4(sh1x * scale, 0.0f);
	probes[slot * 4 + 2] = float4(sh1y * scale, 0.0f);
	probes[slot * 4 + 3] = float4(sh1z * scale, 0.0f);
}
