// Draws the whole pool, one instance per slot, six vertices per trail segment:
// a round particle uses only the first segment as a camera-facing quad and
// collapses the rest, a trailing particle threads a ribbon through its history
// points -- so the trail BENDS along the path the particle actually flew,
// instead of stretching a rigid rod along the current velocity.
//
// Soft particles: there is no hardware depth test at all -- the pixel shader
// samples the scene depth itself and fades the sprite out over the last stretch
// before it would intersect. A hard test would slice every dust puff with a
// razor edge wherever it meets the ground; the fade is both the occlusion and
// the softness in one comparison.

#define MV_CUSTOM_PUSH_CONSTANTS
#include "common.hlsli"
#include "ibl.hlsli"

// Must match ParticleDrawGpuConstants in particle_system.cpp.
struct ParticleDrawConstants
{
	// linear = B / (raw + A), the codebase's one linearise convention.
	float depthLinearA;
	float depthLinearB;

	// Metres of approach over which a sprite fades into a surface.
	float softDistance;
	float _pad;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] ParticleDrawConstants drawc;
#else
ConstantBuffer<ParticleDrawConstants> drawc : register(b0, space9);
#endif

StructuredBuffer<float4> particles : register(t0, space2);
Texture2D<float> sceneDepthTex : register(t1, space2);
StructuredBuffer<float4> trailHistory : register(t2, space2);

// Must match ParticleSystem::kTrailPoints.
static const uint kTrailPoints = 8;

struct VSOutput
{
	float4 position : SV_POSITION;

	// The procedural dot's footprint coordinate: a round particle carries the
	// full quad corner, a ribbon carries (across, 0) so the dot formula makes a
	// soft-edged strip of it.
	float2 corner   : TEXCOORD0;

	// The sprite-sampling uv: the quad's own for billboards, stretched along
	// the ribbon for trails.
	float2 uv       : TEXCOORD3;

	float4 color    : COLOR0;

	// Bindless sprite texture, or the invalid index for the procedural dot.
	// Flat: one texture per particle, no interpolation to invent indices with.
	nointerpolation uint sprite : TEXCOORD1;
};

static const float2 kCorners[6] =
{
	float2(-1.0f, -1.0f), float2(1.0f, -1.0f), float2(1.0f, 1.0f),
	float2(-1.0f, -1.0f), float2(1.0f, 1.0f), float2(-1.0f, 1.0f),
};

VSOutput VSMain(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID)
{
	const float4 positionLife = particles[instanceId * 4 + 0];
	const float4 velocityMax = particles[instanceId * 4 + 1];
	const float4 look = particles[instanceId * 4 + 2];
	const float4 extra = particles[instanceId * 4 + 3];

	const uint segment = vertexId / 6u;
	const float2 corner = kCorners[vertexId % 6u];

	VSOutput output;
	output.corner = corner;
	output.uv = corner * float2(0.5f, -0.5f) + 0.5f.xx;
	output.sprite = asuint(extra.x);

	const float trail = extra.z;

	// Dead slots emit nothing; neither do the extra segments of a round
	// particle -- both collapse to a clipped point.
	const bool ribbon = trail > 0.0f;

	if (positionLife.w <= 0.0f || (!ribbon && segment > 0u))
	{
		output.position = float4(0.0f, 0.0f, -1.0f, 1.0f);
		output.color = float4(0.0f, 0.0f, 0.0f, 0.0f);

		return output;
	}

	// The camera basis, the same way the skybox rebuilds it.
	const float3 forward = normalize(cameraForward);
	const float3 right = normalize(cross(forward, float3(0.0f, 1.0f, 0.0f)));
	const float3 up = cross(right, forward);

	const float size = look.y;

	float3 world;
	float tailFade = 1.0f;

	if (ribbon)
	{
		// Which history point this vertex sits on: corner.y = -1 is the nearer
		// (fresher) end of the segment, +1 the older.
		const uint base = instanceId * kTrailPoints;
		const uint pointIndex = segment + ((corner.y > 0.0f) ? 1u : 0u);

		const float3 ribbonPoint = trailHistory[base + pointIndex].xyz;

		// The local direction from the neighbouring point, for the ribbon's
		// side vector -- per vertex, which is what lets the strip bend.
		const uint ahead = min(pointIndex + 1u, kTrailPoints - 1u);
		const uint behind = (pointIndex > 0u) ? pointIndex - 1u : 0u;

		const float3 along = trailHistory[base + behind].xyz - trailHistory[base + ahead].xyz;
		const float alongLength = length(along);

		const float3 toCamera = normalize(cameraPosition - ribbonPoint);

		float3 side = (alongLength > 1e-4f)
			? cross(along / alongLength, toCamera)
			: right;

		const float sideLength = length(side);
		side = (sideLength > 1e-4f) ? side / sideLength : right;

		// The ribbon thins and fades towards the tail.
		const float tail = (float)pointIndex / (float)(kTrailPoints - 1u);
		const float width = size * (1.0f - 0.65f * tail);

		tailFade = 1.0f - tail;

		world = ribbonPoint + side * (corner.x * width);

		output.corner = float2(corner.x, 0.0f);
		output.uv = float2(corner.x * 0.5f + 0.5f, tail);
	}
	else
	{
		world = positionLife.xyz +
			(right * corner.x + up * corner.y) * size;
	}

	output.position = mul(float4(world, 1.0f), viewProj);

	// The last third of the life fades out; before that the particle stands firm.
	const float fade = saturate(positionLife.w / max(velocityMax.w * 0.35f, 1e-3f));

	const uint packed = asuint(look.x);
	const float4 color = float4(
		(float)((packed >> 0) & 0xFF) / 255.0f,
		(float)((packed >> 8) & 0xFF) / 255.0f,
		(float)((packed >> 16) & 0xFF) / 255.0f,
		(float)((packed >> 24) & 0xFF) / 255.0f);

	// Lit particles take the world's ambient at their centre, per vertex --
	// probes near the camera, the global sky SH beyond, exactly the crossfade
	// surfaces use. Dust in a gully picks up the gully's grass bounce and
	// darkens under an overhang; a muzzle flash (lit 0) stays its own light.
	// The normal is world-up: a puff is a fleck of ground standing in the open.
	float3 ambientTint = 1.0f.xxx;

	const float lit = extra.y;

	if (lit > 0.0f)
	{
		const float3 n = float3(0.0f, 1.0f, 0.0f);

		float giWeight;
		const float3 gi = mvGiIrradiance(positionLife.xyz, n, giWeight);

		const float3 ambient = lerp(shIrradiance(n), gi, giWeight);

		ambientTint = lerp(1.0f.xxx, ambient, lit);
	}

	output.color = float4(color.rgb * look.w * ambientTint, color.a * fade * tailFade);

	return output;
}

float4 PSMain(VSOutput input) : SV_TARGET0
{
	// The sprite: a bindless texture when the burst named one, otherwise the
	// soft round dot every effect used before textures existed -- which the
	// ribbon path turns into a soft-edged strip by zeroing corner.y.
	float4 sprite;

	if (input.sprite != 0xFFFFFFFFu)
	{
		sprite = textures[NonUniformResourceIndex(input.sprite)].Sample(
			samplers[MV_SAMPLER_LINEAR_CLAMP], input.uv);
	}
	else
	{
		const float radius = length(input.corner);
		sprite = float4(1.0f.xxx, smoothstep(1.0f, 0.55f, radius));
	}

	const float footprint = sprite.a;

	// The manual depth comparison, in linear metres: zero at or behind the
	// surface (which is the occlusion), ramping in over softDistance (which is
	// the softness).
	const float2 uv = input.position.xy / viewportSize;
	const float sceneRaw = sceneDepthTex.SampleLevel(samplers[MV_SAMPLER_LINEAR_CLAMP], uv, 0.0f);

	const float sceneLinear = drawc.depthLinearB / (sceneRaw + drawc.depthLinearA);
	const float spriteLinear = drawc.depthLinearB / (input.position.z + drawc.depthLinearA);

	const float soft = saturate((sceneLinear - spriteLinear) / max(drawc.softDistance, 1e-3f));

	return float4(input.color.rgb * sprite.rgb, input.color.a * footprint * soft);
}
