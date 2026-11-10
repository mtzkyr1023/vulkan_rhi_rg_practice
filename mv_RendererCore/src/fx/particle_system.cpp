#include "fx/particle_system.h"

#include <cstdlib>
#include <vector>

namespace mv::fx
{
	namespace
	{
		// Must match EmitConstants in particle_emit.hlsl.
		struct ParticleEmitGpuConstants
		{
			f32 position[3]{};
			u32 count = 0;

			f32 direction[3]{};
			f32 spread = 0.0f;

			f32 speed = 0.0f;
			f32 speedVariance = 0.0f;
			f32 life = 0.0f;
			f32 lifeVariance = 0.0f;

			f32 size = 0.0f;
			f32 gravityScale = 0.0f;
			u32 color = 0;
			u32 seed = 0;

			f32 intensity = 1.0f;
			u32 texture = 0xFFFFFFFFu;
			f32 lit = 1.0f;
			f32 trail = 0.0f;

			f32 turbulence = 0.0f;
			f32 turbulenceFrequency = 1.5f;
			f32 pad[2]{};
		};

		// Must match ParticleDrawConstants in particle_draw.hlsl.
		struct ParticleDrawGpuConstants
		{
			f32 depthLinearA = 0.0f;
			f32 depthLinearB = 0.0f;
			f32 softDistance = 0.6f;
			f32 pad = 0.0f;
		};

		// Must match SimConstants in particle_sim.hlsl.
		struct ParticleSimGpuConstants
		{
			f32 deltaSeconds = 0.0f;
			f32 gravity = 9.81f;
			u32 maxParticles = 0;
			f32 drag = 0.0f;

			f32 worldSize = 1.0f;
			f32 heightScale = 1.0f;
			u32 fieldResolution = 0;
			f32 restitution = 0.35f;
		};
	}

	bool ParticleSystem::initialize(
		const std::shared_ptr<rhi::IRHI>& rhi,
		const Shaders& shaders,
		rhi::ETextureFormat colorFormat,
		rhi::ETextureFormat depthFormat,
		rhi::BindGroupLayoutHandle sceneLayout,
		rhi::BindGroupLayoutHandle bindlessLayout)
	{
		if (!rhi || shaders.emit == nullptr || shaders.sim == nullptr ||
			shaders.vs == nullptr || shaders.ps == nullptr)
			return false;

		if (sceneLayout == INVALID_HANDLE || bindlessLayout == INVALID_HANDLE)
			return false;

		rhi_ = rhi;

		{
			// The pool starts dead: life is row 0's w, and a zeroed buffer is 65536
			// particles at life zero, which is exactly the resting state.
			std::vector<f32> zero((size_t)kMaxParticles * 16, 0.0f);

			rhi::BufferDesc desc{};
			desc.size = (u64)kMaxParticles * 16 * sizeof(f32);
			desc.usage = rhi::EBufferUsage::eStorage | rhi::EBufferUsage::eStorageReadWrite |
				rhi::EBufferUsage::eTransferDst;
			desc.memoryType = rhi::EMemoryType::eDeviceLocalBuffer;

			particles_ = rhi_->createBuffer(desc);
			rhi_->uploadBuffer(particles_, zero.data(), desc.size);
		}

		{
			const u32 zero[4] = { 0, 0, 0, 0 };

			rhi::BufferDesc desc{};
			desc.size = sizeof(zero);
			desc.usage = rhi::EBufferUsage::eStorage | rhi::EBufferUsage::eStorageReadWrite |
				rhi::EBufferUsage::eTransferDst;
			desc.memoryType = rhi::EMemoryType::eDeviceLocalBuffer;

			cursor_ = rhi_->createBuffer(desc);
			rhi_->uploadBuffer(cursor_, zero, sizeof(zero));
		}

		{
			// The trail history: kTrailPoints past positions per particle, zeroed
			// like the pool -- dead slots never read it.
			std::vector<f32> zero((size_t)kMaxParticles * kTrailPoints * 4, 0.0f);

			rhi::BufferDesc desc{};
			desc.size = (u64)kMaxParticles * kTrailPoints * 4 * sizeof(f32);
			desc.usage = rhi::EBufferUsage::eStorage | rhi::EBufferUsage::eStorageReadWrite |
				rhi::EBufferUsage::eTransferDst;
			desc.memoryType = rhi::EMemoryType::eDeviceLocalBuffer;

			trailHistory_ = rhi_->createBuffer(desc);
			rhi_->uploadBuffer(trailHistory_, zero.data(), desc.size);
		}

		{
			// The stand-in heightfield until the terrain hands over the real one.
			const f32 zero = 0.0f;

			rhi::BufferDesc desc{};
			desc.size = sizeof(f32);
			desc.usage = rhi::EBufferUsage::eStorage | rhi::EBufferUsage::eTransferDst;
			desc.memoryType = rhi::EMemoryType::eDeviceLocalBuffer;

			dummyHeights_ = rhi_->createBuffer(desc);
			rhi_->uploadBuffer(dummyHeights_, &zero, sizeof(zero));
		}

		// --- compute ---------------------------------------------------------------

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
			desc.bindings.push_back({
				.binding = 2, .count = 1,
				.type = rhi::EDescriptorType::eStorageBuffer,
				.stages = rhi::EShaderStage::eCompute });
			desc.bindings.push_back({
				.binding = 3, .count = 1,
				.type = rhi::EDescriptorType::eStorageBufferReadWrite,
				.stages = rhi::EShaderStage::eCompute });

			computeLayout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(computeLayout_);
			layoutDesc.pushConstantSize = sizeof(ParticleEmitGpuConstants);

			computePipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			rhi::ShaderDesc emitDesc{ rhi::EShaderType::eCompute, shaders.emit, shaders.emitSize, "CSMain" };

			rhi::ComputePipelineDesc emitPipelineDesc{};
			emitPipelineDesc.cs = rhi_->createShader(emitDesc);
			emitPipelineDesc.layoutHandle = computePipelineLayout_;

			emitPipeline_ = rhi_->createComputePipeline(emitPipelineDesc);

			rhi::ShaderDesc simDesc{ rhi::EShaderType::eCompute, shaders.sim, shaders.simSize, "CSMain" };

			rhi::ComputePipelineDesc simPipelineDesc{};
			simPipelineDesc.cs = rhi_->createShader(simDesc);
			simPipelineDesc.layoutHandle = computePipelineLayout_;

			simPipeline_ = rhi_->createComputePipeline(simPipelineDesc);

			rhi::BindGroupDesc groupDesc{};
			groupDesc.layout = computeLayout_;
			groupDesc.storageBuffers.push_back({
				.binding = 0, .buffer = particles_, .offset = 0,
				.stride = 16, .count = kMaxParticles * 4 });
			groupDesc.storageBuffers.push_back({
				.binding = 1, .buffer = cursor_, .offset = 0,
				.stride = sizeof(u32), .count = 4 });
			groupDesc.storageBuffers.push_back({
				.binding = 2, .buffer = dummyHeights_, .offset = 0,
				.stride = sizeof(f32), .count = 1 });
			groupDesc.storageBuffers.push_back({
				.binding = 3, .buffer = trailHistory_, .offset = 0,
				.stride = 16, .count = kMaxParticles * kTrailPoints });

			computeGroup_ = rhi_->createBindGroup(groupDesc);
		}

		// --- draw ------------------------------------------------------------------

		{
			rhi::BindGroupLayoutDesc desc{};
			desc.bindings.push_back({
				.binding = 0, .count = 1,
				.type = rhi::EDescriptorType::eStorageBuffer,
				.stages = rhi::EShaderStage::eVertex });
			desc.bindings.push_back({
				.binding = 1, .count = 1,
				.type = rhi::EDescriptorType::eSampledImage,
				.stages = rhi::EShaderStage::eFragment });
			desc.bindings.push_back({
				.binding = 2, .count = 1,
				.type = rhi::EDescriptorType::eStorageBuffer,
				.stages = rhi::EShaderStage::eVertex });

			drawLayout_ = rhi_->createBindGroupLayout(desc);

			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(sceneLayout);
			layoutDesc.bindGroups.push_back(bindlessLayout);
			layoutDesc.bindGroups.push_back(drawLayout_);
			layoutDesc.pushConstantSize = sizeof(ParticleDrawGpuConstants);

			drawPipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

			rhi::ShaderDesc vsDesc{ rhi::EShaderType::eVertex, shaders.vs, shaders.vsSize, "VSMain" };
			rhi::ShaderDesc psDesc{ rhi::EShaderType::eFragment, shaders.ps, shaders.psSize, "PSMain" };

			rhi::GraphicsPipelineDesc pipelineDesc{};
			pipelineDesc.vs = rhi_->createShader(vsDesc);
			pipelineDesc.ps = rhi_->createShader(psDesc);
			pipelineDesc.layoutHandle = drawPipelineLayout_;

			// No hardware depth at all: the pixel shader compares against the depth
			// texture itself, and the fade doubles as the occlusion.
			pipelineDesc.depth.depthTestEnable = false;
			pipelineDesc.depth.depthWriteEnable = false;

			pipelineDesc.rasterizer.cullMode = rhi::ECullMode::eNone;

			pipelineDesc.blend.blendEnable = true;
			pipelineDesc.blend.srcColorFactor = rhi::EBlendFactor::eSrcAlpha;
			pipelineDesc.blend.dstColorFactor = rhi::EBlendFactor::eOneMinusSrcAlpha;
			pipelineDesc.blend.colorOp = rhi::EBlendOp::eAdd;
			pipelineDesc.blend.srcAlphaFactor = rhi::EBlendFactor::eOne;
			pipelineDesc.blend.dstAlphaFactor = rhi::EBlendFactor::eOneMinusSrcAlpha;
			pipelineDesc.blend.alphaOp = rhi::EBlendOp::eAdd;

			pipelineDesc.colorFormats = { colorFormat };
			pipelineDesc.depthFormat = rhi::ETextureFormat::eUndefined;

			(void)depthFormat;

			drawPipeline_ = rhi_->createGraphicsPipeline(pipelineDesc);
		}

		ready_ = emitPipeline_ != INVALID_HANDLE && simPipeline_ != INVALID_HANDLE &&
			drawPipeline_ != INVALID_HANDLE;

		return ready_;
	}

	void ParticleSystem::deinitialize()
	{
		if (rhi_)
		{
			if (particles_ != INVALID_HANDLE) rhi_->releaseBuffer(particles_);
			if (cursor_ != INVALID_HANDLE) rhi_->releaseBuffer(cursor_);
			if (dummyHeights_ != INVALID_HANDLE) rhi_->releaseBuffer(dummyHeights_);
			if (trailHistory_ != INVALID_HANDLE) rhi_->releaseBuffer(trailHistory_);
		}

		particles_ = cursor_ = dummyHeights_ = trailHistory_ = INVALID_HANDLE;
		drawGroup_ = INVALID_HANDLE;
		boundDepth_ = INVALID_HANDLE;
		fieldResolution_ = 0;

		pending_.clear();
		firstFrame_ = true;
		ready_ = false;
		rhi_.reset();
	}

	void ParticleSystem::setHeightField(
		rhi::BufferHandle heights, u32 resolution, f32 worldSize, f32 heightScale)
	{
		if (!ready_ || heights == INVALID_HANDLE || resolution == 0)
			return;

		fieldResolution_ = resolution;
		fieldWorldSize_ = worldSize;
		fieldHeightScale_ = heightScale;

		// Re-point the compute group at the (possibly recreated) height buffer --
		// the same descriptor-re-point-on-change pattern the grass uses.
		rhi::BindGroupDesc groupDesc{};
		groupDesc.layout = computeLayout_;
		groupDesc.storageBuffers.push_back({
			.binding = 0, .buffer = particles_, .offset = 0,
			.stride = 16, .count = kMaxParticles * 4 });
		groupDesc.storageBuffers.push_back({
			.binding = 1, .buffer = cursor_, .offset = 0,
			.stride = sizeof(u32), .count = 4 });
		groupDesc.storageBuffers.push_back({
			.binding = 2, .buffer = heights, .offset = 0,
			.stride = sizeof(f32), .count = resolution * resolution });
		groupDesc.storageBuffers.push_back({
			.binding = 3, .buffer = trailHistory_, .offset = 0,
			.stride = 16, .count = kMaxParticles * kTrailPoints });

		computeGroup_ = rhi_->createBindGroup(groupDesc);
	}

	void ParticleSystem::recordSimulate(rhi::CommandBufferHandle cmd, f32 deltaSeconds)
	{
		if (!ready_)
			return;

		auto barrier = [&](rhi::BufferHandle buffer, rhi::EResourceState before, rhi::EResourceState after)
		{
			rhi::BufferBarrier b{};
			b.buffer = buffer;
			b.before = before;
			b.after = after;

			rhi_->bufferBarrier(cmd, b);
		};

		// The pool rests shader-read (the draw sampled it last frame); the cursor
		// lives its whole life as a UAV.
		const rhi::EResourceState poolPrevious =
			firstFrame_ ? rhi::EResourceState::eUndefined : rhi::EResourceState::eShaderRead;
		const rhi::EResourceState cursorPrevious =
			firstFrame_ ? rhi::EResourceState::eUndefined : rhi::EResourceState::eShaderWrite;

		barrier(particles_, poolPrevious, rhi::EResourceState::eShaderWrite);
		barrier(cursor_, cursorPrevious, rhi::EResourceState::eShaderWrite);

		// The trail history follows the pool's rhythm exactly: written by emit
		// and sim, read by the draw.
		barrier(trailHistory_, poolPrevious, rhi::EResourceState::eShaderWrite);

		// Bursts first, so a particle born this frame also takes its first step and
		// draws this frame -- effects react on the same frame as their cause.
		if (!pending_.empty())
		{
			rhi_->bindComputePipeline(cmd, emitPipeline_);
			rhi_->bindBindGroup(cmd, computePipelineLayout_, 0, computeGroup_);

			for (const Burst& burst : pending_)
			{
				ParticleEmitGpuConstants constants{};
				constants.position[0] = burst.position.x;
				constants.position[1] = burst.position.y;
				constants.position[2] = burst.position.z;
				constants.count = (std::min)(burst.count, 4096u);
				constants.direction[0] = burst.direction.x;
				constants.direction[1] = burst.direction.y;
				constants.direction[2] = burst.direction.z;
				constants.spread = burst.spread;
				constants.speed = burst.speed;
				constants.speedVariance = burst.speedVariance;
				constants.life = burst.life;
				constants.lifeVariance = burst.lifeVariance;
				constants.size = burst.size;
				constants.gravityScale = burst.gravityScale;
				constants.color = burst.color;
				constants.seed = (u32)std::rand() * 2654435761u;
				constants.intensity = burst.intensity;
				constants.texture = burst.texture;
				constants.lit = burst.lit;
				constants.trail = burst.trail;
				constants.turbulence = burst.turbulence;
				constants.turbulenceFrequency = burst.turbulenceFrequency;

				rhi_->pushConstants(cmd, computePipelineLayout_, &constants, sizeof(constants), 0);
				rhi_->dispatch(cmd, (constants.count + 63) / 64, 1, 1);

				// The cursor atomics of one burst must land before the next reads.
				barrier(cursor_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderWrite);
			}

			pending_.clear();

			barrier(particles_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderWrite);
		}

		ParticleSimGpuConstants constants{};
		constants.deltaSeconds = (std::min)(deltaSeconds, 0.05f);
		constants.gravity = 9.81f;
		constants.maxParticles = kMaxParticles;
		constants.drag = 1.2f;
		constants.worldSize = fieldWorldSize_;
		constants.heightScale = fieldHeightScale_;
		constants.fieldResolution = fieldResolution_;
		constants.restitution = 0.35f;

		rhi_->bindComputePipeline(cmd, simPipeline_);
		rhi_->bindBindGroup(cmd, computePipelineLayout_, 0, computeGroup_);
		rhi_->pushConstants(cmd, computePipelineLayout_, &constants, sizeof(constants), 0);

		rhi_->dispatch(cmd, (kMaxParticles + 63) / 64, 1, 1);

		barrier(particles_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderRead);
		barrier(trailHistory_, rhi::EResourceState::eShaderWrite, rhi::EResourceState::eShaderRead);

		firstFrame_ = false;
	}

	void ParticleSystem::recordDraw(
		rhi::CommandBufferHandle cmd,
		rhi::BindGroupHandle sceneGroup,
		rhi::BindGroupHandle bindlessGroup,
		rhi::TextureHandle sceneDepth,
		f32 nearZ, f32 farZ)
	{
		if (!ready_ || firstFrame_ || sceneDepth == INVALID_HANDLE ||
			sceneGroup == INVALID_HANDLE || bindlessGroup == INVALID_HANDLE)
			return;

		// The depth texture is engine-owned and recreated on resize: created into
		// the group on first sight, re-pointed on change -- the fog's pattern.
		if (drawGroup_ == INVALID_HANDLE)
		{
			rhi::BindGroupDesc groupDesc{};
			groupDesc.layout = drawLayout_;
			groupDesc.storageBuffers.push_back({
				.binding = 0, .buffer = particles_, .offset = 0,
				.stride = 16, .count = kMaxParticles * 4 });
			groupDesc.sampledTextures.push_back({ .binding = 1, .texture = sceneDepth });
			groupDesc.storageBuffers.push_back({
				.binding = 2, .buffer = trailHistory_, .offset = 0,
				.stride = 16, .count = kMaxParticles * kTrailPoints });

			drawGroup_ = rhi_->createBindGroup(groupDesc);
			boundDepth_ = sceneDepth;
		}
		else if (sceneDepth != boundDepth_)
		{
			boundDepth_ = sceneDepth;
			rhi_->updateBindGroupTexture(drawGroup_, 1, 0, sceneDepth);
		}

		ParticleDrawGpuConstants constants{};
		constants.depthLinearA = farZ / (nearZ - farZ);
		constants.depthLinearB = nearZ * farZ / (nearZ - farZ);
		constants.softDistance = 0.6f;

		rhi_->bindGraphicsPipeline(cmd, drawPipeline_);
		rhi_->bindBindGroup(cmd, drawPipelineLayout_, 0, sceneGroup);
		rhi_->bindBindGroup(cmd, drawPipelineLayout_, 1, bindlessGroup);
		rhi_->bindBindGroup(cmd, drawPipelineLayout_, 2, drawGroup_);
		rhi_->pushConstants(cmd, drawPipelineLayout_, &constants, sizeof(constants), 0);

		// Six vertices per ribbon segment: round billboards use only the first
		// segment and emit degenerates for the rest.
		rhi_->draw(cmd, 6 * (kTrailPoints - 1), kMaxParticles, 0, 0);
	}
}
