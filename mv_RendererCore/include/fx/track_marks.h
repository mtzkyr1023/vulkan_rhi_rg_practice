#ifndef _MV_FX_TRACK_MARKS_H_
#define _MV_FX_TRACK_MARKS_H_

#include <memory>
#include <vector>

#include "rhi/rhi.h"

#include "util/types.h"

namespace mv
{
	namespace fx
	{
		using namespace types;

		// The track-mark imprint field: how deep a tank's belts have pressed each
		// patch of ground, kept on a world-anchored torus exactly like the water's
		// ripple field -- a mark is written at frac(world / extent) and sampled back
		// at the same place, so there is no moving window to manage. Readers (the
		// visibility resolve darkens the dirt, the grass cull flattens the blades)
		// fade the marks out well inside half a repeat, which is what makes the
		// torus wrap invisible.
		//
		// The CPU queues capsule stamps -- one belt segment per side per frame --
		// and recordUpdate turns the queue into dispatches: an occasional fade so
		// ruts heal over minutes, then the stamps, then the hand-off to the readers.
		class TrackMarks
		{
		public:
			// Must match kTrackResolution / kTrackExtent in track_common.hlsli.
			static constexpr u32 kResolution = 2048;
			static constexpr f32 kExtent = 192.0f;

			struct Shaders
			{
				const u32* stamp = nullptr; u32 stampSize = 0;
				const u32* fade = nullptr; u32 fadeSize = 0;
			};

			bool initialize(const std::shared_ptr<rhi::IRHI>& rhi, const Shaders& shaders);
			void deinitialize();

			bool isReady() const { return ready_; }

			// The field itself, for the readers' bind groups: kResolution^2 floats.
			rhi::BufferHandle field() const { return field_; }

			// Queues one belt segment, world XZ metres. distanceAtA is the belt
			// metres already travelled when the segment starts -- it keeps the plate
			// pattern phase-continuous across segments -- and treadPitch is the link
			// pitch that pattern repeats at. A treadPitch of zero draws no pattern,
			// and a == b degenerates the capsule to a circle: together they make a
			// shell's scorch mark rather than a belt's rut.
			void addStamp(
				f32 ax, f32 az, f32 bx, f32 bz,
				f32 halfWidth, f32 intensity, f32 distanceAtA, f32 treadPitch);

			// The frame's dispatches, outside any render pass and before the readers:
			// fade (when due), the queued stamps, and the barriers between them.
			void recordUpdate(rhi::CommandBufferHandle cmd, f32 deltaSeconds);

		private:
			std::shared_ptr<rhi::IRHI> rhi_;

			rhi::BufferHandle field_ = INVALID_HANDLE;

			rhi::BindGroupLayoutHandle layout_ = INVALID_HANDLE;
			rhi::PipelineLayoutHandle pipelineLayout_ = INVALID_HANDLE;
			rhi::PipelineHandle stampPipeline_ = INVALID_HANDLE;
			rhi::PipelineHandle fadePipeline_ = INVALID_HANDLE;
			rhi::BindGroupHandle group_ = INVALID_HANDLE;

			struct Stamp
			{
				f32 ax, az, bx, bz;
				f32 halfWidth, intensity, distanceAtA, treadPitch;
			};

			std::vector<Stamp> stamps_;

			// Seconds since the last fade dispatch; the decay factor spends it.
			f32 fadeTimer_ = 0.0f;

			// The first frame has no previous state to name, which eUndefined covers.
			bool firstFrame_ = true;

			bool ready_ = false;
		};
	}
}

#endif
