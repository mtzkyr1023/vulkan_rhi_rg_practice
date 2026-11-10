// The terrain editor's one pipeline: the terrain mesh lit by a fixed sun and
// coloured by its own baked base-colour map (through the bindless set the bake
// registered it into), with the brush ring painted in the pixel shader -- no
// debug line renderer, the ground itself highlights where the brush will land.
//
// The same shader draws the water reference plane: flat > 0.5 switches to a
// plain tinted output, and the editor binds a blended pipeline for it.
//
// The bindless set sits at set 0 here (the editor has no scene set), so the
// registers are the game's space1 bindings renumbered into space0.

struct TerrainEditorConstants
{
	row_major float4x4 viewProj;

	float3 cameraPosition;
	float flatColor;

	float3 lightDirection;
	float brushRadius;

	float3 brushCenter;
	uint textureIndex;

	float4 tint;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] TerrainEditorConstants editor;
#else
ConstantBuffer<TerrainEditorConstants> editor : register(b0, space9);
#endif

Texture2D textures[] : register(t1, space0);
SamplerState samplers[4] : register(s2, space0);

#define MV_SAMPLER_LINEAR_CLAMP 1

struct VSOutput
{
	float4 position : SV_POSITION;
	float3 worldPosition : TEXCOORD0;
	float3 normal : TEXCOORD1;
	float2 uv : TEXCOORD2;
};

VSOutput VSMain(
	float3 position : POSITION,
	float3 normal : NORMAL,
	float2 uv : TEXCOORD)
{
	VSOutput output;

	// The terrain mesh is authored in world coordinates already.
	output.position = mul(float4(position, 1.0f), editor.viewProj);
	output.worldPosition = position;
	output.normal = normal;
	output.uv = uv;

	return output;
}

float4 PSMain(VSOutput input) : SV_TARGET
{
	float3 color;
	float alpha;

	if (editor.flatColor > 0.5f)
	{
		color = editor.tint.rgb;
		alpha = editor.tint.a;
	}
	else
	{
		const float3 base = textures[editor.textureIndex].Sample(
			samplers[MV_SAMPLER_LINEAR_CLAMP], input.uv).rgb;

		const float lambert = saturate(dot(
			normalize(input.normal), -normalize(editor.lightDirection)));

		color = base * (0.35f + 0.75f * lambert);
		alpha = 1.0f;
	}

	// The brush ring, drawn on the ground itself.
	if (editor.brushRadius > 0.0f)
	{
		const float2 toCenter = input.worldPosition.xz - editor.brushCenter.xz;
		const float distance = sqrt(dot(toCenter, toCenter));

		const float band = 1.0f - saturate(
			abs(distance - editor.brushRadius) / max(editor.brushRadius * 0.04f, 0.35f));

		color = lerp(color, float3(1.0f, 0.75f, 0.15f), band * 0.75f);
	}

	return float4(color, alpha);
}
