// Spawns one burst: each thread claims a slot from the ring cursor and writes a
// freshly randomised particle over whatever corpse (or elder) lived there.

#include "particle_common.hlsli"

// Must match ParticleEmitGpuConstants in particle_system.cpp.
struct EmitConstants
{
	float3 position;
	uint count;

	float3 direction;
	float spread;

	float speed;
	float speedVariance;
	float life;
	float lifeVariance;

	float size;
	float gravityScale;
	uint color;
	uint seed;

	// Radiance multiplier: the chain is HDR, and dust lit like paper reads wrong.
	float intensity;

	// Bindless sprite texture; the invalid index means the procedural dot.
	uint texture;

	// How much the probe/sky ambient modulates the colour: 1 for dust and spray
	// that live in the world's light, 0 for muzzle flash and tracers that ARE
	// light.
	float lit;

	// Seconds of motion a velocity-stretched quad spans; 0 is a round billboard.
	float trail;

	// The sin-field wobble: force in m/s^2 and field cycles per metre.
	float turbulence;
	float turbulenceFrequency;
	float2 _pad;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] EmitConstants emitc;
#else
ConstantBuffer<EmitConstants> emitc : register(b0, space9);
#endif

RWStructuredBuffer<float4> particles : register(u0, space0);
RWStructuredBuffer<uint> cursor : register(u1, space0);
RWStructuredBuffer<float4> trailHistory : register(u3, space0);

// Must match ParticleSystem::kMaxParticles / kTrailPoints.
static const uint kMaxParticles = 65536;
static const uint kTrailPoints = 8;

[numthreads(64, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= emitc.count)
		return;

	uint slotBase;
	InterlockedAdd(cursor[0], 1, slotBase);

	const uint slot = slotBase % kMaxParticles;

	uint rng = mvParticleHash(emitc.seed ^ (id.x * 747796405u));

	// A random point in the unit sphere blended towards the burst direction:
	// spread 0 is a jet, spread 1 an even puff.
	const float3 scatter = float3(
		mvParticleRand(rng) * 2.0f - 1.0f,
		mvParticleRand(rng) * 2.0f - 1.0f,
		mvParticleRand(rng) * 2.0f - 1.0f);

	const float3 direction = normalize(
		emitc.direction * (1.0f - emitc.spread) + scatter * emitc.spread + 1e-5f);

	const float speed = emitc.speed + (mvParticleRand(rng) * 2.0f - 1.0f) * emitc.speedVariance;
	const float life = max(emitc.life + (mvParticleRand(rng) * 2.0f - 1.0f) * emitc.lifeVariance, 0.05f);

	particles[slot * 4 + 0] = float4(emitc.position + scatter * 0.15f, life);
	particles[slot * 4 + 1] = float4(direction * speed, life);
	particles[slot * 4 + 2] = float4(asfloat(emitc.color), emitc.size, emitc.gravityScale, emitc.intensity);
	// The two turbulence numbers share one float as a half pair; the record has
	// no room for a fifth row and neither needs more than half precision.
	const uint turbulencePacked =
		f32tof16(emitc.turbulence) | (f32tof16(emitc.turbulenceFrequency) << 16);

	particles[slot * 4 + 3] = float4(
		asfloat(emitc.texture), emitc.lit, emitc.trail, asfloat(turbulencePacked));

	// The trail history starts collapsed onto the spawn point, or the ribbon
	// would draw through wherever this slot's previous owner died.
	if (emitc.trail > 0.0f)
	{
		const float3 spawn = emitc.position + scatter * 0.15f;

		for (uint entry = 0; entry < kTrailPoints; entry++)
			trailHistory[slot * kTrailPoints + entry] = float4(spawn, 0.0f);
	}
}
