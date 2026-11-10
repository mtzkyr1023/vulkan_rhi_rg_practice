// Ground-truth ambient occlusion (Jimenez et al.), full resolution, from the depth
// buffer alone.
//
// For each pixel: reconstruct the camera-relative position and a normal from depth
// differences, then for a few screen-space slices march both directions along the
// slice, tracking the highest horizon each side. The GTAO arc integral turns the two
// horizons into cosine-weighted visibility, and the midpoint of the open arc,
// accumulated across slices, is the bent normal -- the average unoccluded direction
// the ambient term should sample the sky through instead of the surface normal.
//
// The result is deliberately raw: interleaved gradient noise decorrelates the slice
// directions per pixel and per frame, a bilateral pass (gtao_denoise) smooths it, and
// the scene TAA finishes the job on the shaded image.

// Must match GtaoGpuConstants in gtao.cpp.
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

Texture2D<float> sceneDepth : register(t0, space0);

#ifdef MV_TARGET_VULKAN
[[vk::image_format("rgba8")]] RWTexture2D<float4> aoTarget : register(u1, space0);
#else
RWTexture2D<float4> aoTarget : register(u1, space0);
#endif

static const float PI = 3.14159265359f;

static const uint kSlices = 2;
static const uint kSteps = 6;

// Camera-relative position of a pixel, from its depth: the same basis-and-tangent
// reconstruction the water and cloud passes use, minus the camera position itself --
// world precision is not needed to compare points a couple of metres apart.
float3 positionAt(int2 pixel)
{
	const float raw = sceneDepth.Load(int3(pixel, 0));
	const float viewZ = gtao.depthLinearB / (raw + gtao.depthLinearA);

	const float2 uv = ((float2)pixel + 0.5f.xx) / gtao.viewportSize;
	const float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);

	const float aspect = gtao.viewportSize.x / gtao.viewportSize.y;

	return gtao.cameraForward * viewZ
		+ gtao.cameraRight * (ndc.x * gtao.tanHalfFov * aspect * viewZ)
		+ gtao.cameraUp * (ndc.y * gtao.tanHalfFov * viewZ);
}

// Interleaved gradient noise: a different slice rotation for every pixel, cheap
// enough to call twice.
float ign(float2 pixel)
{
	return frac(52.9829189f * frac(0.06711056f * pixel.x + 0.00583715f * pixel.y));
}

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= (uint)gtao.viewportSize.x || id.y >= (uint)gtao.viewportSize.y)
		return;

	const int2 pixel = int2(id.xy);

	// Sky: fully open, bent normal meaningless. Encoded zero vector marks "use the
	// surface normal" downstream.
	if (sceneDepth.Load(int3(pixel, 0)) >= 1.0f)
	{
		aoTarget[pixel] = float4(0.5f, 0.5f, 0.5f, 1.0f);
		return;
	}

	const float3 P = positionAt(pixel);
	const float viewZ = dot(P, gtao.cameraForward);

	const float3 V = -normalize(P);

	// The normal from depth differences, picking on each axis whichever neighbour is
	// closer in depth so a silhouette edge does not smear the two surfaces together.
	const float3 pL = positionAt(pixel + int2(-1, 0));
	const float3 pR = positionAt(pixel + int2(1, 0));
	const float3 pD = positionAt(pixel + int2(0, -1));
	const float3 pU = positionAt(pixel + int2(0, 1));

	const float zL = dot(pL, gtao.cameraForward);
	const float zR = dot(pR, gtao.cameraForward);
	const float zD = dot(pD, gtao.cameraForward);
	const float zU = dot(pU, gtao.cameraForward);

	const float3 horizontal = (abs(zR - viewZ) < abs(viewZ - zL)) ? (pR - P) : (P - pL);
	const float3 vertical = (abs(zU - viewZ) < abs(viewZ - zD)) ? (pU - P) : (P - pD);

	float3 N = normalize(cross(vertical, horizontal));

	if (dot(N, V) < 0.0f)
		N = -N;

	// Pixels of search radius: the world radius projected to this depth, clamped so
	// close-ups do not march the whole screen and the far field still gets a few texels.
	const float projectionScale = gtao.viewportSize.y / (2.0f * gtao.tanHalfFov);
	const float pixelRadius = clamp(gtao.radiusWorld * projectionScale / viewZ, 4.0f, 96.0f);

	const float noise = ign((float2)pixel);
	const float temporal = frac((float)(gtao.frameIndex % 64u) * 0.6180339887f);

	float visibility = 0.0f;
	float3 bentSum = 0.0f.xxx;

	[unroll]
	for (uint s = 0; s < kSlices; s++)
	{
		const float phi = PI * ((float)s + frac(noise + temporal)) / (float)kSlices;

		// Screen direction (y down), and the same direction on the image plane in
		// world space, orthonormalised against the view vector so the slice-plane
		// trigonometry below is exact.
		const float2 screenDir = float2(cos(phi), sin(phi));

		const float3 imageDir = gtao.cameraRight * screenDir.x - gtao.cameraUp * screenDir.y;
		const float3 T = normalize(imageDir - V * dot(imageDir, V));

		// Highest horizon each side, as a cosine against V.
		float2 cosH = float2(-1.0f, -1.0f);

		const float stepNoise = frac(noise * 7.13f + (float)s * 0.31f + temporal);

		[unroll]
		for (uint i = 0; i < kSteps; i++)
		{
			// Squared spacing: dense where the occlusion detail is, sparse at the rim.
			float t = ((float)i + stepNoise + 0.5f) / (float)kSteps;
			t *= t;

			const float2 offset = screenDir * (t * pixelRadius);

			[unroll]
			for (int side = 0; side < 2; side++)
			{
				const float sideSign = (side == 0) ? -1.0f : 1.0f;
				const int2 samplePixel = pixel + int2(round(offset * sideSign));

				if (all(samplePixel == pixel))
					continue;

				const float3 delta = positionAt(samplePixel) - P;
				const float dist = length(delta);

				// Beyond the world radius (which includes every sky sample, at its
				// enormous reconstructed distance) the sample does not occlude.
				if (dist < gtao.radiusWorld)
				{
					const float cosSample = dot(delta / max(dist, 1e-5f), V);

					if (side == 0)
						cosH.x = max(cosH.x, cosSample);
					else
						cosH.y = max(cosH.y, cosSample);
				}
			}
		}

		// The GTAO arc: horizons to angles, clamped to the hemisphere around the
		// projected normal, then the closed-form cosine-weighted integral.
		float h1 = -acos(clamp(cosH.x, -1.0f, 1.0f));
		float h2 = acos(clamp(cosH.y, -1.0f, 1.0f));

		const float3 axis = cross(T, V);
		const float3 projN = N - axis * dot(N, axis);
		const float projLen = max(length(projN), 1e-5f);

		const float cosGamma = clamp(dot(projN, V) / projLen, -1.0f, 1.0f);
		const float gamma = sign(dot(projN, T)) * acos(cosGamma);

		h1 = gamma + max(h1 - gamma, -0.5f * PI);
		h2 = gamma + min(h2 - gamma, 0.5f * PI);

		const float sinGamma = sin(gamma);

		const float arc1 = -cos(2.0f * h1 - gamma) + cosGamma + 2.0f * h1 * sinGamma;
		const float arc2 = -cos(2.0f * h2 - gamma) + cosGamma + 2.0f * h2 * sinGamma;

		visibility += projLen * 0.25f * (arc1 + arc2);

		// The middle of the open arc, back in world space: where the sky actually is
		// from down here.
		const float bentAngle = 0.5f * (h1 + h2);
		bentSum += (V * cos(bentAngle) + T * sin(bentAngle)) * projLen;
	}

	visibility = saturate(visibility / (float)kSlices);

	// The intensity is an exponent, so 0 turns the effect off exactly and values
	// above 1 deepen creases without clipping the open field to black.
	const float ao = pow(visibility, gtao.intensity);

	const float3 bent = normalize(bentSum + N * 1e-4f);

	aoTarget[pixel] = float4(bent * 0.5f + 0.5f, ao);
}
