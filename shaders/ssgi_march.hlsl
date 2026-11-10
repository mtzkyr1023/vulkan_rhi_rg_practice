// GI stage three: screen-space one-bounce diffuse, at half resolution.
//
// For each pixel: rebuild the position and a normal from depth (the GTAO's
// reconstruction), fire a couple of cosine-weighted rays, and march each one
// against the depth buffer the way the water's SSR march does. A ray that lands
// on something on screen returns what that surface looked like LAST frame -- a
// history copy taken at the end of lighting, reprojected through the previous
// view-projection -- because this frame's lit colour does not exist yet when
// this pass runs.
//
// This is the piece the probes cannot do: bounce off props, crates, the fox,
// anything with pixels. It pairs with the GTAO by construction: the AO removed
// the sky the blockers hide, and this adds back what the blockers reflect.
//
// Output is irradiance (pi times the cosine-weighted average), hit confidence
// in alpha for the denoiser.

// Must match SsgiGpuConstants in ssgi.cpp. Exactly 128 bytes.
struct SsgiConstants
{
	row_major float4x4 prevViewProj;

	// xyz camera position, w the frame index for the noise rotation.
	float4 cameraPositionFrame;

	// xyz basis vectors; w carries tanHalfFov and the two depth coefficients.
	float4 cameraForwardTan;
	float4 cameraRightA;
	float4 cameraUpB;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] SsgiConstants ssgi;
#else
ConstantBuffer<SsgiConstants> ssgi : register(b0, space9);
#endif

Texture2D<float> sceneDepth : register(t0, space0);
Texture2D<float4> historyColor : register(t1, space0);
SamplerState linearClamp : register(s2, space0);

#ifdef MV_TARGET_VULKAN
[[vk::image_format("rgba16f")]] RWTexture2D<float4> giTarget : register(u3, space0);
#else
RWTexture2D<float4> giTarget : register(u3, space0);
#endif

static const float PI = 3.14159265359f;

static const uint kRays = 2;
static const uint kSteps = 12;
static const float kRange = 6.0f;
static const float kThickness = 1.2f;

float ign(float2 pixel)
{
	return frac(52.9829189f * frac(0.06711056f * pixel.x + 0.00583715f * pixel.y));
}

// Full-resolution depth to camera-relative position, shared convention.
float3 positionAt(int2 fullPixel, float2 fullSize)
{
	const float raw = sceneDepth.Load(int3(fullPixel, 0));
	const float viewZ = ssgi.cameraUpB.w / (raw + ssgi.cameraRightA.w);

	const float2 uv = ((float2)fullPixel + 0.5f.xx) / fullSize;
	const float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);

	const float aspect = fullSize.x / fullSize.y;
	const float tanHalf = ssgi.cameraForwardTan.w;

	return ssgi.cameraForwardTan.xyz * viewZ
		+ ssgi.cameraRightA.xyz * (ndc.x * tanHalf * aspect * viewZ)
		+ ssgi.cameraUpB.xyz * (ndc.y * tanHalf * viewZ);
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

	const int2 halfPixel = int2(id.xy);
	const int2 fullPixel = min(halfPixel * 2, (int2)fullSize - int2(1, 1));

	if (sceneDepth.Load(int3(fullPixel, 0)) >= 1.0f)
	{
		giTarget[halfPixel] = 0.0f.xxxx;
		return;
	}

	const float3 P = positionAt(fullPixel, fullSize);
	const float centerViewZ = dot(P, ssgi.cameraForwardTan.xyz);

	// Depth-difference normal, closest-neighbour flavour, at full-res spacing.
	const float3 pL = positionAt(fullPixel + int2(-1, 0), fullSize);
	const float3 pR = positionAt(fullPixel + int2(1, 0), fullSize);
	const float3 pD = positionAt(fullPixel + int2(0, -1), fullSize);
	const float3 pU = positionAt(fullPixel + int2(0, 1), fullSize);

	const float zL = dot(pL, ssgi.cameraForwardTan.xyz);
	const float zR = dot(pR, ssgi.cameraForwardTan.xyz);
	const float zD = dot(pD, ssgi.cameraForwardTan.xyz);
	const float zU = dot(pU, ssgi.cameraForwardTan.xyz);

	const float3 horizontal = (abs(zR - centerViewZ) < abs(centerViewZ - zL)) ? (pR - P) : (P - pL);
	const float3 vertical = (abs(zU - centerViewZ) < abs(centerViewZ - zD)) ? (pU - P) : (P - pD);

	float3 N = normalize(cross(vertical, horizontal));

	if (dot(N, -normalize(P)) < 0.0f)
		N = -N;

	// A tangent frame for the cosine samples.
	const float3 arbitrary = abs(N.y) < 0.9f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
	const float3 T = normalize(cross(arbitrary, N));
	const float3 B = cross(N, T);

	const float frameIndex = ssgi.cameraPositionFrame.w;
	const float noise = ign((float2)halfPixel + frac(frameIndex * 0.6180339887f) * 64.0f.xx);

	const float aspect = fullSize.x / fullSize.y;
	const float tanHalf = ssgi.cameraForwardTan.w;

	float3 gathered = 0.0f.xxx;
	float hits = 0.0f;

	[unroll]
	for (uint ray = 0; ray < kRays; ray++)
	{
		// Cosine-weighted hemisphere from two low-discrepancy scalars.
		const float u1 = frac(noise + (float)ray * 0.5f);
		const float u2 = frac(noise * 7.13f + (float)ray * 0.618034f);

		const float radius = sqrt(u1);
		const float phi = u2 * 2.0f * PI;

		const float3 dir =
			T * (radius * cos(phi)) + B * (radius * sin(phi)) + N * sqrt(saturate(1.0f - u1));

		// March the world-space ray, projecting each sample back to the screen
		// through the same basis maths that built the ray.
		[loop]
		for (uint step = 0; step < kSteps; step++)
		{
			const float linear01 = ((float)step + 0.5f) / (float)kSteps;
			const float t = 0.15f + linear01 * linear01 * kRange;

			const float3 sample3 = P + dir * t;

			const float sampleViewZ = dot(sample3, ssgi.cameraForwardTan.xyz);

			if (sampleViewZ < 0.05f)
				break;

			const float2 ndc = float2(
				dot(sample3, ssgi.cameraRightA.xyz) / (sampleViewZ * tanHalf * aspect),
				dot(sample3, ssgi.cameraUpB.xyz) / (sampleViewZ * tanHalf));

			const float2 uv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);

			if (any(uv < 0.0f.xx) || any(uv > 1.0f.xx))
				break;

			const int2 samplePixel = (int2)(uv * fullSize);
			const float sceneRaw = sceneDepth.Load(int3(samplePixel, 0));

			if (sceneRaw >= 1.0f)
				continue;

			const float sceneViewZ = ssgi.cameraUpB.w / (sceneRaw + ssgi.cameraRightA.w);

			// In front of the marched point, but not by more than a surface's
			// worth: a hit. Much deeper and the ray passed behind something
			// thin; keep going.
			const float over = sampleViewZ - sceneViewZ;

			if (over > 0.02f && over < kThickness)
			{
				// The surface the ray actually struck, at the depth buffer's depth.
				const float3 hitPoint = sample3 * (sceneViewZ / sampleViewZ);
				const float3 hitWorld = hitPoint + ssgi.cameraPositionFrame.xyz;

				// Where that point was last frame, which is where its lit colour is.
				const float4 prevClip = mul(float4(hitWorld, 1.0f), ssgi.prevViewProj);

				if (prevClip.w > 1e-3f)
				{
					const float2 prevNdc = prevClip.xy / prevClip.w;
					const float2 prevUv = float2(prevNdc.x * 0.5f + 0.5f, 0.5f - prevNdc.y * 0.5f);

					if (all(prevUv >= 0.0f.xx) && all(prevUv <= 1.0f.xx))
					{
						// Clamped hard: the history is HDR and one specular
						// firefly would strobe the whole neighbourhood.
						const float3 hitColor =
							min(historyColor.SampleLevel(linearClamp, prevUv, 0.0f).rgb, 8.0f.xxx);

						gathered += hitColor;
						hits += 1.0f;
					}
				}

				break;
			}
		}
	}

	// Cosine-weighted Monte Carlo: irradiance is pi times the average radiance.
	// Misses contribute nothing here -- their share of the sky is what the
	// ambient term already provides.
	const float3 irradiance = gathered * (PI / (float)kRays);

	giTarget[halfPixel] = float4(irradiance, hits / (float)kRays);
}
