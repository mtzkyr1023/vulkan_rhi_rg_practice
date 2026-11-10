#include "gi/gtao.h"

#include <algorithm>
#include <cmath>

namespace mv::gi
{
	namespace
	{
		// Must match GtaoConstants in gtao.hlsl / gtao_denoise.hlsl.
		struct GtaoGpuConstants
		{
			f32 cameraForward[3]{};
			f32 tanHalfFov = 0.0f;

			f32 cameraRight[3]{};
			f32 depthLinearA = 0.0f;

			f32 cameraUp[3]{};
			f32 depthLinearB = 0.0f;

			f32 viewportSize[2]{};
			f32 radiusWorld = 0.0f;
			f32 intensity = 0.0f;

			u32 frameIndex = 0;
			f32 pad[3]{};
		};

		// Must match the [numthreads] in both shaders.
		constexpr u32 kTile = 8;

		u32 groupCount(u32 extent)
		{
			return (extent + kTile - 1) / kTile;
		}
	}

	bool Gtao::initialize(const std::shared_ptr<rhi::IRHI>& rhi, const Shaders& shaders)
	{
		if (!rhi || shaders.main == nullptr || shaders.denoise == nullptr)
			return false;

		rhi_ = rhi;

		{
			rhi::BindGroupLayoutDesc desc{};
			desc.bindings.push_back({
				.binding = 0, .count = 1,
				.type = rhi::EDescriptorType::eSampledImage,
				.stages = rhi::EShaderStage::eCompute });
			desc.bindings.push_back({
				.binding = 1, .count = 1,
				.type = rhi::EDescriptorType::eStorageImage,
				.stages = rhi::EShaderStage::eCompute });

			mainLayout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(mainLayout_);
			layoutDesc.pushConstantSize = sizeof(GtaoGpuConstants);

			mainPipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			rhi::ShaderDesc csDesc{ rhi::EShaderType::eCompute, shaders.main, shaders.mainSize, "CSMain" };

			rhi::ComputePipelineDesc pipelineDesc{};
			pipelineDesc.cs = rhi_->createShader(csDesc);
			pipelineDesc.layoutHandle = mainPipelineLayout_;

			mainPipeline_ = rhi_->createComputePipeline(pipelineDesc);
		}

		{
			rhi::BindGroupLayoutDesc desc{};
			desc.bindings.push_back({
				.binding = 0, .count = 1,
				.type = rhi::EDescriptorType::eSampledImage,
				.stages = rhi::EShaderStage::eCompute });
			desc.bindings.push_back({
				.binding = 1, .count = 1,
				.type = rhi::EDescriptorType::eSampledImage,
				.stages = rhi::EShaderStage::eCompute });
			desc.bindings.push_back({
				.binding = 2, .count = 1,
				.type = rhi::EDescriptorType::eStorageImage,
				.stages = rhi::EShaderStage::eCompute });

			denoiseLayout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(denoiseLayout_);
			layoutDesc.pushConstantSize = sizeof(GtaoGpuConstants);

			denoisePipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			rhi::ShaderDesc csDesc{ rhi::EShaderType::eCompute, shaders.denoise, shaders.denoiseSize, "CSMain" };

			rhi::ComputePipelineDesc pipelineDesc{};
			pipelineDesc.cs = rhi_->createShader(csDesc);
			pipelineDesc.layoutHandle = denoisePipelineLayout_;

			denoisePipeline_ = rhi_->createComputePipeline(pipelineDesc);
		}

		ready_ = mainPipeline_ != INVALID_HANDLE && denoisePipeline_ != INVALID_HANDLE;

		return ready_;
	}

	void Gtao::deinitialize()
	{
		if (rhi_)
		{
			if (aoRaw_ != INVALID_HANDLE) rhi_->releaseImage(aoRaw_);
			if (aoFinal_ != INVALID_HANDLE) rhi_->releaseImage(aoFinal_);
		}

		aoRaw_ = aoFinal_ = INVALID_HANDLE;
		mainGroup_ = denoiseGroup_ = INVALID_HANDLE;
		boundDepth_ = boundDenoiseDepth_ = INVALID_HANDLE;

		ready_ = false;
		rhi_.reset();
	}

	void Gtao::resize(u32 width, u32 height)
	{
		if (!ready_)
			return;

		if (aoRaw_ != INVALID_HANDLE) rhi_->releaseImage(aoRaw_);
		if (aoFinal_ != INVALID_HANDLE) rhi_->releaseImage(aoFinal_);

		rhi::TextureDesc desc{};
		desc.width = (std::max)(width, 1u);
		desc.height = (std::max)(height, 1u);
		desc.depth = 1;
		desc.mipLevels = 1;

		// Bent normal in rgb, visibility in a: eight bits each is plenty for both.
		desc.format = rhi::ETextureFormat::eR8G8B8A8_UNORM;
		desc.usage = rhi::ETextureUsage::eSampled | rhi::ETextureUsage::eStorage;
		desc.memoryType = rhi::EMemoryType::eDeviceLocalImage;

		aoRaw_ = rhi_->createTexture(desc);
		aoFinal_ = rhi_->createTexture(desc);

		// The engine only resizes with the device idle; whoever samples aoFinal_
		// (the resolve pass's set) re-points its own descriptor after this returns.
		if (mainGroup_ != INVALID_HANDLE)
			rhi_->updateBindGroupStorageTexture(mainGroup_, 1, 0, aoRaw_, 0);

		if (denoiseGroup_ != INVALID_HANDLE)
		{
			rhi_->updateBindGroupTexture(denoiseGroup_, 0, 0, aoRaw_);
			rhi_->updateBindGroupStorageTexture(denoiseGroup_, 2, 0, aoFinal_, 0);
		}
	}

	void Gtao::record(
		rhi::CommandBufferHandle cmd,
		const Params& params,
		const View& view,
		rhi::TextureHandle sceneDepth,
		u32 frameIndex)
	{
		if (!ready_ || aoRaw_ == INVALID_HANDLE || sceneDepth == INVALID_HANDLE)
			return;

		// The fog's lazy-create / re-point pattern, twice over.
		if (mainGroup_ == INVALID_HANDLE)
		{
			rhi::BindGroupDesc desc{};
			desc.layout = mainLayout_;
			desc.sampledTextures.push_back({ .binding = 0, .texture = sceneDepth });
			desc.storageTextures.push_back({ .binding = 1, .texture = aoRaw_, .arrayIndex = 0, .mipLevel = 0 });

			mainGroup_ = rhi_->createBindGroup(desc);
			boundDepth_ = sceneDepth;
		}
		else if (sceneDepth != boundDepth_)
		{
			boundDepth_ = sceneDepth;
			rhi_->updateBindGroupTexture(mainGroup_, 0, 0, sceneDepth);
		}

		if (denoiseGroup_ == INVALID_HANDLE)
		{
			rhi::BindGroupDesc desc{};
			desc.layout = denoiseLayout_;
			desc.sampledTextures.push_back({ .binding = 0, .texture = aoRaw_ });
			desc.sampledTextures.push_back({ .binding = 1, .texture = sceneDepth });
			desc.storageTextures.push_back({ .binding = 2, .texture = aoFinal_, .arrayIndex = 0, .mipLevel = 0 });

			denoiseGroup_ = rhi_->createBindGroup(desc);
			boundDenoiseDepth_ = sceneDepth;
		}
		else if (sceneDepth != boundDenoiseDepth_)
		{
			boundDenoiseDepth_ = sceneDepth;
			rhi_->updateBindGroupTexture(denoiseGroup_, 1, 0, sceneDepth);
		}

		GtaoGpuConstants constants{};

		const math::Vec3 forward = math::normalize(view.forward);
		const math::Vec3 right = math::normalize(math::cross(forward, { 0.0f, 1.0f, 0.0f }));
		const math::Vec3 up = math::cross(right, forward);

		constants.cameraForward[0] = forward.x;
		constants.cameraForward[1] = forward.y;
		constants.cameraForward[2] = forward.z;
		constants.tanHalfFov = std::tan(view.fovY * 0.5f);

		constants.cameraRight[0] = right.x;
		constants.cameraRight[1] = right.y;
		constants.cameraRight[2] = right.z;
		constants.depthLinearA = view.farZ / (view.nearZ - view.farZ);

		constants.cameraUp[0] = up.x;
		constants.cameraUp[1] = up.y;
		constants.cameraUp[2] = up.z;
		constants.depthLinearB = view.nearZ * view.farZ / (view.nearZ - view.farZ);

		constants.viewportSize[0] = (f32)view.width;
		constants.viewportSize[1] = (f32)view.height;
		constants.radiusWorld = (std::max)(params.radius, 0.1f);
		constants.intensity = (std::max)(params.intensity, 0.0f);

		constants.frameIndex = frameIndex;

		auto barrier = [&](rhi::TextureHandle texture, rhi::EResourceState before, rhi::EResourceState after)
		{
			rhi::TextureBarrier b{};
			b.texture = texture;
			b.before = before;
			b.after = after;

			rhi_->textureBarrier(cmd, b);
		};

		// Rewritten whole every frame, so last frame's contents never matter.
		barrier(aoRaw_, rhi::EResourceState::eUndefined, rhi::EResourceState::eShaderWrite);

		rhi_->bindComputePipeline(cmd, mainPipeline_);
		rhi_->bindBindGroup(cmd, mainPipelineLayout_, 0, mainGroup_);
		rhi_->pushConstants(cmd, mainPipelineLayout_, &constants, sizeof(constants), 0);

		rhi_->dispatch(cmd, groupCount(view.width), groupCount(view.height), 1);

		barrier(aoRaw_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderRead);
		barrier(aoFinal_, rhi::EResourceState::eUndefined, rhi::EResourceState::eShaderWrite);

		rhi_->bindComputePipeline(cmd, denoisePipeline_);
		rhi_->bindBindGroup(cmd, denoisePipelineLayout_, 0, denoiseGroup_);
		rhi_->pushConstants(cmd, denoisePipelineLayout_, &constants, sizeof(constants), 0);

		rhi_->dispatch(cmd, groupCount(view.width), groupCount(view.height), 1);

		barrier(aoFinal_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderRead);
	}
}
