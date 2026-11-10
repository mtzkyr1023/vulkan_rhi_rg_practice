// Tank editor: load a glTF, paint roles onto its primitives -- hull, turret,
// wheel, track -- place the turret ring and the muzzle, and save the lot as a
// sidecar next to the model. proj001 reads the sidecar at load and skips its
// name-matching heuristics, so any tank model can be wired up by pointing and
// clicking instead of editing engine code.
//
// Deliberately lean: one flat-lit pipeline with a push-constant block, an
// orbit camera, ImGui for the panel, and ray-vs-bounds picking. No scene set,
// no shadows, no material rendering -- roles read as colours.

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "rhi/rhi.h"
#include "asset/gltf_loader.h"
#include "material/material_system.h"
#include "ui/imgui_renderer.h"
#include "util/math.h"
#include "util/belt_path.h"

#include "imgui.h"
#include "backends/imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace
{
	// ------------------------------------------------------------------------
	// Roles and their display colours.

	enum class ERole : int
	{
		eUnassigned = 0,
		eHull,
		eTurret,
		eWheel,
		eTrack,
		eIgnore,
		eLink,
		eSprocket,
		eIdler,
		eBarrel,
		eMantlet,
	};

	const char* const kRoleNames[] = {
		"unassigned", "hull", "turret", "wheel", "track", "ignore", "link",
		"sprocket", "idler", "barrel", "mantlet" };
	constexpr int kRoleCount = 11;

	const float kRoleColors[kRoleCount][3] = {
		{ 0.75f, 0.75f, 0.75f },  // unassigned: neutral
		{ 0.55f, 0.62f, 0.48f },  // hull: field grey-green
		{ 0.95f, 0.65f, 0.25f },  // turret: orange
		{ 0.35f, 0.55f, 0.95f },  // wheel: blue
		{ 0.30f, 0.30f, 0.32f },  // track: near-black
		{ 0.25f, 0.20f, 0.25f },  // ignore: dimmed
		{ 0.20f, 0.85f, 0.75f },  // link: teal, the belt's template mesh
		{ 0.90f, 0.80f, 0.20f },  // sprocket: gold, hull-fixed drive wheel
		{ 0.80f, 0.35f, 0.85f },  // idler: violet, hull-fixed tensioner
		{ 0.95f, 0.30f, 0.25f },  // barrel: red, elevates about the trunnions
		{ 0.55f, 0.90f, 0.30f },  // mantlet: lime, the trunnion housing itself
	};

	// ------------------------------------------------------------------------
	// Import rotation presets: the bake applied before display, saved to the
	// sidecar so the game loads the model into the very space the pivot and
	// the bounds were authored in here.

	struct RotationPreset
	{
		const char* name;
		mv::types::f32 rows[9]; // three row vectors, row-vector convention
	};

	const RotationPreset kRotationPresets[] = {
		{ "identity",              { 1, 0, 0,   0, 1, 0,   0, 0, 1 } },
		{ "(x,y,z)->(-z,y,x)  [tiger]", { 0, 0, 1,   0, 1, 0,  -1, 0, 0 } },
		{ "(x,y,z)->(z,y,-x)",     { 0, 0, -1,  0, 1, 0,   1, 0, 0 } },
		{ "z-up -> y-up",          { 1, 0, 0,   0, 0, -1,  0, 1, 0 } },
	};
	constexpr int kRotationPresetCount = 4;

	// ------------------------------------------------------------------------
	// The sidecar: everything proj001 needs to wire a model into the tank seam.

	struct TankMeta
	{
		mv::types::f32 scale = 1.0f;
		int rotationPreset = 0;

		std::vector<int> roles; // per primitive, ERole as int

		mv::math::Vec3 turretPivot{ 0.0f, 0.0f, 0.0f };
		mv::types::f32 muzzleHeight = 0.7f;
		mv::types::f32 muzzleLength = 4.0f;

		// The gunner's sight: metres above the turret ring the eye sits, how far
		// it hangs forward along the view, and how far to the gunner's right
		// (negative = left). Mirrors the game's defaults.
		mv::types::f32 sightHeight = 0.85f;
		mv::types::f32 sightDistance = 1.2f;
		mv::types::f32 sightSide = 0.0f;

		// Belt tuning; defaults mirror the engine's hand-tuned tiger values.
		mv::types::f32 trackPitch = 0.27f;
		mv::types::f32 beltClearance = 0.05f;
		mv::types::f32 linkFill = 0.84f;
		mv::types::f32 linkThickness = 0.07f;
		mv::types::f32 trackWidth = 0.0f; // 0 = derive from the model
		mv::types::f32 trackColor[3] = { 0.30f, 0.30f, 0.31f };

		// Explicit path control circles; two or more replace the wheel fit.
		std::vector<mv::util::BeltCircle> beltPoints;
	};

	std::string metaPathFor(const std::string& modelPath)
	{
		return modelPath + ".tankmeta";
	}

	bool saveMeta(const std::string& path, const TankMeta& meta)
	{
		std::ofstream file(path, std::ios::trunc);

		if (!file)
			return false;

		file << "# proj001 tank meta v2\n";
		file << "scale " << meta.scale << "\n";

		const RotationPreset& preset = kRotationPresets[meta.rotationPreset];
		file << "rotation";
		for (int i = 0; i < 9; i++)
			file << " " << preset.rows[i];
		file << "\n";

		for (size_t i = 0; i < meta.roles.size(); i++)
			file << "prim " << i << " " << kRoleNames[meta.roles[i]] << "\n";

		file << "turretPivot " << meta.turretPivot.x << " " << meta.turretPivot.y << " " << meta.turretPivot.z << "\n";
		file << "muzzle " << meta.muzzleHeight << " " << meta.muzzleLength << "\n";
		file << "sight " << meta.sightHeight << " " << meta.sightDistance << " " << meta.sightSide << "\n";

		file << "trackPitch " << meta.trackPitch << "\n";
		file << "beltClearance " << meta.beltClearance << "\n";
		file << "linkSize " << meta.linkFill << " " << meta.linkThickness << "\n";
		if (meta.trackWidth > 0.0f)
			file << "trackWidth " << meta.trackWidth << "\n";
		file << "trackColor " << meta.trackColor[0] << " " << meta.trackColor[1] << " " << meta.trackColor[2] << "\n";

		for (const mv::util::BeltCircle& point : meta.beltPoints)
			file << "beltPoint " << point.x << " " << point.y << " " << point.radius << "\n";

		return true;
	}

	bool loadMeta(const std::string& path, TankMeta& meta)
	{
		std::ifstream file(path);

		if (!file)
			return false;

		meta = {};

		std::string line;
		while (std::getline(file, line))
		{
			std::istringstream in(line);
			std::string key;
			in >> key;

			if (key == "scale")
			{
				in >> meta.scale;
			}
			else if (key == "rotation")
			{
				mv::types::f32 rows[9]{};
				for (int i = 0; i < 9; i++)
					in >> rows[i];

				// Match against the presets; an unknown matrix falls back to identity.
				meta.rotationPreset = 0;
				for (int p = 0; p < kRotationPresetCount; p++)
				{
					bool same = true;
					for (int i = 0; i < 9; i++)
						same &= std::abs(rows[i] - kRotationPresets[p].rows[i]) < 1e-3f;
					if (same) { meta.rotationPreset = p; break; }
				}
			}
			else if (key == "prim")
			{
				size_t index = 0;
				std::string role;
				in >> index >> role;

				if (meta.roles.size() <= index)
					meta.roles.resize(index + 1, 0);

				for (int r = 0; r < kRoleCount; r++)
					if (role == kRoleNames[r])
						meta.roles[index] = r;
			}
			else if (key == "turretPivot")
			{
				in >> meta.turretPivot.x >> meta.turretPivot.y >> meta.turretPivot.z;
			}
			else if (key == "muzzle")
			{
				in >> meta.muzzleHeight >> meta.muzzleLength;
			}
			else if (key == "sight")
			{
				// The third value arrived later; a two-value file reads as centred.
				in >> meta.sightHeight >> meta.sightDistance;

				if (!(in >> meta.sightSide))
					meta.sightSide = 0.0f;
			}
			else if (key == "trackPitch")
			{
				in >> meta.trackPitch;
			}
			else if (key == "beltClearance")
			{
				in >> meta.beltClearance;
			}
			else if (key == "linkSize")
			{
				in >> meta.linkFill >> meta.linkThickness;
			}
			else if (key == "trackWidth")
			{
				in >> meta.trackWidth;
			}
			else if (key == "trackColor")
			{
				in >> meta.trackColor[0] >> meta.trackColor[1] >> meta.trackColor[2];
			}
			else if (key == "beltPoint")
			{
				mv::util::BeltCircle circle{};
				in >> circle.x >> circle.y >> circle.radius;

				if (circle.radius > 0.0f)
					meta.beltPoints.push_back(circle);
			}
		}

		return true;
	}

	// ------------------------------------------------------------------------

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

	// Must match EditorConstants in editor_model.hlsl.
	struct EditorGpuConstants
	{
		mv::types::f32 viewProj[16];
		mv::types::f32 tint[4];
		mv::types::f32 lightDirection[4];
	};

	static_assert(sizeof(EditorGpuConstants) == 96, "push block layout drifted");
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
	void loadModel();
	void drawPanel();
	void pickPrimitive();
	void render();

	void createDepth();

	mv::math::Mat4 viewProjection() const;

	// The average wheel-role primitive radius, off their bounds; what the
	// engine's belt fit will use, so the preview agrees with the game.
	mv::types::f32 averageWheelRadius() const;

	// The circles the belt will wrap -- explicit points when given, wheel
	// circles otherwise -- plus the two side z centres.
	std::vector<mv::util::BeltCircle> beltCircles() const;
	void beltSides(mv::types::f32 outZ[2]) const;

private:
	HWND hwnd_ = nullptr;
	mv::types::u32 width_ = 1600;
	mv::types::u32 height_ = 900;
	mv::types::u32 pendingWidth_ = 0;
	mv::types::u32 pendingHeight_ = 0;

	std::shared_ptr<mv::rhi::IRHI> rhi_;

	mv::material::MaterialSystem materialSystem_;
	mv::asset::GltfLoader loader_;
	mv::asset::Model model_;
	bool modelLoaded_ = false;

	mv::ui::ImGuiRenderer imguiRenderer_;

	mv::rhi::TextureHandle depthTexture_ = mv::INVALID_HANDLE;
	mv::rhi::PipelineLayoutHandle pipelineLayout_ = mv::INVALID_HANDLE;
	mv::rhi::PipelineHandle pipeline_ = mv::INVALID_HANDLE;

	// A unit cube for the pivot / muzzle markers, drawn with the same shader.
	mv::rhi::BufferHandle markerVertexBuffer_ = mv::INVALID_HANDLE;
	mv::rhi::BufferHandle markerIndexBuffer_ = mv::INVALID_HANDLE;
	mv::types::u32 markerIndexCount_ = 0;

	// --- editing state --------------------------------------------------------
	char modelPath_[512]{};
	std::string loadedPath_;
	TankMeta meta_;
	int selected_ = -1;
	std::string status_ = "load a model to begin";

	bool showBelt_ = true;

	// --- camera ---------------------------------------------------------------
	mv::types::f32 cameraYaw_ = 0.7f;
	mv::types::f32 cameraPitch_ = 0.35f;
	mv::types::f32 cameraDistance_ = 15.0f;
	mv::math::Vec3 cameraTarget_{ 0.0f, 1.0f, 0.0f };

	mv::types::f32 time_ = 0.0f;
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
	wc.lpszClassName = L"TankEditorWindow";
	RegisterClassExW(&wc);

	RECT rect{ 0, 0, (LONG)width_, (LONG)height_ };
	AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);

	hwnd_ = CreateWindowExW(
		0, wc.lpszClassName, L"Tank Editor", WS_OVERLAPPEDWINDOW,
		CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
		nullptr, nullptr, hInstance, nullptr);

	if (!hwnd_)
		return false;

	ShowWindow(hwnd_, nCmdShow);

	rhi_ = mv::rhi::IRHI::createDx12RHI();
	rhi_->initialize(hwnd_);

	// The loader registers materials and textures here; the editor never draws
	// with them, but the loader will not run without the registry.
	{
		const std::vector<mv::types::u32> vs = readShaderFile("model.vs.cso");
		const std::vector<mv::types::u32> ps = readShaderFile("model.ps.cso");

		if (vs.empty() || ps.empty())
			return false;

		const mv::material::MaterialSystem::ShaderCode vsCode{ vs.data(), (mv::types::u32)(vs.size() * 4) };
		const mv::material::MaterialSystem::ShaderCode psCode{ ps.data(), (mv::types::u32)(ps.size() * 4) };

		// model.ps writes colour and velocity, so its pipelines declare two
		// targets even though the editor never records with them -- one target
		// would leave the second write dangling and the debug layer grumbling.
		if (!materialSystem_.initialize(rhi_, vsCode, psCode,
			{ rhi_->backbufferFormat(), mv::rhi::ETextureFormat::eR16G16_SFLOAT },
			mv::rhi::ETextureFormat::eD32_SFLOAT))
			return false;
	}

	// The editor's own flat-lit pipeline: push constants are its whole world.
	{
		const std::vector<mv::types::u32> vs = readShaderFile("editor_model.vs.cso");
		const std::vector<mv::types::u32> ps = readShaderFile("editor_model.ps.cso");

		if (vs.empty() || ps.empty())
			return false;

		mv::rhi::PipelineLayoutDesc layoutDesc{};
		layoutDesc.pushConstantSize = sizeof(EditorGpuConstants);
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

		desc.depth.depthTestEnable = true;
		desc.depth.depthWriteEnable = true;
		desc.depth.depthCompareOp = mv::rhi::ECompareOp::eLessEqual;

		// Converted models arrive with every winding under the sun.
		desc.rasterizer.cullMode = mv::rhi::ECullMode::eNone;

		desc.colorFormats = { rhi_->backbufferFormat() };
		desc.depthFormat = mv::rhi::ETextureFormat::eD32_SFLOAT;

		pipeline_ = rhi_->createGraphicsPipeline(desc);

		if (pipeline_ == mv::INVALID_HANDLE)
			return false;
	}

	// The marker cube.
	{
		mv::asset::ModelVertex vertices[8]{};
		for (int i = 0; i < 8; i++)
		{
			vertices[i].position[0] = (i & 1) ? 0.5f : -0.5f;
			vertices[i].position[1] = (i & 2) ? 0.5f : -0.5f;
			vertices[i].position[2] = (i & 4) ? 0.5f : -0.5f;
			vertices[i].normal[1] = 1.0f;
		}

		const mv::types::u32 indices[36] = {
			0,1,3, 0,3,2,  4,6,7, 4,7,5,  0,4,5, 0,5,1,
			2,3,7, 2,7,6,  0,2,6, 0,6,4,  1,5,7, 1,7,3 };

		markerIndexCount_ = 36;

		mv::rhi::BufferDesc vertexDesc{};
		vertexDesc.size = sizeof(vertices);
		vertexDesc.usage = mv::rhi::EBufferUsage::eVertex | mv::rhi::EBufferUsage::eTransferDst;
		vertexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;
		markerVertexBuffer_ = rhi_->createBuffer(vertexDesc);
		rhi_->uploadBuffer(markerVertexBuffer_, vertices, sizeof(vertices));

		mv::rhi::BufferDesc indexDesc{};
		indexDesc.size = sizeof(indices);
		indexDesc.usage = mv::rhi::EBufferUsage::eIndex | mv::rhi::EBufferUsage::eTransferDst;
		indexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;
		markerIndexBuffer_ = rhi_->createBuffer(indexDesc);
		rhi_->uploadBuffer(markerIndexBuffer_, indices, sizeof(indices));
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

	// A sensible default: the tiger in the repo's asset tree, two levels above
	// the exe. The path box accepts anything.
	{
		const std::string candidate = exeDirectory() + "..\\..\\assets\\models\\tiger\\tiger.gltf";
		strncpy_s(modelPath_, candidate.c_str(), sizeof(modelPath_) - 1);
	}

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

void EditorApp::loadModel()
{
	// A fresh path brings its sidecar's settings in; reloading the same model
	// keeps whatever is on screen, so scale and rotation can be iterated on
	// without touching the file until Save.
	TankMeta meta = meta_;
	bool hadMeta = false;

	if (loadedPath_ != modelPath_)
		hadMeta = loadMeta(metaPathFor(modelPath_), meta);

	mv::math::Mat4 rotation = mv::math::Mat4::identity();
	const RotationPreset& preset = kRotationPresets[meta.rotationPreset];
	rotation.m[0] = preset.rows[0]; rotation.m[1] = preset.rows[1]; rotation.m[2] = preset.rows[2];
	rotation.m[4] = preset.rows[3]; rotation.m[5] = preset.rows[4]; rotation.m[6] = preset.rows[5];
	rotation.m[8] = preset.rows[6]; rotation.m[9] = preset.rows[7]; rotation.m[10] = preset.rows[8];

	loader_.setLoadScale(meta.scale);
	loader_.setLoadRotation(rotation);

	mv::asset::Model loaded{};

	if (!loader_.load(rhi_, materialSystem_, modelPath_, loaded))
	{
		status_ = std::string("failed to load ") + modelPath_;
		return;
	}

	rhi_->waitIdle();

	model_ = loaded;
	modelLoaded_ = true;
	loadedPath_ = modelPath_;
	selected_ = -1;

	meta_ = meta;
	meta_.roles.resize(model_.primitives.size(), (int)ERole::eUnassigned);

	// Frame it.
	const mv::math::Vec3 center = (model_.boundsMin + model_.boundsMax) * 0.5f;
	const mv::math::Vec3 size = model_.boundsMax - model_.boundsMin;
	cameraTarget_ = center;
	cameraDistance_ = (std::max)(std::sqrt(mv::math::dot(size, size)) * 1.2f, 2.0f);

	std::ostringstream out;
	out << model_.primitives.size() << " primitives, "
		<< (hadMeta ? "meta loaded" : "no meta yet");
	status_ = out.str();
}

mv::types::f32 EditorApp::averageWheelRadius() const
{
	mv::types::f32 sum = 0.0f;
	int count = 0;

	for (int i = 0; i < (int)model_.primitives.size(); i++)
	{
		if (meta_.roles[i] != (int)ERole::eWheel)
			continue;

		sum += (model_.primitives[i].boundsMax.y - model_.primitives[i].boundsMin.y) * 0.5f;
		count++;
	}

	return count > 0 ? (std::max)(sum / (mv::types::f32)count, 0.05f) : 0.4f;
}

std::vector<mv::util::BeltCircle> EditorApp::beltCircles() const
{
	if (meta_.beltPoints.size() >= 2)
		return meta_.beltPoints;

	std::vector<mv::util::BeltCircle> circles;

	// Per family, at the family's own average radius -- the engine does the
	// same, so the preview and the game wrap identically.
	auto radiusOf = [&](ERole role, mv::types::f32 fallback)
	{
		mv::types::f32 sum = 0.0f;
		int count = 0;

		for (int i = 0; i < (int)model_.primitives.size(); i++)
		{
			if (meta_.roles[i] != (int)role)
				continue;

			sum += (model_.primitives[i].boundsMax.y - model_.primitives[i].boundsMin.y) * 0.5f;
			count++;
		}

		return count > 0 ? (std::max)(sum / (mv::types::f32)count, 0.05f) : fallback;
	};

	const mv::types::f32 wheelRadius = averageWheelRadius();

	auto addRole = [&](ERole role, mv::types::f32 radius)
	{
		for (int i = 0; i < (int)model_.primitives.size(); i++)
		{
			if (meta_.roles[i] != (int)role)
				continue;

			const mv::math::Vec3 mid =
				(model_.primitives[i].boundsMin + model_.primitives[i].boundsMax) * 0.5f;

			bool duplicate = false;
			for (const mv::util::BeltCircle& p : circles)
				duplicate |= (std::abs(p.x - mid.x) + std::abs(p.y - mid.y)) < 1e-3f;

			if (!duplicate)
				circles.push_back({ mid.x, mid.y, radius + meta_.beltClearance });
		}
	};

	addRole(ERole::eWheel, wheelRadius);
	addRole(ERole::eSprocket, radiusOf(ERole::eSprocket, wheelRadius));
	addRole(ERole::eIdler, radiusOf(ERole::eIdler, wheelRadius));

	return circles;
}

void EditorApp::beltSides(mv::types::f32 outZ[2]) const
{
	// Wheel z centres by side; a symmetric fallback when nothing is painted.
	mv::types::f32 zMean = 0.0f;
	int count = 0;

	for (int i = 0; i < (int)model_.primitives.size(); i++)
	{
		if (meta_.roles[i] != (int)ERole::eWheel)
			continue;

		zMean += (model_.primitives[i].boundsMin.z + model_.primitives[i].boundsMax.z) * 0.5f;
		count++;
	}

	if (count == 0)
	{
		const mv::types::f32 half = meta_.trackWidth > 0.0f ? meta_.trackWidth : 1.8f;
		outZ[0] = half * 0.5f;
		outZ[1] = -half * 0.5f;
		return;
	}

	zMean /= (mv::types::f32)count;

	mv::types::f32 sum[2] = { 0.0f, 0.0f };
	int sides[2] = { 0, 0 };

	for (int i = 0; i < (int)model_.primitives.size(); i++)
	{
		if (meta_.roles[i] != (int)ERole::eWheel)
			continue;

		const mv::types::f32 z =
			(model_.primitives[i].boundsMin.z + model_.primitives[i].boundsMax.z) * 0.5f;

		const int side = z > zMean ? 0 : 1;
		sum[side] += z;
		sides[side]++;
	}

	outZ[0] = sides[0] > 0 ? sum[0] / (mv::types::f32)sides[0] : 0.9f;
	outZ[1] = sides[1] > 0 ? sum[1] / (mv::types::f32)sides[1] : -0.9f;
}

mv::math::Mat4 EditorApp::viewProjection() const
{
	const mv::types::f32 cp = std::cos(cameraPitch_);

	const mv::math::Vec3 eye{
		cameraTarget_.x + cameraDistance_ * cp * std::sin(cameraYaw_),
		cameraTarget_.y + cameraDistance_ * std::sin(cameraPitch_),
		cameraTarget_.z + cameraDistance_ * cp * std::cos(cameraYaw_) };

	const mv::math::Mat4 view = mv::math::lookAtRH(eye, cameraTarget_, { 0.0f, 1.0f, 0.0f });
	const mv::math::Mat4 proj = mv::math::perspectiveRH(
		1.0472f, (mv::types::f32)width_ / (mv::types::f32)height_, 0.05f, 500.0f);

	return view * proj;
}

void EditorApp::pickPrimitive()
{
	// Camera basis, rebuilt the same way viewProjection builds it.
	const mv::types::f32 cp = std::cos(cameraPitch_);

	const mv::math::Vec3 eye{
		cameraTarget_.x + cameraDistance_ * cp * std::sin(cameraYaw_),
		cameraTarget_.y + cameraDistance_ * std::sin(cameraPitch_),
		cameraTarget_.z + cameraDistance_ * cp * std::cos(cameraYaw_) };

	const mv::math::Vec3 forward = mv::math::normalize(cameraTarget_ - eye);
	const mv::math::Vec3 right = mv::math::normalize(mv::math::cross(forward, { 0.0f, 1.0f, 0.0f }));
	const mv::math::Vec3 up = mv::math::cross(right, forward);

	const ImVec2 mouse = ImGui::GetMousePos();
	const mv::types::f32 ndcX = (mouse.x / (mv::types::f32)width_) * 2.0f - 1.0f;
	const mv::types::f32 ndcY = 1.0f - (mouse.y / (mv::types::f32)height_) * 2.0f;

	const mv::types::f32 tanHalf = std::tan(1.0472f * 0.5f);
	const mv::types::f32 aspect = (mv::types::f32)width_ / (mv::types::f32)height_;

	const mv::math::Vec3 direction = mv::math::normalize(
		forward + right * (ndcX * tanHalf * aspect) + up * (ndcY * tanHalf));

	// Nearest primitive whose bounds the ray enters.
	int best = -1;
	mv::types::f32 bestT = 1e30f;

	for (int i = 0; i < (int)model_.primitives.size(); i++)
	{
		if (meta_.roles[i] == (int)ERole::eIgnore)
			continue;

		const auto& primitive = model_.primitives[i];

		mv::types::f32 tMin = 0.0f;
		mv::types::f32 tMax = 1e30f;
		bool hit = true;

		const mv::types::f32* lo = &primitive.boundsMin.x;
		const mv::types::f32* hi = &primitive.boundsMax.x;
		const mv::types::f32* origin = &eye.x;
		const mv::types::f32* dir = &direction.x;

		for (int axis = 0; axis < 3; axis++)
		{
			if (std::abs(dir[axis]) < 1e-8f)
			{
				if (origin[axis] < lo[axis] || origin[axis] > hi[axis]) { hit = false; break; }
				continue;
			}

			mv::types::f32 t0 = (lo[axis] - origin[axis]) / dir[axis];
			mv::types::f32 t1 = (hi[axis] - origin[axis]) / dir[axis];
			if (t0 > t1) std::swap(t0, t1);

			tMin = (std::max)(tMin, t0);
			tMax = (std::min)(tMax, t1);

			if (tMin > tMax) { hit = false; break; }
		}

		if (hit && tMin < bestT)
		{
			bestT = tMin;
			best = i;
		}
	}

	selected_ = best;
}

void EditorApp::drawPanel()
{
	ImGui::SetNextWindowPos({ 12.0f, 12.0f }, ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize({ 460.0f, (mv::types::f32)height_ - 24.0f }, ImGuiCond_FirstUseEver);
	ImGui::Begin("Tank Meta");

	ImGui::TextWrapped("%s", status_.c_str());
	ImGui::Separator();

	ImGui::InputText("model", modelPath_, sizeof(modelPath_));

	// Import settings live in the meta because the pivot below only means
	// anything in the imported space.
	ImGui::DragFloat("import scale", &meta_.scale, 0.0005f, 0.0001f, 100.0f, "%.4f");

	if (ImGui::BeginCombo("import rotation", kRotationPresets[meta_.rotationPreset].name))
	{
		for (int p = 0; p < kRotationPresetCount; p++)
			if (ImGui::Selectable(kRotationPresets[p].name, p == meta_.rotationPreset))
				meta_.rotationPreset = p;
		ImGui::EndCombo();
	}

	if (ImGui::Button("Load / Reload"))
		loadModel();

	if (!modelLoaded_)
	{
		ImGui::End();
		return;
	}

	ImGui::SameLine();

	if (ImGui::Button("Save meta"))
	{
		status_ = saveMeta(metaPathFor(loadedPath_), meta_)
			? "saved " + metaPathFor(loadedPath_)
			: "SAVE FAILED";
	}

	ImGui::Separator();

	// Assign the selection with one click.
	ImGui::Text("selected: %s",
		selected_ >= 0 ? model_.primitives[selected_].name.c_str() : "(click a part)");

	if (selected_ >= 0)
	{
		for (int r = 1; r < kRoleCount; r++)
		{
			if (r > 1) ImGui::SameLine();
			if (ImGui::SmallButton(kRoleNames[r]))
				meta_.roles[selected_] = r;
		}
	}

	// A starting point for models with talkative node names; everything it
	// gets wrong is one combo away from right.
	if (ImGui::Button("auto-assign by name"))
	{
		for (int i = 0; i < (int)model_.primitives.size(); i++)
		{
			const std::string& name = model_.primitives[i].name;

			int role = (int)ERole::eHull;
			if (name.rfind("Drive_spro", 0) == 0)
				role = (int)ERole::eSprocket;
			else if (name.find("Idler") != std::string::npos)
				role = (int)ERole::eIdler;
			else if (name.rfind("Wheel", 0) == 0)
				role = (int)ERole::eWheel;
			else if (name.rfind("Tracks", 0) == 0)
				role = (int)ERole::eTrack;
			else if (name.find("Mantlet") != std::string::npos || name.find("mantlet") != std::string::npos)
				role = (int)ERole::eMantlet;
			else if (name.find("Barrel") != std::string::npos || name.find("Gun") != std::string::npos ||
				name.find("Cannon") != std::string::npos)
				role = (int)ERole::eBarrel;
			else if (name.find("Turret") != std::string::npos)
				role = (int)ERole::eTurret;

			meta_.roles[i] = role;
		}
	}

	ImGui::Separator();

	// Turret ring and muzzle.
	ImGui::DragFloat3("turret pivot", &meta_.turretPivot.x, 0.01f);

	if (ImGui::Button("pivot from turret prims"))
	{
		mv::math::Vec3 sum{ 0.0f, 0.0f, 0.0f };
		int count = 0;

		for (int i = 0; i < (int)model_.primitives.size(); i++)
		{
			if (meta_.roles[i] != (int)ERole::eTurret)
				continue;

			sum = sum + (model_.primitives[i].boundsMin + model_.primitives[i].boundsMax) * 0.5f;
			count++;
		}

		if (count > 0)
			meta_.turretPivot = sum * (1.0f / (mv::types::f32)count);
	}

	ImGui::DragFloat("muzzle height", &meta_.muzzleHeight, 0.01f);
	ImGui::DragFloat("muzzle length", &meta_.muzzleLength, 0.01f);

	// The gunner's sight: the eye above the turret ring, the cyan marker in
	// the viewport. Distance is how far the camera hangs along the view; side
	// is to the gunner's right (negative = left of the gun).
	ImGui::DragFloat("sight height", &meta_.sightHeight, 0.01f, 0.0f, 5.0f);
	ImGui::DragFloat("sight distance", &meta_.sightDistance, 0.01f, 0.0f, 5.0f);
	ImGui::DragFloat("sight side", &meta_.sightSide, 0.01f, -3.0f, 3.0f);

	ImGui::Separator();

	// --- the belt ------------------------------------------------------------
	if (ImGui::CollapsingHeader("track", ImGuiTreeNodeFlags_DefaultOpen))
	{
		ImGui::Checkbox("belt preview", &showBelt_);

		ImGui::DragFloat("pitch", &meta_.trackPitch, 0.005f, 0.05f, 1.0f, "%.3f m");
		ImGui::DragFloat("clearance", &meta_.beltClearance, 0.005f, -0.2f, 0.5f, "%.3f m");
		ImGui::DragFloat("link fill", &meta_.linkFill, 0.01f, 0.2f, 1.0f);
		ImGui::DragFloat("link thickness", &meta_.linkThickness, 0.005f, 0.01f, 0.5f, "%.3f m");
		ImGui::DragFloat("width (0=auto)", &meta_.trackWidth, 0.01f, 0.0f, 3.0f, "%.2f m");
		ImGui::ColorEdit3("colour", meta_.trackColor);

		// Explicit path control: two or more circles replace the wheel fit,
		// which is how return rollers and odd sprocket radii get in.
		ImGui::Text("belt points (%d)%s",
			(int)meta_.beltPoints.size(),
			meta_.beltPoints.size() < 2 ? "  [wheel fit active]" : "");

		int removeAt = -1;

		for (int i = 0; i < (int)meta_.beltPoints.size(); i++)
		{
			ImGui::PushID(2000 + i);

			ImGui::SetNextItemWidth(240.0f);
			ImGui::DragFloat3("##point", &meta_.beltPoints[i].x, 0.02f, 0.0f, 0.0f, "%.2f");
			ImGui::SameLine();
			if (ImGui::SmallButton("x"))
				removeAt = i;

			ImGui::PopID();
		}

		if (removeAt >= 0)
			meta_.beltPoints.erase(meta_.beltPoints.begin() + removeAt);

		if (ImGui::Button("add point"))
		{
			mv::util::BeltCircle circle{ cameraTarget_.x, cameraTarget_.y, 0.4f };
			if (!meta_.beltPoints.empty())
			{
				circle = meta_.beltPoints.back();
				circle.x += 0.8f;
			}
			meta_.beltPoints.push_back(circle);
		}

		ImGui::SameLine();

		if (ImGui::Button("seed from wheels"))
		{
			// The very circles the automatic fit would use -- wheels, sprockets
			// and idlers at their own radii -- frozen into editable points.
			meta_.beltPoints.clear();
			meta_.beltPoints = beltCircles();
		}

		ImGui::SameLine();

		if (ImGui::Button("clear points"))
			meta_.beltPoints.clear();
	}

	ImGui::Separator();

	// The full primitive table.
	ImGui::Text("primitives (%d)", (int)model_.primitives.size());
	ImGui::BeginChild("prims", { 0.0f, 0.0f }, ImGuiChildFlags_Borders);

	for (int i = 0; i < (int)model_.primitives.size(); i++)
	{
		const auto& primitive = model_.primitives[i];

		ImGui::PushID(i);

		if (ImGui::Selectable("##row", selected_ == i, 0, { 24.0f, 0.0f }))
			selected_ = i;

		ImGui::SameLine();

		const float* color = kRoleColors[meta_.roles[i]];
		ImGui::TextColored({ color[0], color[1], color[2], 1.0f }, "%3d", i);
		ImGui::SameLine(70.0f);

		ImGui::SetNextItemWidth(110.0f);
		ImGui::Combo("##role", &meta_.roles[i], kRoleNames, kRoleCount);
		ImGui::SameLine();

		ImGui::TextUnformatted(primitive.name.empty() ? "(unnamed)" : primitive.name.c_str());

		ImGui::PopID();
	}

	ImGui::EndChild();
	ImGui::End();
}

void EditorApp::render()
{
	const mv::rhi::FrameContext frame = rhi_->beginFrame();
	const mv::rhi::CommandBufferHandle cmd = frame.cmd;

	// Into the attachment state; the matching transition back to present is
	// endFrame's own -- issuing it here as well double-transitions and trips
	// the debug layer.
	rhi_->textureBarrier(cmd, {
		frame.backbuffer, mv::rhi::EResourceState::eUndefined, mv::rhi::EResourceState::eColorAttachment });

	mv::rhi::RenderPassColorTarget color{};
	color.texture = frame.backbuffer;
	color.clear = true;
	color.clearColor[0] = 0.13f;
	color.clearColor[1] = 0.14f;
	color.clearColor[2] = 0.16f;
	color.clearColor[3] = 1.0f;

	mv::rhi::RenderPassDesc pass{};
	pass.colorTargets.push_back(color);
	pass.depthTarget.texture = depthTexture_;
	pass.depthTarget.clear = true;
	pass.depthTarget.clearDepth = 1.0f;

	rhi_->beginRenderPass(cmd, pass);
	rhi_->setViewport(cmd, 0.0f, 0.0f, (mv::types::f32)width_, (mv::types::f32)height_);
	rhi_->setScissor(cmd, 0, 0, width_, height_);

	if (modelLoaded_)
	{
		const mv::math::Mat4 viewProj = viewProjection();

		rhi_->bindGraphicsPipeline(cmd, pipeline_);
		rhi_->bindVertexBuffer(cmd, 0, model_.vertexBuffer, sizeof(mv::asset::ModelVertex), 0);
		rhi_->bindIndexBuffer(cmd, model_.indexBuffer, mv::rhi::EIndexFormat::eUint32, 0);

		EditorGpuConstants constants{};
		std::memcpy(constants.viewProj, viewProj.m, sizeof(constants.viewProj));
		constants.lightDirection[0] = -0.45f;
		constants.lightDirection[1] = -0.75f;
		constants.lightDirection[2] = -0.5f;

		for (int i = 0; i < (int)model_.primitives.size(); i++)
		{
			const auto& primitive = model_.primitives[i];
			const float* base = kRoleColors[meta_.roles[i]];

			// Selection pulses so it can never hide inside its own role colour.
			const mv::types::f32 pulse = (selected_ == i)
				? 0.6f + 0.4f * std::sin(time_ * 8.0f) : 0.0f;

			constants.tint[0] = base[0] + (1.0f - base[0]) * pulse;
			constants.tint[1] = base[1] + (1.0f - base[1]) * pulse;
			constants.tint[2] = base[2] + (1.0f - base[2]) * pulse;
			constants.tint[3] = 1.0f;

			rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);
			rhi_->drawIndexed(cmd, primitive.indexCount, 1, primitive.firstIndex, 0, 0);
		}

		// The pivot and the muzzle as bright marker cubes, premultiplying their
		// placement into the same matrix the shader already applies.
		auto drawMarker = [&](const mv::math::Vec3& at, mv::types::f32 size,
			mv::types::f32 r, mv::types::f32 g, mv::types::f32 b)
		{
			mv::math::Mat4 place = mv::math::Mat4::identity();
			place.m[0] = size; place.m[5] = size; place.m[10] = size;
			place.m[12] = at.x; place.m[13] = at.y; place.m[14] = at.z;

			const mv::math::Mat4 full = place * viewProj;
			std::memcpy(constants.viewProj, full.m, sizeof(constants.viewProj));
			constants.tint[0] = r; constants.tint[1] = g; constants.tint[2] = b;

			rhi_->bindVertexBuffer(cmd, 0, markerVertexBuffer_, sizeof(mv::asset::ModelVertex), 0);
			rhi_->bindIndexBuffer(cmd, markerIndexBuffer_, mv::rhi::EIndexFormat::eUint32, 0);
			rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);
			rhi_->drawIndexed(cmd, markerIndexCount_, 1, 0, 0, 0);
		};

		drawMarker(meta_.turretPivot, 0.25f, 1.0f, 0.2f, 0.9f);

		// The gunner's eye above the ring: what the game's sight camera anchors
		// to (its view offset then hangs off this point). The gun points down
		// -X here, so the gunner's right is -Z.
		drawMarker(
			{ meta_.turretPivot.x,
			  meta_.turretPivot.y + meta_.sightHeight,
			  meta_.turretPivot.z - meta_.sightSide },
			0.16f, 0.25f, 0.9f, 0.95f);

		// The muzzle marker sits where proj001 will spawn shells: forward is
		// the seam's -X, at the meta's height off the pivot's ground line.
		drawMarker(
			{ meta_.turretPivot.x - meta_.muzzleLength, meta_.muzzleHeight, meta_.turretPivot.z },
			0.18f, 1.0f, 0.9f, 0.2f);

		// The belt preview: the very fit the game will build, via the shared
		// utility, drawn as link plates along both sides. What you see here is
		// what buildTrackLinks produces.
		if (showBelt_)
		{
			const mv::util::BeltPath belt = mv::util::buildBeltPath(beltCircles(), 192);

			if (belt.valid())
			{
				mv::types::f32 sideZ[2];
				beltSides(sideZ);

				const mv::types::f32 pitch = (std::max)(meta_.trackPitch, 0.05f);
				const mv::types::u32 count = (std::max)((mv::types::u32)(belt.length / pitch), 8u);
				const mv::types::f32 spacing = belt.length / (mv::types::f32)count;

				const mv::types::f32 halfWidth =
					meta_.trackWidth > 0.0f ? meta_.trackWidth * 0.5f : averageWheelRadius() * 0.55f;

				rhi_->bindVertexBuffer(cmd, 0, markerVertexBuffer_, sizeof(mv::asset::ModelVertex), 0);
				rhi_->bindIndexBuffer(cmd, markerIndexBuffer_, mv::rhi::EIndexFormat::eUint32, 0);

				constants.tint[0] = meta_.trackColor[0];
				constants.tint[1] = meta_.trackColor[1];
				constants.tint[2] = meta_.trackColor[2];

				const mv::types::u32 samples = (mv::types::u32)belt.samples.size();

				for (mv::types::u32 side = 0; side < 2; side++)
				{
					for (mv::types::u32 i = 0; i < count; i++)
					{
						const mv::types::f32 fIndex =
							(mv::types::f32)i * spacing / belt.length * (mv::types::f32)samples;
						const mv::util::BeltSample& s0 = belt.samples[(mv::types::u32)fIndex % samples];

						// Scale, then the tangent yaw about z, then the placement --
						// the marker cube is a unit cube, so the scale carries the
						// plate's dimensions.
						mv::math::Mat4 place = mv::math::Mat4::identity();
						const mv::types::f32 sx = spacing * meta_.linkFill;
						const mv::types::f32 sy = meta_.linkThickness;

						place.m[0] = s0.tx * sx; place.m[1] = s0.ty * sx;
						place.m[4] = -s0.ty * sy; place.m[5] = s0.tx * sy;
						place.m[10] = halfWidth * 2.0f;
						place.m[12] = s0.x;
						place.m[13] = s0.y;
						place.m[14] = sideZ[side];

						const mv::math::Mat4 full = place * viewProj;
						std::memcpy(constants.viewProj, full.m, sizeof(constants.viewProj));

						rhi_->pushConstants(cmd, pipelineLayout_, &constants, sizeof(constants), 0);
						rhi_->drawIndexed(cmd, markerIndexCount_, 1, 0, 0, 0);
					}
				}
			}

			// The control circles, as small markers you can steer numerically.
			for (const mv::util::BeltCircle& point : meta_.beltPoints)
				drawMarker({ point.x, point.y, 0.0f }, 0.12f, 0.95f, 0.3f, 0.35f);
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

	time_ += ImGui::GetIO().DeltaTime;

	drawPanel();

	// Orbit on the right button, zoom on the wheel, pick on the left click --
	// all only where the UI is not.
	ImGuiIO& io = ImGui::GetIO();

	if (!io.WantCaptureMouse)
	{
		if (ImGui::IsMouseDown(ImGuiMouseButton_Right))
		{
			cameraYaw_ -= io.MouseDelta.x * 0.008f;
			cameraPitch_ = std::clamp(cameraPitch_ + io.MouseDelta.y * 0.008f, -1.5f, 1.5f);
		}

		if (io.MouseWheel != 0.0f)
			cameraDistance_ = std::clamp(cameraDistance_ * (1.0f - io.MouseWheel * 0.1f), 0.5f, 500.0f);

		if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && modelLoaded_)
			pickPrimitive();

		// Pan on the middle button.
		if (ImGui::IsMouseDown(ImGuiMouseButton_Middle))
		{
			const mv::types::f32 cp = std::cos(cameraPitch_);
			const mv::math::Vec3 eyeOffset{
				cameraDistance_ * cp * std::sin(cameraYaw_),
				cameraDistance_ * std::sin(cameraPitch_),
				cameraDistance_ * cp * std::cos(cameraYaw_) };

			const mv::math::Vec3 forward = mv::math::normalize(eyeOffset * -1.0f);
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
		MessageBoxA(nullptr, e.what(), "Tank Editor", MB_OK | MB_ICONERROR);
		return -1;
	}

	return 0;
}
