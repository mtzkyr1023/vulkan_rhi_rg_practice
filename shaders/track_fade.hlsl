// Fades the whole track-mark field: ruts heal over a couple of minutes. Run at
// intervals rather than every frame -- the decay factor carries the elapsed
// time, so the cadence is invisible. The floor snaps tiny residues to zero so a
// long-abandoned field really is empty rather than full of epsilon-deep dirt.

#include "track_common.hlsli"

// Must match FadeGpuConstants in track_marks.cpp.
struct TrackFadeConstants
{
	float decay;
	float3 _pad;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] TrackFadeConstants fade;
#else
ConstantBuffer<TrackFadeConstants> fade : register(b0, space9);
#endif

RWStructuredBuffer<float> field : register(u0, space0);

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= kTrackResolution.xx))
		return;

	const uint index = id.y * kTrackResolution + id.x;

	float value = field[index] * fade.decay;

	if (value < 0.004f)
		value = 0.0f;

	field[index] = value;
}
