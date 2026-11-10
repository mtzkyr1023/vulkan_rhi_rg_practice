#include "terrain/terrain.h"

#include "util/parallel.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <cmath>

namespace mv::terrain
{
	namespace
	{
		inline f32 lerp(f32 a, f32 b, f32 t)
		{
			return a + (b - a) * t;
		}

		inline f32 saturate(f32 v)
		{
			return std::clamp(v, 0.0f, 1.0f);
		}

		// Hermite fade between two thresholds, the CPU twin of HLSL's smoothstep. Used for
		// every material boundary so the blends have no visible seam.
		inline f32 smoothstep(f32 edge0, f32 edge1, f32 x)
		{
			if (edge1 <= edge0)
				return (x < edge0) ? 0.0f : 1.0f;

			const f32 t = saturate((x - edge0) / (edge1 - edge0));

			return t * t * (3.0f - 2.0f * t);
		}

		struct Rgb
		{
			f32 r, g, b;
		};

		inline Rgb mixColor(const Rgb& a, const Rgb& b, f32 t)
		{
			return { lerp(a.r, b.r, t), lerp(a.g, b.g, t), lerp(a.b, b.b, t) };
		}

		inline u8 toByte(f32 v)
		{
			return (u8)std::clamp((s32)std::lround(v * 255.0f), 0, 255);
		}
	}

	f32 Heightmap::sample(f32 u, f32 v) const
	{
		if (width == 0 || height == 0)
			return 0.0f;

		// Sample positions sit at texel centres, so the continuous coordinate is offset by
		// half a texel before the floor. Without it the whole field shifts by half a texel
		// against the mesh, and the baked normals stop matching the geometry.
		const f32 x = saturate(u) * (f32)width - 0.5f;
		const f32 y = saturate(v) * (f32)height - 0.5f;

		const f32 fx = std::floor(x);
		const f32 fy = std::floor(y);

		const s32 x0 = (s32)fx;
		const s32 y0 = (s32)fy;

		const f32 tx = x - fx;
		const f32 ty = y - fy;

		const u32 cx0 = (u32)std::clamp(x0, 0, (s32)width - 1);
		const u32 cy0 = (u32)std::clamp(y0, 0, (s32)height - 1);
		const u32 cx1 = (u32)std::clamp(x0 + 1, 0, (s32)width - 1);
		const u32 cy1 = (u32)std::clamp(y0 + 1, 0, (s32)height - 1);

		const f32 h00 = heights[(size_t)cy0 * width + cx0];
		const f32 h10 = heights[(size_t)cy0 * width + cx1];
		const f32 h01 = heights[(size_t)cy1 * width + cx0];
		const f32 h11 = heights[(size_t)cy1 * width + cx1];

		return lerp(lerp(h00, h10, tx), lerp(h01, h11, tx), ty);
	}

	bool Terrain::initialize(
		const std::shared_ptr<rhi::IRHI>& rhi,
		material::MaterialSystem* materials,
		compute::MipGenerator* mipGenerator,
		compute::TerrainBuilder* builder)
	{
		if (!rhi || materials == nullptr)
			return false;

		rhi_ = rhi;
		materials_ = materials;
		mipGenerator_ = mipGenerator;
		builder_ = builder;

		return true;
	}

	void Terrain::releaseResources()
	{
		// release, not free: these go straight back on the allocator's free list to be
		// handed out again, rather than through the deferred queue. That is what a rebuild
		// wants -- the replacement buffers are the same size and reuse the same memory --
		// but it means the caller must already have waited for the frames that drew the
		// previous terrain, because nothing here checks.
		if (model_.vertexBuffer != INVALID_HANDLE)
			rhi_->releaseBuffer(model_.vertexBuffer);

		if (model_.indexBuffer != INVALID_HANDLE)
			rhi_->releaseBuffer(model_.indexBuffer);

		model_.vertexBuffer = INVALID_HANDLE;
		model_.indexBuffer = INVALID_HANDLE;

		// The baked maps are not touched here. bakeMaterial swaps them itself, and has to
		// do it in the opposite order -- new ones built before the old ones are let go.
	}

	void Terrain::deinitialize()
	{
		if (!rhi_)
			return;

		releaseResources();

		if (baseColorTexture_ != INVALID_HANDLE)
			rhi_->releaseImage(baseColorTexture_);

		if (normalTexture_ != INVALID_HANDLE)
			rhi_->releaseImage(normalTexture_);

		if (roughnessTexture_ != INVALID_HANDLE)
			rhi_->releaseImage(roughnessTexture_);

		if (detailTexture_ != INVALID_HANDLE)
			rhi_->releaseImage(detailTexture_);

		baseColorTexture_ = INVALID_HANDLE;
		normalTexture_ = INVALID_HANDLE;
		roughnessTexture_ = INVALID_HANDLE;
		detailTexture_ = INVALID_HANDLE;

		rhi_.reset();
		materials_ = nullptr;
	}

	void Terrain::build(const noise::NoiseDesc& noiseDesc, const TerrainDesc& desc)
	{
		if (!rhi_)
			return;

		const auto start = std::chrono::high_resolution_clock::now();

		releaseResources();

		desc_ = desc;
		desc_.resolution = std::max(2u, desc_.resolution);
		desc_.textureSize = std::max(4u, desc_.textureSize);

		// The edit rebuild's bake wants the same tint seeds this build used.
		lastNoise_ = noiseDesc;

		// The heightmap is sampled by the mesh at vertex spacing and by the material bake
		// at texel spacing, and the finer of the two decides how much of the noise survives.
		// Generating at the larger resolution means neither is the one throwing detail away.
		const u32 fieldSize = std::max(desc_.resolution, desc_.textureSize);

		heightmap_.width = fieldSize;
		heightmap_.height = fieldSize;

		// Erosion rewrites the heights on the CPU before anything is derived from
		// them, so a build that erodes cannot stay on the GPU.
		builtOnGpu_ = (builder_ != nullptr) && builder_->isReady() && desc.erosionDroplets == 0;

		if (builtOnGpu_)
		{
			buildOnGpu(noiseDesc);
		}
		else
		{
			heightmap_.heights.resize((size_t)fieldSize * fieldSize);

			noise::generateTerrain(noiseDesc, fieldSize, fieldSize, heightmap_.heights.data());

			applyEdgeFalloff();

			if (desc_.erosionDroplets > 0)
				erode(desc_.erosionDroplets, desc_.erosionSeed);

			buildMesh();
			bakeMaterial(noiseDesc);
		}

		const auto end = std::chrono::high_resolution_clock::now();

		lastBuildMs_ = std::chrono::duration<f32, std::milli>(end - start).count();
	}

	void Terrain::createMaps(bool storage)
	{
		const rhi::TextureHandle previousBaseColor = baseColorTexture_;
		const rhi::TextureHandle previousNormal = normalTexture_;
		const rhi::TextureHandle previousRoughness = roughnessTexture_;

		const bool firstBake = (previousBaseColor == INVALID_HANDLE);

		rhi::TextureDesc desc{};
		desc.width = desc_.textureSize;
		desc.height = desc_.textureSize;
		desc.depth = 1;

		// 0 asks for a full chain. A terrain map is viewed at every scale from underfoot to
		// the horizon, so this is not optional.
		desc.mipLevels = 0;
		desc.usage = rhi::ETextureUsage::eSampled | rhi::ETextureUsage::eTransferDst;

		if (storage)
			desc.usage = desc.usage | rhi::ETextureUsage::eStorage;

		desc.memoryType = rhi::EMemoryType::eDeviceLocalImage;

		// Created before the old ones are let go: a released handle goes straight back on
		// the free list, so the other order would hand these three the same three handles
		// back in some other order and permute the bindless slots behind our back.
		rhi::TextureDesc colorDesc = desc;
		colorDesc.format = rhi::ETextureFormat::eR8G8B8A8_SRGB;

		rhi::TextureDesc linearDesc = desc;
		linearDesc.format = rhi::ETextureFormat::eR8G8B8A8_UNORM;

		baseColorTexture_ = rhi_->createTexture(colorDesc);
		normalTexture_ = rhi_->createTexture(linearDesc);
		roughnessTexture_ = rhi_->createTexture(linearDesc);

		if (!firstBake)
		{
			rhi_->releaseImage(previousBaseColor);
			rhi_->releaseImage(previousNormal);
			rhi_->releaseImage(previousRoughness);

			// The slots stay put and the material keeps naming them, so nothing downstream
			// has to be told the maps were rebuilt.
			materials_->replaceTexture(baseColorSlot_, baseColorTexture_);
			materials_->replaceTexture(normalSlot_, normalTexture_);
			materials_->replaceTexture(roughnessSlot_, roughnessTexture_);
		}
		else
		{
			baseColorSlot_ = materials_->registerTexture(baseColorTexture_);
			normalSlot_ = materials_->registerTexture(normalTexture_);
			roughnessSlot_ = materials_->registerTexture(roughnessTexture_);
		}
	}

	// Tileable fractal value noise for the detail overlay: the lattice wraps at
	// each octave's period, so the texel square repeats seamlessly forever. The
	// octaves are named as fractions of the texture side, so the same world-scale
	// pattern comes out whatever resolution the texture is baked at.
	namespace
	{
		u32 detailHash(u32 x, u32 y, u32 seed)
		{
			u32 h = x * 374761393u + y * 668265263u + seed * 2246822519u;
			h = (h ^ (h >> 13)) * 1274126177u;
			return h ^ (h >> 16);
		}

		f32 detailNoise(u32 px, u32 py, u32 cell, u32 seed, u32 size)
		{
			const u32 period = size / cell;

			const u32 cx = px / cell;
			const u32 cy = py / cell;

			auto corner = [&](u32 x, u32 y)
			{
				return (f32)(detailHash(x % period, y % period, seed) & 0xFFFFu) / 65535.0f;
			};

			f32 fx = (f32)(px % cell) / (f32)cell;
			f32 fy = (f32)(py % cell) / (f32)cell;

			fx = fx * fx * (3.0f - 2.0f * fx);
			fy = fy * fy * (3.0f - 2.0f * fy);

			const f32 top = corner(cx, cy) + (corner(cx + 1, cy) - corner(cx, cy)) * fx;
			const f32 bottom = corner(cx, cy + 1) + (corner(cx + 1, cy + 1) - corner(cx, cy + 1)) * fx;

			return top + (bottom - top) * fy;
		}

		f32 detailFractal(u32 px, u32 py, u32 seed, u32 size)
		{
			return 0.45f * detailNoise(px, py, size / 8u, seed, size)
				+ 0.25f * detailNoise(px, py, size / 16u, seed + 1u, size)
				+ 0.15f * detailNoise(px, py, size / 32u, seed + 2u, size)
				+ 0.10f * detailNoise(px, py, size / 64u, seed + 3u, size)
				+ 0.05f * detailNoise(px, py, size / 128u, seed + 4u, size);
		}
	}

	void Terrain::finishModel()
	{
		if (!model_.primitives.empty())
		{
			// Only the index count can have changed, and only if the resolution did.
			model_.primitives[0].indexCount = model_.indexCount;
			return;
		}

		// The detail overlay: r modulates the albedo, g the roughness, and ba pack
		// a tiling detail normal's xy -- all centred on half grey, so the average
		// is a no-op, every mip converges to neutral, and each layer fades itself
		// out with distance instead of shimmering on the horizon.
		if (detailTexture_ == INVALID_HANDLE)
		{
			constexpr u32 kDetailSize = 512;

			std::vector<u8> pixels((size_t)kDetailSize * kDetailSize * 4);

			for (u32 y = 0; y < kDetailSize; y++)
			{
				for (u32 x = 0; x < kDetailSize; x++)
				{
					const size_t index = ((size_t)y * kDetailSize + x) * 4;

					const f32 albedo = 0.5f + (detailFractal(x, y, 7u, kDetailSize) - 0.5f) * 0.9f;
					const f32 rough = 0.5f + (detailFractal(x, y, 91u, kDetailSize) - 0.5f) * 0.9f;

					// The normal comes from its own height field's wrapped central
					// differences: a surface, not independent channel noise.
					const u32 xL = (x + kDetailSize - 1) % kDetailSize;
					const u32 xR = (x + 1) % kDetailSize;
					const u32 yD = (y + kDetailSize - 1) % kDetailSize;
					const u32 yU = (y + 1) % kDetailSize;

					const f32 slopeX = (detailFractal(xR, y, 137u, kDetailSize)
						- detailFractal(xL, y, 137u, kDetailSize)) * 6.0f;
					const f32 slopeY = (detailFractal(x, yU, 137u, kDetailSize)
						- detailFractal(x, yD, 137u, kDetailSize)) * 6.0f;

					const f32 nx = std::clamp(-slopeX, -1.0f, 1.0f);
					const f32 ny = std::clamp(-slopeY, -1.0f, 1.0f);

					pixels[index + 0] = (u8)(albedo * 255.0f + 0.5f);
					pixels[index + 1] = (u8)(rough * 255.0f + 0.5f);
					pixels[index + 2] = (u8)((nx * 0.5f + 0.5f) * 255.0f + 0.5f);
					pixels[index + 3] = (u8)((ny * 0.5f + 0.5f) * 255.0f + 0.5f);
				}
			}

			const bool computeMips = (mipGenerator_ != nullptr) && mipGenerator_->isReady();

			rhi::TextureDesc desc{};
			desc.width = kDetailSize;
			desc.height = kDetailSize;
			desc.depth = 1;
			desc.mipLevels = 0;
			desc.format = rhi::ETextureFormat::eR8G8B8A8_UNORM;
			desc.usage = rhi::ETextureUsage::eSampled | rhi::ETextureUsage::eTransferDst;

			if (computeMips)
				desc.usage = desc.usage | rhi::ETextureUsage::eStorage;

			desc.memoryType = rhi::EMemoryType::eDeviceLocalImage;

			detailTexture_ = rhi_->createTexture(desc);

			if (computeMips)
			{
				const rhi::TextureUpload top{ pixels.data(), (u64)kDetailSize * kDetailSize * 4 };
				rhi_->uploadTexture(detailTexture_, &top, 1);

				mipGenerator_->generate(detailTexture_, kDetailSize, kDetailSize,
					rhi::mipLevelsFor(kDetailSize, kDetailSize), false);
			}
			else
			{
				noise::uploadWithCpuMips(rhi_, detailTexture_, pixels.data(), kDetailSize, kDetailSize, false);
			}
		}

		material::MaterialDesc materialDesc{};
		materialDesc.baseColorTexture = baseColorTexture_;
		materialDesc.normalTexture = normalTexture_;
		materialDesc.metallicRoughnessTexture = roughnessTexture_;

		// One repeat every two and a half metres, whatever the terrain's extent.
		materialDesc.detailTexture = detailTexture_;
		materialDesc.detailTiling = desc_.worldSize / 2.5f;

		// Double-sided: a heightfield is a single sheet, and a camera that ends up
		// under it -- diving through a slope in fly mode, or a near plane clipping a
		// ridge -- otherwise sees a hole in the world where the culled underside was.
		// The underside shades dark (its normals face away), which reads as being
		// under the ground, which is exactly what is happening.
		materialDesc.renderState.doubleSided = true;

		materialDesc.sampler.filter = rhi::EFilterMode::eLinear;
		materialDesc.sampler.address = rhi::EAddressMode::eClampToEdge;
		materialDesc.sampler.maxAnisotropy = 8;

		materialDesc.constants.metallicFactor = 0.0f;
		materialDesc.constants.roughnessFactor = 1.0f;
		materialDesc.constants.normalScale = 1.0f;

		const material::MaterialHandle handle = materials_->createMaterial(materialDesc);

		model_.primitives.push_back({ 0, model_.indexCount, handle });

		model_.materialCount = 1;
		model_.textureCount = 3;
	}

	void Terrain::buildOnGpu(const noise::NoiseDesc& noiseDesc)
	{
		const u32 resolution = desc_.resolution;
		const u32 quads = resolution - 1;

		model_.vertexCount = resolution * resolution;
		model_.indexCount = quads * quads * 6;

		// eStorageReadWrite as well as eVertex/eIndex, because the mesh pass writes these
		// through a UAV. eStorage on top of that is what the visibility buffer's resolve
		// reads them through, so all three usages have to be declared at once.
		rhi::BufferDesc vertexDesc{};
		vertexDesc.size = (u64)model_.vertexCount * sizeof(asset::ModelVertex);
		vertexDesc.usage = rhi::EBufferUsage::eVertex | rhi::EBufferUsage::eStorage | rhi::EBufferUsage::eStorageReadWrite;
		vertexDesc.memoryType = rhi::EMemoryType::eDeviceLocalBuffer;

		model_.vertexBuffer = rhi_->createBuffer(vertexDesc);

		rhi::BufferDesc indexDesc{};
		indexDesc.size = (u64)model_.indexCount * sizeof(u32);
		indexDesc.usage = rhi::EBufferUsage::eIndex | rhi::EBufferUsage::eStorage | rhi::EBufferUsage::eStorageReadWrite;
		indexDesc.memoryType = rhi::EMemoryType::eDeviceLocalBuffer;

		model_.indexBuffer = rhi_->createBuffer(indexDesc);

		createMaps(true);

		compute::TerrainBuilder::Output output{};
		output.vertexBuffer = model_.vertexBuffer;
		output.indexBuffer = model_.indexBuffer;
		output.baseColor = baseColorTexture_;
		output.normal = normalTexture_;
		output.roughness = roughnessTexture_;

		builder_->build(noiseDesc, desc_, heightmap_.width, output, heightmap_.heights);

		// Only level 0 was written; the rest of each chain is the mip generator's job.
		if (mipGenerator_ != nullptr && mipGenerator_->isReady())
		{
			const u32 mipLevels = rhi::mipLevelsFor(desc_.textureSize, desc_.textureSize);

			mipGenerator_->generate(baseColorTexture_, desc_.textureSize, desc_.textureSize, mipLevels, true);
			mipGenerator_->generate(normalTexture_, desc_.textureSize, desc_.textureSize, mipLevels, false);
			mipGenerator_->generate(roughnessTexture_, desc_.textureSize, desc_.textureSize, mipLevels, false);
		}

		const f32 half = desc_.worldSize * 0.5f;

		model_.boundsMin = { -half, 0.0f, -half };
		model_.boundsMax = { half, desc_.heightScale, half };

		finishModel();
	}

	void Terrain::buildMesh()
	{
		// The quadtree mesh: the map is carved into square nodes, and a node stays
		// one coarse patch as long as no texel of it strays further than the LOD
		// tolerance from the coarse surface -- variance decides the detail, not
		// the camera, which is what keeps the mesh static and the whole existing
		// pipeline (visibility buffer, physics, grass, the ground query) unaware
		// that anything changed. Flat sea collapses into a few giant quads;
		// eroded ridges keep every texel.
		//
		// Patch borders can disagree by several LOD levels, so every patch wears
		// a skirt: a short vertical flap around its rim that hides the cracks.
		// The material is double-sided, so the skirt winding never matters.
		// The mesh lives on the desc's vertex grid, NOT the heightmap's texel
		// grid: the heightmap is generated at max(resolution, textureSize) for
		// the bake's benefit, and that size is not a power of two. The vertex
		// grid is, which is what the quadtree needs -- and sampling bilinearly
		// is exactly what the old uniform mesh did.
		const u32 resolution = desc_.resolution;
		const u32 quads = resolution - 1;

		const f32 half = desc_.worldSize * 0.5f;
		const f32 step = desc_.worldSize / (f32)quads;

		std::vector<asset::ModelVertex> vertices;
		std::vector<u32> indices;

		const f32 texelSpacing = step;

		// Height and normal on the vertex grid. Normals difference at one grid
		// step whatever the patch's step: shading detail stays constant across
		// LOD seams instead of jumping with the triangle density.
		auto heightAtTexel = [&](s32 x, s32 z) -> f32
		{
			const f32 u = (f32)std::clamp(x, 0, (s32)quads) / (f32)quads;
			const f32 v = (f32)std::clamp(z, 0, (s32)quads) / (f32)quads;

			return heightmap_.sample(u, v) * desc_.heightScale;
		};

		auto writeVertex = [&](u32 x, u32 z) -> u32
		{
			const f32 hL = heightAtTexel((s32)x - 1, (s32)z);
			const f32 hR = heightAtTexel((s32)x + 1, (s32)z);
			const f32 hD = heightAtTexel((s32)x, (s32)z - 1);
			const f32 hU = heightAtTexel((s32)x, (s32)z + 1);

			math::Vec3 normal{ -(hR - hL), 2.0f * texelSpacing, -(hU - hD) };
			normal = math::normalize(normal);

			asset::ModelVertex vertex{};
			vertex.position[0] = -half + (f32)x * step;
			vertex.position[1] = heightAtTexel((s32)x, (s32)z);
			vertex.position[2] = -half + (f32)z * step;

			vertex.normal[0] = normal.x;
			vertex.normal[1] = normal.y;
			vertex.normal[2] = normal.z;

			vertex.uv[0] = (f32)x / (f32)quads;
			vertex.uv[1] = (f32)z / (f32)quads;

			vertices.push_back(vertex);

			return (u32)vertices.size() - 1;
		};

		// Cells per patch side: the granularity both of LOD decisions and of the
		// skirts that seal them.
		constexpr u32 kPatchCells = 32;

		// One patch: a (cells+1)^2 grid at the given step, plus the skirt.
		auto emitPatch = [&](u32 x0, u32 z0, u32 span, u32 patchStep)
		{
			patchStep = (std::max)(patchStep, 1u);
			const u32 cells = span / patchStep;

			const u32 base = (u32)vertices.size();

			for (u32 gz = 0; gz <= cells; gz++)
				for (u32 gx = 0; gx <= cells; gx++)
					writeVertex(x0 + gx * patchStep, z0 + gz * patchStep);

			const u32 pitch = cells + 1;

			for (u32 gz = 0; gz < cells; gz++)
			{
				for (u32 gx = 0; gx < cells; gx++)
				{
					const u32 topLeft = base + gz * pitch + gx;
					const u32 topRight = topLeft + 1;
					const u32 bottomLeft = topLeft + pitch;
					const u32 bottomRight = bottomLeft + 1;

					// Clockwise in a left-handed, y-up frame, matching the winding
					// the loaded models use.
					indices.push_back(topLeft);
					indices.push_back(bottomLeft);
					indices.push_back(topRight);

					indices.push_back(topRight);
					indices.push_back(bottomLeft);
					indices.push_back(bottomRight);
				}
			}

			// The skirt: each rim vertex gets a dropped twin, and the pairs are
			// stitched into quads. Deep enough to cover the biggest height gap a
			// neighbouring coarser patch can open, shallow enough not to shade.
			const f32 skirtDepth = (f32)span * texelSpacing * 0.08f + 2.0f;

			auto emitSkirt = [&](auto rimIndexOf)
			{
				const u32 skirtBase = (u32)vertices.size();

				for (u32 i = 0; i <= cells; i++)
				{
					asset::ModelVertex dropped = vertices[rimIndexOf(i)];
					dropped.position[1] -= skirtDepth;

					vertices.push_back(dropped);
				}

				for (u32 i = 0; i < cells; i++)
				{
					const u32 rim0 = rimIndexOf(i);
					const u32 rim1 = rimIndexOf(i + 1);
					const u32 drop0 = skirtBase + i;
					const u32 drop1 = skirtBase + i + 1;

					indices.push_back(rim0);
					indices.push_back(drop0);
					indices.push_back(rim1);

					indices.push_back(rim1);
					indices.push_back(drop0);
					indices.push_back(drop1);
				}
			};

			emitSkirt([&](u32 i) { return base + i; });                          // north rim
			emitSkirt([&](u32 i) { return base + cells * pitch + i; });          // south rim
			emitSkirt([&](u32 i) { return base + i * pitch; });                  // west rim
			emitSkirt([&](u32 i) { return base + i * pitch + cells; });          // east rim
		};

		// How far the node's true surface strays from its coarse patch: for each
		// coarse cell, every texel inside is compared against the bilinear patch
		// of the cell's corners. O(span^2) per node, O(N log N) over the build.
		auto nodeError = [&](u32 x0, u32 z0, u32 span, u32 patchStep) -> f32
		{
			f32 worst = 0.0f;

			for (u32 cz = z0; cz < z0 + span; cz += patchStep)
			{
				for (u32 cx = x0; cx < x0 + span; cx += patchStep)
				{
					const f32 h00 = heightAtTexel((s32)cx, (s32)cz);
					const f32 h10 = heightAtTexel((s32)(cx + patchStep), (s32)cz);
					const f32 h01 = heightAtTexel((s32)cx, (s32)(cz + patchStep));
					const f32 h11 = heightAtTexel((s32)(cx + patchStep), (s32)(cz + patchStep));

					// j = 0 and i = 0 stay in: texels on a cell's edge are linearly
					// interpolated by the mesh too, and their error counts. Only
					// the corner itself is exact.
					for (u32 j = 0; j < patchStep; j++)
					{
						const f32 fz = (f32)j / (f32)patchStep;

						for (u32 i = (j == 0) ? 1u : 0u; i < patchStep; i++)
						{
							const f32 fx = (f32)i / (f32)patchStep;

							const f32 coarse =
								(h00 * (1.0f - fx) + h10 * fx) * (1.0f - fz) +
								(h01 * (1.0f - fx) + h11 * fx) * fz;

							const f32 error = std::abs(
								heightAtTexel((s32)(cx + i), (s32)(cz + j)) - coarse);

							if (error > worst)
								worst = error;
						}
					}
				}
			}

			return worst;
		};

		// The quadtree needs a power-of-two quad count; anything else (or a zero
		// tolerance) falls back to the plain uniform grid the mesh always was.
		const bool powerOfTwo = quads != 0 && (quads & (quads - 1)) == 0;

		if (powerOfTwo && desc_.lodTolerance > 0.0f)
		{
			// A node that never breaks the surface is only ever seen through
			// the water, refracted and absorbed: it earns a far looser error
			// budget than land whose silhouette is naked.
			auto toleranceOf = [&](u32 x0, u32 z0, u32 span, u32 sampleStep) -> f32
			{
				f32 crest = 0.0f;

				for (u32 gz = 0; gz <= span; gz += sampleStep)
					for (u32 gx = 0; gx <= span; gx += sampleStep)
						crest = (std::max)(crest,
							heightAtTexel((s32)(x0 + gx), (s32)(z0 + gz)));

				return (crest < desc_.waterHeight - 1.0f)
					? desc_.lodTolerance * 6.0f
					: desc_.lodTolerance;
			};

			auto recurse = [&](auto&& self, u32 x0, u32 z0, u32 span) -> void
			{
				if (span <= kPatchCells)
				{
					// The finest node still shops for the coarsest step its own
					// error allows: a beach or a plateau has no business spending
					// a triangle per texel just because a ridge two nodes over
					// forced the subdivision this deep.
					const f32 tolerance = toleranceOf(x0, z0, span, 1);

					u32 patchStep = 1;

					for (u32 candidate = 4; candidate >= 2; candidate /= 2)
					{
						if (span % candidate == 0 && span >= candidate &&
							nodeError(x0, z0, span, candidate) <= tolerance)
						{
							patchStep = candidate;
							break;
						}
					}

					emitPatch(x0, z0, span, patchStep);
					return;
				}

				const u32 patchStep = span / kPatchCells;
				const f32 tolerance = toleranceOf(x0, z0, span, patchStep);

				if (nodeError(x0, z0, span, patchStep) <= tolerance)
				{
					emitPatch(x0, z0, span, patchStep);
					return;
				}

				const u32 halfSpan = span / 2;

				self(self, x0, z0, halfSpan);
				self(self, x0 + halfSpan, z0, halfSpan);
				self(self, x0, z0 + halfSpan, halfSpan);
				self(self, x0 + halfSpan, z0 + halfSpan, halfSpan);
			};

			recurse(recurse, 0, 0, quads);
		}
		else if (quads % kPatchCells == 0)
		{
			// The uniform grid, emitted as kPatchCells-sized full-resolution
			// patches (skirts and all -- they are harmless between equal LODs).
			for (u32 z0 = 0; z0 < quads; z0 += kPatchCells)
				for (u32 x0 = 0; x0 < quads; x0 += kPatchCells)
					emitPatch(x0, z0, kPatchCells, 1);
		}
		else
		{
			// An oddball size that tiles into nothing: one patch over the whole
			// map, coarse but whole. Nothing ships heightmaps shaped like this.
			emitPatch(0, 0, quads, (std::max)(quads / kPatchCells, 1u));
		}

		model_.vertexCount = (u32)vertices.size();
		model_.indexCount = (u32)indices.size();

		rhi::BufferDesc vertexDesc{};
		vertexDesc.size = vertices.size() * sizeof(asset::ModelVertex);
		vertexDesc.usage = rhi::EBufferUsage::eVertex | rhi::EBufferUsage::eStorage | rhi::EBufferUsage::eTransferDst;
		vertexDesc.memoryType = rhi::EMemoryType::eDeviceLocalBuffer;

		model_.vertexBuffer = rhi_->createBuffer(vertexDesc);
		rhi_->uploadBuffer(model_.vertexBuffer, vertices.data(), vertexDesc.size);

		rhi::BufferDesc indexDesc{};
		indexDesc.size = indices.size() * sizeof(u32);
		indexDesc.usage = rhi::EBufferUsage::eIndex | rhi::EBufferUsage::eStorage | rhi::EBufferUsage::eTransferDst;
		indexDesc.memoryType = rhi::EMemoryType::eDeviceLocalBuffer;

		model_.indexBuffer = rhi_->createBuffer(indexDesc);
		rhi_->uploadBuffer(model_.indexBuffer, indices.data(), indexDesc.size);

		model_.boundsMin = { -half, 0.0f, -half };
		model_.boundsMax = { half, desc_.heightScale, half };
	}

	void Terrain::bakeMaterial(const noise::NoiseDesc& noiseDesc)
	{
		const u32 size = desc_.textureSize;
		const size_t texelCount = (size_t)size * size;

		// Two extra fields, both far above the terrain's own frequency. One breaks up the
		// flat colour a pure height-and-slope blend would give; the other roughens the
		// baked normal so the surface catches light at a scale the mesh has no vertices for.
		noise::NoiseDesc tintDesc{};
		tintDesc.basis = noise::EBasis::eSimplex;
		tintDesc.fractal = noise::EFractal::eFbm;
		tintDesc.frequency = 24.0f;
		tintDesc.octaves = 4;
		tintDesc.seed = noiseDesc.seed + 0x2545f491u;

		std::vector<f32> tint(texelCount);
		noise::generate(tintDesc, size, size, tint.data());

		noise::NoiseDesc detailDesc{};
		detailDesc.basis = noise::EBasis::eWorley;
		detailDesc.fractal = noise::EFractal::eBillow;
		detailDesc.frequency = 48.0f;
		detailDesc.octaves = 3;
		detailDesc.seed = noiseDesc.seed + 0x68e31da4u;

		std::vector<f32> detail(texelCount);
		noise::generate(detailDesc, size, size, detail.data());

		std::vector<u8> baseColor(texelCount * 4);
		std::vector<u8> normals(texelCount * 4);
		std::vector<u8> roughness(texelCount * 4);

		const f32 texelStep = 1.0f / (f32)size;
		const f32 spacing = texelStep * desc_.worldSize;

		// The scale the mesh already describes, which the normal map has to subtract off.
		const f32 vertexStep = 1.0f / (f32)std::max(1u, desc_.resolution - 1);
		const f32 vertexSpacing = vertexStep * desc_.worldSize;

		// The palette. Flat colours rather than tiled photographs, because everything here
		// has to come out of a function.
		constexpr Rgb kSand{ 0.76f, 0.70f, 0.50f };
		constexpr Rgb kGrass{ 0.24f, 0.38f, 0.16f };
		constexpr Rgb kRock{ 0.38f, 0.35f, 0.32f };
		constexpr Rgb kSnow{ 0.90f, 0.92f, 0.95f };

		const f32 waterFraction = (desc_.heightScale > 0.0f)
			? desc_.waterHeight / desc_.heightScale
			: 0.0f;

		// The erosion by-products, bilinearly sampled at bake resolution. Both are
		// empty when the build skipped erosion, and read as zero.
		const auto erosionSample = [this](const std::vector<f32>& field, f32 u, f32 v) -> f32
		{
			return fieldSample(field, u, v);
		};

		util::parallelFor(size, [&](u32 y)
			{
				const f32 v = ((f32)y + 0.5f) * texelStep;

				for (u32 x = 0; x < size; x++)
				{
					const f32 u = ((f32)x + 0.5f) * texelStep;
					const size_t index = (size_t)y * size + x;

					const f32 height = heightmap_.sample(u, v);

					const f32 hL = heightmap_.sample(u - texelStep, v) * desc_.heightScale;
					const f32 hR = heightmap_.sample(u + texelStep, v) * desc_.heightScale;
					const f32 hD = heightmap_.sample(u, v - texelStep) * desc_.heightScale;
					const f32 hU = heightmap_.sample(u, v + texelStep) * desc_.heightScale;

					// The detail field displaces the surface a few centimetres before the
					// gradient is taken, which is where the fine grain in the normal map
					// comes from.
					const f32 detailScale = 0.35f;
					const f32 dL = detail[(size_t)y * size + ((x > 0) ? x - 1 : x)] * detailScale;
					const f32 dR = detail[(size_t)y * size + ((x + 1 < size) ? x + 1 : x)] * detailScale;
					const f32 dD = detail[(size_t)((y > 0) ? y - 1 : y) * size + x] * detailScale;
					const f32 dU = detail[(size_t)((y + 1 < size) ? y + 1 : y) * size + x] * detailScale;

					// The surface as the heightmap and the detail field describe it, at
					// texel scale.
					const f32 slopeFineX = ((hR + dR) - (hL + dL)) / (2.0f * spacing);
					const f32 slopeFineZ = ((hU + dU) - (hD + dD)) / (2.0f * spacing);

					const math::Vec3 fineNormal = math::normalize({ -slopeFineX, 1.0f, -slopeFineZ });

					// How far from flat, as 0 at horizontal and 1 at vertical. Taken from
					// the fine surface, because whether a spot is rock is a question about
					// the surface, not about how well the mesh happens to resolve it.
					const f32 slope = 1.0f - saturate(fineNormal.y);

					// --- base colour ---------------------------------------------------

					const f32 tintValue = tint[index];

					// What the droplets did here: where the water ran, and whether it
					// left soil behind or stripped it. Both fields arrive shaped to
					// [-1, 1] / [0, 1], so the bands below are in stable units.
					const f32 flowValue = erosionSample(flow_, u, v);
					const f32 soilValue = erosionSample(soil_, u, v);

					const f32 deposition = smoothstep(0.15f, 0.60f, soilValue);
					const f32 carving = smoothstep(0.30f, 0.75f, -soilValue);

					// Deposited soil grows grass a little below where the height rule
					// alone would allow it -- the aprons at the mountains' feet.
					f32 grassAmount = smoothstep(waterFraction, waterFraction + 0.06f, height);
					grassAmount = saturate(grassAmount + deposition * 0.35f);

					Rgb color = mixColor(kSand, kGrass, grassAmount);

					// Height and slope both push towards rock, and the stronger of the two
					// wins. Taking the max rather than adding them stops a moderately steep
					// slope high up from counting twice. Erosion then has its say: carved
					// ground is stripped to rock, buried ground stays soil.
					const f32 rockFromHeight = smoothstep(
						desc_.rockHeight - 0.10f,
						desc_.rockHeight + 0.10f,
						height + (tintValue - 0.5f) * 0.10f);

					const f32 rockFromSlope = smoothstep(
						desc_.rockSlope - 0.12f,
						desc_.rockSlope + 0.12f,
						slope);

					const f32 rockAmount = saturate(
						std::max(rockFromHeight, rockFromSlope) + carving * 0.30f - deposition * 0.45f);

					// Strata: the rock's own colour banded by altitude, strongest on the
					// steep faces where bedding would actually be exposed -- a plateau
					// showing stripes would give the trick away.
					constexpr Rgb kRockLight{ 0.47f, 0.42f, 0.35f };

					const f32 strata =
						(0.5f + 0.5f * std::sin(height * 110.0f + tintValue * 4.0f)) * rockFromSlope;

					const Rgb rockColor = mixColor(kRock, kRockLight, strata);

					color = mixColor(color, rockColor, rockAmount);

					// Snow settles on what is flat enough to hold it, so the slope term
					// takes it away again.
					const f32 snowAmount = smoothstep(desc_.snowHeight - 0.08f, desc_.snowHeight + 0.08f, height)
						* (1.0f - smoothstep(0.35f, 0.60f, slope));

					color = mixColor(color, kSnow, snowAmount);

					// The stream lines: ground the water keeps crossing is darker and
					// wetter than its neighbours, which is what draws the drainage onto
					// the colour map. Masked off under snow.
					constexpr Rgb kWetEarth{ 0.19f, 0.16f, 0.11f };

					const f32 wetness =
						smoothstep(0.45f, 0.90f, flowValue) * (1.0f - snowAmount);

					color = mixColor(color, kWetEarth, wetness * 0.40f);

					// The painted override punches through every rule above: a
					// hand-marked quarry is rock whatever its height says, a
					// hand-marked path is sand however green the meadow.
					const f32 paint = paintSample(u, v);

					if (paint > 0.0f)
						color = mixColor(color, kRock, paint);
					else if (paint < 0.0f)
						color = mixColor(color, kSand, -paint);

					// A little of the tint field everywhere, so no region is ever a single
					// flat colour.
					const f32 variation = 0.86f + tintValue * 0.28f;

					baseColor[index * 4 + 0] = toByte(color.r * variation);
					baseColor[index * 4 + 1] = toByte(color.g * variation);
					baseColor[index * 4 + 2] = toByte(color.b * variation);
					baseColor[index * 4 + 3] = 255;

					// --- normal --------------------------------------------------------

					// A tangent-space map has to carry the difference between the real
					// surface and the one the mesh already has, not the surface itself.
					// Writing the world normal here and letting the shader rotate it by the
					// tangent frame applied every slope twice.
					const f32 cL = heightmap_.sample(u - vertexStep, v) * desc_.heightScale;
					const f32 cR = heightmap_.sample(u + vertexStep, v) * desc_.heightScale;
					const f32 cD = heightmap_.sample(u, v - vertexStep) * desc_.heightScale;
					const f32 cU = heightmap_.sample(u, v + vertexStep) * desc_.heightScale;

					const f32 slopeCoarseX = (cR - cL) / (2.0f * vertexSpacing);
					const f32 slopeCoarseZ = (cU - cD) / (2.0f * vertexSpacing);

					// x runs along world x and y along world z, because that is how the
					// terrain's uv is laid out; z is the mesh normal. A residual of zero
					// gives (0, 0, 1) and perturbs nothing.
					const math::Vec3 tangentNormal = math::normalize({
						-(slopeFineX - slopeCoarseX),
						-(slopeFineZ - slopeCoarseZ),
						1.0f });

					normals[index * 4 + 0] = toByte(tangentNormal.x * 0.5f + 0.5f);
					normals[index * 4 + 1] = toByte(tangentNormal.y * 0.5f + 0.5f);
					normals[index * 4 + 2] = toByte(tangentNormal.z * 0.5f + 0.5f);
					normals[index * 4 + 3] = 255;

					// --- metallic-roughness --------------------------------------------

					// glTF packs roughness in green and metallic in blue. None of this is
					// metal, so blue stays at zero. Wet ground is glossier than dry --
					// the stream lines read as damp in the light, not only as dark.
					const f32 rockRoughness = lerp(0.95f, 0.62f, rockAmount);
					const f32 drySurfaceRoughness = lerp(rockRoughness, 0.32f, snowAmount);
					const f32 surfaceRoughness = lerp(drySurfaceRoughness, 0.40f, wetness * 0.6f);

					roughness[index * 4 + 0] = 255;
					roughness[index * 4 + 1] = toByte(saturate(surfaceRoughness + (tintValue - 0.5f) * 0.08f));
					roughness[index * 4 + 2] = 0;
					roughness[index * 4 + 3] = 255;
				}
			});

		// The maps are created empty and then uploaded, rather than created from the
		// pixels, so both paths claim their bindless slots the same way.
		//
		// Storage is still needed when the chains are filled by a dispatch, which is an
		// independent choice from where the pixels came from: the two compute helpers can be
		// available separately, and a texture the mip generator writes has to say so at
		// creation whether or not the bake that produced level 0 ran on the GPU.
		const bool computeMips = (mipGenerator_ != nullptr) && mipGenerator_->isReady();

		createMaps(computeMips);

		auto upload = [&](rhi::TextureHandle texture, const std::vector<u8>& pixels, bool srgb)
		{
			if (computeMips)
			{
				const rhi::TextureUpload top{ pixels.data(), (u64)size * size * 4 };
				rhi_->uploadTexture(texture, &top, 1);

				mipGenerator_->generate(texture, size, size, rhi::mipLevelsFor(size, size), srgb);
				return;
			}

			noise::uploadWithCpuMips(rhi_, texture, pixels.data(), size, size, srgb);
		};

		upload(baseColorTexture_, baseColor, true);
		upload(normalTexture_, normals, false);
		upload(roughnessTexture_, roughness, false);

		finishModel();
	}

	void Terrain::rebuildFromHeightmap(const TerrainDesc& desc)
	{
		if (!rhi_ || heightmap_.heights.empty())
			return;

		const auto start = std::chrono::high_resolution_clock::now();

		releaseResources();

		// Resolution and texture size are the heightmap's own; the caller edits
		// heights in place and only the derived data is rebuilt. World size and
		// height scale ride along so those sliders keep working on an edited map.
		desc_ = desc;
		desc_.resolution = std::max(2u, desc_.resolution);
		desc_.textureSize = std::max(4u, desc_.textureSize);

		// The CPU path on purpose: it reads heightmap_ as it stands, and the
		// paint channel only exists on this path. The GPU builder regenerates
		// heights from noise, which is exactly what an edit must not do.
		builtOnGpu_ = false;

		buildMesh();
		bakeMaterial(lastNoise_);

		const auto end = std::chrono::high_resolution_clock::now();

		lastBuildMs_ = std::chrono::duration<f32, std::milli>(end - start).count();
	}

	namespace
	{
		// The coast modulation's lattice noise, written to be duplicated
		// verbatim in terrain_normalise.hlsl -- the two build paths must sink
		// the same shoreline.
		f32 coastHash(u32 x, u32 y, u32 seed)
		{
			u32 h = x * 374761393u + y * 668265263u + seed * 2246822519u;
			h = (h ^ (h >> 13)) * 1274126177u;
			h ^= (h >> 16);

			return (f32)(h & 0xFFFFu) / 65535.0f;
		}

		f32 coastValueNoise(f32 x, f32 y, u32 seed)
		{
			const f32 fx = std::floor(x);
			const f32 fy = std::floor(y);

			const u32 ix = (u32)(s32)fx;
			const u32 iy = (u32)(s32)fy;

			f32 tx = x - fx;
			f32 ty = y - fy;

			tx = tx * tx * (3.0f - 2.0f * tx);
			ty = ty * ty * (3.0f - 2.0f * ty);

			const f32 top = lerp(coastHash(ix, iy, seed), coastHash(ix + 1u, iy, seed), tx);
			const f32 bottom = lerp(coastHash(ix, iy + 1u, seed), coastHash(ix + 1u, iy + 1u, seed), tx);

			return lerp(top, bottom, ty);
		}

		f32 coastNoise(f32 u, f32 v, u32 seed)
		{
			return 0.65f * coastValueNoise(u * 3.0f, v * 3.0f, seed)
				+ 0.35f * coastValueNoise(u * 6.0f, v * 6.0f, seed + 1u);
		}
	}

	void Terrain::applyEdgeFalloff()
	{
		if (heightmap_.heights.empty() || desc_.edgeFalloffStart >= 0.99f)
			return;

		const u32 width = heightmap_.width;
		const u32 rows = heightmap_.height;
		const u32 seed = lastNoise_.seed ^ 0x9e3779b9u;

		util::parallelFor(rows, [&](u32 y)
			{
				const f32 v = ((f32)y + 0.5f) / (f32)rows;

				for (u32 x = 0; x < width; x++)
				{
					const f32 u = ((f32)x + 0.5f) / (f32)width;

					// A rounded square: sixth-power superellipse distance hugs
					// the border like Chebyshev but without the corner creases
					// a plain max() cuts along the diagonals.
					const f32 px = std::abs(u * 2.0f - 1.0f);
					const f32 py = std::abs(v * 2.0f - 1.0f);
					const f32 px3 = px * px * px;
					const f32 py3 = py * py * py;
					const f32 border = std::pow(px3 * px3 + py3 * py3, 1.0f / 6.0f);

					const f32 wobble = (coastNoise(u, v, seed) - 0.5f) * 2.0f * desc_.edgeCoastNoise;
					const f32 start = std::clamp(desc_.edgeFalloffStart + wobble, 0.05f, 0.98f);

					// Quintic ease: zero slope at BOTH ends, so neither the fade's
					// start nor the rim leaves a visible crease in the ground.
					f32 t = std::clamp((border - start) / (0.995f - start), 0.0f, 1.0f);
					t = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);

					// The seabed keeps falling all the way to the rim instead of
					// levelling onto a shelf: the target itself descends from
					// edgeDepth to zero, which is what keeps the map border from
					// printing a bright underwater plateau line into the water.
					const f32 target = lerp(desc_.edgeDepth, 0.0f, t);

					f32& height = heightmap_.heights[(size_t)y * width + x];
					height = lerp(height, target, t);
				}
			});
	}

	void Terrain::erode(u32 droplets, u32 seed)
	{
		const u32 width = heightmap_.width;
		const u32 rows = heightmap_.height;

		if (width < 3 || rows < 3 || droplets == 0)
			return;

		auto& heights = heightmap_.heights;

		flow_.assign(heights.size(), 0.0f);
		soil_.assign(heights.size(), 0.0f);

		// The classic droplet parameters (Beyer): inertia keeps a stream from
		// zig-zagging texel to texel, the capacity factor decides how much a fast
		// full droplet may carry, and the erode/deposit rates are the fraction of
		// the imbalance settled per step -- 1 would snap to equilibrium and leave
		// stair-steps.
		const f32 inertia = 0.05f;
		const f32 capacityFactor = 4.0f;
		const f32 minSlope = 0.01f;
		const f32 erodeRate = 0.3f;
		const f32 depositRate = 0.3f;
		const f32 evaporate = 0.02f;
		const f32 gravity = 4.0f;
		const u32 maxSteps = 64;
		const s32 radius = 2;

		// The erosion brush: carving a single texel digs needle holes, so the
		// removed material is spread over a small disc, weighted to the centre.
		struct BrushCell { s32 dx; s32 dy; f32 weight; };
		std::vector<BrushCell> brush;
		{
			f32 total = 0.0f;

			for (s32 by = -radius; by <= radius; by++)
				for (s32 bx = -radius; bx <= radius; bx++)
				{
					const f32 d = std::sqrt((f32)(bx * bx + by * by));

					if (d > (f32)radius)
						continue;

					const f32 weight = 1.0f - d / ((f32)radius + 1.0f);
					brush.push_back({ bx, by, weight });
					total += weight;
				}

			for (BrushCell& cell : brush)
				cell.weight /= total;
		}

		// PCG-style mixing, sequential: droplets touch shared height texels, so
		// this loop stays single-threaded and deterministic for a given seed.
		u32 rng = seed * 747796405u + 2891336453u;

		auto next01 = [&rng]() -> f32
		{
			rng = rng * 747796405u + 2891336453u;
			u32 word = ((rng >> ((rng >> 28u) + 4u)) ^ rng) * 277803737u;
			word = (word >> 22u) ^ word;
			return (f32)(word >> 8) * (1.0f / 16777216.0f);
		};

		auto bilinear = [&](f32 px, f32 py) -> f32
		{
			const s32 xi = std::clamp((s32)px, 0, (s32)width - 2);
			const s32 yi = std::clamp((s32)py, 0, (s32)rows - 2);
			const f32 fx = px - (f32)xi;
			const f32 fy = py - (f32)yi;

			const f32 h00 = heights[(size_t)yi * width + xi];
			const f32 h10 = heights[(size_t)yi * width + xi + 1];
			const f32 h01 = heights[(size_t)(yi + 1) * width + xi];
			const f32 h11 = heights[(size_t)(yi + 1) * width + xi + 1];

			return lerp(lerp(h00, h10, fx), lerp(h01, h11, fx), fy);
		};

		for (u32 drop = 0; drop < droplets; drop++)
		{
			f32 px = next01() * (f32)(width - 1);
			f32 py = next01() * (f32)(rows - 1);

			f32 dirX = 0.0f;
			f32 dirY = 0.0f;
			f32 speed = 1.0f;
			f32 water = 1.0f;
			f32 sediment = 0.0f;

			for (u32 step = 0; step < maxSteps; step++)
			{
				const s32 xi = std::clamp((s32)px, 0, (s32)width - 2);
				const s32 yi = std::clamp((s32)py, 0, (s32)rows - 2);
				const f32 fx = px - (f32)xi;
				const f32 fy = py - (f32)yi;

				const f32 h00 = heights[(size_t)yi * width + xi];
				const f32 h10 = heights[(size_t)yi * width + xi + 1];
				const f32 h01 = heights[(size_t)(yi + 1) * width + xi];
				const f32 h11 = heights[(size_t)(yi + 1) * width + xi + 1];

				const f32 gradX = (h10 - h00) * (1.0f - fy) + (h11 - h01) * fy;
				const f32 gradY = (h01 - h00) * (1.0f - fx) + (h11 - h10) * fx;

				dirX = dirX * inertia - gradX * (1.0f - inertia);
				dirY = dirY * inertia - gradY * (1.0f - inertia);

				const f32 length = std::sqrt(dirX * dirX + dirY * dirY);

				if (length < 1e-6f)
					break;

				dirX /= length;
				dirY /= length;

				const f32 oldHeight = lerp(lerp(h00, h10, fx), lerp(h01, h11, fx), fy);

				flow_[(size_t)yi * width + xi] += water;

				px += dirX;
				py += dirY;

				// Off the map: the droplet ran into the sea (the border is deep
				// under the waterline by construction) and takes its load with it.
				if (px < 0.0f || px > (f32)(width - 1) || py < 0.0f || py > (f32)(rows - 1))
					break;

				const f32 newHeight = bilinear(px, py);
				const f32 deltaHeight = newHeight - oldHeight;

				const f32 capacity =
					std::max(-deltaHeight, minSlope) * speed * water * capacityFactor;

				if (sediment > capacity || deltaHeight > 0.0f)
				{
					// Deposit: either the droplet ran uphill into a pit (fill it,
					// up to the load), or it slowed and carries more than it can.
					const f32 amount = (deltaHeight > 0.0f)
						? std::min(deltaHeight, sediment)
						: (sediment - capacity) * depositRate;

					sediment -= amount;

					const f32 w00 = (1.0f - fx) * (1.0f - fy) * amount;
					const f32 w10 = fx * (1.0f - fy) * amount;
					const f32 w01 = (1.0f - fx) * fy * amount;
					const f32 w11 = fx * fy * amount;

					heights[(size_t)yi * width + xi] += w00;
					heights[(size_t)yi * width + xi + 1] += w10;
					heights[(size_t)(yi + 1) * width + xi] += w01;
					heights[(size_t)(yi + 1) * width + xi + 1] += w11;

					soil_[(size_t)yi * width + xi] += w00;
					soil_[(size_t)yi * width + xi + 1] += w10;
					soil_[(size_t)(yi + 1) * width + xi] += w01;
					soil_[(size_t)(yi + 1) * width + xi + 1] += w11;
				}
				else
				{
					// Erode, but never more than the step's own drop: taking more
					// would dig a hole below the droplet's destination.
					const f32 amount =
						std::min((capacity - sediment) * erodeRate, -deltaHeight);

					for (const BrushCell& cell : brush)
					{
						const s32 bx = xi + cell.dx;
						const s32 by = yi + cell.dy;

						if (bx < 0 || bx >= (s32)width || by < 0 || by >= (s32)rows)
							continue;

						const size_t index = (size_t)by * width + bx;
						const f32 delta = amount * cell.weight;

						heights[index] -= delta;
						soil_[index] -= delta;
						sediment += delta;
					}
				}

				speed = std::sqrt(std::max(0.0f, speed * speed - deltaHeight * gravity));
				water *= (1.0f - evaporate);

				if (water < 0.01f)
					break;
			}
		}

		// Erosion nudges a few texels past the ends of the range; the bake's
		// height thresholds assume [0, 1], so clamp rather than renormalise --
		// renormalising would move the waterline the droplets just carved to.
		for (f32& h : heights)
			h = std::clamp(h, 0.0f, 1.0f);

		// The flow map is kept as a shaped [0, 1] field: raw sums span orders of
		// magnitude between a hillside and the valley trunk it feeds, and the
		// square root keeps the tributaries visible next to the trunk.
		f32 maxFlow = 0.0f;

		for (const f32 f : flow_)
			maxFlow = std::max(maxFlow, f);

		if (maxFlow > 0.0f)
			for (f32& f : flow_)
				f = std::sqrt(f / maxFlow);

		// The soil map likewise, shaped to signed [-1, 1]: the raw net change is
		// metres-of-height-fraction and its scale depends on droplet count, which
		// the bake should not have to know about.
		f32 maxSoil = 0.0f;

		for (const f32 s : soil_)
			maxSoil = std::max(maxSoil, std::abs(s));

		if (maxSoil > 0.0f)
			for (f32& s : soil_)
				s = ((s < 0.0f) ? -1.0f : 1.0f) * std::sqrt(std::abs(s) / maxSoil);
	}

	f32 Terrain::fieldSample(const std::vector<f32>& field, f32 u, f32 v) const
	{
		if (field.empty() || heightmap_.width < 2 || heightmap_.height < 2)
			return 0.0f;

		const f32 x = saturate(u) * (f32)heightmap_.width - 0.5f;
		const f32 y = saturate(v) * (f32)heightmap_.height - 0.5f;

		const s32 x0 = std::clamp((s32)std::floor(x), 0, (s32)heightmap_.width - 2);
		const s32 y0 = std::clamp((s32)std::floor(y), 0, (s32)heightmap_.height - 2);

		const f32 tx = std::clamp(x - (f32)x0, 0.0f, 1.0f);
		const f32 ty = std::clamp(y - (f32)y0, 0.0f, 1.0f);

		const f32 f00 = field[(size_t)y0 * heightmap_.width + x0];
		const f32 f10 = field[(size_t)y0 * heightmap_.width + x0 + 1];
		const f32 f01 = field[(size_t)(y0 + 1) * heightmap_.width + x0];
		const f32 f11 = field[(size_t)(y0 + 1) * heightmap_.width + x0 + 1];

		return lerp(lerp(f00, f10, tx), lerp(f01, f11, tx), ty);
	}

	std::vector<f32>& Terrain::paintChannel()
	{
		const size_t count = (size_t)heightmap_.width * heightmap_.height;

		if (paint_.size() != count)
			paint_.assign(count, 0.0f);

		return paint_;
	}

	f32 Terrain::paintSample(f32 u, f32 v) const
	{
		if (paint_.empty() || heightmap_.width == 0)
			return 0.0f;

		const u32 x = (u32)std::clamp((s32)(saturate(u) * (f32)(heightmap_.width - 1) + 0.5f), 0, (s32)heightmap_.width - 1);
		const u32 y = (u32)std::clamp((s32)(saturate(v) * (f32)(heightmap_.height - 1) + 0.5f), 0, (s32)heightmap_.height - 1);

		return paint_[(size_t)y * heightmap_.width + x];
	}

	f32 Terrain::heightAt(f32 worldX, f32 worldZ) const
	{
		if (heightmap_.width == 0)
			return 0.0f;

		const f32 half = desc_.worldSize * 0.5f;

		const f32 u = (worldX + half) / desc_.worldSize;
		const f32 v = (worldZ + half) / desc_.worldSize;

		return heightmap_.sample(u, v) * desc_.heightScale;
	}
}
