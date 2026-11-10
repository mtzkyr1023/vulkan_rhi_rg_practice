#include "water/water_surface.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace mv::water
{
	namespace
	{
		// Must match the [numthreads] in water_ssr.hlsl.
		constexpr u32 kSsrTile = 8;

		// Must match WaterConstants in water_common.hlsli.
		struct WaterGpuConstants
		{
			f32 cameraPosition[3]{};
			f32 level = 0.0f;

			f32 cameraForward[3]{};
			f32 tanHalfFov = 0.0f;

			f32 lightDirection[3]{};
			f32 time = 0.0f;

			f32 sunIntensity = 0.0f;
			f32 iblIntensity = 0.0f;
			f32 waveScale = 0.0f;

			// refractionStrength in [0,1] plus 2 when the current ripple buffer is
			// B: the block is at its 128-byte budget, so two small values share
			// the one slot that used to be padding.
			f32 flipRefractPack = 0.0f;

			f32 extinction[3]{};
			f32 waveHeight = 0.0f;

			f32 scatterColor[3]{};
			f32 roughness = 0.0f;

			f32 viewportSize[2]{};
			f32 depthLinearA = 0.0f;
			f32 depthLinearB = 0.0f;

			f32 shoreFade = 0.0f;
			f32 reflectionStrength = 0.0f;
			f32 specularStrength = 0.0f;
			f32 ssrStrength = 0.0f;
		};

		// One filler for both pipelines. The SSR march and the surface draw have to agree
		// about the camera, the plane and above all the wave field -- a reflection bounced
		// off waves even slightly different from the ones drawn slides across them -- and
		// two hand-copied fills is how they would come to disagree.
		WaterGpuConstants makeConstants(
			const WaterParams& params,
			const WaterSurface::View& view,
			const math::Vec3& lightDirection,
			f32 sunIntensity,
			f32 iblIntensity,
			f32 time)
		{
			WaterGpuConstants constants{};

			constants.cameraPosition[0] = view.position.x;
			constants.cameraPosition[1] = view.position.y;
			constants.cameraPosition[2] = view.position.z;
			constants.level = params.level;

			const math::Vec3 forward = math::normalize(view.forward);
			constants.cameraForward[0] = forward.x;
			constants.cameraForward[1] = forward.y;
			constants.cameraForward[2] = forward.z;
			constants.tanHalfFov = std::tan(view.fovY * 0.5f);

			const math::Vec3 light = math::normalize(lightDirection);
			constants.lightDirection[0] = light.x;
			constants.lightDirection[1] = light.y;
			constants.lightDirection[2] = light.z;
			constants.time = time;

			constants.sunIntensity = sunIntensity;
			constants.iblIntensity = iblIntensity;
			constants.waveScale = params.waveScale;

			constants.extinction[0] = params.extinction.x;
			constants.extinction[1] = params.extinction.y;
			constants.extinction[2] = params.extinction.z;
			constants.waveHeight = params.waveHeight;

			constants.scatterColor[0] = params.scatterColor.x;
			constants.scatterColor[1] = params.scatterColor.y;
			constants.scatterColor[2] = params.scatterColor.z;
			constants.roughness = (std::max)(params.roughness, 0.01f);

			constants.viewportSize[0] = (f32)view.width;
			constants.viewportSize[1] = (f32)view.height;

			// The two coefficients of the projection that produced the depth buffer, so a
			// raw depth becomes a view-space distance without an inverse matrix.
			constants.depthLinearA = view.farZ / (view.nearZ - view.farZ);
			constants.depthLinearB = view.nearZ * view.farZ / (view.nearZ - view.farZ);

			constants.shoreFade = params.shoreFade;
			constants.reflectionStrength = params.reflectionStrength;
			constants.specularStrength = params.specularStrength;
			constants.ssrStrength = params.ssrStrength;

			return constants;
		}

		u32 groupCount(u32 extent)
		{
			return (extent + kSsrTile - 1) / kSsrTile;
		}

		// Must match RippleConstants in ripple_common.hlsli.
		struct RippleGpuConstants
		{
			f32 centerX = 0.0f;
			f32 centerZ = 0.0f;
			f32 radius = 0.0f;
			f32 strength = 0.0f;

			u32 flip = 0;
			f32 damping = 0.0f;
			f32 waveSpeed2 = 0.0f;
			f32 pad = 0.0f;
		};

		// The sim's fixed step, and its tuning in that step's units. 0.18 cells^2
		// per step^2 of stiffness works out to about five metres a second of ring
		// speed at this cell size, and 0.994 of damping is a few seconds of decay.
		constexpr f32 kRippleStepSeconds = 1.0f / 60.0f;
		constexpr u32 kRippleMaxSteps = 4;
		constexpr f32 kRippleDamping = 0.994f;
		constexpr f32 kRippleWaveSpeed2 = 0.18f;

		// Must match the [numthreads] in ripple_step.hlsl / ripple_inject.hlsl.
		constexpr u32 kRippleTile = 8;

		// Must match GrabConstants in water_grab.hlsl.
		struct WaterGrabGpuConstants
		{
			u32 width = 0;
			u32 height = 0;
			u32 pad[2]{};
		};
	}

	bool WaterSurface::initialize(
		const std::shared_ptr<rhi::IRHI>& rhi,
		const Shaders& shaders,
		rhi::ETextureFormat sceneColorFormat)
	{
		if (!rhi || shaders.vs == nullptr || shaders.ps == nullptr ||
			shaders.ssr == nullptr || shaders.grab == nullptr)
			return false;

		rhi_ = rhi;

		{
			rhi::BindGroupLayoutDesc desc{};
			desc.bindings.push_back({
				.binding = 0, .count = 1,
				.type = rhi::EDescriptorType::eSampledImage,
				.stages = rhi::EShaderStage::eFragment });
			desc.bindings.push_back({
				.binding = 1, .count = 1,
				.type = rhi::EDescriptorType::eSampledImage,
				.stages = rhi::EShaderStage::eFragment });
			desc.bindings.push_back({
				.binding = 2, .count = 1,
				.type = rhi::EDescriptorType::eSampler,
				.stages = rhi::EShaderStage::eFragment });

			// What the SSR march found, crossfaded over the cube by its own confidence.
			desc.bindings.push_back({
				.binding = 3, .count = 1,
				.type = rhi::EDescriptorType::eSampledImage,
				.stages = rhi::EShaderStage::eFragment });

			// Both halves of the ripple ping-pong; the constants say which is current.
			desc.bindings.push_back({
				.binding = 4, .count = 1,
				.type = rhi::EDescriptorType::eStorageBuffer,
				.stages = rhi::EShaderStage::eFragment });
			desc.bindings.push_back({
				.binding = 5, .count = 1,
				.type = rhi::EDescriptorType::eStorageBuffer,
				.stages = rhi::EShaderStage::eFragment });

			// The grab copy the refraction bends into.
			desc.bindings.push_back({
				.binding = 6, .count = 1,
				.type = rhi::EDescriptorType::eSampledImage,
				.stages = rhi::EShaderStage::eFragment });

			layout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(layout_);
			layoutDesc.pushConstantSize = sizeof(WaterGpuConstants);

			pipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);
		}

		// --- the ripple field ------------------------------------------------------

		{
			// Created whether or not the sim shaders arrived: the surface's layout
			// binds the field either way, and a zeroed field is a flat one.
			std::vector<f32> zero((size_t)kRippleResolution * kRippleResolution, 0.0f);

			rhi::BufferDesc desc{};
			desc.size = (u64)kRippleResolution * kRippleResolution * sizeof(f32);
			desc.usage = rhi::EBufferUsage::eStorage | rhi::EBufferUsage::eStorageReadWrite |
				rhi::EBufferUsage::eTransferDst;
			desc.memoryType = rhi::EMemoryType::eDeviceLocalBuffer;

			rippleA_ = rhi_->createBuffer(desc);
			rhi_->uploadBuffer(rippleA_, zero.data(), desc.size);

			rippleB_ = rhi_->createBuffer(desc);
			rhi_->uploadBuffer(rippleB_, zero.data(), desc.size);
		}

		if (shaders.rippleInject != nullptr && shaders.rippleStep != nullptr)
		{
			rhi::BindGroupLayoutDesc desc{};
			desc.bindings.push_back({
				.binding = 0, .count = 1,
				.type = rhi::EDescriptorType::eStorageBufferReadWrite,
				.stages = rhi::EShaderStage::eCompute });
			desc.bindings.push_back({
				.binding = 1, .count = 1,
				.type = rhi::EDescriptorType::eStorageBufferReadWrite,
				.stages = rhi::EShaderStage::eCompute });

			rippleLayout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(rippleLayout_);
			layoutDesc.pushConstantSize = sizeof(RippleGpuConstants);

			ripplePipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			rhi::ShaderDesc injectDesc{
				rhi::EShaderType::eCompute, shaders.rippleInject, shaders.rippleInjectSize, "CSMain" };

			rhi::ComputePipelineDesc injectPipelineDesc{};
			injectPipelineDesc.cs = rhi_->createShader(injectDesc);
			injectPipelineDesc.layoutHandle = ripplePipelineLayout_;

			rippleInjectPipeline_ = rhi_->createComputePipeline(injectPipelineDesc);

			rhi::ShaderDesc stepDesc{
				rhi::EShaderType::eCompute, shaders.rippleStep, shaders.rippleStepSize, "CSMain" };

			rhi::ComputePipelineDesc stepPipelineDesc{};
			stepPipelineDesc.cs = rhi_->createShader(stepDesc);
			stepPipelineDesc.layoutHandle = ripplePipelineLayout_;

			rippleStepPipeline_ = rhi_->createComputePipeline(stepPipelineDesc);

			rhi::BindGroupDesc groupDesc{};
			groupDesc.layout = rippleLayout_;
			groupDesc.storageBuffers.push_back({
				.binding = 0, .buffer = rippleA_, .offset = 0,
				.stride = sizeof(f32), .count = kRippleResolution * kRippleResolution });
			groupDesc.storageBuffers.push_back({
				.binding = 1, .buffer = rippleB_, .offset = 0,
				.stride = sizeof(f32), .count = kRippleResolution * kRippleResolution });

			rippleGroup_ = rhi_->createBindGroup(groupDesc);

			ripplesReady_ =
				rippleInjectPipeline_ != INVALID_HANDLE && rippleStepPipeline_ != INVALID_HANDLE;
		}

		// --- the refraction grab ---------------------------------------------------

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

			grabLayout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(grabLayout_);
			layoutDesc.pushConstantSize = sizeof(WaterGrabGpuConstants);

			grabPipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			rhi::ShaderDesc csDesc{ rhi::EShaderType::eCompute, shaders.grab, shaders.grabSize, "CSMain" };

			rhi::ComputePipelineDesc pipelineDesc{};
			pipelineDesc.cs = rhi_->createShader(csDesc);
			pipelineDesc.layoutHandle = grabPipelineLayout_;

			grabPipeline_ = rhi_->createComputePipeline(pipelineDesc);
		}

		// --- the SSR march ---------------------------------------------------------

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

			ssrLayout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(ssrLayout_);
			layoutDesc.pushConstantSize = sizeof(WaterGpuConstants);

			ssrPipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			rhi::ShaderDesc csDesc{ rhi::EShaderType::eCompute, shaders.ssr, shaders.ssrSize, "CSMain" };

			rhi::ComputePipelineDesc pipelineDesc{};
			pipelineDesc.cs = rhi_->createShader(csDesc);
			pipelineDesc.layoutHandle = ssrPipelineLayout_;

			ssrPipeline_ = rhi_->createComputePipeline(pipelineDesc);
		}

		rhi::ShaderDesc vsDesc{ rhi::EShaderType::eVertex, shaders.vs, shaders.vsSize, "VSMain" };
		rhi::ShaderDesc psDesc{ rhi::EShaderType::eFragment, shaders.ps, shaders.psSize, "PSMain" };

		rhi::GraphicsPipelineDesc pipelineDesc{};
		pipelineDesc.vs = rhi_->createShader(vsDesc);
		pipelineDesc.ps = rhi_->createShader(psDesc);
		pipelineDesc.layoutHandle = pipelineLayout_;

		// Premultiplied: the shader already scaled the body of the water by its opacity and
		// deliberately did not scale the sun glint, which sits on the surface whatever is
		// under it.
		pipelineDesc.blend.blendEnable = true;
		pipelineDesc.blend.srcColorFactor = rhi::EBlendFactor::eOne;
		pipelineDesc.blend.dstColorFactor = rhi::EBlendFactor::eOneMinusSrcAlpha;
		pipelineDesc.blend.colorOp = rhi::EBlendOp::eAdd;

		pipelineDesc.blend.srcAlphaFactor = rhi::EBlendFactor::eOne;
		pipelineDesc.blend.dstAlphaFactor = rhi::EBlendFactor::eOneMinusSrcAlpha;
		pipelineDesc.blend.alphaOp = rhi::EBlendOp::eAdd;

		// The plane is solved in the shader and compared against the scene depth there, so
		// there is nothing for the depth unit to do.
		pipelineDesc.depth.depthTestEnable = false;
		pipelineDesc.depth.depthWriteEnable = false;

		pipelineDesc.rasterizer.cullMode = rhi::ECullMode::eNone;

		pipelineDesc.colorFormats.push_back(sceneColorFormat);

		pipeline_ = rhi_->createGraphicsPipeline(pipelineDesc);

		ready_ = pipeline_ != INVALID_HANDLE && ssrPipeline_ != INVALID_HANDLE &&
			grabPipeline_ != INVALID_HANDLE;

		return ready_;
	}

	void WaterSurface::deinitialize()
	{
		if (rhi_ && reflectionTarget_ != INVALID_HANDLE)
			rhi_->releaseImage(reflectionTarget_);

		reflectionTarget_ = INVALID_HANDLE;

		if (rhi_ && refractionTarget_ != INVALID_HANDLE)
			rhi_->releaseImage(refractionTarget_);

		refractionTarget_ = INVALID_HANDLE;
		grabGroup_ = INVALID_HANDLE;
		boundGrabColor_ = INVALID_HANDLE;

		if (rhi_)
		{
			if (rippleA_ != INVALID_HANDLE) rhi_->releaseBuffer(rippleA_);
			if (rippleB_ != INVALID_HANDLE) rhi_->releaseBuffer(rippleB_);
		}

		rippleA_ = rippleB_ = INVALID_HANDLE;
		rippleGroup_ = INVALID_HANDLE;
		pendingRipples_.clear();
		rippleFlip_ = 0;
		rippleAccumulator_ = 0.0f;
		rippleFirstFrame_ = true;
		ripplesReady_ = false;

		ready_ = false;
		boundDepth_ = INVALID_HANDLE;
		boundCube_ = INVALID_HANDLE;
		boundSsrDepth_ = INVALID_HANDLE;
		boundSsrColor_ = INVALID_HANDLE;

		rhi_.reset();
	}

	void WaterSurface::resize(u32 width, u32 height)
	{
		if (!ready_)
			return;

		if (reflectionTarget_ != INVALID_HANDLE)
			rhi_->releaseImage(reflectionTarget_);

		if (refractionTarget_ != INVALID_HANDLE)
			rhi_->releaseImage(refractionTarget_);

		rhi::TextureDesc desc{};
		desc.width = (std::max)(width, 1u);
		desc.height = (std::max)(height, 1u);
		desc.depth = 1;
		desc.mipLevels = 1;

		// Half float: it holds the HDR scene colour it copied its hits from.
		desc.format = rhi::ETextureFormat::eR16G16B16A16_SFLOAT;
		desc.usage = rhi::ETextureUsage::eSampled | rhi::ETextureUsage::eStorage;
		desc.memoryType = rhi::EMemoryType::eDeviceLocalImage;

		reflectionTarget_ = rhi_->createTexture(desc);

		// The grab holds the same thing at the same size, one frame at a time.
		refractionTarget_ = rhi_->createTexture(desc);

		// The engine only resizes with the device idle, so re-pointing existing groups at
		// the replacement is safe here in a way it never is mid-frame.
		if (ssrGroup_ != INVALID_HANDLE)
			rhi_->updateBindGroupStorageTexture(ssrGroup_, 3, 0, reflectionTarget_, 0);

		if (grabGroup_ != INVALID_HANDLE)
			rhi_->updateBindGroupStorageTexture(grabGroup_, 1, 0, refractionTarget_, 0);

		if (group_ != INVALID_HANDLE)
		{
			rhi_->updateBindGroupTexture(group_, 3, 0, reflectionTarget_);
			rhi_->updateBindGroupTexture(group_, 6, 0, refractionTarget_);
		}
	}

	void WaterSurface::recordRipples(rhi::CommandBufferHandle cmd)
	{
		if (!ripplesReady_)
			return;

		auto barrier = [&](rhi::BufferHandle buffer, rhi::EResourceState before, rhi::EResourceState after)
		{
			rhi::BufferBarrier b{};
			b.buffer = buffer;
			b.before = before;
			b.after = after;

			rhi_->bufferBarrier(cmd, b);
		};

		// How many fixed steps this frame owes. Zero is common at high framerates
		// -- the injects still land, and the field simply holds until the next
		// step is due. The cap drops backlog rather than spiralling after a stall.
		u32 steps = 0;

		while (rippleAccumulator_ >= kRippleStepSeconds && steps < kRippleMaxSteps)
		{
			rippleAccumulator_ -= kRippleStepSeconds;
			steps++;
		}

		if (rippleAccumulator_ >= kRippleStepSeconds)
			rippleAccumulator_ = 0.0f;

		if (steps == 0 && pendingRipples_.empty() && !rippleFirstFrame_)
			return;

		// The field rests shader-read for the surface's pixel shader.
		const rhi::EResourceState previous =
			rippleFirstFrame_ ? rhi::EResourceState::eUndefined : rhi::EResourceState::eShaderRead;

		barrier(rippleA_, previous, rhi::EResourceState::eShaderWrite);
		barrier(rippleB_, previous, rhi::EResourceState::eShaderWrite);

		if (!pendingRipples_.empty())
		{
			rhi_->bindComputePipeline(cmd, rippleInjectPipeline_);
			rhi_->bindBindGroup(cmd, ripplePipelineLayout_, 0, rippleGroup_);

			for (const Ripple& splash : pendingRipples_)
			{
				RippleGpuConstants constants{};
				constants.centerX = splash.x;
				constants.centerZ = splash.z;

				// Clamped well under the torus so a footprint can never lap itself.
				constants.radius = std::clamp(splash.radius,
					kRippleExtent / (f32)kRippleResolution * 2.0f, kRippleExtent * 0.25f);
				constants.strength = splash.strength;
				constants.flip = rippleFlip_;

				const u32 cells =
					(u32)std::ceil(constants.radius * 2.0f / (kRippleExtent / (f32)kRippleResolution)) + 1;
				const u32 groups = (cells + kRippleTile - 1) / kRippleTile;

				rhi_->pushConstants(cmd, ripplePipelineLayout_, &constants, sizeof(constants), 0);
				rhi_->dispatch(cmd, groups, groups, 1);

				// Overlapping splashes add, so one's writes must land before the next reads.
				barrier(rippleA_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderWrite);
				barrier(rippleB_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderWrite);
			}

			pendingRipples_.clear();
		}

		if (steps > 0)
		{
			rhi_->bindComputePipeline(cmd, rippleStepPipeline_);
			rhi_->bindBindGroup(cmd, ripplePipelineLayout_, 0, rippleGroup_);

			const u32 groups = (kRippleResolution + kRippleTile - 1) / kRippleTile;

			for (u32 i = 0; i < steps; i++)
			{
				RippleGpuConstants constants{};
				constants.flip = rippleFlip_;
				constants.damping = kRippleDamping;
				constants.waveSpeed2 = kRippleWaveSpeed2;

				rhi_->pushConstants(cmd, ripplePipelineLayout_, &constants, sizeof(constants), 0);
				rhi_->dispatch(cmd, groups, groups, 1);

				// The step wrote the other buffer; it is current now.
				rippleFlip_ ^= 1;

				barrier(rippleA_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderWrite);
				barrier(rippleB_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderWrite);
			}
		}

		barrier(rippleA_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderRead);
		barrier(rippleB_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderRead);

		rippleFirstFrame_ = false;
	}

	void WaterSurface::recordSSR(
		rhi::CommandBufferHandle cmd,
		const WaterParams& params,
		const View& view,
		rhi::TextureHandle sceneDepth,
		rhi::TextureHandle sceneColor)
	{
		if (!ready_ || reflectionTarget_ == INVALID_HANDLE ||
			sceneDepth == INVALID_HANDLE || sceneColor == INVALID_HANDLE)
			return;

		// --- the refraction grab, before anything else ---------------------------
		//
		// The scene colour is readable here and a render target during the surface
		// draw, so this is the one place the copy can happen.
		if (refractionTarget_ != INVALID_HANDLE)
		{
			if (grabGroup_ == INVALID_HANDLE)
			{
				rhi::BindGroupDesc desc{};
				desc.layout = grabLayout_;
				desc.sampledTextures.push_back({ .binding = 0, .texture = sceneColor });
				desc.storageTextures.push_back({ .binding = 1, .texture = refractionTarget_, .arrayIndex = 0, .mipLevel = 0 });

				grabGroup_ = rhi_->createBindGroup(desc);
				boundGrabColor_ = sceneColor;
			}
			else if (sceneColor != boundGrabColor_)
			{
				boundGrabColor_ = sceneColor;
				rhi_->updateBindGroupTexture(grabGroup_, 0, 0, sceneColor);
			}

			rhi::TextureBarrier toWrite{};
			toWrite.texture = refractionTarget_;
			toWrite.before = rhi::EResourceState::eUndefined;
			toWrite.after = rhi::EResourceState::eShaderWrite;
			rhi_->textureBarrier(cmd, toWrite);

			WaterGrabGpuConstants grabConstants{};
			grabConstants.width = view.width;
			grabConstants.height = view.height;

			rhi_->bindComputePipeline(cmd, grabPipeline_);
			rhi_->bindBindGroup(cmd, grabPipelineLayout_, 0, grabGroup_);
			rhi_->pushConstants(cmd, grabPipelineLayout_, &grabConstants, sizeof(grabConstants), 0);

			rhi_->dispatch(cmd, groupCount(view.width), groupCount(view.height), 1);

			rhi::TextureBarrier toRead{};
			toRead.texture = refractionTarget_;
			toRead.before = rhi::EResourceState::eShaderWrite;
			toRead.after = rhi::EResourceState::eShaderRead;
			rhi_->textureBarrier(cmd, toRead);
		}

		if (ssrGroup_ == INVALID_HANDLE)
		{
			rhi::BindGroupDesc desc{};
			desc.layout = ssrLayout_;
			desc.sampledTextures.push_back({ .binding = 0, .texture = sceneDepth });
			desc.sampledTextures.push_back({ .binding = 1, .texture = sceneColor });
			desc.samplers.push_back({
				.binding = 2,
				.sampler = { .filter = rhi::EFilterMode::eLinear, .address = rhi::EAddressMode::eClampToEdge } });
			desc.storageTextures.push_back({ .binding = 3, .texture = reflectionTarget_, .arrayIndex = 0, .mipLevel = 0 });

			ssrGroup_ = rhi_->createBindGroup(desc);

			boundSsrDepth_ = sceneDepth;
			boundSsrColor_ = sceneColor;
		}
		else
		{
			if (sceneDepth != boundSsrDepth_)
			{
				boundSsrDepth_ = sceneDepth;
				rhi_->updateBindGroupTexture(ssrGroup_, 0, 0, sceneDepth);
			}

			if (sceneColor != boundSsrColor_)
			{
				boundSsrColor_ = sceneColor;
				rhi_->updateBindGroupTexture(ssrGroup_, 1, 0, sceneColor);
			}
		}

		rhi::TextureBarrier toWrite{};
		toWrite.texture = reflectionTarget_;
		toWrite.before = rhi::EResourceState::eUndefined;
		toWrite.after = rhi::EResourceState::eShaderWrite;
		rhi_->textureBarrier(cmd, toWrite);

		// The march never reads the light, but one shared filler is what keeps the two
		// pipelines' views of the surface identical, so it gets the whole block anyway.
		const WaterGpuConstants constants = makeConstants(params, view, { 0.0f, -1.0f, 0.0f }, 0.0f, 0.0f, time_);

		rhi_->bindComputePipeline(cmd, ssrPipeline_);
		rhi_->bindBindGroup(cmd, ssrPipelineLayout_, 0, ssrGroup_);
		rhi_->pushConstants(cmd, ssrPipelineLayout_, &constants, sizeof(constants), 0);

		rhi_->dispatch(cmd, groupCount(view.width), groupCount(view.height), 1);

		rhi::TextureBarrier toRead{};
		toRead.texture = reflectionTarget_;
		toRead.before = rhi::EResourceState::eShaderWrite;
		toRead.after = rhi::EResourceState::eShaderRead;
		rhi_->textureBarrier(cmd, toRead);
	}

	void WaterSurface::record(
		rhi::CommandBufferHandle cmd,
		const WaterParams& params,
		const View& view,
		const math::Vec3& lightDirection,
		f32 sunIntensity,
		f32 iblIntensity,
		rhi::TextureHandle sceneDepth,
		rhi::TextureHandle environmentCube)
	{
		if (!ready_ || reflectionTarget_ == INVALID_HANDLE ||
			sceneDepth == INVALID_HANDLE || environmentCube == INVALID_HANDLE)
			return;

		// Built on the first record rather than at initialize: neither the depth buffer nor
		// the cube exists yet when the pipeline is created.
		if (group_ == INVALID_HANDLE)
		{
			rhi::BindGroupDesc desc{};
			desc.layout = layout_;
			desc.sampledTextures.push_back({ .binding = 0, .texture = sceneDepth });
			desc.sampledTextures.push_back({ .binding = 1, .texture = environmentCube });
			desc.samplers.push_back({
				.binding = 2,
				.sampler = { .filter = rhi::EFilterMode::eLinear, .address = rhi::EAddressMode::eClampToEdge } });
			desc.sampledTextures.push_back({ .binding = 3, .texture = reflectionTarget_ });

			// Stable handles for the whole run, so unlike the depth they never
			// need re-pointing.
			desc.storageBuffers.push_back({
				.binding = 4, .buffer = rippleA_, .offset = 0,
				.stride = sizeof(f32), .count = kRippleResolution * kRippleResolution });
			desc.storageBuffers.push_back({
				.binding = 5, .buffer = rippleB_, .offset = 0,
				.stride = sizeof(f32), .count = kRippleResolution * kRippleResolution });

			// The grab is owned here like the reflection, re-pointed on resize only.
			desc.sampledTextures.push_back({ .binding = 6, .texture = refractionTarget_ });

			group_ = rhi_->createBindGroup(desc);

			boundDepth_ = sceneDepth;
			boundCube_ = environmentCube;
		}
		else
		{
			if (sceneDepth != boundDepth_)
			{
				boundDepth_ = sceneDepth;
				rhi_->updateBindGroupTexture(group_, 0, 0, sceneDepth);
			}

			if (environmentCube != boundCube_)
			{
				boundCube_ = environmentCube;
				rhi_->updateBindGroupTexture(group_, 1, 0, environmentCube);
			}
		}

		WaterGpuConstants constants = makeConstants(params, view, lightDirection, sunIntensity, iblIntensity, time_);
		constants.flipRefractPack =
			std::clamp(params.refractionStrength, 0.0f, 1.0f) + (rippleFlip_ != 0 ? 2.0f : 0.0f);

		rhi_->bindGraphicsPipeline(cmd, pipeline_);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 0, group_);
		rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);

		rhi_->draw(cmd, 3, 1, 0, 0);
	}
}
