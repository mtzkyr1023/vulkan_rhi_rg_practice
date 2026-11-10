
// glTF metallic-roughness PBR: Cook-Torrance specular (GGX / Smith / Schlick) with a
// Lambert diffuse term, one directional light and a constant ambient stand-in for IBL.
//
// Lighting runs in linear space. Base colour and emissive are sampled through sRGB
// texture formats so the hardware decodes them, and the result is tone mapped and
// re-encoded to sRGB on the way out because the swap chain is a UNORM target.
//
// Every texture fetch takes explicit gradients: the forward path can supply the ones the
// hardware would have derived anyway, while the visibility buffer pass has no quad
// derivatives to work from and computes them from the triangle instead.

#ifndef _MV_PBR_HLSLI_
#define _MV_PBR_HLSLI_

#include "vt.hlsli"
#include "shadow.hlsli"
#include "ibl.hlsli"

static const float PI = 3.14159265359f;

// GGX / Trowbridge-Reitz normal distribution.
float distributionGGX(float NdotH, float roughness)
{
	float a = roughness * roughness;
	float a2 = a * a;
	float d = NdotH * NdotH * (a2 - 1.0f) + 1.0f;

	return a2 / max(PI * d * d, 1e-7f);
}

// Smith height-correlated visibility, already including the 1 / (4 NdotL NdotV) term.
float visibilitySmith(float NdotV, float NdotL, float roughness)
{
	float a = roughness * roughness;
	float a2 = a * a;

	float lambdaV = NdotL * sqrt(NdotV * NdotV * (1.0f - a2) + a2);
	float lambdaL = NdotV * sqrt(NdotL * NdotL * (1.0f - a2) + a2);

	return 0.5f / max(lambdaV + lambdaL, 1e-7f);
}

float3 fresnelSchlick(float cosTheta, float3 F0)
{
	return F0 + (1.0f - F0) * pow(saturate(1.0f - cosTheta), 5.0f);
}

// Roughness-aware Fresnel, used for the ambient term so rough surfaces do not pick up a
// hard rim highlight.
float3 fresnelSchlickRoughness(float cosTheta, float3 F0, float roughness)
{
	float3 maxReflectance = max((1.0f - roughness).xxx, F0);
	return F0 + (maxReflectance - F0) * pow(saturate(1.0f - cosTheta), 5.0f);
}

// Narkowicz's ACES approximation.
float3 tonemapACES(float3 x)
{
	const float a = 2.51f;
	const float b = 0.03f;
	const float c = 2.43f;
	const float d = 0.59f;
	const float e = 0.14f;

	return saturate((x * (a * x + b)) / (x * (c * x + d) + e));
}

float3 linearToSrgb(float3 linearColor)
{
	float3 low = linearColor * 12.92f;
	float3 high = 1.055f * pow(max(linearColor, 1e-5f), 1.0f / 2.4f) - 0.055f;

	return lerp(low, high, step(0.0031308f.xxx, linearColor));
}

// Builds a tangent frame from the surface normal and the position/uv gradients. glTF
// files are not required to carry TANGENT, and this avoids generating one at load time.
// Taking the gradients as arguments rather than calling ddx/ddy lets the visibility
// buffer pass reuse it, where no quad derivatives exist.
float3x3 cotangentFrame(float3 N, float3 dp1, float3 dp2, float2 duv1, float2 duv2)
{
	float3 dp2perp = cross(dp2, N);
	float3 dp1perp = cross(N, dp1);

	float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
	float3 B = dp2perp * duv1.y + dp1perp * duv2.y;

	// The floor matters: a mesh with no uv parameterisation (constant zero uvs)
	// gives T = B = 0, and rsqrt(0) times that zero is NaN in every lane -- which
	// then eats the normal, the NdotL and the whole shade. Clamped, the frame
	// degenerates to (0, 0, N) and a flat normal map falls through to N exactly.
	float invmax = rsqrt(max(max(dot(T, T), dot(B, B)), 1e-20f));

	return float3x3(T * invmax, B * invmax, N);
}

struct SurfaceInput
{
	GpuMaterial material;

	float2 uv;
	float2 uvDdx;
	float2 uvDdy;

	float3 worldPosition;
	float3 geometricNormal;

	// World-space position gradients, for the tangent frame.
	float3 positionDdx;
	float3 positionDdy;
};

// Returns the sampled base colour so callers can alpha test before doing the rest.
//
// Every material fetch goes through sampleVirtual, which resolves the page table when the
// texture has been virtualised and samples it directly when it has not. The per-material
// sampler preset is not passed along: virtual addressing has to be clamped and wrapped by
// hand, so the choice is made inside.
float4 sampleBaseColor(SurfaceInput surface)
{
	return sampleVirtual(surface.material.baseColorTexture, surface.uv, surface.uvDdx, surface.uvDdy)
		* surface.material.baseColorFactor;
}

// screenAO / bentNormal / ssgi: the screen-space GI terms, supplied by the
// visibility resolve and defaulted to "no effect" for the forward paths.
float4 shadeSurface(SurfaceInput surface, float4 baseColor,
	float screenAO = 1.0f, float3 bentNormal = float3(0.0f, 0.0f, 0.0f),
	float3 ssgi = float3(0.0f, 0.0f, 0.0f))
{
	GpuMaterial material = surface.material;

	// glTF packs roughness in G and metallic in B.
	float3 metallicRoughness = sampleVirtual(material.metallicRoughnessTexture, surface.uv, surface.uvDdx, surface.uvDdy).rgb;
	float roughness = saturate(metallicRoughness.g * material.roughnessFactor);
	float metallic = saturate(metallicRoughness.b * material.metallicFactor);

	// A perfectly smooth surface produces a singular specular lobe, so clamp it away.
	roughness = max(roughness, 0.045f);

	float occlusion = sampleVirtual(material.occlusionTexture, surface.uv, surface.uvDdx, surface.uvDdy).r;
	occlusion = lerp(1.0f, occlusion, material.occlusionStrength);

	// The tiling detail overlay: per-metre texture on top of a macro map whose
	// texels span metres. Grey-centred, so the multiply is neutral on average --
	// and because the noise's own mips converge back to grey, the effect fades
	// itself out with distance instead of shimmering on the horizon.
	// The detail normal's tangent-space xy, accumulated in the block below and
	// folded into the normal map's own sample further down. Zero when the
	// material has no detail overlay -- and zero again at distance, because the
	// packed channels' mips converge back to half grey.
	float2 detailNormal = 0.0f.xx;

	if (material.detailTiling > 0.0f)
	{
		const float4 detail = sampleVirtual(
			material.detailTexture,
			surface.uv * material.detailTiling,
			surface.uvDdx * material.detailTiling,
			surface.uvDdy * material.detailTiling);

		// A middle octave between the fine repeat and the big gradation: the
		// same texture at a sixth of the frequency, folded straight into the
		// fine layer as a grey-centred offset. Every 2.5m repeat now sits on a
		// different stretch of this 15m pattern, so no two repeats come out
		// identical -- which is what actually kills the verbatim tiling.
		const float midTiling = material.detailTiling / 6.0f;

		const float4 mid = sampleVirtual(
			material.detailTexture,
			surface.uv * midTiling,
			surface.uvDdx * midTiling,
			surface.uvDdy * midTiling);

		const float blendedDetail = saturate(detail.r + (mid.r - 0.5f) * 0.7f);

		// The packed detail normal, fine layer leading and the mid layer riding
		// under it at half strength: the surface's centimetre bumps and its
		// metre-scale undulation, both gone at the distance their mips grey out.
		detailNormal = ((detail.ba * 2.0f - 1.0f) + (mid.ba * 2.0f - 1.0f) * 0.5f) * 0.75f;

		// And the same texture again at a twenty-fourth of the frequency: soft
		// patches tens of metres across. The stipple's own strength drifts from
		// patch to patch, and a large-scale light/dark gradation rides
		// underneath it, far past the distance where the fine layer has faded
		// to grey.
		const float macroTiling = material.detailTiling / 24.0f;

		const float3 macro = sampleVirtual(
			material.detailTexture,
			surface.uv * macroTiling,
			surface.uvDdx * macroTiling,
			surface.uvDdy * macroTiling).rgb;

		const float detailAmount = saturate(0.4f + 0.2f * macro.g);

		baseColor.rgb *= lerp(1.0f, blendedDetail * 2.0f, detailAmount);
		baseColor.rgb *= 0.82f + 0.36f * macro.r;

		roughness = saturate(roughness
			* (0.7f + 0.6f * detail.g)
			* (0.9f + 0.2f * mid.g)
			* (0.85f + 0.3f * macro.r));
	}

	float3 emissive = sampleVirtual(material.emissiveTexture, surface.uv, surface.uvDdx, surface.uvDdy).rgb * material.emissiveFactor;

	float3 geometricNormal = normalize(surface.geometricNormal);
	float3 V = normalize(cameraPosition - surface.worldPosition);

	// Two-sided shading: culling is off for double-sided materials, so back faces need
	// their normal flipped or they light as if they faced away.
	if (dot(geometricNormal, V) < 0.0f)
	{
		geometricNormal = -geometricNormal;
	}

	float3 tangentNormal = sampleVirtual(material.normalTexture, surface.uv, surface.uvDdx, surface.uvDdy).rgb * 2.0f - 1.0f;
	tangentNormal.xy *= material.normalScale;

	// The detail normal rides on top of the macro map's: an offset in the same
	// tangent frame, so the ground's baked slopes keep their say and the detail
	// only roughens them.
	tangentNormal.xy += detailNormal;

	float3x3 TBN = cotangentFrame(geometricNormal, surface.positionDdx, surface.positionDdy, surface.uvDdx, surface.uvDdy);
	float3 N = normalize(mul(tangentNormal, TBN));

	float3 L = -normalize(lightDirection);
	float3 H = normalize(V + L);

	float NdotV = saturate(dot(N, V)) + 1e-5f;
	float NdotL = saturate(dot(N, L));
	float NdotH = saturate(dot(N, H));
	float VdotH = saturate(dot(V, H));

	// Dielectrics reflect ~4% at normal incidence; metals use their albedo as F0 and have
	// no diffuse term.
	float3 F0 = lerp(0.04f.xxx, baseColor.rgb, metallic);
	float3 diffuseColor = baseColor.rgb * (1.0f - metallic);

	float3 F = fresnelSchlick(VdotH, F0);
	float D = distributionGGX(NdotH, roughness);
	float Vis = visibilitySmith(NdotV, NdotL, roughness);

	float3 specular = F * D * Vis;
	float3 diffuse = (1.0f - F) * diffuseColor / PI;

	float3 direct = (diffuse + specular) * lightColor * NdotL;

	// Only the direct term is occluded. The ambient stand-in represents light arriving from
	// every direction, which a single directional shadow says nothing about.
	//
	// The bias is applied against the geometric normal rather than the mapped one: the depth
	// in the shadow map came from the real triangle, so that is the surface the offset has
	// to escape.
	direct *= shadowFactor(surface.worldPosition, geometricNormal, NdotL);

	// And the clouds, which occlude the same term for the same reason. Multiplied rather
	// than combined with a min: a point under both a hill and a cloud is darker than under
	// either, and two independent occluders multiply.
	direct *= cloudShadowFactor(surface.worldPosition);

	// Image based lighting: diffuse irradiance reconstructed from nine coefficients, and
	// specular from the roughness-prefiltered sky. This replaces the constant ambient that
	// stood in for it, so a surface facing the sky is now brighter than one facing the
	// ground rather than both receiving the same grey.
	float3 ambient = evaluateIBL(
		N, V, F0, diffuseColor, roughness, occlusion, surface.worldPosition, screenAO, bentNormal, ssgi);

	float3 color = direct * occlusion + ambient + emissive;

	// Linear radiance, not a display value. Tone mapping and the sRGB encode are the last
	// step of the post-process chain now, which is what lets everything in between work in
	// the range the lighting actually produced.
	return float4(color, baseColor.a);
}

#endif
