#include "gi/ssgi.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mv::gi
{
	namespace
	{
		// Must match SsgiConstants in ssgi_march.hlsl / ssgi_denoise.hlsl.
		// Exactly 128 bytes: the whole push budget, matrix included.
		struct SsgiGpuConstants
		{
			f32 prevViewProj[16]{};

			f32 cameraPositionFrame[4]{};

			f32 cameraForwardTan[4]{};
			f32 cameraRightA[4]{};
			f32 cameraUpB[4]{};
		};

		static_assert(sizeof(SsgiGpuConstants) == 128, "SSGI constants must fit the push budget exactly");

		// Must match GrabConstants in water_grab.hlsl, which the history copy reuses.
		struct SsgiCopyGpuConstants
		{
			u32 width = 0;
			u32 height = 0;
			u32 pad[2]{};
		};

		constexpr u32 kTile = 8;

		u32 groupCount(u32 extent)
		{
			return (extent + kTile - 1) / kTile;
		}
	}

	bool Ssgi::initialize(const std::shared_ptr<rhi::IRHI>& rhi, const Shaders& shaders)
	{
		if (!rhi || shaders.march == nullptr || shaders.denoise == nullptr || shaders.copy == nullptr)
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
				.type = rhi::EDescriptorType::eSampledImage,
				.stages = rhi::EShaderStage::eCompute });
			desc.bindings.push_back({
				.binding = 2, .count = 1,
				.type = rhi::EDescriptorType::eSampler,
				.stages = rhi::EShaderStage::eCompute });
			desc.bindings.push_back({
				.binding = 3, .count = 1,
				.type = rhi::EDescriptorType::eStorageImage,
				.stages = rhi::EShaderStage::eCompute });

			marchLayout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(marchLayout_);
			layoutDesc.pushConstantSize = sizeof(SsgiGpuConstants);

			marchPipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			rhi::ShaderDesc csDesc{ rhi::EShaderType::eCompute, shaders.march, shaders.marchSize, "CSMain" };

			rhi::ComputePipelineDesc pipelineDesc{};
			pipelineDesc.cs = rhi_->createShader(csDesc);
			pipelineDesc.layoutHandle = marchPipelineLayout_;

			marchPipeline_ = rhi_->createComputePipeline(pipelineDesc);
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
			layoutDesc.pushConstantSize = sizeof(SsgiGpuConstants);

			denoisePipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			rhi::ShaderDesc csDesc{ rhi::EShaderType::eCompute, shaders.denoise, shaders.denoiseSize, "CSMain" };

			rhi::ComputePipelineDesc pipelineDesc{};
			pipelineDesc.cs = rhi_->createShader(csDesc);
			pipelineDesc.layoutHandle = denoisePipelineLayout_;

			denoisePipeline_ = rhi_->createComputePipeline(pipelineDesc);
		}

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

			copyLayout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(copyLayout_);
			layoutDesc.pushConstantSize = sizeof(SsgiCopyGpuConstants);

			copyPipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			rhi::ShaderDesc csDesc{ rhi::EShaderType::eCompute, shaders.copy, shaders.copySize, "CSMain" };

			rhi::ComputePipelineDesc pipelineDesc{};
			pipelineDesc.cs = rhi_->createShader(csDesc);
			pipelineDesc.layoutHandle = copyPipelineLayout_;

			copyPipeline_ = rhi_->createComputePipeline(pipelineDesc);
		}

		ready_ = marchPipeline_ != INVALID_HANDLE && denoisePipeline_ != INVALID_HANDLE &&
			copyPipeline_ != INVALID_HANDLE;

		return ready_;
	}

	void Ssgi::deinitialize()
	{
		if (rhi_)
		{
			if (giRaw_ != INVALID_HANDLE) rhi_->releaseImage(giRaw_);
			if (giFinal_ != INVALID_HANDLE) rhi_->releaseImage(giFinal_);
			if (history_ != INVALID_HANDLE) rhi_->releaseImage(history_);
		}

		giRaw_ = giFinal_ = history_ = INVALID_HANDLE;
		marchGroup_ = denoiseGroup_ = copyGroup_ = INVALID_HANDLE;
		boundMarchDepth_ = boundDenoiseDepth_ = boundCopyColor_ = INVALID_HANDLE;

		historyWritten_ = false;
		ready_ = false;
		rhi_.reset();
	}

	void Ssgi::resize(u32 width, u32 height)
	{
		if (!ready_)
			return;

		if (giRaw_ != INVALID_HANDLE) rhi_->releaseImage(giRaw_);
		if (giFinal_ != INVALID_HANDLE) rhi_->releaseImage(giFinal_);
		if (history_ != INVALID_HANDLE) rhi_->releaseImage(history_);

		halfWidth_ = (std::max)(width / 2, 1u);
		halfHeight_ = (std::max)(height / 2, 1u);

		rhi::TextureDesc desc{};
		desc.width = halfWidth_;
		desc.height = halfHeight_;
		desc.depth = 1;
		desc.mipLevels = 1;

		// HDR bounce light needs the range; half resolution pays for the format.
		desc.format = rhi::ETextureFormat::eR16G16B16A16_SFLOAT;
		desc.usage = rhi::ETextureUsage::eSampled | rhi::ETextureUsage::eStorage;
		desc.memoryType = rhi::EMemoryType::eDeviceLocalImage;

		giRaw_ = rhi_->createTexture(desc);
		giFinal_ = rhi_->createTexture(desc);

		fullWidth_ = (std::max)(width, 1u);
		fullHeight_ = (std::max)(height, 1u);

		desc.width = fullWidth_;
		desc.height = fullHeight_;

		history_ = rhi_->createTexture(desc);
		historyWritten_ = false;

		if (marchGroup_ != INVALID_HANDLE)
		{
			rhi_->updateBindGroupTexture(marchGroup_, 1, 0, history_);
			rhi_->updateBindGroupStorageTexture(marchGroup_, 3, 0, giRaw_, 0);
		}

		if (denoiseGroup_ != INVALID_HANDLE)
		{
			rhi_->updateBindGroupTexture(denoiseGroup_, 0, 0, giRaw_);
			rhi_->updateBindGroupStorageTexture(denoiseGroup_, 2, 0, giFinal_, 0);
		}

		if (copyGroup_ != INVALID_HANDLE)
			rhi_->updateBindGroupStorageTexture(copyGroup_, 1, 0, history_, 0);
	}

	void Ssgi::record(
		rhi::CommandBufferHandle cmd,
		const View& view,
		rhi::TextureHandle sceneDepth,
		u32 frameIndex)
	{
		if (!ready_ || giRaw_ == INVALID_HANDLE || sceneDepth == INVALID_HANDLE ||
			view.prevViewProj == nullptr)
			return;

		if (marchGroup_ == INVALID_HANDLE)
		{
			rhi::BindGroupDesc desc{};
			desc.layout = marchLayout_;
			desc.sampledTextures.push_back({ .binding = 0, .texture = sceneDepth });
			desc.sampledTextures.push_back({ .binding = 1, .texture = history_ });
			desc.samplers.push_back({
				.binding = 2,
				.sampler = { .filter = rhi::EFilterMode::eLinear, .address = rhi::EAddressMode::eClampToEdge } });
			desc.storageTextures.push_back({ .binding = 3, .texture = giRaw_, .arrayIndex = 0, .mipLevel = 0 });

			marchGroup_ = rhi_->createBindGroup(desc);
			boundMarchDepth_ = sceneDepth;
		}
		else if (sceneDepth != boundMarchDepth_)
		{
			boundMarchDepth_ = sceneDepth;
			rhi_->updateBindGroupTexture(marchGroup_, 0, 0, sceneDepth);
		}

		if (denoiseGroup_ == INVALID_HANDLE)
		{
			rhi::BindGroupDesc desc{};
			desc.layout = denoiseLayout_;
			desc.sampledTextures.push_back({ .binding = 0, .texture = giRaw_ });
			desc.sampledTextures.push_back({ .binding = 1, .texture = sceneDepth });
			desc.storageTextures.push_back({ .binding = 2, .texture = giFinal_, .arrayIndex = 0, .mipLevel = 0 });

			denoiseGroup_ = rhi_->createBindGroup(desc);
			boundDenoiseDepth_ = sceneDepth;
		}
		else if (sceneDepth != boundDenoiseDepth_)
		{
			boundDenoiseDepth_ = sceneDepth;
			rhi_->updateBindGroupTexture(denoiseGroup_, 1, 0, sceneDepth);
		}

		// A history that was never written still needs a defined layout before the
		// march may sample it; its garbage lasts exactly one loading-screen frame.
		if (!historyWritten_)
		{
			rhi::TextureBarrier define{};
			define.texture = history_;
			define.before = rhi::EResourceState::eUndefined;
			define.after = rhi::EResourceState::eShaderRead;
			rhi_->textureBarrier(cmd, define);

			historyWritten_ = true;
		}

		SsgiGpuConstants constants{};
		std::memcpy(constants.prevViewProj, view.prevViewProj, sizeof(constants.prevViewProj));

		const math::Vec3 forward = math::normalize(view.forward);
		const math::Vec3 right = math::normalize(math::cross(forward, { 0.0f, 1.0f, 0.0f }));
		const math::Vec3 up = math::cross(right, forward);

		constants.cameraPositionFrame[0] = view.position.x;
		constants.cameraPositionFrame[1] = view.position.y;
		constants.cameraPositionFrame[2] = view.position.z;
		constants.cameraPositionFrame[3] = (f32)(frameIndex % 1024u);

		constants.cameraForwardTan[0] = forward.x;
		constants.cameraForwardTan[1] = forward.y;
		constants.cameraForwardTan[2] = forward.z;
		constants.cameraForwardTan[3] = std::tan(view.fovY * 0.5f);

		constants.cameraRightA[0] = right.x;
		constants.cameraRightA[1] = right.y;
		constants.cameraRightA[2] = right.z;
		constants.cameraRightA[3] = view.farZ / (view.nearZ - view.farZ);

		constants.cameraUpB[0] = up.x;
		constants.cameraUpB[1] = up.y;
		constants.cameraUpB[2] = up.z;
		constants.cameraUpB[3] = view.nearZ * view.farZ / (view.nearZ - view.farZ);

		auto barrier = [&](rhi::TextureHandle texture, rhi::EResourceState before, rhi::EResourceState after)
		{
			rhi::TextureBarrier b{};
			b.texture = texture;
			b.before = before;
			b.after = after;

			rhi_->textureBarrier(cmd, b);
		};

		barrier(giRaw_, rhi::EResourceState::eUndefined, rhi::EResourceState::eShaderWrite);

		rhi_->bindComputePipeline(cmd, marchPipeline_);
		rhi_->bindBindGroup(cmd, marchPipelineLayout_, 0, marchGroup_);
		rhi_->pushConstants(cmd, marchPipelineLayout_, &constants, sizeof(constants), 0);

		rhi_->dispatch(cmd, groupCount(halfWidth_), groupCount(halfHeight_), 1);

		barrier(giRaw_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderRead);
		barrier(giFinal_, rhi::EResourceState::eUndefined, rhi::EResourceState::eShaderWrite);

		rhi_->bindComputePipeline(cmd, denoisePipeline_);
		rhi_->bindBindGroup(cmd, denoisePipelineLayout_, 0, denoiseGroup_);
		rhi_->pushConstants(cmd, denoisePipelineLayout_, &constants, sizeof(constants), 0);

		rhi_->dispatch(cmd, groupCount(halfWidth_), groupCount(halfHeight_), 1);

		barrier(giFinal_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderRead);
	}

	void Ssgi::recordHistoryCopy(rhi::CommandBufferHandle cmd, rhi::TextureHandle sceneColor)
	{
		if (!ready_ || history_ == INVALID_HANDLE || sceneColor == INVALID_HANDLE)
			return;

		if (copyGroup_ == INVALID_HANDLE)
		{
			rhi::BindGroupDesc desc{};
			desc.layout = copyLayout_;
			desc.sampledTextures.push_back({ .binding = 0, .texture = sceneColor });
			desc.storageTextures.push_back({ .binding = 1, .texture = history_, .arrayIndex = 0, .mipLevel = 0 });

			copyGroup_ = rhi_->createBindGroup(desc);
			boundCopyColor_ = sceneColor;
		}
		else if (sceneColor != boundCopyColor_)
		{
			boundCopyColor_ = sceneColor;
			rhi_->updateBindGroupTexture(copyGroup_, 0, 0, sceneColor);
		}

		rhi::TextureBarrier toWrite{};
		toWrite.texture = history_;
		toWrite.before = rhi::EResourceState::eUndefined;
		toWrite.after = rhi::EResourceState::eShaderWrite;
		rhi_->textureBarrier(cmd, toWrite);

		SsgiCopyGpuConstants constants{};
		constants.width = fullWidth_;
		constants.height = fullHeight_;

		rhi_->bindComputePipeline(cmd, copyPipeline_);
		rhi_->bindBindGroup(cmd, copyPipelineLayout_, 0, copyGroup_);
		rhi_->pushConstants(cmd, copyPipelineLayout_, &constants, sizeof(constants), 0);

		rhi_->dispatch(cmd, groupCount(fullWidth_), groupCount(fullHeight_), 1);

		rhi::TextureBarrier toRead{};
		toRead.texture = history_;
		toRead.before = rhi::EResourceState::eShaderWrite;
		toRead.after = rhi::EResourceState::eShaderRead;
		rhi_->textureBarrier(cmd, toRead);

		historyWritten_ = true;
	}
}
