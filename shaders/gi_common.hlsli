#ifndef _MV_GI_COMMON_HLSLI_
#define _MV_GI_COMMON_HLSLI_

// The irradiance probe grid: GI stage two.
//
// A lattice of L1 spherical-harmonic probes on a world-anchored torus -- the same
// trick the water ripples use, one dimension up. A probe slot never moves; which
// patch of world it describes is decided by the updater, which always computes the
// copy of the slot's lattice cell nearest the camera. Shading fades the probes out
// well inside half a period, where slot contents are guaranteed to be the region
// around the camera, and falls back to the global sky SH beyond.
//
// Each probe stores four float4 rows: [L0.rgb | validity], then the three L1 bands.
// Validity is zero for probes buried under the terrain, so a slope shaded just
// above the ground never interpolates from the darkness inside it.

// Must match ProbeGrid in probe_grid.h. X and Z counts are powers of two so the
// torus wrap is a mask; Y is too, for the same reason.
static const uint kGiProbesX = 32;
static const uint kGiProbesY = 8;
static const uint kGiProbesZ = 32;
static const float kGiSpacing = 4.0f;

static const uint kGiProbeCount = kGiProbesX * kGiProbesY * kGiProbesZ;

uint mvGiSlot(int3 cell)
{
	const uint x = (uint)(cell.x & (int)(kGiProbesX - 1));
	const uint y = (uint)(cell.y & (int)(kGiProbesY - 1));
	const uint z = (uint)(cell.z & (int)(kGiProbesZ - 1));

	return (y * kGiProbesZ + z) * kGiProbesX + x;
}

int3 mvGiCellOfSlot(uint slot)
{
	const uint x = slot % kGiProbesX;
	const uint z = (slot / kGiProbesX) % kGiProbesZ;
	const uint y = slot / (kGiProbesX * kGiProbesZ);

	return int3((int)x, (int)y, (int)z);
}

// The world position of the copy of this lattice cell nearest the anchor: what a
// slot means this frame, given where the camera is.
float3 mvGiNearestWorld(int3 cell, float3 anchor)
{
	const float3 extent = float3(
		kGiProbesX * kGiSpacing, kGiProbesY * kGiSpacing, kGiProbesZ * kGiSpacing);

	const float3 base = (float3)cell * kGiSpacing;

	return base + extent * round((anchor - base) / extent);
}

#endif
