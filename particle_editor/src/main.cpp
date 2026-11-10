// Particle editor: tune a burst -- count, spread, speed, life, size, gravity,
// colour, intensity -- against the very ParticleSystem the game runs, and save
// the result as a named preset under assets\particles\. What glows here glows
// in proj001, because it is the same emit, the same sim and the same draw.
//
// The scene set the particle draw expects is stood up out of dummies: the only
// members it reads are viewProj, cameraForward and viewportSize, so everything
// else in the set is a placeholder that exists to make the bindings whole.

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "rhi/rhi.h"
#include "asset/gltf_loader.h"
#include "material/material_system.h"
#include "fx/particle_system.h"
#include "ui/imgui_renderer.h"
#include "util/math.h"

#include "imgui.h"
#include "backends/imgui_impl_win32.h"

// The implementation lives in mv_RendererCore's glTF loader; this is only the
// declaration side.
#include "stb_image.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace
{
	// ------------------------------------------------------------------------
	// The scene constants, mirrored from proj001's tick. Only viewProj,
	// cameraForward and viewportSize are read by the particle shaders, but the
	// offsets have to match the cbuffer in common.hlsli exactly, so the whole
	// layout is reproduced with its array sizes as literals.

	struct EditorSceneConstants
	{
		float viewProj[16];
		float cameraPosition[3];  mv::types::u32 debugMode;
		float lightDirection[3];  mv::types::u32 vtEnabled;
		float lightColor[3];      float ambientIntensity;
		float cameraForward[3];   mv::types::u32 shadowEnabled;

		float cascadeViewProj[4][16];
		float cascadeSplits[4];
		float cascadeTexelSize[4];

		float shadowDepthBias;
		float shadowNormalBias;
		mv::types::s32 shadowPcfRadius;
		float iblIntensity;

		float viewportSize[2];
		float jitterUv[2];

		float shadowCascadeBlend;
		float forcedBaseMip;
		float vtMaxAnisotropy;
		float cloudShadowStrength;

		float cloudShadowOrigin[3];
		float cloudShadowInvExtent;

		float cloudShadowRight[3];
		float giStrength;

		float cloudShadowUp[3];
		float ssgiStrength;

		float shCoefficients[9][4];

		float prevViewProj[16];
	};

	constexpr mv::types::u32 kSceneBufferSize = 1024;
	static_assert(sizeof(EditorSceneConstants) <= kSceneBufferSize, "scene constants outgrew the buffer");

	// Must match EditorConstants in editor_model.hlsl.
	struct EditorGpuConstants
	{
		mv::types::f32 viewProj[16];
		mv::types::f32 tint[4];
		mv::types::f32 lightDirection[4];
	};

	static_assert(sizeof(EditorGpuConstants) == 96, "push block layout drifted");

	constexpr mv::types::f32 kNearZ = 0.05f;
	constexpr mv::types::f32 kFarZ = 500.0f;

	// ------------------------------------------------------------------------

	std::string exeDirectory()
	{
		char modulePath[MAX_PATH]{};
		GetModuleFileNameA(nullptr, modulePath, MAX_PATH);

		std::string path = modulePath;
		const size_t slash = path.find_last_of('\\');
		return (slash == std::string::npos) ? std::string() : path.substr(0, slash + 1);
	}

	std::string presetDirectory()
	{
		// The source asset tree, two levels above the exe -- the same convention
		// the tank meta uses, so a saved preset is immediately in the repo.
		return exeDirectory() + "..\\..\\assets\\particles\\";
	}

	std::vector<mv::types::u32> readShaderFile(const std::string& name)
	{
		const std::string path = exeDirectory() + "shaders\\" + name;

		std::ifstream file(path, std::ios::binary | std::ios::ate);
		if (!file)
			return {};

		const std::streamsize size = file.tellg();
		file.seekg(0, std::ios::beg);

		std::vector<mv::types::u32> code(((size_t)size + 3) / 4);
		file.read((char*)code.data(), size);

		return code;
	}

	// ------------------------------------------------------------------------
	// The preset file: every Burst field, one keyword per line.

	bool savePreset(
		const std::string& path,
		const mv::fx::ParticleSystem::Burst& burst,
		const std::string& texturePath)
	{
		std::ofstream file(path, std::ios::trunc);

		if (!file)
			return false;

		file << "# proj001 particle preset v1\n";

		// The image travels as its path, not its bindless index -- indices are
		// per-session, paths survive into whatever app loads the preset next.
		if (!texturePath.empty())
			file << "texture " << texturePath << "\n";
		file << "count " << burst.count << "\n";
		file << "spread " << burst.spread << "\n";
		file << "speed " << burst.speed << "\n";
		file << "speedVariance " << burst.speedVariance << "\n";
		file << "life " << burst.life << "\n";
		file << "lifeVariance " << burst.lifeVariance << "\n";
		file << "size " << burst.size << "\n";
		file << "gravityScale " << burst.gravityScale << "\n";
		file << "intensity " << burst.intensity << "\n";
		file << "lit " << burst.lit << "\n";
		file << "trail " << burst.trail << "\n";
		file << "turbulence " << burst.turbulence << "\n";
		file << "turbulenceFrequency " << burst.turbulenceFrequency << "\n";
		file << "direction " << burst.direction.x << " " << burst.direction.y << " " << burst.direction.z << "\n";

		// 0xAABBGGRR, as four [0,1] channels for readability.
		file << "color "
			<< ((burst.color >> 0) & 0xFF) / 255.0f << " "
			<< ((burst.color >> 8) & 0xFF) / 255.0f << " "
			<< ((burst.color >> 16) & 0xFF) / 255.0f << " "
			<< ((burst.color >> 24) & 0xFF) / 255.0f << "\n";

		return true;
	}

	bool loadPreset(
		const std::string& path,
		mv::fx::ParticleSystem::Burst& burst,
		std::string& texturePath)
	{
		std::ifstream file(path);

		if (!file)
			return false;

		mv::fx::ParticleSystem::Burst loaded{};
		texturePath.clear();

		std::string line;

		while (std::getline(file, line))
		{
			if (line.empty() || line[0] == '#')
				continue;

			std::istringstream in(line);
			std::string key;
			in >> key;

			if (key == "texture")
			{
				std::getline(in >> std::ws, texturePath);
			}
			else if (key == "count") in >> loaded.count;
			else if (key == "spread") in >> loaded.spread;
			else if (key == "speed") in >> loaded.speed;
			else if (key == "speedVariance") in >> loaded.speedVariance;
			else if (key == "life") in >> loaded.life;
			else if (key == "lifeVariance") in >> loaded.lifeVariance;
			else if (key == "size") in >> loaded.size;
			else if (key == "gravityScale") in >> loaded.gravityScale;
			else if (key == "intensity") in >> loaded.intensity;
			else if (key == "lit") in >> loaded.lit;
			else if (key == "trail") in >> loaded.trail;
			else if (key == "turbulence") in >> loaded.turbulence;
			else if (key == "turbulenceFrequency") in >> loaded.turbulenceFrequency;
			else if (key == "direction") in >> loaded.direction.x >> loaded.direction.y >> loaded.direction.z;
			else if (key == "color")
			{
				float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
				in >> r >> g >> b >> a;

				loaded.color =
					((mv::types::u32)(std::clamp(r, 0.0f, 1.0f) * 255.0f) << 0) |
					((mv::types::u32)(std::clamp(g, 0.0f, 1.0f) * 255.0f) << 8) |
					((mv::types::u32)(std::clamp(b, 0.0f, 1.0f) * 255.0f) << 16) |
					((mv::types::u32)(std::clamp(a, 0.0f, 1.0f) * 255.0f) << 24);
			}
		}

		burst = loaded;

		return true;
	}

	std::vector<std::string> listPresets()
	{
		std::vector<std::string> names;

		WIN32_FIND_DATAA data{};
		HANDLE find = FindFirstFileA((presetDirectory() + "*.pfx").c_str(), &data);

		if (find == INVALID_HANDLE_VALUE)
			return names;

		do
		{
			std::string name = data.cFileName;
			names.push_back(name.substr(0, name.size() - 4));
		} while (FindNextFileA(find, &data));

		FindClose(find);
		std::sort(names.begin(), names.end());

		return names;
	}
}

// ----------------------------------------------------------------------------

class ParticleEditorApp
{
public:
	bool initialize(HINSTANCE hInstance, int nCmdShow);
	void run();
	void deinitialize();

	void requestResize(mv::types::u32 width, mv::types::u32 height)
	{
		pendingWidth_ = width;
		pendingHeight_ = height;
	}

private:
	void tick();
	void drawPanel();
	void render();
	void createDepth();

	// Reads an image off disk, registers it in the bindless array, and points
	// the burst at it. Cached per path: reloading a preset costs nothing.
	bool loadTextureImage(const std::string& path);

	mv::math::Vec3 cameraEye() const;
	mv::math::Mat4 viewProjection() const;

private:
	HWND hwnd_ = nullptr;
	mv::types::u32 width_ = 1600;
	mv::types::u32 height_ = 900;
	mv::types::u32 pendingWidth_ = 0;
	mv::types::u32 pendingHeight_ = 0;

	std::shared_ptr<mv::rhi::IRHI> rhi_;

	mv::material::MaterialSystem materialSystem_;
	mv::fx::ParticleSystem particles_;
	mv::ui::ImGuiRenderer imguiRenderer_;

	// --- editor scene resources ----------------------------------------------

	mv::rhi::TextureHandle depthTexture_ = mv::INVALID_HANDLE;
	bool depthInShaderRead_ = false;

	mv::rhi::PipelineLayoutHandle flatLayout_ = mv::INVALID_HANDLE;
	mv::rhi::PipelineHandle flatPipeline_ = mv::INVALID_HANDLE;

	mv::rhi::BufferHandle groundVertexBuffer_ = mv::INVALID_HANDLE;
	mv::rhi::BufferHandle groundIndexBuffer_ = mv::INVALID_HANDLE;
	mv::rhi::BufferHandle markerVertexBuffer_ = mv::INVALID_HANDLE;
	mv::rhi::BufferHandle markerIndexBuffer_ = mv::INVALID_HANDLE;

	// --- the particle system's scene set, out of dummies ----------------------

	std::vector<mv::rhi::BufferHandle> sceneBuffers_;
	std::vector<mv::rhi::BindGroupHandle> sceneGroups_;
	mv::rhi::BufferHandle dummyStorageA_ = mv::INVALID_HANDLE;
	mv::rhi::BufferHandle dummyStorageB_ = mv::INVALID_HANDLE;
	mv::rhi::BufferHandle dummyStorageC_ = mv::INVALID_HANDLE;
	mv::rhi::TextureHandle dummyTexture_ = mv::INVALID_HANDLE;
	mv::rhi::BufferHandle flatHeights_ = mv::INVALID_HANDLE;

	// --- editing state --------------------------------------------------------

	mv::fx::ParticleSystem::Burst burst_;
	mv::types::f32 emitHeight_ = 1.0f;

	// The sprite image: the path box, the path actually loaded onto the burst,
	// and every image this session has registered (bindless slots are forever).
	char texturePath_[512]{};
	std::string textureLoaded_;
	std::vector<std::pair<std::string, mv::types::u32>> textureCache_;

	bool repeat_ = true;
	mv::types::f32 repeatInterval_ = 0.6f;
	mv::types::f32 repeatTimer_ = 0.0f;

	bool continuous_ = false;
	mv::types::f32 continuousRate_ = 120.0f;
	mv::types::f32 continuousCarry_ = 0.0f;

	char presetName_[128] = "puff";
	std::vector<std::string> presetList_;
	std::string status_ = "tune, burst, save";

	bool showGround_ = true;
	float background_[3] = { 0.10f, 0.11f, 0.13f };

	// --- camera ---------------------------------------------------------------

	mv::types::f32 cameraYaw_ = 0.6f;
	mv::types::f32 cameraPitch_ = 0.25f;
	mv::types::f32 cameraDistance_ = 12.0f;
	mv::math::Vec3 cameraTarget_{ 0.0f, 1.5f, 0.0f };

	mv::types::f32 time_ = 0.0f;
};

// ----------------------------------------------------------------------------

static ParticleEditorApp* gApp = nullptr;

static LRESULT CALLBACK ParticleEditorWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
		return 1;

	switch (msg)
	{
	case WM_SIZE:
		if (gApp && wParam != SIZE_MINIMIZED)
			gApp->requestResize(LOWORD(lParam), HIWORD(lParam));
		return 0;

	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	}

	return DefWindowProc(hWnd, msg, wParam, lParam);
}

bool ParticleEditorApp::initialize(HINSTANCE hInstance, int nCmdShow)
{
	gApp = this;

	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.style = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc = ParticleEditorWndProc;
	wc.hInstance = hInstance;
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	wc.lpszClassName = L"ParticleEditorWindow";
	RegisterClassExW(&wc);

	RECT rect{ 0, 0, (LONG)width_, (LONG)height_ };
	AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);

	hwnd_ = CreateWindowExW(
		0, wc.lpszClassName, L"Particle Editor", WS_OVERLAPPEDWINDOW,
		CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
		nullptr, nullptr, hInstance, nullptr);

	if (!hwnd_)
		return false;

	ShowWindow(hwnd_, nCmdShow);

	rhi_ = mv::rhi::IRHI::createDx12RHI();
	rhi_->initialize(hwnd_);

	// The material system carries the scene/bindless layouts and the sampler
	// presets the particle draw borrows; the editor never draws a material.
	{
		const std::vector<mv::types::u32> vs = readShaderFile("model.vs.cso");
		const std::vector<mv::types::u32> ps = readShaderFile("model.ps.cso");

		if (vs.empty() || ps.empty())
			return false;

		const mv::material::MaterialSystem::ShaderCode vsCode{ vs.data(), (mv::types::u32)(vs.size() * 4) };
		const mv::material::MaterialSystem::ShaderCode psCode{ ps.data(), (mv::types::u32)(ps.size() * 4) };

		if (!materialSystem_.initialize(rhi_, vsCode, psCode,
			{ rhi_->backbufferFormat(), mv::rhi::ETextureFormat::eR16G16_SFLOAT },
			mv::rhi::ETextureFormat::eD32_SFLOAT))
			return false;
	}

	// The flat-lit pipeline for the ground and the emitter marker.
	{
		const std::vector<mv::types::u32> vs = readShaderFile("editor_model.vs.cso");
		const std::vector<mv::types::u32> ps = readShaderFile("editor_model.ps.cso");

		if (vs.empty() || ps.empty())
			return false;

		mv::rhi::PipelineLayoutDesc layoutDesc{};
		layoutDesc.pushConstantSize = sizeof(EditorGpuConstants);
		flatLayout_ = rhi_->createPipelineLayout(layoutDesc);

		mv::rhi::ShaderDesc vsDesc{ mv::rhi::EShaderType::eVertex, vs.data(), (mv::types::u32)(vs.size() * 4), "VSMain" };
		mv::rhi::ShaderDesc psDesc{ mv::rhi::EShaderType::eFragment, ps.data(), (mv::types::u32)(ps.size() * 4), "PSMain" };

		mv::rhi::GraphicsPipelineDesc desc{};
		desc.vs = rhi_->createShader(vsDesc);
		desc.ps = rhi_->createShader(psDesc);
		desc.layoutHandle = flatLayout_;

		desc.vertexLayout.bindings.push_back({
			.binding = 0, .stride = sizeof(mv::asset::ModelVertex), .perInstance = false });
		desc.vertexLayout.attributes.push_back({
			.location = 0, .semanticName = "POSITION", .semanticIndex = 0,
			.binding = 0, .format = mv::rhi::EVertexFormat::eFloat3, .offset = (mv::types::u32)offsetof(mv::asset::ModelVertex, position) });
		desc.vertexLayout.attributes.push_back({
			.location = 1, .semanticName = "NORMAL", .semanticIndex = 0,
			.binding = 0, .format = mv::rhi::EVertexFormat::eFloat3, .offset = (mv::types::u32)offsetof(mv::asset::ModelVertex, normal) });

		desc.depth.depthTestEnable = true;
		desc.depth.depthWriteEnable = true;
		desc.depth.depthCompareOp = mv::rhi::ECompareOp::eLessEqual;
		desc.rasterizer.cullMode = mv::rhi::ECullMode::eNone;

		desc.colorFormats = { rhi_->backbufferFormat() };
		desc.depthFormat = mv::rhi::ETextureFormat::eD32_SFLOAT;

		flatPipeline_ = rhi_->createGraphicsPipeline(desc);

		if (flatPipeline_ == mv::INVALID_HANDLE)
			return false;
	}

	// The ground quad and the marker cube.
	{
		mv::asset::ModelVertex ground[4]{};
		const mv::types::f32 extent = 60.0f;

		for (int i = 0; i < 4; i++)
		{
			ground[i].position[0] = (i & 1) ? extent : -extent;
			ground[i].position[1] = 0.0f;
			ground[i].position[2] = (i & 2) ? extent : -extent;
			ground[i].normal[1] = 1.0f;
		}

		const mv::types::u32 groundIndices[6] = { 0, 1, 3, 0, 3, 2 };

		mv::rhi::BufferDesc vertexDesc{};
		vertexDesc.size = sizeof(ground);
		vertexDesc.usage = mv::rhi::EBufferUsage::eVertex | mv::rhi::EBufferUsage::eTransferDst;
		vertexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;
		groundVertexBuffer_ = rhi_->createBuffer(vertexDesc);
		rhi_->uploadBuffer(groundVertexBuffer_, ground, sizeof(ground));

		mv::rhi::BufferDesc indexDesc{};
		indexDesc.size = sizeof(groundIndices);
		indexDesc.usage = mv::rhi::EBufferUsage::eIndex | mv::rhi::EBufferUsage::eTransferDst;
		indexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;
		groundIndexBuffer_ = rhi_->createBuffer(indexDesc);
		rhi_->uploadBuffer(groundIndexBuffer_, groundIndices, sizeof(groundIndices));

		mv::asset::ModelVertex cube[8]{};
		for (int i = 0; i < 8; i++)
		{
			cube[i].position[0] = (i & 1) ? 0.5f : -0.5f;
			cube[i].position[1] = (i & 2) ? 0.5f : -0.5f;
			cube[i].position[2] = (i & 4) ? 0.5f : -0.5f;
			cube[i].normal[1] = 1.0f;
		}

		const mv::types::u32 cubeIndices[36] = {
			0,1,3, 0,3,2,  4,6,7, 4,7,5,  0,4,5, 0,5,1,
			2,3,7, 2,7,6,  0,2,6, 0,6,4,  1,5,7, 1,7,3 };

		mv::rhi::BufferDesc markerVertexDesc{};
		markerVertexDesc.size = sizeof(cube);
		markerVertexDesc.usage = mv::rhi::EBufferUsage::eVertex | mv::rhi::EBufferUsage::eTransferDst;
		markerVertexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;
		markerVertexBuffer_ = rhi_->createBuffer(markerVertexDesc);
		rhi_->uploadBuffer(markerVertexBuffer_, cube, sizeof(cube));

		mv::rhi::BufferDesc markerIndexDesc{};
		markerIndexDesc.size = sizeof(cubeIndices);
		markerIndexDesc.usage = mv::rhi::EBufferUsage::eIndex | mv::rhi::EBufferUsage::eTransferDst;
		markerIndexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;
		markerIndexBuffer_ = rhi_->createBuffer(markerIndexDesc);
		rhi_->uploadBuffer(markerIndexBuffer_, cubeIndices, sizeof(cubeIndices));
	}

	createDepth();

	// --- the particle system, on the real game shaders -------------------------

	{
		const std::vector<mv::types::u32> emitCs = readShaderFile("particle_emit.cs.cso");
		const std::vector<mv::types::u32> simCs = readShaderFile("particle_sim.cs.cso");
		const std::vector<mv::types::u32> drawVs = readShaderFile("particle_draw.vs.cso");
		const std::vector<mv::types::u32> drawPs = readShaderFile("particle_draw.ps.cso");

		if (emitCs.empty() || simCs.empty() || drawVs.empty() || drawPs.empty())
			return false;

		mv::fx::ParticleSystem::Shaders shaders{};
		shaders.emit = emitCs.data(); shaders.emitSize = (mv::types::u32)(emitCs.size() * 4);
		shaders.sim = simCs.data(); shaders.simSize = (mv::types::u32)(simCs.size() * 4);
		shaders.vs = drawVs.data(); shaders.vsSize = (mv::types::u32)(drawVs.size() * 4);
		shaders.ps = drawPs.data(); shaders.psSize = (mv::types::u32)(drawPs.size() * 4);

		if (!particles_.initialize(rhi_, shaders,
			rhi_->backbufferFormat(),
			mv::rhi::ETextureFormat::eD32_SFLOAT,
			materialSystem_.sceneLayout(), materialSystem_.bindlessLayout()))
			return false;

		// A flat heightfield at zero, so the sim's bounce has the editor floor
		// to land on. Sixteen zeros are terrain enough.
		mv::rhi::BufferDesc heightsDesc{};
		heightsDesc.size = 16 * sizeof(mv::types::f32);
		heightsDesc.usage = mv::rhi::EBufferUsage::eStorage | mv::rhi::EBufferUsage::eTransferDst;
		heightsDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;

		flatHeights_ = rhi_->createBuffer(heightsDesc);

		const mv::types::f32 zeros[16]{};
		rhi_->uploadBuffer(flatHeights_, zeros, sizeof(zeros));

		particles_.setHeightField(flatHeights_, 4, 400.0f, 1.0f);
	}

	// --- the scene set, stood up out of dummies --------------------------------

	{
		mv::rhi::BufferDesc dummyDesc{};
		dummyDesc.size = 256;
		dummyDesc.usage = mv::rhi::EBufferUsage::eStorage;
		dummyDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;

		dummyStorageA_ = rhi_->createBuffer(dummyDesc);
		dummyStorageB_ = rhi_->createBuffer(dummyDesc);
		dummyStorageC_ = rhi_->createBuffer(dummyDesc);

		// One sampled 1x1 stands in for the shadow atlas, the environment map
		// and the cloud shadow: never dereferenced, only bound.
		mv::rhi::TextureDesc textureDesc{};
		textureDesc.width = 1;
		textureDesc.height = 1;
		textureDesc.depth = 1;
		textureDesc.mipLevels = 1;
		textureDesc.format = mv::rhi::ETextureFormat::eR8G8B8A8_UNORM;
		textureDesc.usage = mv::rhi::ETextureUsage::eSampled;
		textureDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalImage;

		dummyTexture_ = rhi_->createTexture(textureDesc);

		{
			const mv::rhi::CommandBufferHandle cmd = rhi_->beginImmediateCommands();
			rhi_->textureBarrier(cmd, {
				dummyTexture_, mv::rhi::EResourceState::eUndefined, mv::rhi::EResourceState::eShaderRead });
			rhi_->endImmediateCommands(cmd);
		}

		const mv::types::u32 frames = rhi_->framesInFlight();
		sceneBuffers_.resize(frames);
		sceneGroups_.resize(frames);

		for (mv::types::u32 i = 0; i < frames; i++)
		{
			mv::rhi::BufferDesc sceneDesc{};
			sceneDesc.size = kSceneBufferSize;
			sceneDesc.usage = mv::rhi::EBufferUsage::eUniform;
			sceneDesc.memoryType = mv::rhi::EMemoryType::eHostVisibleBuffer;

			sceneBuffers_[i] = rhi_->createBuffer(sceneDesc);

			mv::rhi::BindGroupDesc groupDesc{};
			groupDesc.layout = materialSystem_.sceneLayout();
			groupDesc.uniformBuffers.push_back({ .binding = 0, .buffer = sceneBuffers_[i], .offset = 0, .range = kSceneBufferSize });
			groupDesc.storageBuffers.push_back({ .binding = 1, .buffer = dummyStorageA_, .offset = 0, .stride = 16, .count = 16 });
			groupDesc.storageBuffers.push_back({ .binding = 2, .buffer = dummyStorageB_, .offset = 0, .stride = 4, .count = 64 });
			groupDesc.sampledTextures.push_back({ .binding = 3, .texture = dummyTexture_ });
			groupDesc.samplers.push_back({
				.binding = 4,
				.sampler = {
					.filter = mv::rhi::EFilterMode::eLinear,
					.address = mv::rhi::EAddressMode::eClampToEdge,
					.compareEnable = true,
					.compareOp = mv::rhi::ECompareOp::eLessEqual },
				.arrayIndex = 0 });
			groupDesc.sampledTextures.push_back({ .binding = 5, .texture = dummyTexture_ });
			groupDesc.sampledTextures.push_back({ .binding = 6, .texture = dummyTexture_ });
			groupDesc.storageBuffers.push_back({ .binding = 7, .buffer = dummyStorageC_, .offset = 0, .stride = 16, .count = 16 });

			sceneGroups_[i] = rhi_->createBindGroup(groupDesc);
		}
	}

	// ImGui.
	{
		IMGUI_CHECKVERSION();
		ImGui::CreateContext();
		ImGui::StyleColorsDark();
		ImGui::GetIO().IniFilename = nullptr;

		if (!ImGui_ImplWin32_Init(hwnd_))
			return false;

		const std::vector<mv::types::u32> vs = readShaderFile("imgui.vs.cso");
		const std::vector<mv::types::u32> ps = readShaderFile("imgui.ps.cso");

		if (vs.empty() || ps.empty())
			return false;

		const mv::ui::ImGuiRenderer::ShaderCode vsCode{ vs.data(), (mv::types::u32)(vs.size() * 4) };
		const mv::ui::ImGuiRenderer::ShaderCode psCode{ ps.data(), (mv::types::u32)(ps.size() * 4) };

		// The UI draws in the particles' colour-only pass, so no depth format.
		if (!imguiRenderer_.initialize(rhi_, vsCode, psCode, mv::rhi::ETextureFormat::eUndefined))
			return false;
	}

	// A sensible starting burst: the game's impact puff, roughly.
	burst_.count = 48;
	burst_.spread = 0.75f;
	burst_.speed = 3.5f;
	burst_.speedVariance = 1.5f;
	burst_.life = 1.0f;
	burst_.lifeVariance = 0.3f;
	burst_.size = 0.15f;
	burst_.gravityScale = 0.4f;
	burst_.color = 0xFF8FB4C8u;
	burst_.intensity = 2.0f;

	presetList_ = listPresets();

	// The sample sprite that ships with the repo doubles as the path hint.
	strncpy_s(texturePath_, (exeDirectory() + "..\\..\\assets\\particles\\star.png").c_str(), sizeof(texturePath_) - 1);

	return true;
}

void ParticleEditorApp::createDepth()
{
	if (depthTexture_ != mv::INVALID_HANDLE)
		rhi_->freeImage(depthTexture_);

	mv::rhi::TextureDesc desc{};
	desc.width = width_;
	desc.height = height_;
	desc.depth = 1;
	desc.mipLevels = 1;
	desc.format = mv::rhi::ETextureFormat::eD32_SFLOAT;

	// Sampled as well as written: the particle pass reads it back for the soft
	// depth comparison.
	desc.usage = mv::rhi::ETextureUsage::eDepthStencilAttachment | mv::rhi::ETextureUsage::eSampled;
	desc.memoryType = mv::rhi::EMemoryType::eDeviceLocalImage;

	depthTexture_ = rhi_->createTexture(desc);

	const mv::rhi::CommandBufferHandle cmd = rhi_->beginImmediateCommands();
	rhi_->textureBarrier(cmd, {
		depthTexture_, mv::rhi::EResourceState::eUndefined, mv::rhi::EResourceState::eDepthStencilWrite });
	rhi_->endImmediateCommands(cmd);

	depthInShaderRead_ = false;
}

bool ParticleEditorApp::loadTextureImage(const std::string& path)
{
	for (const auto& [cachedPath, index] : textureCache_)
	{
		if (cachedPath == path)
		{
			burst_.texture = index;
			textureLoaded_ = path;
			return true;
		}
	}

	int width = 0, height = 0, channels = 0;
	stbi_uc* pixels = stbi_load(path.c_str(), &width, &height, &channels, 4);

	if (!pixels)
	{
		status_ = "failed to read " + path;
		return false;
	}

	mv::rhi::TextureDesc desc{};
	desc.width = (mv::types::u32)width;
	desc.height = (mv::types::u32)height;
	desc.depth = 1;
	desc.mipLevels = 1;
	desc.format = mv::rhi::ETextureFormat::eR8G8B8A8_SRGB;
	desc.usage = mv::rhi::ETextureUsage::eSampled | mv::rhi::ETextureUsage::eTransferDst;
	desc.memoryType = mv::rhi::EMemoryType::eDeviceLocalImage;

	const mv::rhi::TextureHandle handle = rhi_->createTexture(desc);

	const mv::rhi::TextureUpload upload{ pixels, (mv::types::u64)width * height * 4 };
	rhi_->uploadTexture(handle, &upload, 1);

	stbi_image_free(pixels);

	const mv::types::u32 index = materialSystem_.registerTexture(handle);

	textureCache_.push_back({ path, index });
	burst_.texture = index;
	textureLoaded_ = path;

	std::ostringstream out;
	out << "image " << width << "x" << height << " -> slot " << index;
	status_ = out.str();

	return true;
}

mv::math::Vec3 ParticleEditorApp::cameraEye() const
{
	const mv::types::f32 cp = std::cos(cameraPitch_);

	return {
		cameraTarget_.x + cameraDistance_ * cp * std::sin(cameraYaw_),
		cameraTarget_.y + cameraDistance_ * std::sin(cameraPitch_),
		cameraTarget_.z + cameraDistance_ * cp * std::cos(cameraYaw_) };
}

mv::math::Mat4 ParticleEditorApp::viewProjection() const
{
	const mv::math::Mat4 view = mv::math::lookAtRH(cameraEye(), cameraTarget_, { 0.0f, 1.0f, 0.0f });
	const mv::math::Mat4 proj = mv::math::perspectiveRH(
		1.0472f, (mv::types::f32)width_ / (mv::types::f32)height_, kNearZ, kFarZ);

	return view * proj;
}

void ParticleEditorApp::drawPanel()
{
	ImGui::SetNextWindowPos(ImVec2(16.0f, 16.0f), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize(ImVec2(400.0f, 780.0f), ImGuiCond_FirstUseEver);
	ImGui::Begin("Particles");

	ImGui::Text("%.1f FPS", ImGui::GetIO().Framerate);
	ImGui::TextDisabled("RMB orbit, wheel zoom, MMB pan");
	ImGui::Separator();

	// --- the burst -----------------------------------------------------------

	int count = (int)burst_.count;
	if (ImGui::SliderInt("count", &count, 1, 1024))
		burst_.count = (mv::types::u32)count;

	ImGui::SliderFloat("spread", &burst_.spread, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat("speed", &burst_.speed, 0.0f, 40.0f, "%.2f m/s");
	ImGui::SliderFloat("speed variance", &burst_.speedVariance, 0.0f, 20.0f, "%.2f");
	ImGui::SliderFloat("life", &burst_.life, 0.05f, 12.0f, "%.2f s");
	ImGui::SliderFloat("life variance", &burst_.lifeVariance, 0.0f, 6.0f, "%.2f");
	ImGui::SliderFloat("size", &burst_.size, 0.01f, 2.0f, "%.3f m");
	ImGui::SliderFloat("gravity", &burst_.gravityScale, -1.0f, 3.0f, "%.2f");
	ImGui::SliderFloat("intensity", &burst_.intensity, 0.0f, 20.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
	ImGui::SliderFloat("lit", &burst_.lit, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat("trail", &burst_.trail, 0.0f, 0.3f, "%.3f s");
	ImGui::SliderFloat("turbulence", &burst_.turbulence, 0.0f, 20.0f, "%.1f");
	ImGui::SliderFloat("turbulence freq", &burst_.turbulenceFrequency, 0.1f, 8.0f, "%.2f /m");

	{
		float color[4] = {
			((burst_.color >> 0) & 0xFF) / 255.0f,
			((burst_.color >> 8) & 0xFF) / 255.0f,
			((burst_.color >> 16) & 0xFF) / 255.0f,
			((burst_.color >> 24) & 0xFF) / 255.0f };

		if (ImGui::ColorEdit4("color", color))
		{
			burst_.color =
				((mv::types::u32)(std::clamp(color[0], 0.0f, 1.0f) * 255.0f) << 0) |
				((mv::types::u32)(std::clamp(color[1], 0.0f, 1.0f) * 255.0f) << 8) |
				((mv::types::u32)(std::clamp(color[2], 0.0f, 1.0f) * 255.0f) << 16) |
				((mv::types::u32)(std::clamp(color[3], 0.0f, 1.0f) * 255.0f) << 24);
		}
	}

	{
		float direction[3] = { burst_.direction.x, burst_.direction.y, burst_.direction.z };

		if (ImGui::SliderFloat3("direction", direction, -1.0f, 1.0f, "%.2f"))
			burst_.direction = { direction[0], direction[1], direction[2] };
	}

	ImGui::SliderFloat("emit height", &emitHeight_, 0.0f, 10.0f, "%.2f m");

	// --- the sprite image ----------------------------------------------------

	ImGui::InputText("image", texturePath_, sizeof(texturePath_));

	if (ImGui::Button("load image"))
	{
		if (loadTextureImage(texturePath_))
			; // status came from the load
	}

	ImGui::SameLine();

	if (ImGui::Button("no image"))
	{
		burst_.texture = 0xFFFFFFFFu;
		textureLoaded_.clear();
		status_ = "procedural round dot";
	}

	ImGui::SameLine();
	ImGui::TextDisabled(burst_.texture == 0xFFFFFFFFu ? "sprite: dot" : "sprite: image");

	ImGui::Separator();

	// --- emitting ------------------------------------------------------------

	const auto fire = [&]()
	{
		mv::fx::ParticleSystem::Burst burst = burst_;
		burst.position = { 0.0f, emitHeight_, 0.0f };

		const mv::types::f32 length = std::sqrt(
			burst.direction.x * burst.direction.x +
			burst.direction.y * burst.direction.y +
			burst.direction.z * burst.direction.z);

		burst.direction = length > 1e-4f
			? burst.direction * (1.0f / length)
			: mv::math::Vec3{ 0.0f, 1.0f, 0.0f };

		particles_.emit(burst);
	};

	if (ImGui::Button("burst!", ImVec2(120.0f, 0.0f)))
		fire();

	ImGui::SameLine();
	ImGui::Checkbox("repeat", &repeat_);
	ImGui::SameLine();
	ImGui::Checkbox("continuous", &continuous_);

	if (repeat_)
		ImGui::SliderFloat("interval", &repeatInterval_, 0.1f, 3.0f, "%.2f s");

	if (continuous_)
		ImGui::SliderFloat("rate", &continuousRate_, 1.0f, 2000.0f, "%.0f /s", ImGuiSliderFlags_Logarithmic);

	const mv::types::f32 deltaSeconds = ImGui::GetIO().DeltaTime;

	if (repeat_)
	{
		repeatTimer_ += deltaSeconds;

		if (repeatTimer_ >= repeatInterval_)
		{
			repeatTimer_ = 0.0f;
			fire();
		}
	}

	if (continuous_)
	{
		// The rate accumulates into whole particles: one burst per frame with
		// however many this frame's slice earned.
		continuousCarry_ += continuousRate_ * deltaSeconds;

		const mv::types::u32 due = (mv::types::u32)continuousCarry_;

		if (due > 0)
		{
			continuousCarry_ -= (mv::types::f32)due;

			mv::fx::ParticleSystem::Burst burst = burst_;
			burst.count = due;

			const mv::types::u32 saved = burst_.count;
			burst_.count = due;
			fire();
			burst_.count = saved;
		}
	}

	ImGui::Separator();

	// --- presets -------------------------------------------------------------

	ImGui::InputText("name", presetName_, sizeof(presetName_));

	if (ImGui::Button("save preset"))
	{
		CreateDirectoryA(presetDirectory().c_str(), nullptr);

		const std::string path = presetDirectory() + presetName_ + ".pfx";

		status_ = savePreset(path, burst_, textureLoaded_)
			? std::string("saved ") + presetName_ + ".pfx"
			: std::string("failed to save ") + path;

		presetList_ = listPresets();
	}

	ImGui::SameLine();

	if (ImGui::Button("rescan"))
		presetList_ = listPresets();

	ImGui::Separator();
	ImGui::Checkbox("ground", &showGround_);
	ImGui::SameLine();
	ImGui::ColorEdit3("bg", background_, ImGuiColorEditFlags_NoInputs);

	ImGui::TextDisabled("%s", status_.c_str());

	ImGui::Text("presets");
	ImGui::BeginChild("presets", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);

	for (const std::string& name : presetList_)
	{
		if (ImGui::Selectable(name.c_str()))
		{
			std::string texturePath;

			if (loadPreset(presetDirectory() + name + ".pfx", burst_, texturePath))
			{
				strncpy_s(presetName_, name.c_str(), sizeof(presetName_) - 1);
				status_ = std::string("loaded ") + name + ".pfx";

				// The preset's image comes back with it; the burst's index is
				// per-session, so it is re-resolved through the cache or disk.
				if (!texturePath.empty())
				{
					strncpy_s(texturePath_, texturePath.c_str(), sizeof(texturePath_) - 1);
					loadTextureImage(texturePath);
				}
				else
				{
					burst_.texture = 0xFFFFFFFFu;
					textureLoaded_.clear();
				}
			}
			else
			{
				status_ = std::string("failed to load ") + name + ".pfx";
			}
		}
	}

	ImGui::EndChild();
	ImGui::End();
}

void ParticleEditorApp::render()
{
	const mv::rhi::FrameContext frame = rhi_->beginFrame();
	const mv::rhi::CommandBufferHandle cmd = frame.cmd;

	// The scene constants: the few fields the particle shaders read, the rest
	// zero on purpose.
	{
		const mv::math::Mat4 viewProj = viewProjection();
		const mv::math::Vec3 eye = cameraEye();
		const mv::math::Vec3 forward = mv::math::normalize(cameraTarget_ - eye);

		EditorSceneConstants constants{};
		std::memcpy(constants.viewProj, viewProj.m, sizeof(constants.viewProj));
		constants.cameraPosition[0] = eye.x;
		constants.cameraPosition[1] = eye.y;
		constants.cameraPosition[2] = eye.z;
		constants.cameraForward[0] = forward.x;
		constants.cameraForward[1] = forward.y;
		constants.cameraForward[2] = forward.z;
		constants.viewportSize[0] = (float)width_;
		constants.viewportSize[1] = (float)height_;

		// A neutral ambient in the L0 band: the game's lit particles multiply by
		// the SH irradiance, and 1 / 0.886227 makes that multiply a no-op here,
		// so a preset previews at its authored colour instead of going black
		// against the editor's empty coefficients.
		constants.shCoefficients[0][0] = 1.128379f;
		constants.shCoefficients[0][1] = 1.128379f;
		constants.shCoefficients[0][2] = 1.128379f;

		rhi_->writeBuffer(sceneBuffers_[frame.currentFrameIndex], &constants, sizeof(constants), 0);
	}

	// Emit and step, outside any pass -- the same shape as the game's frame.
	particles_.recordSimulate(cmd, ImGui::GetIO().DeltaTime);

	rhi_->textureBarrier(cmd, {
		frame.backbuffer, mv::rhi::EResourceState::eUndefined, mv::rhi::EResourceState::eColorAttachment });

	// The depth spent last frame as the soft comparison's texture.
	if (depthInShaderRead_)
	{
		rhi_->textureBarrier(cmd, {
			depthTexture_, mv::rhi::EResourceState::eShaderRead, mv::rhi::EResourceState::eDepthStencilWrite });
	}

	// --- pass 1: the flat-lit scene, colour and depth --------------------------

	{
		mv::rhi::RenderPassColorTarget color{};
		color.texture = frame.backbuffer;
		color.clear = true;
		color.clearColor[0] = background_[0];
		color.clearColor[1] = background_[1];
		color.clearColor[2] = background_[2];
		color.clearColor[3] = 1.0f;

		mv::rhi::RenderPassDesc pass{};
		pass.colorTargets.push_back(color);
		pass.depthTarget.texture = depthTexture_;
		pass.depthTarget.clear = true;
		pass.depthTarget.clearDepth = 1.0f;

		rhi_->beginRenderPass(cmd, pass);
		rhi_->setViewport(cmd, 0.0f, 0.0f, (mv::types::f32)width_, (mv::types::f32)height_);
		rhi_->setScissor(cmd, 0, 0, width_, height_);

		const mv::math::Mat4 viewProj = viewProjection();

		rhi_->bindGraphicsPipeline(cmd, flatPipeline_);

		EditorGpuConstants constants{};
		constants.lightDirection[0] = -0.45f;
		constants.lightDirection[1] = -0.75f;
		constants.lightDirection[2] = -0.5f;

		if (showGround_)
		{
			std::memcpy(constants.viewProj, viewProj.m, sizeof(constants.viewProj));
			constants.tint[0] = 0.16f;
			constants.tint[1] = 0.19f;
			constants.tint[2] = 0.16f;
			constants.tint[3] = 1.0f;

			rhi_->bindVertexBuffer(cmd, 0, groundVertexBuffer_, sizeof(mv::asset::ModelVertex), 0);
			rhi_->bindIndexBuffer(cmd, groundIndexBuffer_, mv::rhi::EIndexFormat::eUint32, 0);
			rhi_->pushConstants(cmd, flatLayout_, &constants, sizeof(constants), 0);
			rhi_->drawIndexed(cmd, 6, 1, 0, 0, 0);
		}

		// The emitter, as a small pulsing cube at the spawn point.
		{
			const mv::types::f32 pulse = 0.7f + 0.3f * std::sin(time_ * 6.0f);

			mv::math::Mat4 place = mv::math::Mat4::identity();
			place.m[0] = 0.15f; place.m[5] = 0.15f; place.m[10] = 0.15f;
			place.m[13] = emitHeight_;

			const mv::math::Mat4 full = place * viewProj;
			std::memcpy(constants.viewProj, full.m, sizeof(constants.viewProj));
			constants.tint[0] = 0.95f * pulse;
			constants.tint[1] = 0.55f * pulse;
			constants.tint[2] = 0.15f * pulse;
			constants.tint[3] = 1.0f;

			rhi_->bindVertexBuffer(cmd, 0, markerVertexBuffer_, sizeof(mv::asset::ModelVertex), 0);
			rhi_->bindIndexBuffer(cmd, markerIndexBuffer_, mv::rhi::EIndexFormat::eUint32, 0);
			rhi_->pushConstants(cmd, flatLayout_, &constants, sizeof(constants), 0);
			rhi_->drawIndexed(cmd, 36, 1, 0, 0, 0);
		}

		rhi_->endRenderPass(cmd);
	}

	// --- pass 2: particles over the scene, UI over everything ------------------

	rhi_->textureBarrier(cmd, {
		depthTexture_, mv::rhi::EResourceState::eDepthStencilWrite, mv::rhi::EResourceState::eShaderRead });
	depthInShaderRead_ = true;

	{
		mv::rhi::RenderPassColorTarget color{};
		color.texture = frame.backbuffer;
		color.clear = false;

		mv::rhi::RenderPassDesc pass{};
		pass.colorTargets.push_back(color);

		rhi_->beginRenderPass(cmd, pass);
		rhi_->setViewport(cmd, 0.0f, 0.0f, (mv::types::f32)width_, (mv::types::f32)height_);
		rhi_->setScissor(cmd, 0, 0, width_, height_);

		particles_.recordDraw(
			cmd,
			sceneGroups_[frame.currentFrameIndex],
			materialSystem_.bindlessBindGroup(),
			depthTexture_,
			kNearZ, kFarZ);

		imguiRenderer_.render(cmd, frame.currentFrameIndex);

		rhi_->endRenderPass(cmd);
	}

	rhi_->endFrame();
}

void ParticleEditorApp::tick()
{
	if (pendingWidth_ != 0 && pendingHeight_ != 0 &&
		(pendingWidth_ != width_ || pendingHeight_ != height_))
	{
		width_ = pendingWidth_;
		height_ = pendingHeight_;
		rhi_->resize(width_, height_);
		createDepth();
	}
	pendingWidth_ = 0;
	pendingHeight_ = 0;

	ImGui_ImplWin32_NewFrame();
	ImGui::NewFrame();

	time_ += ImGui::GetIO().DeltaTime;

	drawPanel();

	ImGuiIO& io = ImGui::GetIO();

	if (!io.WantCaptureMouse)
	{
		if (ImGui::IsMouseDown(ImGuiMouseButton_Right))
		{
			cameraYaw_ -= io.MouseDelta.x * 0.008f;
			cameraPitch_ = std::clamp(cameraPitch_ + io.MouseDelta.y * 0.008f, -1.5f, 1.5f);
		}

		if (io.MouseWheel != 0.0f)
			cameraDistance_ = std::clamp(cameraDistance_ * (1.0f - io.MouseWheel * 0.1f), 1.0f, 200.0f);

		if (ImGui::IsMouseDown(ImGuiMouseButton_Middle))
		{
			const mv::math::Vec3 eye = cameraEye();
			const mv::math::Vec3 forward = mv::math::normalize(cameraTarget_ - eye);
			const mv::math::Vec3 right = mv::math::normalize(mv::math::cross(forward, { 0.0f, 1.0f, 0.0f }));
			const mv::math::Vec3 up = mv::math::cross(right, forward);

			const mv::types::f32 speed = cameraDistance_ * 0.0016f;
			cameraTarget_ = cameraTarget_ +
				right * (-io.MouseDelta.x * speed) + up * (io.MouseDelta.y * speed);
		}
	}

	ImGui::Render();

	render();
}

void ParticleEditorApp::run()
{
	MSG msg{};

	while (true)
	{
		if (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			if (msg.message == WM_QUIT)
				return;

			TranslateMessage(&msg);
			DispatchMessage(&msg);
			continue;
		}

		tick();
	}
}

void ParticleEditorApp::deinitialize()
{
	if (rhi_)
		rhi_->waitIdle();

	imguiRenderer_.deinitialize();
	ImGui_ImplWin32_Shutdown();
	ImGui::DestroyContext();

	particles_.deinitialize();
	materialSystem_.deinitialize();

	if (rhi_)
	{
		rhi_->deinitialize();
		rhi_ = nullptr;
	}

	gApp = nullptr;
}

// ----------------------------------------------------------------------------

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow)
{
	try
	{
		ParticleEditorApp app;

		if (!app.initialize(hInstance, nCmdShow))
			return -1;

		app.run();
		app.deinitialize();
	}
	catch (const std::exception& e)
	{
		MessageBoxA(nullptr, e.what(), "Particle Editor", MB_OK | MB_ICONERROR);
		return -1;
	}

	return 0;
}
