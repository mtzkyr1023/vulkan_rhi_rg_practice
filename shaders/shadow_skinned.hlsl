// Skinned shadow pass: the fox's silhouette into the cascade atlas. The same
// palette deformation as skinned_prop.hlsl, then the cascade projection instead
// of the camera's -- an animated thing whose shadow does not run with it gives
// the game away instantly.

#define MV_CUSTOM_PUSH_CONSTANTS
#include "common.hlsli"

// Must match SkinnedShadowGpuConstants in skinned_prop_renderer.cpp.
struct SkinnedShadowConstants
{
	row_major float4x4 model;

	uint materialIndex;
	uint cascadeIndex;
	float2 _pad;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] SkinnedShadowConstants prop;
#else
ConstantBuffer<SkinnedShadowConstants> prop : register(b0, space9);
#endif

// Joint matrices as rows: joint j owns elements [j*4, j*4+4).
StructuredBuffer<float4> paletteRows : register(t0, space2);

struct VSInput
{
	float3 position : POSITION;
	float3 normal   : NORMAL;
	float2 uv       : TEXCOORD0;
	float4 joints   : JOINTS0;
	float4 weights  : WEIGHTS0;
};

struct VSOutput
{
	float4 position : SV_POSITION;
};

float4x4 jointMatrix(uint joint)
{
	return float4x4(
		paletteRows[joint * 4 + 0],
		paletteRows[joint * 4 + 1],
		paletteRows[joint * 4 + 2],
		paletteRows[joint * 4 + 3]);
}

VSOutput VSMain(VSInput input)
{
	const float4x4 skin =
		jointMatrix((uint)input.joints.x) * input.weights.x +
		jointMatrix((uint)input.joints.y) * input.weights.y +
		jointMatrix((uint)input.joints.z) * input.weights.z +
		jointMatrix((uint)input.joints.w) * input.weights.w;

	const float4 skinned = mul(float4(input.position, 1.0f), skin);
	const float4 world = mul(skinned, prop.model);

	VSOutput output;
	output.position = mul(world, cascadeViewProj[prop.cascadeIndex]);

	return output;
}

// The fox is opaque; depth alone is the output.
void PSMain(VSOutput input)
{
}
