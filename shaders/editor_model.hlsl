// Tank editor: the loaded model flat-lit with a per-primitive tint, so each
// part's assigned role reads as a colour and the selection as a highlight.
// Standalone on purpose -- the editor has no scene set, no bindless, no
// shadows; one push-constant block is its entire binding surface.

struct EditorConstants
{
	// The model-space-to-clip matrix, any extra model transform premultiplied
	// on the CPU (the pivot marker rides the same shader that way).
	row_major float4x4 viewProj;

	float4 tint;
	float4 lightDirection; // xyz, normalised
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] EditorConstants editor;
#else
ConstantBuffer<EditorConstants> editor : register(b0, space9);
#endif

struct VSInput
{
	float3 position : POSITION;
	float3 normal   : NORMAL;
};

struct VSOutput
{
	float4 position : SV_POSITION;
	float3 normal   : NORMAL;
};

VSOutput VSMain(VSInput input)
{
	VSOutput output;
	output.position = mul(float4(input.position, 1.0f), editor.viewProj);
	output.normal = input.normal;
	return output;
}

float4 PSMain(VSOutput input) : SV_Target
{
	const float3 n = normalize(input.normal);

	const float ndl = saturate(dot(n, -editor.lightDirection.xyz));
	const float shade = 0.35f + 0.65f * ndl;

	return float4(editor.tint.rgb * shade, 1.0f);
}
