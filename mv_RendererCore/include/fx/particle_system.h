#ifndef _MV_PARTICLE_SYSTEM_H_
#define _MV_PARTICLE_SYSTEM_H_

#include <memory>
#include <vector>

#include "rhi/rhi.h"

#include "util/math.h"
#include "util/types.h"

namespace mv
{
	namespace fx
	{
		using namespace types;

		// A GPU-resident particle pool: bursts are queued from gameplay, spawned by
		// an emit dispatch into a ring (an atomic cursor overwrites the oldest),
		// stepped by a sim dispatch, and drawn as camera-facing quads -- one
		// instance per slot, dead slots collapsing to nothing.
		//
		// Nothing about a particle ever touches the CPU after the burst request:
		// the same shape as the sculpt world, for the same reason.
		class ParticleSystem
		{
		public:
			static constexpr u32 kMaxParticles = 65536;

			// Past positions per particle, for the bending trail ribbons. Entry 0
			// is always the current position; the rest are samples spaced
			// trail / (kTrailPoints - 1) seconds apart.
			static constexpr u32 kTrailPoints = 8;

			struct Shaders
			{
				const u32* emit = nullptr; u32 emitSize = 0;
				const u32* sim = nullptr; u32 simSize = 0;
				const u32* vs = nullptr; u32 vsSize = 0;
				const u32* ps = nullptr; u32 psSize = 0;
			};

			// One burst. Colours are 0xAABBGGRR like the HUD's.
			struct Burst
			{
				math::Vec3 position{};
				math::Vec3 direction{ 0.0f, 1.0f, 0.0f };

				u32 count = 16;

				// 0 is a jet along the direction, 1 an even puff.
				f32 spread = 0.6f;

				f32 speed = 3.0f;
				f32 speedVariance = 1.0f;

				f32 life = 0.8f;
				f32 lifeVariance = 0.3f;

				f32 size = 0.12f;

				// 1 falls like a stone, 0 hangs like dust.
				f32 gravityScale = 1.0f;

				u32 color = 0xFFFFFFFFu;

				// Radiance multiplier against the HDR chain.
				f32 intensity = 1.5f;

				// Bindless texture index (MaterialSystem::registerTexture) for the
				// sprite, tinted by color. The invalid index keeps the procedural
				// round dot every effect used before textures existed.
				u32 texture = 0xFFFFFFFFu;

				// How much the probe/sky ambient lights the particle: 1 for dust
				// and spray that live in the world's light (darker in shade, green
				// over grass), 0 for muzzle flash and tracers that ARE light.
				f32 lit = 1.0f;

				// Velocity-stretched streak: the quad spans this many seconds of
				// the particle's own motion (sparks, tracers, rain). Zero keeps
				// the round camera-facing billboard.
				f32 trail = 0.0f;

				// A cheap sin-field wobble force: strength in m/s^2, and how many
				// field cycles per metre. Zero is the plain ballistic motion.
				f32 turbulence = 0.0f;
				f32 turbulenceFrequency = 1.5f;
			};

			bool initialize(
				const std::shared_ptr<rhi::IRHI>& rhi,
				const Shaders& shaders,
				rhi::ETextureFormat colorFormat,
				rhi::ETextureFormat depthFormat,
				rhi::BindGroupLayoutHandle sceneLayout,
				rhi::BindGroupLayoutHandle bindlessLayout);

			void deinitialize();

			bool isReady() const { return ready_; }

			void emit(const Burst& burst) { if (ready_) pending_.push_back(burst); }

			// The terrain heights the sim bounces off: the same normalised buffer the
			// grass reads, re-pointed here whenever the terrain rebuilds. Without one
			// the bounce is simply off.
			void setHeightField(
				rhi::BufferHandle heights, u32 resolution, f32 worldSize, f32 heightScale);

			// The emit and sim dispatches, outside a render pass, once per frame.
			void recordSimulate(rhi::CommandBufferHandle cmd, f32 deltaSeconds);

			// The instanced quad draw, inside a colour-only render pass: the depth
			// buffer arrives as a texture, and the pixel shader does its own soft
			// comparison against it. nearZ/farZ must be the frame's actual planes.
			void recordDraw(
				rhi::CommandBufferHandle cmd,
				rhi::BindGroupHandle sceneGroup,
				rhi::BindGroupHandle bindlessGroup,
				rhi::TextureHandle sceneDepth,
				f32 nearZ, f32 farZ);

		private:
			std::shared_ptr<rhi::IRHI> rhi_;

			rhi::BufferHandle particles_ = INVALID_HANDLE;
			rhi::BufferHandle cursor_ = INVALID_HANDLE;
			rhi::BufferHandle trailHistory_ = INVALID_HANDLE;

			// A four-byte stand-in until a real heightfield arrives: the layout wants
			// the binding filled either way.
			rhi::BufferHandle dummyHeights_ = INVALID_HANDLE;

			u32 fieldResolution_ = 0;
			f32 fieldWorldSize_ = 1.0f;
			f32 fieldHeightScale_ = 1.0f;

			rhi::BindGroupLayoutHandle computeLayout_ = INVALID_HANDLE;
			rhi::BindGroupHandle computeGroup_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle computePipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle emitPipeline_ = INVALID_HANDLE;
			rhi::PipelineHandle simPipeline_ = INVALID_HANDLE;

			rhi::BindGroupLayoutHandle drawLayout_ = INVALID_HANDLE;
			rhi::BindGroupHandle drawGroup_ = INVALID_HANDLE;
			rhi::TextureHandle boundDepth_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle drawPipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle drawPipeline_ = INVALID_HANDLE;

			std::vector<Burst> pending_;

			bool firstFrame_ = true;
			bool ready_ = false;
		};
	}
}

#endif
