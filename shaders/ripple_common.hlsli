#ifndef _MV_RIPPLE_COMMON_HLSLI_
#define _MV_RIPPLE_COMMON_HLSLI_

// The interactive ripple field: a wave-equation heightfield on a world-anchored
// torus. Anchoring the grid to the world through a wrap means there is no moving
// window to manage and nothing to scroll when the player walks -- a ripple is
// written at frac(world / extent) and sampled back at the same place. The price
// is that the field repeats every extent; the water pass hides that by fading
// the ripple normals out well inside one repeat, and the damping has killed any
// ripple long before its ghost could matter anyway.

// Must match WaterSurface::kRippleResolution / kRippleExtent in water_surface.h.
// The resolution is a power of two so the torus wrap is a mask.
static const uint kRippleResolution = 256;
static const float kRippleExtent = 48.0f;
static const float kRippleCell = kRippleExtent / (float)kRippleResolution;

// Must match RippleGpuConstants in water_surface.cpp.
struct RippleConstants
{
	// The splash, for the inject pass: world XZ, metres of radius, metres of lift.
	float centerX;
	float centerZ;
	float radius;
	float strength;

	// Which buffer holds the current heights; the other holds the previous step
	// and receives the next one.
	uint flip;

	// Per-step decay, and c^2 in cell/step units -- at most 0.5 or the scheme
	// explodes.
	float damping;
	float waveSpeed2;
	float _pad;
};

uint mvRippleIndex(int2 cell)
{
	// Two's-complement & keeps a negative coordinate wrapping the right way.
	const int mask = (int)(kRippleResolution - 1);

	return (uint)(cell.y & mask) * kRippleResolution + (uint)(cell.x & mask);
}

#endif
