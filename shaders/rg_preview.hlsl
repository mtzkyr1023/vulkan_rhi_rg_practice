// The graph viewer's resource preview: one imported render-graph texture,
// fullscreen, over everything but the UI. Colour targets show as-is with an
// exposure scale; depth shows as a contrast-raised grayscale, since raw
// perspective depth spends almost all of its range in the last few metres.

struct PreviewConstants
{
	// 0 = colour, 1 = depth.
	float mode;

	// Colour: multiplier. Depth: contrast exponent.
	float scale;

	float2 _pad;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] PreviewConstants preview;
#else
ConstantBuffer<PreviewConstants> preview : register(b0, space9);
#endif

Texture2D    sourceTexture : register(t0, space0);
SamplerState sourceSampler : register(s1, space0);

struct VSOutput
{
	float4 position : SV_POSITION;
	float2 uv       : TEXCOORD0;
};

VSOutput VSMain(uint vertexId : SV_VertexID)
{
	VSOutput output;
	output.uv = float2((vertexId << 1) & 2, vertexId & 2);
	output.position = float4(output.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);

	return output;
}

float4 PSMain(VSOutput input) : SV_TARGET0
{
	const float4 sample_ = sourceTexture.Sample(sourceSampler, input.uv);

	if (preview.mode > 0.5f)
	{
		const float depth = pow(saturate(sample_.r), max(preview.scale, 1.0f));

		return float4(depth.xxx, 1.0f);
	}

	return float4(sample_.rgb * preview.scale, 1.0f);
}
