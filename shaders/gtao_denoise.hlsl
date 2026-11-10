// Bilateral cleanup of the raw GTAO: a 5x5 blur whose weights fall off with depth
// difference, so the noise averages out without occlusion bleeding across silhouettes.
// The bent normal rides through the same weights and is renormalised on the way out.

// Must match GtaoGpuConstants in gtao.cpp -- the same block the main pass takes, of
// which this pass uses the viewport and the depth linearisation.
struct GtaoConstants
{
	float3 cameraForward;
	float  tanHalfFov;

	float3 cameraRight;
	float  depthLinearA;

	float3 cameraUp;
	float  depthLinearB;

	float2 viewportSize;
	float  radiusWorld;
	float  intensity;

	uint   frameIndex;
	float3 _pad;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] GtaoConstants gtao;
#else
ConstantBuffer<GtaoConstants> gtao : register(b0, space9);
#endif

Texture2D<float4> aoRaw : register(t0, space0);
Texture2D<float> sceneDepth : register(t1, space0);

#ifdef MV_TARGET_VULKAN
[[vk::image_format("rgba8")]] RWTexture2D<float4> aoTarget : register(u2, space0);
#else
RWTexture2D<float4> aoTarget : register(u2, space0);
#endif

float linearDepth(int2 pixel)
{
	return gtao.depthLinearB / (sceneDepth.Load(int3(pixel, 0)) + gtao.depthLinearA);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= (uint)gtao.viewportSize.x || id.y >= (uint)gtao.viewportSize.y)
		return;

	const int2 pixel = int2(id.xy);

	// Sky: nothing to filter, and its "depth" would poison the weights anyway.
	if (sceneDepth.Load(int3(pixel, 0)) >= 1.0f)
	{
		aoTarget[pixel] = aoRaw.Load(int3(pixel, 0));
		return;
	}

	const float centerZ = linearDepth(pixel);

	float4 sum = 0.0f.xxxx;
	float weightSum = 0.0f;

	[unroll]
	for (int y = -2; y <= 2; y++)
	{
		[unroll]
		for (int x = -2; x <= 2; x++)
		{
			const int2 samplePixel = clamp(
				pixel + int2(x, y), int2(0, 0), (int2)gtao.viewportSize - int2(1, 1));

			const float sampleZ = linearDepth(samplePixel);

			// Spatial gaussian times a depth gate that scales with distance, so the
			// tolerance in metres grows as a pixel covers more world.
			const float spatial = exp(-(float)(x * x + y * y) * 0.15f);
			const float depthGate = exp(-abs(sampleZ - centerZ) / (centerZ * 0.03f + 0.02f));

			const float weight = spatial * depthGate;

			sum += aoRaw.Load(int3(samplePixel, 0)) * weight;
			weightSum += weight;
		}
	}

	float4 filtered = sum / max(weightSum, 1e-5f);

	// The bent normal was averaged in its encoded space; pull it straight again.
	const float3 bent = normalize(filtered.xyz * 2.0f - 1.0f.xxx);

	aoTarget[pixel] = float4(bent * 0.5f + 0.5f, filtered.a);
}
