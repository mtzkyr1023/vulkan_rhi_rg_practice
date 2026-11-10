// Debug view of the GI probe grid: one small lit ball per probe.
//
// Each instance is a camera-facing quad shaded as a sphere, coloured by ITS OWN
// probe's L1 irradiance evaluated along the fake sphere normal -- so the balls
// show exactly what shading would receive there: the sky's colour in the open,
// grass-green bounce near the ground, dark under an overhang. Buried probes
// (validity zero) collapse to nothing rather than drawing black spheres inside
// the terrain.
//
// The probe buffer arrives through the scene set (t7, space0) exactly as it does
// for shading, and the positions are the same torus reconstruction the updater
// uses, so what this pass draws IS the live window, cell for cell.

#define MV_CUSTOM_PUSH_CONSTANTS
#include "common.hlsli"

// Must match ProbeDebugGpuConstants in probe_grid.cpp.
struct ProbeDebugConstants
{
	float3 cameraRight;
	float  radius;

	float3 cameraUp;
	float  _probeDebugPad;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] ProbeDebugConstants debug;
#else
ConstantBuffer<ProbeDebugConstants> debug : register(b0, space9);
#endif

struct ProbeDebugVSOutput
{
	float4 position : SV_POSITION;
	float2 corner   : TEXCOORD0;

	nointerpolation float3 worldCenter : TEXCOORD1;
	nointerpolation uint   slot        : TEXCOORD2;
};

ProbeDebugVSOutput VSMain(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID)
{
	ProbeDebugVSOutput output;

	const uint slot = instanceId;

	const float validity = giProbes[slot * 4 + 0].w;

	// Two triangles of a quad in [-1, 1].
	const uint corners[6] = { 0, 1, 2, 2, 1, 3 };
	const uint c = corners[vertexId];

	const float2 corner = float2(
		(c & 1u) ? 1.0f : -1.0f,
		(c & 2u) ? 1.0f : -1.0f);

	// The copy of this slot's lattice cell nearest the camera: what the slot
	// means this frame, same formula as the updater.
	const float3 world = mvGiNearestWorld(mvGiCellOfSlot(slot), cameraPosition);

	const float3 offset =
		(debug.cameraRight * corner.x + debug.cameraUp * corner.y) * debug.radius;

	output.corner = corner;
	output.worldCenter = world;
	output.slot = slot;

	// A buried probe emits a degenerate quad and disappears.
	output.position = (validity > 0.0f)
		? mul(float4(world + offset, 1.0f), viewProj)
		: float4(0.0f, 0.0f, 0.0f, 0.0f);

	return output;
}

float4 PSMain(ProbeDebugVSOutput input) : SV_TARGET
{
	const float r2 = dot(input.corner, input.corner);

	if (r2 > 1.0f)
		discard;

	// A sphere's normal faked onto the billboard: the quad plane's two axes plus
	// the towards-camera bulge.
	const float3 toCamera = normalize(cameraPosition - input.worldCenter);

	const float3 n = normalize(
		debug.cameraRight * input.corner.x +
		debug.cameraUp * input.corner.y +
		toCamera * sqrt(saturate(1.0f - r2)));

	// This one probe's own L1 irradiance along that normal -- no trilinear, no
	// neighbours: the ball shows the raw stored answer.
	const float3 sh0 = giProbes[input.slot * 4 + 0].rgb;
	const float3 sh1x = giProbes[input.slot * 4 + 1].rgb;
	const float3 sh1y = giProbes[input.slot * 4 + 2].rgb;
	const float3 sh1z = giProbes[input.slot * 4 + 3].rgb;

	const float3 irradiance = max(
		0.886227f * sh0 + 1.023328f * (sh1x * n.x + sh1y * n.y + sh1z * n.z),
		0.0f.xxx);

	return float4(irradiance, 1.0f);
}
