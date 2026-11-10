// Depth-based height fog, with optional additive light shafts.
//
// The fog is depth-based in the strict sense: every pixel's fog amount is a closed-form
// function of the distance the depth buffer gives it -- reconstruct the view ray, walk it
// to the surface, integrate the exponential height profile along that segment, done. No
// march, no shadow taps, nothing screen-order dependent decides how much fog a pixel gets,
// which is what makes the result stable: two rays that end at the same height and distance
// carry exactly the same fog, whatever the sun or the clouds are doing.
//
// The water is the one surface the depth buffer does not know -- the surface draws as an
// analytic plane and writes no depth -- so the plane is intersected analytically here and
// the nearer of the two distances wins. That single min covers every case at once: open
// sea with no floor under it fogs to the surface, a lake bed fogs only as far as the
// surface above it, and geometry nearer than the plane keeps its own distance.
//
// The light shafts are a separate, additive term on top: a short jittered march that asks
// the cascade atlas and the cloud shadow map which pieces of air see the sun, and adds the
// forward-scattering glow for those. Additive only -- the march never changes the fog
// amount or its colour, so switching the shafts off changes nothing but the glow.
//
// It binds the scene set for the cascades and the cloud shadow map, which is why its own
// resources live in space2, exactly as the visibility resolve arranges things.

#define MV_CUSTOM_PUSH_CONSTANTS
#include "common.hlsli"
#include "shadow.hlsli"

// Must match FogGpuConstants in height_fog.cpp.
struct FogConstants
{
	float3 cameraPosition;
	float  density;

	float3 cameraForward;
	float  tanHalfFov;

	float2 viewportSize;
	float  depthLinearA;
	float  depthLinearB;

	// 1 / metres over which the density falls to 1/e of its sea-level value; metres of
	// clear air before the haze starts; the most a pixel may be swallowed; and what the
	// sun is worth once the phase function has had its say.
	float  heightFalloff;
	float  startDistance;
	float  maxOpacity;
	float  sunIntensity;

	// The direction light travels, and the artist scale on the in-scattered sun.
	float3 lightDirection;
	float  shaftIntensity;

	// How far the march reaches, how strongly the scattering favours the sun's direction,
	// and how many steps pay for it.
	float  shaftDistance;
	float  shaftAnisotropy;
	uint   shaftSteps;

	// The open sea's height: the water writes no depth, so the fog intersects
	// its plane analytically and fogs to whichever surface is nearer.
	float  waterLevel;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] FogConstants fogc;
#else
ConstantBuffer<FogConstants> fogc : register(b0, space9);
#endif

// space2, because spaces 0 and 1 are the scene and bindless sets this pass borrows for
// the shadow atlas, the cloud shadow map, the environment cube and the sampler presets.
Texture2D<float> sceneDepth : register(t0, space2);

struct FogVSOutput
{
	float4 position : SV_POSITION;
	float2 uv       : TEXCOORD0;
};

FogVSOutput VSMain(uint vertexId : SV_VertexID)
{
	FogVSOutput output;

	output.uv = float2((vertexId << 1) & 2, vertexId & 2);
	output.position = float4(output.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);

	return output;
}

// The closed-form integral of the exponential profile along a ray segment. The guard is
// the limit of a level ray, where the expression is 0/0 and the answer is the density at
// the segment's own height.
float mvFogOpticalDepth(float3 origin, float3 direction, float length_)
{
	const float k = fogc.heightFalloff;
	const float climb = direction.y * length_;

	float heightIntegral = 1.0f;

	if (abs(k * climb) > 1e-3f)
		heightIntegral = (1.0f - exp(-k * climb)) / (k * climb);

	return fogc.density * exp(-k * origin.y) * heightIntegral * length_;
}

float4 PSMain(FogVSOutput input) : SV_TARGET
{
	const float rawDepth = sceneDepth.SampleLevel(samplers[MV_SAMPLER_LINEAR_CLAMP], input.uv, 0.0f);

	const bool isSky = rawDepth >= 1.0f;

	const float3 forward = normalize(fogc.cameraForward);
	const float3 right = normalize(cross(forward, float3(0.0f, 1.0f, 0.0f)));
	const float3 up = cross(right, forward);

	const float aspect = fogc.viewportSize.x / fogc.viewportSize.y;

	const float2 ndc = float2(input.uv.x * 2.0f - 1.0f, 1.0f - input.uv.y * 2.0f);

	const float3 rayDirection = normalize(
		forward +
		right * (ndc.x * fogc.tanHalfFov * aspect) +
		up * (ndc.y * fogc.tanHalfFov));

	// The distance this pixel's fog runs to. Geometry supplies it through the depth
	// buffer; the sky supplies none, and stays unfogged -- its haze is the atmosphere
	// model's own business -- unless the water plane below decides otherwise.
	float surfaceDistance = 1e9f;
	bool fogsSurface = false;

	if (!isSky)
	{
		const float viewZ = fogc.depthLinearB / (rawDepth + fogc.depthLinearA);
		surfaceDistance = viewZ / max(dot(rayDirection, forward), 1e-4f);
		fogsSurface = true;
	}

	// The horizon feather: a ray a fraction of a degree below the horizon carries tens
	// of kilometres of low-altitude path and would fog to the cap while its neighbour
	// just above carries none. Where the *water plane alone* decides the distance, the
	// last degree is handed to the sky's own haze instead of drawing a line at exactly
	// zero elevation. Geometry pixels are never feathered -- they own a real distance.
	float openSeaFade = 1.0f;

	// The analytic water plane, taken as one min against whatever the depth buffer said.
	// The sentinel check matters: with the water disabled the engine parks the level far
	// below anything, and this must not fog the void to a plane a million metres down.
	if (rayDirection.y < -1e-3f &&
		fogc.waterLevel > -1e5f &&
		fogc.cameraPosition.y > fogc.waterLevel)
	{
		const float planeDistance = (fogc.cameraPosition.y - fogc.waterLevel) / -rayDirection.y;

		if (planeDistance < surfaceDistance)
		{
			if (!fogsSurface)
				openSeaFade = saturate(-rayDirection.y / 0.03f);

			surfaceDistance = planeDistance;
			fogsSurface = true;
		}
	}

	// The fog itself: the closed form from the start distance to the surface. Depth in,
	// amount out -- nothing else has a say.
	float amount = 0.0f;

	if (fogsSurface && surfaceDistance > fogc.startDistance)
	{
		const float3 origin = fogc.cameraPosition + rayDirection * fogc.startDistance;

		const float opticalDepth =
			mvFogOpticalDepth(origin, rayDirection, surfaceDistance - fogc.startDistance);

		amount = min(1.0f - exp(-opticalDepth), fogc.maxOpacity) * openSeaFade;
	}

	// The additive shafts: a short jittered march that finds the sunlit air and adds its
	// forward-scattering glow. It runs across the sky too -- shafts fan out behind a
	// ridge -- but it only ever adds light; the fog amount above is already settled.
	float3 shaftGlow = 0.0f.xxx;

	const float marchEnd = min(surfaceDistance, fogc.shaftDistance);

	if (fogc.shaftIntensity > 0.0f && fogc.shaftSteps > 0u && marchEnd > fogc.startDistance)
	{
		const float stepLength = (marchEnd - fogc.startDistance) / float(fogc.shaftSteps);

		// A per-pixel offset so the step boundaries do not line up into bands. The
		// temporal pass later in the chain averages what is left of them.
		const float jitter = frac(sin(dot(input.position.xy, float2(12.9898f, 78.233f))) * 43758.5453f);

		const float3 toSun = normalize(-fogc.lightDirection);

		// Henyey-Greenstein, the same convention the clouds use: no 1/4pi. In this
		// convention the phase averages to exactly one over the sphere, so everything
		// above one is the forward lobe and nothing else.
		//
		// Only that excess is added. The fog's own colour comes from the sky, and the sky
		// IS in-scattered sunlight: adding the full phase on top of it would count the
		// sun twice, and show up as a white veil over the whole frame rather than as
		// shafts. What the sun uniquely contributes beyond the sky's average is the glow
		// that hangs around its own direction -- the forward excess.
		const float g = fogc.shaftAnisotropy;
		const float cosAngle = dot(rayDirection, toSun);
		const float phase = (1.0f - g * g) / pow(max(1.0f + g * g - 2.0f * g * cosAngle, 1e-4f), 1.5f);

		const float forwardLobe = max(phase - 1.0f, 0.0f);

		if (forwardLobe > 0.0f)
		{
			// The march's own transmittance, local to the glow: nearer fog dims the
			// glow from farther air, exactly as it dims everything else.
			float marchTransmittance = 1.0f;
			float visibleDepth = 0.0f;

			float travelled = fogc.startDistance + stepLength * jitter;

			for (uint i = 0; i < fogc.shaftSteps; i++)
			{
				const float3 position = fogc.cameraPosition + rayDirection * travelled;

				// This step's slice of the fog integral, and whether the sun reaches
				// it. The two shadow sources multiply: air under both a ridge and a
				// cloud is darker than under either.
				const float stepDepth =
					fogc.density * exp(-fogc.heightFalloff * position.y) * stepLength;

				const float visibility = shadowVisibilityAt(position) * cloudShadowFactor(position);

				visibleDepth += marchTransmittance * visibility * stepDepth;

				marchTransmittance *= exp(-stepDepth);

				travelled += stepLength;
			}

			shaftGlow = (fogc.sunIntensity * fogc.shaftIntensity * forwardLobe * visibleDepth).xxx;
		}
	}

	if (amount <= 0.0f && all(shaftGlow <= 0.0f))
		discard;

	// The sky in this ray's horizontal direction, held a touch above the horizon so the
	// blurred mip's footprint never dips into the cube's below-horizon ground.
	const float3 horizontal = normalize(float3(rayDirection.x, 0.06f, rayDirection.z));

	// Mip 4 (8x8 on the 128 cube): the fog colour is constant along each azimuth line
	// out from the camera, so any azimuthal structure in the cube -- a cloud baked near
	// the horizon, the sun's own hot texels at sunset -- would sweep into a radial fan
	// of rays across the whole fogged sea. The heavy blur keeps the broad
	// brighter-towards-the-sun tint and erases the sectors that drew the fan.
	const float3 fogColor =
		environmentMap.SampleLevel(samplers[MV_SAMPLER_LINEAR_CLAMP], horizontal, 4.0f).rgb;

	// Premultiplied over, with the shafts riding additively on top: the blend gives
	// scene * (1 - amount) + fogColor * amount + shaftGlow.
	return float4(fogColor * amount + shaftGlow, amount);
}
