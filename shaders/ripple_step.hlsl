// One fixed step of the damped wave equation over the ripple torus.
//
// Classic ping-pong: the buffer flip points at holds the current heights, the
// other one holds the previous step, and the next step is written over the
// previous in place -- the same thread reads and overwrites the same cell, so
// no third buffer is needed. The CPU flips after each dispatch.

#include "ripple_common.hlsli"

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] RippleConstants ripple;
#else
ConstantBuffer<RippleConstants> ripple : register(b0, space9);
#endif

RWStructuredBuffer<float> bufferA : register(u0, space0);
RWStructuredBuffer<float> bufferB : register(u1, space0);

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= kRippleResolution || id.y >= kRippleResolution)
		return;

	const int2 cell = int2(id.xy);
	const uint index = mvRippleIndex(cell);

	const uint iL = mvRippleIndex(cell + int2(-1, 0));
	const uint iR = mvRippleIndex(cell + int2(1, 0));
	const uint iD = mvRippleIndex(cell + int2(0, -1));
	const uint iU = mvRippleIndex(cell + int2(0, 1));

	float current;
	float previous;
	float laplacian;

	if (ripple.flip != 0)
	{
		current = bufferB[index];
		previous = bufferA[index];
		laplacian = bufferB[iL] + bufferB[iR] + bufferB[iD] + bufferB[iU] - current * 4.0f;
	}
	else
	{
		current = bufferA[index];
		previous = bufferB[index];
		laplacian = bufferA[iL] + bufferA[iR] + bufferA[iD] + bufferA[iU] - current * 4.0f;
	}

	// Verlet: the velocity lives implicitly in (current - previous), which is
	// why an impulse added to only the current buffer starts a wave.
	float next = current * 2.0f - previous + laplacian * ripple.waveSpeed2;
	next *= ripple.damping;

	if (ripple.flip != 0)
		bufferA[index] = next;
	else
		bufferB[index] = next;
}
