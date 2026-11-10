#include "props/prop_renderer.h"

#include <cstring>

namespace mv::props
{
	namespace
	{
		// Must match PropConstants in prop.hlsl.
		struct PropGpuConstants
		{
			f32 model[16]{};

			u32 materialIndex = 0;
			f32 uvScroll[2]{};
			f32 pad = 0.0f;
		};

		static_assert(sizeof(PropGpuConstants) == 80, "the prop push constants must stay inside the guaranteed block");

		// Must match PropShadowConstants in shadow_prop.hlsl. Same block with the
		// cascade index in what the main pass leaves as padding.
		struct PropShadowGpuConstants
		{
			f32 model[16]{};

			u32 materialIndex = 0;
			u32 cascadeIndex = 0;
			f32 pad[2]{};
		};

		static_assert(sizeof(PropShadowGpuConstants) == 80, "the prop shadow push constants must stay inside the guaranteed block");
	}

	bool PropRenderer::initialize(
		const std::shared_ptr<rhi::IRHI>& rhi,
		const Shaders& shaders,
		const std::vector<rhi::ETextureFormat>& colorFormats,
		rhi::ETextureFormat depthFormat,
		rhi::BindGroupLayoutHandle sceneLayout,
		rhi::BindGroupLayoutHandle bindlessLayout)
	{
		if (!rhi || shaders.vs == nullptr || shaders.ps == nullptr)
			return false;

		if (sceneLayout == INVALID_HANDLE || bindlessLayout == INVALID_HANDLE)
			return false;

		rhi_ = rhi;

		{
			rhi::PipelineLayoutDesc layoutDesc{};
			layoutDesc.bindGroups.push_back(sceneLayout);
			layoutDesc.bindGroups.push_back(bindlessLayout);
			layoutDesc.pushConstantSize = sizeof(PropGpuConstants);

			pipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);
		}

		rhi::ShaderDesc vsDesc{ rhi::EShaderType::eVertex, shaders.vs, shaders.vsSize, "VSMain" };
		rhi::ShaderDesc psDesc{ rhi::EShaderType::eFragment, shaders.ps, shaders.psSize, "PSMain" };

		rhi::GraphicsPipelineDesc pipelineDesc{};
		pipelineDesc.vs = rhi_->createShader(vsDesc);
		pipelineDesc.ps = rhi_->createShader(psDesc);
		pipelineDesc.layoutHandle = pipelineLayout_;

		// The same vertex the whole engine feeds: position, normal, uv.
		pipelineDesc.vertexLayout.bindings.push_back({
			.binding = 0, .stride = sizeof(asset::ModelVertex), .perInstance = false });
		pipelineDesc.vertexLayout.attributes.push_back({
			.location = 0, .semanticName = "POSITION", .semanticIndex = 0,
			.binding = 0, .format = rhi::EVertexFormat::eFloat3, .offset = (u32)offsetof(asset::ModelVertex, position) });
		pipelineDesc.vertexLayout.attributes.push_back({
			.location = 1, .semanticName = "NORMAL", .semanticIndex = 0,
			.binding = 0, .format = rhi::EVertexFormat::eFloat3, .offset = (u32)offsetof(asset::ModelVertex, normal) });
		pipelineDesc.vertexLayout.attributes.push_back({
			.location = 2, .semanticName = "TEXCOORD", .semanticIndex = 0,
			.binding = 0, .format = rhi::EVertexFormat::eFloat2, .offset = (u32)offsetof(asset::ModelVertex, uv) });

		// Geometry like any other: depth-tested, depth-writing, opaque.
		pipelineDesc.depth.depthTestEnable = true;
		pipelineDesc.depth.depthWriteEnable = true;
		pipelineDesc.depth.depthCompareOp = rhi::ECompareOp::eLessEqual;

		pipelineDesc.rasterizer.cullMode = rhi::ECullMode::eBack;

		pipelineDesc.colorFormats = colorFormats;
		pipelineDesc.depthFormat = depthFormat;

		pipeline_ = rhi_->createGraphicsPipeline(pipelineDesc);

		// The cascade depth variant: same vertex fetch, cascade projection in the
		// shader, and the engine's shadow raster state -- above all the bias, or
		// these casters would acne where the scene's do not.
		if (shaders.shadowVs != nullptr && shaders.shadowPs != nullptr)
		{
			rhi::ShaderDesc shadowVsDesc{ rhi::EShaderType::eVertex, shaders.shadowVs, shaders.shadowVsSize, "VSMain" };
			rhi::ShaderDesc shadowPsDesc{ rhi::EShaderType::eFragment, shaders.shadowPs, shaders.shadowPsSize, "PSMain" };

			rhi::GraphicsPipelineDesc shadowDesc{};
			shadowDesc.vs = rhi_->createShader(shadowVsDesc);
			shadowDesc.ps = rhi_->createShader(shadowPsDesc);
			shadowDesc.layoutHandle = pipelineLayout_;

			shadowDesc.vertexLayout = pipelineDesc.vertexLayout;

			shadowDesc.depth.depthTestEnable = true;
			shadowDesc.depth.depthWriteEnable = true;
			shadowDesc.depth.depthCompareOp = rhi::ECompareOp::eLessEqual;

			shadowDesc.rasterizer.cullMode = rhi::ECullMode::eNone;
			shadowDesc.rasterizer.depthBiasConstant = 2.0f;
			shadowDesc.rasterizer.depthBiasSlope = 3.0f;

			// The cascade fit's depth range hugs each slice; casters between the
			// light and the slice flatten onto the near plane instead of clipping.
			shadowDesc.rasterizer.depthClampEnable = true;

			shadowDesc.depthFormat = rhi::ETextureFormat::eD32_SFLOAT;

			shadowPipeline_ = rhi_->createGraphicsPipeline(shadowDesc);
		}

		ready_ = pipeline_ != INVALID_HANDLE;

		return ready_;
	}

	void PropRenderer::deinitialize()
	{
		ready_ = false;
		rhi_.reset();
	}

	void PropRenderer::record(
		rhi::CommandBufferHandle cmd,
		const asset::Model& model,
		const math::Mat4& transform,
		rhi::BindGroupHandle sceneGroup,
		rhi::BindGroupHandle bindlessGroup)
	{
		if (!ready_ || model.vertexBuffer == INVALID_HANDLE ||
			sceneGroup == INVALID_HANDLE || bindlessGroup == INVALID_HANDLE)
			return;

		rhi_->bindGraphicsPipeline(cmd, pipeline_);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 0, sceneGroup);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 1, bindlessGroup);

		rhi_->bindVertexBuffer(cmd, 0, model.vertexBuffer, sizeof(asset::ModelVertex), 0);
		rhi_->bindIndexBuffer(cmd, model.indexBuffer, rhi::EIndexFormat::eUint32, 0);

		PropGpuConstants constants{};
		std::memcpy(constants.model, transform.m, sizeof(constants.model));

		for (const auto& primitive : model.primitives)
		{
			constants.materialIndex = primitive.material;

			rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);
			rhi_->drawIndexed(cmd, primitive.indexCount, 1, primitive.firstIndex, 0, 0);
		}
	}

	void PropRenderer::recordSubset(
		rhi::CommandBufferHandle cmd,
		const asset::Model& model,
		const math::Mat4& transform,
		const u32* primitiveIndices,
		u32 primitiveCount,
		rhi::BindGroupHandle sceneGroup,
		rhi::BindGroupHandle bindlessGroup,
		const f32* uvScroll)
	{
		if (!ready_ || model.vertexBuffer == INVALID_HANDLE || primitiveIndices == nullptr ||
			sceneGroup == INVALID_HANDLE || bindlessGroup == INVALID_HANDLE)
			return;

		rhi_->bindGraphicsPipeline(cmd, pipeline_);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 0, sceneGroup);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 1, bindlessGroup);

		rhi_->bindVertexBuffer(cmd, 0, model.vertexBuffer, sizeof(asset::ModelVertex), 0);
		rhi_->bindIndexBuffer(cmd, model.indexBuffer, rhi::EIndexFormat::eUint32, 0);

		PropGpuConstants constants{};
		std::memcpy(constants.model, transform.m, sizeof(constants.model));

		if (uvScroll != nullptr)
		{
			constants.uvScroll[0] = uvScroll[0];
			constants.uvScroll[1] = uvScroll[1];
		}

		for (u32 i = 0; i < primitiveCount; i++)
		{
			if (primitiveIndices[i] >= (u32)model.primitives.size())
				continue;

			const auto& primitive = model.primitives[primitiveIndices[i]];

			constants.materialIndex = primitive.material;

			rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);
			rhi_->drawIndexed(cmd, primitive.indexCount, 1, primitive.firstIndex, 0, 0);
		}
	}

	void PropRenderer::recordShadow(
		rhi::CommandBufferHandle cmd,
		const asset::Model& model,
		const math::Mat4& transform,
		u32 cascadeIndex,
		rhi::BindGroupHandle sceneGroup,
		rhi::BindGroupHandle bindlessGroup)
	{
		if (shadowPipeline_ == INVALID_HANDLE || model.vertexBuffer == INVALID_HANDLE ||
			sceneGroup == INVALID_HANDLE || bindlessGroup == INVALID_HANDLE)
			return;

		rhi_->bindGraphicsPipeline(cmd, shadowPipeline_);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 0, sceneGroup);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 1, bindlessGroup);

		rhi_->bindVertexBuffer(cmd, 0, model.vertexBuffer, sizeof(asset::ModelVertex), 0);
		rhi_->bindIndexBuffer(cmd, model.indexBuffer, rhi::EIndexFormat::eUint32, 0);

		PropShadowGpuConstants constants{};
		std::memcpy(constants.model, transform.m, sizeof(constants.model));
		constants.cascadeIndex = cascadeIndex;

		for (const auto& primitive : model.primitives)
		{
			constants.materialIndex = primitive.material;

			rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);
			rhi_->drawIndexed(cmd, primitive.indexCount, 1, primitive.firstIndex, 0, 0);
		}
	}

	void PropRenderer::recordArray(
		rhi::CommandBufferHandle cmd,
		const asset::Model& model,
		const math::Mat4* locals,
		u32 count,
		const math::Mat4& base,
		rhi::BindGroupHandle sceneGroup,
		rhi::BindGroupHandle bindlessGroup)
	{
		if (!ready_ || model.vertexBuffer == INVALID_HANDLE || locals == nullptr || count == 0 ||
			sceneGroup == INVALID_HANDLE || bindlessGroup == INVALID_HANDLE)
			return;

		rhi_->bindGraphicsPipeline(cmd, pipeline_);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 0, sceneGroup);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 1, bindlessGroup);

		rhi_->bindVertexBuffer(cmd, 0, model.vertexBuffer, sizeof(asset::ModelVertex), 0);
		rhi_->bindIndexBuffer(cmd, model.indexBuffer, rhi::EIndexFormat::eUint32, 0);

		PropGpuConstants constants{};

		for (u32 i = 0; i < count; i++)
		{
			const math::Mat4 full = locals[i] * base;
			std::memcpy(constants.model, full.m, sizeof(constants.model));

			for (const auto& primitive : model.primitives)
			{
				constants.materialIndex = primitive.material;

				rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);
				rhi_->drawIndexed(cmd, primitive.indexCount, 1, primitive.firstIndex, 0, 0);
			}
		}
	}

	void PropRenderer::recordShadowArray(
		rhi::CommandBufferHandle cmd,
		const asset::Model& model,
		const math::Mat4* locals,
		u32 count,
		const math::Mat4& base,
		u32 cascadeIndex,
		rhi::BindGroupHandle sceneGroup,
		rhi::BindGroupHandle bindlessGroup)
	{
		if (shadowPipeline_ == INVALID_HANDLE || model.vertexBuffer == INVALID_HANDLE ||
			locals == nullptr || count == 0 ||
			sceneGroup == INVALID_HANDLE || bindlessGroup == INVALID_HANDLE)
			return;

		rhi_->bindGraphicsPipeline(cmd, shadowPipeline_);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 0, sceneGroup);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 1, bindlessGroup);

		rhi_->bindVertexBuffer(cmd, 0, model.vertexBuffer, sizeof(asset::ModelVertex), 0);
		rhi_->bindIndexBuffer(cmd, model.indexBuffer, rhi::EIndexFormat::eUint32, 0);

		PropShadowGpuConstants constants{};
		constants.cascadeIndex = cascadeIndex;

		for (u32 i = 0; i < count; i++)
		{
			const math::Mat4 full = locals[i] * base;
			std::memcpy(constants.model, full.m, sizeof(constants.model));

			for (const auto& primitive : model.primitives)
			{
				constants.materialIndex = primitive.material;

				rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);
				rhi_->drawIndexed(cmd, primitive.indexCount, 1, primitive.firstIndex, 0, 0);
			}
		}
	}

	void PropRenderer::recordShadowSubset(
		rhi::CommandBufferHandle cmd,
		const asset::Model& model,
		const math::Mat4& transform,
		u32 cascadeIndex,
		const u32* primitiveIndices,
		u32 primitiveCount,
		rhi::BindGroupHandle sceneGroup,
		rhi::BindGroupHandle bindlessGroup)
	{
		if (shadowPipeline_ == INVALID_HANDLE || model.vertexBuffer == INVALID_HANDLE ||
			primitiveIndices == nullptr ||
			sceneGroup == INVALID_HANDLE || bindlessGroup == INVALID_HANDLE)
			return;

		rhi_->bindGraphicsPipeline(cmd, shadowPipeline_);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 0, sceneGroup);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 1, bindlessGroup);

		rhi_->bindVertexBuffer(cmd, 0, model.vertexBuffer, sizeof(asset::ModelVertex), 0);
		rhi_->bindIndexBuffer(cmd, model.indexBuffer, rhi::EIndexFormat::eUint32, 0);

		PropShadowGpuConstants constants{};
		std::memcpy(constants.model, transform.m, sizeof(constants.model));
		constants.cascadeIndex = cascadeIndex;

		for (u32 i = 0; i < primitiveCount; i++)
		{
			if (primitiveIndices[i] >= (u32)model.primitives.size())
				continue;

			const auto& primitive = model.primitives[primitiveIndices[i]];

			constants.materialIndex = primitive.material;

			rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);
			rhi_->drawIndexed(cmd, primitive.indexCount, 1, primitive.firstIndex, 0, 0);
		}
	}
}
