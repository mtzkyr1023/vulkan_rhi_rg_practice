// Bilateral cleanup of the raw SSGI, still at half resolution: a 5x5 blur gated
// by depth difference so bounce light does not bleed across silhouettes. Two
// rays per pixel is noise by construction; this plus the scene TAA is the
// denoiser.

// Must match SsgiGpuConstants in ssgi.cpp -- the march's block, of which this
// pass uses only the depth coefficients.
struct SsgiConstants
{
	row_major float4x4 prevViewProj;

	float4 cameraPositionFrame;

	float4 cameraForwardTan;
	float4 cameraRightA;
	float4 cameraUpB;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] SsgiConstants ssgi;
#else
ConstantBuffer<SsgiConstants> ssgi : register(b0, space9);
#endif

Texture2D<float4> giRaw : register(t0, space0);
Texture2D<float> sceneDepth : register(t1, space0);

#ifdef MV_TARGET_VULKAN
[[vk::image_format("rgba16f")]] RWTexture2D<float4> giTarget : register(u2, space0);
#else
RWTexture2D<float4> giTarget : register(u2, space0);
#endif

float linearDepthAt(int2 halfPixel, float2 fullSize)
{
	const int2 fullPixel = min(halfPixel * 2, (int2)fullSize - int2(1, 1));
	const float raw = sceneDepth.Load(int3(fullPixel, 0));

	return ssgi.cameraUpB.w / (raw + ssgi.cameraRightA.w);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
	float2 halfSize;
	giTarget.GetDimensions(halfSize.x, halfSize.y);

	if (id.x >= (uint)halfSize.x || id.y >= (uint)halfSize.y)
		return;

	float2 fullSize;
	sceneDepth.GetDimensions(fullSize.x, fullSize.y);

	const int2 pixel = int2(id.xy);
	const float centerZ = linearDepthAt(pixel, fullSize);

	float4 sum = 0.0f.xxxx;
	float weightSum = 0.0f;

	[unroll]
	for (int y = -2; y <= 2; y++)
	{
		[unroll]
		for (int x = -2; x <= 2; x++)
		{
			const int2 samplePixel = clamp(pixel + int2(x, y), int2(0, 0), (int2)halfSize - int2(1, 1));

			const float sampleZ = linearDepthAt(samplePixel, fullSize);

			const float spatial = exp(-(float)(x * x + y * y) * 0.12f);
			const float depthGate = exp(-abs(sampleZ - centerZ) / (centerZ * 0.04f + 0.03f));

			const float weight = spatial * depthGate;

			sum += giRaw.Load(int3(samplePixel, 0)) * weight;
			weightSum += weight;
		}
	}

	giTarget[pixel] = sum / max(weightSum, 1e-5f);
}
