#ifndef _MV_SSGI_H_
#define _MV_SSGI_H_

#include <memory>

#include "rhi/rhi.h"

#include "util/math.h"
#include "util/types.h"

namespace mv
{
	namespace gi
	{
		using namespace types;

		// GI stage three: screen-space one-bounce diffuse. A half-resolution march
		// against the depth buffer, gathering last frame's lit colour from a
		// history copy taken at the end of lighting -- the bounce off anything
		// with pixels, which is exactly the set the terrain probes cannot see.
		class Ssgi
		{
		public:
			struct Shaders
			{
				const u32* march = nullptr; u32 marchSize = 0;
				const u32* denoise = nullptr; u32 denoiseSize = 0;

				// The scene-colour copy at the end of lighting. The water's grab
				// shader verbatim: one texel per thread is one texel per thread.
				const u32* copy = nullptr; u32 copySize = 0;
			};

			struct View
			{
				math::Vec3 position;
				math::Vec3 forward;

				f32 fovY = 0.0f;
				f32 nearZ = 0.0f;
				f32 farZ = 0.0f;

				u32 width = 0;
				u32 height = 0;

				// Last frame's unjittered view-projection, row-major: where a world
				// point was on screen when the history was lit.
				const f32* prevViewProj = nullptr;
			};

			bool initialize(const std::shared_ptr<rhi::IRHI>& rhi, const Shaders& shaders);

			void deinitialize();

			bool isReady() const { return ready_; }

			// Recreates the half-res targets and the full-res history at the window
			// size; whoever samples giTexture() re-points afterwards.
			void resize(u32 width, u32 height);

			// The denoised half-res result: irradiance in rgb, hit confidence in a.
			rhi::TextureHandle giTexture() const { return giFinal_; }

			// The march and the denoise, outside a render pass, after the depth is
			// complete. Reads the history the previous frame's copy left.
			void record(
				rhi::CommandBufferHandle cmd,
				const View& view,
				rhi::TextureHandle sceneDepth,
				u32 frameIndex);

			// Copies the lit scene colour into the history, at the end of lighting.
			void recordHistoryCopy(rhi::CommandBufferHandle cmd, rhi::TextureHandle sceneColor);

		private:
			std::shared_ptr<rhi::IRHI> rhi_;

			rhi::BindGroupLayoutHandle marchLayout_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle marchPipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle marchPipeline_ = INVALID_HANDLE;
			rhi::BindGroupHandle marchGroup_ = INVALID_HANDLE;

			rhi::BindGroupLayoutHandle denoiseLayout_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle denoisePipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle denoisePipeline_ = INVALID_HANDLE;
			rhi::BindGroupHandle denoiseGroup_ = INVALID_HANDLE;

			rhi::BindGroupLayoutHandle copyLayout_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle copyPipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle copyPipeline_ = INVALID_HANDLE;
			rhi::BindGroupHandle copyGroup_ = INVALID_HANDLE;

			rhi::TextureHandle giRaw_ = INVALID_HANDLE;
			rhi::TextureHandle giFinal_ = INVALID_HANDLE;
			rhi::TextureHandle history_ = INVALID_HANDLE;

			rhi::TextureHandle boundMarchDepth_ = INVALID_HANDLE;
			rhi::TextureHandle boundDenoiseDepth_ = INVALID_HANDLE;
			rhi::TextureHandle boundCopyColor_ = INVALID_HANDLE;

			u32 halfWidth_ = 0;
			u32 halfHeight_ = 0;
			u32 fullWidth_ = 0;
			u32 fullHeight_ = 0;

			// Until the first copy has run the history holds nothing; the march
			// still transitions it so the layout is defined, and the one frame of
			// garbage-lit bounce disappears into the loading screen.
			bool historyWritten_ = false;

			bool ready_ = false;
		};
	}
}

#endif
