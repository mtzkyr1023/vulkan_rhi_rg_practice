// Adds one splash into the ripple field: a cosine bump over the footprint,
// added to the current buffer only. Height without matching history is
// velocity, so the bump immediately starts collapsing into an outward ring --
// which is exactly what a splash is.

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
	// The dispatch covers the bounding square of the footprint; thread (0,0)
	// sits at its minimum corner.
	const float2 center = float2(ripple.centerX, ripple.centerZ);
	const int2 baseCell = (int2)floor((center - ripple.radius.xx) / kRippleCell);

	const int2 cell = baseCell + int2(id.xy);
	const float2 world = ((float2)cell + 0.5f.xx) * kRippleCell;

	const float distance = length(world - center);

	if (distance >= ripple.radius)
		return;

	// Zero-sloped at the centre and the rim, so the ring it collapses into is
	// round rather than ringing off a hard edge.
	const float profile = cos(distance / ripple.radius * 1.5707963f);
	const float bump = ripple.strength * profile * profile;

	const uint index = mvRippleIndex(cell);

	if (ripple.flip != 0)
		bufferB[index] += bump;
	else
		bufferA[index] += bump;
}
