#include "gi/probe_grid.h"

#include <vector>

namespace mv::gi
{
	namespace
	{
		// Must match ProbeDebugConstants in gi_probe_debug.hlsl.
		struct ProbeDebugGpuConstants
		{
			f32 cameraRight[3]{};
			f32 radius = 0.35f;

			f32 cameraUp[3]{};
			f32 pad = 0.0f;
		};

		// Must match GiUpdateConstants in gi_probe_update.hlsl.
		struct GiUpdateGpuConstants
		{
			f32 anchor[3]{};
			u32 firstProbe = 0;

			f32 lightDirection[3]{};
			f32 waterLevel = 0.0f;

			f32 lightColor[3]{};
			f32 fieldWorldSize = 1.0f;

			f32 fieldHeightScale = 1.0f;
			u32 fieldResolution = 0;
			u32 probesPerFrame = 0;
			f32 pad = 0.0f;
		};
	}

	bool ProbeGrid::initialize(const std::shared_ptr<rhi::IRHI>& rhi, const Shaders& shaders)
	{
		if (!rhi || shaders.update == nullptr)
			return false;

		rhi_ = rhi;

		{
			// All zero: validity zero everywhere, so shading falls back to the sky
			// SH until the updater has been round.
			std::vector<f32> zero((size_t)kProbeCount * kRowsPerProbe * 4, 0.0f);

			rhi::BufferDesc desc{};
			desc.size = (u64)kProbeCount * kRowsPerProbe * 4 * sizeof(f32);
			desc.usage = rhi::EBufferUsage::eStorage | rhi::EBufferUsage::eStorageReadWrite |
				rhi::EBufferUsage::eTransferDst;
			desc.memoryType = rhi::EMemoryType::eDeviceLocalBuffer;

			probes_ = rhi_->createBuffer(desc);
			rhi_->uploadBuffer(probes_, zero.data(), desc.size);
		}

		{
			rhi::BindGroupLayoutDesc desc{};
			desc.bindings.push_back({
				.binding = 0, .count = 1,
				.type = rhi::EDescriptorType::eStorageBuffer,
				.stages = rhi::EShaderStage::eCompute });
			desc.bindings.push_back({
				.binding = 1, .count = 1,
				.type = rhi::EDescriptorType::eSampledImage,
				.stages = rhi::EShaderStage::eCompute });
			desc.bindings.push_back({
				.binding = 2, .count = 1,
				.type = rhi::EDescriptorType::eSampler,
				.stages = rhi::EShaderStage::eCompute });
			desc.bindings.push_back({
				.binding = 3, .count = 1,
				.type = rhi::EDescriptorType::eStorageBufferReadWrite,
				.stages = rhi::EShaderStage::eCompute });

			layout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(layout_);
			layoutDesc.pushConstantSize = sizeof(GiUpdateGpuConstants);

			pipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			rhi::ShaderDesc csDesc{ rhi::EShaderType::eCompute, shaders.update, shaders.updateSize, "CSMain" };

			rhi::ComputePipelineDesc pipelineDesc{};
			pipelineDesc.cs = rhi_->createShader(csDesc);
			pipelineDesc.layoutHandle = pipelineLayout_;

			pipeline_ = rhi_->createComputePipeline(pipelineDesc);
		}

		ready_ = pipeline_ != INVALID_HANDLE;

		return ready_;
	}

	void ProbeGrid::deinitialize()
	{
		if (rhi_ && probes_ != INVALID_HANDLE)
			rhi_->releaseBuffer(probes_);

		probes_ = INVALID_HANDLE;
		group_ = INVALID_HANDLE;
		heights_ = boundHeights_ = INVALID_HANDLE;
		boundCube_ = INVALID_HANDLE;
		fieldResolution_ = 0;
		cursor_ = 0;

		firstFrame_ = true;
		ready_ = false;
		rhi_.reset();
	}

	bool ProbeGrid::initializeDebug(
		const u32* vs, u32 vsSize,
		const u32* ps, u32 psSize,
		rhi::ETextureFormat colorFormat,
		rhi::ETextureFormat depthFormat,
		rhi::BindGroupLayoutHandle sceneLayout,
		rhi::BindGroupLayoutHandle bindlessLayout)
	{
		if (!rhi_ || vs == nullptr || ps == nullptr ||
			sceneLayout == INVALID_HANDLE || bindlessLayout == INVALID_HANDLE)
			return false;

		rhi::PipelineLayoutDesc layoutDesc{};
		layoutDesc.bindGroups.push_back(sceneLayout);
		layoutDesc.bindGroups.push_back(bindlessLayout);
		layoutDesc.pushConstantSize = sizeof(ProbeDebugGpuConstants);

		debugPipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

		rhi::ShaderDesc vsDesc{ rhi::EShaderType::eVertex, vs, vsSize, "VSMain" };
		rhi::ShaderDesc psDesc{ rhi::EShaderType::eFragment, ps, psSize, "PSMain" };

		rhi::GraphicsPipelineDesc pipelineDesc{};
		pipelineDesc.vs = rhi_->createShader(vsDesc);
		pipelineDesc.ps = rhi_->createShader(psDesc);
		pipelineDesc.layoutHandle = debugPipelineLayout_;

		// No vertex buffer: the corners come from SV_VertexID, the probe from
		// SV_InstanceID. Depth-tested against the scene but never written -- the
		// balls are an overlay, not geometry the fog or the post should see.
		pipelineDesc.depth.depthTestEnable = true;
		pipelineDesc.depth.depthWriteEnable = false;
		pipelineDesc.depth.depthCompareOp = rhi::ECompareOp::eLessEqual;

		pipelineDesc.rasterizer.cullMode = rhi::ECullMode::eNone;

		pipelineDesc.colorFormats = { colorFormat };
		pipelineDesc.depthFormat = depthFormat;

		debugPipeline_ = rhi_->createGraphicsPipeline(pipelineDesc);

		return debugPipeline_ != INVALID_HANDLE;
	}

	void ProbeGrid::recordDebug(
		rhi::CommandBufferHandle cmd,
		rhi::BindGroupHandle sceneGroup,
		rhi::BindGroupHandle bindlessGroup,
		const math::Vec3& cameraRight,
		const math::Vec3& cameraUp,
		f32 radius)
	{
		if (debugPipeline_ == INVALID_HANDLE)
			return;

		ProbeDebugGpuConstants constants{};
		constants.cameraRight[0] = cameraRight.x;
		constants.cameraRight[1] = cameraRight.y;
		constants.cameraRight[2] = cameraRight.z;
		constants.radius = radius;

		constants.cameraUp[0] = cameraUp.x;
		constants.cameraUp[1] = cameraUp.y;
		constants.cameraUp[2] = cameraUp.z;

		rhi_->bindGraphicsPipeline(cmd, debugPipeline_);
		rhi_->bindBindGroup(cmd, debugPipelineLayout_, 0, sceneGroup);
		rhi_->bindBindGroup(cmd, debugPipelineLayout_, 1, bindlessGroup);
		rhi_->pushConstants(cmd, debugPipelineLayout_, &constants, sizeof(constants), 0);

		rhi_->draw(cmd, 6, kProbeCount, 0, 0);
	}

	void ProbeGrid::setHeightField(
		rhi::BufferHandle heights, u32 resolution, f32 worldSize, f32 heightScale)
	{
		if (!ready_ || heights == INVALID_HANDLE || resolution == 0)
			return;

		heights_ = heights;
		fieldResolution_ = resolution;
		fieldWorldSize_ = worldSize;
		fieldHeightScale_ = heightScale;
	}

	void ProbeGrid::record(
		rhi::CommandBufferHandle cmd,
		const Params& params,
		rhi::TextureHandle environmentCube)
	{
		// Without a heightfield the rays have nothing to march; the zeroed buffer
		// already says "ask the sky" everywhere.
		if (!ready_ || fieldResolution_ == 0 || environmentCube == INVALID_HANDLE)
			return;

		// The lazy-create / recreate-on-change pattern: both the heights and the
		// cube can be replaced (terrain rebuild, environment rebake).
		if (group_ == INVALID_HANDLE || heights_ != boundHeights_ || environmentCube != boundCube_)
		{
			rhi::BindGroupDesc desc{};
			desc.layout = layout_;
			desc.storageBuffers.push_back({
				.binding = 0, .buffer = heights_, .offset = 0,
				.stride = sizeof(f32), .count = fieldResolution_ * fieldResolution_ });
			desc.sampledTextures.push_back({ .binding = 1, .texture = environmentCube });
			desc.samplers.push_back({
				.binding = 2,
				.sampler = { .filter = rhi::EFilterMode::eLinear, .address = rhi::EAddressMode::eClampToEdge } });
			desc.storageBuffers.push_back({
				.binding = 3, .buffer = probes_, .offset = 0,
				.stride = 16, .count = kProbeCount * kRowsPerProbe });

			group_ = rhi_->createBindGroup(desc);

			boundHeights_ = heights_;
			boundCube_ = environmentCube;
		}

		auto barrier = [&](rhi::EResourceState before, rhi::EResourceState after)
		{
			rhi::BufferBarrier b{};
			b.buffer = probes_;
			b.before = before;
			b.after = after;

			rhi_->bufferBarrier(cmd, b);
		};

		// The buffer rests shader-read for every pass that shades with it.
		barrier(firstFrame_ ? rhi::EResourceState::eUndefined : rhi::EResourceState::eShaderRead,
			rhi::EResourceState::eShaderWrite);

		GiUpdateGpuConstants constants{};
		constants.anchor[0] = params.anchor.x;
		constants.anchor[1] = params.anchor.y;
		constants.anchor[2] = params.anchor.z;
		constants.firstProbe = cursor_;

		constants.lightDirection[0] = params.lightDirection.x;
		constants.lightDirection[1] = params.lightDirection.y;
		constants.lightDirection[2] = params.lightDirection.z;
		constants.waterLevel = params.waterLevel;

		constants.lightColor[0] = params.lightIntensity;
		constants.lightColor[1] = params.lightIntensity;
		constants.lightColor[2] = params.lightIntensity;
		constants.fieldWorldSize = fieldWorldSize_;

		constants.fieldHeightScale = fieldHeightScale_;
		constants.fieldResolution = fieldResolution_;
		constants.probesPerFrame = params.probesPerFrame;

		rhi_->bindComputePipeline(cmd, pipeline_);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 0, group_);
		rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);

		rhi_->dispatch(cmd, (params.probesPerFrame + 63) / 64, 1, 1);

		barrier(rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderRead);

		cursor_ = (cursor_ + params.probesPerFrame) % kProbeCount;
		firstFrame_ = false;
	}
}
