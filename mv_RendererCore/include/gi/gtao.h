#ifndef _MV_GTAO_H_
#define _MV_GTAO_H_

#include <memory>

#include "rhi/rhi.h"

#include "util/math.h"
#include "util/types.h"

namespace mv
{
	namespace gi
	{
		using namespace types;

		// Ground-truth ambient occlusion, from the depth buffer alone: a horizon-search
		// compute pass and a bilateral cleanup, producing a full-resolution texture the
		// resolve pass samples -- bent normal in rgb, visibility in a.
		//
		// This is stage one of the GI plan: the screen-space occlusion the IBL term has
		// never had. The irradiance probes come later and multiply into the same slot.
		class Gtao
		{
		public:
			struct Shaders
			{
				const u32* main = nullptr; u32 mainSize = 0;
				const u32* denoise = nullptr; u32 denoiseSize = 0;
			};

			struct Params
			{
				// Metres of world the horizon search covers.
				f32 radius = 1.5f;

				// An exponent on the visibility: 0 turns the effect off exactly, above
				// 1 deepens creases without clipping the open field.
				f32 intensity = 1.0f;
			};

			struct View
			{
				math::Vec3 forward;

				f32 fovY = 0.0f;
				f32 nearZ = 0.0f;
				f32 farZ = 0.0f;

				u32 width = 0;
				u32 height = 0;
			};

			bool initialize(const std::shared_ptr<rhi::IRHI>& rhi, const Shaders& shaders);

			void deinitialize();

			bool isReady() const { return ready_; }

			// Recreates both targets at the window size. Called under the engine's
			// resize wait; whoever samples aoTexture() re-points afterwards.
			void resize(u32 width, u32 height);

			// The denoised result: bent normal in rgb (0.5,0.5,0.5 encodes "use the
			// surface normal"), visibility in a.
			rhi::TextureHandle aoTexture() const { return aoFinal_; }

			// Both dispatches, outside a render pass, after the depth buffer is
			// complete and before anything shades with the result.
			void record(
				rhi::CommandBufferHandle cmd,
				const Params& params,
				const View& view,
				rhi::TextureHandle sceneDepth,
				u32 frameIndex);

		private:
			std::shared_ptr<rhi::IRHI> rhi_;

			rhi::BindGroupLayoutHandle mainLayout_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle mainPipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle mainPipeline_ = INVALID_HANDLE;
			rhi::BindGroupHandle mainGroup_ = INVALID_HANDLE;

			rhi::BindGroupLayoutHandle denoiseLayout_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle denoisePipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle denoisePipeline_ = INVALID_HANDLE;
			rhi::BindGroupHandle denoiseGroup_ = INVALID_HANDLE;

			rhi::TextureHandle aoRaw_ = INVALID_HANDLE;
			rhi::TextureHandle aoFinal_ = INVALID_HANDLE;

			rhi::TextureHandle boundDepth_ = INVALID_HANDLE;
			rhi::TextureHandle boundDenoiseDepth_ = INVALID_HANDLE;

			bool ready_ = false;
		};
	}
}

#endif
