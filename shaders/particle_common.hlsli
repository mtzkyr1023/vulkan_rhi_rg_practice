// Shared bits of the particle system's shaders: the pool layout and the hash.
//
// A particle is three float4 rows in one structured buffer:
//   row 0: xyz position, w life (seconds remaining; dead at <= 0)
//   row 1: xyz velocity, w max life (for the fade)
//   row 2: x colour (RGBA8 bitcast), y size, z gravity scale, w unused
//
// Slots are claimed from a monotonically climbing atomic cursor modulo the pool
// size: the oldest particle is simply overwritten, which for effects measured in
// fractions of a second is indistinguishable from bookkeeping and costs none.

#ifndef _MV_PARTICLE_COMMON_HLSLI_
#define _MV_PARTICLE_COMMON_HLSLI_

uint mvParticleHash(uint x)
{
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;

	return x;
}

float mvParticleRand(inout uint state)
{
	state = mvParticleHash(state);

	return (float)(state & 0xFFFFFFu) / 16777215.0f;
}

#endif
