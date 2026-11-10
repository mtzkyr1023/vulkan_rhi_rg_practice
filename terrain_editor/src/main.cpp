// Terrain editor: the island workshop, split out of proj001 into its own tool.
//
// Generates terrain through the very module the game uses -- composite noise,
// droplet erosion, geological bake -- sculpts it with the same brushes (raise,
// smooth, flatten, crater, road, paint), and saves the same files the game
// loads: .terrain parameter presets and .hmap binary heightmaps in
// assets/terrain/, where "default" is what proj001 auto-loads at startup.
//
// Deliberately lean, like the other editors: one textured pipeline drawing the
// terrain's own baked base colour with the brush ring painted in the pixel
// shader, a translucent water reference plane, a fly camera, ImGui for the
// panel. No shadows, no fog, no visibility buffer.
//
// Controls: WASD + Q/E fly, RMB look, LMB brush, Shift+LMB inverse brush.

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
#include "terrain/terrain.h"
#include "ui/imgui_renderer.h"
#include "util/math.h"
#include "util/noise.h"

#include "imgui.h"
#include "backends/imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace
{
	std::string exeDirectory()
	{
		char modulePath[MAX_PATH]{};
		GetModuleFileNameA(nullptr, modulePath, MAX_PATH);

		std::string path = modulePath;
		const size_t slash = path.find_last_of('\\');
		return (slash == std::string::npos) ? std::string() : path.substr(0, slash + 1);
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

	// The source asset tree, the same convention every other editor uses: what
	// is saved here is immediately part of the repo, and immediately what the
	// game's own loader finds.
	std::string terrainAssetDirectory()
	{
		return exeDirectory() + "..\\..\\assets\\terrain\\";
	}

	std::vector<std::string> listTerrainFiles(const char* extension)
	{
		std::vector<std::string> names;

		WIN32_FIND_DATAA data{};
		const std::string pattern = terrainAssetDirectory() + "*" + extension;
		HANDLE find = FindFirstFileA(pattern.c_str(), &data);

		if (find == INVALID_HANDLE_VALUE)
			return names;

		const size_t extensionLength = strlen(extension);

		do
		{
			std::string name = data.cFileName;

			if (name.size() > extensionLength)
				names.push_back(name.substr(0, name.size() - extensionLength));
		} while (FindNextFileA(find, &data));

		FindClose(find);
		std::sort(names.begin(), names.end());

		return names;
	}

	inline mv::types::f32 editSmoothstep(mv::types::f32 edge0, mv::types::f32 edge1, mv::types::f32 x)
	{
		const mv::types::f32 t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);

		return t * t * (3.0f - 2.0f * t);
	}

	// Must match TerrainEditorConstants in editor_terrain.hlsl.
	struct TerrainEditorGpuConstants
	{
		mv::types::f32 viewProj[16];

		mv::types::f32 cameraPosition[3];
		mv::types::f32 flatColor = 0.0f;

		mv::types::f32 lightDirection[3]{ -0.45f, -0.75f, -0.5f };
		mv::types::f32 brushRadius = 0.0f;

		mv::types::f32 brushCenter[3]{};
		mv::types::u32 textureIndex = 0;

		mv::types::f32 tint[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
	};

	static_assert(sizeof(TerrainEditorGpuConstants) == 128, "push block layout drifted");

	// The heightmap file: a fixed header, the heights, and optionally the paint
	// channel. Must stay byte-identical with proj001's HeightmapFileHeader.
	struct HeightmapFileHeader
	{
		char magic[4];
		mv::types::u32 width = 0;
		mv::types::u32 height = 0;
		mv::types::u32 hasPaint = 0;
		mv::types::f32 worldSize = 0.0f;
		mv::types::f32 heightScale = 0.0f;
		mv::types::f32 waterHeight = 0.0f;
		mv::types::f32 waterLevel = 0.0f;
	};
}

// ----------------------------------------------------------------------------

class EditorApp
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
	void render();
	void createDepth();

	void drawPanel();
	void updateCamera(float deltaSeconds);
	void updateBrush(float deltaSeconds);

	void regenerate();
	void rebuildFromEdit();

	bool raycastTerrain(
		const mv::math::Vec3& origin, const mv::math::Vec3& direction,
		mv::math::Vec3& outHit) const;

	void applyBrush(const mv::math::Vec3& hit, bool inverse, float deltaSeconds);
	void applyRoad(const mv::math::Vec3& a, const mv::math::Vec3& b);

	bool savePreset(const std::string& name);
	bool loadPreset(const std::string& name);
	bool saveHeightmap(const std::string& name);
	bool loadHeightmap(const std::string& name);

	mv::math::Mat4 viewProjection() const;
	mv::math::Vec3 cameraForward() const;

private:
	HWND hwnd_ = nullptr;
	mv::types::u32 width_ = 1600;
	mv::types::u32 height_ = 900;
	mv::types::u32 pendingWidth_ = 0;
	mv::types::u32 pendingHeight_ = 0;

	std::shared_ptr<mv::rhi::IRHI> rhi_;

	mv::material::MaterialSystem materialSystem_;
	mv::terrain::Terrain terrain_;

	mv::ui::ImGuiRenderer imguiRenderer_;

	mv::rhi::TextureHandle depthTexture_ = mv::INVALID_HANDLE;
	mv::rhi::PipelineLayoutHandle pipelineLayout_ = mv::INVALID_HANDLE;
	mv::rhi::PipelineHandle terrainPipeline_ = mv::INVALID_HANDLE;
	mv::rhi::PipelineHandle waterPipeline_ = mv::INVALID_HANDLE;

	// A unit quad in xz for the water plane.
	mv::rhi::BufferHandle quadVertexBuffer_ = mv::INVALID_HANDLE;
	mv::rhi::BufferHandle quadIndexBuffer_ = mv::INVALID_HANDLE;

	// --- terrain parameters ---------------------------------------------------
	mv::noise::NoiseDesc noise_;
	mv::terrain::TerrainDesc desc_;
	mv::types::f32 waterLevel_ = 70.0f;
	bool terrainBuilt_ = false;

	// --- editing state --------------------------------------------------------
	int brush_ = 0;
	mv::types::f32 brushRadius_ = 25.0f;
	mv::types::f32 brushStrength_ = 0.5f;

	bool strokeActive_ = false;
	bool editDirty_ = false;
	mv::types::f32 rebuildTimer_ = 0.0f;
	mv::types::f32 flattenHeight_ = 0.0f;

	bool roadHasStart_ = false;
	mv::math::Vec3 roadStart_{};

	mv::math::Vec3 cursor_{};
	bool cursorValid_ = false;

	char presetName_[128] = "default";
	char heightmapName_[128] = "default";
	std::vector<std::string> presetList_;
	std::vector<std::string> heightmapList_;

	std::string status_ = "Regenerate builds the island";

	// --- camera ---------------------------------------------------------------
	// South of the archipelago looking north over it: forward is -z at yaw 0.
	mv::math::Vec3 cameraPosition_{ 0.0f, 1400.0f, 4600.0f };
	mv::types::f32 cameraYaw_ = 0.0f;
	mv::types::f32 cameraPitch_ = -0.35f;
	mv::types::f32 cameraSpeed_ = 500.0f;
};

// ----------------------------------------------------------------------------

static EditorApp* gApp = nullptr;

static LRESULT CALLBACK EditorWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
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

bool EditorApp::initialize(HINSTANCE hInstance, int nCmdShow)
{
	gApp = this;

	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.style = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc = EditorWndProc;
	wc.hInstance = hInstance;
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	wc.lpszClassName = L"TerrainEditorWindow";
	RegisterClassExW(&wc);

	RECT rect{ 0, 0, (LONG)width_, (LONG)height_ };
	AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);

	hwnd_ = CreateWindowExW(
		0, wc.lpszClassName, L"Terrain Editor", WS_OVERLAPPEDWINDOW,
		CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
		nullptr, nullptr, hInstance, nullptr);

	if (!hwnd_)
		return false;

	ShowWindow(hwnd_, nCmdShow);

	rhi_ = mv::rhi::IRHI::createDx12RHI();
	rhi_->initialize(hwnd_);

	// The material system carries the bindless set the bake registers the
	// terrain maps into; the editor never draws through its pipelines.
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

	// The terrain module, CPU path throughout: no compute builder, no mip
	// generator -- the editor trades a slower Regenerate for zero pipeline
	// plumbing, and the erosion default forces the CPU path anyway.
	if (!terrain_.initialize(rhi_, &materialSystem_))
		return false;

	// The editor's own pipelines: bindless set + push constants.
	{
		const std::vector<mv::types::u32> vs = readShaderFile("editor_terrain.vs.cso");
		const std::vector<mv::types::u32> ps = readShaderFile("editor_terrain.ps.cso");

		if (vs.empty() || ps.empty())
			return false;

		mv::rhi::PipelineLayoutDesc layoutDesc{};
		layoutDesc.bindGroups.push_back(materialSystem_.bindlessLayout());
		layoutDesc.pushConstantSize = sizeof(TerrainEditorGpuConstants);
		pipelineLayout_ = rhi_->createPipelineLayout(layoutDesc);

		mv::rhi::ShaderDesc vsDesc{ mv::rhi::EShaderType::eVertex, vs.data(), (mv::types::u32)(vs.size() * 4), "VSMain" };
		mv::rhi::ShaderDesc psDesc{ mv::rhi::EShaderType::eFragment, ps.data(), (mv::types::u32)(ps.size() * 4), "PSMain" };

		mv::rhi::GraphicsPipelineDesc desc{};
		desc.vs = rhi_->createShader(vsDesc);
		desc.ps = rhi_->createShader(psDesc);
		desc.layoutHandle = pipelineLayout_;

		desc.vertexLayout.bindings.push_back({
			.binding = 0, .stride = sizeof(mv::asset::ModelVertex), .perInstance = false });
		desc.vertexLayout.attributes.push_back({
			.location = 0, .semanticName = "POSITION", .semanticIndex = 0,
			.binding = 0, .format = mv::rhi::EVertexFormat::eFloat3, .offset = (mv::types::u32)offsetof(mv::asset::ModelVertex, position) });
		desc.vertexLayout.attributes.push_back({
			.location = 1, .semanticName = "NORMAL", .semanticIndex = 0,
			.binding = 0, .format = mv::rhi::EVertexFormat::eFloat3, .offset = (mv::types::u32)offsetof(mv::asset::ModelVertex, normal) });
		desc.vertexLayout.attributes.push_back({
			.location = 2, .semanticName = "TEXCOORD", .semanticIndex = 0,
			.binding = 0, .format = mv::rhi::EVertexFormat::eFloat2, .offset = (mv::types::u32)offsetof(mv::asset::ModelVertex, uv) });

		desc.depth.depthTestEnable = true;
		desc.depth.depthWriteEnable = true;
		desc.depth.depthCompareOp = mv::rhi::ECompareOp::eLessEqual;

		desc.rasterizer.cullMode = mv::rhi::ECullMode::eNone;

		desc.colorFormats = { rhi_->backbufferFormat() };
		desc.depthFormat = mv::rhi::ETextureFormat::eD32_SFLOAT;

		terrainPipeline_ = rhi_->createGraphicsPipeline(desc);

		// The water plane: same shader, flat colour, alpha blended, no depth
		// write -- a reference sheet, not geometry.
		desc.depth.depthWriteEnable = false;
		desc.blend.blendEnable = true;
		desc.blend.srcColorFactor = mv::rhi::EBlendFactor::eSrcAlpha;
		desc.blend.dstColorFactor = mv::rhi::EBlendFactor::eOneMinusSrcAlpha;
		desc.blend.colorOp = mv::rhi::EBlendOp::eAdd;
		desc.blend.srcAlphaFactor = mv::rhi::EBlendFactor::eOne;
		desc.blend.dstAlphaFactor = mv::rhi::EBlendFactor::eOneMinusSrcAlpha;
		desc.blend.alphaOp = mv::rhi::EBlendOp::eAdd;

		waterPipeline_ = rhi_->createGraphicsPipeline(desc);

		if (terrainPipeline_ == mv::INVALID_HANDLE || waterPipeline_ == mv::INVALID_HANDLE)
			return false;
	}

	// The water quad: a unit square in xz, scaled by the push matrix at draw.
	{
		mv::asset::ModelVertex vertices[4]{};

		for (int i = 0; i < 4; i++)
		{
			vertices[i].position[0] = (i & 1) ? 0.5f : -0.5f;
			vertices[i].position[2] = (i & 2) ? 0.5f : -0.5f;
			vertices[i].normal[1] = 1.0f;
		}

		const mv::types::u32 indices[6] = { 0, 1, 3, 0, 3, 2 };

		mv::rhi::BufferDesc vertexDesc{};
		vertexDesc.size = sizeof(vertices);
		vertexDesc.usage = mv::rhi::EBufferUsage::eVertex | mv::rhi::EBufferUsage::eTransferDst;
		vertexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;
		quadVertexBuffer_ = rhi_->createBuffer(vertexDesc);
		rhi_->uploadBuffer(quadVertexBuffer_, vertices, sizeof(vertices));

		mv::rhi::BufferDesc indexDesc{};
		indexDesc.size = sizeof(indices);
		indexDesc.usage = mv::rhi::EBufferUsage::eIndex | mv::rhi::EBufferUsage::eTransferDst;
		indexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;
		quadIndexBuffer_ = rhi_->createBuffer(indexDesc);
		rhi_->uploadBuffer(quadIndexBuffer_, indices, sizeof(indices));
	}

	createDepth();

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

		if (!imguiRenderer_.initialize(rhi_, vsCode, psCode, mv::rhi::ETextureFormat::eD32_SFLOAT))
			return false;
	}

	// The game's terrain noise defaults, so an untouched Regenerate here makes
	// the very island proj001 makes.
	noise_.basis = mv::noise::EBasis::eValue;
	noise_.fractal = mv::noise::EFractal::eBillow;
	noise_.frequency = 10.0f;
	noise_.octaves = 7;
	noise_.lacunarity = 2.05f;
	noise_.gain = 0.2f;
	noise_.warpStrength = 0.22f;
	noise_.warpFrequency = 6.4f;
	noise_.seed = 20250823;

	presetList_ = listTerrainFiles(".terrain");
	heightmapList_ = listTerrainFiles(".hmap");

	// Start from the shipped default when there is one, from fresh noise
	// otherwise -- the same decision the game makes at startup.
	regenerate();

	if (loadHeightmap("default"))
		status_ = "loaded default.hmap";

	return true;
}

void EditorApp::createDepth()
{
	if (depthTexture_ != mv::INVALID_HANDLE)
		rhi_->freeImage(depthTexture_);

	mv::rhi::TextureDesc desc{};
	desc.width = width_;
	desc.height = height_;
	desc.depth = 1;
	desc.mipLevels = 1;
	desc.format = mv::rhi::ETextureFormat::eD32_SFLOAT;
	desc.usage = mv::rhi::ETextureUsage::eDepthStencilAttachment;
	desc.memoryType = mv::rhi::EMemoryType::eDeviceLocalImage;

	depthTexture_ = rhi_->createTexture(desc);

	const mv::rhi::CommandBufferHandle cmd = rhi_->beginImmediateCommands();
	rhi_->textureBarrier(cmd, {
		depthTexture_, mv::rhi::EResourceState::eUndefined, mv::rhi::EResourceState::eDepthStencilWrite });
	rhi_->endImmediateCommands(cmd);
}

// ----------------------------------------------------------------------------

void EditorApp::regenerate()
{
	rhi_->waitIdle();

	terrain_.build(noise_, desc_);
	terrainBuilt_ = true;

	waterLevel_ = desc_.waterHeight;

	status_ = "rebuilt in " + std::to_string((int)terrain_.lastBuildMilliseconds()) + " ms";
}

void EditorApp::rebuildFromEdit()
{
	rhi_->waitIdle();

	terrain_.rebuildFromHeightmap(desc_);

	editDirty_ = false;
	rebuildTimer_ = 0.0f;
}

// ----------------------------------------------------------------------------

mv::math::Vec3 EditorApp::cameraForward() const
{
	return mv::math::normalize({
		std::cos(cameraPitch_) * std::sin(cameraYaw_),
		std::sin(cameraPitch_),
		-std::cos(cameraPitch_) * std::cos(cameraYaw_) });
}

mv::math::Mat4 EditorApp::viewProjection() const
{
	const mv::math::Vec3 forward = cameraForward();

	const mv::math::Mat4 view = mv::math::lookAtRH(
		cameraPosition_, cameraPosition_ + forward, { 0.0f, 1.0f, 0.0f });

	const mv::math::Mat4 projection = mv::math::perspectiveRH(
		1.0472f, (mv::types::f32)width_ / (mv::types::f32)height_, 0.5f,
		(std::max)(8000.0f, desc_.worldSize * 2.5f));

	return view * projection;
}

void EditorApp::updateCamera(float deltaSeconds)
{
	ImGuiIO& io = ImGui::GetIO();

	if (io.WantCaptureMouse || io.WantCaptureKeyboard)
		return;

	if (ImGui::IsMouseDown(ImGuiMouseButton_Right))
	{
		cameraYaw_ += io.MouseDelta.x * 0.004f;
		cameraPitch_ = std::clamp(cameraPitch_ - io.MouseDelta.y * 0.004f, -1.5f, 1.5f);
	}

	const mv::math::Vec3 forward = cameraForward();
	const mv::math::Vec3 right = mv::math::normalize(
		mv::math::cross(forward, { 0.0f, 1.0f, 0.0f }));

	mv::math::Vec3 move{};

	if (ImGui::IsKeyDown(ImGuiKey_W)) move = move + forward;
	if (ImGui::IsKeyDown(ImGuiKey_S)) move = move - forward;
	if (ImGui::IsKeyDown(ImGuiKey_D)) move = move + right;
	if (ImGui::IsKeyDown(ImGuiKey_A)) move = move - right;
	if (ImGui::IsKeyDown(ImGuiKey_E)) move.y += 1.0f;
	if (ImGui::IsKeyDown(ImGuiKey_Q)) move.y -= 1.0f;

	const mv::types::f32 boost = ImGui::IsKeyDown(ImGuiKey_LeftShift) ? 3.0f : 1.0f;

	cameraPosition_ = cameraPosition_ + move * (cameraSpeed_ * boost * deltaSeconds);
}

// ----------------------------------------------------------------------------

bool EditorApp::raycastTerrain(
	const mv::math::Vec3& origin, const mv::math::Vec3& direction,
	mv::math::Vec3& outHit) const
{
	if (!terrainBuilt_)
		return false;

	// A march with a bisect finish: the heightfield is the collision.
	const mv::types::f32 tMax = (std::max)(8000.0f, desc_.worldSize * 1.8f);

	mv::types::f32 t = 1.0f;
	mv::types::f32 step = 3.0f;
	mv::types::f32 previous = t;

	for (int i = 0; i < 6000 && t < tMax; i++)
	{
		const mv::math::Vec3 p = origin + direction * t;

		if (p.y < terrain_.heightAt(p.x, p.z))
		{
			mv::types::f32 lo = previous;
			mv::types::f32 hi = t;

			for (int b = 0; b < 16; b++)
			{
				const mv::types::f32 mid = (lo + hi) * 0.5f;
				const mv::math::Vec3 m = origin + direction * mid;

				if (m.y < terrain_.heightAt(m.x, m.z))
					hi = mid;
				else
					lo = mid;
			}

			outHit = origin + direction * ((lo + hi) * 0.5f);
			return true;
		}

		previous = t;
		t += step;
		step = (std::min)(step * 1.02f, tMax / 500.0f);
	}

	return false;
}

void EditorApp::updateBrush(float deltaSeconds)
{
	cursorValid_ = false;

	if (!terrainBuilt_)
		return;

	ImGuiIO& io = ImGui::GetIO();

	const float ndcX = (io.MousePos.x / (float)width_) * 2.0f - 1.0f;
	const float ndcY = 1.0f - (io.MousePos.y / (float)height_) * 2.0f;

	if (ndcX < -1.0f || ndcX > 1.0f || ndcY < -1.0f || ndcY > 1.0f)
		return;

	const mv::math::Vec3 forward = cameraForward();
	const mv::math::Vec3 right = mv::math::normalize(
		mv::math::cross(forward, { 0.0f, 1.0f, 0.0f }));
	const mv::math::Vec3 up = mv::math::cross(right, forward);

	const float tanHalfFov = 0.57735f;
	const float aspect = (float)width_ / (float)height_;

	const mv::math::Vec3 direction = mv::math::normalize(
		forward
		+ right * (ndcX * tanHalfFov * aspect)
		+ up * (ndcY * tanHalfFov));

	mv::math::Vec3 hit;

	if (!raycastTerrain(cameraPosition_, direction, hit))
		return;

	cursor_ = hit;
	cursorValid_ = true;

	// A stroke that wanders onto the panel ends; whatever it changed lands.
	if (io.WantCaptureMouse)
	{
		if (strokeActive_)
		{
			strokeActive_ = false;

			if (editDirty_)
				rebuildFromEdit();
		}

		return;
	}

	// RMB belongs to the camera; the inverse brush is Shift.
	const bool inverse = ImGui::IsKeyDown(ImGuiKey_LeftShift);

	// The road tool is click-driven: first click plants the start, the second
	// lays the road. Escape abandons the pending start.
	if (brush_ == 4)
	{
		if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			if (!roadHasStart_)
			{
				roadStart_ = hit;
				roadHasStart_ = true;
			}
			else
			{
				applyRoad(roadStart_, hit);
				roadHasStart_ = false;
				rebuildFromEdit();
			}
		}

		if (ImGui::IsKeyPressed(ImGuiKey_Escape))
			roadHasStart_ = false;

		return;
	}

	// The crater stamp is one shot per click; Shift stamps a mound.
	if (brush_ == 3)
	{
		if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			applyBrush(hit, inverse, 1.0f);
			rebuildFromEdit();
		}

		return;
	}

	const bool leftDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);

	if (leftDown)
	{
		if (!strokeActive_)
		{
			strokeActive_ = true;

			// Flatten levels everything to where the stroke began.
			flattenHeight_ = (desc_.heightScale > 0.0f)
				? std::clamp(hit.y / desc_.heightScale, 0.0f, 1.0f)
				: 0.0f;
		}

		applyBrush(hit, inverse, deltaSeconds);
		editDirty_ = true;
	}
	else if (strokeActive_)
	{
		strokeActive_ = false;

		if (editDirty_)
			rebuildFromEdit();
	}

	// While the button is held, the world catches up in throttled steps: the
	// CPU rebuild costs real milliseconds, so it runs at punctuation marks
	// rather than every frame.
	if (editDirty_)
	{
		rebuildTimer_ += deltaSeconds;

		if (rebuildTimer_ >= 0.35f)
			rebuildFromEdit();
	}
}

void EditorApp::applyBrush(const mv::math::Vec3& hit, bool inverse, float deltaSeconds)
{
	mv::terrain::Heightmap& map = terrain_.editableHeightmap();

	if (map.width < 2 || map.heights.empty())
		return;

	const float world = desc_.worldSize;
	const float half = world * 0.5f;
	const float radius = (std::max)(brushRadius_, 1.0f);
	const float texelSize = world / (float)(map.width - 1);

	const int centerX = (int)((hit.x + half) / world * (float)(map.width - 1) + 0.5f);
	const int centerZ = (int)((hit.z + half) / world * (float)(map.height - 1) + 0.5f);
	const int reach = (std::max)(1, (int)(radius / texelSize) + 1);

	const int x0 = std::clamp(centerX - reach, 0, (int)map.width - 1);
	const int x1 = std::clamp(centerX + reach, 0, (int)map.width - 1);
	const int z0 = std::clamp(centerZ - reach, 0, (int)map.height - 1);
	const int z1 = std::clamp(centerZ + reach, 0, (int)map.height - 1);

	std::vector<mv::types::f32>* paint =
		(brush_ == 5) ? &terrain_.paintChannel() : nullptr;

	const float strength = brushStrength_;
	const float sign = inverse ? -1.0f : 1.0f;

	for (int z = z0; z <= z1; z++)
	{
		for (int x = x0; x <= x1; x++)
		{
			const float dx = (float)(x - centerX) * texelSize;
			const float dz = (float)(z - centerZ) * texelSize;
			const float distance = std::sqrt(dx * dx + dz * dz);

			if (distance >= radius)
				continue;

			// Cosine falloff: full in the middle, feathered to nothing at the rim.
			const float falloff = 0.5f + 0.5f * std::cos(distance / radius * 3.14159265f);
			const size_t index = (size_t)z * map.width + x;
			float& height = map.heights[index];

			switch (brush_)
			{
			case 0: // raise / lower
				height = std::clamp(
					height + sign * strength * 0.06f * deltaSeconds * falloff, 0.0f, 1.0f);
				break;

			case 1: // smooth
			{
				const int xm = (std::max)(x - 1, 0);
				const int xp = (std::min)(x + 1, (int)map.width - 1);
				const int zm = (std::max)(z - 1, 0);
				const int zp = (std::min)(z + 1, (int)map.height - 1);

				const float average = (
					map.heights[(size_t)z * map.width + xm] +
					map.heights[(size_t)z * map.width + xp] +
					map.heights[(size_t)zm * map.width + x] +
					map.heights[(size_t)zp * map.width + x]) * 0.25f;

				height += (average - height) *
					(std::min)(1.0f, strength * 6.0f * deltaSeconds) * falloff;
				break;
			}

			case 2: // flatten to the stroke's starting height
				height += (flattenHeight_ - height) *
					(std::min)(1.0f, strength * 6.0f * deltaSeconds) * falloff;
				break;

			case 3: // crater: a bowl with a raised rim (deltaSeconds is 1, one shot)
			{
				const float depth = strength * 0.05f;
				const float rimBand = (std::max)(
					0.0f, 1.0f - std::abs(distance / radius - 0.72f) * 4.5f);

				height = std::clamp(
					height - sign * depth * falloff + sign * depth * 0.45f * rimBand,
					0.0f, 1.0f);
				break;
			}

			case 5: // material paint: +rock / -sand
			{
				float& value = (*paint)[index];
				value = std::clamp(
					value + sign * strength * 3.0f * deltaSeconds * falloff, -1.0f, 1.0f);
				break;
			}

			default:
				break;
			}
		}
	}
}

void EditorApp::applyRoad(const mv::math::Vec3& a, const mv::math::Vec3& b)
{
	mv::terrain::Heightmap& map = terrain_.editableHeightmap();

	if (map.width < 2 || map.heights.empty() || desc_.heightScale <= 0.0f)
		return;

	const float world = desc_.worldSize;
	const float half = world * 0.5f;
	const float width = (std::max)(brushRadius_, 1.0f);
	const float texelSize = world / (float)(map.width - 1);

	const float heightA = std::clamp(a.y / desc_.heightScale, 0.0f, 1.0f);
	const float heightB = std::clamp(b.y / desc_.heightScale, 0.0f, 1.0f);

	const float minX = (std::min)(a.x, b.x) - width;
	const float maxX = (std::max)(a.x, b.x) + width;
	const float minZ = (std::min)(a.z, b.z) - width;
	const float maxZ = (std::max)(a.z, b.z) + width;

	const int x0 = std::clamp((int)((minX + half) / texelSize), 0, (int)map.width - 1);
	const int x1 = std::clamp((int)((maxX + half) / texelSize) + 1, 0, (int)map.width - 1);
	const int z0 = std::clamp((int)((minZ + half) / texelSize), 0, (int)map.height - 1);
	const int z1 = std::clamp((int)((maxZ + half) / texelSize) + 1, 0, (int)map.height - 1);

	const float abX = b.x - a.x;
	const float abZ = b.z - a.z;
	const float lengthSquared = (std::max)(abX * abX + abZ * abZ, 1e-6f);

	// The road paints itself dirt as it grades: a graded strip of bright
	// meadow reads as a glitch, a sandy one reads as a track.
	std::vector<mv::types::f32>& paint = terrain_.paintChannel();

	for (int z = z0; z <= z1; z++)
	{
		for (int x = x0; x <= x1; x++)
		{
			const float worldX = -half + (float)x * texelSize;
			const float worldZ = -half + (float)z * texelSize;

			const float t = std::clamp(
				((worldX - a.x) * abX + (worldZ - a.z) * abZ) / lengthSquared, 0.0f, 1.0f);

			const float closestX = a.x + abX * t;
			const float closestZ = a.z + abZ * t;

			const float dx = worldX - closestX;
			const float dz = worldZ - closestZ;
			const float distance = std::sqrt(dx * dx + dz * dz);

			if (distance >= width)
				continue;

			// The grade eases in and out along the length as well as across.
			const float across = 1.0f - editSmoothstep(width * 0.55f, width, distance);
			const float smoothT = t * t * (3.0f - 2.0f * t);
			const float target = heightA + (heightB - heightA) * smoothT;

			const size_t index = (size_t)z * map.width + x;

			map.heights[index] += (target - map.heights[index]) * across;
			paint[index] = (std::min)(paint[index], -0.65f * across);
		}
	}
}

// ----------------------------------------------------------------------------

bool EditorApp::savePreset(const std::string& name)
{
	CreateDirectoryA(terrainAssetDirectory().c_str(), nullptr);

	std::ofstream file(terrainAssetDirectory() + name + ".terrain", std::ios::trunc);

	if (!file)
		return false;

	file << "# proj001 terrain preset v1\n";
	file << "basis " << (int)noise_.basis << "\n";
	file << "fractal " << (int)noise_.fractal << "\n";
	file << "frequency " << noise_.frequency << "\n";
	file << "octaves " << noise_.octaves << "\n";
	file << "lacunarity " << noise_.lacunarity << "\n";
	file << "gain " << noise_.gain << "\n";
	file << "seed " << noise_.seed << "\n";
	file << "warp " << noise_.warpStrength << " " << noise_.warpFrequency << "\n";
	file << "resolution " << desc_.resolution << "\n";
	file << "worldSize " << desc_.worldSize << "\n";
	file << "heightScale " << desc_.heightScale << "\n";
	file << "textureSize " << desc_.textureSize << "\n";
	file << "rock " << desc_.rockHeight << " " << desc_.rockSlope << "\n";
	file << "snow " << desc_.snowHeight << "\n";
	file << "water " << desc_.waterHeight << " " << waterLevel_ << "\n";
	file << "edge " << desc_.edgeFalloffStart << " "
		<< desc_.edgeDepth << " " << desc_.edgeCoastNoise << "\n";
	file << "lod " << desc_.lodTolerance << "\n";

	return true;
}

bool EditorApp::loadPreset(const std::string& name)
{
	std::ifstream file(terrainAssetDirectory() + name + ".terrain");

	if (!file)
		return false;

	std::string line;

	while (std::getline(file, line))
	{
		if (line.empty() || line[0] == '#')
			continue;

		std::istringstream in(line);
		std::string key;
		in >> key;

		if (key == "basis") { int v = 0; in >> v; noise_.basis = (mv::noise::EBasis)v; }
		else if (key == "fractal") { int v = 0; in >> v; noise_.fractal = (mv::noise::EFractal)v; }
		else if (key == "frequency") in >> noise_.frequency;
		else if (key == "octaves") in >> noise_.octaves;
		else if (key == "lacunarity") in >> noise_.lacunarity;
		else if (key == "gain") in >> noise_.gain;
		else if (key == "seed") in >> noise_.seed;
		else if (key == "warp") in >> noise_.warpStrength >> noise_.warpFrequency;
		else if (key == "resolution") in >> desc_.resolution;
		else if (key == "worldSize") in >> desc_.worldSize;
		else if (key == "heightScale") in >> desc_.heightScale;
		else if (key == "textureSize") in >> desc_.textureSize;
		else if (key == "rock") in >> desc_.rockHeight >> desc_.rockSlope;
		else if (key == "snow") in >> desc_.snowHeight;
		else if (key == "water") in >> desc_.waterHeight >> waterLevel_;
		else if (key == "edge")
			in >> desc_.edgeFalloffStart >> desc_.edgeDepth >> desc_.edgeCoastNoise;
		else if (key == "lod") in >> desc_.lodTolerance;
	}

	regenerate();

	return true;
}

bool EditorApp::saveHeightmap(const std::string& name)
{
	const mv::terrain::Heightmap& map = terrain_.heightmap();

	if (map.heights.empty())
		return false;

	CreateDirectoryA(terrainAssetDirectory().c_str(), nullptr);

	std::ofstream file(terrainAssetDirectory() + name + ".hmap", std::ios::binary | std::ios::trunc);

	if (!file)
		return false;

	std::vector<mv::types::f32>& paint = terrain_.paintChannel();

	bool anyPaint = false;
	for (const mv::types::f32 value : paint)
		anyPaint |= value != 0.0f;

	HeightmapFileHeader header{ { 'H', 'M', 'P', '1' } };
	header.width = map.width;
	header.height = map.height;
	header.hasPaint = anyPaint ? 1u : 0u;
	header.worldSize = desc_.worldSize;
	header.heightScale = desc_.heightScale;
	header.waterHeight = desc_.waterHeight;
	header.waterLevel = waterLevel_;

	file.write((const char*)&header, sizeof(header));
	file.write((const char*)map.heights.data(),
		(std::streamsize)(map.heights.size() * sizeof(mv::types::f32)));

	if (anyPaint)
		file.write((const char*)paint.data(),
			(std::streamsize)(paint.size() * sizeof(mv::types::f32)));

	return (bool)file;
}

bool EditorApp::loadHeightmap(const std::string& name)
{
	std::ifstream file(terrainAssetDirectory() + name + ".hmap", std::ios::binary);

	if (!file)
		return false;

	HeightmapFileHeader header{};
	file.read((char*)&header, sizeof(header));

	if (!file || memcmp(header.magic, "HMP1", 4) != 0 ||
		header.width < 2 || header.height < 2 ||
		header.width > 8192 || header.height > 8192)
		return false;

	mv::terrain::Heightmap& map = terrain_.editableHeightmap();
	map.width = header.width;
	map.height = header.height;
	map.heights.resize((size_t)header.width * header.height);

	file.read((char*)map.heights.data(),
		(std::streamsize)(map.heights.size() * sizeof(mv::types::f32)));

	if (!file)
		return false;

	std::vector<mv::types::f32>& paint = terrain_.paintChannel();

	if (header.hasPaint)
		file.read((char*)paint.data(),
			(std::streamsize)(paint.size() * sizeof(mv::types::f32)));
	else
		std::fill(paint.begin(), paint.end(), 0.0f);

	desc_.worldSize = header.worldSize;
	desc_.heightScale = header.heightScale;
	desc_.waterHeight = header.waterHeight;
	waterLevel_ = header.waterLevel;

	rebuildFromEdit();

	return true;
}

// ----------------------------------------------------------------------------

void EditorApp::drawPanel()
{
	ImGui::SetNextWindowPos({ 10.0f, 10.0f }, ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize({ 420.0f, (float)height_ - 20.0f }, ImGuiCond_FirstUseEver);

	ImGui::Begin("Terrain Editor");

	ImGui::TextDisabled("WASD+QE fly, Shift fast, RMB look");
	ImGui::TextDisabled("LMB brush, Shift+LMB inverse");
	ImGui::TextUnformatted(status_.c_str());
	ImGui::SliderFloat("Fly speed", &cameraSpeed_, 20.0f, 600.0f, "%.0f m/s");

	// --- generation ----------------------------------------------------------

	ImGui::SeparatorText("generation");

	static const char* kBasisNames[] = { "value", "perlin", "simplex", "worley" };
	static const char* kFractalNames[] = { "none", "fbm", "ridged", "billow" };

	int basis = (int)noise_.basis;
	int fractal = (int)noise_.fractal;

	if (ImGui::Combo("Basis", &basis, kBasisNames, 4)) noise_.basis = (mv::noise::EBasis)basis;
	if (ImGui::Combo("Fractal", &fractal, kFractalNames, 4)) noise_.fractal = (mv::noise::EFractal)fractal;

	ImGui::SliderFloat("Frequency", &noise_.frequency, 0.5f, 12.0f);

	int octaves = (int)noise_.octaves;
	if (ImGui::SliderInt("Octaves", &octaves, 1, 10)) noise_.octaves = (mv::types::u32)octaves;

	ImGui::SliderFloat("Lacunarity", &noise_.lacunarity, 1.5f, 3.0f);
	ImGui::SliderFloat("Gain", &noise_.gain, 0.1f, 0.9f);

	int seed = (int)noise_.seed;
	if (ImGui::InputInt("Seed", &seed)) noise_.seed = (mv::types::u32)seed;

	ImGui::SliderFloat("Warp", &noise_.warpStrength, 0.0f, 1.0f);
	ImGui::SliderFloat("Warp freq", &noise_.warpFrequency, 0.5f, 6.0f);

	ImGui::SliderFloat("Height scale", &desc_.heightScale, 50.0f, 600.0f, "%.0f m");
	ImGui::SliderFloat("Rock height", &desc_.rockHeight, 0.0f, 1.0f);
	ImGui::SliderFloat("Rock slope", &desc_.rockSlope, 0.1f, 1.0f);
	ImGui::SliderFloat("Snow height", &desc_.snowHeight, 0.0f, 1.0f);

	if (ImGui::SliderFloat("Water height", &desc_.waterHeight, 0.0f, 200.0f, "%.0f m"))
		waterLevel_ = desc_.waterHeight;

	ImGui::SliderFloat("Edge falloff", &desc_.edgeFalloffStart, 0.30f, 1.0f, "%.2f");
	ImGui::SliderFloat("Edge depth", &desc_.edgeDepth, 0.0f, 0.3f, "%.2f");
	ImGui::SliderFloat("Coast noise", &desc_.edgeCoastNoise, 0.0f, 0.3f, "%.2f");

	{
		int dropletsK = (int)(desc_.erosionDroplets / 1000u);

		if (ImGui::SliderInt("Erosion droplets", &dropletsK, 0, 2000, "%d k"))
			desc_.erosionDroplets = (mv::types::u32)dropletsK * 1000u;
	}

	ImGui::SliderFloat("LOD tolerance", &desc_.lodTolerance, 0.0f, 5.0f, "%.1f m");

	if (ImGui::Button("Regenerate"))
		regenerate();

	ImGui::SameLine();

	if (ImGui::Button("Erode more"))
	{
		terrain_.erode(desc_.erosionDroplets, desc_.erosionSeed + (mv::types::u32)ImGui::GetFrameCount());
		rebuildFromEdit();
	}

	// --- brushes -------------------------------------------------------------

	ImGui::SeparatorText("brushes");

	static const char* kBrushNames[] = {
		"raise / lower", "smooth", "flatten", "crater stamp", "road", "paint rock / sand" };

	ImGui::Combo("Brush", &brush_, kBrushNames, 6);
	ImGui::SliderFloat("Radius", &brushRadius_, 2.0f, 150.0f, "%.0f m",
		ImGuiSliderFlags_Logarithmic);
	ImGui::SliderFloat("Strength", &brushStrength_, 0.05f, 1.0f, "%.2f");

	switch (brush_)
	{
	case 4:
		ImGui::TextDisabled(roadHasStart_
			? "click the far end (Escape cancels)"
			: "click the road's start");
		break;
	case 3:
		ImGui::TextDisabled("LMB crater, Shift+LMB mound");
		break;
	case 5:
		ImGui::TextDisabled("LMB rock, Shift+LMB sand");
		break;
	default:
		ImGui::TextDisabled("LMB apply, Shift+LMB inverse");
		break;
	}

	if (terrain_.lastBuildMilliseconds() > 0.0f)
		ImGui::TextDisabled("rebuild %.0f ms", terrain_.lastBuildMilliseconds());

	// For hand edits that piled land against the border: sink the coast again
	// without touching anything inland of the falloff.
	if (ImGui::Button("Reapply edge falloff"))
	{
		terrain_.applyEdgeFalloff();
		rebuildFromEdit();
	}

	// --- files ---------------------------------------------------------------

	ImGui::SeparatorText("presets (.terrain)");

	ImGui::SetNextItemWidth(180.0f);
	ImGui::InputText("##presetName", presetName_, sizeof(presetName_));
	ImGui::SameLine();

	if (ImGui::SmallButton("save##preset"))
	{
		savePreset(presetName_);
		presetList_ = listTerrainFiles(".terrain");
	}

	ImGui::SameLine();

	if (ImGui::SmallButton("rescan##preset"))
		presetList_ = listTerrainFiles(".terrain");

	for (const std::string& name : presetList_)
	{
		ImGui::PushID(name.c_str());

		if (ImGui::SmallButton("load"))
		{
			loadPreset(name);
			strncpy_s(presetName_, name.c_str(), sizeof(presetName_) - 1);
		}

		ImGui::PopID();
		ImGui::SameLine();
		ImGui::TextUnformatted(name.c_str());
	}

	ImGui::SeparatorText("heightmaps (.hmap)");
	ImGui::TextDisabled("\"default\" is what the game auto-loads");

	ImGui::SetNextItemWidth(180.0f);
	ImGui::InputText("##hmapName", heightmapName_, sizeof(heightmapName_));
	ImGui::SameLine();

	if (ImGui::SmallButton("save##hmap"))
	{
		saveHeightmap(heightmapName_);
		heightmapList_ = listTerrainFiles(".hmap");
	}

	ImGui::SameLine();

	if (ImGui::SmallButton("rescan##hmap"))
		heightmapList_ = listTerrainFiles(".hmap");

	for (const std::string& name : heightmapList_)
	{
		ImGui::PushID(name.c_str());
		ImGui::PushID("hmap");

		if (ImGui::SmallButton("load"))
		{
			loadHeightmap(name);
			strncpy_s(heightmapName_, name.c_str(), sizeof(heightmapName_) - 1);
		}

		ImGui::PopID();
		ImGui::PopID();
		ImGui::SameLine();
		ImGui::TextUnformatted(name.c_str());
	}

	ImGui::End();
}

// ----------------------------------------------------------------------------

void EditorApp::render()
{
	const mv::rhi::FrameContext frame = rhi_->beginFrame();
	const mv::rhi::CommandBufferHandle cmd = frame.cmd;

	rhi_->textureBarrier(cmd, {
		frame.backbuffer, mv::rhi::EResourceState::eUndefined, mv::rhi::EResourceState::eColorAttachment });

	mv::rhi::RenderPassColorTarget color{};
	color.texture = frame.backbuffer;
	color.clear = true;
	color.clearColor[0] = 0.53f;
	color.clearColor[1] = 0.71f;
	color.clearColor[2] = 0.86f;
	color.clearColor[3] = 1.0f;

	mv::rhi::RenderPassDesc pass{};
	pass.colorTargets.push_back(color);
	pass.depthTarget.texture = depthTexture_;
	pass.depthTarget.clear = true;
	pass.depthTarget.clearDepth = 1.0f;

	rhi_->beginRenderPass(cmd, pass);
	rhi_->setViewport(cmd, 0.0f, 0.0f, (mv::types::f32)width_, (mv::types::f32)height_);
	rhi_->setScissor(cmd, 0, 0, width_, height_);

	if (terrainBuilt_ && terrain_.model().vertexBuffer != mv::INVALID_HANDLE)
	{
		const mv::math::Mat4 viewProj = viewProjection();

		TerrainEditorGpuConstants constants{};
		std::memcpy(constants.viewProj, viewProj.m, sizeof(constants.viewProj));
		constants.cameraPosition[0] = cameraPosition_.x;
		constants.cameraPosition[1] = cameraPosition_.y;
		constants.cameraPosition[2] = cameraPosition_.z;
		constants.textureIndex = terrain_.baseColorSlot();

		if (cursorValid_)
		{
			constants.brushRadius = brushRadius_;
			constants.brushCenter[0] = cursor_.x;
			constants.brushCenter[1] = cursor_.y;
			constants.brushCenter[2] = cursor_.z;
		}

		rhi_->bindGraphicsPipeline(cmd, terrainPipeline_);
		rhi_->bindBindGroup(cmd, pipelineLayout_, 0, materialSystem_.bindlessBindGroup());
		rhi_->bindVertexBuffer(cmd, 0, terrain_.model().vertexBuffer, sizeof(mv::asset::ModelVertex), 0);
		rhi_->bindIndexBuffer(cmd, terrain_.model().indexBuffer, mv::rhi::EIndexFormat::eUint32, 0);
		rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);
		rhi_->drawIndexed(cmd, terrain_.model().indexCount, 1, 0, 0, 0);

		// The water reference plane: the same push block, flat colour path, the
		// world-size quad scaled and lifted by folding the placement into the
		// matrix the shader already applies.
		{
			mv::math::Mat4 place = mv::math::Mat4::identity();
			place.m[0] = desc_.worldSize * 1.2f;
			place.m[10] = desc_.worldSize * 1.2f;
			place.m[13] = waterLevel_;

			const mv::math::Mat4 full = place * viewProj;

			TerrainEditorGpuConstants waterConstants = constants;
			std::memcpy(waterConstants.viewProj, full.m, sizeof(waterConstants.viewProj));
			waterConstants.flatColor = 1.0f;
			waterConstants.brushRadius = 0.0f;
			waterConstants.tint[0] = 0.15f;
			waterConstants.tint[1] = 0.42f;
			waterConstants.tint[2] = 0.55f;
			waterConstants.tint[3] = 0.45f;

			rhi_->bindGraphicsPipeline(cmd, waterPipeline_);
			rhi_->bindBindGroup(cmd, pipelineLayout_, 0, materialSystem_.bindlessBindGroup());
			rhi_->bindVertexBuffer(cmd, 0, quadVertexBuffer_, sizeof(mv::asset::ModelVertex), 0);
			rhi_->bindIndexBuffer(cmd, quadIndexBuffer_, mv::rhi::EIndexFormat::eUint32, 0);
			rhi_->pushConstants(cmd, pipelineLayout_, &waterConstants, sizeof(waterConstants), 0);
			rhi_->drawIndexed(cmd, 6, 1, 0, 0, 0);
		}
	}

	imguiRenderer_.render(cmd, frame.currentFrameIndex);

	rhi_->endRenderPass(cmd);

	rhi_->endFrame();
}

void EditorApp::tick()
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

	const float deltaSeconds = ImGui::GetIO().DeltaTime;

	drawPanel();
	updateCamera(deltaSeconds);
	updateBrush(deltaSeconds);

	ImGui::Render();

	render();
}

void EditorApp::run()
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

void EditorApp::deinitialize()
{
	if (rhi_)
		rhi_->waitIdle();

	imguiRenderer_.deinitialize();
	ImGui_ImplWin32_Shutdown();
	ImGui::DestroyContext();

	terrain_.deinitialize();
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
		EditorApp app;

		if (!app.initialize(hInstance, nCmdShow))
			return -1;

		app.run();
		app.deinitialize();
	}
	catch (const std::exception& e)
	{
		MessageBoxA(nullptr, e.what(), "Terrain Editor", MB_OK | MB_ICONERROR);
		return -1;
	}

	return 0;
}
