// Copies the scene colour into the water's grab target, one texel per thread.
//
// The refraction in the water pixel shader needs to read the scene colour, and
// the scene colour is the render target that same draw is blending into --
// which is the whole reason the surface never refracted before. The copy runs
// in the pre-pass alongside the SSR march, where the graph already has the
// scene colour in a readable state, and what it captures is exactly what a ray
// bent at the surface should land on: everything drawn behind the water.

// Must match WaterGrabGpuConstants in water_surface.cpp.
struct GrabConstants
{
	uint width;
	uint height;
	uint2 _pad;
};

#ifdef MV_TARGET_VULKAN
[[vk::push_constant]] GrabConstants grabc;
#else
ConstantBuffer<GrabConstants> grabc : register(b0, space9);
#endif

Texture2D<float4> sceneColor : register(t0, space0);

#ifdef MV_TARGET_VULKAN
[[vk::image_format("rgba16f")]] RWTexture2D<float4> grabTarget : register(u1, space0);
#else
RWTexture2D<float4> grabTarget : register(u1, space0);
#endif

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= grabc.width || id.y >= grabc.height)
		return;

	grabTarget[id.xy] = sceneColor.Load(int3(id.xy, 0));
}
