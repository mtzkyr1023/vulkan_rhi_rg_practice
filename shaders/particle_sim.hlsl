// One step of every particle in the pool: gravity, drag, the clock, and a
// bounce off the terrain heightfield -- the same normalised height buffer the
// grass plants its blades from. Dead slots cost a compare.

#include "particle_common.hlsli"

// Must match ParticleSimGpuConstants in particle_system.cpp.
struct SimConstants
{
	float deltaSeconds;
	float gravity;
	uint maxParticles;
	float drag;

	float worldSize;
	float heightScale;
	uint fieldResolution;
	float restitution;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] SimConstants simc;
#else
ConstantBuffer<SimConstants> simc : register(b0, space9);
#endif

RWStructuredBuffer<float4> particles : register(u0, space0);
RWStructuredBuffer<uint> cursor : register(u1, space0);
StructuredBuffer<float> groundHeights : register(t2, space0);
RWStructuredBuffer<float4> trailHistory : register(u3, space0);

// Must match ParticleSystem::kTrailPoints.
static const uint kTrailPoints = 8;

float groundAt(float2 world)
{
	// The CPU sampler's texel-centre convention, bilinear.
	const float resolution = (float)simc.fieldResolution;

	const float2 uv = saturate(world / simc.worldSize + 0.5f);
	const float2 texel = uv * resolution - 0.5f;

	const float2 base = floor(texel);
	const float2 f = texel - base;

	const int2 c0 = clamp((int2)base, int2(0, 0), int2((int)resolution - 1, (int)resolution - 1));
	const int2 c1 = clamp((int2)base + int2(1, 1), int2(0, 0), int2((int)resolution - 1, (int)resolution - 1));

	const float h00 = groundHeights[c0.y * (int)resolution + c0.x];
	const float h10 = groundHeights[c0.y * (int)resolution + c1.x];
	const float h01 = groundHeights[c1.y * (int)resolution + c0.x];
	const float h11 = groundHeights[c1.y * (int)resolution + c1.x];

	return lerp(lerp(h00, h10, f.x), lerp(h01, h11, f.x), f.y) * simc.heightScale;
}

[numthreads(64, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= simc.maxParticles)
		return;

	float4 positionLife = particles[id.x * 4 + 0];

	if (positionLife.w <= 0.0f)
		return;

	float4 velocityMax = particles[id.x * 4 + 1];
	const float4 look = particles[id.x * 4 + 2];
	const float4 extra = particles[id.x * 4 + 3];

	velocityMax.y -= simc.gravity * look.z * simc.deltaSeconds;
	velocityMax.xyz *= exp(-simc.drag * simc.deltaSeconds);

	// The wobble: a stationary sin field sampled at the particle's position,
	// drifting with its age and de-phased per slot, so a cloud of dust swirls
	// as a crowd of individuals rather than sloshing in lockstep. Cheap on
	// purpose -- three sines stand in for curl noise well enough at dust scale.
	const uint turbulencePacked = asuint(extra.w);
	const float turbulence = f16tof32(turbulencePacked & 0xFFFFu);

	if (turbulence > 0.0f)
	{
		const float frequency = f16tof32(turbulencePacked >> 16);

		const float3 p = positionLife.xyz * frequency;
		const float age = velocityMax.w - positionLife.w;
		const float phase = age * 2.9f + (float)(id.x & 63u) * 0.37f;

		const float3 force = float3(
			sin(p.y * 1.7f + p.z * 1.3f + phase),
			sin(p.z * 1.9f + p.x * 1.1f + phase * 0.83f) * 0.6f,
			cos(p.x * 1.5f + p.y * 1.2f + phase * 1.19f));

		velocityMax.xyz += force * turbulence * simc.deltaSeconds;
	}

	positionLife.xyz += velocityMax.xyz * simc.deltaSeconds;
	positionLife.w -= simc.deltaSeconds;

	// The bounce: debris that falls through the ground reads as a rendering bug;
	// debris that skitters reads as debris. Tiny rebounds settle to rest so a
	// settled chip lies still instead of jittering.
	if (simc.fieldResolution > 0)
	{
		const float floorY = groundAt(positionLife.xz) + look.y * 0.5f;

		if (positionLife.y < floorY)
		{
			positionLife.y = floorY;

			if (velocityMax.y < 0.0f)
			{
				velocityMax.y = -velocityMax.y * simc.restitution;
				velocityMax.x *= 0.7f;
				velocityMax.z *= 0.7f;

				if (velocityMax.y < 0.4f)
					velocityMax.y = 0.0f;
			}
		}
	}

	particles[id.x * 4 + 0] = positionLife;
	particles[id.x * 4 + 1] = velocityMax;

	// The trail history: entry 0 always carries the current position (its w is
	// the sample clock), and every trail/(N-1) seconds the whole register
	// shifts one place towards the tail. Time-based rather than per-frame, so
	// the ribbon spans the same seconds of motion at any framerate.
	const float trail = extra.z;

	if (trail > 0.0f)
	{
		const uint base = id.x * kTrailPoints;

		float accumulator = trailHistory[base].w + simc.deltaSeconds;
		const float interval = trail / (float)(kTrailPoints - 1);

		if (accumulator >= interval)
		{
			for (uint entry = kTrailPoints - 1; entry > 0; entry--)
				trailHistory[base + entry] = float4(trailHistory[base + entry - 1].xyz, 0.0f);

			accumulator = 0.0f;
		}

		trailHistory[base] = float4(positionLife.xyz, accumulator);
	}
}
