// Stamps one belt segment into the track-mark field: a capsule from A to B, as
// wide as the belt, with the plate pattern pressed in along the direction of
// travel. The engine hands one segment per side per frame -- the chain of them
// is the continuous rut the tank leaves behind, arcs under a skid turn included.

#include "track_common.hlsli"

// Must match StampGpuConstants in track_marks.cpp.
struct TrackStampConstants
{
	float ax; float az;
	float bx; float bz;

	// Metres to the mark's soft edge, and the pressed-in strength at its middle.
	float halfWidth;
	float intensity;

	// Belt metres already travelled at A, and the link pitch: together they keep
	// the plate pattern phase-continuous from one segment to the next.
	float distanceAtA;
	float treadPitch;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] TrackStampConstants stamp;
#else
ConstantBuffer<TrackStampConstants> stamp : register(b0, space9);
#endif

RWStructuredBuffer<float> field : register(u0, space0);

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
	// The dispatch covers the segment's bounding square plus the width; thread
	// (0,0) sits at its minimum corner. Same shape as the ripple inject.
	const float2 a = float2(stamp.ax, stamp.az);
	const float2 b = float2(stamp.bx, stamp.bz);

	const float2 lo = min(a, b) - (stamp.halfWidth + kTrackCell).xx;
	const int2 baseCell = (int2)floor(lo / kTrackCell);

	const int2 cell = baseCell + int2(id.xy);
	const float2 world = ((float2)cell + 0.5f.xx) * kTrackCell;

	// Distance to the segment, and the belt-metres coordinate along it.
	const float2 ab = b - a;
	const float abLen2 = max(dot(ab, ab), 1e-6f);
	const float t = saturate(dot(world - a, ab) / abLen2);
	const float2 closest = a + ab * t;

	const float d = length(world - closest);

	if (d >= stamp.halfWidth)
		return;

	// Full strength over the middle of the belt, soft over the outer quarter.
	const float across = smoothstep(stamp.halfWidth, stamp.halfWidth * 0.72f, d);

	// The plate pattern: pressed-in bars one pitch apart, lighter grooves at the
	// plate boundaries. Phase carried in belt metres so it never slides. A pitch
	// of zero means no pattern at all -- a shell's scorch, not a belt's rut.
	float pattern = 1.0f;

	if (stamp.treadPitch > 0.0f)
	{
		const float along = stamp.distanceAtA + t * sqrt(abLen2);
		const float p = frac(along / stamp.treadPitch);

		pattern = 0.55f + 0.45f * smoothstep(0.04f, 0.14f, min(p, 1.0f - p));
	}

	const float pressed = stamp.intensity * across * pattern;

	const uint index = mvTrackIndex(cell);

	field[index] = max(field[index], pressed);
}
