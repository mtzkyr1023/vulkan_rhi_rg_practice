
#include <algorithm>
#include "engine.h"

#include "rg/render_graph.h"

#include "imgui.h"
#include "backends/imgui_impl_win32.h"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <iterator>
#include <vector>
#include <string>

#include "game/sound_synth.h"

namespace
{
	// Order must match the MV_DEBUG_* defines in common.hlsli.
	const char* const kDebugModeNames[] =
	{
		"Shaded",
		"Draw ID",
		"Primitive ID",
		"Material ID",
		"Barycentrics",
		"UV",
		"Normal",
		"Mip level",
		"VT page",
		"VT level",
		"Cascade",
		"GTAO",
		"Bent normal",
		"GI probes",
		"SSGI",
	};

	constexpr int kDebugModeCount = (int)(sizeof(kDebugModeNames) / sizeof(kDebugModeNames[0]));

	// The size of the per-frame scene constant buffer. A static_assert in tick() keeps the
	// struct that goes into it from outgrowing it.
	constexpr mv::types::u64 kSceneConstantsSize = 768;

	// Screen-space motion in UV. Two channels of half float: it needs sign and sub-pixel
	// precision, and never leaves the range of the screen.
	constexpr mv::rhi::ETextureFormat kVelocityFormat = mv::rhi::ETextureFormat::eR16G16_SFLOAT;

	// Must match DrawInfo in vb_shade.hlsl. At file scope because the table is rewritten
	// whenever the active scene changes, not only when it is first built.
	struct DrawInfo
	{
		mv::types::u32 firstIndex;
		mv::types::u32 materialIndex;
		mv::types::u32 pad[2];
	};

	// The per-draw table is allocated once at this many entries and rewritten in place on
	// a scene change, so the descriptor that names it never has to be replaced.
	constexpr mv::types::u32 kMaxDraws = 1024;

	// Shaders are copied next to the executable by the project's post-build step, so
	// resolving against the module path keeps the sample independent of the working
	// directory it happens to be launched from.
	std::string shaderPath(const char* name)
	{
		char modulePath[MAX_PATH]{};
		GetModuleFileNameA(nullptr, modulePath, MAX_PATH);

		std::string path = modulePath;
		const size_t slash = path.find_last_of('\\');
		path = (slash == std::string::npos) ? std::string() : path.substr(0, slash + 1);

		return path + "shaders\\" + name;
	}

	// The toroidal cell-to-slot map the sculpt streaming lives on.
	mv::types::u32 sculptSlotOf(mv::types::s32 cx, mv::types::s32 cz, mv::types::u32 side)
	{
		const auto wrap = [side](mv::types::s32 c)
		{
			return (mv::types::u32)(((c % (mv::types::s32)side) + (mv::types::s32)side) % (mv::types::s32)side);
		};

		return wrap(cz) * side + wrap(cx);
	}

	mv::types::u64 sculptCellKey(mv::types::s32 cx, mv::types::s32 cz)
	{
		return ((mv::types::u64)(mv::types::u32)cx << 32) | (mv::types::u64)(mv::types::u32)cz;
	}

	std::vector<mv::types::u32> readShaderFile(const char* name)
	{
		const std::string path = shaderPath(name);

		std::ifstream file(path, std::ios::binary | std::ios::ate);
		if (!file)
		{
			OutputDebugStringA(("Failed to open shader: " + path + "\n").c_str());
			return {};
		}

		const std::streamsize size = file.tellg();
		file.seekg(0, std::ios::beg);

		// SPIR-V is consumed as 32-bit words, so the storage is sized in words and
		// rounded up; DXIL only cares about the byte count reported alongside it.
		std::vector<mv::types::u32> data((size_t(size) + sizeof(mv::types::u32) - 1) / sizeof(mv::types::u32));
		file.read(reinterpret_cast<char*>(data.data()), size);

		return data;
	}

	// The tank editor's sidecar (tank_editor project): import transform, one
	// role per primitive, the turret ring, the muzzle, and the belt tuning.
	// When it exists next to the model it replaces every name-matching
	// heuristic below.
	struct TankImportMeta
	{
		mv::types::f32 scale = 1.0f;
		mv::math::Mat4 rotation = mv::math::Mat4::identity();

		// 0 unassigned, 1 hull, 2 turret, 3 wheel, 4 track, 5 ignore,
		// 6 link (the belt's instanced mesh) -- the editor's own ordering.
		std::vector<int> roles;

		mv::math::Vec3 turretPivot{ 0.0f, 0.0f, 0.0f };
		mv::types::f32 muzzleHeight = 0.7f;
		mv::types::f32 muzzleLength = 4.0f;
		bool hasPivot = false;

		// The gunner's sight, from the editor; negatives mean "not in the file".
		// The side offset can legitimately be negative (left of the gun), so it
		// rides the height's presence rather than a sentinel of its own.
		mv::types::f32 sightHeight = -1.0f;
		mv::types::f32 sightDistance = -1.0f;
		mv::types::f32 sightSide = 0.0f;

		// Belt tuning; negatives mean "not in the file, keep the default".
		mv::types::f32 trackPitch = -1.0f;
		mv::types::f32 beltClearance = -1.0f;
		mv::types::f32 linkFill = -1.0f;
		mv::types::f32 linkThickness = -1.0f;
		mv::types::f32 trackWidth = -1.0f;
		mv::types::f32 trackColor[3] = { -1.0f, -1.0f, -1.0f };

		// Explicit path control circles; two or more replace the wheel fit.
		std::vector<mv::util::BeltCircle> beltPoints;
	};

	bool loadTankMeta(const std::string& path, TankImportMeta& meta)
	{
		std::ifstream file(path);

		if (!file)
			return false;

		static const char* kRoleNames[] = {
			"unassigned", "hull", "turret", "wheel", "track", "ignore", "link",
			"sprocket", "idler", "barrel", "mantlet" };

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
				mv::types::f32 r[9]{};
				for (int i = 0; i < 9; i++)
					in >> r[i];

				meta.rotation = mv::math::Mat4::identity();
				meta.rotation.m[0] = r[0]; meta.rotation.m[1] = r[1]; meta.rotation.m[2] = r[2];
				meta.rotation.m[4] = r[3]; meta.rotation.m[5] = r[4]; meta.rotation.m[6] = r[5];
				meta.rotation.m[8] = r[6]; meta.rotation.m[9] = r[7]; meta.rotation.m[10] = r[8];
			}
			else if (key == "prim")
			{
				size_t index = 0;
				std::string role;
				in >> index >> role;

				if (meta.roles.size() <= index)
					meta.roles.resize(index + 1, 0);

				for (int r = 0; r < 11; r++)
					if (role == kRoleNames[r])
						meta.roles[index] = r;
			}
			else if (key == "turretPivot")
			{
				in >> meta.turretPivot.x >> meta.turretPivot.y >> meta.turretPivot.z;
				meta.hasPivot = true;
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

	// The fallback tank: built in code, no file anywhere. Every part is its own
	// primitive with a role in the returned meta -- hull, turret, mantlet,
	// barrel, six road wheels a side, sprocket and idler -- so everything the
	// tank seam can animate (traverse, elevation, suspension, the belt fit)
	// works on it, including the gun lay the merged Tiger mesh cannot show.
	// Authored directly in game space: metres, ground at y 0, gun down -X.
	bool buildFallbackTank(
		const std::shared_ptr<mv::rhi::IRHI>& rhi,
		mv::material::MaterialSystem& materials,
		mv::asset::Model& model,
		TankImportMeta& meta)
	{
		using f32 = mv::types::f32;
		using u32 = mv::types::u32;

		std::vector<mv::asset::ModelVertex> vertices;
		std::vector<mv::types::u32> indices;

		model = {};
		meta = {};

		auto pushVertex = [&](f32 x, f32 y, f32 z, f32 nx, f32 ny, f32 nz)
		{
			mv::asset::ModelVertex vertex{};
			vertex.position[0] = x; vertex.position[1] = y; vertex.position[2] = z;
			vertex.normal[0] = nx; vertex.normal[1] = ny; vertex.normal[2] = nz;

			vertices.push_back(vertex);

			return (mv::types::u32)(vertices.size() - 1);
		};

		auto beginPrimitive = [&]() { return (mv::types::u32)indices.size(); };

		auto endPrimitive = [&](
			mv::types::u32 first, const char* name,
			mv::material::MaterialHandle material, int role)
		{
			mv::asset::ModelPrimitive primitive{};
			primitive.firstIndex = first;
			primitive.indexCount = (mv::types::u32)indices.size() - first;
			primitive.material = material;
			primitive.name = name;

			for (mv::types::u32 i = first; i < (mv::types::u32)indices.size(); i++)
			{
				const mv::asset::ModelVertex& vertex = vertices[indices[i]];
				primitive.boundsMin.x = (std::min)(primitive.boundsMin.x, vertex.position[0]);
				primitive.boundsMin.y = (std::min)(primitive.boundsMin.y, vertex.position[1]);
				primitive.boundsMin.z = (std::min)(primitive.boundsMin.z, vertex.position[2]);
				primitive.boundsMax.x = (std::max)(primitive.boundsMax.x, vertex.position[0]);
				primitive.boundsMax.y = (std::max)(primitive.boundsMax.y, vertex.position[1]);
				primitive.boundsMax.z = (std::max)(primitive.boundsMax.z, vertex.position[2]);
			}

			model.primitives.push_back(primitive);
			meta.roles.push_back(role);
		};

		auto appendBox = [&](const mv::math::Vec3& center, const mv::math::Vec3& half)
		{
			// Six faces, four vertices each, normals per face.
			static const f32 kFaces[6][3] = {
				{ 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

			for (const f32* n : kFaces)
			{
				const mv::math::Vec3 normal{ n[0], n[1], n[2] };
				const mv::math::Vec3 tangentU = std::abs(normal.y) > 0.5f
					? mv::math::Vec3{ 1.0f, 0.0f, 0.0f } : mv::math::Vec3{ 0.0f, 1.0f, 0.0f };
				const mv::math::Vec3 tangentV = mv::math::cross(normal, tangentU);

				mv::types::u32 corner[4];

				for (int i = 0; i < 4; i++)
				{
					const f32 u = (i == 1 || i == 2) ? 1.0f : -1.0f;
					const f32 v = (i >= 2) ? 1.0f : -1.0f;

					const mv::math::Vec3 p{
						center.x + normal.x * half.x + (tangentU.x * u * half.x) + (tangentV.x * v * half.x),
						center.y + normal.y * half.y + (tangentU.y * u * half.y) + (tangentV.y * v * half.y),
						center.z + normal.z * half.z + (tangentU.z * u * half.z) + (tangentV.z * v * half.z) };

					corner[i] = pushVertex(p.x, p.y, p.z, normal.x, normal.y, normal.z);
				}

				indices.push_back(corner[0]); indices.push_back(corner[1]); indices.push_back(corner[2]);
				indices.push_back(corner[0]); indices.push_back(corner[2]); indices.push_back(corner[3]);
			}
		};

		// A prism about an axis: the wheels turn about Z, the barrel lies on X.
		auto appendPrism = [&](
			const mv::math::Vec3& center, f32 radius, f32 halfLength,
			mv::types::u32 segments, bool axisX)
		{
			std::vector<mv::types::u32> near_, far_;

			for (mv::types::u32 s = 0; s < segments; s++)
			{
				const f32 a = (f32)s / (f32)segments * 6.2831853f;
				const f32 ca = std::cos(a);
				const f32 sa = std::sin(a);

				// Radial in the plane perpendicular to the axis.
				const mv::math::Vec3 radial = axisX
					? mv::math::Vec3{ 0.0f, ca, sa }
					: mv::math::Vec3{ ca, sa, 0.0f };
				const mv::math::Vec3 axis = axisX
					? mv::math::Vec3{ 1.0f, 0.0f, 0.0f }
					: mv::math::Vec3{ 0.0f, 0.0f, 1.0f };

				near_.push_back(pushVertex(
					center.x + radial.x * radius - axis.x * halfLength,
					center.y + radial.y * radius - axis.y * halfLength,
					center.z + radial.z * radius - axis.z * halfLength,
					radial.x, radial.y, radial.z));
				far_.push_back(pushVertex(
					center.x + radial.x * radius + axis.x * halfLength,
					center.y + radial.y * radius + axis.y * halfLength,
					center.z + radial.z * radius + axis.z * halfLength,
					radial.x, radial.y, radial.z));
			}

			for (mv::types::u32 s = 0; s < segments; s++)
			{
				const mv::types::u32 t = (s + 1) % segments;

				// Counter-clockwise seen from outside, which is the front face
				// here as it is for glTF geometry.
				indices.push_back(near_[s]); indices.push_back(far_[t]); indices.push_back(far_[s]);
				indices.push_back(near_[s]); indices.push_back(near_[t]); indices.push_back(far_[t]);
			}

			// The caps, as fans off duplicated rim vertices with axial normals.
			for (int side = 0; side < 2; side++)
			{
				const f32 direction = side == 0 ? -1.0f : 1.0f;
				const mv::math::Vec3 axis = axisX
					? mv::math::Vec3{ direction, 0.0f, 0.0f }
					: mv::math::Vec3{ 0.0f, 0.0f, direction };

				const mv::types::u32 middle = pushVertex(
					center.x + axis.x * halfLength,
					center.y + axis.y * halfLength,
					center.z + axis.z * halfLength,
					axis.x, axis.y, axis.z);

				std::vector<mv::types::u32> rim;

				for (mv::types::u32 s = 0; s < segments; s++)
				{
					const f32 a = (f32)s / (f32)segments * 6.2831853f;
					const f32 ca = std::cos(a);
					const f32 sa = std::sin(a);

					const mv::math::Vec3 radial = axisX
						? mv::math::Vec3{ 0.0f, ca, sa }
						: mv::math::Vec3{ ca, sa, 0.0f };

					rim.push_back(pushVertex(
						center.x + radial.x * radius + axis.x * halfLength,
						center.y + radial.y * radius + axis.y * halfLength,
						center.z + radial.z * radius + axis.z * halfLength,
						axis.x, axis.y, axis.z));
				}

				for (mv::types::u32 s = 0; s < segments; s++)
				{
					const mv::types::u32 t = (s + 1) % segments;

					if (direction > 0.0f)
					{
						indices.push_back(middle); indices.push_back(rim[s]); indices.push_back(rim[t]);
					}
					else
					{
						indices.push_back(middle); indices.push_back(rim[t]); indices.push_back(rim[s]);
					}
				}
			}
		};

		auto makeMaterial = [&](f32 r, f32 g, f32 b, f32 roughness)
		{
			mv::material::MaterialDesc desc{};
			desc.constants.baseColorFactor[0] = r;
			desc.constants.baseColorFactor[1] = g;
			desc.constants.baseColorFactor[2] = b;
			desc.constants.baseColorFactor[3] = 1.0f;
			desc.constants.metallicFactor = 0.0f;
			desc.constants.roughnessFactor = roughness;

			return materials.createMaterial(desc);
		};

		const mv::material::MaterialHandle steel = makeMaterial(0.42f, 0.45f, 0.38f, 0.85f);
		const mv::material::MaterialHandle gunmetal = makeMaterial(0.27f, 0.28f, 0.30f, 0.6f);
		const mv::material::MaterialHandle rubber = makeMaterial(0.21f, 0.21f, 0.22f, 0.95f);

		// --- the parts, one primitive each ---------------------------------------

		{
			const mv::types::u32 first = beginPrimitive();
			appendBox({ 0.0f, 1.35f, 0.0f }, { 3.25f, 0.55f, 1.72f });
			endPrimitive(first, "Hull", steel, 1);
		}

		{
			const mv::types::u32 first = beginPrimitive();
			appendBox({ -0.15f, 2.25f, 0.0f }, { 1.25f, 0.42f, 1.05f });
			appendBox({ -0.15f, 2.72f, -0.55f }, { 0.28f, 0.10f, 0.28f }); // cupola
			endPrimitive(first, "Turret", steel, 2);
		}

		{
			const mv::types::u32 first = beginPrimitive();
			appendBox({ -1.55f, 2.30f, 0.0f }, { 0.22f, 0.32f, 0.44f });
			endPrimitive(first, "Mantlet", steel, 10);
		}

		{
			const mv::types::u32 first = beginPrimitive();
			appendPrism({ -3.32f, 2.30f, 0.0f }, 0.10f, 1.58f, 10, true);
			appendPrism({ -4.75f, 2.30f, 0.0f }, 0.14f, 0.22f, 10, true); // muzzle brake
			endPrimitive(first, "Barrel", gunmetal, 9);
		}

		for (int side = 0; side < 2; side++)
		{
			const f32 z = side == 0 ? 1.30f : -1.30f;

			for (int w = 0; w < 6; w++)
			{
				const mv::types::u32 first = beginPrimitive();
				appendPrism({ -2.2f + 0.88f * (f32)w, 0.55f, z }, 0.50f, 0.16f, 14, false);

				char name[16];
				snprintf(name, sizeof(name), "Wheel%d_%d", side, w);
				endPrimitive(first, name, rubber, 3);
			}
		}

		for (int side = 0; side < 2; side++)
		{
			const f32 z = side == 0 ? 1.30f : -1.30f;

			{
				const mv::types::u32 first = beginPrimitive();
				appendPrism({ -3.05f, 0.72f, z }, 0.45f, 0.14f, 12, false);
				endPrimitive(first, "Drive_sprocket", steel, 7);
			}

			{
				const mv::types::u32 first = beginPrimitive();
				appendPrism({ 3.05f, 0.70f, z }, 0.40f, 0.14f, 12, false);
				endPrimitive(first, "Idler", steel, 8);
			}
		}

		// --- the buffers and the bounds ------------------------------------------

		model.vertexCount = (mv::types::u32)vertices.size();
		model.indexCount = (mv::types::u32)indices.size();
		model.materialCount = 3;

		model.boundsMin = { 1e30f, 1e30f, 1e30f };
		model.boundsMax = { -1e30f, -1e30f, -1e30f };

		for (const mv::asset::ModelPrimitive& primitive : model.primitives)
		{
			model.boundsMin.x = (std::min)(model.boundsMin.x, primitive.boundsMin.x);
			model.boundsMin.y = (std::min)(model.boundsMin.y, primitive.boundsMin.y);
			model.boundsMin.z = (std::min)(model.boundsMin.z, primitive.boundsMin.z);
			model.boundsMax.x = (std::max)(model.boundsMax.x, primitive.boundsMax.x);
			model.boundsMax.y = (std::max)(model.boundsMax.y, primitive.boundsMax.y);
			model.boundsMax.z = (std::max)(model.boundsMax.z, primitive.boundsMax.z);
		}

		mv::rhi::BufferDesc vertexDesc{};
		vertexDesc.size = (mv::types::u64)vertices.size() * sizeof(mv::asset::ModelVertex);
		vertexDesc.usage = mv::rhi::EBufferUsage::eVertex | mv::rhi::EBufferUsage::eStorage |
			mv::rhi::EBufferUsage::eTransferDst;
		vertexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;

		model.vertexBuffer = rhi->createBuffer(vertexDesc);
		rhi->uploadBuffer(model.vertexBuffer, vertices.data(), vertexDesc.size);

		mv::rhi::BufferDesc indexDesc{};
		indexDesc.size = (mv::types::u64)indices.size() * sizeof(mv::types::u32);
		indexDesc.usage = mv::rhi::EBufferUsage::eIndex | mv::rhi::EBufferUsage::eStorage |
			mv::rhi::EBufferUsage::eTransferDst;
		indexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;

		model.indexBuffer = rhi->createBuffer(indexDesc);
		rhi->uploadBuffer(model.indexBuffer, indices.data(), indexDesc.size);

		// --- the meta the tank seam reads ----------------------------------------

		meta.scale = 1.0f;
		meta.turretPivot = { -0.15f, 2.0f, 0.0f };
		meta.hasPivot = true;

		// Muzzle offsets are against the physics body's centre, which sits at the
		// bounds middle; the barrel runs at y 2.30 in a hull ~2.7 tall.
		meta.muzzleHeight = 0.95f;
		meta.muzzleLength = 5.0f;

		// The optic sits left of the gun, the way a real gunner's does.
		meta.sightHeight = 0.85f;
		meta.sightDistance = 1.2f;
		meta.sightSide = -0.4f;

		meta.trackPitch = 0.26f;
		meta.beltClearance = 0.06f;
		meta.linkFill = 0.80f;
		meta.linkThickness = 0.07f;
		meta.trackWidth = 0.5f;
		meta.trackColor[0] = 0.24f;
		meta.trackColor[1] = 0.24f;
		meta.trackColor[2] = 0.25f;

		return true;
	}
}

namespace
{
	// Defined further down with the heightmap loader; the startup path wants
	// it earlier in the file.
	std::string terrainAssetDirectory();
}

LRESULT CALLBACK WndProc(
    HWND hWnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam);

bool Engine::initialize(HINSTANCE hInstance, int nCmdShow)
{
	if (!initializeWindow(hInstance, nCmdShow))
		return false;

	if (!initializeRHI(hwnd_))
		return false;

	return true;
}

void Engine::deinitialize()
{
	// ImGui and the material system own RHI resources, so they have to release them while
	// the device is still alive.
	if (rhi_) rhi_->waitIdle();
	audio_.deinitialize();
	physics_.deinitialize();
	physicsDebugRenderer_.deinitialize();
	hudRenderer_.deinitialize();
	skinnedPropRenderer_.deinitialize();
	particles_.deinitialize();
	for (auto& chunk : sculptChunks_)
		chunk.deinitialize();
	sculptGpu_.deinitialize();
	deinitializeImGui();
	postStack_.deinitialize();
	clouds_.deinitialize();
	trackMarks_.deinitialize();
	environment_.deinitialize();
	terrain_.deinitialize();
	shadowMap_.deinitialize();
	virtualTextures_.deinitialize();
	materialSystem_.deinitialize();

	deinitializeRHI();
	deinitializeWindow();
}

void Engine::run()
{

    MSG msg{};
    bool quit = false;
    while (!quit)
    {
        // Drain the WHOLE queue before the frame, not one message per frame.
        // A polling mouse posts hundreds of WM_MOUSEMOVE/WM_INPUT a second;
        // at one-per-tick they outrun a 60 fps drain and every click, ImGui
        // widget and even the close button queues up seconds behind them.
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessage(&msg);

            if (msg.message == WM_QUIT)
            {
                quit = true;
                break;
            }
        }

        if (!quit)
        {
            tick();
        }
    }
}

bool Engine::initializeWindow(HINSTANCE hInstance, int nCmdShow)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.hInstance = hInstance;
    wc.lpfnWndProc = WndProc;
    wc.lpszClassName = L"RenderGraphSample";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);

    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"RenderGraph Sample",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        (int)width_,
        (int)height_,
        nullptr,
        nullptr,
        hInstance,
        this);

    if (!hwnd_)
    {
        return false;
    }

    ShowWindow(hwnd_, nCmdShow);
    UpdateWindow(hwnd_);

    // Raw mouse input for the camera: WM_INPUT deltas are device counts,
    // untouched by the pointer-acceleration curve and unbounded by screen
    // edges -- both of which the cursor-position path suffers from.
    {
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01; // generic desktop
        rid.usUsage = 0x02;     // mouse
        rid.hwndTarget = hwnd_;

        RegisterRawInputDevices(&rid, 1, sizeof(rid));
    }

	// The swap chain is sized from the client rect, not the 1280x720 window rect, so the
	// viewport has to follow the same measurement or the triangle is scaled wrong.
	RECT clientRect{};
	GetClientRect(hwnd_, &clientRect);
	width_ = (mv::types::u32)(clientRect.right - clientRect.left);
	height_ = (mv::types::u32)(clientRect.bottom - clientRect.top);

	return true;
}

bool Engine::initializeRHI(void* hwnd)
{
	rhi_ = useVulkan_ ? mv::rhi::IRHI::createVulkanRHI() : mv::rhi::IRHI::createDx12RHI();
	rhi_->initialize(hwnd);

	if (!initializeSceneResources())
		return false;

	if (!initializeImGui())
		return false;

	return true;
}

bool Engine::initializeShadows()
{
	if (!shadowMap_.initialize(rhi_))
		return false;

	// The cascades reach a fraction of the way across the scene. Covering all of Sponza
	// with four cascades would leave the near ones far coarser than they need to be.
	const mv::math::Vec3 extent = scene_->boundsMax - scene_->boundsMin;
	const float radius = std::sqrt(mv::math::dot(extent, extent)) * 0.5f;

	shadowDistance_ = radius * 1.2f;
	shadowMap_.setDistance(shadowDistance_);
	shadowMap_.setLambda(shadowLambda_);

	const std::vector<mv::types::u32> vsCode = readShaderFile(useVulkan_ ? "shadow_depth.vs.spv" : "shadow_depth.vs.cso");
	const std::vector<mv::types::u32> psCode = readShaderFile(useVulkan_ ? "shadow_depth.ps.spv" : "shadow_depth.ps.cso");

	if (vsCode.empty() || psCode.empty())
		return false;

	mv::rhi::ShaderDesc vsDesc{};
	vsDesc.stage = mv::rhi::EShaderType::eVertex;
	vsDesc.bytecode = vsCode.data();
	vsDesc.bytecodeSize = (mv::types::u32)(vsCode.size() * sizeof(mv::types::u32));
	vsDesc.entryPoint = "VSMain";

	mv::rhi::ShaderDesc psDesc{};
	psDesc.stage = mv::rhi::EShaderType::eFragment;
	psDesc.bytecode = psCode.data();
	psDesc.bytecodeSize = (mv::types::u32)(psCode.size() * sizeof(mv::types::u32));
	psDesc.entryPoint = "PSMain";

	mv::rhi::GraphicsPipelineDesc pipelineDesc{};
	pipelineDesc.vs = rhi_->createShader(vsDesc);
	pipelineDesc.ps = rhi_->createShader(psDesc);
	// The same layout the material passes use: the cascade matrices are in set 0 and the
	// alpha mask needs the material buffer and the bindless textures in set 1.
	pipelineDesc.layoutHandle = materialSystem_.pipelineLayout();

	pipelineDesc.vertexLayout.bindings.push_back({ .binding = 0, .stride = sizeof(mv::asset::ModelVertex), .perInstance = false });
	pipelineDesc.vertexLayout.attributes.push_back({
		.location = 0, .semanticName = "POSITION", .semanticIndex = 0,
		.binding = 0, .format = mv::rhi::EVertexFormat::eFloat3, .offset = (mv::types::u32)offsetof(mv::asset::ModelVertex, position) });
	pipelineDesc.vertexLayout.attributes.push_back({
		.location = 1, .semanticName = "NORMAL", .semanticIndex = 0,
		.binding = 0, .format = mv::rhi::EVertexFormat::eFloat3, .offset = (mv::types::u32)offsetof(mv::asset::ModelVertex, normal) });
	pipelineDesc.vertexLayout.attributes.push_back({
		.location = 2, .semanticName = "TEXCOORD", .semanticIndex = 0,
		.binding = 0, .format = mv::rhi::EVertexFormat::eFloat2, .offset = (mv::types::u32)offsetof(mv::asset::ModelVertex, uv) });

	pipelineDesc.depth.depthTestEnable = true;
	pipelineDesc.depth.depthWriteEnable = true;
	pipelineDesc.depth.depthCompareOp = mv::rhi::ECompareOp::eLessEqual;

	// No culling. Front-face culling is the usual trick for hiding acne, but Sponza's
	// foliage and curtains are single-sided geometry that would then cast nothing.
	pipelineDesc.rasterizer.cullMode = mv::rhi::ECullMode::eNone;

	// Slope-scaled bias does most of the work: the error is largest where a surface is
	// nearly edge-on to the light, which is exactly what the slope term measures.
	pipelineDesc.rasterizer.depthBiasConstant = 2.0f;
	pipelineDesc.rasterizer.depthBiasSlope = 3.0f;

	// The cascade depth range hugs each slice sphere; casters between the light
	// and the slice flatten onto the near plane instead of being clipped away.
	pipelineDesc.rasterizer.depthClampEnable = true;

	// Depth only. No colour target at all, which is what makes this cheap.
	pipelineDesc.depthFormat = mv::rhi::ETextureFormat::eD32_SFLOAT;

	shadowPipeline_ = rhi_->createGraphicsPipeline(pipelineDesc);

	return shadowPipeline_ != mv::INVALID_HANDLE;
}

bool Engine::initializeEnvironment()
{
	if (!environment_.initialize(rhi_, environmentBaker_.isReady() ? &environmentBaker_ : nullptr))
		return false;

	const std::vector<mv::types::u32> vsCode = readShaderFile(useVulkan_ ? "skybox.vs.spv" : "skybox.vs.cso");
	const std::vector<mv::types::u32> psCode = readShaderFile(useVulkan_ ? "skybox.ps.spv" : "skybox.ps.cso");

	if (vsCode.empty() || psCode.empty())
		return false;

	mv::rhi::ShaderDesc vsDesc{};
	vsDesc.stage = mv::rhi::EShaderType::eVertex;
	vsDesc.bytecode = vsCode.data();
	vsDesc.bytecodeSize = (mv::types::u32)(vsCode.size() * sizeof(mv::types::u32));
	vsDesc.entryPoint = "VSMain";

	mv::rhi::ShaderDesc psDesc{};
	psDesc.stage = mv::rhi::EShaderType::eFragment;
	psDesc.bytecode = psCode.data();
	psDesc.bytecodeSize = (mv::types::u32)(psCode.size() * sizeof(mv::types::u32));
	psDesc.entryPoint = "PSMain";

	mv::rhi::GraphicsPipelineDesc pipelineDesc{};
	pipelineDesc.vs = rhi_->createShader(vsDesc);
	pipelineDesc.ps = rhi_->createShader(psDesc);
	pipelineDesc.layoutHandle = materialSystem_.pipelineLayout();

	// A fullscreen triangle with no vertex buffer and no depth: it runs first and whatever
	// is drawn afterwards simply covers it.
	pipelineDesc.rasterizer.cullMode = mv::rhi::ECullMode::eNone;
	pipelineDesc.depth.depthTestEnable = false;
	pipelineDesc.depth.depthWriteEnable = false;

	// The scene renders into the post-process chain, not the backbuffer.
	// Two targets: shaded colour and screen-space velocity.
	pipelineDesc.colorFormats.push_back(mv::post::kChainFormat);
	pipelineDesc.colorFormats.push_back(kVelocityFormat);

	skyboxPipeline_ = rhi_->createGraphicsPipeline(pipelineDesc);

	return skyboxPipeline_ != mv::INVALID_HANDLE;
}

void Engine::applyPendingResize()
{
	// Minimising sends a size of zero, which nothing can be built at. The pending size is
	// left in place so the restore is picked up.
	if (pendingWidth_ == 0 || pendingHeight_ == 0)
		return;

	if (pendingWidth_ == width_ && pendingHeight_ == height_)
		return;

	// Everything below replaces resources the GPU may still be reading, and rewrites
	// descriptors that frames in flight may still be pointing at. Nothing here is safe
	// until the device is idle.
	rhi_->waitIdle();

	rhi_->resize(pendingWidth_, pendingHeight_);

	width_ = pendingWidth_;
	height_ = pendingHeight_;

	// The visibility buffer is named by one descriptor in a bind group that also holds the
	// geometry buffers, so the texture is replaced and that one slot re-pointed rather than
	// the whole group rebuilt.
	{
		rhi_->freeImage(visibilityTexture_);

		mv::rhi::TextureDesc visibilityDesc{};
		visibilityDesc.width = width_;
		visibilityDesc.height = height_;
		visibilityDesc.depth = 1;
		visibilityDesc.usage = mv::rhi::ETextureUsage::eColorAttachment | mv::rhi::ETextureUsage::eSampled;
		visibilityDesc.mipLevels = 1;
		visibilityDesc.format = mv::rhi::ETextureFormat::eR32G32_UINT;
		visibilityDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalImage;

		visibilityTexture_ = rhi_->createTexture(visibilityDesc);

		rhi_->updateBindGroupTexture(vbResourceGroup_, 3, 0, visibilityTexture_);
	}

	{
		rhi_->freeImage(velocityTexture_);

		mv::rhi::TextureDesc velocityDesc{};
		velocityDesc.width = width_;
		velocityDesc.height = height_;
		velocityDesc.depth = 1;
		velocityDesc.usage = mv::rhi::ETextureUsage::eColorAttachment | mv::rhi::ETextureUsage::eSampled;
		velocityDesc.mipLevels = 1;
		velocityDesc.format = kVelocityFormat;
		velocityDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalImage;

		velocityTexture_ = rhi_->createTexture(velocityDesc);

		// Before the chain rebuilds, because the temporal pass names it in its bind groups.
		if (taa_)
		{
			taa_->setVelocityTexture(velocityTexture_);
		}
	}

	{
		rhi_->freeImage(sceneDepthTexture_);

		mv::rhi::TextureDesc depthDesc{};
		depthDesc.width = width_;
		depthDesc.height = height_;
		depthDesc.depth = 1;
		depthDesc.usage = mv::rhi::ETextureUsage::eDepthStencilAttachment | mv::rhi::ETextureUsage::eSampled;
		depthDesc.mipLevels = 1;
		depthDesc.format = mv::rhi::ETextureFormat::eD32_SFLOAT;
		depthDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalImage;

		sceneDepthTexture_ = rhi_->createTexture(depthDesc);
	}

	postStack_.resize(width_, height_);
	clouds_.resize(width_, height_);
	water_.resize(width_, height_);

	gtao_.resize(width_, height_);
	ssgi_.resize(width_, height_);

	// The GI targets were just recreated, so the resolve pass's descriptors for
	// them have to follow -- same idle-resize safety as every other re-point here.
	if (vbResourceGroup_ != mv::INVALID_HANDLE && gtao_.aoTexture() != mv::INVALID_HANDLE)
		rhi_->updateBindGroupTexture(vbResourceGroup_, 5, 0, gtao_.aoTexture());

	if (vbResourceGroup_ != mv::INVALID_HANDLE && ssgi_.giTexture() != mv::INVALID_HANDLE)
		rhi_->updateBindGroupTexture(vbResourceGroup_, 6, 0, ssgi_.giTexture());

	// The depth target is a graph transient, so it follows width_ and height_ on its own the
	// next time the graph is built.
}

bool Engine::initializePostProcess()
{
	mv::post::PostProcessStack::Desc desc{};
	desc.width = width_;
	desc.height = height_;
	desc.backbufferFormat = rhi_->backbufferFormat();
	desc.sceneLayout = materialSystem_.sceneLayout();
	desc.bindlessLayout = materialSystem_.bindlessLayout();
	desc.loadShader = [this](const char* name)
	{
		return readShaderFile((std::string(name) + (useVulkan_ ? ".spv" : ".cso")).c_str());
	};

	if (!postStack_.initialize(rhi_, desc))
		return false;

	// Order is the whole point of a chain. Everything before the tone map works on
	// half-float radiance; everything after works on what a display can show.
	{
		auto taa = std::make_unique<mv::post::TemporalAntiAliasing>();
		taa_ = taa.get();
		taa_->setVelocityTexture(velocityTexture_);
		postStack_.add(std::move(taa));
	}

	// Bloom belongs before the tone map, because what it looks for is values above one and
	// the tone map is precisely what removes those.
	postStack_.add(std::make_unique<mv::post::Bloom>());

	postStack_.add(std::make_unique<mv::post::Tonemap>());

	// And these after, because both judge the image the way an eye would: FXAA decides
	// what an edge is from perceived luminance, and a vignette darkens display values.
	postStack_.add(std::make_unique<mv::post::Fxaa>());
	postStack_.add(std::make_unique<mv::post::LensDistortion>());

	{
		// An effect whose shaders failed to load is dropped rather than added, so the count
		// is worth stating: a short chain is the symptom.
		std::string message = "Post process chain:";
		for (const auto& effect : postStack_.effects())
		{
			message += " ";
			message += effect->name();
			message += " ->";
		}
		message += " backbuffer\n";

		OutputDebugStringA(message.c_str());
	}

	return true;
}

bool Engine::initializeImGui()
{
	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGui::StyleColorsDark();

	// No imgui.ini: a stale saved layout would keep sizing windows for whatever the UI
	// looked like on an earlier run.
	ImGui::GetIO().IniFilename = nullptr;

	// Platform/input only. Drawing goes through our own RHI-based renderer so both
	// backends share one rendering path.
	if (!ImGui_ImplWin32_Init(hwnd_))
		return false;

	const std::vector<mv::types::u32> vsCode = readShaderFile(useVulkan_ ? "imgui.vs.spv" : "imgui.vs.cso");
	const std::vector<mv::types::u32> psCode = readShaderFile(useVulkan_ ? "imgui.ps.spv" : "imgui.ps.cso");

	if (vsCode.empty() || psCode.empty())
		return false;

	const mv::ui::ImGuiRenderer::ShaderCode vs{ vsCode.data(), (mv::types::u32)(vsCode.size() * sizeof(mv::types::u32)) };
	const mv::ui::ImGuiRenderer::ShaderCode ps{ psCode.data(), (mv::types::u32)(psCode.size() * sizeof(mv::types::u32)) };

	// The UI is recorded into the same render pass as the model, so it has to declare the
	// same depth format even though it never depth tests.
	// No depth: the UI is drawn in its own pass on the backbuffer, after the post-process
	// chain has finished with it.
	return imguiRenderer_.initialize(rhi_, vs, ps, mv::rhi::ETextureFormat::eUndefined);
}

void Engine::deinitializeImGui()
{
	if (!ImGui::GetCurrentContext())
		return;

	imguiRenderer_.deinitialize();

	ImGui_ImplWin32_Shutdown();
	ImGui::DestroyContext();
}

void Engine::frameModel()
{
	const mv::math::Vec3 center
	{
		(scene_->boundsMin.x + scene_->boundsMax.x) * 0.5f,
		(scene_->boundsMin.y + scene_->boundsMax.y) * 0.5f,
		(scene_->boundsMin.z + scene_->boundsMax.z) * 0.5f,
	};

	const mv::math::Vec3 extent = scene_->boundsMax - scene_->boundsMin;
	const float radius = std::sqrt(mv::math::dot(extent, extent)) * 0.5f;

	// Back off along +Z looking at the centre, and scale the near/far planes and the move
	// speed to the model so this works for anything from a helmet to a cathedral.
	cameraPosition_ = { center.x, center.y, center.z + radius * 0.8f };
	cameraYaw_ = 0.0f;
	cameraPitch_ = 0.0f;

	cameraSpeed_ = radius * 0.4f;
	cameraNear_ = radius * 0.005f;
	cameraFar_ = radius * 10.0f;
}

void Engine::surveyTerrain()
{
	const mv::math::Vec3 extent = scene_->boundsMax - scene_->boundsMin;
	const float radius = std::sqrt(mv::math::dot(extent, extent)) * 0.5f;

	// Outside one corner and well above the peaks, aimed at a point a little above the
	// middle of the map. Framing the bounding sphere the way frameModel does would put the
	// camera so far out that the relief flattens; this keeps it close enough to read.
	const mv::math::Vec3 target{ 0.0f, terrain_.desc().heightScale * 0.35f, 0.0f };

	cameraPosition_ =
	{
		-extent.x * 0.62f,
		terrain_.desc().heightScale * 2.1f,
		-extent.z * 0.62f,
	};

	const mv::math::Vec3 toTarget = target - cameraPosition_;
	const float horizontal = std::sqrt(toTarget.x * toTarget.x + toTarget.z * toTarget.z);

	// Inverting the forward vector the camera builds from these: x is sin(yaw) and z is
	// -cos(yaw), so the yaw that looks along (x, z) is atan2(x, -z).
	cameraYaw_ = std::atan2(toTarget.x, -toTarget.z);
	cameraPitch_ = std::atan2(toTarget.y, horizontal);

	cameraSpeed_ = radius * 0.25f;

	// The far plane has to clear the diagonal from a corner, or the far side of the
	// terrain is clipped away exactly where the view is most worth having. The near plane
	// is scaled with it rather than pinned: a quarter of a metre against a far plane ten
	// kilometres out spends almost the whole depth buffer on the first few metres, and
	// what is left is not enough to keep a distant ridge from fighting itself.
	cameraFar_ = radius * 8.0f;
	cameraNear_ = (std::max)(0.25f, cameraFar_ * 0.0002f);

	// The shadow distance is not touched here: activateScene already scales it to the
	// scene, and a second policy in the survey view is how the two ended up disagreeing --
	// this one asked for six hundred metres and activateScene clamped it back to four
	// hundred, and neither reached the far shore.
}

void Engine::activateScene()
{
	// The buffers about to be unbound are the ones frames in flight are still reading.
	rhi_->waitIdle();

	scene_ = terrainScene_ ? &terrain_.model() : &model_;

	std::vector<DrawInfo> draws;
	draws.reserve(scene_->primitives.size());

	for (const auto& primitive : scene_->primitives)
	{
		draws.push_back({ primitive.firstIndex, primitive.material, { 0, 0 } });
	}

	if (draws.size() > kMaxDraws)
		draws.resize(kMaxDraws);

	rhi_->writeBuffer(drawInfoBuffer_, draws.data(), draws.size() * sizeof(DrawInfo), 0);

	// Bindings 0 and 1 are what the resolve pass refetches vertices and indices through.
	// The visibility buffer holds nothing but ids, so these have to name the same geometry
	// the id pass rasterised or every triangle resolves to the wrong surface.
	rhi_->updateBindGroupBuffer(vbResourceGroup_, 0, scene_->vertexBuffer, 0, sizeof(mv::asset::ModelVertex), scene_->vertexCount);
	rhi_->updateBindGroupBuffer(vbResourceGroup_, 1, scene_->indexBuffer, 0, sizeof(mv::types::u32), scene_->indexCount);

	// Everything derived from the scene's size: the cascade fit, the camera speed and the
	// near and far planes all follow the bounds.
	const mv::math::Vec3 extent = scene_->boundsMax - scene_->boundsMin;
	const float radius = std::sqrt(mv::math::dot(extent, extent)) * 0.5f;

	// 2.4 radii is what it takes to reach the far corner of the map from a camera standing
	// just outside the near one, which is where the survey view puts it. Uncapped: the old
	// 400 m ceiling was tuned for Sponza-sized scenes, and on a two-kilometre terrain it
	// quietly turned the sun shadows off for everything past the camera's feet -- the
	// mountains lit as though nothing ever stood between them and the sun.
	shadowDistance_ = radius * 2.4f;
	shadowMap_.setDistance(shadowDistance_);

	// The history describes a scene that is no longer on screen, and reprojecting into it
	// would smear the old one across the new one for as long as it takes to converge.
	if (taa_ != nullptr)
		taa_->reset();
}

void Engine::rebuildTerrain()
{
	// The terrain's buffers and baked maps are about to be replaced.
	rhi_->waitIdle();

	terrain_.build(terrainNoise_, terrainDesc_);

	uploadGrassHeightField();

	if (terrainScene_)
		activateScene();
}

void Engine::uploadGrassHeightField()
{
	if (!grass_.isReady())
		return;

	const auto& heightmap = terrain_.heightmap();

	if (heightmap.heights.empty() || heightmap.width == 0)
		return;

	const mv::types::u32 resolution = heightmap.width;
	const mv::types::u64 size = (mv::types::u64)resolution * resolution * sizeof(float);

	// Both call sites idle the device to replace the terrain, so replacing this buffer
	// and re-pointing the grass descriptor at it is safe here too.
	if (resolution != grassHeightResolution_)
	{
		if (grassHeightBuffer_ != mv::INVALID_HANDLE)
			rhi_->releaseBuffer(grassHeightBuffer_);

		mv::rhi::BufferDesc desc{};
		desc.size = size;
		desc.usage = mv::rhi::EBufferUsage::eStorage;
		desc.memoryType = mv::rhi::EMemoryType::eHostVisibleBuffer;

		grassHeightBuffer_ = rhi_->createBuffer(desc);
		grassHeightResolution_ = resolution;
	}

	rhi_->writeBuffer(grassHeightBuffer_, heightmap.heights.data(), size, 0);

	grass_.setHeightField(grassHeightBuffer_, resolution, terrainDesc_.worldSize, terrainDesc_.heightScale);

	// The particle bounce reads the same buffer: one heightfield, three consumers.
	particles_.setHeightField(grassHeightBuffer_, resolution, terrainDesc_.worldSize, terrainDesc_.heightScale);

	// And the GI probes march the same heights: one terrain, one buffer, three readers.
	probeGrid_.setHeightField(grassHeightBuffer_, resolution, terrainDesc_.worldSize, terrainDesc_.heightScale);

	// The physics world gets the same heights as a Bullet heightfield body, referencing
	// the heightmap's own storage -- recreated here precisely because a rebuild may have
	// moved that storage.
	if (physics_.isReady())
	{
		physics_.setHeightField(heightmap.heights.data(), resolution, terrainDesc_.worldSize, terrainDesc_.heightScale);

		// The ray-only water plane rides along: rebuilt whenever the terrain is, and
		// again from the water tab when only the level moves.
		physics_.setWaterPlane(waterParams_.level);
	}

	// The gameplay ground reads the same heightmap through its own sampler, so the
	// character walks exactly the surface the mesh shows. The pointer stays valid across
	// rebuilds -- the heightmap is a member of terrain_, only its contents change.
	{
		const mv::terrain::Heightmap* map = &terrain_.heightmap();
		const float worldSize = terrainDesc_.worldSize;
		const float heightScale = terrainDesc_.heightScale;
		const float quads = (float)(resolution > 1 ? resolution - 1 : 1);

		groundField_.set(
			[map, worldSize, heightScale, quads](float x, float z)
			{
				// Triangle-exact, not bilinear: the render mesh interpolates its
				// vertex heights linearly across two triangles per cell, split on
				// the (i+1,j)-(i,j+1) diagonal (see terrain_mesh.hlsl). A bilinear
				// patch agrees with that surface only on the cell edges; mid-cell it
				// bows away by enough to sink a fox's paws. So: the four corner
				// heights through the same sampler the mesh vertices used, then the
				// same plane the rasteriser walks.
				const float gx = std::clamp((x / worldSize + 0.5f) * quads, 0.0f, quads);
				const float gz = std::clamp((z / worldSize + 0.5f) * quads, 0.0f, quads);

				const float cellX = (std::min)(std::floor(gx), quads - 1.0f);
				const float cellZ = (std::min)(std::floor(gz), quads - 1.0f);

				const float fx = gx - cellX;
				const float fz = gz - cellZ;

				const float h00 = map->sample(cellX / quads, cellZ / quads);
				const float h10 = map->sample((cellX + 1.0f) / quads, cellZ / quads);
				const float h01 = map->sample(cellX / quads, (cellZ + 1.0f) / quads);
				const float h11 = map->sample((cellX + 1.0f) / quads, (cellZ + 1.0f) / quads);

				const float h = (fx + fz <= 1.0f)
					? h00 + (h10 - h00) * fx + (h01 - h00) * fz
					: h11 + (h01 - h11) * (1.0f - fx) + (h10 - h11) * (1.0f - fz);

				return h * heightScale;
			},
			worldSize / quads);
	}

	// The ground can be sampled from here on, which is all the scatter waits for.
	scatterDecorations();
}

// The collision, cut to the silhouette: a hull slab from everything below the
// ring, a turret box from the ring back, and a thin bar for the gun. All in
// body-origin space (the model's bounds centre), which is where the draw and
// the physics already agree the middle is.
void Engine::buildTankCollisionParts()
{
	tankCollisionParts_.clear();

	const mv::asset::Model& tank = propAssets_[kPropTank].model;

	if (tank.primitives.empty())
		return;

	const mv::math::Vec3 center = propAssets_[kPropTank].center;

	auto unionInto = [&](const std::vector<mv::types::u32>& list,
		mv::math::Vec3& low, mv::math::Vec3& high)
	{
		for (const mv::types::u32 index : list)
		{
			const auto& primitive = tank.primitives[index];
			low.x = (std::min)(low.x, primitive.boundsMin.x); high.x = (std::max)(high.x, primitive.boundsMax.x);
			low.y = (std::min)(low.y, primitive.boundsMin.y); high.y = (std::max)(high.y, primitive.boundsMax.y);
			low.z = (std::min)(low.z, primitive.boundsMin.z); high.z = (std::max)(high.z, primitive.boundsMax.z);
		}
	};

	// The hull slab: hull, wheels and tracks together.
	{
		mv::math::Vec3 low{ 1e30f, 1e30f, 1e30f };
		mv::math::Vec3 high{ -1e30f, -1e30f, -1e30f };

		unionInto(tankHullPrims_, low, high);
		unionInto(tankWheelPrims_, low, high);
		unionInto(tankSprocketPrims_, low, high);
		unionInto(tankIdlerPrims_, low, high);
		unionInto(tankTrackPrims_, low, high);

		if (low.x < high.x)
		{
			// The slab stops well short of the tracks' bottom: the ground contact
			// belongs to the suspension rays, and an eight-metre box that reaches
			// the dirt grounds itself on every bump of the heightfield and pins
			// the hull. Shells still hit the hull proper; the lost band is track.
			low.y = (std::min)(low.y + 0.45f, high.y - 0.1f);

			mv::game::PhysicsWorld::BoxPart part{};
			part.offset = (low + high) * 0.5f - center;
			part.halfExtents = (high - low) * 0.5f;

			tankCollisionParts_.push_back(part);
		}
	}

	// The turret box from the ring back, and the gun bar in front of it.
	if (!tankTurretPrims_.empty())
	{
		mv::math::Vec3 low{ 1e30f, 1e30f, 1e30f };
		mv::math::Vec3 high{ -1e30f, -1e30f, -1e30f };

		unionInto(tankTurretPrims_, low, high);

		const mv::types::f32 width = high.z - low.z;
		const mv::types::f32 ringFront = tankTurretPivot_.x - width * 0.5f;

		if (high.x - ringFront > 0.2f)
		{
			mv::game::PhysicsWorld::BoxPart turret{};
			turret.offset = {
				(ringFront + high.x) * 0.5f - center.x,
				(low.y + high.y) * 0.5f - center.y,
				tankTurretPivot_.z - center.z };
			turret.halfExtents = { (high.x - ringFront) * 0.5f, (high.y - low.y) * 0.5f, width * 0.5f };

			tankCollisionParts_.push_back(turret);
		}

		const mv::types::f32 gunLength = ringFront - low.x;

		if (gunLength > 0.4f)
		{
			mv::game::PhysicsWorld::BoxPart gun{};
			gun.offset = {
				(low.x + ringFront) * 0.5f - center.x,
				(low.y + high.y) * 0.5f - center.y,
				tankTurretPivot_.z - center.z };
			gun.halfExtents = { gunLength * 0.5f, 0.16f, 0.16f };

			tankCollisionParts_.push_back(gun);
		}
	}
}

// The belt path and the link mesh. The path is the classic pulley belt: the
// convex hull of one side's wheel centres in the x-y profile, offset outward
// by the wheel radius -- arcs around the hull's corners, straights along its
// edges -- resampled uniformly by arc length so a link index maps straight to
// a sample. Both sides share the profile; only z differs.
bool Engine::buildTrackLinks()
{
	tankLinksReady_ = false;

	if (tankWheelCenters_.empty() || tankWheelRadius_ <= 0.0f)
		return false;

	// --- wheels by side ------------------------------------------------------
	mv::types::f32 zMean = 0.0f;
	for (const mv::math::Vec3& center : tankWheelCenters_)
		zMean += center.z;
	zMean /= (mv::types::f32)tankWheelCenters_.size();

	tankSideWheels_[0].clear();
	tankSideWheels_[1].clear();

	mv::types::f32 zSum[2] = { 0.0f, 0.0f };

	for (mv::types::u32 i = 0; i < (mv::types::u32)tankWheelCenters_.size(); i++)
	{
		const mv::types::u32 side = tankWheelCenters_[i].z > zMean ? 0u : 1u;
		tankSideWheels_[side].push_back({ tankWheelCenters_[i].x, i });
		zSum[side] += tankWheelCenters_[i].z;
	}

	if (tankSideWheels_[0].size() < 2 || tankSideWheels_[1].size() < 2)
		return false;

	for (mv::types::u32 s = 0; s < 2; s++)
	{
		tankTrackSideZ_[s] = zSum[s] / (mv::types::f32)tankSideWheels_[s].size();
		std::sort(tankSideWheels_[s].begin(), tankSideWheels_[s].end());
	}

	// The wider side supplies the profile.
	const mv::types::u32 profileSide = tankSideWheels_[0].size() >= tankSideWheels_[1].size() ? 0u : 1u;

	std::vector<mv::math::Vec3> profile;
	mv::types::f32 axleSum = 0.0f;

	for (const auto& [x, wheel] : tankSideWheels_[profileSide])
	{
		const mv::math::Vec3& c = tankWheelCenters_[wheel];
		axleSum += c.y;

		bool duplicate = false;
		for (const mv::math::Vec3& p : profile)
			duplicate |= (std::abs(p.x - c.x) + std::abs(p.y - c.y)) < 1e-3f;

		if (!duplicate)
			profile.push_back({ c.x, c.y, 0.0f });
	}

	tankAxleY_ = axleSum / (mv::types::f32)tankSideWheels_[profileSide].size();

	if (profile.size() < 2)
		return false;

	// --- the belt path -------------------------------------------------------
	// Explicit control circles from the meta when given -- return rollers and
	// odd sprocket radii included -- or the wheel circles at radius+clearance.
	// The shared utility (also used by the editor's live preview) fits the belt.
	std::vector<mv::util::BeltCircle> circles;

	if (tankTrackTuning_.beltPoints.size() >= 2)
	{
		circles = tankTrackTuning_.beltPoints;
	}
	else
	{
		for (const mv::math::Vec3& p : profile)
			circles.push_back({ p.x, p.y, tankWheelRadius_ + tankTrackTuning_.clearance });

		// Sprockets and idlers wrap at their own radii -- a raised drive
		// sprocket is exactly what lifts the belt's end run.
		auto addGroup = [&](const std::vector<mv::math::Vec3>& centers, mv::types::f32 radius)
		{
			for (const mv::math::Vec3& c : centers)
			{
				const mv::types::u32 side = c.z > zMean ? 0u : 1u;

				if (side != profileSide)
					continue;

				bool duplicate = false;
				for (const mv::util::BeltCircle& p : circles)
					duplicate |= (std::abs(p.x - c.x) + std::abs(p.y - c.y)) < 1e-3f;

				if (!duplicate)
					circles.push_back({ c.x, c.y, radius + tankTrackTuning_.clearance });
			}
		};

		addGroup(tankSprocketCenters_, tankSprocketRadius_);
		addGroup(tankIdlerCenters_, tankIdlerRadius_);
	}

	const mv::util::BeltPath belt = mv::util::buildBeltPath(circles, 256);

	if (!belt.valid())
		return false;

	tankTrackPathLength_ = belt.length;
	tankTrackPath_.resize(belt.samples.size());

	for (size_t i = 0; i < belt.samples.size(); i++)
		tankTrackPath_[i] = { belt.samples[i].x, belt.samples[i].y, belt.samples[i].tx, belt.samples[i].ty };

	// --- link count, spacing, half width -------------------------------------
	tankLinkCount_ = (std::max)(
		(mv::types::u32)(tankTrackPathLength_ / (std::max)(tankTrackTuning_.pitch, 0.05f)), 8u);
	tankLinkSpacing_ = tankTrackPathLength_ / (mv::types::f32)tankLinkCount_;

	if (tankTrackTuning_.trackWidth > 0.0f)
	{
		tankTrackHalfWidth_ = tankTrackTuning_.trackWidth * 0.5f;
	}
	else if (!tankTrackPrims_.empty())
	{
		const auto& track = propAssets_[kPropTank].model.primitives[tankTrackPrims_[0]];
		tankTrackHalfWidth_ = (std::max)((track.boundsMax.z - track.boundsMin.z) * 0.5f, 0.1f);
	}
	else
	{
		tankTrackHalfWidth_ = tankWheelRadius_ * 0.55f;
	}

	// The track-mark anchors: one per side, the middle of the bottom run at
	// ground-contact height, in model-local space. The per-frame stamp chains
	// world positions of these into the imprint field's ruts.
	for (mv::types::u32 s = 0; s < 2; s++)
	{
		const mv::types::f32 xFront = tankSideWheels_[s].front().first;
		const mv::types::f32 xRear = tankSideWheels_[s].back().first;

		tankTrackMarkLocal_[s] = {
			(xFront + xRear) * 0.5f,
			tankAxleY_ - tankWheelRadius_,
			tankTrackSideZ_[s] };
	}

	tankTrackMarkValid_ = false;

	// --- the link mesh: a plate and a guide horn, one primitive --------------
	// Local frame: +x along the belt, +y towards the wheels (the CCW loop's
	// interior), +z across the track. The CPU copies feed the parked-belt bake.
	std::vector<mv::asset::ModelVertex> linkVertices;
	std::vector<mv::types::u32> linkIndices;

	{
		std::vector<mv::asset::ModelVertex>& vertices = linkVertices;
		std::vector<mv::types::u32>& indices = linkIndices;

		auto appendBox = [&](const mv::math::Vec3& center, const mv::math::Vec3& half)
		{
			static const mv::types::f32 kFaces[6][3] = {
				{ 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f },
				{ 0.0f, 1.0f, 0.0f }, { 0.0f, -1.0f, 0.0f },
				{ 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -1.0f } };

			for (mv::types::u32 face = 0; face < 6; face++)
			{
				const mv::math::Vec3 normal{ kFaces[face][0], kFaces[face][1], kFaces[face][2] };
				const mv::math::Vec3 tangentU = (normal.x != 0.0f)
					? mv::math::Vec3{ 0.0f, 0.0f, normal.x }
					: mv::math::Vec3{ 1.0f, 0.0f, 0.0f };
				const mv::math::Vec3 tangentV = mv::math::cross(normal, tangentU);

				const mv::types::u32 base = (mv::types::u32)vertices.size();

				for (mv::types::u32 corner = 0; corner < 4; corner++)
				{
					const mv::types::f32 u = (corner & 1u) ? 1.0f : -1.0f;
					const mv::types::f32 v = (corner & 2u) ? 1.0f : -1.0f;

					mv::asset::ModelVertex vertex{};
					vertex.position[0] = center.x + (normal.x + tangentU.x * u + tangentV.x * v) * half.x;
					vertex.position[1] = center.y + (normal.y + tangentU.y * u + tangentV.y * v) * half.y;
					vertex.position[2] = center.z + (normal.z + tangentU.z * u + tangentV.z * v) * half.z;
					vertex.normal[0] = normal.x;
					vertex.normal[1] = normal.y;
					vertex.normal[2] = normal.z;

					vertices.push_back(vertex);
				}

				const mv::types::u32 quad[6] = { 0, 1, 2, 2, 1, 3 };
				for (mv::types::u32 q : quad)
					indices.push_back(base + q);
			}
		};

		mv::material::MaterialHandle linkMaterial = 0;
		bool templated = false;

		// A "link"-role primitive supplies the mesh outright: its triangles are
		// lifted from the retained CPU copies, recentred on its own bounds, and
		// keep their own material. Authoring frame is the same as the plate's:
		// +x along the belt, +y towards the wheels.
		const mv::asset::Model& tankModel = propAssets_[kPropTank].model;

		if (tankLinkTemplatePrim_ >= 0 &&
			tankLinkTemplatePrim_ < (int)tankModel.primitives.size() &&
			!tankModel.cpuVertices.empty() && !tankModel.cpuIndices.empty())
		{
			const auto& source = tankModel.primitives[tankLinkTemplatePrim_];
			const mv::math::Vec3 mid = (source.boundsMin + source.boundsMax) * 0.5f;

			std::unordered_map<mv::types::u32, mv::types::u32> remap;

			for (mv::types::u32 i = 0; i < source.indexCount; i++)
			{
				const mv::types::u32 sourceIndex = tankModel.cpuIndices[source.firstIndex + i];

				auto [it, inserted] = remap.try_emplace(sourceIndex, (mv::types::u32)vertices.size());

				if (inserted)
				{
					mv::asset::ModelVertex vertex = tankModel.cpuVertices[sourceIndex];
					vertex.position[0] -= mid.x;
					vertex.position[1] -= mid.y;
					vertex.position[2] -= mid.z;
					vertices.push_back(vertex);
				}

				indices.push_back(it->second);
			}

			linkMaterial = source.material;
			templated = true;
		}

		if (!templated)
		{
			// The procedural fallback: a plate and a guide horn, sized and
			// coloured by the tuning. A visible gap between plates is what
			// makes the circulation readable.
			appendBox({ 0.0f, 0.0f, 0.0f },
				{ tankLinkSpacing_ * tankTrackTuning_.linkFill * 0.5f,
				  tankTrackTuning_.linkThickness * 0.5f,
				  tankTrackHalfWidth_ });
			appendBox({ 0.0f, tankTrackTuning_.linkThickness * 0.5f + 0.04f, 0.0f },
				{ 0.045f, 0.045f, 0.05f });

			mv::material::MaterialDesc desc{};
			desc.constants.baseColorFactor[0] = tankTrackTuning_.color[0];
			desc.constants.baseColorFactor[1] = tankTrackTuning_.color[1];
			desc.constants.baseColorFactor[2] = tankTrackTuning_.color[2];
			desc.constants.baseColorFactor[3] = 1.0f;
			desc.constants.metallicFactor = 0.0f;
			desc.constants.roughnessFactor = 0.9f;

			linkMaterial = materialSystem_.createMaterial(desc);
		}

		mv::asset::ModelPrimitive primitive{};
		primitive.firstIndex = 0;
		primitive.indexCount = (mv::types::u32)indices.size();
		primitive.material = linkMaterial;

		tankLinkModel_ = {};
		tankLinkModel_.primitives.push_back(primitive);
		tankLinkModel_.vertexCount = (mv::types::u32)vertices.size();
		tankLinkModel_.indexCount = (mv::types::u32)indices.size();

		mv::rhi::BufferDesc vertexDesc{};
		vertexDesc.size = (mv::types::u64)vertices.size() * sizeof(mv::asset::ModelVertex);
		vertexDesc.usage = mv::rhi::EBufferUsage::eVertex | mv::rhi::EBufferUsage::eStorage |
			mv::rhi::EBufferUsage::eTransferDst;
		vertexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;

		tankLinkModel_.vertexBuffer = rhi_->createBuffer(vertexDesc);
		rhi_->uploadBuffer(tankLinkModel_.vertexBuffer, vertices.data(), vertexDesc.size);

		mv::rhi::BufferDesc indexDesc{};
		indexDesc.size = (mv::types::u64)indices.size() * sizeof(mv::types::u32);
		indexDesc.usage = mv::rhi::EBufferUsage::eIndex | mv::rhi::EBufferUsage::eStorage |
			mv::rhi::EBufferUsage::eTransferDst;
		indexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;

		tankLinkModel_.indexBuffer = rhi_->createBuffer(indexDesc);
		rhi_->uploadBuffer(tankLinkModel_.indexBuffer, indices.data(), indexDesc.size);
	}

	// --- everything that is not a track, for the split draw ------------------
	// Composed from the role lists rather than "all but tracks", so a primitive
	// the meta marked ignore stays out of the parked draw as well.
	tankNonTrackPrims_.clear();
	tankNonTrackPrims_.insert(tankNonTrackPrims_.end(), tankHullPrims_.begin(), tankHullPrims_.end());
	tankNonTrackPrims_.insert(tankNonTrackPrims_.end(), tankTurretPrims_.begin(), tankTurretPrims_.end());
	tankNonTrackPrims_.insert(tankNonTrackPrims_.end(), tankWheelPrims_.begin(), tankWheelPrims_.end());
	tankNonTrackPrims_.insert(tankNonTrackPrims_.end(), tankSprocketPrims_.begin(), tankSprocketPrims_.end());
	tankNonTrackPrims_.insert(tankNonTrackPrims_.end(), tankIdlerPrims_.begin(), tankIdlerPrims_.end());
	tankNonTrackPrims_.insert(tankNonTrackPrims_.end(), tankBarrelPrims_.begin(), tankBarrelPrims_.end());
	tankNonTrackPrims_.insert(tankNonTrackPrims_.end(), tankMantletPrims_.begin(), tankMantletPrims_.end());

	// --- the parked pose -----------------------------------------------------
	tankLinkStatic_.clear();
	tankLinkStatic_.reserve(tankLinkCount_ * 2);

	for (mv::types::u32 side = 0; side < 2; side++)
		for (mv::types::u32 i = 0; i < tankLinkCount_; i++)
			tankLinkStatic_.push_back(trackLinkLocal((mv::types::f32)i * tankLinkSpacing_, side, false));

	// The same pose baked into one mesh: a parked belt never moves, so its
	// hundred links collapse into a single draw.
	{
		std::vector<mv::asset::ModelVertex> vertices;
		std::vector<mv::types::u32> indices;
		vertices.reserve(linkVertices.size() * tankLinkStatic_.size());

		for (const mv::math::Mat4& local : tankLinkStatic_)
		{
			const mv::types::u32 base = (mv::types::u32)vertices.size();

			for (const mv::asset::ModelVertex& in : linkVertices)
			{
				mv::asset::ModelVertex out = in;

				const mv::math::Vec3 p = mv::math::transformPoint(
					local, { in.position[0], in.position[1], in.position[2] });
				out.position[0] = p.x;
				out.position[1] = p.y;
				out.position[2] = p.z;

				// Rotation only for the normal; the local carries no scale.
				out.normal[0] = in.normal[0] * local.m[0] + in.normal[1] * local.m[4] + in.normal[2] * local.m[8];
				out.normal[1] = in.normal[0] * local.m[1] + in.normal[1] * local.m[5] + in.normal[2] * local.m[9];
				out.normal[2] = in.normal[0] * local.m[2] + in.normal[1] * local.m[6] + in.normal[2] * local.m[10];

				vertices.push_back(out);
			}

			for (const mv::types::u32 index : linkIndices)
				indices.push_back(base + index);
		}

		mv::asset::ModelPrimitive primitive{};
		primitive.firstIndex = 0;
		primitive.indexCount = (mv::types::u32)indices.size();
		primitive.material = tankLinkModel_.primitives[0].material;

		tankBeltModel_ = {};
		tankBeltModel_.primitives.push_back(primitive);
		tankBeltModel_.vertexCount = (mv::types::u32)vertices.size();
		tankBeltModel_.indexCount = (mv::types::u32)indices.size();

		mv::rhi::BufferDesc vertexDesc{};
		vertexDesc.size = (mv::types::u64)vertices.size() * sizeof(mv::asset::ModelVertex);
		vertexDesc.usage = mv::rhi::EBufferUsage::eVertex | mv::rhi::EBufferUsage::eStorage |
			mv::rhi::EBufferUsage::eTransferDst;
		vertexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;

		tankBeltModel_.vertexBuffer = rhi_->createBuffer(vertexDesc);
		rhi_->uploadBuffer(tankBeltModel_.vertexBuffer, vertices.data(), vertexDesc.size);

		mv::rhi::BufferDesc indexDesc{};
		indexDesc.size = (mv::types::u64)indices.size() * sizeof(mv::types::u32);
		indexDesc.usage = mv::rhi::EBufferUsage::eIndex | mv::rhi::EBufferUsage::eStorage |
			mv::rhi::EBufferUsage::eTransferDst;
		indexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;

		tankBeltModel_.indexBuffer = rhi_->createBuffer(indexDesc);
		rhi_->uploadBuffer(tankBeltModel_.indexBuffer, indices.data(), indexDesc.size);
	}

	tankLinksReady_ = true;

	char message[128];
	sprintf_s(message, "Track links: %u per side, %.1f m belt, %.2f m pitch\n",
		tankLinkCount_, tankTrackPathLength_, tankLinkSpacing_);
	OutputDebugStringA(message);

	return true;
}

mv::math::Mat4 Engine::trackLinkLocal(mv::types::f32 s, mv::types::u32 side, bool sag) const
{
	// Wrap the belt distance and pick the two samples around it.
	s = std::fmod(s, tankTrackPathLength_);
	if (s < 0.0f)
		s += tankTrackPathLength_;

	const mv::types::f32 fIndex = s / tankTrackPathLength_ * (mv::types::f32)tankTrackPath_.size();
	const mv::types::u32 i0 = (mv::types::u32)fIndex % (mv::types::u32)tankTrackPath_.size();
	const mv::types::u32 i1 = (i0 + 1) % (mv::types::u32)tankTrackPath_.size();
	const mv::types::f32 t = fIndex - std::floor(fIndex);

	const TrackPathPoint& p0 = tankTrackPath_[i0];
	const TrackPathPoint& p1 = tankTrackPath_[i1];

	const mv::types::f32 px = p0.x + (p1.x - p0.x) * t;
	mv::types::f32 py = p0.y + (p1.y - p0.y) * t;

	mv::types::f32 tx = p0.tx + (p1.tx - p0.tx) * t;
	mv::types::f32 ty = p0.ty + (p1.ty - p0.ty) * t;
	const mv::types::f32 tLen = (std::max)(std::sqrt(tx * tx + ty * ty), 1e-6f);
	tx /= tLen;
	ty /= tLen;

	// The bottom run follows the nearest road wheel's suspension travel,
	// fading out towards the axle line. Model-vertical is close enough to
	// world-vertical for a hull the vehicle keeps roughly level.
	if (sag && !tankSideWheels_[side].empty() && !tankWheelOffsets_.empty())
	{
		const mv::types::f32 weight =
			std::clamp((tankAxleY_ - py) / (std::max)(tankWheelRadius_, 0.01f), 0.0f, 1.0f);

		if (weight > 0.0f)
		{
			mv::types::f32 bestDistance = 1e30f;
			mv::types::u32 bestWheel = tankSideWheels_[side][0].second;

			for (const auto& [x, wheel] : tankSideWheels_[side])
			{
				const mv::types::f32 distance = std::abs(x - px);
				if (distance < bestDistance)
				{
					bestDistance = distance;
					bestWheel = wheel;
				}
			}

			if (bestWheel < (mv::types::u32)tankWheelOffsets_.size())
				py += tankWheelOffsets_[bestWheel] * weight;
		}
	}

	// Rotation about z taking +x to the tangent, row-vector convention, then
	// the sample's position with the side's own z.
	mv::math::Mat4 local = mv::math::Mat4::identity();
	local.m[0] = tx;  local.m[1] = ty;
	local.m[4] = -ty; local.m[5] = tx;
	local.m[12] = px;
	local.m[13] = py;
	local.m[14] = tankTrackSideZ_[side];

	return local;
}

void Engine::updateDrivenTrackLinks()
{
	if (!tankLinksReady_)
		return;

	tankLinkDriven_.resize((size_t)tankLinkCount_ * 2);

	size_t out = 0;

	for (mv::types::u32 side = 0; side < 2; side++)
		for (mv::types::u32 i = 0; i < tankLinkCount_; i++)
			tankLinkDriven_[out++] = trackLinkLocal(
				(mv::types::f32)i * tankLinkSpacing_ + tankTrackDistance_, side, true);
}

// The placeholder tank: five cuboids in two flat green materials, filling the
// same asset seam a bespoke model will -- model, hull/turret primitive split,
// turret ring pivot, muzzle offsets, half extents. Forward is -X, matching the
// drive code's convention (and the retired glTF's).
bool Engine::buildBoxTank()
{
	std::vector<mv::asset::ModelVertex> vertices;
	std::vector<mv::types::u32> indices;

	mv::asset::Model& model = propAssets_[kPropTank].model;

	// One axis-aligned cuboid, 24 vertices for per-face normals, zero uvs.
	auto appendBox = [&](const mv::math::Vec3& center, const mv::math::Vec3& half,
		mv::math::Vec3& primMin, mv::math::Vec3& primMax)
	{
		static const mv::types::f32 kFaces[6][3] = {
			{ 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f },
			{ 0.0f, 1.0f, 0.0f }, { 0.0f, -1.0f, 0.0f },
			{ 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -1.0f } };

		for (mv::types::u32 face = 0; face < 6; face++)
		{
			const mv::math::Vec3 normal{ kFaces[face][0], kFaces[face][1], kFaces[face][2] };

			// Two tangents spanning the face, from the normal's odd one out.
			const mv::math::Vec3 tangentU = (normal.x != 0.0f)
				? mv::math::Vec3{ 0.0f, 0.0f, normal.x }
				: mv::math::Vec3{ 1.0f, 0.0f, 0.0f };
			const mv::math::Vec3 tangentV = mv::math::cross(normal, tangentU);

			const mv::types::u32 base = (mv::types::u32)vertices.size();

			for (mv::types::u32 corner = 0; corner < 4; corner++)
			{
				const mv::types::f32 u = (corner & 1u) ? 1.0f : -1.0f;
				const mv::types::f32 v = (corner & 2u) ? 1.0f : -1.0f;

				const mv::math::Vec3 position{
					center.x + (normal.x + tangentU.x * u + tangentV.x * v) * half.x,
					center.y + (normal.y + tangentU.y * u + tangentV.y * v) * half.y,
					center.z + (normal.z + tangentU.z * u + tangentV.z * v) * half.z };

				mv::asset::ModelVertex vertex{};
				vertex.position[0] = position.x;
				vertex.position[1] = position.y;
				vertex.position[2] = position.z;
				vertex.normal[0] = normal.x;
				vertex.normal[1] = normal.y;
				vertex.normal[2] = normal.z;

				vertices.push_back(vertex);

				primMin.x = (std::min)(primMin.x, position.x); primMax.x = (std::max)(primMax.x, position.x);
				primMin.y = (std::min)(primMin.y, position.y); primMax.y = (std::max)(primMax.y, position.y);
				primMin.z = (std::min)(primMin.z, position.z); primMax.z = (std::max)(primMax.z, position.z);
			}

			// Winding both ways would be invisible with culling off, but keep it honest.
			const mv::types::u32 quad[6] = { 0, 1, 2, 2, 1, 3 };

			for (mv::types::u32 i : quad)
				indices.push_back(base + i);
		}
	};

	auto makeMaterial = [&](mv::types::f32 r, mv::types::f32 g, mv::types::f32 b)
	{
		mv::material::MaterialDesc desc{};
		desc.constants.baseColorFactor[0] = r;
		desc.constants.baseColorFactor[1] = g;
		desc.constants.baseColorFactor[2] = b;
		desc.constants.baseColorFactor[3] = 1.0f;
		desc.constants.metallicFactor = 0.0f;
		desc.constants.roughnessFactor = 0.85f;

		return materialSystem_.createMaterial(desc);
	};

	auto beginPrimitive = [&](mv::material::MaterialHandle material)
	{
		mv::asset::ModelPrimitive primitive{};
		primitive.firstIndex = (mv::types::u32)indices.size();
		primitive.material = material;

		return primitive;
	};

	auto endPrimitive = [&](mv::asset::ModelPrimitive& primitive)
	{
		primitive.indexCount = (mv::types::u32)indices.size() - primitive.firstIndex;
		model.primitives.push_back(primitive);
	};

	// A flat-shaded n-gon prism with its axis along Z: a road wheel.
	auto appendWheel = [&](const mv::math::Vec3& center, mv::types::f32 radius, mv::types::f32 halfWidth,
		mv::math::Vec3& primMin, mv::math::Vec3& primMax)
	{
		constexpr mv::types::u32 kSegments = 10;

		auto rim = [&](mv::types::u32 seg)
		{
			const mv::types::f32 angle = (mv::types::f32)seg / kSegments * 6.2831853f;
			return mv::math::Vec3{ std::cos(angle) * radius, std::sin(angle) * radius, 0.0f };
		};

		auto push = [&](const mv::math::Vec3& offset, const mv::math::Vec3& normal)
		{
			mv::asset::ModelVertex vertex{};
			vertex.position[0] = center.x + offset.x;
			vertex.position[1] = center.y + offset.y;
			vertex.position[2] = center.z + offset.z;
			vertex.normal[0] = normal.x;
			vertex.normal[1] = normal.y;
			vertex.normal[2] = normal.z;

			vertices.push_back(vertex);

			primMin.x = (std::min)(primMin.x, vertex.position[0]); primMax.x = (std::max)(primMax.x, vertex.position[0]);
			primMin.y = (std::min)(primMin.y, vertex.position[1]); primMax.y = (std::max)(primMax.y, vertex.position[1]);
			primMin.z = (std::min)(primMin.z, vertex.position[2]); primMax.z = (std::max)(primMax.z, vertex.position[2]);
		};

		for (mv::types::u32 seg = 0; seg < kSegments; seg++)
		{
			const mv::math::Vec3 a = rim(seg);
			const mv::math::Vec3 b = rim(seg + 1);

			// Flat side face.
			const mv::math::Vec3 faceNormal = mv::math::normalize((a + b) * 0.5f);

			const mv::types::u32 base = (mv::types::u32)vertices.size();
			push({ a.x, a.y, -halfWidth }, faceNormal);
			push({ b.x, b.y, -halfWidth }, faceNormal);
			push({ a.x, a.y, halfWidth }, faceNormal);
			push({ b.x, b.y, halfWidth }, faceNormal);

			const mv::types::u32 quad[6] = { 0, 1, 2, 2, 1, 3 };
			for (mv::types::u32 i : quad)
				indices.push_back(base + i);

			// The two caps, one fan triangle per segment each.
			const mv::types::u32 capBase = (mv::types::u32)vertices.size();
			push({ 0.0f, 0.0f, halfWidth }, { 0.0f, 0.0f, 1.0f });
			push({ a.x, a.y, halfWidth }, { 0.0f, 0.0f, 1.0f });
			push({ b.x, b.y, halfWidth }, { 0.0f, 0.0f, 1.0f });
			push({ 0.0f, 0.0f, -halfWidth }, { 0.0f, 0.0f, -1.0f });
			push({ a.x, a.y, -halfWidth }, { 0.0f, 0.0f, -1.0f });
			push({ b.x, b.y, -halfWidth }, { 0.0f, 0.0f, -1.0f });

			indices.push_back(capBase + 0); indices.push_back(capBase + 1); indices.push_back(capBase + 2);
			indices.push_back(capBase + 3); indices.push_back(capBase + 5); indices.push_back(capBase + 4);
		}
	};

	// Primitive 0: the hull. Forward is -X.
	{
		mv::asset::ModelPrimitive hull = beginPrimitive(makeMaterial(0.16f, 0.20f, 0.13f));

		appendBox({ 0.0f, 1.35f, 0.0f }, { 3.0f, 0.45f, 1.05f }, hull.boundsMin, hull.boundsMax);

		endPrimitive(hull);
	}

	// Primitive 1: turret and gun, the part that traverses.
	{
		mv::asset::ModelPrimitive turret = beginPrimitive(makeMaterial(0.20f, 0.25f, 0.16f));

		appendBox({ 0.35f, 2.15f, 0.0f }, { 1.25f, 0.45f, 1.00f }, turret.boundsMin, turret.boundsMax);
		appendBox({ -2.30f, 2.15f, 0.0f }, { 1.65f, 0.14f, 0.14f }, turret.boundsMin, turret.boundsMax);

		endPrimitive(turret);
	}

	// Primitive 2: the track runs -- the loop's top and bottom straights on each
	// side, dark, with the wheels showing between them.
	{
		mv::asset::ModelPrimitive tracks = beginPrimitive(makeMaterial(0.09f, 0.09f, 0.09f));

		for (mv::types::f32 side = -1.0f; side <= 1.0f; side += 2.0f)
		{
			appendBox({ 0.0f, 0.13f, side * 1.28f }, { 3.15f, 0.09f, 0.24f }, tracks.boundsMin, tracks.boundsMax);
			appendBox({ 0.0f, 0.88f, side * 1.28f }, { 3.15f, 0.07f, 0.24f }, tracks.boundsMin, tracks.boundsMax);
		}

		endPrimitive(tracks);
	}

	// Primitives 3+: ten road wheels, one primitive each so the drive can spin
	// them in place.
	{
		const mv::material::MaterialHandle wheelMaterial = makeMaterial(0.12f, 0.12f, 0.12f);

		for (mv::types::f32 side = -1.0f; side <= 1.0f; side += 2.0f)
		{
			for (mv::types::s32 i = -2; i <= 2; i++)
			{
				const mv::math::Vec3 center{ (mv::types::f32)i * 1.25f, 0.50f, side * 1.28f };

				mv::asset::ModelPrimitive wheel = beginPrimitive(wheelMaterial);

				appendWheel(center, tankWheelRadius_, 0.20f, wheel.boundsMin, wheel.boundsMax);

				tankWheelPrims_.push_back((mv::types::u32)model.primitives.size());
				tankWheelCenters_.push_back(center);

				endPrimitive(wheel);
			}
		}
	}

	// Model bounds from the two primitives'.
	for (const auto& primitive : model.primitives)
	{
		model.boundsMin.x = (std::min)(model.boundsMin.x, primitive.boundsMin.x);
		model.boundsMin.y = (std::min)(model.boundsMin.y, primitive.boundsMin.y);
		model.boundsMin.z = (std::min)(model.boundsMin.z, primitive.boundsMin.z);
		model.boundsMax.x = (std::max)(model.boundsMax.x, primitive.boundsMax.x);
		model.boundsMax.y = (std::max)(model.boundsMax.y, primitive.boundsMax.y);
		model.boundsMax.z = (std::max)(model.boundsMax.z, primitive.boundsMax.z);
	}

	model.vertexCount = (mv::types::u32)vertices.size();
	model.indexCount = (mv::types::u32)indices.size();

	{
		mv::rhi::BufferDesc vertexDesc{};
		vertexDesc.size = (mv::types::u64)vertices.size() * sizeof(mv::asset::ModelVertex);
		vertexDesc.usage = mv::rhi::EBufferUsage::eVertex | mv::rhi::EBufferUsage::eStorage |
			mv::rhi::EBufferUsage::eTransferDst;
		vertexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;

		model.vertexBuffer = rhi_->createBuffer(vertexDesc);
		rhi_->uploadBuffer(model.vertexBuffer, vertices.data(), vertexDesc.size);

		mv::rhi::BufferDesc indexDesc{};
		indexDesc.size = (mv::types::u64)indices.size() * sizeof(mv::types::u32);
		indexDesc.usage = mv::rhi::EBufferUsage::eIndex | mv::rhi::EBufferUsage::eStorage |
			mv::rhi::EBufferUsage::eTransferDst;
		indexDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;

		model.indexBuffer = rhi_->createBuffer(indexDesc);
		rhi_->uploadBuffer(model.indexBuffer, indices.data(), indexDesc.size);
	}

	// The rest of the seam.
	propAssets_[kPropTank].center = (model.boundsMin + model.boundsMax) * 0.5f;

	tankHalfExtents_ = (model.boundsMax - model.boundsMin) * 0.5f;

	tankHullPrims_ = { 0, 2 };
	tankTurretPrims_ = { 1 };
	tankTurretPivot_ = { 0.35f, 2.15f, 0.0f };

	tankMuzzleHeight_ = 2.15f - propAssets_[kPropTank].center.y;
	tankMuzzleLength_ = 4.3f;

	return model.vertexBuffer != mv::INVALID_HANDLE && model.indexBuffer != mv::INVALID_HANDLE;
}

// Trees where the land is flat and dry, rocks wherever they may fall: a fixed-seed
// sprinkle over the whole terrain, so every run grows the same forest. Entities
// without bodies -- pure decoration, drawn by the prop pass off their transforms.
void Engine::scatterDecorations()
{
	if (decorationsPlaced_ || !terrainScene_ || !groundField_.valid())
		return;

	// Nothing to plant with: the models did not load.
	if (propAssets_[kPropTree].model.indexCount == 0 &&
		propAssets_[kPropPine].model.indexCount == 0 &&
		propAssets_[kPropRock].model.indexCount == 0)
		return;

	decorationsPlaced_ = true;

	mv::types::u32 seed = 20260829u;
	auto random01 = [&seed]()
	{
		seed = seed * 1664525u + 1013904223u;
		return (float)(seed >> 8) / 16777216.0f;
	};

	const float range = terrainDesc_.worldSize * 0.5f * 0.92f;

	mv::types::u32 planted = 0;

	// Sixteen times the old map's area: more attempts to find land at all, and
	// a bigger (but not proportionally bigger) population to dot it with.
	for (mv::types::u32 attempt = 0; attempt < 30000 && planted < 1000; attempt++)
	{
		const float x = (random01() * 2.0f - 1.0f) * range;
		const float z = (random01() * 2.0f - 1.0f) * range;
		const float y = groundField_.heightAt(x, z);

		// Not in the lake, not on the beach.
		if (y < waterParams_.level + 2.5f)
			continue;

		// Slope from central differences: trees keep to the gentle ground, rocks
		// tolerate almost anything.
		const float d = 2.0f;
		const float sx = groundField_.heightAt(x + d, z) - groundField_.heightAt(x - d, z);
		const float sz = groundField_.heightAt(x, z + d) - groundField_.heightAt(x, z - d);
		const float slope = std::sqrt(sx * sx + sz * sz) / (2.0f * d);

		const float roll = random01();

		// The erosion by-products steer the mix: where water gathered or soil
		// settled the ground is fertile and grows broadleaf forest, where the
		// droplets stripped the surface the rocks poke through, and the dry
		// slopes in between belong to the pines. All three fields are zero on an
		// un-eroded map, which leaves the original 40/35/25 split untouched.
		const float bu = (x + terrainDesc_.worldSize * 0.5f) / terrainDesc_.worldSize;
		const float bv = (z + terrainDesc_.worldSize * 0.5f) / terrainDesc_.worldSize;

		const float biomeFlow = terrain_.flowSample(bu, bv);
		const float biomeSoil = terrain_.soilSample(bu, bv);

		const float moisture = std::clamp(
			biomeFlow * 0.7f + (std::max)(biomeSoil, 0.0f) * 0.5f, 0.0f, 1.0f);
		const float barren = (std::max)(-biomeSoil, 0.0f);

		float treeWeight = 0.40f * (0.45f + 1.6f * moisture);
		float pineWeight = 0.35f * (1.0f - 0.5f * moisture);
		float rockWeight = 0.25f * (1.0f + 1.8f * barren);

		const float totalWeight = treeWeight + pineWeight + rockWeight;
		treeWeight /= totalWeight;
		pineWeight /= totalWeight;

		mv::types::u32 primitive;
		float maxSlope;
		float minAboveWater;
		float scaleMin, scaleMax;

		// Trees keep off the sand band as well as the steep ground; rocks are
		// content anywhere the water is not.
		if (roll < treeWeight)
		{
			primitive = kPropTree; maxSlope = 0.35f; minAboveWater = 4.5f; scaleMin = 0.8f; scaleMax = 1.4f;
		}
		else if (roll < treeWeight + pineWeight)
		{
			primitive = kPropPine; maxSlope = 0.45f; minAboveWater = 4.5f; scaleMin = 0.8f; scaleMax = 1.6f;
		}
		else
		{
			primitive = kPropRock; maxSlope = 0.9f; minAboveWater = 2.5f; scaleMin = 0.6f; scaleMax = 1.8f;
		}

		if (y < waterParams_.level + minAboveWater ||
			slope > maxSlope || propAssets_[primitive].model.indexCount == 0)
			continue;

		const float scale = scaleMin + (scaleMax - scaleMin) * random01();

		// The prop pass folds the bounds centre out, so position is where the
		// model's middle goes: the foot offset lifts it until the base touches.
		const PropAsset& asset = propAssets_[primitive];
		const float footOffset = (asset.center.y - asset.model.boundsMin.y) * scale;

		const mv::game::EntityHandle handle = world_.create("Decoration");

		if (mv::game::Entity* deco = world_.get(handle))
		{
			deco->primitive = primitive;
			deco->transform.position = { x, y + footOffset, z };
			deco->transform.rotation.y = random01() * 6.2831853f;
			deco->transform.scale = { scale, scale, scale };
		}

		// A static body under each decoration, so shells knock and the tank
		// bumps instead of everything ghosting through. Trees get a trunk-thin
		// pole (the crown stays passable -- a box over the full bounds would
		// wall off the canopy); rocks get their bounds, shrunk so the box's
		// corners do not stand proud of the round mesh. The handle is kept in
		// its own list, not on the entity: an entity with a body is drawn FROM
		// that body, and these bodies are origin-centred unscaled stand-ins.
		{
			const mv::math::Vec3 boundsHalf{
				(asset.model.boundsMax.x - asset.model.boundsMin.x) * 0.5f * scale,
				(asset.model.boundsMax.y - asset.model.boundsMin.y) * 0.5f * scale,
				(asset.model.boundsMax.z - asset.model.boundsMin.z) * 0.5f * scale };

			mv::game::BodyHandle body = mv::game::kInvalidBody;

			if (primitive == kPropRock)
			{
				body = physics_.addBox(
					{ x, y + footOffset, z },
					{ boundsHalf.x * 0.7f, boundsHalf.y * 0.9f, boundsHalf.z * 0.7f },
					0.0f, {});
			}
			else
			{
				const mv::types::f32 trunkRadius = (std::max)(0.3f * scale, 0.2f);

				body = physics_.addBox(
					{ x, y + boundsHalf.y, z },
					{ trunkRadius, boundsHalf.y, trunkRadius },
					0.0f, {});
			}

			if (body != mv::game::kInvalidBody)
				decorationBodies_.push_back(body);
		}

		planted++;
	}

	char message[96];
	sprintf_s(message, "Decorations: %u trees/pines/rocks scattered, %u static bodies\n",
		planted, (mv::types::u32)decorationBodies_.size());
	OutputDebugStringA(message);
}

void Engine::enterScene()
{
	const mv::math::Vec3 center
	{
		(scene_->boundsMin.x + scene_->boundsMax.x) * 0.5f,
		(scene_->boundsMin.y + scene_->boundsMax.y) * 0.5f,
		(scene_->boundsMin.z + scene_->boundsMax.z) * 0.5f,
	};

	const mv::math::Vec3 extent = scene_->boundsMax - scene_->boundsMin;
	const float radius = std::sqrt(mv::math::dot(extent, extent)) * 0.5f;

	// Eye height a little above the floor, looking down whichever horizontal axis is
	// longer, which for a hall is along its length.
	float eyeHeight = scene_->boundsMin.y + extent.y * 0.2f;

	// On the terrain that floor is often the lake bed, and a fifth of the way up from it is
	// under water. Standing on the shore is both the view worth having and the one that is
	// not immediately confusing.
	if (terrainScene_ && waterParams_.enabled && eyeHeight < waterParams_.level)
		eyeHeight = waterParams_.level + extent.y * 0.05f;

	cameraPosition_ = { center.x, eyeHeight, center.z };
	cameraPitch_ = 0.0f;
	cameraYaw_ = (extent.x > extent.z) ? 1.5708f : 0.0f;

	cameraSpeed_ = radius * 0.4f;
	cameraNear_ = radius * 0.005f;
	cameraFar_ = radius * 10.0f;
}

void Engine::startPlay()
{
	if (!terrainScene_ || !groundField_.valid())
		return;

	if (!gameState_.transition(mv::game::EGameState::ePlaying))
		return;

	// Entering from the title: drop the character to the ground under the camera.
	// A teleport, not a fall from wherever the fly camera happened to hover.
	// Resuming from pause keeps the capsule exactly where it stood.
	mv::math::Vec3 feet = cameraPosition_;
	feet.y = groundField_.heightAt(feet.x, feet.z);

	player_.teleport(feet, physics_);
	prevPlayerPosition_ = feet;
	prevGrounded_ = false;
	footstepDistance_ = 0.0f;
	jumpQueued_ = false;

	// The tank heading starts where the camera was looking, so entering play
	// does not snap the view.
	characterYaw_ = cameraYaw_;

	// The fox re-anchors ahead of wherever play begins -- in play it is the
	// avatar itself, but the anchor is where the circle resumes back in title.
	foxAnchor_ = {
		feet.x + std::sin(cameraYaw_) * 10.0f,
		0.0f,
		feet.z - std::cos(cameraYaw_) * 10.0f };

	// A parked platoon ahead of the first spawn: heavy boxes under tank meshes,
	// dropped a little high so the physics settles them onto whatever slope they
	// landed on. They are the GI's favourite props -- big flat sunlit slabs that
	// bounce onto the grass, and something worth driving the fox around.
	if (!tanksPlaced_ && physics_.isReady() &&
		propAssets_[kPropTank].model.indexCount != 0)
	{
		tanksPlaced_ = true;

		const mv::math::Vec3 ahead{ std::sin(cameraYaw_), 0.0f, -std::cos(cameraYaw_) };
		const mv::math::Vec3 side{ std::cos(cameraYaw_), 0.0f, std::sin(cameraYaw_) };

		for (mv::types::s32 i = -1; i <= 1; i++)
		{
			const mv::math::Vec3 at =
				feet + ahead * (16.0f + (mv::types::f32)(i & 1) * 6.0f) + side * ((mv::types::f32)i * 9.0f);

			mv::math::Vec3 spawn = at;
			spawn.y = groundField_.heightAt(at.x, at.z) + tankHalfExtents_.y + 0.4f;

			// The split compound where it exists; the whole-bounds crate otherwise.
			const mv::game::BodyHandle body = tankCollisionParts_.empty()
				? physics_.addBox(spawn, tankHalfExtents_, 120.0f, { 0.0f, 0.0f, 0.0f })
				: physics_.addBoxCompound(
					spawn, tankCollisionParts_.data(), (mv::types::u32)tankCollisionParts_.size(),
					120.0f, { 0.0f, 0.0f, 0.0f });

			if (body == mv::game::kInvalidBody)
				continue;

			// The hull rides Bullet's raycast vehicle from the moment it exists:
			// six suspension rays -- three per track -- hold it up, so a parked
			// tank settles onto its springs and a driven one pitches and rolls
			// with real suspension instead of arcade velocity writes. Connection
			// points sit inside the hull so the wheels reach the ground with a
			// hair of clearance under the collision slab.
			{
				// Long enough travel that a wheel over a dip still finds the
				// ground instead of dangling with no traction.
				const mv::types::f32 rest = 0.50f;

				mv::game::PhysicsWorld::VehicleWheel wheels[6];
				mv::types::u32 count = 0;

				// The last term is the ride height: where the resting chassis sits
				// relative to the wheel contact. The suspension settles ~5cm under
				// the hull's weight, so -0.06 puts the tracks' bottom right at the
				// ground instead of pressed into it.
				const mv::types::f32 wy =
					-tankHalfExtents_.y + rest + tankWheelRadius_ - 0.06f;

				for (mv::types::s32 ix = -1; ix <= 1; ix++)
				{
					for (mv::types::s32 iz = -1; iz <= 1; iz += 2)
					{
						wheels[count].position = {
							tankHalfExtents_.x * 0.75f * (mv::types::f32)ix,
							wy,
							tankHalfExtents_.z * 0.85f * (mv::types::f32)iz };
						wheels[count].radius = tankWheelRadius_;
						wheels[count].suspensionRest = rest;
						count++;
					}
				}

				physics_.makeVehicle(body, wheels, count);

				// Parked: brakes on, or the platoon would creep down the slope.
				physics_.driveVehicle(body, 0.0f, 0.0f, 20.0f);
			}

			const mv::game::EntityHandle handle = world_.create("Tank");

			if (mv::game::Entity* tank = world_.get(handle))
			{
				tank->transform.position = spawn;
				tank->primitive = kPropTank;
				tank->physicsBody = body;
			}
		}
	}

	// The marching-cubes ground was retired: the rock cap replaced the terrain's
	// look over the whole play area, which cost more than the digging was worth.
	// The chunked sculpt machinery (SculptVolume/SculptGpu, refillSculptSlot and
	// the streaming window) stays in the codebase, unplaced, for the day it comes
	// back as something more deliberate than a cap over everything.
}

void Engine::refillSculptSlot(mv::types::u32 slot, mv::types::s32 cx, mv::types::s32 cz)
{
	using mv::voxel::SculptVolume;

	const float chunkExtent = (float)SculptVolume::kCells * SculptVolume::kCellSize;

	SculptSlotState& state = sculptSlotStates_[slot];
	SculptVolume& chunk = sculptChunks_[slot];

	if (!chunk.isReady())
		chunk.initializeData();

	// The outgoing cell's edits are stashed before the density is overwritten, so
	// a carved cave survives leaving and re-entering the window.
	if (state.everEdited)
	{
		sculptSavedDensity_[sculptCellKey(state.cx, state.cz)].assign(
			chunk.densityData(), chunk.densityData() + chunk.cornerCount());
	}

	const float originX = (float)cx * chunkExtent;
	const float originZ = (float)cz * chunkExtent;

	const auto ground = [this](float x, float z) { return groundField_.heightAt(x, z); };

	// The chunk's vertical window has to hold the ground across its footprint:
	// sampled at the corners and centre, opened a few metres down for digging and
	// the rest up for building. Deterministic, so a restored cell lands exactly
	// where it was saved from.
	float lowest = 1e9f;
	float highest = -1e9f;

	const float samples[5][2] = {
		{ originX, originZ },
		{ originX + chunkExtent, originZ },
		{ originX, originZ + chunkExtent },
		{ originX + chunkExtent, originZ + chunkExtent },
		{ originX + chunkExtent * 0.5f, originZ + chunkExtent * 0.5f } };

	for (const auto& s : samples)
	{
		const float h = ground(s[0], s[1]);
		lowest = (std::min)(lowest, h);
		highest = (std::max)(highest, h);
	}

	const float originY = (std::max)(lowest - 6.0f, highest + 4.5f - chunkExtent);
	const mv::math::Vec3 origin{ originX, originY, originZ };

	const auto saved = sculptSavedDensity_.find(sculptCellKey(cx, cz));

	if (saved != sculptSavedDensity_.end())
	{
		chunk.restoreDensity(origin, saved->second);
		state.everEdited = true;
	}
	else
	{
		// A 2.5 m rock cap over the terrain rather than a thin skin: thick enough
		// that digging opens real tunnels before the buried terrain mesh (which
		// cannot be masked) shows through as a floor.
		chunk.placeFromGround(origin, 2.5f, ground);
		state.everEdited = false;
	}

	sculptGpu_.updateDensity(
		slot,
		chunk.densityData(), chunk.cornerCount(), chunk.origin(),
		SculptVolume::kCellSize, SculptVolume::kCells);

	physics_.setSculptMesh(
		slot,
		chunk.trianglePositions(),
		chunk.triangleVertexCount(),
		SculptVolume::positionStride());

	sculptChunkDirty_[slot] = false;
	state.cx = cx;
	state.cz = cz;
}

void Engine::exitToTitle()
{
	// Let go of the wheel with the parking brake on.
	if (drivenTank_ != mv::game::kInvalidBody)
	{
		physics_.driveVehicle(drivenTank_, 0.0f, 0.0f, 20.0f);
		physics_.setCharacterSolid(true);
		drivenTank_ = mv::game::kInvalidBody;
		tankSpeedSmooth_ = 0.0f;
		tankTurnSmooth_ = 0.0f;
	}

	// And the shells with it: nothing updates them in the title.
	for (const Shell& shell : shells_)
	{
		physics_.removeBody(shell.body);
	}

	shells_.clear();
	turretYaw_ = 0.0f;
	gunPitch_ = 0.0f;
	gunView_ = false;

	gameState_.transition(mv::game::EGameState::eTitle);
}

void Engine::buildHud()
{
	hudRenderer_.begin(width_, height_);

	// begin() cleared the queue, so bailing here draws a clean nothing.
	if (!hudEnabled_ || !hudRenderer_.isReady())
		return;

	const float w = (float)width_;
	const float h = (float)height_;
	const float stateTime = gameState_.timeInState();

	// Colours are 0xAABBGGRR, R lowest -- the byte order the vertex attribute reads.
	constexpr mv::types::u32 kWhite = 0xFFFFFFFFu;
	constexpr mv::types::u32 kShadow = 0x90000000u;

	const auto centeredText = [&](float y, float scale, mv::types::u32 color, const char* string)
	{
		const float x = (w - mv::hud::HudRenderer::textWidth(scale, string)) * 0.5f;

		hudRenderer_.text(x + scale, y + scale, scale, kShadow, string);
		hudRenderer_.text(x, y, scale, color, string);
	};

	if (gameState_.is(mv::game::EGameState::eTitle))
	{
		centeredText(h * 0.2f, 7.0f, kWhite, "PROJ001");
		centeredText(h * 0.2f + 64.0f, 2.0f, 0xFF80E8FFu, "A RENDERER LEARNS TO BE A GAME");

		if (terrainScene_ && groundField_.valid())
		{
			// The classic pulse: a prompt that breathes reads as waiting, one that
			// stands still reads as broken.
			const float pulse = 0.55f + 0.45f * std::sin(stateTime * 3.0f);
			const mv::types::u32 alpha = (mv::types::u32)(pulse * 255.0f) << 24;

			centeredText(h * 0.62f, 3.0f, alpha | 0x00FFFFFFu, "PRESS ENTER TO PLAY");
		}
		else
		{
			centeredText(h * 0.62f, 2.0f, 0xA0FFFFFFu, "ENTER THE TERRAIN SCENE TO PLAY");
		}
	}
	else if (gameState_.is(mv::game::EGameState::ePlaying))
	{
		// The crosshair: two strokes with a breathing gap, cheaper to read against
		// any background than a dot.
		const float cx = w * 0.5f;
		const float cy = h * 0.5f;

		hudRenderer_.rect(cx - 10.0f, cy - 1.0f, 7.0f, 2.0f, 0xC8FFFFFFu);
		hudRenderer_.rect(cx + 3.0f, cy - 1.0f, 7.0f, 2.0f, 0xC8FFFFFFu);
		hudRenderer_.rect(cx - 1.0f, cy - 10.0f, 2.0f, 7.0f, 0xC8FFFFFFu);
		hudRenderer_.rect(cx - 1.0f, cy + 3.0f, 2.0f, 7.0f, 0xC8FFFFFFu);

		// What the crosshair is on, right where the eye already is.
		if (aimValid_)
		{
			const char* kindNames[] = { "", "TERRAIN", "WATER", "PROP", "CHARACTER", "SCULPT" };
			const mv::types::u32 kind = (mv::types::u32)aimHit_.kind;

			if (kind >= 1 && kind <= 5)
			{
				char label[64];
				sprintf_s(label, "%s %.0fM", kindNames[kind], aimHit_.distance);

				centeredText(cy + 22.0f, 2.0f, 0xB4FFFFFFu, label);
			}
		}

		// The hint bar, on a quiet backdrop so it survives bright terrain.
		const char* hint = drivenTank_ != mv::game::kInvalidBody
		? (gunView_
			? "WS THROTTLE  AD TURN  MOUSE LAY GUN  LMB FIRE  LSHIFT EXIT SIGHT  F DISMOUNT"
			: "WS THROTTLE  AD TURN  RMB AIM  LMB FIRE  F DISMOUNT  ESC PAUSE")
		: "WASD MOVE  F RIDE TANK  SHIFT RUN  SPACE JUMP  E HELMET  Q CRATE  ESC PAUSE";
		const float hintScale = 2.0f;
		const float hintWidth = mv::hud::HudRenderer::textWidth(hintScale, hint);

		hudRenderer_.rect((w - hintWidth) * 0.5f - 12.0f, h - 46.0f, hintWidth + 24.0f, 30.0f, 0x50000000u);
		centeredText(h - 39.0f, hintScale, 0xE6FFFFFFu, hint);
	}
	else if (gameState_.is(mv::game::EGameState::ePaused))
	{
		// The world dims but stays visible: a pause is a held breath, not a cut.
		hudRenderer_.rect(0.0f, 0.0f, w, h, 0x82000000u);

		centeredText(h * 0.4f, 6.0f, kWhite, "PAUSED");
		centeredText(h * 0.4f + 70.0f, 2.0f, 0xC8FFFFFFu, "ENTER RESUME    ESC TITLE");
	}
}

void Engine::updateCamera(float deltaTime)
{
	ImGuiIO& io = ImGui::GetIO();

	audioClock_ += deltaTime;
	frameDeltaSeconds_ = deltaTime;
	gameState_.update(deltaTime);
	// Gated on text input, not on WantCaptureKeyboard: ImGui raises the latter
	// for the whole time any widget is active, so dragging a slider used to
	// zero every game key mid-play -- the mouse fighting the keyboard. Only an
	// actual text field should steal WASD.
	gameInput_.update(GetForegroundWindow() == hwnd_ && !io.WantTextInput);

	// --- paused: the world holds still ------------------------------------------
	//
	// No look, no walk, no physics: the fixed clock simply is not ticked, so on
	// resume the simulation continues from the same step it left. Only the two
	// menu keys are listened to.
	if (gameState_.is(mv::game::EGameState::ePaused))
	{
		if (gameInput_.pressed(mv::game::EKey::eConfirm))
			gameState_.transition(mv::game::EGameState::ePlaying);
		else if (gameInput_.pressed(mv::game::EKey::ePause))
			exitToTitle();

		return;
	}

	// --- title: Enter starts the game -------------------------------------------
	if (gameState_.is(mv::game::EGameState::eTitle) &&
		gameInput_.pressed(mv::game::EKey::eConfirm))
	{
		startPlay();
	}

	// The sculpt waves ride the same clock discipline as the fox: alive in title
	// and play, frozen with everything else in pause.
	if (sculptAnimate_)
		sculptTime_ += deltaTime;

	// The day cycle. The sun's direction is fed to everything per frame -- direct
	// light, cascades, the analytic disc, the water glint -- so those glide; the
	// environment bake is the one stepped piece, throttled because 30ms a frame
	// is a slideshow and 1 degree every 1.5 seconds is invisible.
	if (dayCycle_)
	{
		dayPhase_ += deltaTime / ((std::max)(dayLengthMinutes_, 0.5f) * 60.0f);
		dayPhase_ -= std::floor(dayPhase_);

		sunAzimuth_ = dayPhase_ * 6.2831853f;

		// The night half keeps the sun skimming the horizon rather than under
		// it: a low red sun is a look this sky knows how to bake, and the world
		// never goes information-free black.
		sunElevation_ = 0.10f + 1.0f * (std::max)(std::sin(dayPhase_ * 6.2831853f), 0.04f);

		environmentRebakeTimer_ += deltaTime;

		if (environmentRebakeTimer_ >= 1.5f)
		{
			environmentRebakeTimer_ = 0.0f;
			environmentDirty_ = true;
		}
	}

	// The fox: scenery in title, the player's own body in play. Third person
	// with nothing to look at is a camera crane over empty grass; with the fox
	// under it, the probe light and the bounce have something to land on.
	if (foxLoaded_)
	{
		if (gameState_.is(mv::game::EGameState::ePlaying))
		{
			// How fast the character actually covered ground last frame decides
			// the clip and its playback rate, so the paws roughly keep up.
			const mv::math::Vec3 p = player_.position();
			const mv::types::f32 dx = p.x - prevPlayerPosition_.x;
			const mv::types::f32 dz = p.z - prevPlayerPosition_.z;
			const mv::types::f32 speed =
				deltaTime > 1e-4f ? std::sqrt(dx * dx + dz * dz) / deltaTime : 0.0f;

			auto clipIndexOf = [&](const char* name) -> mv::types::u32
			{
				for (mv::types::u32 c = 0; c < foxAnimator_.clipCount(); c++)
				{
					if (std::string(foxAnimator_.clipName(c)) == name)
						return c;
				}

				return foxAnimator_.currentClip();
			};

			// Three gaits by ground speed: idle, Walk for the plain 6 m/s stride,
			// Run once the run key's multiplier shows in the covered ground. Each
			// change crossfades rather than cuts, so a stop is a settle and a
			// sprint winds up through the walk pose it started from.
			const bool moving = speed > 0.3f;
			const bool running = speed > 9.0f;

			const mv::types::u32 wanted =
				clipIndexOf(moving ? (running ? "Run" : "Walk") : "Survey");

			if (wanted != foxAnimator_.currentClip())
				foxAnimator_.play(wanted, true, 0.25f);

			// Rate-matched to how much ground each clip's cycle covers, capped
			// before the paws blur: some sliding is the price of a fox keeping up
			// with a human stride.
			const mv::types::f32 rate =
				moving ? std::clamp(speed / (running ? 3.6f : 2.2f), 0.5f, 3.0f) : 1.0f;

			foxAnimator_.update(deltaTime * rate);

			foxPosition_ = { p.x, p.y - foxModel_.boundsMin.y * foxScale_, p.z };

			// The same +pi the circle walk applies: the fox is authored facing
			// the other way down its own axis.
			foxYaw_ = characterYaw_ + 3.14159265f;
		}
		else
		{
			foxAnimator_.update(deltaTime * foxSpeedScale_);

			const std::string clip = foxAnimator_.clipName(foxAnimator_.currentClip());
			const mv::types::f32 groundSpeed =
				clip == "Run" ? 3.6f :
				clip == "Walk" ? 1.1f : 0.0f;

			const mv::types::f32 radius = 5.0f;

			foxAngle_ += groundSpeed * foxSpeedScale_ * deltaTime / radius;

			foxPosition_ = {
				foxAnchor_.x + radius * std::cos(foxAngle_),
				0.0f,
				foxAnchor_.z + radius * std::sin(foxAngle_) };

			if (groundField_.valid())
			{
				// The ground sampler is triangle-exact against the render mesh, so the
				// only correction left is the model's own: feet authored below origin.
				foxPosition_.y = groundField_.heightAt(foxPosition_.x, foxPosition_.z)
					- foxModel_.boundsMin.y * foxScale_;
			}

			// Facing the tangent of the circle; the +pi is the fox's authored forward.
			foxYaw_ = foxAngle_ + 3.14159265f;
		}

		// Foot IK, after the pose and the placement are both known: each paw is
		// dragged to the terrain under it, expressed as the height DIFFERENCE
		// between the ground below the paw and the ground below the fox's origin
		// -- flat ground therefore changes nothing, and a slope extends the
		// downhill legs and folds the uphill ones instead of leaving paws
		// floating and sunk.
		if (foxFootIk_ && groundField_.valid())
		{
			mv::game::Transform foxTransform;
			foxTransform.position = foxPosition_;
			foxTransform.rotation.y = foxYaw_;
			foxTransform.scale = { foxScale_, foxScale_, foxScale_ };

			const mv::math::Mat4 foxWorld = foxTransform.matrix();
			const mv::math::Mat4 worldToFox = mv::math::inverse(foxWorld);

			const mv::types::f32 rootGround =
				groundField_.heightAt(foxPosition_.x, foxPosition_.z);

			for (const FoxLegChain& leg : foxLegs_)
			{
				if (leg.upper < 0 || leg.mid < 0 || leg.end < 0)
					continue;

				const mv::math::Vec3 upperModel = foxAnimator_.jointPosition((mv::types::u32)leg.upper);
				const mv::math::Vec3 midModel = foxAnimator_.jointPosition((mv::types::u32)leg.mid);
				const mv::math::Vec3 footModel = foxAnimator_.jointPosition((mv::types::u32)leg.end);

				const mv::math::Vec3 footWorld = mv::math::transformPoint(foxWorld, footModel);

				mv::types::f32 lift =
					groundField_.heightAt(footWorld.x, footWorld.z) - rootGround;

				// No further than a fraction of the leg's own reach: past that the
				// solve locks the knee or folds it double, and either reads worse
				// than a slightly floating paw.
				const mv::math::Vec3 upperToMid = midModel - upperModel;
				const mv::math::Vec3 midToFoot = footModel - midModel;

				const mv::types::f32 reach = (
					std::sqrt(mv::math::dot(upperToMid, upperToMid)) +
					std::sqrt(mv::math::dot(midToFoot, midToFoot))) * foxScale_;

				lift = std::clamp(lift, -0.45f * reach, 0.45f * reach);

				const mv::math::Vec3 targetWorld{ footWorld.x, footWorld.y + lift, footWorld.z };
				const mv::math::Vec3 targetModel = mv::math::transformPoint(worldToFox, targetWorld);

				foxAnimator_.solveTwoBoneIK(
					(mv::types::u32)leg.upper,
					(mv::types::u32)leg.mid,
					(mv::types::u32)leg.end,
					targetModel, 1.0f);
			}
		}
	}

	// Input diagnostics, switchable from the Play section: every held key as the
	// game sees it, the capture/focus gates, and the walk speed. When an input
	// "sticks", this says in one line whether the game still believes the key is
	// down (the keyboard's rollover or the OS ate the release) or the game let
	// go and something downstream kept moving.
	if (inputDiag_)
	{
		static int sInputLog = 0;
		const bool anyKey =
			gameInput_.held(mv::game::EKey::eForward) || gameInput_.held(mv::game::EKey::eBack) ||
			gameInput_.held(mv::game::EKey::eLeft) || gameInput_.held(mv::game::EKey::eRight) ||
			gameInput_.held(mv::game::EKey::eRun) || gameInput_.held(mv::game::EKey::eJump);

		const mv::math::Vec3 vel = player_.velocity();
		const mv::types::f32 speed = std::sqrt(vel.x * vel.x + vel.z * vel.z);

		if ((anyKey || speed > 0.05f) && (sInputLog++ % 10) == 0)
		{
			char buf[192];
			snprintf(buf, sizeof(buf),
				"INPUT W=%d S=%d A=%d D=%d Sh=%d Sp=%d capK=%d fg=%d vel=%.2f\n",
				gameInput_.held(mv::game::EKey::eForward), gameInput_.held(mv::game::EKey::eBack),
				gameInput_.held(mv::game::EKey::eLeft), gameInput_.held(mv::game::EKey::eRight),
				gameInput_.held(mv::game::EKey::eRun), gameInput_.held(mv::game::EKey::eJump),
				io.WantCaptureKeyboard ? 1 : 0,
				GetForegroundWindow() == hwnd_ ? 1 : 0,
				speed);
			OutputDebugStringA(buf);
		}
	}

	// The raw mouse motion this frame, in device counts: no pointer
	// acceleration, no screen edges. Consumed here whether or not it turns
	// the camera.
	const float rawX = (float)rawMouseDeltaX_;
	const float rawY = (float)rawMouseDeltaY_;
	rawMouseDeltaX_ = 0;
	rawMouseDeltaY_ = 0;

	// The caret key toggles the debug panel, and with it the whole mouse mode:
	// panel open is cursor-and-widgets, panel hidden is captured FPS look.
	const bool focused = GetForegroundWindow() == hwnd_;
	const bool caretDown = focused && (GetAsyncKeyState(VK_OEM_7) & 0x8000) != 0;

	if (caretDown && !caretWasDown_)
		debugPanelOpen_ = !debugPanelOpen_;
	caretWasDown_ = caretDown;

	// FPS capture is a PLAY-mode affair: the title's fly camera and any
	// editor-style session keep the right-button look, panel or no panel --
	// grabbing the cursor while someone is arranging a scene helps nobody.
	const bool capturedLook = !debugPanelOpen_ && focused &&
		gameState_.is(mv::game::EGameState::ePlaying);

	// Cursor visibility follows the mode; ShowCursor is a counter, so only
	// ever step it across an actual transition.
	if (capturedLook && !cursorHidden_)
	{
		ShowCursor(FALSE);
		cursorHidden_ = true;
	}
	else if (!capturedLook && cursorHidden_)
	{
		ShowCursor(TRUE);
		cursorHidden_ = false;
	}

	// While captured, the hidden cursor is warped home every frame so it can
	// never reach a screen edge or wander onto another monitor. Before the
	// warp, its drift since last frame is read off: devices that report
	// ABSOLUTE raw input (some touchpads, tablets, remote desktop) never
	// produce the relative deltas the WM_INPUT path accumulates, and for them
	// this centre offset IS the mouse movement. Relative mice take the raw
	// path below and this pair goes unused.
	float capturedDriftX = 0.0f;
	float capturedDriftY = 0.0f;

	if (capturedLook)
	{
		if (rawMouseSeen_)
		{
			// A relative device drives the look through raw input; the warp
			// only keeps the hidden cursor from wandering off to another
			// monitor, and the drift pair stays unused.
			POINT centre{ (LONG)(width_ / 2), (LONG)(height_ / 2) };
			ClientToScreen(hwnd_, &centre);
			SetCursorPos(centre.x, centre.y);
		}
		else
		{
			// An absolute device (tablet, some touchpads, remote sessions)
			// RE-ASSERTS its own position right after any warp, so an offset
			// from centre never clears -- it re-applies every frame and the
			// camera runs away. No warp at all: successive positions are
			// differenced instead, which is what the device actually said.
			// The cost is the screen edge, where an absolute cursor clamps
			// and the look stops until the pointer comes back inboard.
			POINT cursor{};
			if (GetCursorPos(&cursor))
			{
				if (capturedDriftArmed_)
				{
					capturedDriftX = (float)(cursor.x - capturedCursorLast_.x);
					capturedDriftY = (float)(cursor.y - capturedCursorLast_.y);
				}

				capturedCursorLast_ = cursor;
			}
		}

		capturedDriftArmed_ = true;
	}
	else
	{
		capturedDriftArmed_ = false;
	}

	// With the panel open, look only while the right button is held, so the
	// cursor stays usable for the UI. The decision is made ONCE, at the press:
	// a drag that started on the viewport keeps looking even when the cursor
	// sweeps across a panel, and a drag that started on a window never becomes
	// a look.
	if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) && !io.WantCaptureMouse)
		cameraLooking_ = true;

	if (!ImGui::IsMouseDown(ImGuiMouseButton_Right))
		cameraLooking_ = false;

	if (capturedLook || cameraLooking_)
	{
		float lookX = rawX;
		float lookY = rawY;

		if (lookX != 0.0f || lookY != 0.0f)
			lookSourceDiag_ = 1;

		// Injected or remote input (SetCursorPos-style automation, RDP) makes
		// no WM_INPUT, so outside the captured mode the cursor delta stands in.
		// Captured mode cannot read io.MouseDelta -- the recentring warp is in
		// it -- but the pre-warp centre drift measured above says the same
		// thing without the warp's fingerprints on it.
		if (lookX == 0.0f && lookY == 0.0f)
		{
			if (capturedLook)
			{
				// Only for devices that never speak relative raw input: on a
				// normal mouse the same movement lands on the cursor a frame
				// before its WM_INPUT drains, and using both doubles the feel.
				if (!rawMouseSeen_)
				{
					lookX = capturedDriftX;
					lookY = capturedDriftY;

					if (lookX != 0.0f || lookY != 0.0f)
						lookSourceDiag_ = 2;
				}
			}
			else
			{
				lookX = io.MouseDelta.x;
				lookY = io.MouseDelta.y;

				if (lookX != 0.0f || lookY != 0.0f)
					lookSourceDiag_ = 3;
			}
		}

		// The camera turns, the character does not: in play this is an orbit
		// around the avatar, and the avatar turns only when it walks (below).
		cameraYaw_ += lookX * mouseSensitivity_;
		cameraPitch_ -= lookY * mouseSensitivity_;

		// Stop just short of straight up or down, where the view basis degenerates.
		const float limit = 1.55f;
		cameraPitch_ = (cameraPitch_ > limit) ? limit : cameraPitch_;
		cameraPitch_ = (cameraPitch_ < -limit) ? -limit : cameraPitch_;
	}

	// --- playing: the camera is a character on the ground -----------------------
	//
	// The look above still applies -- eyes are eyes -- but translation goes through the
	// character controller at the fixed rate, and the camera renders the interpolated
	// eye. The game modules read the keyboard themselves; ImGui's capture flag rides
	// along as the focus gate so typing into a widget does not walk the player away.
	if (gameState_.is(mv::game::EGameState::ePlaying))
	{
		if (!terrainScene_ || !groundField_.valid())
		{
			exitToTitle();
		}
		else
		{
			if (gameInput_.pressed(mv::game::EKey::ePause))
			{
				gameState_.transition(mv::game::EGameState::ePaused);
				return;
			}

			// F mounts the nearest tank, or climbs back off the one being driven.
			if (gameInput_.pressed(mv::game::EKey::eDig))
			{
				if (drivenTank_ != mv::game::kInvalidBody)
				{
					mv::math::Mat4 hull;

					if (physics_.bodyMatrix(drivenTank_, hull))
					{
						// Off the side of the hull: the local Z axis is the short
						// one, and its row is that axis in world space.
						mv::math::Vec3 side{ hull.m[8], 0.0f, hull.m[10] };
						side = mv::math::normalize(side);

						mv::math::Vec3 feet{
							hull.m[12] + side.x * (tankHalfExtents_.z + 2.0f),
							0.0f,
							hull.m[14] + side.z * (tankHalfExtents_.z + 2.0f) };
						feet.y = groundField_.heightAt(feet.x, feet.z);

						player_.teleport(feet, physics_);
						prevPlayerPosition_ = feet;
					}

					// Hand the hull back with the parking brake on, and make the
					// capsule a wall again now that it stands on its own feet.
					physics_.driveVehicle(drivenTank_, 0.0f, 0.0f, 20.0f);
					physics_.setCharacterSolid(true);
					drivenTank_ = mv::game::kInvalidBody;
					tankSpeedSmooth_ = 0.0f;
					tankTurnSmooth_ = 0.0f;
					gunView_ = false;
				}
				else
				{
					// The nearest parked tank within arm-wave distance.
					const mv::math::Vec3 feet = player_.position();
					mv::types::f32 bestSq = 8.0f * 8.0f;

					world_.forEach([&](mv::game::EntityHandle, mv::game::Entity& entity)
					{
						if (entity.primitive != kPropTank || entity.physicsBody == mv::game::kInvalidBody)
							return;

						const mv::types::f32 dx = entity.transform.position.x - feet.x;
						const mv::types::f32 dz = entity.transform.position.z - feet.z;
						const mv::types::f32 distSq = dx * dx + dz * dz;

						if (distSq < bestSq)
						{
							bestSq = distSq;
							drivenTank_ = entity.physicsBody;
						}
					});

					// Riding now: the capsule stops being a wall, or its contact
					// friction would pin the very hull it stands on.
					if (drivenTank_ != mv::game::kInvalidBody)
						physics_.setCharacterSolid(false);
				}
			}

			mv::math::Vec3 move{ 0.0f, 0.0f, 0.0f };
			const bool run = gameInput_.held(mv::game::EKey::eRun);

			if (drivenTank_ != mv::game::kInvalidBody)
			{
				// Driving: real tank controls on a real rigid body. W/S throttle
				// along the hull's own long axis, A/D spin the hull, and Bullet
				// keeps the vertical -- it climbs slopes and drops off ledges like
				// the box it is.
				mv::math::Mat4 hull = mv::math::Mat4::identity();
				physics_.bodyMatrix(drivenTank_, hull);

				// The gun is authored down the hull's negative X, so that is the
				// way a throttle should mean "forward".
				mv::math::Vec3 forward{ -hull.m[0], 0.0f, -hull.m[2] };
				forward = mv::math::normalize(forward);

				mv::types::f32 throttle = 0.0f;
				if (gameInput_.held(mv::game::EKey::eForward)) throttle += 1.0f;
				if (gameInput_.held(mv::game::EKey::eBack)) throttle -= 0.5f;

				// Negative yaw rate is clockwise from above -- a right turn -- in
				// Bullet's right-handed frame.
				mv::types::f32 turn = 0.0f;
				if (gameInput_.held(mv::game::EKey::eRight)) turn -= 1.0f;
				if (gameInput_.held(mv::game::EKey::eLeft)) turn += 1.0f;

				const mv::types::f32 maxSpeed = run ? 12.0f : 7.0f;
				const mv::types::f32 speedNow = physics_.vehicleSpeed(drivenTank_);

				// Eased commands into the vehicle's engine: force, not velocity, so
				// the mass and the suspension decide how the hull actually moves.
				// The throttle ramps in but drops out fast -- letting go of W is
				// letting off, not a slow fade of drive force.
				const mv::types::f32 throttleRate =
					std::abs(throttle) < std::abs(tankSpeedSmooth_) ? 14.0f : 6.0f;

				tankSpeedSmooth_ += (throttle - tankSpeedSmooth_)
					* (std::min)(deltaTime * throttleRate, 1.0f);
				tankTurnSmooth_ += (turn - tankTurnSmooth_)
					* (std::min)(deltaTime * 8.0f, 1.0f);

				// The drive force fades out towards the speed cap, which is what a
				// governor does; reverse gets half the road speed.
				const mv::types::f32 cap = tankSpeedSmooth_ >= 0.0f ? maxSpeed : maxSpeed * 0.5f;
				const mv::types::f32 along = speedNow * (tankSpeedSmooth_ >= 0.0f ? 1.0f : -1.0f);
				const mv::types::f32 headroom = std::clamp(1.0f - along / cap, 0.0f, 1.0f);

				mv::types::f32 drive = tankSpeedSmooth_ * 1100.0f * headroom;

				// Engine braking: with the throttle off, the drive force itself
				// retards the hull in proportion to its speed. Bullet's own wheel
				// brake saturates against the skid clamp at a fraction of this,
				// which is why releasing W used to be a long coast.
				if (throttle == 0.0f)
					drive = std::clamp(-speedNow * 300.0f, -900.0f, 900.0f);

				// Skid steering: the turn is a force difference between the tracks,
				// so the hull can pivot on the spot and the turn rate comes out of
				// track friction rather than a scripted yaw. 1500 against the
				// lateral grip of eight road wheels turns a Tiger like a tank
				// should; 900 turned it like a barge.
				const mv::types::f32 turnForce = tankTurnSmooth_ * 1500.0f;

				// No throttle means braking: hard when rolling straight, near
				// none while a pivot turn needs the tracks to slip freely.
				mv::types::f32 brake = 0.0f;

				if (throttle == 0.0f)
					brake = turn != 0.0f ? 5.0f : 50.0f;

				physics_.driveVehicle(
					drivenTank_,
					drive - turnForce,
					drive + turnForce,
					brake);

				// Every wheel family rolls with the hull's real ground speed --
				// each over its own radius, so a big drive sprocket turns slower
				// than a small road wheel. The belt runs by the same distance.
				tankWheelSpin_ += speedNow * deltaTime / tankWheelRadius_;
				tankSprocketSpin_ += speedNow * deltaTime / tankSprocketRadius_;
				tankIdlerSpin_ += speedNow * deltaTime / tankIdlerRadius_;
				tankTrackScroll_ += speedNow * deltaTime * 0.15f;
				tankTrackDistance_ += speedNow * deltaTime;

				// Suspension: each wheel is an underdamped spring chasing the
				// terrain under its own axle -- crests compress it, dips and
				// ledges let it droop, and the slight overshoot is the bounce.
				if (!tankWheelPrims_.empty() && groundField_.valid())
				{
					tankWheelOffsets_.resize(tankWheelPrims_.size(), 0.0f);
					tankWheelVelocities_.resize(tankWheelPrims_.size(), 0.0f);

					const mv::math::Vec3 center = propAssets_[kPropTank].center;
					const mv::types::f32 dt = (std::min)(deltaTime, 0.05f);

					for (mv::types::u32 w = 0; w < (mv::types::u32)tankWheelPrims_.size(); w++)
					{
						const mv::math::Vec3 local = tankWheelCenters_[w] - center;
						const mv::math::Vec3 axle = mv::math::transformPoint(hull, local);

						// What is actually under this wheel: a physics ray, so a
						// rock or a sculpted ledge lifts the wheel the same way it
						// lifts the hull. The heightfield stays as the fallback
						// where the ray finds nothing; own hull excluded, water
						// ignored -- neither is ground.
						mv::types::f32 groundY = groundField_.heightAt(axle.x, axle.z);

						mv::game::RayHit wheelHit;
						if (physics_.raycast(
							{ axle.x, axle.y + 1.5f, axle.z },
							{ 0.0f, -1.0f, 0.0f },
							5.0f, wheelHit, false, drivenTank_))
						{
							groundY = wheelHit.position.y;
						}

						const mv::types::f32 target = std::clamp(
							(groundY + tankWheelRadius_) - axle.y, -0.30f, 0.30f);

						// Spring towards the target, lightly damped: stiff enough
						// to track the ground, loose enough to visibly bounce.
						mv::types::f32& offset = tankWheelOffsets_[w];
						mv::types::f32& velocity = tankWheelVelocities_[w];

						velocity += ((target - offset) * 90.0f - velocity * 9.0f) * dt;
						offset += velocity * dt;
					}
				}

				// The links ride the freshly-settled suspension.
				updateDrivenTrackLinks();

				gameClock_.tick(deltaTime);

				while (gameClock_.step())
				{
					physics_.step(gameClock_.fixedDelta());
				}

				// The capsule rides on the hull: the camera target, the fox avatar
				// and the aim ray all follow the player, so parking the player on
				// the tank is what puts all three on the tank. The pose is read at
				// the clock's alpha -- the camera and the fox glide with the drawn
				// tank instead of ticking along at the simulation rate.
				mv::types::f32 hullYaw = 0.0f;

				if (physics_.bodyMatrix(drivenTank_, hull, gameClock_.alpha()))
				{
					const mv::math::Vec3 deck{
						hull.m[12], hull.m[13] + tankHalfExtents_.y + 0.2f, hull.m[14] };

					player_.teleport(deck, physics_);

					forward = mv::math::normalize({ -hull.m[0], 0.0f, -hull.m[2] });
					hullYaw = std::atan2(forward.x, -forward.z);

					// The belts write their ruts: one capsule per side from the
					// last stamped contact point to this frame's, chained so the
					// plate pattern stays phase-continuous along the whole run.
					if (tankLinksReady_ && trackMarks_.isReady())
					{
						const mv::math::Vec3 tankCenter = propAssets_[kPropTank].center;

						if (!tankTrackMarkValid_)
						{
							for (mv::types::u32 s = 0; s < 2; s++)
								tankTrackMarkPrev_[s] = mv::math::transformPoint(
									hull, tankTrackMarkLocal_[s] - tankCenter);

							tankTrackMarkValid_ = true;
						}
						else
						{
							for (mv::types::u32 s = 0; s < 2; s++)
							{
								const mv::math::Vec3 world = mv::math::transformPoint(
									hull, tankTrackMarkLocal_[s] - tankCenter);

								const mv::types::f32 dx = world.x - tankTrackMarkPrev_[s].x;
								const mv::types::f32 dz = world.z - tankTrackMarkPrev_[s].z;
								const mv::types::f32 moved = std::sqrt(dx * dx + dz * dz);

								if (moved > 5.0f)
								{
									// A teleport, not a drive: restart the chain.
									tankTrackMarkPrev_[s] = world;
								}
								else if (moved > 0.15f)
								{
									trackMarks_.addStamp(
										tankTrackMarkPrev_[s].x, tankTrackMarkPrev_[s].z,
										world.x, world.z,
										tankTrackHalfWidth_, 0.85f,
										tankTrackMarkAlong_[s], tankTrackTuning_.pitch);

									tankTrackMarkAlong_[s] += moved;
									tankTrackMarkPrev_[s] = world;
								}
							}
						}
					}
				}

				// The lay is a right-button affair, in two stages like a real crew:
				// hold to traverse the turret onto the camera's bearing, and only
				// once the ring has all but stopped does the gun take its
				// elevation -- at which point the view drops into the gunner's
				// sight and stays there (LShift climbs back out). In the sight
				// the gun tracks the camera with no button held.
				{
					const bool lshift =
						GetForegroundWindow() == hwnd_ &&
						(GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0;

					if (lshift && !gunViewShiftWasDown_)
						gunView_ = false;

					gunViewShiftWasDown_ = lshift;

					const bool aiming = gunView_ ||
						(ImGui::IsMouseDown(ImGuiMouseButton_Right) && !io.WantCaptureMouse);

					if (aiming)
					{
						const mv::types::f32 wanted = std::atan2(
							std::sin(cameraYaw_ - hullYaw), std::cos(cameraYaw_ - hullYaw));
						const mv::types::f32 delta = std::atan2(
							std::sin(wanted - turretYaw_), std::cos(wanted - turretYaw_));

						const mv::types::f32 traverse = 2.5f * deltaTime;
						turretYaw_ += std::clamp(delta, -traverse, traverse);

						// Stage two. The camera pitch is the look direction's own
						// elevation; the mount stops at its mechanical limits.
						if (std::abs(delta) < 0.03f)
						{
							const mv::types::f32 pitchWanted =
								std::clamp(cameraPitch_, -0.12f, 0.30f);
							const mv::types::f32 lay = 0.8f * deltaTime;

							gunPitch_ += std::clamp(pitchWanted - gunPitch_, -lay, lay);

							gunView_ = true;
						}
					}

					// The fox looks along the gun.
					characterYaw_ = hullYaw + turretYaw_;
				}

				// The turret box and the gun bar swing with the aim: the compound's
				// children are re-posed about the ring whenever the traverse has
				// moved enough to matter, so a swung gun blocks and bumps where it
				// is actually drawn.
				if (tankCollisionParts_.size() == 3 &&
					std::abs(turretYaw_ - tankCollisionYawApplied_) > 0.01f)
				{
					tankCollisionYawApplied_ = turretYaw_;

					const mv::math::Vec3 pivotLocal =
						tankTurretPivot_ - propAssets_[kPropTank].center;

					physics_.setCompoundChildYaw(
						drivenTank_, 1, tankCollisionParts_[1].offset, pivotLocal, turretYaw_);
					physics_.setCompoundChildYaw(
						drivenTank_, 2, tankCollisionParts_[2].offset, pivotLocal, turretYaw_);
				}

				// Fire on the left button: an invisible ten-kilo sphere at forty
				// metres a second, muzzle flash included. The tracer and the
				// impact come from the particle system and the generic contact
				// path respectively.
				fireCooldown_ -= deltaTime;

				if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !io.WantCaptureMouse &&
					fireCooldown_ <= 0.0f)
				{
					fireCooldown_ = 0.7f;

					// The round leaves along the laid gun: yaw from the traverse,
					// pitch from the elevation stage.
					const mv::types::f32 gunYaw = hullYaw + turretYaw_;
					const mv::types::f32 cp = std::cos(gunPitch_);

					const mv::math::Vec3 gunDir{
						std::sin(gunYaw) * cp,
						std::sin(gunPitch_),
						-std::cos(gunYaw) * cp };

					const mv::math::Vec3 muzzle{
						hull.m[12] + gunDir.x * tankMuzzleLength_,
						hull.m[13] + tankMuzzleHeight_ + gunDir.y * tankMuzzleLength_,
						hull.m[14] + gunDir.z * tankMuzzleLength_ };

					Shell shell{};
					shell.body = physics_.addSphere(
						muzzle, 0.3f, 10.0f, gunDir * 40.0f + mv::math::Vec3{ 0.0f, 1.5f, 0.0f });

					if (shell.body != mv::game::kInvalidBody)
						shells_.push_back(shell);

					mv::fx::ParticleSystem::Burst flash{};
					flash.position = muzzle;
					flash.direction = gunDir;
					flash.count = 16;
					flash.spread = 0.35f;
					flash.speed = 7.0f;
					flash.speedVariance = 3.0f;
					flash.life = 0.25f;
					flash.lifeVariance = 0.1f;
					flash.size = 0.22f;
					flash.gravityScale = 0.05f;
					flash.color = 0xFF60B0FFu;
					flash.intensity = 5.0f;

					// The flash IS light: the ambient has no business dimming it.
					flash.lit = 0.0f;

					particles_.emit(flash);

					audio_.play3d(soundImpact_, muzzle, 1.0f, 0.45f);
				}

				jumpQueued_ = false;
			}
			else
			{
				// Camera-relative WASD, character-turns-to-follow: the orbit camera
				// decides what "forward" means, and the avatar swings its own heading
				// towards wherever it is actually walking -- pressing A turns the fox
				// to the left and runs it there, while the camera stays put.
				const mv::math::Vec3 walkForward{ std::sin(cameraYaw_), 0.0f, -std::cos(cameraYaw_) };
				const mv::math::Vec3 walkRight{ std::cos(cameraYaw_), 0.0f, std::sin(cameraYaw_) };

				if (gameInput_.held(mv::game::EKey::eForward)) move = move + walkForward;
				if (gameInput_.held(mv::game::EKey::eBack)) move = move - walkForward;
				if (gameInput_.held(mv::game::EKey::eRight)) move = move + walkRight;
				if (gameInput_.held(mv::game::EKey::eLeft)) move = move - walkRight;

				// Turn the heading towards the walk direction, shortest way round,
				// with an exponential ease so a 180 is a swing rather than a snap.
				if (move.x * move.x + move.z * move.z > 1e-4f)
				{
					const mv::types::f32 targetYaw = std::atan2(move.x, -move.z);
					const mv::types::f32 delta = std::atan2(
						std::sin(targetYaw - characterYaw_), std::cos(targetYaw - characterYaw_));

					characterYaw_ += delta * (std::min)(deltaTime * 10.0f, 1.0f);
				}

				// The jump edge is latched, not read in place: most frames at high frame
				// rates drain no fixed step at all, and an edge consumed by no step is a
				// jump that silently never happened. The sound fires on the edge -- the
				// effort is now even if the physics of it waits for the next step.
				if (gameInput_.pressed(mv::game::EKey::eJump) && !jumpQueued_)
				{
					jumpQueued_ = true;

					if (player_.grounded())
						audio_.play(soundJump_, 0.6f);
				}

				gameClock_.tick(deltaTime);

				while (gameClock_.step())
				{
					// Steer before the step, read back after it: the capsule only knows
					// where it ended up once the world has had its say.
					player_.update(gameClock_.fixedDelta(), move, run, jumpQueued_, physics_, playerParams_);
					physics_.step(gameClock_.fixedDelta());
					player_.sync(physics_);

					jumpQueued_ = false;
				}
			}

			// The frame's collisions, turned into sound: strongest contact point,
			// volume from the impulse, a per-body cooldown so a box grinding down a
			// slope knocks occasionally instead of buzzing.
			contactEvents_.clear();
			physics_.takeContactEvents(contactEvents_);

			for (const mv::game::ContactEvent& event : contactEvents_)
			{
				// A shell landing hard scars the ground: a scorched circle in the
				// same imprint field the belts rut, uniform (no plate pattern) and
				// sized by how hard it came in. Bounces stamp smaller rings until
				// the impulse gate stops caring. Checked before the audio cooldown
				// -- a mark is not a sound.
				if (event.impulse > 40.0f && trackMarks_.isReady())
				{
					bool shellHit = false;

					for (const Shell& shell : shells_)
						shellHit |= shell.body == event.bodyA || shell.body == event.bodyB;

					if (shellHit)
					{
						const mv::types::f32 radius =
							std::clamp(0.9f + event.impulse * 0.002f, 0.9f, 2.2f);

						trackMarks_.addStamp(
							event.position.x, event.position.z,
							event.position.x, event.position.z,
							radius, 1.0f, 0.0f, 0.0f);
					}
				}

				const mv::types::u32 key =
					event.bodyA != mv::game::kInvalidBody ? event.bodyA : event.bodyB;

				if (key == mv::game::kInvalidBody)
					continue;

				const auto it = impactCooldowns_.find(key);

				if (it != impactCooldowns_.end() && audioClock_ - it->second < 0.15f)
					continue;

				impactCooldowns_[key] = audioClock_;

				const float volume = (std::min)(event.impulse / 18.0f, 1.0f);
				const float pitch = 0.85f + 0.3f * (float)(std::rand() % 100) / 100.0f;

				audio_.play3d(soundImpact_, event.position, volume, pitch);

				// A puff at the point of impact, scaled by how hard it landed.
				mv::fx::ParticleSystem::Burst puff{};
				puff.position = event.position;
				puff.direction = { 0.0f, 1.0f, 0.0f };
				puff.count = 6 + (mv::types::u32)((std::min)(event.impulse, 30.0f) * 0.4f);
				puff.spread = 0.75f;
				puff.speed = 2.0f;
				puff.speedVariance = 1.0f;
				puff.life = 0.5f;
				puff.lifeVariance = 0.2f;
				puff.size = 0.1f;
				puff.gravityScale = 0.6f;
				puff.color = 0xC8909CA8u;
				puff.intensity = 1.4f;

				particles_.emit(puff);
			}

			// The shells in flight: a short bright tracer each frame, and a quiet
			// removal once they have had their six seconds -- the impact itself
			// already spoke through the contact path.
			for (mv::types::u32 i = 0; i < (mv::types::u32)shells_.size();)
			{
				Shell& shell = shells_[i];
				shell.age += deltaTime;

				mv::math::Mat4 matrix;

				if (shell.age > 6.0f || !physics_.bodyMatrix(shell.body, matrix))
				{
					physics_.removeBody(shell.body);
					shells_[i] = shells_.back();
					shells_.pop_back();
					continue;
				}

				mv::fx::ParticleSystem::Burst tracer{};
				tracer.position = { matrix.m[12], matrix.m[13], matrix.m[14] };
				tracer.direction = { 0.0f, 1.0f, 0.0f };
				tracer.count = 2;
				tracer.spread = 1.0f;
				tracer.speed = 0.3f;
				tracer.speedVariance = 0.2f;
				tracer.life = 0.3f;
				tracer.lifeVariance = 0.1f;
				tracer.size = 0.14f;
				tracer.gravityScale = 0.0f;
				tracer.color = 0xFF70C0FFu;
				tracer.intensity = 4.0f;

				// Self-luminous, like the flash, and stretched along its flight:
				// a tracer that is not a streak is just a dot.
				tracer.lit = 0.0f;
				tracer.trail = 0.05f;

				particles_.emit(tracer);

				i++;
			}

			// Physics owns the transforms of everything it simulates; gameplay reads
			// them back so the UI and any logic see where things actually are. The
			// water crossing rides the same read-back: the old position is still in
			// the transform when the new one arrives, and a downward crossing of the
			// surface is a splash.
			world_.forEach([this](mv::game::EntityHandle, mv::game::Entity& entity)
			{
				if (entity.physicsBody == mv::game::kInvalidBody)
					return;

				mv::math::Mat4 matrix;
				if (physics_.bodyMatrix(entity.physicsBody, matrix))
				{
					const mv::math::Vec3 next{ matrix.m[12], matrix.m[13], matrix.m[14] };

					if (waterParams_.enabled &&
						entity.transform.position.y >= waterParams_.level &&
						next.y < waterParams_.level)
					{
						audio_.play3d(
							soundSplash_,
							{ next.x, waterParams_.level, next.z },
							0.9f,
							0.9f + 0.2f * (float)(std::rand() % 100) / 100.0f);

						// Spray off the surface where it went under.
						mv::fx::ParticleSystem::Burst spray{};
						spray.position = { next.x, waterParams_.level, next.z };
						spray.direction = { 0.0f, 1.0f, 0.0f };
						spray.count = 30;
						spray.spread = 0.5f;
						spray.speed = 4.0f;
						spray.speedVariance = 1.5f;
						spray.life = 0.8f;
						spray.lifeVariance = 0.3f;
						spray.size = 0.14f;
						spray.gravityScale = 1.0f;
						spray.color = 0xE6F0D8A8u;
						spray.intensity = 2.2f;

						// Falling droplets streak; the length rides their own speed.
						spray.trail = 0.03f;

						particles_.emit(spray);

						// And rings spreading from where it went under.
						water_.addRipple({ next.x, waterParams_.level, next.z }, 1.4f, 0.35f);
					}

					entity.transform.position = next;
				}
			});

			// Feet: a step sound every stride's worth of ground actually covered, and
			// the landing on the airborne-to-grounded edge. Distance, not time -- a
			// run steps faster because it moves faster, for free.
			{
				const mv::math::Vec3 playerPosition = player_.position();

				if (player_.grounded())
				{
					const mv::types::f32 dx = playerPosition.x - prevPlayerPosition_.x;
					const mv::types::f32 dz = playerPosition.z - prevPlayerPosition_.z;

					footstepDistance_ += std::sqrt(dx * dx + dz * dz);

					if (footstepDistance_ > 2.2f)
					{
						footstepDistance_ = 0.0f;
						audio_.play(soundFootstep_, 0.45f,
							0.85f + 0.3f * (float)(std::rand() % 100) / 100.0f);

						// A pinch of dust at the heel.
						mv::fx::ParticleSystem::Burst dust{};
						dust.position = playerPosition;
						dust.direction = { 0.0f, 1.0f, 0.0f };
						dust.count = 4;
						dust.spread = 0.8f;
						dust.speed = 0.7f;
						dust.speedVariance = 0.3f;
						dust.life = 0.4f;
						dust.lifeVariance = 0.15f;
						dust.size = 0.07f;
						dust.gravityScale = 0.1f;
						dust.color = 0x788C96A0u;
						dust.intensity = 1.3f;

						// Kicked-up dust drifts and swirls instead of flying straight.
						dust.turbulence = 2.5f;
						dust.turbulenceFrequency = 2.0f;

						particles_.emit(dust);
					}

					if (!prevGrounded_)
						audio_.play(soundLand_, 0.7f);
				}
				else
				{
					footstepDistance_ = 0.0f;
				}

				// Wading: feet under the surface leave a wake. Driven by distance
				// like the footsteps, so standing in the shallows leaves the water
				// still, and a run churns it exactly as much faster as it moves.
				if (waterParams_.enabled && water_.ripplesReady() &&
					playerPosition.y < waterParams_.level)
				{
					const mv::types::f32 dx = playerPosition.x - prevPlayerPosition_.x;
					const mv::types::f32 dz = playerPosition.z - prevPlayerPosition_.z;

					wadeDistance_ += std::sqrt(dx * dx + dz * dz);

					if (wadeDistance_ > 0.7f)
					{
						wadeDistance_ = 0.0f;
						water_.addRipple(
							{ playerPosition.x, waterParams_.level, playerPosition.z },
							0.8f, 0.12f);
					}
				}
				else
				{
					wadeDistance_ = 0.0f;
				}

				prevGrounded_ = player_.grounded();
				prevPlayerPosition_ = playerPosition;
			}

			{
				mv::math::Vec3 eyeTarget = player_.eyePosition(gameClock_.alpha(), playerParams_);

				mv::math::Mat4 sightHull;

				if (drivenTank_ != mv::game::kInvalidBody && gunView_ &&
					physics_.bodyMatrix(drivenTank_, sightHull, gameClock_.alpha()))
				{
					// The gunner's sight: anchored at the TURRET RING, offset by
					// the view's YAW alone -- not the gun's direction, and not the
					// full pitched view either. Three lessons are baked in here: a
					// camera hung off the gun slides sideways while the turret
					// catches the mouse up (the view is instant, the traverse is
					// not); a camera based at the body centre leaves the gun's
					// plane as soon as the turret yaws, because that plane pivots
					// about the ring; and a camera offset along the PITCHED view
					// orbits the ring when looking up and down. Yaw carries the
					// position around the ring, pitch tilts in place -- the pitch
					// axis is the eye's own left-right line, like a head nodding.
					const mv::math::Vec3 flatForward{
						std::sin(cameraYaw_), 0.0f, -std::cos(cameraYaw_) };
					const mv::math::Vec3 right{
						std::cos(cameraYaw_), 0.0f, std::sin(cameraYaw_) };

					const mv::math::Vec3 ring = mv::math::transformPoint(
						sightHull, tankTurretPivot_ - propAssets_[kPropTank].center);

					cameraPosition_ = {
						ring.x + flatForward.x * tankSightDistance_ + right.x * tankSightSide_,
						ring.y + tankSightHeight_,
						ring.z + flatForward.z * tankSightDistance_ + right.z * tankSightSide_ };
				}
				else if (thirdPerson_)
				{
					// Look lower than the eyes: a fox-height target keeps the
					// camera down with the action instead of craning over it.
					eyeTarget.y -= playerParams_.eyeHeight - thirdPersonHeight_;

					// Hang the camera back along the view ray, so the avatar sits
					// centre frame, then keep it out of the hill behind.
					const mv::math::Vec3 look = mv::math::normalize({
						std::cos(cameraPitch_) * std::sin(cameraYaw_),
						std::sin(cameraPitch_),
						-std::cos(cameraPitch_) * std::cos(cameraYaw_) });

					mv::math::Vec3 camera = eyeTarget - look * thirdPersonDistance_;

					if (groundField_.valid())
					{
						const mv::types::f32 minY =
							groundField_.heightAt(camera.x, camera.z) + 0.5f;

						if (camera.y < minY)
							camera.y = minY;
					}

					cameraPosition_ = camera;
				}
				else
				{
					cameraPosition_ = eyeTarget;
				}
			}

			// The world's copy of the player follows the controller, which is the shape
			// everything else will use: gameplay writes transforms, rendering reads them.
			if (mv::game::Entity* entity = world_.get(playerEntity_))
			{
				entity->transform.position = player_.position();
				entity->transform.rotation.y = cameraYaw_;
			}

			const mv::math::Vec3 look = mv::math::normalize({
				std::cos(cameraPitch_) * std::sin(cameraYaw_),
				std::sin(cameraPitch_),
				-std::cos(cameraPitch_) * std::cos(cameraYaw_) });

			audio_.setListener(cameraPosition_, look);

			// The aim ray, every frame: one rayTest against everything at once --
			// terrain, thrown props, the water plane -- where the old heightfield
			// bisection could only ever answer for the ground.
			aimValid_ = physics_.isReady() &&
				physics_.raycast(cameraPosition_, look, 500.0f, aimHit_, true);

			// Interact: throw a prop. The whole module chain in one keypress -- input
			// edge, a Bullet rigid body, a world entity bound to it, and the prop pass
			// draws it with the body's own matrix from this frame on. E throws the
			// helmet as a convex hull of its own mesh; Q throws the crate as a box.
			const bool throwHelmet = gameInput_.pressed(mv::game::EKey::eInteract);
			const bool throwBox = gameInput_.pressed(mv::game::EKey::eAltInteract);

			if ((throwHelmet || throwBox) &&
				propRenderer_.isReady() && physics_.isReady())
			{
				// From the avatar's face in third person: the camera hangs metres
				// behind, and a crate born there would fly straight into the fox.
				const mv::math::Vec3 throwOrigin = thirdPerson_
					? player_.eyePosition(gameClock_.alpha(), playerParams_)
					: cameraPosition_;

				const mv::math::Vec3 spawn = throwOrigin + look * 1.5f;
				const mv::math::Vec3 velocity = look * 10.0f + mv::math::Vec3{ 0.0f, 2.5f, 0.0f };

				mv::game::BodyHandle body = mv::game::kInvalidBody;
				mv::types::u32 primitive = 0xFFFFFFFF;
				const char* name = "";

				if (throwHelmet && !helmetHullPoints_.empty())
				{
					body = physics_.addConvexHull(
						spawn,
						helmetHullPoints_.data(),
						(mv::types::u32)(helmetHullPoints_.size() / 3),
						3 * sizeof(mv::types::f32),
						3.0f,
						velocity);
					primitive = kPropHelmet;
					name = "Helmet";
				}
				else if (throwBox)
				{
					body = physics_.addBox(spawn, boxHalfExtents_, 2.0f, velocity);
					primitive = kPropBox;
					name = "Crate";
				}

				if (body != mv::game::kInvalidBody)
				{
					const mv::game::EntityHandle handle = world_.create(name);

					if (mv::game::Entity* prop = world_.get(handle))
					{
						prop->transform.position = spawn;
						prop->primitive = primitive;
						prop->physicsBody = body;
					}
				}
			}

			return;
		}
	}

	if (io.WantCaptureKeyboard)
		return;

	// Cycling the debug view from the keyboard beats hunting for the combo while flying.
	// Not Tab: ImGui claims that for focus navigation and would swallow it.
	if (ImGui::IsKeyPressed(ImGuiKey_V, false))
	{
		debugMode_ = (debugMode_ + 1) % kDebugModeCount;
	}

	// The A/B that matters for virtual texturing: with every page resident the image must
	// not change, and flipping it from the keyboard makes the difference easy to see.
	if (ImGui::IsKeyPressed(ImGuiKey_B, false))
	{
		vtEnabled_ = !vtEnabled_;
	}

	if (ImGui::IsKeyPressed(ImGuiKey_N, false))
	{
		shadowEnabled_ = !shadowEnabled_;
	}

	const mv::math::Vec3 forward = mv::math::normalize({
		std::cos(cameraPitch_) * std::sin(cameraYaw_),
		std::sin(cameraPitch_),
		-std::cos(cameraPitch_) * std::cos(cameraYaw_) });

	audio_.setListener(cameraPosition_, forward);

	const mv::math::Vec3 right = mv::math::normalize(mv::math::cross(forward, { 0.0f, 1.0f, 0.0f }));

	float speed = cameraSpeed_ * deltaTime;
	if (ImGui::IsKeyDown(ImGuiMod_Shift)) speed *= 5.0f;

	mv::math::Vec3 move{};
	if (ImGui::IsKeyDown(ImGuiKey_W)) move = move + forward;
	if (ImGui::IsKeyDown(ImGuiKey_S)) move = move - forward;
	if (ImGui::IsKeyDown(ImGuiKey_D)) move = move + right;
	if (ImGui::IsKeyDown(ImGuiKey_A)) move = move - right;
	if (ImGui::IsKeyDown(ImGuiKey_E)) move.y += 1.0f;
	if (ImGui::IsKeyDown(ImGuiKey_Q)) move.y -= 1.0f;

	if (mv::math::dot(move, move) > 0.0f)
	{
		cameraPosition_ = cameraPosition_ + mv::math::normalize(move) * speed;
	}
}

bool Engine::initializeSceneResources()
{
	// Physics first: it owns no GPU resources and everything later may want to hand it
	// colliders. The character capsule exists from the start; it only moves in play
	// mode, and the terrain body arrives before anything steps it.
	physics_.initialize();
	physics_.createCharacter(
		{ 0.0f, 400.0f, 0.0f },
		playerParams_.radius,
		playerParams_.height,
		playerParams_.stepHeight,
		playerParams_.gravity,
		playerParams_.maxSlopeNormalY);

	// Audio next, for the same reason: no GPU in sight, and the gameplay below wants
	// handles to hand out. The "assets" are synthesised right here -- see sound_synth.
	if (audio_.initialize())
	{
		const auto registerSound = [this](const std::vector<mv::types::f32>& samples)
		{
			return audio_.create(samples.data(), (mv::types::u32)samples.size());
		};

		soundImpact_ = registerSound(mv::game::synth::impact());
		soundSplash_ = registerSound(mv::game::synth::splash());
		soundFootstep_ = registerSound(mv::game::synth::footstep());
		soundJump_ = registerSound(mv::game::synth::jump());
		soundLand_ = registerSound(mv::game::synth::land());

		OutputDebugStringA("Audio: XAudio2, 5 synthesised sounds\n");
	}
	else
	{
		OutputDebugStringA("Audio: initialize FAILED (no output device?)\n");
	}

	// --- compute ---------------------------------------------------------------

	// First, because the loaders below want it. A failure here is not fatal: everything
	// that uses it falls back to the CPU path it had before.
	{
		const std::vector<mv::types::u32> mipgenCs = readShaderFile(useVulkan_ ? "mipgen.cs.spv" : "mipgen.cs.cso");

		if (!mipgenCs.empty())
		{
			mipGenerator_.initialize(rhi_, mipgenCs.data(), (mv::types::u32)(mipgenCs.size() * sizeof(mv::types::u32)));
		}

		OutputDebugStringA(mipGenerator_.isReady()
			? "Mip chains: compute\n"
			: "Mip chains: CPU (mipgen shader missing)\n");

		const std::vector<mv::types::u32> fillCs = readShaderFile(useVulkan_ ? "bufferfill.cs.spv" : "bufferfill.cs.cso");

		if (!fillCs.empty())
		{
			feedbackClear_.initialize(rhi_, fillCs.data(), (mv::types::u32)(fillCs.size() * sizeof(mv::types::u32)));
		}

		// The four terrain passes. All or nothing: a half-built chain would leave the
		// heightmap on the GPU and the mesh expecting it on the CPU.
		const std::vector<mv::types::u32> heightCs = readShaderFile(useVulkan_ ? "terrain_height.cs.spv" : "terrain_height.cs.cso");
		const std::vector<mv::types::u32> normaliseCs = readShaderFile(useVulkan_ ? "terrain_normalise.cs.spv" : "terrain_normalise.cs.cso");
		const std::vector<mv::types::u32> meshCs = readShaderFile(useVulkan_ ? "terrain_mesh.cs.spv" : "terrain_mesh.cs.cso");
		const std::vector<mv::types::u32> bakeCs = readShaderFile(useVulkan_ ? "terrain_bake.cs.spv" : "terrain_bake.cs.cso");

		if (!heightCs.empty() && !normaliseCs.empty() && !meshCs.empty() && !bakeCs.empty() && !fillCs.empty())
		{
			mv::compute::TerrainBuilder::Shaders shaders{};
			shaders.height = heightCs.data();       shaders.heightSize = (mv::types::u32)(heightCs.size() * sizeof(mv::types::u32));
			shaders.normalise = normaliseCs.data(); shaders.normaliseSize = (mv::types::u32)(normaliseCs.size() * sizeof(mv::types::u32));
			shaders.mesh = meshCs.data();           shaders.meshSize = (mv::types::u32)(meshCs.size() * sizeof(mv::types::u32));
			shaders.bake = bakeCs.data();           shaders.bakeSize = (mv::types::u32)(bakeCs.size() * sizeof(mv::types::u32));
			shaders.fill = fillCs.data();           shaders.fillSize = (mv::types::u32)(fillCs.size() * sizeof(mv::types::u32));

			terrainBuilder_.initialize(rhi_, shaders);
		}

		const std::vector<mv::types::u32> skyCs = readShaderFile(useVulkan_ ? "env_sky.cs.spv" : "env_sky.cs.cso");
		const std::vector<mv::types::u32> prefilterCs = readShaderFile(useVulkan_ ? "env_prefilter.cs.spv" : "env_prefilter.cs.cso");

		if (!skyCs.empty() && !prefilterCs.empty())
		{
			mv::compute::EnvironmentBaker::Shaders shaders{};
			shaders.sky = skyCs.data();             shaders.skySize = (mv::types::u32)(skyCs.size() * sizeof(mv::types::u32));
			shaders.prefilter = prefilterCs.data(); shaders.prefilterSize = (mv::types::u32)(prefilterCs.size() * sizeof(mv::types::u32));

			environmentBaker_.initialize(rhi_, shaders);
		}

		// --- clouds --------------------------------------------------------------

		const std::vector<mv::types::u32> cloudShapeCs = readShaderFile(useVulkan_ ? "cloud_shape.cs.spv" : "cloud_shape.cs.cso");
		const std::vector<mv::types::u32> cloudDetailCs = readShaderFile(useVulkan_ ? "cloud_detail.cs.spv" : "cloud_detail.cs.cso");
		const std::vector<mv::types::u32> cloudWeatherCs = readShaderFile(useVulkan_ ? "cloud_weather.cs.spv" : "cloud_weather.cs.cso");
		const std::vector<mv::types::u32> cloudMarchCs = readShaderFile(useVulkan_ ? "cloud_march.cs.spv" : "cloud_march.cs.cso");
		const std::vector<mv::types::u32> cloudShadowCs = readShaderFile(useVulkan_ ? "cloud_shadow.cs.spv" : "cloud_shadow.cs.cso");
		const std::vector<mv::types::u32> cloudCompositeVs = readShaderFile(useVulkan_ ? "cloud_composite.vs.spv" : "cloud_composite.vs.cso");
		const std::vector<mv::types::u32> cloudCompositePs = readShaderFile(useVulkan_ ? "cloud_composite.ps.spv" : "cloud_composite.ps.cso");

		if (!cloudShapeCs.empty() && !cloudDetailCs.empty() && !cloudWeatherCs.empty() &&
			!cloudMarchCs.empty() && !cloudShadowCs.empty() &&
			!cloudCompositeVs.empty() && !cloudCompositePs.empty())
		{
			mv::clouds::CloudRenderer::Shaders shaders{};
			shaders.shape = cloudShapeCs.data();          shaders.shapeSize = (mv::types::u32)(cloudShapeCs.size() * sizeof(mv::types::u32));
			shaders.detail = cloudDetailCs.data();        shaders.detailSize = (mv::types::u32)(cloudDetailCs.size() * sizeof(mv::types::u32));
			shaders.weather = cloudWeatherCs.data();      shaders.weatherSize = (mv::types::u32)(cloudWeatherCs.size() * sizeof(mv::types::u32));
			shaders.march = cloudMarchCs.data();          shaders.marchSize = (mv::types::u32)(cloudMarchCs.size() * sizeof(mv::types::u32));
			shaders.shadow = cloudShadowCs.data();        shaders.shadowSize = (mv::types::u32)(cloudShadowCs.size() * sizeof(mv::types::u32));
			shaders.compositeVs = cloudCompositeVs.data(); shaders.compositeVsSize = (mv::types::u32)(cloudCompositeVs.size() * sizeof(mv::types::u32));
			shaders.compositePs = cloudCompositePs.data(); shaders.compositePsSize = (mv::types::u32)(cloudCompositePs.size() * sizeof(mv::types::u32));

			if (clouds_.initialize(rhi_, shaders, mv::post::kChainFormat))
			{
				clouds_.resize(width_, height_);
				clouds_.bake(cloudParams_);

				char message[128];
				sprintf_s(message, "Clouds: %u^3 shape, %u^3 detail, %u^2 weather, baked in %.0f ms\n",
					mv::clouds::kShapeSize, mv::clouds::kDetailSize, mv::clouds::kWeatherSize,
					clouds_.lastBakeMilliseconds());

				OutputDebugStringA(message);
			}
		}

		// --- water ---------------------------------------------------------------

		const std::vector<mv::types::u32> waterVs = readShaderFile(useVulkan_ ? "water.vs.spv" : "water.vs.cso");
		const std::vector<mv::types::u32> waterPs = readShaderFile(useVulkan_ ? "water.ps.spv" : "water.ps.cso");
		const std::vector<mv::types::u32> waterSsrCs = readShaderFile(useVulkan_ ? "water_ssr.cs.spv" : "water_ssr.cs.cso");
		const std::vector<mv::types::u32> waterGrabCs = readShaderFile(useVulkan_ ? "water_grab.cs.spv" : "water_grab.cs.cso");
		const std::vector<mv::types::u32> rippleInjectCs = readShaderFile(useVulkan_ ? "ripple_inject.cs.spv" : "ripple_inject.cs.cso");
		const std::vector<mv::types::u32> rippleStepCs = readShaderFile(useVulkan_ ? "ripple_step.cs.spv" : "ripple_step.cs.cso");

		if (!waterVs.empty() && !waterPs.empty() && !waterSsrCs.empty() && !waterGrabCs.empty())
		{
			mv::water::WaterSurface::Shaders shaders{};
			shaders.vs = waterVs.data(); shaders.vsSize = (mv::types::u32)(waterVs.size() * sizeof(mv::types::u32));
			shaders.ps = waterPs.data(); shaders.psSize = (mv::types::u32)(waterPs.size() * sizeof(mv::types::u32));
			shaders.ssr = waterSsrCs.data(); shaders.ssrSize = (mv::types::u32)(waterSsrCs.size() * sizeof(mv::types::u32));
			shaders.grab = waterGrabCs.data(); shaders.grabSize = (mv::types::u32)(waterGrabCs.size() * sizeof(mv::types::u32));

			// The interactive ripples ride along when their shaders exist; the
			// surface draws (flat) without them.
			if (!rippleInjectCs.empty() && !rippleStepCs.empty())
			{
				shaders.rippleInject = rippleInjectCs.data();
				shaders.rippleInjectSize = (mv::types::u32)(rippleInjectCs.size() * sizeof(mv::types::u32));
				shaders.rippleStep = rippleStepCs.data();
				shaders.rippleStepSize = (mv::types::u32)(rippleStepCs.size() * sizeof(mv::types::u32));
			}

			if (water_.initialize(rhi_, shaders, mv::post::kChainFormat))
			{
				water_.resize(width_, height_);

				// The waterline and the terrain's sand band are the same line, so the shore
				// material follows the surface rather than being placed near it.
				waterParams_.level = terrainDesc_.waterHeight;

				OutputDebugStringA(water_.ripplesReady()
					? "Water: analytic plane, gradient-noise waves, SSR + cube reflection, grab refraction, interactive ripples\n"
					: "Water: analytic plane, gradient-noise waves, SSR + cube reflection, grab refraction (no ripple shaders)\n");
			}
		}

	}

	// --- velocity target ------------------------------------------------------

	mv::rhi::TextureDesc velocityDesc{};
	velocityDesc.width = width_;
	velocityDesc.height = height_;
	velocityDesc.depth = 1;
	velocityDesc.usage = mv::rhi::ETextureUsage::eColorAttachment | mv::rhi::ETextureUsage::eSampled;
	velocityDesc.mipLevels = 1;
	velocityDesc.format = kVelocityFormat;
	velocityDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalImage;

	velocityTexture_ = rhi_->createTexture(velocityDesc);

	// Owned here rather than left to the graph. A graph transient is handed back at its
	// last use and re-acquired the next frame, so its handle alternates between the frames
	// in flight -- and anything naming it in a descriptor would have to rewrite that
	// descriptor every frame, while frames still reading it are in flight.
	mv::rhi::TextureDesc depthDesc{};
	depthDesc.width = width_;
	depthDesc.height = height_;
	depthDesc.depth = 1;
	depthDesc.usage = mv::rhi::ETextureUsage::eDepthStencilAttachment | mv::rhi::ETextureUsage::eSampled;
	depthDesc.mipLevels = 1;
	depthDesc.format = mv::rhi::ETextureFormat::eD32_SFLOAT;
	depthDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalImage;

	sceneDepthTexture_ = rhi_->createTexture(depthDesc);

	// --- material system ------------------------------------------------------

	const std::vector<mv::types::u32> vsCode = readShaderFile(useVulkan_ ? "model.vs.spv" : "model.vs.cso");
	const std::vector<mv::types::u32> psCode = readShaderFile(useVulkan_ ? "model.ps.spv" : "model.ps.cso");

	if (vsCode.empty() || psCode.empty())
		return false;

	const mv::material::MaterialSystem::ShaderCode vs{ vsCode.data(), (mv::types::u32)(vsCode.size() * sizeof(mv::types::u32)) };
	const mv::material::MaterialSystem::ShaderCode ps{ psCode.data(), (mv::types::u32)(psCode.size() * sizeof(mv::types::u32)) };

	if (!materialSystem_.initialize(rhi_, vs, ps, { mv::post::kChainFormat, kVelocityFormat }, mv::rhi::ETextureFormat::eD32_SFLOAT))
		return false;

	// --- fog ------------------------------------------------------------------

	// After the material system, not beside the other effect loaders: the shaft march
	// borrows the scene and bindless layouts, and those do not exist until the material
	// system has built them. Initialising from an INVALID_HANDLE layout is how this block
	// spent an afternoon silently disabled.
	{
		const std::vector<mv::types::u32> fogVs = readShaderFile(useVulkan_ ? "fog.vs.spv" : "fog.vs.cso");
		const std::vector<mv::types::u32> fogPs = readShaderFile(useVulkan_ ? "fog.ps.spv" : "fog.ps.cso");

		if (!fogVs.empty() && !fogPs.empty())
		{
			mv::fog::HeightFog::Shaders shaders{};
			shaders.vs = fogVs.data(); shaders.vsSize = (mv::types::u32)(fogVs.size() * sizeof(mv::types::u32));
			shaders.ps = fogPs.data(); shaders.psSize = (mv::types::u32)(fogPs.size() * sizeof(mv::types::u32));

			if (fog_.initialize(rhi_, shaders, mv::post::kChainFormat,
				materialSystem_.sceneLayout(), materialSystem_.bindlessLayout()))
			{
				OutputDebugStringA("Fog: depth-based exponential height profile, additive light shafts\n");
			}
			else
			{
				OutputDebugStringA("Fog: initialize FAILED\n");
			}
		}
	}

	// --- grass ----------------------------------------------------------------

	{
		const std::vector<mv::types::u32> grassVs = readShaderFile(useVulkan_ ? "grass.vs.spv" : "grass.vs.cso");
		const std::vector<mv::types::u32> grassPs = readShaderFile(useVulkan_ ? "grass.ps.spv" : "grass.ps.cso");
		const std::vector<mv::types::u32> grassCullCs = readShaderFile(useVulkan_ ? "grass_cull.cs.spv" : "grass_cull.cs.cso");
		const std::vector<mv::types::u32> grassResetCs = readShaderFile(useVulkan_ ? "grass_reset.cs.spv" : "grass_reset.cs.cso");

		if (!grassVs.empty() && !grassPs.empty() && !grassCullCs.empty() && !grassResetCs.empty())
		{
			mv::grass::GrassField::Shaders shaders{};
			shaders.vs = grassVs.data(); shaders.vsSize = (mv::types::u32)(grassVs.size() * sizeof(mv::types::u32));
			shaders.ps = grassPs.data(); shaders.psSize = (mv::types::u32)(grassPs.size() * sizeof(mv::types::u32));
			shaders.cull = grassCullCs.data(); shaders.cullSize = (mv::types::u32)(grassCullCs.size() * sizeof(mv::types::u32));
			shaders.reset = grassResetCs.data(); shaders.resetSize = (mv::types::u32)(grassResetCs.size() * sizeof(mv::types::u32));

			// The same targets the geometry passes write: colour, velocity, depth.
			if (grass_.initialize(rhi_, shaders,
				{ mv::post::kChainFormat, kVelocityFormat },
				mv::rhi::ETextureFormat::eD32_SFLOAT,
				materialSystem_.sceneLayout(), materialSystem_.bindlessLayout()))
			{
				OutputDebugStringA("Grass: GPU frustum cull, indirect draw\n");
			}
			else
			{
				OutputDebugStringA("Grass: initialize FAILED\n");
			}
		}
	}

	// --- track marks ----------------------------------------------------------

	// Before the visibility buffer set and the first setHeightField: both bind the
	// field, and the module keeps a zeroed buffer alive even when its shaders are
	// missing, so those bindings are safe either way.
	{
		const std::vector<mv::types::u32> stampCs = readShaderFile(useVulkan_ ? "track_stamp.cs.spv" : "track_stamp.cs.cso");
		const std::vector<mv::types::u32> fadeCs = readShaderFile(useVulkan_ ? "track_fade.cs.spv" : "track_fade.cs.cso");

		mv::fx::TrackMarks::Shaders shaders{};
		if (!stampCs.empty()) { shaders.stamp = stampCs.data(); shaders.stampSize = (mv::types::u32)(stampCs.size() * sizeof(mv::types::u32)); }
		if (!fadeCs.empty()) { shaders.fade = fadeCs.data(); shaders.fadeSize = (mv::types::u32)(fadeCs.size() * sizeof(mv::types::u32)); }

		if (trackMarks_.initialize(rhi_, shaders))
		{
			OutputDebugStringA("Track marks: world-torus imprint field, stamped by the belts\n");
		}
		else
		{
			OutputDebugStringA("Track marks: initialize FAILED (field stays blank)\n");
		}

		if (trackMarks_.field() != mv::INVALID_HANDLE)
		{
			grass_.setTrackField(
				trackMarks_.field(),
				mv::fx::TrackMarks::kResolution * mv::fx::TrackMarks::kResolution);
		}
	}

	// --- virtual textures -----------------------------------------------------

	// Before the scene bind groups, because they carry its two buffers and the pages
	// themselves are not needed until the model is loaded.
	if (!virtualTextures_.initialize(rhi_, materialSystem_))
		return false;

	// --- per-frame scene buffers ----------------------------------------------

	const mv::types::u32 framesInFlight = rhi_->framesInFlight();
	sceneBuffers_.resize(framesInFlight);
	sceneBindGroups_.resize(framesInFlight);

	for (mv::types::u32 i = 0; i < framesInFlight; i++)
	{
		mv::rhi::BufferDesc sceneDesc{};
		// Large enough for the four cascade matrices and the nine irradiance coefficients.
		// It must not be smaller than SceneConstants: writeBuffer does not bounds check, and
		// on Vulkan the overflow lands in whatever buffer was suballocated next.
		sceneDesc.size = kSceneConstantsSize;
		sceneDesc.usage = mv::rhi::EBufferUsage::eUniform;
		sceneDesc.memoryType = mv::rhi::EMemoryType::eHostVisibleBuffer;

		sceneBuffers_[i] = rhi_->createBuffer(sceneDesc);

		mv::rhi::BindGroupDesc groupDesc{};
		groupDesc.layout = materialSystem_.sceneLayout();
		groupDesc.uniformBuffers.push_back({ .binding = 0, .buffer = sceneBuffers_[i], .offset = 0, .range = kSceneConstantsSize });
		groupDesc.storageBuffers.push_back({
			.binding = 1, .buffer = virtualTextures_.infoBuffer(), .offset = 0,
			.stride = sizeof(mv::vt::GpuVirtualTextureInfo), .count = mv::vt::kMaxVirtualTextures });
		groupDesc.storageBuffers.push_back({
			.binding = 2, .buffer = virtualTextures_.pageTableBuffer(), .offset = 0,
			.stride = sizeof(mv::types::u32), .count = mv::vt::kMaxPageTableEntries });

		// Binding 3, the shadow atlas, is filled in once the map exists. The comparison
		// sampler can be set now: it depends on nothing.
		groupDesc.samplers.push_back({
			.binding = 4,
			.sampler = {
				.filter = mv::rhi::EFilterMode::eLinear,
				.address = mv::rhi::EAddressMode::eClampToEdge,
				.compareEnable = true,
				.compareOp = mv::rhi::ECompareOp::eLessEqual },
			.arrayIndex = 0 });

		sceneBindGroups_[i] = rhi_->createBindGroup(groupDesc);
	}

	// --- model ----------------------------------------------------------------

	char modulePath[MAX_PATH]{};
	GetModuleFileNameA(nullptr, modulePath, MAX_PATH);
	std::string exeDir = modulePath;
	const size_t slash = exeDir.find_last_of('\\');
	exeDir = (slash == std::string::npos) ? std::string() : exeDir.substr(0, slash + 1);

	// The virtual texture system slices pages out of the decoded source, long after the
	// upload, so the loader has to keep them rather than freeing them per texture.
	gltfLoader_.setRetainSources(true);

	if (!gltfLoader_.load(rhi_, materialSystem_, exeDir + modelPath_, model_))
	{
		OutputDebugStringA("Failed to load model\n");
		return false;
	}

	for (const auto& source : gltfLoader_.textureSources())
	{
		virtualTextures_.add(source);
	}

	virtualTextures_.finalize();
	gltfLoader_.releaseSources();

	// --- props ----------------------------------------------------------------

	// The models entities stand in the world as. Loaded after the virtual textures are
	// finalised for the same reason the terrain is: an unregistered bindless slot reads a
	// zero level count, which is exactly the sample-directly path.
	gltfLoader_.setRetainSources(false);

	// Geometry retained on the CPU: the physics shapes are measured off the render
	// meshes themselves -- the helmet's convex hull from its vertices, the box's half
	// extents from its bounds -- instead of hand-typed numbers drifting out of sync.
	gltfLoader_.setRetainGeometry(true);

	const bool helmetLoaded = gltfLoader_.load(
		rhi_, materialSystem_, exeDir + "assets\\models\\DamagedHelmet.glb", propAssets_[kPropHelmet].model);

	const bool boxLoaded = gltfLoader_.load(
		rhi_, materialSystem_, exeDir + "assets\\models\\BoxTextured.glb", propAssets_[kPropBox].model);

	// The tank visual comes through the asset seam: the placeholder boxes, or --
	// behind kUseTankModelFile -- the Tiger (converted offline from the supplied
	// tiger_tank.3DS; see assets/models/tiger). The 3DS is authored Z-up with
	// the length down +Y in 275 units, so a baked rotation turns it upright and
	// gun-forward along -X, and the scale makes it a Tiger's 8.4 metres. The
	// metallic override stays on for it and the decorations below.
	gltfLoader_.setMetallicOverride(0.0f);

	// The editor's sidecar, when someone has wired the model up by hand there,
	// carries the import transform and every role assignment; without it the
	// measured tiger defaults and the name heuristics below still apply.
	//
	// The editor saves next to the SOURCE asset, two levels above the exe; the
	// copy beside the exe only refreshes on a build. Preferring the source one
	// makes edit-save-run work without rebuilding.
	const std::string tankModelPath = exeDir + "assets\\models\\tiger\\tiger.gltf";
	const std::string tankMetaSource = exeDir + "..\\..\\assets\\models\\tiger\\tiger.gltf.tankmeta";

	TankImportMeta tankMeta{};
	bool tankHasMeta = false;

	if (kUseTankModelFile)
	{
		if (loadTankMeta(tankMetaSource, tankMeta))
		{
			tankHasMeta = true;
			OutputDebugStringA("Tank meta: source tree sidecar\n");
		}
		else if (loadTankMeta(tankModelPath + ".tankmeta", tankMeta))
		{
			tankHasMeta = true;
			OutputDebugStringA("Tank meta: deployed sidecar\n");
		}
	}

	if (tankHasMeta)
	{
		gltfLoader_.setLoadRotation(tankMeta.rotation);
		gltfLoader_.setLoadScale(tankMeta.scale);
	}
	else
	{
		// The 3DS root matrix already made it Y-up with the length down Z, so
		// only a yaw remains: (x, y, z) source -> (-z, y, x). Measured off the
		// turret vertices: this is the orientation that puts the barrel down -X,
		// where the drive code expects "forward" to be.
		mv::math::Mat4 rotation = mv::math::Mat4::identity();
		rotation.m[0] = 0.0f; rotation.m[1] = 0.0f; rotation.m[2] = 1.0f;
		rotation.m[4] = 0.0f; rotation.m[5] = 1.0f; rotation.m[6] = 0.0f;
		rotation.m[8] = -1.0f; rotation.m[9] = 0.0f; rotation.m[10] = 0.0f;

		gltfLoader_.setLoadRotation(rotation);
		gltfLoader_.setLoadScale(0.0246f);
	}

	bool tankLoaded = kUseTankModelFile && gltfLoader_.load(
		rhi_, materialSystem_, tankModelPath, propAssets_[kPropTank].model);

	// The fallback: a tank built in code, every part its own primitive with a
	// role already painted -- which is what lets the gun actually elevate,
	// where the merged Tiger mesh keeps its barrel welded to the turret. It
	// stands in whenever the file is missing, and kPreferFallbackTank swaps it
	// in outright.
	constexpr bool kPreferFallbackTank = true;

	if (!tankLoaded || kPreferFallbackTank)
	{
		if (buildFallbackTank(rhi_, materialSystem_, propAssets_[kPropTank].model, tankMeta))
		{
			tankLoaded = true;
			tankHasMeta = true;
			OutputDebugStringA("Tank: procedural fallback model (separated gun group)\n");
		}
	}

	gltfLoader_.setLoadRotation(mv::math::Mat4::identity());

	gltfLoader_.setLoadScale(1.0f);
	gltfLoader_.setRetainGeometry(false);

	// The decorations (all CC0, Quaternius, via poly.pizza): a textured tree at
	// its authored size, and a pine and a rock cluster that need the same baked
	// rescale as the tank -- the pine up a little, the pebble-sized rocks a lot.
	gltfLoader_.load(rhi_, materialSystem_, exeDir + "assets\\models\\Tree.glb", propAssets_[kPropTree].model);

	gltfLoader_.setLoadScale(1.5f);
	gltfLoader_.load(rhi_, materialSystem_, exeDir + "assets\\models\\PineTree.glb", propAssets_[kPropPine].model);

	gltfLoader_.setLoadScale(7.0f);
	gltfLoader_.load(rhi_, materialSystem_, exeDir + "assets\\models\\Rocks.glb", propAssets_[kPropRock].model);

	gltfLoader_.setLoadScale(1.0f);
	gltfLoader_.setMetallicOverride(-1.0f);

	for (PropAsset& asset : propAssets_)
	{
		asset.center = (asset.model.boundsMin + asset.model.boundsMax) * 0.5f;
	}

	if (helmetLoaded)
	{
		// The hull points are centred here, once: the body's origin is the shape's
		// middle, and the draw matrix undoes the same centre, so the two stay honest.
		const auto& vertices = propAssets_[kPropHelmet].model.cpuVertices;
		const mv::math::Vec3 center = propAssets_[kPropHelmet].center;

		helmetHullPoints_.reserve(vertices.size() * 3);

		for (const auto& vertex : vertices)
		{
			helmetHullPoints_.push_back(vertex.position[0] - center.x);
			helmetHullPoints_.push_back(vertex.position[1] - center.y);
			helmetHullPoints_.push_back(vertex.position[2] - center.z);
		}

		propAssets_[kPropHelmet].model.cpuVertices.clear();
		propAssets_[kPropHelmet].model.cpuVertices.shrink_to_fit();
	}

	if (boxLoaded)
	{
		const mv::asset::Model& box = propAssets_[kPropBox].model;

		boxHalfExtents_ = (box.boundsMax - box.boundsMin) * 0.5f;

		propAssets_[kPropBox].model.cpuVertices.clear();
		propAssets_[kPropBox].model.cpuVertices.shrink_to_fit();
	}

	if (tankLoaded)
	{
		const mv::asset::Model& tank = propAssets_[kPropTank].model;

		tankHalfExtents_ = (tank.boundsMax - tank.boundsMin) * 0.5f;

		// Split the model at the turret ring: everything whose own bounds sit in
		// the upper part of the hull is turret and gun, and rotates with the aim.
		// Height, not mesh names -- the loader kept no names, and it kept bounds.
		{
			const mv::types::f32 threshold =
				tank.boundsMin.y + (tank.boundsMax.y - tank.boundsMin.y) * 0.55f;

			mv::math::Vec3 pivotSum{ 0.0f, 0.0f, 0.0f };

			for (mv::types::u32 i = 0; i < (mv::types::u32)tank.primitives.size(); i++)
			{
				const auto& primitive = tank.primitives[i];
				const mv::math::Vec3 center = (primitive.boundsMin + primitive.boundsMax) * 0.5f;

				if (center.y > threshold)
				{
					tankTurretPrims_.push_back(i);
					pivotSum = pivotSum + center;
				}
				else
				{
					tankHullPrims_.push_back(i);
				}
			}

			if (!tankTurretPrims_.empty())
			{
				tankTurretPivot_ = pivotSum * (1.0f / (mv::types::f32)tankTurretPrims_.size());

				// The gun barrel drags the bounds centre forward of the ring, so the
				// pivot orbits instead of spinning. Estimate the ring from the shape
				// instead: a turret is about as round as it is wide, so its axis
				// stands half a width in from the rear edge (-X is forward here).
				mv::math::Vec3 turretMin{ 1e30f, 1e30f, 1e30f };
				mv::math::Vec3 turretMax{ -1e30f, -1e30f, -1e30f };

				for (const mv::types::u32 index : tankTurretPrims_)
				{
					const auto& primitive = tank.primitives[index];
					turretMin.x = (std::min)(turretMin.x, primitive.boundsMin.x);
					turretMin.z = (std::min)(turretMin.z, primitive.boundsMin.z);
					turretMax.x = (std::max)(turretMax.x, primitive.boundsMax.x);
					turretMax.z = (std::max)(turretMax.z, primitive.boundsMax.z);
				}

				const mv::types::f32 width = turretMax.z - turretMin.z;

				tankTurretPivot_.x = turretMax.x - width * 0.5f;
				tankTurretPivot_.z = (turretMin.z + turretMax.z) * 0.5f;
			}

			// For the Tiger specifically, the ring was measured off the turret
			// vertices (centroid of the wide lower band): more exact than the
			// half-a-width heuristic above.
			tankTurretPivot_ = { 12.47f, 2.2f, 0.48f };
		}

		// Wheels and tracks, picked out by the node names the loader now keeps.
		// Wheels spin about their own axles; tracks crawl their uvs. Both leave
		// the hull list so they are not drawn twice on the driven tank.
		{
			std::vector<mv::types::u32> stillHull;

			for (const mv::types::u32 index : tankHullPrims_)
			{
				const auto& primitive = tank.primitives[index];

				const bool wheel =
					primitive.name.rfind("Wheel", 0) == 0 ||
					primitive.name.rfind("Drive_spro", 0) == 0;
				const bool track = primitive.name.rfind("Tracks", 0) == 0;

				if (wheel)
				{
					tankWheelPrims_.push_back(index);
					tankWheelCenters_.push_back(
						(primitive.boundsMin + primitive.boundsMax) * 0.5f);
				}
				else if (track)
				{
					tankTrackPrims_.push_back(index);
				}
				else
				{
					stillHull.push_back(index);
				}
			}

			tankHullPrims_ = stillHull;

			if (!tankWheelPrims_.empty())
			{
				// The average wheel's radius, off its own bounds.
				mv::types::f32 radiusSum = 0.0f;

				for (const mv::types::u32 index : tankWheelPrims_)
				{
					const auto& primitive = tank.primitives[index];
					radiusSum += (primitive.boundsMax.y - primitive.boundsMin.y) * 0.5f;
				}

				tankWheelRadius_ = (std::max)(
					radiusSum / (mv::types::f32)tankWheelPrims_.size(), 0.1f);
			}
		}

		// This model's muzzle, measured off the barrel tip.
		tankMuzzleHeight_ = 0.7f;
		tankMuzzleLength_ = 4.4f;

		// Hand-painted roles beat every heuristic above: the editor's sidecar
		// names each primitive's job outright, plus the ring and the muzzle it
		// placed in the very space this model just loaded into. Primitives
		// marked "ignore" join no list and simply are not part of the tank.
		if (tankHasMeta && tankMeta.roles.size() == tank.primitives.size())
		{
			tankHullPrims_.clear();
			tankTurretPrims_.clear();
			tankWheelPrims_.clear();
			tankWheelCenters_.clear();
			tankSprocketPrims_.clear();
			tankSprocketCenters_.clear();
			tankIdlerPrims_.clear();
			tankIdlerCenters_.clear();
			tankTrackPrims_.clear();
			tankBarrelPrims_.clear();
			tankMantletPrims_.clear();
			tankLinkTemplatePrim_ = -1;

			for (mv::types::u32 i = 0; i < (mv::types::u32)tank.primitives.size(); i++)
			{
				const mv::math::Vec3 mid =
					(tank.primitives[i].boundsMin + tank.primitives[i].boundsMax) * 0.5f;

				switch (tankMeta.roles[i])
				{
				case 2: tankTurretPrims_.push_back(i); break;
				case 3:
					tankWheelPrims_.push_back(i);
					tankWheelCenters_.push_back(mid);
					break;
				case 4: tankTrackPrims_.push_back(i); break;
				case 5: break;
				case 6:
					// The belt's instanced link; the first marked wins, and it
					// draws only as the belt, never in place.
					if (tankLinkTemplatePrim_ < 0)
						tankLinkTemplatePrim_ = (int)i;
					break;
				case 7:
					// Drive sprocket: hull-fixed, its own radius, its own spin.
					tankSprocketPrims_.push_back(i);
					tankSprocketCenters_.push_back(mid);
					break;
				case 8:
					// Idler: same treatment as the sprocket, tracked separately
					// so its radius can differ.
					tankIdlerPrims_.push_back(i);
					tankIdlerCenters_.push_back(mid);
					break;
				case 9: tankBarrelPrims_.push_back(i); break;
				case 10: tankMantletPrims_.push_back(i); break;
				default: tankHullPrims_.push_back(i); break;
				}
			}

			// The gun's elevation pivot: the mantlet is the trunnion housing, so
			// its bounds centre is the axis; with only a barrel to go on, the
			// breech end (the gun points down -X, so max X) stands in.
			{
				const std::vector<mv::types::u32>& pivotPrims =
					!tankMantletPrims_.empty() ? tankMantletPrims_ : tankBarrelPrims_;

				if (!pivotPrims.empty())
				{
					mv::math::Vec3 lo{ 1e9f, 1e9f, 1e9f };
					mv::math::Vec3 hi{ -1e9f, -1e9f, -1e9f };

					for (const mv::types::u32 p : pivotPrims)
					{
						const auto& prim = tank.primitives[p];
						lo.x = (std::min)(lo.x, prim.boundsMin.x); hi.x = (std::max)(hi.x, prim.boundsMax.x);
						lo.y = (std::min)(lo.y, prim.boundsMin.y); hi.y = (std::max)(hi.y, prim.boundsMax.y);
						lo.z = (std::min)(lo.z, prim.boundsMin.z); hi.z = (std::max)(hi.z, prim.boundsMax.z);
					}

					tankGunPivot_ = !tankMantletPrims_.empty()
						? mv::math::Vec3{ (lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f }
						: mv::math::Vec3{ hi.x, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f };
				}
			}

			// The gunner's sight, when the editor placed it. The side offset is
			// only meaningful when the file carried a sight line at all.
			if (tankMeta.sightHeight >= 0.0f)
			{
				tankSightHeight_ = tankMeta.sightHeight;
				tankSightSide_ = tankMeta.sightSide;
			}
			if (tankMeta.sightDistance >= 0.0f) tankSightDistance_ = tankMeta.sightDistance;

			// Belt tuning: only the keys the file actually carried.
			if (tankMeta.trackPitch > 0.0f) tankTrackTuning_.pitch = tankMeta.trackPitch;
			if (tankMeta.beltClearance >= 0.0f) tankTrackTuning_.clearance = tankMeta.beltClearance;
			if (tankMeta.linkFill > 0.0f) tankTrackTuning_.linkFill = tankMeta.linkFill;
			if (tankMeta.linkThickness > 0.0f) tankTrackTuning_.linkThickness = tankMeta.linkThickness;
			if (tankMeta.trackWidth > 0.0f) tankTrackTuning_.trackWidth = tankMeta.trackWidth;
			if (tankMeta.trackColor[0] >= 0.0f)
			{
				tankTrackTuning_.color[0] = tankMeta.trackColor[0];
				tankTrackTuning_.color[1] = tankMeta.trackColor[1];
				tankTrackTuning_.color[2] = tankMeta.trackColor[2];
			}
			tankTrackTuning_.beltPoints = tankMeta.beltPoints;

			// Each wheel family's radius off its own bounds: the belt fit and
			// the spin rates use these per group.
			auto groupRadius = [&](const std::vector<mv::types::u32>& prims, mv::types::f32 fallback)
			{
				if (prims.empty())
					return fallback;

				mv::types::f32 sum = 0.0f;

				for (const mv::types::u32 index : prims)
					sum += (tank.primitives[index].boundsMax.y - tank.primitives[index].boundsMin.y) * 0.5f;

				return (std::max)(sum / (mv::types::f32)prims.size(), 0.1f);
			};

			tankWheelRadius_ = groupRadius(tankWheelPrims_, tankWheelRadius_);
			tankSprocketRadius_ = groupRadius(tankSprocketPrims_, tankWheelRadius_);
			tankIdlerRadius_ = groupRadius(tankIdlerPrims_, tankWheelRadius_);

			if (tankMeta.hasPivot)
				tankTurretPivot_ = tankMeta.turretPivot;

			tankMuzzleHeight_ = tankMeta.muzzleHeight;
			tankMuzzleLength_ = tankMeta.muzzleLength;

			OutputDebugStringA("Tank: roles from tankmeta sidecar\n");
		}

		char message[160];
		sprintf_s(message, "Tank: %.1f x %.1f x %.1f m, %u turret / %u hull prims (tiger.gltf)\n",
			tankHalfExtents_.x * 2.0f, tankHalfExtents_.y * 2.0f, tankHalfExtents_.z * 2.0f,
			(mv::types::u32)tankTurretPrims_.size(), (mv::types::u32)tankHullPrims_.size());
		OutputDebugStringA(message);
	}
	else if (buildBoxTank())
	{
		OutputDebugStringA("Tank: placeholder boxes (swap in a bespoke model via the asset seam)\n");
	}

	buildTankCollisionParts();
	buildTrackLinks();

	// The CPU copies fed the collision split and the link-template lift above;
	// nothing needs them at runtime.
	propAssets_[kPropTank].model.cpuVertices.clear();
	propAssets_[kPropTank].model.cpuVertices.shrink_to_fit();
	propAssets_[kPropTank].model.cpuIndices.clear();
	propAssets_[kPropTank].model.cpuIndices.shrink_to_fit();

	if (helmetLoaded || boxLoaded)
	{
		const std::vector<mv::types::u32> propVs = readShaderFile(useVulkan_ ? "prop.vs.spv" : "prop.vs.cso");
		const std::vector<mv::types::u32> propPs = readShaderFile(useVulkan_ ? "prop.ps.spv" : "prop.ps.cso");
		const std::vector<mv::types::u32> propShadowVs = readShaderFile(useVulkan_ ? "shadow_prop.vs.spv" : "shadow_prop.vs.cso");
		const std::vector<mv::types::u32> propShadowPs = readShaderFile(useVulkan_ ? "shadow_prop.ps.spv" : "shadow_prop.ps.cso");

		if (!propVs.empty() && !propPs.empty())
		{
			mv::props::PropRenderer::Shaders shaders{};
			shaders.vs = propVs.data(); shaders.vsSize = (mv::types::u32)(propVs.size() * sizeof(mv::types::u32));
			shaders.ps = propPs.data(); shaders.psSize = (mv::types::u32)(propPs.size() * sizeof(mv::types::u32));

			if (!propShadowVs.empty() && !propShadowPs.empty())
			{
				shaders.shadowVs = propShadowVs.data();
				shaders.shadowVsSize = (mv::types::u32)(propShadowVs.size() * sizeof(mv::types::u32));
				shaders.shadowPs = propShadowPs.data();
				shaders.shadowPsSize = (mv::types::u32)(propShadowPs.size() * sizeof(mv::types::u32));
			}

			if (propRenderer_.initialize(rhi_, shaders,
				{ mv::post::kChainFormat, kVelocityFormat },
				mv::rhi::ETextureFormat::eD32_SFLOAT,
				materialSystem_.sceneLayout(), materialSystem_.bindlessLayout()))
			{
				OutputDebugStringA("Props: entity-placed models, forward path with a model matrix\n");
			}
			else
			{
				OutputDebugStringA("Props: initialize FAILED\n");
			}
		}
	}
	else
	{
		OutputDebugStringA("Props: prop models missing, placement disabled\n");
	}

	// The physics wireframe overlay: same scene set as everything else, its own tiny
	// line pipeline. Optional in the truest sense -- a failure here just means no ink.
	{
		const std::vector<mv::types::u32> lineVs = readShaderFile(useVulkan_ ? "debug_line.vs.spv" : "debug_line.vs.cso");
		const std::vector<mv::types::u32> linePs = readShaderFile(useVulkan_ ? "debug_line.ps.spv" : "debug_line.ps.cso");

		if (!lineVs.empty() && !linePs.empty())
		{
			mv::debugdraw::DebugLineRenderer::Shaders shaders{};
			shaders.vs = lineVs.data(); shaders.vsSize = (mv::types::u32)(lineVs.size() * sizeof(mv::types::u32));
			shaders.ps = linePs.data(); shaders.psSize = (mv::types::u32)(linePs.size() * sizeof(mv::types::u32));

			if (physicsDebugRenderer_.initialize(rhi_, shaders,
				mv::post::kChainFormat,
				mv::rhi::ETextureFormat::eD32_SFLOAT,
				materialSystem_.sceneLayout(), materialSystem_.bindlessLayout(),
				rhi_->framesInFlight()))
			{
				OutputDebugStringA("Debug lines: physics wireframe overlay\n");
			}
			else
			{
				OutputDebugStringA("Debug lines: initialize FAILED\n");
			}
		}
	}

	// The player's screen. On the backbuffer, like ImGui, because it belongs to the
	// finished image -- tone mapping the crosshair would be a category error.
	{
		const std::vector<mv::types::u32> hudVs = readShaderFile(useVulkan_ ? "hud.vs.spv" : "hud.vs.cso");
		const std::vector<mv::types::u32> hudPs = readShaderFile(useVulkan_ ? "hud.ps.spv" : "hud.ps.cso");

		if (!hudVs.empty() && !hudPs.empty())
		{
			mv::hud::HudRenderer::Shaders shaders{};
			shaders.vs = hudVs.data(); shaders.vsSize = (mv::types::u32)(hudVs.size() * sizeof(mv::types::u32));
			shaders.ps = hudPs.data(); shaders.psSize = (mv::types::u32)(hudPs.size() * sizeof(mv::types::u32));

			if (hudRenderer_.initialize(rhi_, shaders, rhi_->backbufferFormat(), rhi_->framesInFlight()))
			{
				OutputDebugStringA("HUD: 8x8 pixel font atlas, one alpha-blended pass\n");
			}
			else
			{
				OutputDebugStringA("HUD: initialize FAILED\n");
			}
		}
	}

	// The carvable ground: the GPU side (pipelines, tables) comes up here; the
	// chunks themselves are laid over the terrain on the first entry into play.
	{
		OutputDebugStringA("Sculpt: chunked marching cubes world\n");

		// The GPU mesh path on top: same density, compute march, indirect draw.
		const std::vector<mv::types::u32> mcCs = readShaderFile(useVulkan_ ? "sculpt_mc.cs.spv" : "sculpt_mc.cs.cso");
		const std::vector<mv::types::u32> resetCs = readShaderFile(useVulkan_ ? "sculpt_reset.cs.spv" : "sculpt_reset.cs.cso");
		const std::vector<mv::types::u32> deformCs = readShaderFile(useVulkan_ ? "sculpt_deform.cs.spv" : "sculpt_deform.cs.cso");
		const std::vector<mv::types::u32> brushCs = readShaderFile(useVulkan_ ? "sculpt_brush.cs.spv" : "sculpt_brush.cs.cso");
		const std::vector<mv::types::u32> drawVs = readShaderFile(useVulkan_ ? "sculpt_draw.vs.spv" : "sculpt_draw.vs.cso");
		const std::vector<mv::types::u32> drawPs = readShaderFile(useVulkan_ ? "sculpt_draw.ps.spv" : "sculpt_draw.ps.cso");

		if (!mcCs.empty() && !resetCs.empty() && !deformCs.empty() && !brushCs.empty() &&
			!drawVs.empty() && !drawPs.empty())
		{
			mv::voxel::SculptGpu::Shaders shaders{};
			shaders.mc = mcCs.data(); shaders.mcSize = (mv::types::u32)(mcCs.size() * sizeof(mv::types::u32));
			shaders.reset = resetCs.data(); shaders.resetSize = (mv::types::u32)(resetCs.size() * sizeof(mv::types::u32));
			shaders.deform = deformCs.data(); shaders.deformSize = (mv::types::u32)(deformCs.size() * sizeof(mv::types::u32));
			shaders.brush = brushCs.data(); shaders.brushSize = (mv::types::u32)(brushCs.size() * sizeof(mv::types::u32));
			shaders.vs = drawVs.data(); shaders.vsSize = (mv::types::u32)(drawVs.size() * sizeof(mv::types::u32));
			shaders.ps = drawPs.data(); shaders.psSize = (mv::types::u32)(drawPs.size() * sizeof(mv::types::u32));

			constexpr mv::types::u32 kChunkCorners =
				(mv::voxel::SculptVolume::kCells + 1) * (mv::voxel::SculptVolume::kCells + 1) *
				(mv::voxel::SculptVolume::kCells + 1);

			if (sculptGpu_.initialize(rhi_, shaders,
				{ mv::post::kChainFormat, kVelocityFormat },
				mv::rhi::ETextureFormat::eD32_SFLOAT,
				materialSystem_.sceneLayout(), materialSystem_.bindlessLayout(),
				mv::voxel::mcEdgeTable(), mv::voxel::mcTriTable(),
				kChunkCorners))
			{
				// One material for every chunk: bare rock, double-sided for tunnels.
				mv::material::MaterialDesc materialDesc{};
				materialDesc.constants.baseColorFactor[0] = 0.42f;
				materialDesc.constants.baseColorFactor[1] = 0.36f;
				materialDesc.constants.baseColorFactor[2] = 0.30f;
				materialDesc.constants.baseColorFactor[3] = 1.0f;
				materialDesc.constants.metallicFactor = 0.0f;
				materialDesc.constants.roughnessFactor = 0.95f;
				materialDesc.renderState.doubleSided = true;

				sculptGpu_.setMaterial(materialSystem_.createMaterial(materialDesc));

				OutputDebugStringA("Sculpt GPU: compute march + indirect draw ready\n");
			}
			else
			{
				OutputDebugStringA("Sculpt GPU: initialize FAILED\n");
			}
		}
	}

	// GPU particles: dust, debris and splashes for everything the gameplay does.
	{
		const std::vector<mv::types::u32> emitCs = readShaderFile(useVulkan_ ? "particle_emit.cs.spv" : "particle_emit.cs.cso");
		const std::vector<mv::types::u32> simCs = readShaderFile(useVulkan_ ? "particle_sim.cs.spv" : "particle_sim.cs.cso");
		const std::vector<mv::types::u32> drawVs = readShaderFile(useVulkan_ ? "particle_draw.vs.spv" : "particle_draw.vs.cso");
		const std::vector<mv::types::u32> drawPs = readShaderFile(useVulkan_ ? "particle_draw.ps.spv" : "particle_draw.ps.cso");

		if (!emitCs.empty() && !simCs.empty() && !drawVs.empty() && !drawPs.empty())
		{
			mv::fx::ParticleSystem::Shaders shaders{};
			shaders.emit = emitCs.data(); shaders.emitSize = (mv::types::u32)(emitCs.size() * sizeof(mv::types::u32));
			shaders.sim = simCs.data(); shaders.simSize = (mv::types::u32)(simCs.size() * sizeof(mv::types::u32));
			shaders.vs = drawVs.data(); shaders.vsSize = (mv::types::u32)(drawVs.size() * sizeof(mv::types::u32));
			shaders.ps = drawPs.data(); shaders.psSize = (mv::types::u32)(drawPs.size() * sizeof(mv::types::u32));

			if (particles_.initialize(rhi_, shaders,
				mv::post::kChainFormat,
				mv::rhi::ETextureFormat::eD32_SFLOAT,
				materialSystem_.sceneLayout(), materialSystem_.bindlessLayout()))
			{
				OutputDebugStringA("Particles: GPU pool, emit + sim + instanced quads\n");
			}
			else
			{
				OutputDebugStringA("Particles: initialize FAILED\n");
			}
		}
	}

	// GTAO: the screen-space occlusion the IBL term never had -- stage one of the
	// GI plan. Initialised (and sized) before the visibility buffer, whose resolve
	// set binds the AO target at creation.
	{
		const std::vector<mv::types::u32> gtaoCs = readShaderFile(useVulkan_ ? "gtao.cs.spv" : "gtao.cs.cso");
		const std::vector<mv::types::u32> gtaoDenoiseCs = readShaderFile(useVulkan_ ? "gtao_denoise.cs.spv" : "gtao_denoise.cs.cso");

		if (!gtaoCs.empty() && !gtaoDenoiseCs.empty())
		{
			mv::gi::Gtao::Shaders shaders{};
			shaders.main = gtaoCs.data(); shaders.mainSize = (mv::types::u32)(gtaoCs.size() * sizeof(mv::types::u32));
			shaders.denoise = gtaoDenoiseCs.data(); shaders.denoiseSize = (mv::types::u32)(gtaoDenoiseCs.size() * sizeof(mv::types::u32));

			if (gtao_.initialize(rhi_, shaders))
			{
				gtao_.resize(width_, height_);
				OutputDebugStringA("GTAO: horizon-search AO + bent normals, bilateral denoise\n");
			}
			else
			{
				OutputDebugStringA("GTAO: initialize FAILED\n");
			}
		}
	}

	// GI stage two: the irradiance probe grid. The buffer exists from here on, so
	// the scene bind groups can name it; updates wait for the terrain heightfield.
	{
		const std::vector<mv::types::u32> giUpdateCs = readShaderFile(useVulkan_ ? "gi_probe_update.cs.spv" : "gi_probe_update.cs.cso");

		if (!giUpdateCs.empty())
		{
			mv::gi::ProbeGrid::Shaders shaders{};
			shaders.update = giUpdateCs.data();
			shaders.updateSize = (mv::types::u32)(giUpdateCs.size() * sizeof(mv::types::u32));

			if (probeGrid_.initialize(rhi_, shaders))
			{
				OutputDebugStringA("GI probes: 32x8x32 L1 grid on a world torus, heightfield-marched\n");

				// The debug balls, optional: missing shaders just leave the
				// checkbox drawing nothing.
				const std::vector<mv::types::u32> debugVs = readShaderFile(useVulkan_ ? "gi_probe_debug.vs.spv" : "gi_probe_debug.vs.cso");
				const std::vector<mv::types::u32> debugPs = readShaderFile(useVulkan_ ? "gi_probe_debug.ps.spv" : "gi_probe_debug.ps.cso");

				if (!debugVs.empty() && !debugPs.empty())
				{
					probeGrid_.initializeDebug(
						debugVs.data(), (mv::types::u32)(debugVs.size() * sizeof(mv::types::u32)),
						debugPs.data(), (mv::types::u32)(debugPs.size() * sizeof(mv::types::u32)),
						mv::post::kChainFormat,
						mv::rhi::ETextureFormat::eD32_SFLOAT,
						materialSystem_.sceneLayout(), materialSystem_.bindlessLayout());
				}
			}
			else
			{
				OutputDebugStringA("GI probes: initialize FAILED\n");
			}
		}
	}

	// GI stage three: screen-space bounce. Initialised (and sized) before the
	// visibility buffer, whose resolve set binds the result at creation. The
	// history copy reuses the water's grab shader outright.
	{
		const std::vector<mv::types::u32> ssgiMarchCs = readShaderFile(useVulkan_ ? "ssgi_march.cs.spv" : "ssgi_march.cs.cso");
		const std::vector<mv::types::u32> ssgiDenoiseCs = readShaderFile(useVulkan_ ? "ssgi_denoise.cs.spv" : "ssgi_denoise.cs.cso");
		const std::vector<mv::types::u32> ssgiCopyCs = readShaderFile(useVulkan_ ? "water_grab.cs.spv" : "water_grab.cs.cso");

		if (!ssgiMarchCs.empty() && !ssgiDenoiseCs.empty() && !ssgiCopyCs.empty())
		{
			mv::gi::Ssgi::Shaders shaders{};
			shaders.march = ssgiMarchCs.data(); shaders.marchSize = (mv::types::u32)(ssgiMarchCs.size() * sizeof(mv::types::u32));
			shaders.denoise = ssgiDenoiseCs.data(); shaders.denoiseSize = (mv::types::u32)(ssgiDenoiseCs.size() * sizeof(mv::types::u32));
			shaders.copy = ssgiCopyCs.data(); shaders.copySize = (mv::types::u32)(ssgiCopyCs.size() * sizeof(mv::types::u32));

			if (ssgi_.initialize(rhi_, shaders))
			{
				ssgi_.resize(width_, height_);
				OutputDebugStringA("SSGI: half-res depth march against the lit history\n");
			}
			else
			{
				OutputDebugStringA("SSGI: initialize FAILED\n");
			}
		}
	}

	// The fox: skin, skeleton and clips through the skinned loader, drawn by the
	// prop pass's deforming sibling. (Fox model CC-BY 4.0, PixelMannen / tomkranis.)
	if (gltfLoader_.loadSkinned(rhi_, materialSystem_, exeDir + "assets\\models\\Fox.glb", foxModel_))
	{
		const std::vector<mv::types::u32> skinVs = readShaderFile(useVulkan_ ? "skinned_prop.vs.spv" : "skinned_prop.vs.cso");
		const std::vector<mv::types::u32> skinPs = readShaderFile(useVulkan_ ? "skinned_prop.ps.spv" : "skinned_prop.ps.cso");
		const std::vector<mv::types::u32> skinShadowVs = readShaderFile(useVulkan_ ? "shadow_skinned.vs.spv" : "shadow_skinned.vs.cso");
		const std::vector<mv::types::u32> skinShadowPs = readShaderFile(useVulkan_ ? "shadow_skinned.ps.spv" : "shadow_skinned.ps.cso");

		if (!skinVs.empty() && !skinPs.empty())
		{
			mv::props::SkinnedPropRenderer::Shaders shaders{};
			shaders.vs = skinVs.data(); shaders.vsSize = (mv::types::u32)(skinVs.size() * sizeof(mv::types::u32));
			shaders.ps = skinPs.data(); shaders.psSize = (mv::types::u32)(skinPs.size() * sizeof(mv::types::u32));

			if (!skinShadowVs.empty() && !skinShadowPs.empty())
			{
				shaders.shadowVs = skinShadowVs.data();
				shaders.shadowVsSize = (mv::types::u32)(skinShadowVs.size() * sizeof(mv::types::u32));
				shaders.shadowPs = skinShadowPs.data();
				shaders.shadowPsSize = (mv::types::u32)(skinShadowPs.size() * sizeof(mv::types::u32));
			}

			if (skinnedPropRenderer_.initialize(rhi_, shaders,
				{ mv::post::kChainFormat, kVelocityFormat },
				mv::rhi::ETextureFormat::eD32_SFLOAT,
				materialSystem_.sceneLayout(), materialSystem_.bindlessLayout(),
				rhi_->framesInFlight()))
			{
				foxAnimator_.bind(&foxModel_);

				// The fox is authored in centimetres; scale it to stand like a fox.
				const mv::types::f32 restHeight = foxModel_.boundsMax.y - foxModel_.boundsMin.y;
				foxScale_ = restHeight > 0.0f ? 1.0f / restHeight : 1.0f;

				// The IK chains, by the names the artist gave the bones: the front
				// legs are arms in this skeleton, the hind legs are legs. A missing
				// joint leaves that chain disabled rather than failing the load.
				foxLegs_[0] = {
					foxAnimator_.findJoint("LeftUpperArm"),
					foxAnimator_.findJoint("LeftForeArm"),
					foxAnimator_.findJoint("LeftHand") };
				foxLegs_[1] = {
					foxAnimator_.findJoint("RightUpperArm"),
					foxAnimator_.findJoint("RightForeArm"),
					foxAnimator_.findJoint("RightHand") };
				foxLegs_[2] = {
					foxAnimator_.findJoint("LeftLeg01"),
					foxAnimator_.findJoint("LeftLeg02"),
					foxAnimator_.findJoint("LeftFoot01") };
				foxLegs_[3] = {
					foxAnimator_.findJoint("RightLeg01"),
					foxAnimator_.findJoint("RightLeg02"),
					foxAnimator_.findJoint("RightFoot01") };

				// Walk by default; the survey idle is index 0 in this file.
				for (mv::types::u32 c = 0; c < foxAnimator_.clipCount(); c++)
				{
					if (std::string(foxAnimator_.clipName(c)) == "Walk")
						foxAnimator_.play(c);
				}

				foxLoaded_ = true;

				char message[128];
				sprintf_s(message, "Skinned props: fox, %zu joints, %zu clips\n",
					foxModel_.joints.size(), foxModel_.clips.size());
				OutputDebugStringA(message);
			}
			else
			{
				OutputDebugStringA("Skinned props: initialize FAILED\n");
			}
		}
	}
	else
	{
		OutputDebugStringA("Skinned props: Fox.glb missing or unskinned, disabled\n");
	}

	{
		const auto& stats = virtualTextures_.stats();

		char message[256];
		sprintf_s(message,
			"Virtual textures: %u textures, %u pages, %u atlases (%llu MB), %u dropped\n",
			stats.virtualTextureCount, stats.pageCount, stats.atlasCount,
			stats.atlasBytes / (1024ull * 1024ull), stats.droppedPages);

		OutputDebugStringA(message);
	}

	// --- terrain ---------------------------------------------------------------

	// Built after the model so its baked maps land in bindless slots above Sponza's, and
	// after the virtual texture system has been finalised: the terrain's maps are not
	// virtualised, and an unregistered slot reads a zero level count, which is exactly the
	// "sample the texture directly" path the shader already has.
	if (!terrain_.initialize(
			rhi_,
			&materialSystem_,
			mipGenerator_.isReady() ? &mipGenerator_ : nullptr,
			terrainBuilder_.isReady() ? &terrainBuilder_ : nullptr))
	{
		return false;
	}

	terrain_.build(terrainNoise_, terrainDesc_);

	uploadGrassHeightField();

	// An edited island named "default" outranks the noise: the same
	// source-tree-sidecar philosophy as the tank meta, applied to the ground.
	if (loadTerrainHeightmap("default"))
		OutputDebugStringA("Terrain: loaded assets/terrain/default.hmap\n");

	// The one entity the demo has. Registered here so the world is never empty and the
	// play-mode plumbing has something real to keep in sync.
	if (!world_.alive(playerEntity_))
		playerEntity_ = world_.create("Player");

	{
		char message[192];
		sprintf_s(message,
			"Terrain: %u x %u vertices, %u triangles, %u^2 maps, built on %s in %.0f ms\n",
			terrainDesc_.resolution, terrainDesc_.resolution,
			terrain_.triangleCount(), terrainDesc_.textureSize,
			terrain_.builtOnGpu() ? "GPU" : "CPU",
			terrain_.lastBuildMilliseconds());

		OutputDebugStringA(message);
	}

	scene_ = terrainScene_ ? &terrain_.model() : &model_;

	if (terrainScene_)
	{
		surveyTerrain();
	}
	else
	{
		// Sponza is an interior, so start inside it.
		enterScene();
	}

	if (!initializeVisibilityBuffer())
		return false;

	// Optional in the truest sense: without its shaders the Graph tab still
	// works, only the fullscreen preview stays dark.
	initializeGraphPreview();

	if (!initializeShadows())
		return false;

	if (!initializeEnvironment())
		return false;

	if (!initializePostProcess())
		return false;

	// Fills in the per-draw table and points the resolve pass at the active scene's
	// geometry. Deferred to here so the shadow and temporal state it also touches exists.
	activateScene();

	// These textures exist only now, and the scene bind groups were built before the model
	// was loaded, so their bindings are filled in here rather than at creation.
	for (mv::types::u32 i = 0; i < framesInFlight; i++)
	{
		rhi_->updateBindGroupTexture(sceneBindGroups_[i], 3, 0, shadowMap_.texture());
		rhi_->updateBindGroupTexture(sceneBindGroups_[i], 5, 0, environment_.cubemap());

		// Binding 6 has to name something whether or not the clouds came up, because the
		// shading pass references it statically. A material system texture stands in when they
		// did not; white is full transmittance, which is the right answer for no clouds even if
		// the strength constant already made it moot.
		rhi_->updateBindGroupTexture(sceneBindGroups_[i], 6, 0,
			clouds_.shadowTexture() != mv::INVALID_HANDLE ? clouds_.shadowTexture() : materialSystem_.whiteTexture());

		// Binding 7: the GI probe buffer. It exists (zeroed, all-invalid) even
		// before any update ran, so the reference is always safe.
		if (probeGrid_.probeBuffer() != mv::INVALID_HANDLE)
		{
			rhi_->updateBindGroupBuffer(sceneBindGroups_[i], 7, probeGrid_.probeBuffer(), 0,
				16, mv::gi::ProbeGrid::kProbeCount * mv::gi::ProbeGrid::kRowsPerProbe);
		}
	}

	// A no-op at zero, but it means a non-zero default is honoured without having to
	// touch the slider.
	materialSystem_.setForcedBaseMip((mv::types::u32)forcedBaseMip_);

	return true;
}

bool Engine::initializeVisibilityBuffer()
{
	// --- targets and per-draw table -------------------------------------------

	mv::rhi::TextureDesc vbDesc{};
	vbDesc.width = width_;
	vbDesc.height = height_;
	vbDesc.depth = 1;
	vbDesc.usage = mv::rhi::ETextureUsage::eColorAttachment | mv::rhi::ETextureUsage::eSampled;
	vbDesc.mipLevels = 1;
	vbDesc.format = mv::rhi::ETextureFormat::eR32G32_UINT;
	vbDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalImage;

	visibilityTexture_ = rhi_->createTexture(vbDesc);

	mv::rhi::BufferDesc drawInfoDesc{};
	drawInfoDesc.size = (mv::types::u64)kMaxDraws * sizeof(DrawInfo);
	drawInfoDesc.usage = mv::rhi::EBufferUsage::eStorage;
	drawInfoDesc.memoryType = mv::rhi::EMemoryType::eHostVisibleBuffer;

	drawInfoBuffer_ = rhi_->createBuffer(drawInfoDesc);

	// --- set 2: the geometry the resolve pass refetches ------------------------

	mv::rhi::BindGroupLayoutDesc resourceLayoutDesc{};
	for (mv::types::u32 binding = 0; binding < 3; binding++)
	{
		resourceLayoutDesc.bindings.push_back({
			.binding = binding, .count = 1,
			.type = mv::rhi::EDescriptorType::eStorageBuffer,
			.stages = mv::rhi::EShaderStage::eFragment });
	}
	resourceLayoutDesc.bindings.push_back({
		.binding = 3, .count = 1,
		.type = mv::rhi::EDescriptorType::eSampledImage,
		.stages = mv::rhi::EShaderStage::eFragment });
	resourceLayoutDesc.bindings.push_back({
		.binding = 4, .count = 1,
		.type = mv::rhi::EDescriptorType::eStorageBufferReadWrite,
		.stages = mv::rhi::EShaderStage::eFragment });

	// The GTAO result, sampled per pixel by the resolve.
	resourceLayoutDesc.bindings.push_back({
		.binding = 5, .count = 1,
		.type = mv::rhi::EDescriptorType::eSampledImage,
		.stages = mv::rhi::EShaderStage::eFragment });

	// And the SSGI bounce, likewise.
	resourceLayoutDesc.bindings.push_back({
		.binding = 6, .count = 1,
		.type = mv::rhi::EDescriptorType::eSampledImage,
		.stages = mv::rhi::EShaderStage::eFragment });

	// The track-mark imprint field, read by the resolve to dirty the ruts.
	resourceLayoutDesc.bindings.push_back({
		.binding = 7, .count = 1,
		.type = mv::rhi::EDescriptorType::eStorageBuffer,
		.stages = mv::rhi::EShaderStage::eFragment });

	vbResourceLayout_ = rhi_->createBindGroupLayout(resourceLayoutDesc);

	// --- streaming feedback ----------------------------------------------------

	// Sized for the whole bindless array so a texture registered later still has a slot.
	const mv::types::u32 feedbackCount = 4096;
	const mv::types::u64 feedbackSize = (mv::types::u64)feedbackCount * sizeof(mv::types::u32);

	mv::rhi::BufferDesc feedbackDesc{};
	feedbackDesc.size = feedbackSize;
	feedbackDesc.usage = mv::rhi::EBufferUsage::eStorageReadWrite | mv::rhi::EBufferUsage::eTransferSrc | mv::rhi::EBufferUsage::eTransferDst;
	feedbackDesc.memoryType = mv::rhi::EMemoryType::eDeviceLocalBuffer;

	feedbackBuffer_ = rhi_->createBuffer(feedbackDesc);

	mv::rhi::BufferDesc readbackDesc{};
	readbackDesc.size = feedbackSize;
	readbackDesc.usage = mv::rhi::EBufferUsage::eTransferDst;
	readbackDesc.memoryType = mv::rhi::EMemoryType::eReadback;

	feedbackReadback_ = rhi_->createBuffer(readbackDesc);

	// The buffer is only ever InterlockedMin'd into, so it has to start at the maximum.
	// The upload is the first frame's initial state; from then on a compute dispatch at
	// the top of the resolve pass resets it, which is what makes the readback describe
	// this frame rather than accumulating every mip the camera has ever asked for.
	{
		const std::vector<mv::types::u32> initial(feedbackCount, 0xFFFFFFFFu);
		rhi_->uploadBuffer(feedbackBuffer_, initial.data(), feedbackSize);
	}

	feedbackClear_.setTarget(feedbackBuffer_, feedbackCount);

	OutputDebugStringA(feedbackClear_.isReady()
		? "Streaming feedback: cleared per frame by compute\n"
		: "Streaming feedback: cumulative (bufferfill shader missing)\n");

	mv::rhi::BindGroupDesc resourceGroupDesc{};
	resourceGroupDesc.layout = vbResourceLayout_;
	resourceGroupDesc.storageBuffers.push_back({ .binding = 0, .buffer = scene_->vertexBuffer, .offset = 0, .stride = sizeof(mv::asset::ModelVertex), .count = scene_->vertexCount });
	resourceGroupDesc.storageBuffers.push_back({ .binding = 1, .buffer = scene_->indexBuffer, .offset = 0, .stride = sizeof(mv::types::u32), .count = scene_->indexCount });
	resourceGroupDesc.storageBuffers.push_back({ .binding = 2, .buffer = drawInfoBuffer_, .offset = 0, .stride = sizeof(DrawInfo), .count = kMaxDraws });
	resourceGroupDesc.sampledTextures.push_back({ .binding = 3, .texture = visibilityTexture_ });
	resourceGroupDesc.storageBuffers.push_back({ .binding = 4, .buffer = feedbackBuffer_, .offset = 0, .stride = sizeof(mv::types::u32), .count = feedbackCount });

	// The shader statically binds the AO and SSGI targets, so the visibility path
	// needs both GI modules up the same way it needs its own shaders.
	if (gtao_.aoTexture() == mv::INVALID_HANDLE || ssgi_.giTexture() == mv::INVALID_HANDLE)
	{
		OutputDebugStringA("Visibility buffer: GI targets missing, cannot build resolve set\n");
		return false;
	}

	resourceGroupDesc.sampledTextures.push_back({ .binding = 5, .texture = gtao_.aoTexture() });
	resourceGroupDesc.sampledTextures.push_back({ .binding = 6, .texture = ssgi_.giTexture() });

	// The track-mark field is created before this set, blank when its shaders are
	// missing -- either way the binding is real.
	if (trackMarks_.field() == mv::INVALID_HANDLE)
	{
		OutputDebugStringA("Visibility buffer: track field missing, cannot build resolve set\n");
		return false;
	}

	resourceGroupDesc.storageBuffers.push_back({
		.binding = 7, .buffer = trackMarks_.field(), .offset = 0,
		.stride = sizeof(mv::types::f32),
		.count = mv::fx::TrackMarks::kResolution * mv::fx::TrackMarks::kResolution });

	vbResourceGroup_ = rhi_->createBindGroup(resourceGroupDesc);

	// --- id pass ---------------------------------------------------------------

	const std::vector<mv::types::u32> vbVs = readShaderFile(useVulkan_ ? "vb.vs.spv" : "vb.vs.cso");
	const std::vector<mv::types::u32> vbPs = readShaderFile(useVulkan_ ? "vb.ps.spv" : "vb.ps.cso");
	if (vbVs.empty() || vbPs.empty())
		return false;

	mv::rhi::ShaderDesc vbVsDesc{ mv::rhi::EShaderType::eVertex, vbVs.data(), (mv::types::u32)(vbVs.size() * sizeof(mv::types::u32)), "VSMain" };
	mv::rhi::ShaderDesc vbPsDesc{ mv::rhi::EShaderType::eFragment, vbPs.data(), (mv::types::u32)(vbPs.size() * sizeof(mv::types::u32)), "PSMain" };

	mv::material::MaterialPipelineCache::Desc vbCacheDesc{};
	vbCacheDesc.vs = rhi_->createShader(vbVsDesc);
	vbCacheDesc.ps = rhi_->createShader(vbPsDesc);
	// The id pass takes the same sets and push constants as the forward path.
	vbCacheDesc.layout = materialSystem_.pipelineLayout();
	// One target: the id pass writes ids and nothing else.
	vbCacheDesc.colorFormats = { mv::rhi::ETextureFormat::eR32G32_UINT };
	vbCacheDesc.depthFormat = mv::rhi::ETextureFormat::eD32_SFLOAT;

	vbCacheDesc.vertexLayout.bindings.push_back({ .binding = 0, .stride = sizeof(mv::asset::ModelVertex), .perInstance = false });
	vbCacheDesc.vertexLayout.attributes.push_back({
		.location = 0, .semanticName = "POSITION", .semanticIndex = 0,
		.binding = 0, .format = mv::rhi::EVertexFormat::eFloat3, .offset = offsetof(mv::asset::ModelVertex, position) });
	vbCacheDesc.vertexLayout.attributes.push_back({
		.location = 1, .semanticName = "NORMAL", .semanticIndex = 0,
		.binding = 0, .format = mv::rhi::EVertexFormat::eFloat3, .offset = offsetof(mv::asset::ModelVertex, normal) });
	vbCacheDesc.vertexLayout.attributes.push_back({
		.location = 2, .semanticName = "TEXCOORD", .semanticIndex = 0,
		.binding = 0, .format = mv::rhi::EVertexFormat::eFloat2, .offset = offsetof(mv::asset::ModelVertex, uv) });

	vbPipelineCache_.initialize(rhi_, vbCacheDesc);

	// --- resolve pass ----------------------------------------------------------

	const std::vector<mv::types::u32> shadeVs = readShaderFile(useVulkan_ ? "vb_shade.vs.spv" : "vb_shade.vs.cso");
	const std::vector<mv::types::u32> shadePs = readShaderFile(useVulkan_ ? "vb_shade.ps.spv" : "vb_shade.ps.cso");
	if (shadeVs.empty() || shadePs.empty())
		return false;

	mv::rhi::PipelineLayoutDesc shadeLayoutDesc{};
	shadeLayoutDesc.bindGroups.push_back(materialSystem_.sceneLayout());
	shadeLayoutDesc.bindGroups.push_back(materialSystem_.bindlessLayout());
	shadeLayoutDesc.bindGroups.push_back(vbResourceLayout_);
	vbShadePipelineLayout_ = rhi_->createPipelineLayout(shadeLayoutDesc);

	mv::rhi::ShaderDesc shadeVsDesc{ mv::rhi::EShaderType::eVertex, shadeVs.data(), (mv::types::u32)(shadeVs.size() * sizeof(mv::types::u32)), "VSMain" };
	mv::rhi::ShaderDesc shadePsDesc{ mv::rhi::EShaderType::eFragment, shadePs.data(), (mv::types::u32)(shadePs.size() * sizeof(mv::types::u32)), "PSMain" };

	mv::rhi::GraphicsPipelineDesc shadeDesc{};
	shadeDesc.vs = rhi_->createShader(shadeVsDesc);
	shadeDesc.ps = rhi_->createShader(shadePsDesc);
	shadeDesc.layoutHandle = vbShadePipelineLayout_;
	shadeDesc.topology = mv::rhi::EPrimitiveTopology::eTriangleList;
	shadeDesc.rasterizer.cullMode = mv::rhi::ECullMode::eNone;
	shadeDesc.colorFormats.push_back(mv::post::kChainFormat);
	shadeDesc.colorFormats.push_back(kVelocityFormat);
	// The fullscreen triangle carries no geometry of its own and must not be depth tested
	// against the pass that produced the ids.
	shadeDesc.depthFormat = mv::rhi::ETextureFormat::eUndefined;
	shadeDesc.depth.depthTestEnable = false;
	shadeDesc.depth.depthWriteEnable = false;

	vbShadePipeline_ = rhi_->createGraphicsPipeline(shadeDesc);

	return true;
}

void Engine::deinitializeWindow()
{
	if (hwnd_)
	{
		DestroyWindow(hwnd_);
		hwnd_ = nullptr;
	}
}

void Engine::deinitializeRHI()
{
	if (rhi_)
	{
		rhi_->deinitialize();
		rhi_ = nullptr;
	}
}

namespace
{
	std::string terrainAssetDirectory()
	{
		char modulePath[MAX_PATH]{};
		GetModuleFileNameA(nullptr, modulePath, MAX_PATH);

		std::string path = modulePath;
		const size_t slash = path.find_last_of('\\');
		path = (slash == std::string::npos) ? std::string() : path.substr(0, slash + 1);

		// The source asset tree, the same convention every other editor uses:
		// what is saved here is immediately part of the repo.
		return path + "..\\..\\assets\\terrain\\";
	}

}

void Engine::rebuildTerrainFromEdit()
{
	// The terrain's buffers and baked maps are about to be replaced, exactly
	// as in rebuildTerrain -- only the heights survive as they stand.
	rhi_->waitIdle();

	terrain_.rebuildFromHeightmap(terrainDesc_);

	uploadGrassHeightField();

	if (terrainScene_)
		activateScene();
}

namespace
{
	// The heightmap file: a fixed header, the heights, and optionally the
	// paint channel. Little-endian f32, the only machine this runs on.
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

bool Engine::loadTerrainHeightmap(const std::string& name)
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

	terrainDesc_.worldSize = header.worldSize;
	terrainDesc_.heightScale = header.heightScale;
	terrainDesc_.waterHeight = header.waterHeight;
	waterParams_.level = header.waterLevel;

	rebuildTerrainFromEdit();

	return true;
}

void Engine::captureGraphSnapshot(const mv::rg::RenderGraph& rg)
{
	graphSnapPasses_.clear();
	graphSnapTextures_.clear();
	graphSnapBuffers_.clear();

	for (const mv::rg::RGTexture& texture : rg.textures())
	{
		GraphSnapResource resource;
		resource.name = texture.name;
		resource.imported = texture.imported;
		resource.width = texture.desc.width;
		resource.height = texture.desc.height;
		resource.format = texture.imported ? -1 : (int)texture.desc.format;
		resource.firstUse = texture.firstUseHandle;
		resource.lastUse = texture.lastUseHandle;
		resource.physical = texture.physical;

		// After compile, lastState is where the frame will leave the texture;
		// for an imported one that is also where next frame expects to find
		// it, which is what the preview pass has to restore.
		resource.endUsage = (mv::types::u8)texture.lastState;

		graphSnapTextures_.push_back(std::move(resource));
	}

	for (const mv::rg::RGBuffer& buffer : rg.buffers())
	{
		GraphSnapResource resource;
		resource.name = buffer.name;
		resource.imported = false;
		resource.firstUse = buffer.firstUseHandle;
		resource.lastUse = buffer.lastUseHandle;

		graphSnapBuffers_.push_back(std::move(resource));
	}

	for (const mv::rg::CompiledPass& compiled : rg.compiledPasses())
	{
		GraphSnapPass snap;
		snap.name = compiled.pass->name;
		snap.barriers = (mv::types::u32)(
			compiled.textureBarriers.size() + compiled.bufferBarriers.size());

		for (const auto& usage : compiled.pass->textureUsages)
			snap.accesses.push_back({ usage.handle, (mv::types::u8)usage.usage, false });

		for (const auto& usage : compiled.pass->bufferUsages)
			snap.accesses.push_back({ usage.handle, (mv::types::u8)usage.usage, true });

		graphSnapPasses_.push_back(std::move(snap));
	}

	// The oldest completed frame's stamps: pass i cost is the gap to stamp
	// i+1. The pass list can differ from that frame's by a toggled feature,
	// so the pairing stops at whichever runs out first.
	if (graphTimings_)
	{
		mv::types::f64 stamps[mv::rhi::IRHI::kMaxTimestamps];
		const mv::types::u32 count =
			rhi_->readTimestamps(stamps, mv::rhi::IRHI::kMaxTimestamps);

		if (count >= 2)
		{
			const mv::types::u32 timed =
				(std::min)((mv::types::u32)graphSnapPasses_.size(), count - 1);

			for (mv::types::u32 i = 0; i < timed; i++)
				graphSnapPasses_[i].gpuMs = (float)(stamps[i + 1] - stamps[i]);
		}
	}
}

void Engine::initializeGraphPreview()
{
	const std::vector<mv::types::u32> vs = readShaderFile(useVulkan_ ? "rg_preview.vs.spv" : "rg_preview.vs.cso");
	const std::vector<mv::types::u32> ps = readShaderFile(useVulkan_ ? "rg_preview.ps.spv" : "rg_preview.ps.cso");

	if (vs.empty() || ps.empty())
		return;

	mv::rhi::BindGroupLayoutDesc layoutDesc{};
	layoutDesc.bindings.push_back({
		.binding = 0, .count = 1,
		.type = mv::rhi::EDescriptorType::eSampledImage,
		.stages = mv::rhi::EShaderStage::eFragment });
	layoutDesc.bindings.push_back({
		.binding = 1, .count = 1,
		.type = mv::rhi::EDescriptorType::eSampler,
		.stages = mv::rhi::EShaderStage::eFragment });

	graphPreviewGroupLayout_ = rhi_->createBindGroupLayout(layoutDesc);

	mv::rhi::PipelineLayoutDesc pipelineLayoutDesc{};
	pipelineLayoutDesc.bindGroups.push_back(graphPreviewGroupLayout_);
	pipelineLayoutDesc.pushConstantSize = 16;

	graphPreviewLayout_ = rhi_->createPipelineLayout(pipelineLayoutDesc);

	mv::rhi::ShaderDesc vsDesc{ mv::rhi::EShaderType::eVertex, vs.data(), (mv::types::u32)(vs.size() * 4), "VSMain" };
	mv::rhi::ShaderDesc psDesc{ mv::rhi::EShaderType::eFragment, ps.data(), (mv::types::u32)(ps.size() * 4), "PSMain" };

	mv::rhi::GraphicsPipelineDesc desc{};
	desc.vs = rhi_->createShader(vsDesc);
	desc.ps = rhi_->createShader(psDesc);
	desc.layoutHandle = graphPreviewLayout_;
	desc.depth.depthTestEnable = false;
	desc.depth.depthWriteEnable = false;
	desc.rasterizer.cullMode = mv::rhi::ECullMode::eNone;
	desc.colorFormats = { rhi_->backbufferFormat() };
	desc.depthFormat = mv::rhi::ETextureFormat::eUndefined;

	graphPreviewPipeline_ = rhi_->createGraphicsPipeline(desc);

	OutputDebugStringA(graphPreviewPipeline_ != mv::INVALID_HANDLE
		? "Graph viewer: preview pipeline ready\n"
		: "Graph viewer: preview pipeline FAILED\n");
}

void Engine::drawGraphTab()
{
	// One row of usage colours shared by the matrix and the node view.
	static const char* kUsageLetters[] = { "-", "R", "C", "D", "s", "d", "r", "W", "P" };
	static const char* kUsageNames[] = {
		"Undefined", "ShaderRead", "ColorAttachment", "DepthAttachment",
		"CopySrc", "CopyDst", "StorageRead", "StorageWrite", "Present" };
	static const ImU32 kUsageColors[] = {
		IM_COL32(120, 120, 120, 255),  // undefined
		IM_COL32(150, 170, 200, 255),  // shader read: cool grey
		IM_COL32(240, 160, 60, 255),   // colour write: orange
		IM_COL32(190, 120, 240, 255),  // depth write: violet
		IM_COL32(140, 140, 140, 255),  // copy src
		IM_COL32(200, 180, 90, 255),   // copy dst
		IM_COL32(110, 200, 190, 255),  // storage read: teal
		IM_COL32(235, 90, 80, 255),    // storage write: red
		IM_COL32(120, 220, 120, 255),  // present: green
	};
	static const char* kFormatNames[] = {
		"RGBA8", "RGBA8s", "BGRA8", "RG16F", "RGBA16F", "RG32U", "D32F" };

	const int passCount = (int)graphSnapPasses_.size();

	float totalMs = 0.0f;
	float maxMs = 0.0f;
	bool anyTimed = false;

	for (const GraphSnapPass& pass : graphSnapPasses_)
	{
		if (pass.gpuMs >= 0.0f)
		{
			totalMs += pass.gpuMs;
			maxMs = (std::max)(maxMs, pass.gpuMs);
			anyTimed = true;
		}
	}

	ImGui::Checkbox("GPU timings", &graphTimings_);
	ImGui::SameLine();

	if (anyTimed)
		ImGui::Text("total %.2f ms", totalMs);
	else
		ImGui::TextDisabled(graphTimings_ ? "(no samples yet)" : "(off)");

	ImGui::SameLine();
	ImGui::TextDisabled("%d passes, %d tex, %d buf",
		passCount, (int)graphSnapTextures_.size(), (int)graphSnapBuffers_.size());

	// --- passes, in execution order -----------------------------------------

	if (ImGui::CollapsingHeader("passes", ImGuiTreeNodeFlags_DefaultOpen))
	{
		if (ImGui::BeginTable("passTable", 5,
			ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit))
		{
			ImGui::TableSetupColumn("#");
			ImGui::TableSetupColumn("pass", ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableSetupColumn("access");
			ImGui::TableSetupColumn("barriers");
			ImGui::TableSetupColumn("gpu ms", ImGuiTableColumnFlags_WidthFixed, 150.0f);
			ImGui::TableHeadersRow();

			for (int i = 0; i < passCount; i++)
			{
				const GraphSnapPass& pass = graphSnapPasses_[i];

				ImGui::TableNextRow();
				ImGui::TableNextColumn(); ImGui::Text("%d", i);
				ImGui::TableNextColumn(); ImGui::TextUnformatted(pass.name.c_str());
				ImGui::TableNextColumn(); ImGui::Text("%d", (int)pass.accesses.size());
				ImGui::TableNextColumn(); ImGui::Text("%u", pass.barriers);
				ImGui::TableNextColumn();

				if (pass.gpuMs >= 0.0f)
				{
					ImGui::Text("%5.2f", pass.gpuMs);
					ImGui::SameLine();

					const float fraction = maxMs > 0.0f ? pass.gpuMs / maxMs : 0.0f;
					ImGui::ProgressBar(fraction, ImVec2(70.0f, ImGui::GetTextLineHeight()), "");
				}
				else
				{
					ImGui::TextDisabled("-");
				}
			}

			ImGui::EndTable();
		}
	}

	// --- the lifetime matrix: resources x passes -----------------------------

	if (ImGui::CollapsingHeader("lifetime matrix"))
	{
		const int columns = 1 + passCount;

		if (columns > 1 && ImGui::BeginTable("matrix", columns,
			ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
			ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY |
			ImGuiTableFlags_SizingFixedFit,
			ImVec2(0.0f, 320.0f)))
		{
			ImGui::TableSetupColumn("resource", ImGuiTableColumnFlags_WidthFixed, 170.0f);
			for (int i = 0; i < passCount; i++)
				ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 22.0f);

			ImGui::TableSetupScrollFreeze(1, 1);

			// Header row: pass indices, full name in the tooltip.
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::TextDisabled("res \\ pass");

			for (int i = 0; i < passCount; i++)
			{
				ImGui::TableNextColumn();
				ImGui::TextDisabled("%d", i);

				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%d: %s", i, graphSnapPasses_[i].name.c_str());
			}

			auto matrixRow = [&](const std::string& name, mv::types::u32 index, bool isBuffer)
			{
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(name.c_str());

				for (int i = 0; i < passCount; i++)
				{
					ImGui::TableNextColumn();

					for (const GraphSnapAccess& access : graphSnapPasses_[i].accesses)
					{
						if (access.isBuffer != isBuffer || access.resource != index)
							continue;

						const int usage = access.usage & 7;
						ImGui::PushStyleColor(ImGuiCol_Text, kUsageColors[access.usage < 9 ? access.usage : 0]);
						ImGui::TextUnformatted(kUsageLetters[access.usage < 9 ? access.usage : 0]);
						ImGui::PopStyleColor();
						(void)usage;

						if (ImGui::IsItemHovered())
							ImGui::SetTooltip("%s\n%s: %s",
								name.c_str(), graphSnapPasses_[i].name.c_str(),
								kUsageNames[access.usage < 9 ? access.usage : 0]);

						break;
					}
				}
			};

			for (mv::types::u32 t = 0; t < (mv::types::u32)graphSnapTextures_.size(); t++)
				matrixRow(graphSnapTextures_[t].name, t, false);

			for (mv::types::u32 b = 0; b < (mv::types::u32)graphSnapBuffers_.size(); b++)
				matrixRow(graphSnapBuffers_[b].name, b, true);

			ImGui::EndTable();
		}
	}

	// --- resources and the fullscreen preview --------------------------------

	if (ImGui::CollapsingHeader("resources"))
	{
		if (ImGui::BeginTable("resTable", 5,
			ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit))
		{
			ImGui::TableSetupColumn("texture", ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableSetupColumn("size");
			ImGui::TableSetupColumn("kind");
			ImGui::TableSetupColumn("lifetime");
			ImGui::TableSetupColumn("view");
			ImGui::TableHeadersRow();

			for (const GraphSnapResource& texture : graphSnapTextures_)
			{
				ImGui::TableNextRow();
				ImGui::TableNextColumn(); ImGui::TextUnformatted(texture.name.c_str());
				ImGui::TableNextColumn();

				if (texture.imported)
					ImGui::TextDisabled("-");
				else
					ImGui::Text("%ux%u %s", texture.width, texture.height,
						(texture.format >= 0 && texture.format < 7) ? kFormatNames[texture.format] : "?");

				ImGui::TableNextColumn();
				ImGui::TextUnformatted(texture.imported ? "imported" : "transient");
				ImGui::TableNextColumn();

				if (texture.firstUse != mv::INVALID_HANDLE)
					ImGui::Text("%u..%u", texture.firstUse, texture.lastUse);
				else
					ImGui::TextDisabled("unused");

				ImGui::TableNextColumn();

				// Only imported textures survive the frame, and the UINT
				// visibility ids cannot go through a float sampler.
				const bool viewable = texture.imported &&
					texture.name.find("Visibility") == std::string::npos &&
					texture.name != "Backbuffer";

				if (viewable)
				{
					ImGui::PushID(texture.name.c_str());

					const bool active = graphPreviewName_ == texture.name;

					if (ImGui::SmallButton(active ? "viewing" : "view"))
					{
						graphPreviewName_ = active ? std::string() : texture.name;
						graphPreviewDepth_ = texture.name.find("Depth") != std::string::npos;
						graphPreviewScale_ = graphPreviewDepth_ ? 60.0f : 1.0f;
					}

					ImGui::PopID();
				}
			}

			ImGui::EndTable();
		}

		if (!graphPreviewName_.empty())
		{
			ImGui::Text("preview: %s", graphPreviewName_.c_str());
			ImGui::SameLine();

			if (ImGui::SmallButton("close"))
				graphPreviewName_.clear();

			ImGui::Checkbox("as depth", &graphPreviewDepth_);
			ImGui::SameLine();
			ImGui::SliderFloat(graphPreviewDepth_ ? "contrast" : "exposure",
				&graphPreviewScale_, graphPreviewDepth_ ? 1.0f : 0.05f,
				graphPreviewDepth_ ? 200.0f : 8.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
		}
	}

	// --- the node view: passes as boxes, resources as wires ------------------

	if (ImGui::CollapsingHeader("node view"))
	{
		// Only resources touched by more than one pass earn a wire; the rest
		// would be noise.
		std::vector<mv::types::u32> lanes;

		for (mv::types::u32 t = 0; t < (mv::types::u32)graphSnapTextures_.size(); t++)
		{
			int touches = 0;
			for (const GraphSnapPass& pass : graphSnapPasses_)
				for (const GraphSnapAccess& access : pass.accesses)
					if (!access.isBuffer && access.resource == t)
						{ touches++; break; }

			if (touches >= 2)
				lanes.push_back(t);
		}

		const float boxWidth = 130.0f;
		const float boxGap = 14.0f;
		const float boxHeight = 34.0f;
		const float laneStep = 11.0f;
		const float contentWidth = (boxWidth + boxGap) * (float)passCount + 20.0f;
		const float contentHeight = 60.0f + laneStep * (float)lanes.size() + 12.0f;

		ImGui::BeginChild("nodeView", ImVec2(0.0f, (std::min)(contentHeight + 20.0f, 340.0f)),
			ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);

		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 origin = ImGui::GetCursorScreenPos();

		for (int i = 0; i < passCount; i++)
		{
			const GraphSnapPass& pass = graphSnapPasses_[i];
			const float x0 = origin.x + 10.0f + (boxWidth + boxGap) * (float)i;
			const float y0 = origin.y + 8.0f;

			// Hot passes glow: the fill tracks the pass's share of the peak.
			const float heat = (maxMs > 0.0f && pass.gpuMs > 0.0f) ? pass.gpuMs / maxMs : 0.0f;
			const ImU32 fill = IM_COL32(
				(int)(45 + 120 * heat), (int)(55 + 30 * heat), 60, 255);

			draw->AddRectFilled({ x0, y0 }, { x0 + boxWidth, y0 + boxHeight }, fill, 4.0f);
			draw->AddRect({ x0, y0 }, { x0 + boxWidth, y0 + boxHeight }, IM_COL32(140, 150, 160, 255), 4.0f);

			char label[48];
			if (pass.gpuMs >= 0.0f)
				snprintf(label, sizeof(label), "%.*s %.1f", 12, pass.name.c_str(), pass.gpuMs);
			else
				snprintf(label, sizeof(label), "%.*s", 14, pass.name.c_str());

			draw->AddText({ x0 + 6.0f, y0 + 9.0f }, IM_COL32(230, 235, 240, 255), label);

			// An invisible button makes the box hoverable for the full story.
			ImGui::SetCursorScreenPos({ x0, y0 });
			ImGui::InvisibleButton(pass.name.c_str(), { boxWidth, boxHeight });

			if (ImGui::IsItemHovered())
			{
				ImGui::BeginTooltip();
				ImGui::Text("%d: %s", i, pass.name.c_str());

				if (pass.gpuMs >= 0.0f)
					ImGui::Text("%.2f ms, %u barriers", pass.gpuMs, pass.barriers);

				for (const GraphSnapAccess& access : pass.accesses)
				{
					const auto& list = access.isBuffer ? graphSnapBuffers_ : graphSnapTextures_;

					if (access.resource < (mv::types::u32)list.size())
						ImGui::Text("  %s %s",
							kUsageLetters[access.usage < 9 ? access.usage : 0],
							list[access.resource].name.c_str());
				}

				ImGui::EndTooltip();
			}
		}

		// The wires: one lane per shared texture, a dot at every touch.
		for (mv::types::u32 lane = 0; lane < (mv::types::u32)lanes.size(); lane++)
		{
			const mv::types::u32 t = lanes[lane];
			const float y = origin.y + 56.0f + laneStep * (float)lane;

			float previousX = -1.0f;

			for (int i = 0; i < passCount; i++)
			{
				for (const GraphSnapAccess& access : graphSnapPasses_[i].accesses)
				{
					if (access.isBuffer || access.resource != t)
						continue;

					const float x = origin.x + 10.0f + (boxWidth + boxGap) * (float)i + boxWidth * 0.5f;
					const ImU32 color = kUsageColors[access.usage < 9 ? access.usage : 0];

					if (previousX >= 0.0f)
						draw->AddLine({ previousX, y }, { x, y }, IM_COL32(110, 115, 120, 200), 1.0f);

					draw->AddCircleFilled({ x, y }, 3.0f, color);
					previousX = x;
					break;
				}
			}

			// The lane's name, at the left edge where it does not cross wires.
			draw->AddText({ origin.x + 10.0f, y - 6.0f }, IM_COL32(150, 155, 160, 160),
				graphSnapTextures_[t].name.c_str());
		}

		ImGui::SetCursorScreenPos({ origin.x, origin.y });
		ImGui::Dummy(ImVec2(contentWidth, contentHeight));

		ImGui::EndChild();
	}
}

void Engine::tick()
{
	// Before anything is recorded, so the frame that follows sees one consistent size.
	applyPendingResize();

	// A minimised window has no surface to present to. Drawing anyway means acquiring
	// from a zero-sized swap chain every frame, which is both wasted work and a stream of
	// out-of-date acquires to recover from. Nothing is presenting to pace the loop while
	// this is the case, so it has to pace itself.
	if (pendingWidth_ == 0 || pendingHeight_ == 0)
	{
		Sleep(16);
		return;
	}

	// The frame's waits come FIRST -- the in-flight fence and the present queue
	// both live inside beginFrame, and every millisecond spent blocking there
	// after the mouse was read is a millisecond of input staleness. Waiting
	// before the ImGui new-frame means the freshest possible cursor goes into
	// the camera this frame renders with.
	mv::rhi::FrameContext context = rhi_->beginFrame();

	ImGui_ImplWin32_NewFrame();
	ImGui::NewFrame();

	// The whole panel toggles on the caret key: hidden means FPS mouse mode,
	// so the branch covers everything from Begin to End.
	if (debugPanelOpen_)
	{
	ImGui::SetNextWindowPos(ImVec2(20.0f, 20.0f), ImGuiCond_FirstUseEver);
	ImGui::Begin("RHI");

	// What stays visible whatever is being tuned: the backend, the frame rate and the
	// camera. Everything else lives in a tab -- eight sections open at once had turned the
	// panel into a scroll hunt, and a tab bar is the ImGui idiom for "one of these at a
	// time is what you are working on".
	ImGui::Text("Backend: %s", useVulkan_ ? "Vulkan 1.4" : "D3D12");
	ImGui::Text("%.1f FPS (%.3f ms/frame)", ImGui::GetIO().Framerate, 1000.0f / ImGui::GetIO().Framerate);
	ImGui::Separator();
	ImGui::TextUnformatted("RMB look, WASD move, Q/E down/up, Shift fast, V debug, B virtual textures");
	ImGui::Text("Pos: %.1f %.1f %.1f", cameraPosition_.x, cameraPosition_.y, cameraPosition_.z);
	ImGui::SliderFloat("Speed", &cameraSpeed_, 0.05f, 50.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
	ImGui::SliderFloat("Look speed", &mouseSensitivity_, 0.0002f, 0.015f, "%.4f", ImGuiSliderFlags_Logarithmic);
	if (ImGui::Button("Frame model")) frameModel();
	ImGui::SameLine();
	if (ImGui::Button("Enter scene")) enterScene();
	if (terrainScene_)
	{
		ImGui::SameLine();
		if (ImGui::Button("Survey")) surveyTerrain();
	}
	ImGui::Separator();

	// One thing to know about widgets in tabs: only the selected tab's widgets run at all.
	// The dirty-flag idiom the sections use ("rebuild once the slider is let go") still
	// works, because a flag set on one visit is spent on the next -- it just cannot be
	// spent while its tab is hidden, which for a rebuild trigger is the right behaviour
	// anyway.
	if (ImGui::BeginTabBar("sections"))
	{

	if (ImGui::BeginTabItem("Scene"))
	{
		ImGui::Text("Frames in flight: %u", rhi_->framesInFlight());
		ImGui::Text("Primitives: %d", (int)scene_->primitives.size());
		ImGui::Text("Materials:  %u", materialSystem_.materialCount());
		ImGui::Text("Bindless textures: %u", materialSystem_.textureCount());
		ImGui::Separator();
		ImGui::Checkbox("Visibility buffer", &useVisibilityBuffer_);
		ImGui::TextDisabled(useVisibilityBuffer_ ? "id pass + fullscreen resolve" : "forward shading");

		ImGui::BeginDisabled(!useVisibilityBuffer_);
		ImGui::Combo("Debug", &debugMode_, kDebugModeNames, kDebugModeCount);
		ImGui::EndDisabled();
		ImGui::Separator();
		ImGui::SliderFloat("Light", &lightIntensity_, 0.0f, 10.0f);
		ImGui::SliderFloat("Ambient", &ambientIntensity_, 0.0f, 1.0f);

		ImGui::SeparatorText("GTAO");
		ImGui::BeginDisabled(!gtao_.isReady());
		ImGui::SliderFloat("AO radius", &gtaoParams_.radius, 0.3f, 5.0f, "%.1f m");
		// An exponent: 0 is exactly off, above 1 deepens the creases.
		ImGui::SliderFloat("AO intensity", &gtaoParams_.intensity, 0.0f, 3.0f);
		ImGui::EndDisabled();

		ImGui::SeparatorText("GI probes");
		ImGui::BeginDisabled(!probeGrid_.isReady());
		// How much the probes replace the global sky SH near the camera.
		ImGui::SliderFloat("GI strength", &giStrength_, 0.0f, 1.0f);

		ImGui::BeginDisabled(!probeGrid_.debugReady());
		ImGui::Checkbox("Probe debug", &giProbeDebug_);
		ImGui::EndDisabled();

		ImGui::EndDisabled();

		ImGui::SeparatorText("SSGI");
		ImGui::BeginDisabled(!ssgi_.isReady());
		ImGui::SliderFloat("SSGI strength", &ssgiStrength_, 0.0f, 2.0f);
		ImGui::EndDisabled();

		ImGui::SeparatorText("Play");

		ImGui::BeginDisabled(!terrainScene_ || !groundField_.valid());

		bool playing = !gameState_.is(mv::game::EGameState::eTitle);

		if (ImGui::Checkbox("Play mode", &playing))
		{
			// The checkbox is a view of the state machine, not a second authority:
			// it requests the same transitions the keyboard does.
			if (playing)
				startPlay();
			else
				exitToTitle();
		}

		ImGui::SameLine();
		ImGui::TextDisabled(
			gameState_.is(mv::game::EGameState::ePaused) ? "(paused)" :
			gameState_.is(mv::game::EGameState::ePlaying) ? "(playing)" : "(title)");

		ImGui::Checkbox("HUD", &hudEnabled_);

		ImGui::EndDisabled();

		ImGui::TextDisabled("WASD walk (avatar turns to follow), RMB orbit, Shift run, Space jump, E helmet, Q crate, ESC exit");

		if (const mv::game::Entity* entity = world_.get(playerEntity_))
		{
			ImGui::TextDisabled("%s: %.1f %.1f %.1f  (entities: %u, bodies: %u)%s",
				entity->name,
				entity->transform.position.x,
				entity->transform.position.y,
				entity->transform.position.z,
				world_.aliveCount(),
				physics_.bodyCount(),
				player_.grounded() ? "  on ground" : "  airborne");
		}

		// What the crosshair ray landed on, straight out of Bullet's rayTest: the
		// proof the one call sees terrain, water and props alike.
		if (gameState_.is(mv::game::EGameState::ePlaying))
		{
			if (aimValid_)
			{
				const char* kindNames[] = { "nothing", "terrain", "water", "prop", "character", "sculpt" };

				ImGui::TextDisabled("Aim: %s  %.1f m", kindNames[(mv::types::u32)aimHit_.kind], aimHit_.distance);
			}
			else
			{
				ImGui::TextDisabled("Aim: sky");
			}
		}

		ImGui::SliderFloat("Eye height", &playerParams_.eyeHeight, 1.0f, 4.0f, "%.1f m");

		// The chase camera: off is the old first person, eyes where the eyes are.
		ImGui::Checkbox("Third person", &thirdPerson_);
		ImGui::SliderFloat("Camera distance", &thirdPersonDistance_, 2.0f, 15.0f, "%.1f m");
		ImGui::SliderFloat("Camera height", &thirdPersonHeight_, 0.3f, 4.0f, "%.1f m");

		if (ImGui::Checkbox("Physics debug draw", &physicsDebugDraw_) && physicsDebugDraw_ &&
			!physicsDebugRenderer_.isReady())
		{
			physicsDebugDraw_ = false;
		}


		if (physicsDebugDraw_)
			ImGui::TextDisabled("%u lines", (mv::types::u32)physicsDebugLines_.size());

		// Logs held keys + walk speed to the debugger while any input is active,
		// for chasing keys that seem to stick under multi-key play.
		ImGui::Checkbox("Input diagnostics", &inputDiag_);

		if (audio_.isReady())
		{
			float volume = audio_.masterVolume();

			if (ImGui::SliderFloat("Master volume", &volume, 0.0f, 1.0f))
				audio_.setMasterVolume(volume);

			ImGui::TextDisabled("audio: %u voices, %u plays", audio_.activeVoices(), audio_.totalPlays());
		}

		if (foxLoaded_)
		{
			ImGui::SeparatorText("Fox");

			ImGui::Checkbox("Foot IK", &foxFootIk_);

			const mv::types::u32 current = foxAnimator_.currentClip();

			if (ImGui::BeginCombo("Clip", foxAnimator_.clipName(current)))
			{
				for (mv::types::u32 c = 0; c < foxAnimator_.clipCount(); c++)
				{
					if (ImGui::Selectable(foxAnimator_.clipName(c), c == current))
						foxAnimator_.play(c);
				}

				ImGui::EndCombo();
			}

			ImGui::SliderFloat("Anim speed", &foxSpeedScale_, 0.0f, 2.0f);

			ImGui::TextDisabled("%zu joints, at %.0f %.0f %.0f",
				foxModel_.joints.size(), foxPosition_.x, foxPosition_.y, foxPosition_.z);
		}

		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem("Clouds"))
	{
		ImGui::BeginDisabled(!clouds_.isReady());
		ImGui::Checkbox("Volumetric clouds", &cloudsEnabled_);
		ImGui::EndDisabled();

		if (!clouds_.isReady())
		{
			ImGui::TextDisabled("shaders missing");
		}
		else
		{
			ImGui::TextDisabled("%u^3 shape + %u^3 detail volumes, march at %ux%u, baked in %.0f ms",
				mv::clouds::kShapeSize, mv::clouds::kDetailSize,
				clouds_.lowResWidth(), clouds_.lowResHeight(),
				clouds_.lastBakeMilliseconds());

			// Only coverage and the seed change what is baked; everything else is read by
			// the march and takes effect immediately.
			bool& dirty = cloudsDirty_;

			ImGui::SeparatorText("Weather");

			dirty |= ImGui::SliderFloat("Coverage", &cloudParams_.coverage, 0.0f, 1.0f);

			int seed = (int)cloudParams_.seed;
			if (ImGui::InputInt("Cloud seed", &seed))
			{
				cloudParams_.seed = (mv::types::u32)seed;
				dirty = true;
			}

			ImGui::SameLine();
			if (ImGui::Button("Roll##clouds"))
			{
				cloudParams_.seed = cloudParams_.seed * 1664525u + 1013904223u;
				dirty = true;
			}

			ImGui::SliderFloat("Wind speed", &cloudParams_.windSpeed, 0.0f, 200.0f);

			ImGui::SeparatorText("Layer");

			ImGui::SliderFloat("Bottom", &cloudParams_.layerBottom, 200.0f, 6000.0f, "%.0f m");
			ImGui::SliderFloat("Top", &cloudParams_.layerTop, 400.0f, 12000.0f, "%.0f m");
			ImGui::SliderFloat("Shape scale", &cloudParams_.shapeScale, 2000.0f, 40000.0f, "%.0f m");
			ImGui::SliderFloat("Detail scale", &cloudParams_.detailScale, 100.0f, 4000.0f, "%.0f m");
			ImGui::SliderFloat("Weather scale", &cloudParams_.weatherScale, 5000.0f, 200000.0f, "%.0f m");

			// A smaller planet bends the layer down to the horizon sooner, which is what
			// keeps a slab from running to infinity in a scene a few hundred metres across.
			ImGui::SliderFloat("Planet radius", &cloudParams_.planetRadius, 20000.0f, 6360000.0f, "%.0f m", ImGuiSliderFlags_Logarithmic);

			ImGui::SeparatorText("Scattering");

			ImGui::SliderFloat("Density", &cloudParams_.densityScale, 0.0f, 4.0f);
			ImGui::SliderFloat("Extinction", &cloudParams_.extinction, 0.001f, 0.5f, "%.3f", ImGuiSliderFlags_Logarithmic);
			ImGui::SliderFloat("Detail erosion", &cloudParams_.detailStrength, 0.0f, 1.0f);
			ImGui::SliderFloat("Forward lobe", &cloudParams_.forwardScattering, 0.0f, 0.99f);
			ImGui::SliderFloat("Backward lobe", &cloudParams_.backwardScattering, 0.0f, 0.99f);
			ImGui::SliderFloat("Lobe blend", &cloudParams_.scatterBlend, 0.0f, 1.0f);
			ImGui::SliderFloat("Ambient", &cloudParams_.ambientStrength, 0.0f, 2.0f);

			ImGui::SeparatorText("Onto the scene");

			ImGui::SliderFloat("Shadow strength", &cloudParams_.shadowStrength, 0.0f, 1.0f);
			ImGui::SliderFloat("Shadow extent", &cloudParams_.shadowExtent, 500.0f, 40000.0f, "%.0f m", ImGuiSliderFlags_Logarithmic);

			int shadowSteps = (int)cloudParams_.shadowSteps;
			if (ImGui::SliderInt("Shadow steps", &shadowSteps, 4, 64))
				cloudParams_.shadowSteps = (mv::types::u32)shadowSteps;

			// Worth saying out loud, because the first reaction to a correctly implemented
			// cloud shadow here is that it is not working. The terrain is 240 metres across
			// and one cloud is twelve thousand, so the whole of it sits under a fiftieth of
			// a single cloud: the shadow is real, but it is a uniform dimming that takes
			// minutes to sweep past rather than a shape crossing the ground. Shrinking the
			// shape and weather scales is what brings the shapes down to the scene's size.
			ImGui::TextDisabled("Cloud shapes are %.0fx the terrain: expect uniform dimming",
				cloudParams_.shapeScale / (std::max)(terrainDesc_.worldSize, 1.0f));

			ImGui::SeparatorText("Cost");

			int viewSteps = (int)cloudParams_.viewSteps;
			if (ImGui::SliderInt("View steps", &viewSteps, 8, 256))
				cloudParams_.viewSteps = (mv::types::u32)viewSteps;

			int lightSteps = (int)cloudParams_.lightSteps;
			if (ImGui::SliderInt("Light steps", &lightSteps, 1, 16))
				cloudParams_.lightSteps = (mv::types::u32)lightSteps;

			ImGui::SliderFloat("Max distance", &cloudParams_.maxDistance, 5000.0f, 300000.0f, "%.0f m", ImGuiSliderFlags_Logarithmic);

			if (ImGui::Button("Rebake volumes") || (dirty && !ImGui::IsAnyItemActive()))
			{
				cloudsDirty_ = false;

				rhi_->waitIdle();
				clouds_.bake(cloudParams_);

				// The cube carries the layer now, so a different layer is a different cube.
				environmentDirty_ = true;
			}
		}

		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem("Terrain"))
	{
		if (ImGui::Checkbox("Terrain scene", &terrainScene_))
		{
			activateScene();

			if (terrainScene_)
			{
				surveyTerrain();
			}
			else
			{
				enterScene();
			}
		}

		ImGui::TextDisabled("%u triangles, %u^2 maps, built on %s in %.0f ms",
			terrain_.triangleCount(), terrain_.desc().textureSize,
			terrain_.builtOnGpu() ? "GPU" : "CPU",
			terrain_.lastBuildMilliseconds());

		// Edits accumulate into a flag rather than rebuilding as they happen: a rebuild is
		// a device wait and a hundred milliseconds of generation, which is not something to
		// do on every frame of a slider drag. It is spent when the mouse comes back up.
		bool& dirty = terrainDirty_;

		ImGui::SeparatorText("Noise");

		const char* const basisNames[] = { "Value", "Perlin", "Simplex", "Worley" };
		int basis = (int)terrainNoise_.basis;
		if (ImGui::Combo("Basis", &basis, basisNames, 4))
		{
			terrainNoise_.basis = (mv::noise::EBasis)basis;
			dirty = true;
		}

		const char* const fractalNames[] = { "Single", "fBm", "Ridged", "Billow" };
		int fractal = (int)terrainNoise_.fractal;
		if (ImGui::Combo("Fractal", &fractal, fractalNames, 4))
		{
			terrainNoise_.fractal = (mv::noise::EFractal)fractal;
			dirty = true;
		}

		int octaves = (int)terrainNoise_.octaves;
		if (ImGui::SliderInt("Octaves", &octaves, 1, 10))
		{
			terrainNoise_.octaves = (mv::types::u32)octaves;
			dirty = true;
		}

		dirty |= ImGui::SliderFloat("Frequency", &terrainNoise_.frequency, 0.5f, 16.0f);
		dirty |= ImGui::SliderFloat("Lacunarity", &terrainNoise_.lacunarity, 1.5f, 3.0f);
		dirty |= ImGui::SliderFloat("Gain", &terrainNoise_.gain, 0.2f, 0.8f);
		dirty |= ImGui::SliderFloat("Warp", &terrainNoise_.warpStrength, 0.0f, 0.6f);
		dirty |= ImGui::SliderFloat("Warp frequency", &terrainNoise_.warpFrequency, 0.5f, 8.0f);

		int seed = (int)terrainNoise_.seed;
		if (ImGui::InputInt("Seed", &seed))
		{
			terrainNoise_.seed = (mv::types::u32)seed;
			dirty = true;
		}

		ImGui::SameLine();
		if (ImGui::Button("Roll"))
		{
			terrainNoise_.seed = terrainNoise_.seed * 1664525u + 1013904223u;
			dirty = true;
		}

		ImGui::SeparatorText("Shape");

		int resolution = (int)terrainDesc_.resolution;
		if (ImGui::SliderInt("Resolution", &resolution, 65, 1025))
		{
			// Keeping it to 2^n + 1 means the quads divide evenly and the vertex spacing
			// stays uniform, which matters because the normals are differenced from it.
			int power = 64;
			while (power < resolution - 1) power *= 2;

			terrainDesc_.resolution = (mv::types::u32)power + 1;
			dirty = true;
		}

		dirty |= ImGui::SliderFloat("World size", &terrainDesc_.worldSize, 50.0f, 8000.0f, "%.0f m", ImGuiSliderFlags_Logarithmic);
		dirty |= ImGui::SliderFloat("Height", &terrainDesc_.heightScale, 2.0f, 1000.0f, "%.0f m", ImGuiSliderFlags_Logarithmic);

		ImGui::SeparatorText("Surface");

		dirty |= ImGui::SliderFloat("Rock height", &terrainDesc_.rockHeight, 0.0f, 1.0f);
		dirty |= ImGui::SliderFloat("Snow height", &terrainDesc_.snowHeight, 0.0f, 1.0f);
		dirty |= ImGui::SliderFloat("Rock slope", &terrainDesc_.rockSlope, 0.0f, 1.0f);
		// Drives the sand band in the baked material. The water surface follows it rather
		// than the other way round, so there is one waterline and not two.
		if (ImGui::SliderFloat("Shore height", &terrainDesc_.waterHeight, 0.0f, terrainDesc_.heightScale, "%.0f m"))
		{
			waterParams_.level = terrainDesc_.waterHeight;
			dirty = true;
		}

		ImGui::SeparatorText("Island edge");

		// 1.0 disables the mask outright, which the slider's top end reaches.
		dirty |= ImGui::SliderFloat("Edge falloff", &terrainDesc_.edgeFalloffStart, 0.30f, 1.0f, "%.2f");
		dirty |= ImGui::SliderFloat("Edge depth", &terrainDesc_.edgeDepth, 0.0f, 0.3f, "%.2f");
		dirty |= ImGui::SliderFloat("Coast noise", &terrainDesc_.edgeCoastNoise, 0.0f, 0.3f, "%.2f");

		{
			int dropletsK = (int)(terrainDesc_.erosionDroplets / 1000u);

			if (ImGui::SliderInt("Erosion droplets", &dropletsK, 0, 2000, "%d k"))
			{
				terrainDesc_.erosionDroplets = (mv::types::u32)dropletsK * 1000u;
				dirty = true;
			}
		}

		dirty |= ImGui::SliderFloat("LOD tolerance", &terrainDesc_.lodTolerance,
			0.0f, 5.0f, "%.1f m");

		if (ImGui::Button("Regenerate") || (dirty && !ImGui::IsAnyItemActive()))
		{
			terrainDirty_ = false;
			rebuildTerrain();
		}

		ImGui::TextDisabled("editing lives in terrain_editor.exe; \"default\".hmap loads at startup");

		ImGui::SeparatorText("Grass");

		ImGui::Checkbox("Grass", &grassParams_.enabled);

		ImGui::SliderFloat("Grass radius", &grassParams_.radius, 20.0f, 400.0f, "%.0f m");

		int bladesPerSide = (int)grassParams_.bladesPerSide;
		if (ImGui::SliderInt("Grass grid", &bladesPerSide, 50, 600))
			grassParams_.bladesPerSide = (mv::types::u32)bladesPerSide;

		ImGui::SliderFloat("Blade height", &grassParams_.bladeHeight, 0.1f, 2.0f, "%.2f m");
		ImGui::SliderFloat("Blade width", &grassParams_.bladeWidth, 0.01f, 0.3f, "%.2f m");
		ImGui::SliderFloat("Grass density", &grassParams_.density, 0.0f, 1.0f);
		ImGui::SliderFloat("Grass wind", &grassParams_.windStrength, 0.0f, 1.0f);

		ImGui::ColorEdit3("Root colour", &grassParams_.rootColor.x);
		ImGui::ColorEdit3("Tip colour", &grassParams_.tipColor.x);

		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem("Water"))
	{
		ImGui::BeginDisabled(!water_.isReady());

		ImGui::Checkbox("Water surface", &waterParams_.enabled);

		if (!water_.isReady())
			ImGui::TextDisabled("shaders missing");
		else
			ImGui::TextDisabled("analytic plane, four octaves of drifting gradient noise");

		if (ImGui::SliderFloat("Level", &waterParams_.level, 0.0f, terrainDesc_.heightScale, "%.0f m"))
		{
			// The sand band in the baked material is the same line, so moving the surface
			// moves the shore. A rebuild, which is why this is not free to drag.
			terrainDesc_.waterHeight = waterParams_.level;
			terrainDirty_ = true;
		}

		ImGui::SeparatorText("Waves");

		ImGui::SliderFloat("Wave scale", &waterParams_.waveScale, 2.0f, 120.0f, "%.0f m");
		ImGui::SliderFloat("Wave height", &waterParams_.waveHeight, 0.0f, 1.0f);
		ImGui::SliderFloat("Wave speed", &waterParams_.waveSpeed, 0.0f, 4.0f);
		ImGui::SliderFloat("Roughness", &waterParams_.roughness, 0.01f, 0.4f);

		ImGui::SeparatorText("Body");

		ImGui::ColorEdit3("Scatter", &waterParams_.scatterColor.x);
		ImGui::SliderFloat3("Extinction", &waterParams_.extinction.x, 0.0f, 0.5f, "%.3f /m");
		// The shore fade retired with the refraction: the waterline now comes out
		// of the absorption going to one as the path goes to zero.

		ImGui::SeparatorText("Surface");

		ImGui::SliderFloat("Reflection", &waterParams_.reflectionStrength, 0.0f, 1.0f);

		// The screen-space part of it: where the reflected ray lands on something visible,
		// the scene's own colour replaces the cube. Zero falls back to cube-only.
		ImGui::SliderFloat("SSR", &waterParams_.ssrStrength, 0.0f, 1.0f);

		// How much of the Snell bend reaches the screen; zero looks straight through.
		ImGui::SliderFloat("Refraction", &waterParams_.refractionStrength, 0.0f, 1.0f);

		ImGui::SliderFloat("Sun glint", &waterParams_.specularStrength, 0.0f, 60.0f);

		// A splash where the camera looks, for eyeballing the ripple sim from
		// either camera without having to lure a crate into the lake.
		ImGui::BeginDisabled(!water_.ripplesReady());

		if (ImGui::Button("Drop test ripple"))
		{
			const mv::math::Vec3 look = mv::math::normalize({
				std::cos(cameraPitch_) * std::sin(cameraYaw_),
				std::sin(cameraPitch_),
				-std::cos(cameraPitch_) * std::cos(cameraYaw_) });

			// The view ray against the surface plane, analytically: the physics ray
			// would work too, but this one works with the water disabled as a body.
			if (look.y < -1e-3f && cameraPosition_.y > waterParams_.level)
			{
				const mv::types::f32 t = (waterParams_.level - cameraPosition_.y) / look.y;

				water_.addRipple(
					{ cameraPosition_.x + look.x * t, waterParams_.level, cameraPosition_.z + look.z * t },
					1.5f, 0.4f);
			}
		}

		ImGui::EndDisabled();

		ImGui::EndDisabled();

		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem("Post"))
	{
		ImGui::TextDisabled("scene target is %s, chain runs in half float",
			"R16G16B16A16_SFLOAT");

		postStack_.ui();

		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem("Sky"))
	{
		ImGui::Checkbox("Skybox", &skyboxEnabled_);
		ImGui::SliderFloat("IBL intensity", &iblIntensity_, 0.0f, 4.0f);

		// Moving the sun invalidates the sky, its coefficients and its prefiltered chain
		// all at once, which is the point of driving them from one vector.
		//
		// The rebuild waits for the slider to be released rather than following the drag:
		// a bake costs a couple of seconds here, and running one per frame while dragging
		// would freeze the UI it is being dragged in.
		// The cycle picks up from wherever the azimuth slider was left.
		if (ImGui::Checkbox("Day cycle", &dayCycle_) && dayCycle_)
		{
			dayPhase_ = sunAzimuth_ / 6.2831853f;
			environmentRebakeTimer_ = 0.0f;
		}

		ImGui::SliderFloat("Day length", &dayLengthMinutes_, 1.0f, 30.0f, "%.0f min");

		bool sunMoved = false;

		ImGui::SliderFloat("Sun azimuth", &sunAzimuth_, 0.0f, 6.283f);
		sunMoved |= ImGui::IsItemDeactivatedAfterEdit();

		ImGui::SliderFloat("Sun elevation", &sunElevation_, -0.2f, 1.55f);
		sunMoved |= ImGui::IsItemDeactivatedAfterEdit();

		ImGui::SliderFloat("Turbidity", &skyParams_.turbidity, 1.5f, 10.0f);
		sunMoved |= ImGui::IsItemDeactivatedAfterEdit();

		ImGui::SliderFloat("Sun intensity", &skyParams_.sunIntensity, 1.0f, 60.0f);
		sunMoved |= ImGui::IsItemDeactivatedAfterEdit();

		if (sunMoved)
		{
			environmentDirty_ = true;
		}

		ImGui::TextDisabled("bake: %.1f ms on %s  (%ux%u cube, %u mips)",
			environment_.lastBakeMilliseconds(),
			environment_.bakedOnGpu() ? "GPU" : "CPU",
			mv::env::kCubeFaceSize, mv::env::kCubeFaceSize, mv::env::kMipCount);

		// The nine numbers the whole diffuse response is reconstructed from. Band 0 is the
		// average radiance over the sphere, band 1 its directional tilt.
		if (ImGui::TreeNode("SH coefficients"))
		{
			const float* sh = environment_.shCoefficients();
			static const char* kNames[] = { "L00", "L1-1", "L10", "L11", "L2-2", "L2-1", "L20", "L21", "L22" };

			for (mv::types::u32 i = 0; i < mv::env::kShCoefficientCount; i++)
			{
				ImGui::Text("%-5s % .4f % .4f % .4f", kNames[i], sh[i * 3 + 0], sh[i * 3 + 1], sh[i * 3 + 2]);
			}

			ImGui::TreePop();
		}

		ImGui::SeparatorText("Fog");

		ImGui::Checkbox("Height fog", &fogParams_.enabled);

		// Small numbers on purpose: at 0.0005 a ridge two kilometres out keeps about a
		// third of its contrast, which reads as distance rather than as weather.
		ImGui::SliderFloat("Fog density", &fogParams_.density, 0.00005f, 0.005f, "%.5f /m", ImGuiSliderFlags_Logarithmic);
		ImGui::SliderFloat("Fog falloff", &fogParams_.heightFalloff, 0.0005f, 0.05f, "%.4f /m", ImGuiSliderFlags_Logarithmic);
		ImGui::SliderFloat("Fog start", &fogParams_.startDistance, 0.0f, 2000.0f, "%.0f m");
		ImGui::SliderFloat("Fog opacity cap", &fogParams_.maxOpacity, 0.0f, 1.0f);

		ImGui::SeparatorText("Light shafts");

		ImGui::SliderFloat("Shaft intensity", &fogParams_.shaftIntensity, 0.0f, 3.0f);
		ImGui::SliderFloat("Shaft anisotropy", &fogParams_.shaftAnisotropy, 0.0f, 0.95f);
		ImGui::SliderFloat("Shaft distance", &fogParams_.shaftDistance, 200.0f, 6000.0f, "%.0f m");

		int shaftSteps = (int)fogParams_.shaftSteps;
		if (ImGui::SliderInt("Shaft steps", &shaftSteps, 0, 64))
			fogParams_.shaftSteps = (mv::types::u32)shaftSteps;

		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem("Shadows"))
	{
		ImGui::Checkbox("Cascaded shadows", &shadowEnabled_);
		ImGui::TextDisabled("%d cascades, %ux%u atlas",
			mv::shadow::kMaxCascades, mv::shadow::kAtlasSize, mv::shadow::kAtlasSize);

		// 1 is purely logarithmic, which is what makes the projected texel size roughly
		// constant; dragging towards 0 hands the near cascades their resolution back to
		// the far ones and the difference is obvious in the cascade debug view.
		ImGui::SliderFloat("Split lambda", &shadowLambda_, 0.0f, 1.0f);
		ImGui::SliderFloat("Shadow distance", &shadowDistance_, 5.0f, 8000.0f, "%.0f m", ImGuiSliderFlags_Logarithmic);
		ImGui::SliderFloat("Split near", &shadowNearDistance_, 0.05f, 5.0f);
		ImGui::SliderFloat("Depth bias", &shadowDepthBias_, 0.0f, 0.01f, "%.5f");
		ImGui::SliderFloat("Normal bias", &shadowNormalBias_, 0.0f, 8.0f);
		ImGui::SliderInt("PCF radius", &shadowPcfRadius_, 0, 3);
		ImGui::SliderFloat("Cascade blend", &shadowCascadeBlend_, 0.0f, 0.5f);

		for (mv::types::u32 i = 0; i < mv::shadow::kMaxCascades; i++)
		{
			const auto& cascade = shadowMap_.cascade(i);
			ImGui::TextDisabled("  cascade %u: to %.1f m, %.3f m/texel", i, cascade.splitDepth, cascade.texelWorldSize);
		}

		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem("Streaming"))
	{
		const auto& vtStats = virtualTextures_.stats();

		// The one control that matters here: with every page resident, turning this off has
		// to leave the image unchanged, because the page table is resolving to exactly the
		// texels the direct path would have sampled.
		ImGui::Checkbox("Virtual textures", &vtEnabled_);
		ImGui::TextDisabled("%u textures, %u pages, %u atlases (%llu MB)",
			vtStats.virtualTextureCount, vtStats.pageCount, vtStats.atlasCount,
			(unsigned long long)(vtStats.atlasBytes / (1024ull * 1024ull)));

		// Refining for an elongated footprint costs resident pages, which is why this is a
		// trade rather than a setting to turn up.
		ImGui::SliderFloat("VT anisotropy", &vtMaxAnisotropy_, 1.0f, 16.0f, "%.0f:1");

		if (vtStats.droppedPages > 0)
		{
			ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "%u pages did not fit", vtStats.droppedPages);
		}

		ImGui::Separator();
		if (ImGui::SliderInt("Forced base mip", &forcedBaseMip_, 0, 6))
		{
			// Exercises the mip-range views a streaming system will use to hide levels that
			// have not arrived yet.
			rhi_->waitIdle();
			materialSystem_.setForcedBaseMip((mv::types::u32)forcedBaseMip_);
		}

		if (useVisibilityBuffer_)
		{
			ImGui::SeparatorText("Feedback");

			// Two frames stale by construction, which is the point: reading it never stalls.
			if (const mv::types::u32* feedback = static_cast<const mv::types::u32*>(rhi_->mapBuffer(feedbackReadback_)))
			{
				const mv::types::u32 count = materialSystem_.textureCount();
				mv::types::u32 requested = 0;

				for (mv::types::u32 i = 0; i < count; i++)
				{
					if (feedback[i] != 0xFFFFFFFFu) requested++;
				}

				ImGui::Text("Textures seen on screen: %u / %u", requested, count);

				ImGui::BeginChild("feedback", ImVec2(0.0f, 140.0f), ImGuiChildFlags_Borders);
				for (mv::types::u32 i = 0; i < count; i++)
				{
					if (feedback[i] == 0xFFFFFFFFu) continue;

					ImGui::Text("texture %3u -> mip %u", i, feedback[i]);
				}
				ImGui::EndChild();

				rhi_->unmapBuffer(feedbackReadback_);
			}
		}

		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem("Graph"))
	{
		drawGraphTab();
		ImGui::EndTabItem();
	}

	ImGui::EndTabBar();
	}

	ImGui::End();
	} // debugPanelOpen_

	ImGui::Render();

	updateCamera(ImGui::GetIO().DeltaTime);

	// The layer drifts on its own clock, so a frame the camera did not move still advances
	// the weather.
	clouds_.advance(ImGui::GetIO().DeltaTime);
	water_.advance(ImGui::GetIO().DeltaTime, waterParams_);
	grass_.advance(ImGui::GetIO().DeltaTime, grassParams_);

	// beginFrame already ran at the top of tick, before input sampling.

	// The pass lambda takes its own rg::Context parameter, which shadows this one.
	const mv::types::u32 frameIndex = context.currentFrameIndex;

	const mv::math::Vec3 eye = cameraPosition_;
	const mv::math::Vec3 forward = mv::math::normalize({
		std::cos(cameraPitch_) * std::sin(cameraYaw_),
		std::sin(cameraPitch_),
		-std::cos(cameraPitch_) * std::cos(cameraYaw_) });

	// A walking eye needs a walking near plane. The fly camera's near is scaled to
	// the scene -- metres, so a ten-kilometre depth range stays usable -- but at
	// boot height that same near clips the slope right in front of the boots and
	// shows the terrain's underside. On foot the planes swap to human scale, the
	// far pulled in with the near so the depth budget is not spent on the first
	// step. Every pass that linearises depth reads these, not the fly values.
	const bool onFoot = !gameState_.is(mv::game::EGameState::eTitle);

	activeNear_ = onFoot ? 0.25f : cameraNear_;
	activeFar_ = onFoot ? (std::min)(cameraFar_, 4000.0f) : cameraFar_;

	const mv::math::Mat4 view = mv::math::lookAtRH(eye, eye + forward, { 0.0f, 1.0f, 0.0f });
	mv::math::Mat4 projection = mv::math::perspectiveRH(
		1.0472f, // 60 degrees
		(float)width_ / (float)height_,
		activeNear_,
		activeFar_);

	// Row-vector convention: view is applied first, then the projection.
	//
	// The unjittered pair is what reprojection uses. Mixing the two would make the history
	// lookup chase the sub-pixel offset instead of the surface.
	const mv::math::Mat4 viewProjNoJitter = view * projection;

	// Temporal anti-aliasing offsets the camera by a fraction of a pixel each frame. It
	// goes into the projection rather than the viewport so that everything rasterised this
	// frame moves together, and it is expressed as a shear on the z row because that is
	// what adds a constant offset in normalised device coordinates at any depth.
	const mv::math::Vec3 jitter = taa_ ? taa_->jitter(frameCounter_, width_, height_) : mv::math::Vec3{};

	projection.m[8] -= jitter.x;
	projection.m[9] -= jitter.y;

	const mv::math::Mat4 viewProj = view * projection;

	// The four side planes of the view frustum, for the grass cull. In the row-vector
	// convention a clip coordinate is dot(position, column), so the planes fall out of
	// column sums: left = col3 + col0, right = col3 - col0, and likewise for y. The four
	// side planes meet at the eye, so together they also reject everything behind the
	// camera, and the far plane is redundant against a field that ends at its own radius.
	float grassPlanes[4][4];

	for (int i = 0; i < 4; i++)
	{
		const int axis = i / 2;
		const float sign = (i % 2 == 0) ? 1.0f : -1.0f;

		float p[4];
		for (int r = 0; r < 4; r++)
			p[r] = viewProj.m[r * 4 + 3] + sign * viewProj.m[r * 4 + axis];

		const float length = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);

		for (int c = 0; c < 4; c++)
			grassPlanes[i][c] = p[c] / (std::max)(length, 1e-6f);
	}

	// Mirrors the SceneConstants cbuffer in model.hlsl.
	struct SceneConstants
	{
		float viewProj[16];
		float cameraPosition[3];  mv::types::u32 debugMode;
		float lightDirection[3];  mv::types::u32 vtEnabled;
		float lightColor[3];      float ambientIntensity;
		float cameraForward[3];   mv::types::u32 shadowEnabled;

		float cascadeViewProj[mv::shadow::kMaxCascades][16];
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

		// Padded to float4 each: a cbuffer array element is always sixteen bytes.
		float shCoefficients[mv::env::kShCoefficientCount][4];

		float prevViewProj[16];
	} sceneConstants{};

	// The buffer these go into is sized by hand, and writeBuffer does not bounds check.
	// Growing this struct past it silently corrupts whatever was suballocated next, which
	// on D3D12 is padding and on Vulkan is another live buffer.
	static_assert(sizeof(SceneConstants) <= kSceneConstantsSize, "SceneConstants outgrew its buffer");

	// Only the visibility buffer resolve honours this; the forward path has no ids to show.
	sceneConstants.debugMode = useVisibilityBuffer_ ? (mv::types::u32)debugMode_ : 0;
	sceneConstants.vtEnabled = vtEnabled_ ? 1u : 0u;

	memcpy(sceneConstants.viewProj, viewProj.m, sizeof(sceneConstants.viewProj));

	// The PBR view vector needs the eye position, which the baked-in world space vertices
	// cannot supply on their own.
	sceneConstants.cameraPosition[0] = eye.x;
	sceneConstants.cameraPosition[1] = eye.y;
	sceneConstants.cameraPosition[2] = eye.z;

	// The sun, from its azimuth and elevation. This one vector drives the sky, the shadow
	// cascades and the irradiance, so moving it moves all three together.
	const mv::math::Vec3 lightDirection = mv::math::normalize({
		-std::cos(sunElevation_) * std::sin(sunAzimuth_),
		-std::sin(sunElevation_),
		-std::cos(sunElevation_) * std::cos(sunAzimuth_) });

	// Baking sweeps six faces and their prefiltered chain, so it waits for the sun to
	// actually move rather than running every frame.
	if (environmentDirty_)
	{
		skyParams_.lightDirection = lightDirection;

		// The cloud layer goes into the cube too, so the irradiance coefficients and the
		// prefiltered reflections both carry it. Without this a surface under an overcast
		// sky is lit by, and mirrors back, a clear blue one.
		//
		// Frozen at the moment of the bake rather than following the wind: sweeping six
		// faces and their chain costs tens of milliseconds, so it happens when the sun or
		// the cloud parameters move. The layer drifts at metres per second across a scene
		// whose reflections are a blurred mip chain, which is the one place that does not
		// show.
		mv::compute::EnvironmentBaker::CloudLayer cloudLayer{};

		if (cloudsEnabled_ && clouds_.isReady())
		{
			const mv::math::Vec3 wind = clouds_.windOffset(cloudParams_);

			cloudLayer.shape = clouds_.shapeVolume();
			cloudLayer.detail = clouds_.detailVolume();
			cloudLayer.weather = clouds_.weatherMap();

			cloudLayer.windOffset[0] = wind.x;
			cloudLayer.windOffset[1] = wind.y;
			cloudLayer.windOffset[2] = wind.z;
			cloudLayer.coverageScale = 1.0f / (std::max)(cloudParams_.weatherScale, 1.0f);

			cloudLayer.planetRadius = cloudParams_.planetRadius;
			cloudLayer.layerBottom = cloudParams_.layerBottom;
			cloudLayer.layerTop = cloudParams_.layerTop;
			cloudLayer.shapeScale = cloudParams_.shapeScale;

			cloudLayer.detailScale = cloudParams_.detailScale;
			cloudLayer.detailStrength = cloudParams_.detailStrength;
			cloudLayer.densityScale = cloudParams_.densityScale;
			cloudLayer.extinction = cloudParams_.extinction;

			cloudLayer.sunColor[0] = lightIntensity_;
			cloudLayer.sunColor[1] = lightIntensity_;
			cloudLayer.sunColor[2] = lightIntensity_;
			cloudLayer.ambientStrength = cloudParams_.ambientStrength;

			cloudLayer.forwardScattering = cloudParams_.forwardScattering;
			cloudLayer.backwardScattering = cloudParams_.backwardScattering;
			cloudLayer.scatterBlend = cloudParams_.scatterBlend;

			// A third of the view march's steps. Every texel of this is about to be summed
			// into nine coefficients and blurred into a mip chain, neither of which can
			// show the difference.
			cloudLayer.steps = 32;
		}

		environment_.bake(skyParams_, cloudLayer);
		environmentDirty_ = false;

		const float* sh = environment_.shCoefficients();

		char message[512];
		sprintf_s(message,
			"Environment baked on %s in %.1f ms\n"
			"  L00  % .4f % .4f % .4f\n"
			"  L1-1 % .4f % .4f % .4f\n"
			"  L10  % .4f % .4f % .4f\n"
			"  L11  % .4f % .4f % .4f\n",
			environment_.bakedOnGpu() ? "GPU" : "CPU",
			environment_.lastBakeMilliseconds(),
			sh[0], sh[1], sh[2],
			sh[3], sh[4], sh[5],
			sh[6], sh[7], sh[8],
			sh[9], sh[10], sh[11]);

		OutputDebugStringA(message);
	}
	sceneConstants.lightDirection[0] = lightDirection.x;
	sceneConstants.lightDirection[1] = lightDirection.y;
	sceneConstants.lightDirection[2] = lightDirection.z;

	sceneConstants.lightColor[0] = lightIntensity_;
	sceneConstants.lightColor[1] = lightIntensity_;
	sceneConstants.lightColor[2] = lightIntensity_;
	sceneConstants.ambientIntensity = ambientIntensity_;

	// --- shadow cascades ------------------------------------------------------

	{
		mv::shadow::CameraView cameraView{};
		cameraView.position = eye;
		cameraView.forward = forward;
		cameraView.right = mv::math::normalize(mv::math::cross(forward, { 0.0f, 1.0f, 0.0f }));
		cameraView.up = mv::math::cross(cameraView.right, forward);
		cameraView.fovY = 1.0472f;
		cameraView.aspect = (float)width_ / (float)height_;
		cameraView.nearZ = activeNear_;

		shadowMap_.setLambda(shadowLambda_);
		shadowMap_.setDistance(shadowDistance_);
		shadowMap_.setNearDistance(shadowNearDistance_);
		shadowMap_.update(cameraView, lightDirection, scene_->boundsMin, scene_->boundsMax);

		sceneConstants.cameraForward[0] = forward.x;
		sceneConstants.cameraForward[1] = forward.y;
		sceneConstants.cameraForward[2] = forward.z;
		sceneConstants.shadowEnabled = shadowEnabled_ ? 1u : 0u;

		for (mv::types::u32 i = 0; i < mv::shadow::kMaxCascades; i++)
		{
			const mv::shadow::Cascade& cascade = shadowMap_.cascade(i);

			memcpy(sceneConstants.cascadeViewProj[i], cascade.viewProj.m, sizeof(cascade.viewProj.m));
			sceneConstants.cascadeSplits[i] = cascade.splitDepth;
			sceneConstants.cascadeTexelSize[i] = cascade.texelWorldSize;
		}

		sceneConstants.shadowDepthBias = shadowDepthBias_;
		sceneConstants.shadowNormalBias = shadowNormalBias_;
		sceneConstants.shadowPcfRadius = shadowPcfRadius_;
		sceneConstants.shadowCascadeBlend = shadowCascadeBlend_;
	}

	// Uniform across every texture, because that is all setForcedBaseMip does. A real
	// streaming system would vary it per texture and this would have to be a buffer.
	sceneConstants.forcedBaseMip = (float)forcedBaseMip_;
	sceneConstants.vtMaxAnisotropy = vtMaxAnisotropy_;

	// --- cloud shadows --------------------------------------------------------

	// Where the map ended up last time it was baked. It is baked at the top of this frame,
	// before any shading pass runs, so by the time the constants reach a shader these are
	// this frame's values.
	if (cloudsEnabled_ && clouds_.isReady() && cloudParams_.shadowStrength > 0.0f)
	{
		sceneConstants.cloudShadowStrength = cloudParams_.shadowStrength;

		const mv::math::Vec3& shadowOrigin = clouds_.shadowOrigin();
		const mv::math::Vec3& shadowRight = clouds_.shadowRight();
		const mv::math::Vec3& shadowUp = clouds_.shadowUp();

		sceneConstants.cloudShadowOrigin[0] = shadowOrigin.x;
		sceneConstants.cloudShadowOrigin[1] = shadowOrigin.y;
		sceneConstants.cloudShadowOrigin[2] = shadowOrigin.z;
		sceneConstants.cloudShadowInvExtent = 1.0f / (std::max)(clouds_.shadowExtent(), 1.0f);

		sceneConstants.cloudShadowRight[0] = shadowRight.x;
		sceneConstants.cloudShadowRight[1] = shadowRight.y;
		sceneConstants.cloudShadowRight[2] = shadowRight.z;

		sceneConstants.cloudShadowUp[0] = shadowUp.x;
		sceneConstants.cloudShadowUp[1] = shadowUp.y;
		sceneConstants.cloudShadowUp[2] = shadowUp.z;
	}
	else
	{
		sceneConstants.cloudShadowStrength = 0.0f;
	}

	// --- image based lighting -------------------------------------------------

	sceneConstants.iblIntensity = iblIntensity_;

	// Zero whenever the probe grid is not actually running, which is also what
	// makes the shading's crossfade a proper off switch.
	sceneConstants.giStrength =
		(probeGrid_.isReady() && terrainScene_) ? giStrength_ : 0.0f;

	sceneConstants.ssgiStrength = ssgi_.isReady() ? ssgiStrength_ : 0.0f;
	sceneConstants.viewportSize[0] = (float)width_;
	sceneConstants.viewportSize[1] = (float)height_;

	{
		const float* sh = environment_.shCoefficients();
		for (mv::types::u32 i = 0; i < mv::env::kShCoefficientCount; i++)
		{
			sceneConstants.shCoefficients[i][0] = sh[i * 3 + 0];
			sceneConstants.shCoefficients[i][1] = sh[i * 3 + 1];
			sceneConstants.shCoefficients[i][2] = sh[i * 3 + 2];
			sceneConstants.shCoefficients[i][3] = 0.0f;
		}
	}

	// --- temporal reprojection ------------------------------------------------

	{
		memcpy(sceneConstants.prevViewProj, prevViewProj_.m, sizeof(sceneConstants.prevViewProj));

		// The jitter in UV, so the geometry passes can subtract it back out when they write
		// velocity. NDC to UV halves it and flips Y.
		sceneConstants.jitterUv[0] = jitter.x * 0.5f;
		sceneConstants.jitterUv[1] = jitter.y * -0.5f;
	}

	rhi_->writeBuffer(sceneBuffers_[frameIndex], &sceneConstants, sizeof(sceneConstants), 0);

	// The track-mark field's frame: the occasional fade, then the belts' queued
	// stamps. Before the graph, because both of its readers -- the resolve and
	// the grass cull -- run inside it.
	trackMarks_.recordUpdate(context.cmd, ImGui::GetIO().DeltaTime);

	mv::rg::RenderGraph rg(rhi_);

	mv::rg::RGTextureHandle backbuffer = rg.importTexture("Backbuffer", context.backbuffer, mv::rg::ERGTextureUsage::Undefined);

	// The geometry passes render here rather than to the backbuffer, so the chain has
	// linear radiance to work with instead of a display image.
	mv::rg::RGTextureHandle sceneColor =
		rg.importTexture("Scene Color", postStack_.sceneColor(), mv::rg::ERGTextureUsage::ShaderRead);

	// Imported rather than a graph transient. A transient is handed back at its last use
	// and re-acquired next frame, so its handle alternates between the frames in flight;
	// the cloud pass names the depth buffer in a descriptor, and a descriptor that has to
	// be rewritten every frame is one that frames still reading it are racing against.
	//
	// Shader-read is where a sampled depth texture rests: it is the state the RHI creates
	// one in, and the state the geometry pass transitions away from and back to.
	mv::rg::RGTextureHandle sceneDepth =
		rg.importTexture("Scene Depth", sceneDepthTexture_, mv::rg::ERGTextureUsage::ShaderRead);

	mv::rg::RGTextureHandle sceneVelocity =
		rg.importTexture("Scene Velocity", velocityTexture_, mv::rg::ERGTextureUsage::ShaderRead);

	// The tail both render paths share: the post-process chain turns the scene target into
	// the backbuffer, and the UI is drawn on top of the finished image so that no effect
	// tone maps or anti-aliases it.
	auto addPostAndUiPasses = [&]()
	{

		// Grass first of the late passes. It is geometry -- it writes colour, velocity and
		// depth like the resolve did -- so it has to be in the depth buffer before the
		// clouds march it, the water tests it and the fog hazes it, all of which then
		// treat it as scenery without ever hearing about it.
		if (terrainScene_ && grassParams_.enabled && grass_.isReady())
		{
			rg.addPass(
				{
					.name = "Grass",
					.setup = [&](mv::rg::Builder& builder)
					{
						builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
						builder.accessTexture(sceneVelocity, mv::rg::ERGTextureUsage::ColorAttachment);
						builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::DepthAttachment);
					},
					.execute = [&](mv::rg::Context& context)
					{
						mv::rhi::IRHI* rhi = context.rhi();
						const mv::rhi::CommandBufferHandle cmd = context.cmd();

						// The cull is a dispatch, so it runs before the render pass the
						// draw sits inside -- the same shape as the cloud march.
						grass_.recordCull(
							cmd,
							grassParams_,
							eye,
							terrainDesc_.rockHeight,
							terrainDesc_.rockSlope,
							waterParams_.level,
							grassPlanes);

						mv::rhi::RenderPassColorTarget color{};
						color.texture = context.getTexture(sceneColor);
						color.clear = false;

						mv::rhi::RenderPassColorTarget velocity{};
						velocity.texture = context.getTexture(sceneVelocity);
						velocity.clear = false;

						mv::rhi::RenderPassDesc passDesc{};
						passDesc.colorTargets.push_back(color);
						passDesc.colorTargets.push_back(velocity);
						passDesc.depthTarget.texture = context.getTexture(sceneDepth);
						passDesc.depthTarget.clear = false;

						rhi->beginRenderPass(cmd, passDesc);

						rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
						rhi->setScissor(cmd, 0, 0, width_, height_);

						grass_.recordDraw(
							cmd,
							grassParams_,
							sceneBindGroups_[frameIndex],
							materialSystem_.bindlessBindGroup());

						rhi->endRenderPass(cmd);
					}
				}
			);
		}

		// Props: the world's entities, drawn as forward geometry right after the grass.
		// The pass exists whenever anything asks to be drawn -- the entities decide, not
		// the scene.
		{
			bool anyProp = false;

			world_.forEach([&](mv::game::EntityHandle, mv::game::Entity& entity)
			{
				anyProp |= entity.primitive != 0xFFFFFFFF;
			});

			// The pass also hosts the particle step, so it runs whenever particles
			// might be alive -- which is any time after the first play session.
			const bool anyFx = particles_.isReady();

			if ((anyProp || anyFx) && propRenderer_.isReady())
			{
				rg.addPass(
					{
						.name = "Props",
						.setup = [&](mv::rg::Builder& builder)
						{
							builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
							builder.accessTexture(sceneVelocity, mv::rg::ERGTextureUsage::ColorAttachment);
							builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::DepthAttachment);
						},
						.execute = [&](mv::rg::Context& context)
						{
							mv::rhi::IRHI* rhi = context.rhi();
							const mv::rhi::CommandBufferHandle cmd = context.cmd();

							// The particle step is a dispatch, so it runs before the
							// render pass its draw sits inside: bursts queued this
							// frame spawn, everything alive advances.
							particles_.recordSimulate(cmd, frameDeltaSeconds_);

							mv::rhi::RenderPassColorTarget color{};
							color.texture = context.getTexture(sceneColor);
							color.clear = false;

							mv::rhi::RenderPassColorTarget velocity{};
							velocity.texture = context.getTexture(sceneVelocity);
							velocity.clear = false;

							mv::rhi::RenderPassDesc passDesc{};
							passDesc.colorTargets.push_back(color);
							passDesc.colorTargets.push_back(velocity);
							passDesc.depthTarget.texture = context.getTexture(sceneDepth);
							passDesc.depthTarget.clear = false;

							rhi->beginRenderPass(cmd, passDesc);

							rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
							rhi->setScissor(cmd, 0, 0, width_, height_);

							world_.forEach([&](mv::game::EntityHandle, mv::game::Entity& entity)
							{
								if (entity.primitive >= (mv::types::u32)std::size(propAssets_))
									return;

								const PropAsset& asset = propAssets_[entity.primitive];

								if (asset.model.indexCount == 0)
									return;

								// Four hundred scattered decorations make per-entity
								// culling worth its few dot products: nothing past a
								// quarter kilometre, nothing behind the camera, nothing
								// outside the widened side planes. The 15m slack covers
								// an object's own radius; the vertical plane is skipped
								// because the world is flat enough not to need it.
								{
									const mv::math::Vec3 toEntity =
										entity.transform.position - eye;

									const mv::types::f32 distSq =
										mv::math::dot(toEntity, toEntity);

									if (distSq > 250.0f * 250.0f)
										return;

									const mv::types::f32 along = mv::math::dot(toEntity, forward);

									if (along < -15.0f)
										return;

									// tan(fov/2) * aspect, for the 60-degree vertical fov
									// every camera here uses, padded a little outward.
									const mv::math::Vec3 right = mv::math::normalize(
										mv::math::cross(forward, { 0.0f, 1.0f, 0.0f }));

									const mv::types::f32 halfWidthAt =
										along * 0.5774f * ((mv::types::f32)width_ / (mv::types::f32)height_) * 1.15f + 15.0f;

									if (std::abs(mv::math::dot(toEntity, right)) > halfWidthAt)
										return;
								}

								// Physics-driven entities render with the body's own
								// matrix -- full tumble, not just position -- and the
								// rest with their transform. The body pose is read at
								// the clock's alpha so 60 Hz simulation glides at any
								// frame rate instead of stuttering.
								mv::math::Mat4 matrix;

								if (entity.physicsBody == mv::game::kInvalidBody ||
									!physics_.bodyMatrix(entity.physicsBody, matrix, gameClock_.alpha()))
								{
									matrix = entity.transform.matrix();
								}

								// The physics shape is centred on the body's origin; the
								// mesh is wherever the file put it. Fold the bounds centre
								// out first so both agree on the middle.
								mv::math::Mat4 offset = mv::math::Mat4::identity();
								offset.m[12] = -asset.center.x;
								offset.m[13] = -asset.center.y;
								offset.m[14] = -asset.center.z;

								// The driven tank draws in two pieces: the hull as-is,
								// and the turret spun about its own ring in model space
								// before the hull matrix takes it into the world.
								if (entity.primitive == kPropTank &&
									entity.physicsBody == drivenTank_ &&
									!tankTurretPrims_.empty())
								{
									propRenderer_.recordSubset(
										cmd, asset.model, offset * matrix,
										tankHullPrims_.data(), (mv::types::u32)tankHullPrims_.size(),
										sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

									const mv::types::f32 c = std::cos(turretYaw_);
									const mv::types::f32 s = std::sin(turretYaw_);

									// T(-pivot) * rotY * T(pivot), the same yaw convention
									// as Transform::matrix, composed by hand.
									mv::math::Mat4 spin = mv::math::Mat4::identity();
									spin.m[0] = c; spin.m[2] = s;
									spin.m[8] = -s; spin.m[10] = c;
									spin.m[12] = tankTurretPivot_.x - (tankTurretPivot_.x * c + tankTurretPivot_.z * -s);
									spin.m[14] = tankTurretPivot_.z - (tankTurretPivot_.x * s + tankTurretPivot_.z * c);

									propRenderer_.recordSubset(
										cmd, asset.model, spin * offset * matrix,
										tankTurretPrims_.data(), (mv::types::u32)tankTurretPrims_.size(),
										sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

									// The gun group rides the same yaw plus its own
									// elevation about the trunnions (model Z at the gun
									// pivot). The gun points down -X, so up is a negative
									// turn about Z in this convention.
									if (!tankBarrelPrims_.empty() || !tankMantletPrims_.empty())
									{
										const mv::types::f32 ec = std::cos(-gunPitch_);
										const mv::types::f32 es = std::sin(-gunPitch_);

										mv::math::Mat4 elev = mv::math::Mat4::identity();
										elev.m[0] = ec; elev.m[1] = es;
										elev.m[4] = -es; elev.m[5] = ec;
										elev.m[12] = tankGunPivot_.x - (tankGunPivot_.x * ec + tankGunPivot_.y * -es);
										elev.m[13] = tankGunPivot_.y - (tankGunPivot_.x * es + tankGunPivot_.y * ec);

										const mv::math::Mat4 gunMatrix = elev * spin * offset * matrix;

										if (!tankBarrelPrims_.empty())
											propRenderer_.recordSubset(
												cmd, asset.model, gunMatrix,
												tankBarrelPrims_.data(), (mv::types::u32)tankBarrelPrims_.size(),
												sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

										if (!tankMantletPrims_.empty())
											propRenderer_.recordSubset(
												cmd, asset.model, gunMatrix,
												tankMantletPrims_.data(), (mv::types::u32)tankMantletPrims_.size(),
												sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());
									}

									// Each wheel about its own axle (model Z), rolled by
									// however far the tank has actually travelled. One
									// helper serves all three families; only the road
									// wheels ride the suspension -- sprockets and idlers
									// are bolted to the hull.
									auto rollPrims = [&](
										const std::vector<mv::types::u32>& prims,
										const std::vector<mv::math::Vec3>& centers,
										mv::types::f32 spin,
										bool suspension)
									{
										const mv::types::f32 wc = std::cos(spin);
										const mv::types::f32 ws = std::sin(spin);

										for (mv::types::u32 w = 0; w < (mv::types::u32)prims.size(); w++)
										{
											const mv::math::Vec3& axle = centers[w];

											mv::math::Mat4 roll = mv::math::Mat4::identity();
											roll.m[0] = wc; roll.m[1] = ws;
											roll.m[4] = -ws; roll.m[5] = wc;
											roll.m[12] = axle.x - (axle.x * wc + axle.y * -ws);
											roll.m[13] = axle.y - (axle.x * ws + axle.y * wc);

											mv::math::Mat4 wheelMatrix = roll * offset * matrix;

											// The suspension travel, straight up in world space.
											if (suspension && w < (mv::types::u32)tankWheelOffsets_.size())
												wheelMatrix.m[13] += tankWheelOffsets_[w];

											propRenderer_.recordSubset(
												cmd, asset.model, wheelMatrix,
												&prims[w], 1,
												sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());
										}
									};

									rollPrims(tankWheelPrims_, tankWheelCenters_, tankWheelSpin_, true);
									rollPrims(tankSprocketPrims_, tankSprocketCenters_, tankSprocketSpin_, false);
									rollPrims(tankIdlerPrims_, tankIdlerCenters_, tankIdlerSpin_, false);

									// The belt: links posed this frame from the rolled
									// distance and the suspension; the baked track mesh
									// stays hidden. The uv crawl remains as fallback.
									if (tankLinksReady_)
									{
										propRenderer_.recordArray(
											cmd, tankLinkModel_,
											tankLinkDriven_.data(), (mv::types::u32)tankLinkDriven_.size(),
											offset * matrix,
											sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());
									}
									else if (!tankTrackPrims_.empty())
									{
										const mv::types::f32 scroll[2] = { tankTrackScroll_, 0.0f };

										propRenderer_.recordSubset(
											cmd, asset.model, offset * matrix,
											tankTrackPrims_.data(), (mv::types::u32)tankTrackPrims_.size(),
											sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup(),
											scroll);
									}

									return;
								}

								// A parked tank with the belt built draws everything but
								// the baked tracks, plus the whole resting belt in one
								// call.
								if (entity.primitive == kPropTank && tankLinksReady_)
								{
									propRenderer_.recordSubset(
										cmd, asset.model, offset * matrix,
										tankNonTrackPrims_.data(), (mv::types::u32)tankNonTrackPrims_.size(),
										sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

									propRenderer_.record(
										cmd, tankBeltModel_, offset * matrix,
										sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

									return;
								}

								propRenderer_.record(
									cmd,
									asset.model,
									offset * matrix,
									sceneBindGroups_[frameIndex],
									materialSystem_.bindlessBindGroup());
							});

							rhi->endRenderPass(cmd);
						}
					}
				);
			}
		}

		// The fox: same targets as the props, one palette upload and one skinned
		// draw. The palette was rebuilt by the animator this frame on the CPU.
		if (foxLoaded_ && skinnedPropRenderer_.isReady())
		{
			skinnedPropRenderer_.setPalette(
				frameIndex,
				foxAnimator_.palette().data(),
				(mv::types::u32)foxAnimator_.palette().size());

			rg.addPass(
				{
					.name = "Skinned props",
					.setup = [&](mv::rg::Builder& builder)
					{
						builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
						builder.accessTexture(sceneVelocity, mv::rg::ERGTextureUsage::ColorAttachment);
						builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::DepthAttachment);
					},
					.execute = [&](mv::rg::Context& context)
					{
						mv::rhi::IRHI* rhi = context.rhi();
						const mv::rhi::CommandBufferHandle cmd = context.cmd();

						mv::rhi::RenderPassColorTarget color{};
						color.texture = context.getTexture(sceneColor);
						color.clear = false;

						mv::rhi::RenderPassColorTarget velocity{};
						velocity.texture = context.getTexture(sceneVelocity);
						velocity.clear = false;

						mv::rhi::RenderPassDesc passDesc{};
						passDesc.colorTargets.push_back(color);
						passDesc.colorTargets.push_back(velocity);
						passDesc.depthTarget.texture = context.getTexture(sceneDepth);
						passDesc.depthTarget.clear = false;

						rhi->beginRenderPass(cmd, passDesc);

						rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
						rhi->setScissor(cmd, 0, 0, width_, height_);

						mv::game::Transform transform;
						transform.position = foxPosition_;
						transform.rotation.y = foxYaw_;
						transform.scale = { foxScale_, foxScale_, foxScale_ };

						skinnedPropRenderer_.record(
							cmd,
							foxModel_,
							transform.matrix(),
							frameIndex,
							sceneBindGroups_[frameIndex],
							materialSystem_.bindlessBindGroup());

						rhi->endRenderPass(cmd);
					}
				}
			);
		}

		// The physics wireframes, on request: collected from Bullet on the CPU right
		// here at graph-build time, drawn depth-tested over the geometry. What the
		// solver collides, not what the meshes show -- which is the entire point.
		if (physicsDebugDraw_ && physicsDebugRenderer_.isReady() && physics_.isReady())
		{
			physicsDebugVertices_.clear();

			{
				physicsDebugLines_.clear();
				physics_.collectDebugLines(
					physicsDebugLines_,
					mv::debugdraw::DebugLineRenderer::kMaxVertices / 2 - 80);

				physicsDebugVertices_.reserve(physicsDebugLines_.size() * 2);

				for (const mv::game::DebugLine& line : physicsDebugLines_)
				{
					physicsDebugVertices_.push_back({
						{ line.from.x, line.from.y, line.from.z },
						{ line.color.x, line.color.y, line.color.z } });
					physicsDebugVertices_.push_back({
						{ line.to.x, line.to.y, line.to.z },
						{ line.color.x, line.color.y, line.color.z } });
				}
			}

			physicsDebugRenderer_.upload(
				frameIndex,
				physicsDebugVertices_.data(),
				(mv::types::u32)physicsDebugVertices_.size());

			if (!physicsDebugVertices_.empty())
			{
				rg.addPass(
					{
						.name = "Physics debug",
						.setup = [&](mv::rg::Builder& builder)
						{
							builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
							builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::DepthAttachment);
						},
						.execute = [&](mv::rg::Context& context)
						{
							mv::rhi::IRHI* rhi = context.rhi();
							const mv::rhi::CommandBufferHandle cmd = context.cmd();

							mv::rhi::RenderPassColorTarget color{};
							color.texture = context.getTexture(sceneColor);
							color.clear = false;

							mv::rhi::RenderPassDesc passDesc{};
							passDesc.colorTargets.push_back(color);
							passDesc.depthTarget.texture = context.getTexture(sceneDepth);
							passDesc.depthTarget.clear = false;

							rhi->beginRenderPass(cmd, passDesc);

							rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
							rhi->setScissor(cmd, 0, 0, width_, height_);

							physicsDebugRenderer_.record(
								cmd,
								frameIndex,
								sceneBindGroups_[frameIndex],
								materialSystem_.bindlessBindGroup());

							rhi->endRenderPass(cmd);
						}
					}
				);
			}
		}

		// Clouds sit between the geometry and the chain: they need the finished depth to
		// know where the terrain occludes them, and they have to be in the HDR target
		// before tone mapping so the sunlit edges bloom like everything else.
		auto addCloudsPass = [&]()
		{
			if (!cloudsEnabled_ || !clouds_.isReady())
				return;

			rg.addPass(
				{
					.name = "Clouds",
					.setup = [&](mv::rg::Builder& builder)
					{
						builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::ShaderRead);
						builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
					},
					.execute = [&](mv::rg::Context& context)
					{
						mv::rhi::IRHI* rhi = context.rhi();
						const mv::rhi::CommandBufferHandle cmd = context.cmd();

						const mv::rhi::TextureHandle depth = context.getTexture(sceneDepth);

						// The march is a dispatch, so it has to happen before the render
						// pass the composite draws inside.
						mv::clouds::CloudRenderer::View view{};
						view.position = eye;
						view.forward = forward;
						view.fovY = 1.0472f;
						view.nearZ = activeNear_;
						view.farZ = activeFar_;

						clouds_.recordMarch(
							cmd,
							cloudParams_,
							view,
							lightDirection,
							{ lightIntensity_, lightIntensity_, lightIntensity_ },
							depth);

						mv::rhi::RenderPassColorTarget target{};
						target.texture = context.getTexture(sceneColor);
						// Loaded, not cleared: the whole point is to blend into what the
						// geometry left there.
						target.clear = false;

						mv::rhi::RenderPassDesc passDesc{};
						passDesc.colorTargets.push_back(target);

						rhi->beginRenderPass(cmd, passDesc);

						rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
						rhi->setScissor(cmd, 0, 0, width_, height_);

						clouds_.recordComposite(cmd, depth);

						rhi->endRenderPass(cmd);
					}
				}
			);
		};

		auto addWaterPass = [&]()
		{
			if (!waterParams_.enabled || !water_.isReady() || !terrainScene_)
				return;

			// The SSR march is its own graph pass rather than a dispatch at the top of the
			// water pass, because the two need the scene colour in different states: the
			// march samples it, the draw renders into it, and a pass boundary is where the
			// graph knows how to turn one into the other. Everything the reflection should
			// contain -- geometry, sky, clouds when they drew first -- is in the target by
			// now, so what the march copies out is what a mirror at the surface would see.
			rg.addPass(
				{
					.name = "Water SSR",
					.setup = [&](mv::rg::Builder& builder)
					{
						builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::ShaderRead);
						builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ShaderRead);
					},
					.execute = [&](mv::rg::Context& context)
					{
						mv::water::WaterSurface::View view{};
						view.position = eye;
						view.forward = forward;
						view.fovY = 1.0472f;
						view.nearZ = activeNear_;
						view.farZ = activeFar_;
						view.width = width_;
						view.height = height_;

						// The ripple sim first, outside any render pass: a splash queued
						// this frame is in the field the surface draws this frame.
						water_.recordRipples(context.cmd());

						water_.recordSSR(
							context.cmd(),
							waterParams_,
							view,
							context.getTexture(sceneDepth),
							context.getTexture(sceneColor));
					}
				}
			);

			rg.addPass(
				{
					.name = "Water",
					.setup = [&](mv::rg::Builder& builder)
					{
						builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::ShaderRead);
						builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
					},
					.execute = [&](mv::rg::Context& context)
					{
						mv::rhi::IRHI* rhi = context.rhi();
						const mv::rhi::CommandBufferHandle cmd = context.cmd();

						mv::rhi::RenderPassColorTarget target{};
						target.texture = context.getTexture(sceneColor);
						target.clear = false;

						mv::rhi::RenderPassDesc passDesc{};
						passDesc.colorTargets.push_back(target);

						rhi->beginRenderPass(cmd, passDesc);

						rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
						rhi->setScissor(cmd, 0, 0, width_, height_);

						mv::water::WaterSurface::View view{};
						view.position = eye;
						view.forward = forward;
						view.fovY = 1.0472f;
						view.nearZ = activeNear_;
						view.farZ = activeFar_;
						view.width = width_;
						view.height = height_;

						water_.record(
							cmd,
							waterParams_,
							view,
							lightDirection,
							lightIntensity_,
							iblIntensity_,
							context.getTexture(sceneDepth),
							environment_.cubemap());

						rhi->endRenderPass(cmd);
					}
				}
			);
		};

		// Which of the two draws first is decided by where the camera is, because neither
		// pass can see the other: the water is an analytic plane that writes no depth, and
		// the clouds only test the geometry's depth buffer.
		//
		// Below the cloud base the order is clouds first. Above the water the two never
		// overlap on screen -- a ray that reaches the water is heading down, and from under
		// the layer a downward ray leaves the shell without crossing it -- and under the
		// water everything is seen through it, clouds included, so the clouds have to be in
		// the target before the water's absorption is laid over them.
		//
		// Above the cloud base that order inverts itself: the layer can now sit between the
		// camera and the lake, and a lake drawn after the composite would punch its
		// rectangle straight through the clouds. Water first, clouds blended over it.
		if (eye.y >= cloudParams_.layerBottom)
		{
			addWaterPass();
			addCloudsPass();
		}
		else
		{
			addCloudsPass();
			addWaterPass();
		}

		// Particles: alpha-blended after the water and the clouds, so spray at the
		// waterline and dust over the sea sit on top of the surface instead of being
		// painted over by it -- the water is a fullscreen analytic pass that owns every
		// sea pixel, and anything drawn before it is simply underneath. The soft depth
		// comparison still tests against the geometry, which the water never writes.
		if (particles_.isReady())
		{
			rg.addPass(
				{
					.name = "Particles",
					.setup = [&](mv::rg::Builder& builder)
					{
						builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
						builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::ShaderRead);
					},
					.execute = [&](mv::rg::Context& context)
					{
						mv::rhi::IRHI* rhi = context.rhi();
						const mv::rhi::CommandBufferHandle cmd = context.cmd();

						mv::rhi::RenderPassColorTarget color{};
						color.texture = context.getTexture(sceneColor);
						color.clear = false;

						// Colour only: the depth buffer is a texture here, sampled
						// by the soft comparison rather than bound as an attachment.
						mv::rhi::RenderPassDesc passDesc{};
						passDesc.colorTargets.push_back(color);

						rhi->beginRenderPass(cmd, passDesc);

						rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
						rhi->setScissor(cmd, 0, 0, width_, height_);

						particles_.recordDraw(
							cmd,
							sceneBindGroups_[frameIndex],
							materialSystem_.bindlessBindGroup(),
							context.getTexture(sceneDepth),
							activeNear_, activeFar_);

						rhi->endRenderPass(cmd);
					}
				}
			);
		}

		// The GI probe debug balls, on request: depth-tested lit spheres at every
		// valid probe of the live torus window, coloured by the irradiance the
		// probe actually stores.
		if (giProbeDebug_ && probeGrid_.debugReady() && probeGrid_.isReady())
		{
			rg.addPass(
				{
					.name = "GI Probe Debug",
					.setup = [&](mv::rg::Builder& builder)
					{
						builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
						builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::DepthAttachment);
					},
					.execute = [&](mv::rg::Context& context)
					{
						mv::rhi::IRHI* rhi = context.rhi();
						const mv::rhi::CommandBufferHandle cmd = context.cmd();

						mv::rhi::RenderPassColorTarget color{};
						color.texture = context.getTexture(sceneColor);
						color.clear = false;

						mv::rhi::RenderPassDesc passDesc{};
						passDesc.colorTargets.push_back(color);
						passDesc.depthTarget.texture = context.getTexture(sceneDepth);
						passDesc.depthTarget.clear = false;

						rhi->beginRenderPass(cmd, passDesc);

						rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
						rhi->setScissor(cmd, 0, 0, width_, height_);

						const mv::math::Vec3 right = mv::math::normalize(
							mv::math::cross(forward, { 0.0f, 1.0f, 0.0f }));
						const mv::math::Vec3 up = mv::math::cross(right, forward);

						probeGrid_.recordDebug(
							cmd,
							sceneBindGroups_[frameIndex],
							materialSystem_.bindlessBindGroup(),
							right, up, 0.35f);

						rhi->endRenderPass(cmd);
					}
				}
			);
		}

		// Fog is the last of the scene passes, which is what decides who fogs whom: the far
		// water hazes out with the far terrain -- its depth is the lake bed, the same
		// distance at fog scales -- and a cloud composited over a distant ridge picks up
		// the ridge's haze. Skipped underwater, where the water's own absorption is the
		// fog and a sky-coloured haze inside a lake would be neither.
		{
			const bool eyeUnderwater =
				terrainScene_ && waterParams_.enabled && eye.y < waterParams_.level;

			// Floorless sea pixels fog to the surface plane, so the fog has to
			// know where that plane is this frame.
			fogParams_.waterLevel = waterParams_.enabled ? waterParams_.level : -1e6f;

			if (fogParams_.enabled && fog_.isReady() && !eyeUnderwater)
			{
				rg.addPass(
					{
						.name = "Height Fog",
						.setup = [&](mv::rg::Builder& builder)
						{
							builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::ShaderRead);
							builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
						},
						.execute = [&](mv::rg::Context& context)
						{
							mv::rhi::IRHI* rhi = context.rhi();
							const mv::rhi::CommandBufferHandle cmd = context.cmd();

							mv::rhi::RenderPassColorTarget target{};
							target.texture = context.getTexture(sceneColor);
							target.clear = false;

							mv::rhi::RenderPassDesc passDesc{};
							passDesc.colorTargets.push_back(target);

							rhi->beginRenderPass(cmd, passDesc);

							rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
							rhi->setScissor(cmd, 0, 0, width_, height_);

							mv::fog::HeightFog::View view{};
							view.position = eye;
							view.forward = forward;
							view.fovY = 1.0472f;
							view.nearZ = activeNear_;
							view.farZ = activeFar_;
							view.width = width_;
							view.height = height_;

							// The scene set rides along for the cascade atlas and the cloud
							// shadow map the shaft march samples. The atlas is not declared
							// in this pass's setup: the resolve already left it in shader
							// read, which is the same standing assumption the post chain
							// makes when it binds this set.
							fog_.record(
								cmd,
								fogParams_,
								view,
								lightDirection,
								lightIntensity_,
								sceneBindGroups_[frameIndex],
								materialSystem_.bindlessBindGroup(),
								context.getTexture(sceneDepth));

							rhi->endRenderPass(cmd);
						}
					}
				);
			}
		}

		// The lit frame is finished here: copy it into the SSGI history, so next
		// frame's bounce samples surfaces with their sun, shadows, water and fog
		// already on them.
		if (ssgi_.isReady())
		{
			rg.addPass(
				{
					.name = "SSGI History",
					.setup = [&](mv::rg::Builder& builder)
					{
						builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ShaderRead);
					},
					.execute = [&](mv::rg::Context& context)
					{
						ssgi_.recordHistoryCopy(context.cmd(), context.getTexture(sceneColor));
					}
				}
			);
		}

		rg.addPass(
			{
				.name = "Post Process",
				.setup = [&](mv::rg::Builder& builder)
				{
					builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ShaderRead);
					builder.accessTexture(sceneVelocity, mv::rg::ERGTextureUsage::ShaderRead);
					builder.accessTexture(backbuffer, mv::rg::ERGTextureUsage::ColorAttachment);
				},
				.execute = [&](mv::rg::Context& context)
				{
					mv::post::EffectContext effectContext{};
					effectContext.rhi = context.rhi();
					effectContext.cmd = context.cmd();
					effectContext.output = context.getTexture(backbuffer);
					effectContext.sceneBindGroup = sceneBindGroups_[frameIndex];
					effectContext.bindlessBindGroup = materialSystem_.bindlessBindGroup();
					effectContext.width = width_;
					effectContext.height = height_;
					effectContext.frameIndex = frameIndex;

					postStack_.execute(effectContext);
				}
			}
		);

		// The graph viewer's fullscreen resource preview: the chosen imported
		// texture over the finished image, under the UI. Resolved by name
		// against last frame's snapshot -- imported textures are stable engine
		// resources, so the physical handle carries across.
		if (!graphPreviewName_.empty() && graphPreviewPipeline_ != mv::INVALID_HANDLE)
		{
			const GraphSnapResource* selected = nullptr;

			for (const GraphSnapResource& texture : graphSnapTextures_)
			{
				if (texture.imported && texture.name == graphPreviewName_)
				{
					selected = &texture;
					break;
				}
			}

			if (selected && selected->physical != mv::INVALID_HANDLE)
			{
				const mv::rhi::TextureHandle previewTexture = selected->physical;
				const mv::rg::ERGTextureUsage endUsage =
					(mv::rg::ERGTextureUsage)selected->endUsage;

				rg.addPass(
					{
						.name = "Graph Preview",
						.setup = [&](mv::rg::Builder& builder)
						{
							builder.accessTexture(backbuffer, mv::rg::ERGTextureUsage::ColorAttachment);
						},
						.execute = [this, previewTexture, endUsage, frameIndex, backbuffer](mv::rg::Context& context)
						{
							mv::rhi::IRHI* rhi = context.rhi();
							const mv::rhi::CommandBufferHandle cmd = context.cmd();

							// The group set is built on first use, one per frame
							// in flight so an update never races the GPU.
							if (graphPreviewGroups_.empty())
							{
								graphPreviewGroups_.resize(rhi_->framesInFlight());

								for (auto& group : graphPreviewGroups_)
								{
									mv::rhi::BindGroupDesc desc{};
									desc.layout = graphPreviewGroupLayout_;
									desc.sampledTextures.push_back({ .binding = 0, .texture = previewTexture });
									desc.samplers.push_back({
										.binding = 1,
										.sampler = {
											.filter = mv::rhi::EFilterMode::eLinear,
											.address = mv::rhi::EAddressMode::eClampToEdge },
										.arrayIndex = 0 });

									group = rhi_->createBindGroup(desc);
								}
							}

							rhi_->updateBindGroupTexture(
								graphPreviewGroups_[frameIndex], 0, 0, previewTexture);

							// Borrow the texture into the sampled state and hand
							// it back after: next frame's import declaration is
							// still the truth.
							const bool needsBarrier =
								endUsage != mv::rg::ERGTextureUsage::ShaderRead &&
								endUsage != mv::rg::ERGTextureUsage::Undefined;

							if (needsBarrier)
								rhi->textureBarrier(cmd, {
									previewTexture,
									mv::rg::convertTextureState(endUsage),
									mv::rhi::EResourceState::eShaderRead });

							mv::rhi::RenderPassColorTarget color{};
							color.texture = context.getTexture(backbuffer);
							color.clear = false;

							mv::rhi::RenderPassDesc passDesc{};
							passDesc.colorTargets.push_back(color);

							rhi->beginRenderPass(cmd, passDesc);
							rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
							rhi->setScissor(cmd, 0, 0, width_, height_);

							struct PreviewConstants
							{
								float mode;
								float scale;
								float pad[2];
							} constants{ graphPreviewDepth_ ? 1.0f : 0.0f, graphPreviewScale_, {} };

							rhi->bindGraphicsPipeline(cmd, graphPreviewPipeline_);
							rhi->bindBindGroup(cmd, graphPreviewLayout_, 0, graphPreviewGroups_[frameIndex]);
							rhi->pushConstants(cmd, graphPreviewLayout_, &constants, sizeof(constants), 0);
							rhi->draw(cmd, 3, 1, 0, 0);

							rhi->endRenderPass(cmd);

							if (needsBarrier)
								rhi->textureBarrier(cmd, {
									previewTexture,
									mv::rhi::EResourceState::eShaderRead,
									mv::rg::convertTextureState(endUsage) });
						}
					});
			}
		}

		// The frame's HUD content, queued now and drawn in the UI pass below: the
		// player's layer under the developer's.
		buildHud();
		hudRenderer_.end(frameIndex);

		rg.addPass(
			{
				.name = "UI",
				.setup = [&](mv::rg::Builder& builder)
				{
					builder.accessTexture(backbuffer, mv::rg::ERGTextureUsage::ColorAttachment);
				},
				.execute = [&](mv::rg::Context& context)
				{
					mv::rhi::IRHI* rhi = context.rhi();
					const mv::rhi::CommandBufferHandle cmd = context.cmd();

					mv::rhi::RenderPassColorTarget target{};
					target.texture = context.getTexture(backbuffer);
					// The chain already wrote every pixel.
					target.clear = false;

					mv::rhi::RenderPassDesc passDesc{};
					passDesc.colorTargets.push_back(target);

					rhi->beginRenderPass(cmd, passDesc);

					rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
					rhi->setScissor(cmd, 0, 0, width_, height_);

					hudRenderer_.record(cmd, frameIndex);
					imguiRenderer_.render(cmd, frameIndex);

					rhi->endRenderPass(cmd);
				}
			}
		);
	};

	// Imported in its resting state, which for a sampled depth target is shader-read: the
	// pass below writes it and everything after reads it, so it returns there every frame.
	mv::rg::RGTextureHandle shadowAtlas =
		rg.importTexture("Shadow Atlas", shadowMap_.texture(), mv::rg::ERGTextureUsage::ShaderRead);

	if (skyboxEnabled_)
	{
		rg.addPass(
			{
				.name = "Skybox",
				.setup = [&](mv::rg::Builder& builder)
				{
					builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
					builder.accessTexture(sceneVelocity, mv::rg::ERGTextureUsage::ColorAttachment);
				},
				.execute = [&](mv::rg::Context& context)
				{
					mv::rhi::IRHI* rhi = context.rhi();
					const mv::rhi::CommandBufferHandle cmd = context.cmd();

					mv::rhi::RenderPassColorTarget target{};
					target.texture = context.getTexture(sceneColor);
					// Cleared here rather than loading undefined contents, even though every pixel
					// is about to be written.
					target.clear = true;

					mv::rhi::RenderPassDesc passDesc{};
					passDesc.colorTargets.push_back(target);

					// The sky moves too, by rotation alone, so it writes velocity as well.
					mv::rhi::RenderPassColorTarget velocityTarget{};
					velocityTarget.texture = context.getTexture(sceneVelocity);
					velocityTarget.clear = true;
					passDesc.colorTargets.push_back(velocityTarget);

					rhi->beginRenderPass(cmd, passDesc);

					rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
					rhi->setScissor(cmd, 0, 0, width_, height_);

					const mv::rhi::PipelineLayoutHandle pipelineLayout = materialSystem_.pipelineLayout();

					rhi->bindGraphicsPipeline(cmd, skyboxPipeline_);
					rhi->bindBindGroup(cmd, pipelineLayout, 0, sceneBindGroups_[frameIndex]);
					rhi->bindBindGroup(cmd, pipelineLayout, 1, materialSystem_.bindlessBindGroup());

					rhi->draw(cmd, 3, 1, 0, 0);

					rhi->endRenderPass(cmd);
				}
			}
		);
	}

	if (cloudsEnabled_ && clouds_.isReady() && cloudParams_.shadowStrength > 0.0f)
	{
		rg.addPass(
			{
				.name = "Cloud Shadows",
				// Declares nothing: the map is owned by the cloud renderer and never enters
				// the graph, exactly as the march target does not. It reads the baked volumes
				// and writes one texture nothing else in the frame touches, so the only
				// ordering that matters is that it lands before the shading passes -- which
				// is what putting it here achieves.
				.setup = [&](mv::rg::Builder&) {},
				.execute = [&](mv::rg::Context& context)
				{
					// Centred on the camera. The map is kilometres wide and the scene is a
					// few hundred metres of it, so following the camera costs nothing and
					// means the extent never has to bound the world.
					clouds_.recordShadow(context.cmd(), cloudParams_, lightDirection, eye);
				}
			}
		);
	}

	rg.addPass(
		{
			.name = "Shadow Cascades",
			.setup = [&](mv::rg::Builder& builder)
			{
				builder.accessTexture(shadowAtlas, mv::rg::ERGTextureUsage::DepthAttachment);
			},
			.execute = [&](mv::rg::Context& context)
			{
				mv::rhi::IRHI* rhi = context.rhi();
				const mv::rhi::CommandBufferHandle cmd = context.cmd();

				// One pass over the whole atlas, cleared once. Each cascade is then a
				// viewport within it, which avoids four render passes and four barriers.
				mv::rhi::RenderPassDesc passDesc{};
				passDesc.depthTarget.texture = context.getTexture(shadowAtlas);
				passDesc.depthTarget.clear = true;
				passDesc.depthTarget.clearDepth = 1.0f;

				rhi->beginRenderPass(cmd, passDesc);

				const mv::rhi::PipelineLayoutHandle pipelineLayout = materialSystem_.pipelineLayout();

				for (mv::types::u32 cascade = 0; cascade < mv::shadow::kMaxCascades; cascade++)
				{
					mv::types::u32 tileX = 0;
					mv::types::u32 tileY = 0;
					shadowMap_.tileOrigin(cascade, tileX, tileY);

					const float resolution = (float)mv::shadow::kCascadeResolution;
					rhi->setViewport(cmd, (float)tileX, (float)tileY, resolution, resolution);
					rhi->setScissor(cmd, (mv::types::s32)tileX, (mv::types::s32)tileY,
						mv::shadow::kCascadeResolution, mv::shadow::kCascadeResolution);

					// Bound per cascade rather than once: the prop and fox casters
					// below leave their own pipelines and buffers behind.
					rhi->bindGraphicsPipeline(cmd, shadowPipeline_);
					rhi->bindBindGroup(cmd, pipelineLayout, 0, sceneBindGroups_[frameIndex]);
					rhi->bindBindGroup(cmd, pipelineLayout, 1, materialSystem_.bindlessBindGroup());

					rhi->bindVertexBuffer(cmd, 0, scene_->vertexBuffer, sizeof(mv::asset::ModelVertex), 0);
					rhi->bindIndexBuffer(cmd, scene_->indexBuffer, mv::rhi::EIndexFormat::eUint32, 0);

					for (mv::types::u32 i = 0; i < (mv::types::u32)scene_->primitives.size(); i++)
					{
						const auto& primitive = scene_->primitives[i];
						const mv::material::Material& material = materialSystem_.material(primitive.material);

						// Blended geometry has no single depth to write, so it casts nothing.
						if (material.renderState.alphaMode == mv::material::EAlphaMode::eBlend)
							continue;

						const mv::material::MaterialSystem::DrawConstants drawConstants{ i, primitive.material, cascade };
						rhi->pushConstants(cmd, pipelineLayout, &drawConstants, sizeof(drawConstants), 0);

						rhi->drawIndexed(cmd, primitive.indexCount, 1, primitive.firstIndex, 0, 0);
					}

					// Every entity-placed model casts into the same tile: props,
					// tanks, the scattered forest. Same matrix selection as the
					// colour pass -- bodies tumble, decorations stand on their
					// transforms.
					if (propRenderer_.shadowReady())
					{
						// The cascades only reach shadowDistance_ from the eye, so a
						// caster further out than that (plus a tank's worth of slack)
						// cannot land in the atlas at all. This is what keeps four
						// hundred scattered trees from being sixteen hundred draws.
						const mv::types::f32 castRange = shadowDistance_ + 25.0f;
						const mv::types::f32 castRangeSq = castRange * castRange;

						world_.forEach([&](mv::game::EntityHandle, mv::game::Entity& entity)
						{
							if (entity.primitive >= (mv::types::u32)std::size(propAssets_))
								return;

							const PropAsset& asset = propAssets_[entity.primitive];

							if (asset.model.indexCount == 0)
								return;

							const mv::types::f32 dx = entity.transform.position.x - eye.x;
							const mv::types::f32 dz = entity.transform.position.z - eye.z;

							if (dx * dx + dz * dz > castRangeSq)
								return;

							// The same interpolated pose the colour pass draws, so the
							// shadow stays glued to the tank between fixed steps.
							mv::math::Mat4 matrix;

							if (entity.physicsBody == mv::game::kInvalidBody ||
								!physics_.bodyMatrix(entity.physicsBody, matrix, gameClock_.alpha()))
							{
								matrix = entity.transform.matrix();
							}

							mv::math::Mat4 offset = mv::math::Mat4::identity();
							offset.m[12] = -asset.center.x;
							offset.m[13] = -asset.center.y;
							offset.m[14] = -asset.center.z;

							// The driven tank's turret aims with the camera, so its
							// shadow has to ride the same split the colour pass draws
							// with -- hull, wheels and tracks on the hull matrix, the
							// turret spun about its ring. Wheel roll and suspension
							// travel are silhouette-invisible and stay out.
							if (entity.primitive == kPropTank &&
								entity.physicsBody == drivenTank_ &&
								!tankTurretPrims_.empty())
							{
								const mv::math::Mat4 base = offset * matrix;

								propRenderer_.recordShadowSubset(
									cmd, asset.model, base, cascade,
									tankHullPrims_.data(), (mv::types::u32)tankHullPrims_.size(),
									sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

								if (!tankWheelPrims_.empty())
									propRenderer_.recordShadowSubset(
										cmd, asset.model, base, cascade,
										tankWheelPrims_.data(), (mv::types::u32)tankWheelPrims_.size(),
										sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

								if (!tankSprocketPrims_.empty())
									propRenderer_.recordShadowSubset(
										cmd, asset.model, base, cascade,
										tankSprocketPrims_.data(), (mv::types::u32)tankSprocketPrims_.size(),
										sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

								if (!tankIdlerPrims_.empty())
									propRenderer_.recordShadowSubset(
										cmd, asset.model, base, cascade,
										tankIdlerPrims_.data(), (mv::types::u32)tankIdlerPrims_.size(),
										sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

								// The belt's links cast only into the nearest cascade:
								// past it a link is sub-texel and the hull's own shadow
								// already covers the run.
								if (tankLinksReady_ && cascade == 0)
									propRenderer_.recordShadowArray(
										cmd, tankLinkModel_,
										tankLinkDriven_.data(), (mv::types::u32)tankLinkDriven_.size(),
										base, cascade,
										sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());
								else if (!tankLinksReady_ && !tankTrackPrims_.empty())
									propRenderer_.recordShadowSubset(
										cmd, asset.model, base, cascade,
										tankTrackPrims_.data(), (mv::types::u32)tankTrackPrims_.size(),
										sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

								const mv::types::f32 c = std::cos(turretYaw_);
								const mv::types::f32 s = std::sin(turretYaw_);

								// T(-pivot) * rotY * T(pivot), the colour pass's own
								// composition, verbatim.
								mv::math::Mat4 spin = mv::math::Mat4::identity();
								spin.m[0] = c; spin.m[2] = s;
								spin.m[8] = -s; spin.m[10] = c;
								spin.m[12] = tankTurretPivot_.x - (tankTurretPivot_.x * c + tankTurretPivot_.z * -s);
								spin.m[14] = tankTurretPivot_.z - (tankTurretPivot_.x * s + tankTurretPivot_.z * c);

								propRenderer_.recordShadowSubset(
									cmd, asset.model, spin * base, cascade,
									tankTurretPrims_.data(), (mv::types::u32)tankTurretPrims_.size(),
									sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

								// The gun group, elevation included -- the colour
								// pass's composition, verbatim.
								if (!tankBarrelPrims_.empty() || !tankMantletPrims_.empty())
								{
									const mv::types::f32 ec = std::cos(-gunPitch_);
									const mv::types::f32 es = std::sin(-gunPitch_);

									mv::math::Mat4 elev = mv::math::Mat4::identity();
									elev.m[0] = ec; elev.m[1] = es;
									elev.m[4] = -es; elev.m[5] = ec;
									elev.m[12] = tankGunPivot_.x - (tankGunPivot_.x * ec + tankGunPivot_.y * -es);
									elev.m[13] = tankGunPivot_.y - (tankGunPivot_.x * es + tankGunPivot_.y * ec);

									const mv::math::Mat4 gunBase = elev * spin * base;

									if (!tankBarrelPrims_.empty())
										propRenderer_.recordShadowSubset(
											cmd, asset.model, gunBase, cascade,
											tankBarrelPrims_.data(), (mv::types::u32)tankBarrelPrims_.size(),
											sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

									if (!tankMantletPrims_.empty())
										propRenderer_.recordShadowSubset(
											cmd, asset.model, gunBase, cascade,
											tankMantletPrims_.data(), (mv::types::u32)tankMantletPrims_.size(),
											sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());
								}

								return;
							}

							// A parked tank with the belt built: everything but the
							// baked tracks, plus the resting links into the near tiles.
							if (entity.primitive == kPropTank && tankLinksReady_)
							{
								propRenderer_.recordShadowSubset(
									cmd, asset.model, offset * matrix, cascade,
									tankNonTrackPrims_.data(), (mv::types::u32)tankNonTrackPrims_.size(),
									sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

								if (cascade == 0)
									propRenderer_.recordShadow(
										cmd, tankBeltModel_, offset * matrix, cascade,
										sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

								return;
							}

							propRenderer_.recordShadow(
								cmd, asset.model, offset * matrix, cascade,
								sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());

						});
					}

					// And the fox, deformed by the same palette the colour pass
					// will use this frame.
					if (foxLoaded_ && skinnedPropRenderer_.shadowReady())
					{
						mv::game::Transform transform;
						transform.position = foxPosition_;
						transform.rotation.y = foxYaw_;
						transform.scale = { foxScale_, foxScale_, foxScale_ };

						skinnedPropRenderer_.recordShadow(
							cmd, foxModel_, transform.matrix(), frameIndex, cascade,
							sceneBindGroups_[frameIndex], materialSystem_.bindlessBindGroup());
					}
				}

				rhi->endRenderPass(cmd);

			}
		}
	);

	if (useVisibilityBuffer_)
	{
		// Imported in its resting state, which is what the texture was created in, so the
		// barriers the graph emits line up on the first frame as well as later ones.
		mv::rg::RGTextureHandle visibility =
			rg.importTexture("Visibility", visibilityTexture_, mv::rg::ERGTextureUsage::ShaderRead);

		rg.addPass(
			{
				.name = "Visibility Pass",
				.setup = [&](mv::rg::Builder& builder)
				{
					builder.accessTexture(visibility, mv::rg::ERGTextureUsage::ColorAttachment);
					builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::DepthAttachment);
				},
				.execute = [&](mv::rg::Context& context)
				{
					mv::rhi::IRHI* rhi = context.rhi();
					const mv::rhi::CommandBufferHandle cmd = context.cmd();

					mv::rhi::RenderPassColorTarget target{};
					target.texture = context.getTexture(visibility);
					target.clear = true;
					// Zero reads back as "no geometry"; the draw index is stored biased by
					// one so a float clear of zero is all that is needed for a UINT target.
					target.clearColor[0] = 0.0f;
					target.clearColor[1] = 0.0f;
					target.clearColor[2] = 0.0f;
					target.clearColor[3] = 0.0f;

					mv::rhi::RenderPassDesc passDesc{};
					passDesc.colorTargets.push_back(target);
					passDesc.depthTarget.texture = context.getTexture(sceneDepth);
					passDesc.depthTarget.clear = true;
					passDesc.depthTarget.clearDepth = 1.0f;

					rhi->beginRenderPass(cmd, passDesc);

					rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
					rhi->setScissor(cmd, 0, 0, width_, height_);

					const mv::rhi::PipelineLayoutHandle pipelineLayout = materialSystem_.pipelineLayout();

					rhi->bindBindGroup(cmd, pipelineLayout, 0, sceneBindGroups_[frameIndex]);
					rhi->bindBindGroup(cmd, pipelineLayout, 1, materialSystem_.bindlessBindGroup());

					rhi->bindVertexBuffer(cmd, 0, scene_->vertexBuffer, sizeof(mv::asset::ModelVertex), 0);
					rhi->bindIndexBuffer(cmd, scene_->indexBuffer, mv::rhi::EIndexFormat::eUint32, 0);

					mv::rhi::PipelineHandle boundPipeline = mv::INVALID_HANDLE;

					for (mv::types::u32 i = 0; i < (mv::types::u32)scene_->primitives.size(); i++)
					{
						const auto& primitive = scene_->primitives[i];
						const mv::material::Material& material = materialSystem_.material(primitive.material);

						// A visibility buffer stores one surface per pixel, so blended
						// geometry has no place in it and would need a forward pass after.
						if (material.renderState.alphaMode == mv::material::EAlphaMode::eBlend)
							continue;

						const mv::rhi::PipelineHandle pipeline = vbPipelineCache_.get(
							{ mv::material::EAlphaMode::eOpaque, material.renderState.doubleSided });

						if (pipeline != boundPipeline)
						{
							rhi->bindGraphicsPipeline(cmd, pipeline);
							boundPipeline = pipeline;
						}

						const mv::material::MaterialSystem::DrawConstants drawConstants{ i, primitive.material };
						rhi->pushConstants(cmd, pipelineLayout, &drawConstants, sizeof(drawConstants), 0);

						rhi->drawIndexed(cmd, primitive.indexCount, 1, primitive.firstIndex, 0, 0);
					}

					rhi->endRenderPass(cmd);
				}
			}
		);

		// A slice of irradiance probe updates. Anywhere outside a render pass and
		// before the resolve works; riding just ahead of the GTAO keeps the GI
		// compute in one place.
		if (probeGrid_.isReady() && terrainScene_)
		{
			rg.addPass(
				{
					.name = "GI Probes",
					.setup = [&](mv::rg::Builder& builder)
					{
						builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::ShaderRead);
					},
					.execute = [&](mv::rg::Context& context)
					{
						mv::gi::ProbeGrid::Params params{};
						params.anchor = eye;
						params.lightDirection = lightDirection;
						params.lightIntensity = lightIntensity_;
						params.waterLevel = waterParams_.level;
						params.probesPerFrame = 256;

						probeGrid_.record(context.cmd(), params, environment_.cubemap());
					}
				}
			);
		}

		// Between the id pass and the resolve: the depth is complete, nothing has
		// shaded yet, and the AO the resolve is about to sample is of this frame.
		if (gtao_.isReady())
		{
			rg.addPass(
				{
					.name = "GTAO",
					.setup = [&](mv::rg::Builder& builder)
					{
						builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::ShaderRead);
					},
					.execute = [&](mv::rg::Context& context)
					{
						mv::gi::Gtao::View view{};
						view.forward = forward;
						view.fovY = 1.0472f;
						view.nearZ = activeNear_;
						view.farZ = activeFar_;
						view.width = width_;
						view.height = height_;

						gtao_.record(
							context.cmd(),
							gtaoParams_,
							view,
							context.getTexture(sceneDepth),
							frameCounter_);
					}
				}
			);
		}

		// The screen-space bounce, from the depth just written and the history the
		// previous frame's copy left behind.
		if (ssgi_.isReady())
		{
			rg.addPass(
				{
					.name = "SSGI",
					.setup = [&](mv::rg::Builder& builder)
					{
						builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::ShaderRead);
					},
					.execute = [&](mv::rg::Context& context)
					{
						mv::gi::Ssgi::View view{};
						view.position = eye;
						view.forward = forward;
						view.fovY = 1.0472f;
						view.nearZ = activeNear_;
						view.farZ = activeFar_;
						view.width = width_;
						view.height = height_;
						view.prevViewProj = prevViewProj_.m;

						ssgi_.record(context.cmd(), view, context.getTexture(sceneDepth), frameCounter_);
					}
				}
			);
		}

		rg.addPass(
			{
				.name = "Visibility Resolve",
				.setup = [&](mv::rg::Builder& builder)
				{
					// Declaring both usages is what makes the graph emit the render target
					// to shader read transition between the two passes.
					builder.accessTexture(visibility, mv::rg::ERGTextureUsage::ShaderRead);
					builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
					builder.accessTexture(sceneVelocity, mv::rg::ERGTextureUsage::ColorAttachment);
					// Read by the resolve, which is what makes the graph put the atlas back
					// into shader-read after the cascade pass wrote it.
					builder.accessTexture(shadowAtlas, mv::rg::ERGTextureUsage::ShaderRead);
				},
				.execute = [&](mv::rg::Context& context)
				{
					mv::rhi::IRHI* rhi = context.rhi();
					const mv::rhi::CommandBufferHandle cmd = context.cmd();

					// Before the render pass, because a dispatch cannot be recorded inside
					// one. Resets every slot to the maximum so the InterlockedMin below
					// reports what this frame asked for rather than the running minimum
					// over the whole session.
					feedbackClear_.record(cmd, 0xFFFFFFFFu);

					mv::rhi::RenderPassColorTarget target{};
					target.texture = context.getTexture(sceneColor);
					// The skybox already covered every pixel when it ran.
					target.clear = !skyboxEnabled_;
					// Black, matching the value the texture was created with: a mismatched
					// clear gives up the fast path.
					target.clearColor[0] = 0.0f;
					target.clearColor[1] = 0.0f;
					target.clearColor[2] = 0.0f;
					target.clearColor[3] = 0.0f;

					mv::rhi::RenderPassDesc passDesc{};
					passDesc.colorTargets.push_back(target);

					mv::rhi::RenderPassColorTarget velocityTarget{};
					velocityTarget.texture = context.getTexture(sceneVelocity);
					velocityTarget.clear = !skyboxEnabled_;
					passDesc.colorTargets.push_back(velocityTarget);

					rhi->beginRenderPass(cmd, passDesc);

					rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
					rhi->setScissor(cmd, 0, 0, width_, height_);

					rhi->bindGraphicsPipeline(cmd, vbShadePipeline_);
					rhi->bindBindGroup(cmd, vbShadePipelineLayout_, 0, sceneBindGroups_[frameIndex]);
					rhi->bindBindGroup(cmd, vbShadePipelineLayout_, 1, materialSystem_.bindlessBindGroup());
					rhi->bindBindGroup(cmd, vbShadePipelineLayout_, 2, vbResourceGroup_);

					// One oversized triangle covering the screen; no vertex buffer.
					rhi->draw(cmd, 3, 1, 0, 0);


					rhi->endRenderPass(cmd);

					// Pull the mip requests the pass just wrote into readback memory. What
					// the CPU maps is therefore always a couple of frames behind, which is
					// exactly what a streaming system wants: never stall on the GPU.
					rhi->copyBuffer(cmd, feedbackReadback_, feedbackBuffer_, 4096 * sizeof(mv::types::u32));
				}
			}
		);

		addPostAndUiPasses();

		rg.setTimestampsEnabled(graphTimings_);
		rg.compile();
		captureGraphSnapshot(rg);
		rg.execute();

		prevViewProj_ = viewProjNoJitter;
		frameCounter_++;

		rhi_->endFrame();
		return;
	}

	rg.addPass(
		{
			.name = "Model Pass",
			.setup = [&](mv::rg::Builder& builder)
			{
				builder.accessTexture(sceneColor, mv::rg::ERGTextureUsage::ColorAttachment);
				builder.accessTexture(sceneVelocity, mv::rg::ERGTextureUsage::ColorAttachment);
				builder.accessTexture(sceneDepth, mv::rg::ERGTextureUsage::DepthAttachment);
				builder.accessTexture(shadowAtlas, mv::rg::ERGTextureUsage::ShaderRead);
			},
			.execute = [&](mv::rg::Context& context)
			{
				mv::rhi::IRHI* rhi = context.rhi();
				const mv::rhi::CommandBufferHandle cmd = context.cmd();

				mv::rhi::RenderPassColorTarget target{};
				target.texture = context.getTexture(sceneColor);
				// The skybox already covered every pixel when it ran.
				target.clear = !skyboxEnabled_;
				target.clearColor[0] = 0.0f;
				target.clearColor[1] = 0.0f;
				target.clearColor[2] = 0.0f;
				target.clearColor[3] = 0.0f;

				mv::rhi::RenderPassDesc passDesc{};
				passDesc.colorTargets.push_back(target);

				// The second target: where each of these pixels was on screen last frame.
				mv::rhi::RenderPassColorTarget velocityTarget{};
				velocityTarget.texture = context.getTexture(sceneVelocity);
				velocityTarget.clear = !skyboxEnabled_;
				passDesc.colorTargets.push_back(velocityTarget);
				passDesc.depthTarget.texture = context.getTexture(sceneDepth);
				passDesc.depthTarget.clear = true;
				passDesc.depthTarget.clearDepth = 1.0f;

				rhi->beginRenderPass(cmd, passDesc);

				rhi->setViewport(cmd, 0.0f, 0.0f, (float)width_, (float)height_);
				rhi->setScissor(cmd, 0, 0, width_, height_);

				const mv::rhi::PipelineLayoutHandle pipelineLayout = materialSystem_.pipelineLayout();

				// Neither set changes between draws now: the scene set is per frame and the
				// bindless set holds every texture and every material at once. A draw only
				// contributes its material index.
				rhi->bindBindGroup(cmd, pipelineLayout, 0, sceneBindGroups_[frameIndex]);
				rhi->bindBindGroup(cmd, pipelineLayout, 1, materialSystem_.bindlessBindGroup());

				// All primitives live in one pair of buffers now, so these are bound once
				// and each draw is just a range within them.
				rhi->bindVertexBuffer(cmd, 0, scene_->vertexBuffer, sizeof(mv::asset::ModelVertex), 0);
				rhi->bindIndexBuffer(cmd, scene_->indexBuffer, mv::rhi::EIndexFormat::eUint32, 0);

				// Primitives arrive sorted by material, so tracking the last pipeline is
				// enough to collapse the redundant binds.
				mv::rhi::PipelineHandle boundPipeline = mv::INVALID_HANDLE;

				for (const auto& primitive : scene_->primitives)
				{
					const mv::material::Material& material = materialSystem_.material(primitive.material);

					if (material.pipeline != boundPipeline)
					{
						rhi->bindGraphicsPipeline(cmd, material.pipeline);
						boundPipeline = material.pipeline;
					}

					const mv::material::MaterialSystem::DrawConstants drawConstants{ 0, primitive.material };
					rhi->pushConstants(cmd, pipelineLayout, &drawConstants, sizeof(drawConstants), 0);

					rhi->drawIndexed(cmd, primitive.indexCount, 1, primitive.firstIndex, 0, 0);
				}


				rhi->endRenderPass(cmd);
			}
		}
	);

	addPostAndUiPasses();

	rg.setTimestampsEnabled(graphTimings_);
	rg.compile();
	captureGraphSnapshot(rg);

	rg.execute();

	prevViewProj_ = viewProjNoJitter;
	frameCounter_++;

	rhi_->endFrame();
}


extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

LRESULT CALLBACK WndProc(
    HWND hWnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam)
{
    // ImGui gets first refusal on input so it can capture the mouse and keyboard while
    // a window is hovered or a widget is active.
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return 1;

    switch (msg)
    {
    case WM_NCCREATE:
        // The engine pointer was handed to CreateWindowEx; this is the first message that
        // carries it, and stashing it here is what lets later messages reach the instance.
        SetWindowLongPtr(hWnd, GWLP_USERDATA,
            (LONG_PTR)((CREATESTRUCT*)lParam)->lpCreateParams);
        return DefWindowProc(hWnd, msg, wParam, lParam);

    case WM_SIZE:
        if (Engine* engine = (Engine*)GetWindowLongPtr(hWnd, GWLP_USERDATA))
        {
            // Recorded rather than acted on: a drag sends a message per pixel, and a
            // minimise sends a size of zero. The frame loop picks up the last one.
            engine->requestResize(LOWORD(lParam), HIWORD(lParam));
        }
        return 0;

    case WM_INPUT:
        if (Engine* engine = (Engine*)GetWindowLongPtr(hWnd, GWLP_USERDATA))
        {
            RAWINPUT raw{};
            UINT size = sizeof(raw);

            if (GetRawInputData((HRAWINPUT)lParam, RID_INPUT, &raw, &size,
                    sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
                raw.header.dwType == RIM_TYPEMOUSE &&
                !(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE))
            {
                engine->addRawMouseDelta(raw.data.mouse.lLastX, raw.data.mouse.lLastY);
            }
        }
        // Falls through to DefWindowProc on purpose: WM_INPUT needs the default
        // handler to run for cleanup even when handled.
        return DefWindowProc(hWnd, msg, wParam, lParam);

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProc(hWnd, msg, wParam, lParam);
    }
}


