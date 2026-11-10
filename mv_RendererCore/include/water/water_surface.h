#ifndef _MV_WATER_SURFACE_H_
#define _MV_WATER_SURFACE_H_

#include <memory>
#include <vector>

#include "rhi/rhi.h"

#include "util/math.h"
#include "util/types.h"

namespace mv
{
	namespace water
	{
		using namespace types;

		struct WaterParams
		{
			// World height of the surface. Everything below it is under water, which for a
			// terrain generated in [0, heightScale] means this is what decides how much of
			// it is coast.
			f32 level = 70.0f;

			// Metres across one repeat of the coarsest wave octave, and metres of amplitude.
			// Only the normal is ever displaced -- the surface itself stays a plane, which at
			// these scales is a difference no one can see and a pass no one has to write.
			//
			// So what these two really set is an angle, and an angle is what has to be
			// plausible: about a tenth of the wavelength in amplitude, which is roughly where
			// real water sits. Much under that and the surface is a mirror, with a sun
			// highlight so narrow no pixel centre ever lands in it.
			f32 waveScale = 12.0f;
			f32 waveHeight = 0.9f;

			f32 waveSpeed = 0.6f;

			// What a metre of water takes out of each channel. Red first, by an order of
			// magnitude, which is the whole of why water is blue.
			math::Vec3 extinction{ 0.16f, 0.045f, 0.028f };

			// What comes back out of the body of it.
			math::Vec3 scatterColor{ 0.02f, 0.13f, 0.16f };

			// Low, because water is smooth. It is not zero because a perfect mirror picks
			// mip zero of the environment and aliases into a field of fireflies at the far
			// end of the surface.
			f32 roughness = 0.10f;

			// Retired with the refraction: the waterline now comes out of the absorption
			// going to one as the path goes to zero. Kept so the constants block, which
			// is at its 128-byte budget, does not have to be re-laid-out.
			f32 shoreFade = 3.0f;

			f32 reflectionStrength = 1.0f;
			f32 specularStrength = 12.0f;

			// How much of the Snell bend reaches the screen: 1 is the projected
			// probe, 0 looks straight through. A master fader, like the SSR's.
			f32 refractionStrength = 1.0f;

			// How much of the screen-space reflection to lay over the cube one. The two are
			// crossfaded by the march's own confidence, so this is a master fader rather
			// than a mix: zero skips the march outright.
			f32 ssrStrength = 1.0f;

			bool enabled = true;
		};

		// The water surface: one fullscreen pass that intersects a plane.
		//
		// No geometry and no depth attachment. The plane is solved per pixel from the view
		// ray, and the scene depth arrives as a texture -- which it has to anyway, because
		// how far the light travelled through the water is what decides its colour, and a
		// depth test would only have said whether there is any.
		class WaterSurface
		{
		public:
			struct Shaders
			{
				const u32* vs = nullptr; u32 vsSize = 0;
				const u32* ps = nullptr; u32 psSize = 0;

				// The SSR march. Required: the pixel shader statically binds the texture
				// the march writes, so there is no water without it.
				const u32* ssr = nullptr; u32 ssrSize = 0;

				// The scene-colour grab the refraction reads through. Required for the
				// same reason as the march.
				const u32* grab = nullptr; u32 grabSize = 0;

				// The interactive ripple sim. Optional: without the pair the surface
				// still draws, it just never reacts -- the (zeroed) field is bound to
				// the pixel shader either way.
				const u32* rippleInject = nullptr; u32 rippleInjectSize = 0;
				const u32* rippleStep = nullptr; u32 rippleStepSize = 0;
			};

			bool initialize(
				const std::shared_ptr<rhi::IRHI>& rhi,
				const Shaders& shaders,
				rhi::ETextureFormat sceneColorFormat);

			void deinitialize();

			bool isReady() const { return ready_; }

			// Advances the waves. Separate from record so a paused frame does not move
			// them, exactly as the cloud layer's wind is.
			void advance(f32 deltaSeconds, const WaterParams& params)
			{
				time_ += deltaSeconds * params.waveSpeed;

				// The ripple sim accumulates real time: its wave speed comes from its
				// own step, not from how fast the ambient waves drift.
				rippleAccumulator_ += deltaSeconds;
			}

			// Queues one splash into the ripple field: metres of footprint, metres of
			// lift. Safe to call whether or not the sim shaders arrived.
			void addRipple(const math::Vec3& position, f32 radius, f32 strength)
			{
				if (ripplesReady_)
					pendingRipples_.push_back({ position.x, position.z, radius, strength });
			}

			bool ripplesReady() const { return ripplesReady_; }

			// The inject dispatches and the fixed-rate wave steps, outside a render
			// pass, before the pass that draws the surface.
			void recordRipples(rhi::CommandBufferHandle cmd);

			struct View
			{
				math::Vec3 position;
				math::Vec3 forward;

				f32 fovY = 0.0f;
				f32 nearZ = 0.0f;
				f32 farZ = 0.0f;

				u32 width = 0;
				u32 height = 0;
			};

			// Sizes the reflection target to the window. Full resolution, unlike the cloud
			// march: a reflected ridge line is not a low-frequency thing. Called under the
			// engine's resize wait, so re-pointing the descriptors here is safe.
			void resize(u32 width, u32 height);

			// The SSR march, as a dispatch. Has to run before the render pass the surface
			// draws inside, and after everything the reflection should contain is in the
			// scene colour -- which is also why it cannot be part of the water pixel
			// shader: during that draw the scene colour is the render target.
			void recordSSR(
				rhi::CommandBufferHandle cmd,
				const WaterParams& params,
				const View& view,
				rhi::TextureHandle sceneDepth,
				rhi::TextureHandle sceneColor);

			// Draws into whatever colour target is bound. The scene depth and the
			// environment cube are named in a descriptor, so they are re-pointed only when
			// they actually change -- rewriting a set a frame in flight is still reading is
			// a race on both APIs and a validation error on one.
			// sunIntensity scales the glint; iblIntensity scales the cube reflection and the
			// scattered body colour, so the water dims with the same knob as everything else
			// the environment lights. The SSR term is exempt on purpose: it is a copy of
			// scene colour that was already lit -- and already scaled -- once.
			void record(
				rhi::CommandBufferHandle cmd,
				const WaterParams& params,
				const View& view,
				const math::Vec3& lightDirection,
				f32 sunIntensity,
				f32 iblIntensity,
				rhi::TextureHandle sceneDepth,
				rhi::TextureHandle environmentCube);

		private:
			std::shared_ptr<rhi::IRHI> rhi_;

			rhi::BindGroupLayoutHandle layout_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle pipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle pipeline_ = INVALID_HANDLE;
			rhi::BindGroupHandle group_ = INVALID_HANDLE;

			rhi::TextureHandle boundDepth_ = INVALID_HANDLE;
			rhi::TextureHandle boundCube_ = INVALID_HANDLE;

			// --- screen-space reflection ---------------------------------------------

			rhi::BindGroupLayoutHandle ssrLayout_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle ssrPipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle ssrPipeline_ = INVALID_HANDLE;
			rhi::BindGroupHandle ssrGroup_ = INVALID_HANDLE;

			// Reflected colour in rgb, the march's confidence in a. Owned here and stable
			// across frames, so the surface's descriptor for it never has to move.
			rhi::TextureHandle reflectionTarget_ = INVALID_HANDLE;

			rhi::TextureHandle boundSsrDepth_ = INVALID_HANDLE;
			rhi::TextureHandle boundSsrColor_ = INVALID_HANDLE;

			// --- refraction grab -----------------------------------------------------
			//
			// The scene colour, copied by a dispatch in the pre-pass so the pixel
			// shader can bend a ray into it while blending over the original.

			rhi::BindGroupLayoutHandle grabLayout_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle grabPipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle grabPipeline_ = INVALID_HANDLE;
			rhi::BindGroupHandle grabGroup_ = INVALID_HANDLE;

			rhi::TextureHandle refractionTarget_ = INVALID_HANDLE;
			rhi::TextureHandle boundGrabColor_ = INVALID_HANDLE;

			// --- interactive ripples -------------------------------------------------
			//
			// A wave-equation heightfield on a world-anchored torus, ping-ponged
			// between two buffers by a fixed-rate compute step. World-anchored means
			// no window ever moves: a splash is written at frac(world / extent) and
			// the pixel shader samples it back at the same place.

		public:
			// Must match ripple_common.hlsli. Power of two: the wrap is a mask.
			static constexpr u32 kRippleResolution = 256;
			static constexpr f32 kRippleExtent = 48.0f;

		private:
			struct Ripple
			{
				f32 x, z, radius, strength;
			};

			rhi::BufferHandle rippleA_ = INVALID_HANDLE;
			rhi::BufferHandle rippleB_ = INVALID_HANDLE;

			rhi::BindGroupLayoutHandle rippleLayout_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle ripplePipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle rippleInjectPipeline_ = INVALID_HANDLE;
			rhi::PipelineHandle rippleStepPipeline_ = INVALID_HANDLE;
			rhi::BindGroupHandle rippleGroup_ = INVALID_HANDLE;

			std::vector<Ripple> pendingRipples_;

			// Which buffer holds the newest heights, and the fixed-step clock: the
			// sim runs at 60 Hz however fast the frames come, or the wave speed and
			// the damping would both be framerate.
			u32 rippleFlip_ = 0;
			f32 rippleAccumulator_ = 0.0f;

			bool rippleFirstFrame_ = true;
			bool ripplesReady_ = false;

			f32 time_ = 0.0f;

			bool ready_ = false;
		};
	}
}

#endif
