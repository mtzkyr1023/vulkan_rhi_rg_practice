#ifndef _MV_TRACK_COMMON_HLSLI_
#define _MV_TRACK_COMMON_HLSLI_

// The track-mark imprint field: how much a tank's belt has pressed this patch of
// ground, on a world-anchored torus exactly like the water's ripple field. A mark
// is written at frac(world / extent) and sampled back at the same place, so there
// is no moving window to manage and nothing to scroll when the tank drives. The
// price is that the field repeats every extent; every reader fades the marks out
// by camera distance well inside half a repeat, so the ghost can never be seen.

// Must match TrackMarks::kResolution / kExtent in track_marks.h. Power-of-two
// resolution so the torus wrap is a mask.
static const uint kTrackResolution = 2048;
static const float kTrackExtent = 192.0f;
static const float kTrackCell = kTrackExtent / (float)kTrackResolution;

// Readers fade the marks between these camera distances. The far edge sits well
// inside half the extent, which is what makes the torus repeat invisible.
static const float kTrackFadeNear = 55.0f;
static const float kTrackFadeFar = 80.0f;

uint mvTrackIndex(int2 cell)
{
	// Two's-complement & keeps a negative coordinate wrapping the right way.
	const int mask = (int)(kTrackResolution - 1);

	return (uint)(cell.y & mask) * kTrackResolution + (uint)(cell.x & mask);
}

// Bilinear over cell centres, matching the stamp's world mapping of
// world = (cell + 0.5) * kTrackCell.
float mvTrackSample(StructuredBuffer<float> field, float2 world)
{
	const float2 g = world / kTrackCell - 0.5f;
	const int2 i0 = (int2)floor(g);
	const float2 t = g - (float2)i0;

	const float v00 = field[mvTrackIndex(i0)];
	const float v10 = field[mvTrackIndex(i0 + int2(1, 0))];
	const float v01 = field[mvTrackIndex(i0 + int2(0, 1))];
	const float v11 = field[mvTrackIndex(i0 + int2(1, 1))];

	return lerp(lerp(v00, v10, t.x), lerp(v01, v11, t.x), t.y);
}

#endif
