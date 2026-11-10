#include "fx/track_marks.h"

#include <algorithm>
#include <cmath>

namespace mv::fx
{
	namespace
	{
		// Must match the [numthreads] in track_stamp.hlsl / track_fade.hlsl.
		constexpr u32 kTile = 8;

		// Ruts heal on this time constant, in seconds; the fade runs at intervals
		// with the elapsed time folded into the decay factor.
		constexpr f32 kFadeTau = 75.0f;
		constexpr f32 kFadeInterval = 0.25f;

		// Must match TrackStampConstants in track_stamp.hlsl.
		struct StampGpuConstants
		{
			f32 ax = 0.0f, az = 0.0f;
			f32 bx = 0.0f, bz = 0.0f;
			f32 halfWidth = 0.0f;
			f32 intensity = 0.0f;
			f32 distanceAtA = 0.0f;
			f32 treadPitch = 0.0f;
		};

		// Must match TrackFadeConstants in track_fade.hlsl.
		struct FadeGpuConstants
		{
			f32 decay = 1.0f;
			f32 pad[3]{};
		};
	}

	bool TrackMarks::initialize(const std::shared_ptr<rhi::IRHI>& rhi, const Shaders& shaders)
	{
		if (!rhi)
			return false;

		rhi_ = rhi;

		const u32 count = kResolution * kResolution;

		{
			rhi::BufferDesc desc{};
			desc.size = (u64)count * sizeof(f32);
			desc.usage = rhi::EBufferUsage::eStorage | rhi::EBufferUsage::eStorageReadWrite |
				rhi::EBufferUsage::eTransferDst;
			desc.memoryType = rhi::EMemoryType::eDeviceLocalBuffer;

			field_ = rhi_->createBuffer(desc);

			// A fresh field is unmarked ground.
			const std::vector<f32> zero(count, 0.0f);
			rhi_->uploadBuffer(field_, zero.data(), desc.size);
		}

		// The buffer exists -- zeroed and never written -- even without shaders, so
		// the readers that statically bind it stay safe when the pipelines are gone.
		if (shaders.stamp == nullptr || shaders.fade == nullptr)
			return false;

		{
			rhi::BindGroupLayoutDesc desc{};
			desc.bindings.push_back({
				.binding = 0, .count = 1,
				.type = rhi::EDescriptorType::eStorageBufferReadWrite,
				.stages = rhi::EShaderStage::eCompute });

			layout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(layout_);
			layoutDesc.pushConstantSize = sizeof(StampGpuConstants);

			pipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			// The fade shares the layout: same single binding, and its constants are
			// smaller than the stamp's, so the one push range serves both.
			rhi::ShaderDesc stampDesc{ rhi::EShaderType::eCompute, shaders.stamp, shaders.stampSize, "CSMain" };
			rhi::ShaderDesc fadeDesc{ rhi::EShaderType::eCompute, shaders.fade, shaders.fadeSize, "CSMain" };

			rhi::ComputePipelineDesc stampPipeline{};
			stampPipeline.cs = rhi_->createShader(stampDesc);
			stampPipeline.layoutHandle = pipelineLayout_;

			stampPipeline_ = rhi_->createComputePipeline(stampPipeline);

			rhi::ComputePipelineDesc fadePipeline{};
			fadePipeline.cs = rhi_->createShader(fadeDesc);
			fadePipeline.layoutHandle = pipelineLayout_;

			fadePipeline_ = rhi_->createComputePipeline(fadePipeline);

			rhi::BindGroupDesc groupDesc{};
			groupDesc.layout = layout_;
			groupDesc.storageBuffers.push_back({
				.binding = 0, .buffer = field_, .offset = 0,
				.stride = sizeof(f32), .count = count });

			group_ = rhi_->createBindGroup(groupDesc);
		}

		ready_ = field_ != INVALID_HANDLE &&
			stampPipeline_ != INVALID_HANDLE && fadePipeline_ != INVALID_HANDLE;

		return ready_;
	}

	void TrackMarks::deinitialize()
	{
		if (rhi_ && field_ != INVALID_HANDLE)
			rhi_->releaseBuffer(field_);

		field_ = INVALID_HANDLE;
		group_ = INVALID_HANDLE;

		stamps_.clear();

		ready_ = false;

		rhi_.reset();
	}

	void TrackMarks::addStamp(
		f32 ax, f32 az, f32 bx, f32 bz,
		f32 halfWidth, f32 intensity, f32 distanceAtA, f32 treadPitch)
	{
		if (!ready_)
			return;

		// A runaway queue means something upstream is stamping every entity every
		// frame; dropping the excess is better than an unbounded dispatch loop.
		if (stamps_.size() >= 64)
			return;

		stamps_.push_back({ ax, az, bx, bz, halfWidth, intensity, distanceAtA, treadPitch });
	}

	void TrackMarks::recordUpdate(rhi::CommandBufferHandle cmd, f32 deltaSeconds)
	{
		if (!ready_)
			return;

		fadeTimer_ += (std::max)(deltaSeconds, 0.0f);

		const bool doFade = fadeTimer_ >= kFadeInterval;

		// Nothing due: the field simply stays in the readers' state.
		if (!doFade && stamps_.empty() && !firstFrame_)
			return;

		auto barrier = [&](rhi::EResourceState before, rhi::EResourceState after)
		{
			rhi::BufferBarrier b{};
			b.buffer = field_;
			b.before = before;
			b.after = after;

			rhi_->bufferBarrier(cmd, b);
		};

		barrier(firstFrame_ ? rhi::EResourceState::eUndefined : rhi::EResourceState::eShaderRead,
			rhi::EResourceState::eShaderWrite);

		bool wrote = false;

		if (doFade)
		{
			FadeGpuConstants constants{};
			constants.decay = std::exp(-fadeTimer_ / kFadeTau);

			fadeTimer_ = 0.0f;

			rhi_->bindComputePipeline(cmd, fadePipeline_);
			rhi_->bindBindGroup(cmd, pipelineLayout_, 0, group_);
			rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);

			const u32 groups = (kResolution + kTile - 1) / kTile;
			rhi_->dispatch(cmd, groups, groups, 1);

			wrote = true;
		}

		if (!stamps_.empty())
			rhi_->bindComputePipeline(cmd, stampPipeline_);

		for (const Stamp& s : stamps_)
		{
			// Overlapping stamps race on max() without a fence between them; the
			// same-state barrier is the UAV wait that keeps a crossing rut correct.
			if (wrote)
				barrier(rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderWrite);

			StampGpuConstants constants{};
			constants.ax = s.ax; constants.az = s.az;
			constants.bx = s.bx; constants.bz = s.bz;
			constants.halfWidth = s.halfWidth;
			constants.intensity = s.intensity;
			constants.distanceAtA = s.distanceAtA;
			constants.treadPitch = s.treadPitch;

			// The dispatch covers the segment's bounding square plus the width,
			// mirroring the shader's own corner mapping.
			const f32 cell = kExtent / (f32)kResolution;
			const f32 pad = s.halfWidth + cell;

			const f32 spanX = std::abs(s.bx - s.ax) + 2.0f * pad;
			const f32 spanZ = std::abs(s.bz - s.az) + 2.0f * pad;

			const u32 groupsX = (u32)(spanX / cell / (f32)kTile) + 2;
			const u32 groupsZ = (u32)(spanZ / cell / (f32)kTile) + 2;

			rhi_->bindBindGroup(cmd, pipelineLayout_, 0, group_);
			rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);

			rhi_->dispatch(cmd, groupsX, groupsZ, 1);

			wrote = true;
		}

		stamps_.clear();

		barrier(rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderRead);

		firstFrame_ = false;
	}
}
