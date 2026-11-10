#ifndef _MV_PROBE_GRID_H_
#define _MV_PROBE_GRID_H_

#include <memory>

#include "rhi/rhi.h"

#include "util/math.h"
#include "util/types.h"

namespace mv
{
	namespace gi
	{
		using namespace types;

		// GI stage two: a lattice of L1 spherical-harmonic irradiance probes on a
		// world-anchored torus, refreshed a slice per frame by a compute pass that
		// ray-marches the terrain heightfield -- sky where a ray escapes, sunlit
		// ground where it lands. Shading crossfades from the global sky SH to these
		// probes near the camera, which is where the sky occlusion and the grass
		// bounce actually show.
		//
		// The torus is the ripple field's trick one dimension up: no window ever
		// scrolls, a slot just means "the copy of my lattice cell nearest the
		// camera", and the round-robin updater keeps that meaning fresh.
		class ProbeGrid
		{
		public:
			// Must match gi_common.hlsli.
			static constexpr u32 kProbesX = 32;
			static constexpr u32 kProbesY = 8;
			static constexpr u32 kProbesZ = 32;
			static constexpr f32 kSpacing = 4.0f;

			static constexpr u32 kProbeCount = kProbesX * kProbesY * kProbesZ;

			// float4 rows per probe: L0 + validity, then the three L1 bands.
			static constexpr u32 kRowsPerProbe = 4;

			struct Shaders
			{
				const u32* update = nullptr; u32 updateSize = 0;
			};

			struct Params
			{
				math::Vec3 anchor{};
				math::Vec3 lightDirection{ 0.0f, -1.0f, 0.0f };

				// Grey, matching what the scene constants call lightColor.
				f32 lightIntensity = 1.0f;

				f32 waterLevel = 0.0f;

				// The refresh budget: the whole grid takes kProbeCount / this frames.
				u32 probesPerFrame = 256;
			};

			bool initialize(const std::shared_ptr<rhi::IRHI>& rhi, const Shaders& shaders);

			void deinitialize();

			bool isReady() const { return ready_; }

			// The terrain heights the rays march: the same normalised buffer the
			// grass and the particles read, re-pointed whenever the terrain
			// rebuilds. No updates run until one arrives.
			void setHeightField(
				rhi::BufferHandle heights, u32 resolution, f32 worldSize, f32 heightScale);

			// The probe buffer, for the scene set: kProbeCount * kRowsPerProbe
			// float4s. Valid from initialize on; all zero (and so all invalid,
			// falling back to the sky SH) until updates run.
			rhi::BufferHandle probeBuffer() const { return probes_; }

			// One round-robin slice of probe updates, outside a render pass. The
			// environment cube is what escaping rays sample, so probes track the
			// sky, clouds and all.
			void record(
				rhi::CommandBufferHandle cmd,
				const Params& params,
				rhi::TextureHandle environmentCube);

			// The debug view: one lit ball per probe, coloured by its own stored
			// irradiance. Optional -- initialize it only when the debug shaders
			// exist. The probe buffer reaches the shader through the scene set,
			// which is why the pipeline takes the scene and bindless layouts.
			bool initializeDebug(
				const u32* vs, u32 vsSize,
				const u32* ps, u32 psSize,
				rhi::ETextureFormat colorFormat,
				rhi::ETextureFormat depthFormat,
				rhi::BindGroupLayoutHandle sceneLayout,
				rhi::BindGroupLayoutHandle bindlessLayout);

			bool debugReady() const { return debugPipeline_ != INVALID_HANDLE; }

			// Draws inside the caller's render pass (colour + depth bound).
			void recordDebug(
				rhi::CommandBufferHandle cmd,
				rhi::BindGroupHandle sceneGroup,
				rhi::BindGroupHandle bindlessGroup,
				const math::Vec3& cameraRight,
				const math::Vec3& cameraUp,
				f32 radius);

		private:
			std::shared_ptr<rhi::IRHI> rhi_;

			rhi::BufferHandle probes_ = INVALID_HANDLE;

			rhi::BindGroupLayoutHandle layout_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle pipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle pipeline_ = INVALID_HANDLE;
			rhi::BindGroupHandle group_ = INVALID_HANDLE;

			rhi::BufferHandle heights_ = INVALID_HANDLE;
			u32 fieldResolution_ = 0;
			f32 fieldWorldSize_ = 1.0f;
			f32 fieldHeightScale_ = 1.0f;

			rhi::TextureHandle boundCube_ = INVALID_HANDLE;
			rhi::BufferHandle boundHeights_ = INVALID_HANDLE;

			u32 cursor_ = 0;

			rhi::PipelineLayoutHandle debugPipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle debugPipeline_ = INVALID_HANDLE;

			bool firstFrame_ = true;
			bool ready_ = false;
		};
	}
}

#endif
