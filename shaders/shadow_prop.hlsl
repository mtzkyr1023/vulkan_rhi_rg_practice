// Prop shadow pass: the cascade depth write for anything drawn with a model
// matrix -- placed props, the tanks, every scattered tree and rock. The scene's
// own shadow_depth.hlsl bakes its transforms into the vertices; this is the same
// depth-only idea with the prop pass's one extra matrix.

#define MV_CUSTOM_PUSH_CONSTANTS
#include "common.hlsli"

// Must match PropShadowGpuConstants in prop_renderer.cpp.
struct PropShadowConstants
{
	row_major float4x4 model;

	uint materialIndex;
	uint cascadeIndex;
	float2 _pad;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] PropShadowConstants prop;
#else
ConstantBuffer<PropShadowConstants> prop : register(b0, space9);
#endif

struct VSInput
{
	float3 position : POSITION;
	float3 normal   : NORMAL;
	float2 uv       : TEXCOORD0;
};

struct VSOutput
{
	float4 position : SV_POSITION;
	float2 uv       : TEXCOORD0;
};

VSOutput VSMain(VSInput input)
{
	VSOutput output;

	const float4 world = mul(float4(input.position, 1.0f), prop.model);
	output.position = mul(world, cascadeViewProj[prop.cascadeIndex]);
	output.uv = input.uv;

	return output;
}

// Depth is the entire output; the shader exists so a masked material (tree
// leaves) can reject a fragment before the write.
void PSMain(VSOutput input)
{
	GpuMaterial material = materials[prop.materialIndex];

	if (material.alphaCutoff > 0.0f)
	{
		float alpha = textures[NonUniformResourceIndex(material.baseColorTexture)]
			.Sample(samplers[material.samplerIndex], input.uv).a * material.baseColorFactor.a;

		clip(alpha - material.alphaCutoff);
	}
}
