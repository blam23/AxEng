#include <gtest/gtest.h>
#include <dawn/native/DawnNative.h>
#include "axeng/core/windows_include.h"

#include "axeng/core/render3d/scene_renderer.h"
#include "axeng/core/render3d/heightfield_renderer.h"
#include "axeng/core/render3d/voxel_renderer.h"
#include "axeng/core/texture.h"

#include <glm/gtc/matrix_transform.hpp>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <memory>
#include <string>
#include <vector>

namespace
{
	constexpr std::uint32_t s_size{ 128 };

	struct Image
	{
		std::vector<std::uint8_t> rgba;
		std::array<int, 4> at(int x, int y) const
		{
			const auto* p{ &rgba[(static_cast<std::size_t>(y) * s_size + static_cast<std::size_t>(x)) * 4] };
			return { p[0], p[1], p[2], p[3] };
		}
	};
}

class SceneRendererTest : public testing::Test
{
protected:
	static void SetUpTestSuite()
	{
		char systemDirectory[MAX_PATH]{};
		const auto length{ ::GetSystemDirectoryA(systemDirectory, MAX_PATH) };
		const std::string systemPath{ std::string(systemDirectory, length) + '\\' };
		const char* searchPaths[]{ systemPath.c_str() };
		dawn::native::DawnInstanceDescriptor dawnDesc{};
		dawnDesc.additionalRuntimeSearchPathsCount = 1;
		dawnDesc.additionalRuntimeSearchPaths = searchPaths;
		static const auto s_timed_wait_any{ wgpu::InstanceFeatureName::TimedWaitAny };
		wgpu::InstanceDescriptor instanceDesc{};
		instanceDesc.nextInChain = &dawnDesc;
		instanceDesc.requiredFeatureCount = 1;
		instanceDesc.requiredFeatures = &s_timed_wait_any;
		s_instance = wgpu::CreateInstance(&instanceDesc);
		if (s_instance == nullptr) return;
		wgpu::RequestAdapterOptions options{};
		options.backendType = wgpu::BackendType::D3D12;
		wgpu::Adapter adapter;
		s_instance.WaitAny(s_instance.RequestAdapter(&options, wgpu::CallbackMode::WaitAnyOnly,
			[&adapter](wgpu::RequestAdapterStatus status, wgpu::Adapter result, wgpu::StringView)
			{
				if (status == wgpu::RequestAdapterStatus::Success) adapter = std::move(result);
			}), UINT64_MAX);
		if (adapter == nullptr) return;
		// The 3D limits the engine asks for (Window::init_webgpu).
		wgpu::Limits supported{};
		adapter.GetLimits(&supported);
		wgpu::Limits limits{};
		limits.maxBindGroups = std::min<std::uint32_t>(supported.maxBindGroups, 4u);
		limits.maxStorageBufferBindingSize = std::min<std::uint64_t>(supported.maxStorageBufferBindingSize, 1ull << 30);
		limits.maxBufferSize = std::min<std::uint64_t>(supported.maxBufferSize, 1ull << 30);
		wgpu::DeviceDescriptor deviceDesc{};
		deviceDesc.requiredLimits = &limits;
		// The optional features the window asks for, where the adapter has them (GPU culling needs the indirect ones).
		static std::vector<wgpu::FeatureName> s_features{};
		s_features.clear();
		for (const auto feature : { wgpu::FeatureName::IndirectFirstInstance, wgpu::FeatureName::MultiDrawIndirect,
			wgpu::FeatureName::Float32Filterable, wgpu::FeatureName::RG11B10UfloatRenderable })
			if (adapter.HasFeature(feature)) s_features.push_back(feature);
		deviceDesc.requiredFeatureCount = s_features.size();
		deviceDesc.requiredFeatures = s_features.data();
		deviceDesc.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType, wgpu::StringView message)
			{
				ADD_FAILURE() << "WebGPU error: " << std::string_view(message.data, message.length);
			});
		s_instance.WaitAny(adapter.RequestDevice(&deviceDesc, wgpu::CallbackMode::WaitAnyOnly,
			[](wgpu::RequestDeviceStatus status, wgpu::Device result, wgpu::StringView)
			{
				if (status == wgpu::RequestDeviceStatus::Success) s_device = std::move(result);
			}), UINT64_MAX);
	}

	static void TearDownTestSuite()
	{
		s_device = nullptr;
		s_instance = nullptr;
	}

	void SetUp() override
	{
		if (s_device == nullptr) GTEST_SKIP() << "No D3D12 WebGPU device is available";
		ASSERT_TRUE(m_scene.init(s_device, s_device.GetQueue()));
		ASSERT_TRUE(m_voxels.init(m_scene));
		m_scene.add_layer(&m_voxels);
		// Looking along -Z from the origin; no fog so colours are predictable.
		m_scene.camera() = {};
		m_scene.environment().fogDensity = 0.0f;
	}

	void TearDown() override
	{
		m_voxels.shutdown();
		m_scene.shutdown();
	}

	Image render(double time = 0.0)
	{
		const auto format{ wgpu::TextureFormat::RGBA8Unorm };
		wgpu::TextureDescriptor desc{};
		desc.size = { s_size, s_size };
		desc.format = format;
		desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
		const auto target{ s_device.CreateTexture(&desc) };
		auto encoder{ s_device.CreateCommandEncoder() };
		m_scene.encode(encoder, target.CreateView(), format, 1, s_size, s_size, time);

		constexpr std::uint32_t bytesPerRow{ s_size * 4 };
		wgpu::BufferDescriptor readbackDesc{};
		readbackDesc.size = bytesPerRow * s_size;
		readbackDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
		const auto readback{ s_device.CreateBuffer(&readbackDesc) };
		wgpu::TexelCopyTextureInfo source{};
		source.texture = target;
		wgpu::TexelCopyBufferInfo destination{};
		destination.buffer = readback;
		destination.layout.bytesPerRow = bytesPerRow;
		destination.layout.rowsPerImage = s_size;
		const wgpu::Extent3D extent{ s_size, s_size };
		encoder.CopyTextureToBuffer(&source, &destination, &extent);
		const auto commands{ encoder.Finish() };
		s_device.GetQueue().Submit(1, &commands);
		bool mapped{ false };
		s_instance.WaitAny(readback.MapAsync(wgpu::MapMode::Read, 0, readbackDesc.size, wgpu::CallbackMode::WaitAnyOnly,
			[&mapped](wgpu::MapAsyncStatus status, wgpu::StringView) { mapped = status == wgpu::MapAsyncStatus::Success; }),
			UINT64_MAX);
		EXPECT_TRUE(mapped);
		Image image{ std::vector<std::uint8_t>(readbackDesc.size) };
		if (mapped)
		{
			std::memcpy(image.rgba.data(), readback.GetConstMappedRange(), readbackDesc.size);
			readback.Unmap();
		}
		return image;
	}

	// One red block's mesh.
	ax::VoxelMeshId red_block()
	{
		const std::array<std::uint8_t, 8> layers{ 255, 255, 255, 255, 220, 30, 30, 255 };
		EXPECT_TRUE(m_voxels.set_textures(1, 1, 2, layers));
		ax::voxel::VoxelChunk chunk{};
		chunk.set(0, 0, 0, 1);
		std::array<const ax::voxel::VoxelChunk*, 27> chunks{};
		chunks[13] = &chunk;
		auto padded{ std::make_unique<ax::voxel::PaddedBlocks>() };
		ax::voxel::gather_padded(chunks, *padded);
		std::vector<ax::voxel::BlockAppearance> look(2);
		look[1] = { .layers = { 1, 1, 1, 1, 1, 1 }, .visible = true, .opaque = true };
		ax::voxel::VoxelMesh mesh{};
		ax::voxel::mesh_chunk(*padded, look, mesh);
		return m_voxels.upload(mesh);
	}

	// Test blocks: 1 red, 2 a mirror (smooth metal), 3 clear glass, 4 glowing white, 5 water.
	void material_blocks()
	{
		const std::array<std::uint8_t, 24> colours{ 255, 255, 255, 255, 220, 30, 30, 255, 200, 200, 200, 255, 245, 250, 245, 0,
			255, 255, 255, 255, 40, 90, 140, 255 };
		// Flat normals; roughness rough, rough, mirror, glass, rough, water; the glowing block's emission mask.
		const std::array<std::uint8_t, 24> detail{ 128, 128, 217, 0, 128, 128, 217, 0, 128, 128, 0, 0, 128, 128, 5, 0, 128, 128, 217, 255,
			128, 128, 8, 0 };
		ASSERT_TRUE(m_voxels.set_textures(1, 1, 6, colours, detail));
		std::vector<ax::VoxelMaterial> materials(6);
		materials[2].metalness = 1.0f;
		materials[3].ior = 1.5f;
		materials[4].emissive = 40.0f;
		materials[5].ior = 1.33f;
		materials[5].absorption = { 0.45f, 0.12f, 0.06f };
		materials[5].scatter = { 0.02f, 0.06f, 0.08f };
		m_voxels.set_materials(materials);
	}

	// A mesh of the material blocks at the given places in a chunk.
	ax::VoxelMeshId material_mesh(std::span<const std::pair<glm::ivec3, ax::voxel::BlockId>> blocks)
	{
		ax::voxel::VoxelChunk chunk{};
		for (const auto& [at, id] : blocks) chunk.set(at.x, at.y, at.z, id);
		std::array<const ax::voxel::VoxelChunk*, 27> chunks{};
		chunks[13] = &chunk;
		auto padded{ std::make_unique<ax::voxel::PaddedBlocks>() };
		ax::voxel::gather_padded(chunks, *padded);
		std::vector<ax::voxel::BlockAppearance> look(6);
		for (std::uint16_t id{ 1 }; id < 6; ++id)
			look[id] = { .layers = { id, id, id, id, id, id }, .visible = true, .opaque = id != 3 && id != 5,
				.translucentGroup = static_cast<std::uint16_t>(id == 3 ? 1 : (id == 5 ? 2 : 0)) };
		ax::voxel::VoxelMesh mesh{};
		ax::voxel::mesh_chunk(*padded, look, mesh);
		return m_voxels.upload(mesh);
	}

	// A night with nothing lit but what glows.
	void darkness()
	{
		auto& env{ m_scene.environment() };
		env.sunColour = glm::vec3{ 0.0f };
		env.ambient = glm::vec3{ 0.0f };
		env.skyZenith = env.skyHorizon = env.groundColour = glm::vec3{ 0.0005f };
		env.lightShafts = 0.0f;
	}

	// Writes an image as <name>.png into the folder AX_TEST_IMAGES names, if it is set (for looking at a failing test).
	static void save(const Image& image, const std::string& name)
	{
		std::string folder{};
#ifdef _WIN32
		char* value{ nullptr };
		std::size_t length{ 0 };
		if (_dupenv_s(&value, &length, "AX_TEST_IMAGES") == 0 && value)
		{
			folder = value;
			std::free(value);
		}
#else
		if (const char* value{ std::getenv("AX_TEST_IMAGES") }) folder = value;
#endif
		if (folder.empty()) return;
		(void)ax::write_png(std::filesystem::path{ folder } / (name + ".png"), s_size, s_size, 4, image.rgba.data(), s_size * 4);
	}

	// Where a camera-relative point lands in the image.
	glm::ivec2 pixel_of(const glm::vec3& relative)
	{
		const auto clip{ m_scene.camera().view_projection(1.0f) * glm::vec4{ relative, 1.0f } };
		const glm::vec2 ndc{ clip.x / clip.w, clip.y / clip.w };
		return { static_cast<int>((ndc.x * 0.5f + 0.5f) * s_size), static_cast<int>((0.5f - ndc.y * 0.5f) * s_size) };
	}

	static inline wgpu::Instance s_instance{};
	static inline wgpu::Device s_device{};
	ax::SceneRenderer m_scene{};
	ax::VoxelRenderer m_voxels{};
};

TEST_F(SceneRendererTest, EmptySceneIsSky)
{
	const auto image{ render() };
	const auto top{ image.at(64, 2) }, middle{ image.at(64, 64) };
	// Blue sky, bluer towards the zenith than at the horizon.
	EXPECT_GT(top[2], top[0]);
	EXPECT_GE(middle[0], top[0]);
	EXPECT_EQ(top[3], 255);
}

TEST_F(SceneRendererTest, BlockInFrontIsDrawnAndCulledBehind)
{
	// The CPU's culling: its statistics are this frame's (GpuCullingDrawsTheSameAsCpuCulling covers the GPU's).
	m_voxels.set_gpu_culling(false);
	const auto mesh{ red_block() };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);
	// A unit block centred 3 blocks ahead.
	const auto inFront{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, -3.5 }) };
	m_voxels.draw(mesh, inFront, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	auto image{ render() };
	const auto centre{ image.at(64, 64) };
	EXPECT_GT(centre[0], centre[1] + 40) << centre[0] << "," << centre[1] << "," << centre[2];
	EXPECT_GT(centre[0], centre[2] + 40);
	EXPECT_EQ(m_voxels.stats().drawn, 1u);

	// Behind the camera: culled, so the centre is sky again.
	const auto behind{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, 2.5 }) };
	m_voxels.draw(mesh, behind, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	image = render();
	EXPECT_EQ(m_voxels.stats().culled, 1u);
	EXPECT_GT(image.at(64, 64)[2], image.at(64, 64)[0]);
}

TEST_F(SceneRendererTest, FarFromTheOriginStaysPrecise)
{
	const auto mesh{ red_block() };
	// A billion blocks out, the camera-relative path keeps the block exactly where it is drawn near the origin.
	const glm::dvec3 far{ 1'000'000'000.0, 200.0, -2'000'000'000.0 };
	m_scene.camera().position = far;
	m_voxels.draw(mesh, glm::translate(glm::dmat4{ 1.0 }, far + glm::dvec3{ -0.5, -0.5, -3.5 }), glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	const auto image{ render() };
	const auto centre{ image.at(64, 64) };
	EXPECT_GT(centre[0], centre[2] + 40);
}

TEST_F(SceneRendererTest, EveryTonemapOperatorRenders)
{
	const auto mesh{ red_block() };
	for (std::uint32_t op{}; op < ax::tonemap_operator_count; ++op)
	{
		m_scene.environment().tonemap.op = static_cast<ax::TonemapOperator>(op);
		m_voxels.draw(mesh, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, -3.5 }), glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
		const auto image{ render() };
		const auto centre{ image.at(64, 64) };
		EXPECT_GT(centre[0], centre[2]) << ax::tonemap_operator_name(static_cast<ax::TonemapOperator>(op));
		EXPECT_GT(centre[0], 20) << ax::tonemap_operator_name(static_cast<ax::TonemapOperator>(op));
	}
	// More exposure is brighter.
	m_scene.environment().tonemap.op = ax::TonemapOperator::AcesFitted;
	m_scene.environment().tonemap.exposure = -2.0f;
	const auto dark{ render().at(64, 2) };
	m_scene.environment().tonemap.exposure = 1.0f;
	const auto bright{ render().at(64, 2) };
	EXPECT_GT(bright[2], dark[2]);
}

TEST_F(SceneRendererTest, ReleasedMeshSpaceIsReused)
{
	const auto first{ red_block() };
	m_voxels.release(first);
	const auto second{ red_block() };
	EXPECT_NE(second, first);
	m_voxels.draw(second, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, -3.5 }), glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	render();
	EXPECT_EQ(m_voxels.stats().poolQuads, 6u);
}

TEST_F(SceneRendererTest, InsetShowsItsOwnCameraInItsRectangle)
{
	// The main camera looks along -Z at sky; a block lies behind it, which an inset camera turned round sees.
	const auto mesh{ red_block() };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);
	const auto behind{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, 2.5 }) };
	const auto id{ m_scene.add_inset() };
	auto* inset{ m_scene.inset(id) };
	ASSERT_NE(inset, nullptr);
	inset->camera.yaw = 3.14159265f;
	inset->x = 80;
	inset->y = 16;
	inset->width = 32;
	inset->height = 32;
	m_voxels.draw(mesh, behind, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	const auto image{ render() };
	// The block fills the inset's middle; outside it the main view's sky is untouched.
	const auto inside{ image.at(96, 32) };
	EXPECT_GT(inside[0], inside[2] + 40) << inside[0] << "," << inside[1] << "," << inside[2];
	const auto sky{ image.at(64, 64) };
	EXPECT_GT(sky[2], sky[0]);
	const auto beside{ image.at(70, 32) };
	EXPECT_GT(beside[2], beside[0]);
	// The main view's statistics: the block is behind it.
	EXPECT_EQ(m_voxels.stats().drawn, 0u);
}

TEST_F(SceneRendererTest, InsetsHangingOffTheFrameAreCutAndRemovedOnesGo)
{
	const auto mesh{ red_block() };
	const auto inFront{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, -3.5 }) };
	const auto id{ m_scene.add_inset() };
	auto* inset{ m_scene.inset(id) };
	ASSERT_NE(inset, nullptr);
	// Mostly off the bottom right corner, with shadows off.
	inset->x = 112;
	inset->y = 112;
	inset->width = 64;
	inset->height = 64;
	inset->shadows = false;
	m_voxels.draw(mesh, inFront, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	auto image{ render() };
	// The main view shows the block; the inset's visible corner shows sky (its camera looks above the block's edge).
	EXPECT_GT(image.at(64, 64)[0], image.at(64, 64)[2] + 40);
	EXPECT_GT(image.at(120, 120)[2], image.at(120, 120)[0]);

	m_scene.remove_inset(id);
	EXPECT_EQ(m_scene.inset(id), nullptr);
	EXPECT_EQ(m_scene.inset_count(), 0u);
	// Nothing was drawn this frame: the block is gone (draws last a frame).
	image = render();
	EXPECT_GT(image.at(64, 64)[2], image.at(64, 64)[0]);
}

TEST_F(SceneRendererTest, BloomSpreadsLightRoundAGlowingBlock)
{
	material_blocks();
	darkness();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	const std::array<std::pair<glm::ivec3, ax::voxel::BlockId>, 1> blocks{ { { { 0, 0, 0 }, 4 } } };
	const auto mesh{ material_mesh(blocks) };
	const auto at{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, -8.5 }) };
	const auto draw{ [&]() { m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f }); } };
	env.tonemap.bloom = false;
	draw();
	const auto without{ render() };
	env.tonemap.bloom = true;
	env.tonemap.bloomStrength = 0.1f;
	draw();
	const auto with{ render() };
	// The block glows either way; a little way off it, only bloom lights the dark.
	EXPECT_GT(with.at(64, 64)[0], 200);
	EXPECT_GT(without.at(64, 64)[0], 200);
	const auto off{ pixel_of({ 0.0f, 0.0f, -8.0f }) + glm::ivec2{ 14, 0 } };
	EXPECT_LT(without.at(off.x, off.y)[0], 8);
	EXPECT_GT(with.at(off.x, off.y)[0], without.at(off.x, off.y)[0] + 20) << with.at(off.x, off.y)[0];
	// Bloom fades with distance.
	EXPECT_GT(with.at(off.x, off.y)[0], with.at(off.x + 24, off.y)[0]);
}

TEST_F(SceneRendererTest, AutoExposureBrightensADarkSceneOverFrames)
{
	const auto mesh{ red_block() };
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	const auto at{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, -3.5 }) };
	double time{};
	// Used to daylight first.
	for (int frame{}; frame < 4; ++frame)
	{
		m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
		render(time);
		time += 0.1;
	}
	// Then dusk falls at once: dark at first, brighter as the eye adapts, within its limit.
	env.sunColour *= 0.06f;
	env.ambient *= 0.06f;
	env.skyZenith *= 0.06f;
	env.skyHorizon *= 0.06f;
	env.groundColour *= 0.06f;
	std::vector<int> centre{};
	for (int frame{}; frame < 40; ++frame)
	{
		m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
		centre.push_back(render(time).at(64, 64)[0]);
		time += 0.1;
	}
	EXPECT_GT(centre.back(), centre.front() + 25) << centre.front() << " -> " << centre.back();
	EXPECT_GE(centre[20], centre[2]);
	// Without it the exposure stays put.
	env.tonemap.autoExposure = false;
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	EXPECT_LT(render(time).at(64, 64)[0], centre.back() - 20);
}

TEST_F(SceneRendererTest, TemporalAntiAliasingConvergesAndHoldsStill)
{
	// A glowing block in the dark: each pixel is either all block or all darkness, unless its edge is anti-aliased.
	material_blocks();
	darkness();
	auto& env{ m_scene.environment() };
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	const std::array<std::pair<glm::ivec3, ax::voxel::BlockId>, 1> blocks{ { { { 0, 0, 0 }, 4 } } };
	const auto mesh{ material_mesh(blocks) };
	// Rolled, so the block's edges cross the pixels at a slant.
	m_scene.camera().roll = 0.35f;
	const auto at{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, -4.5 }) };
	// Pixels part way between the block and the dark.
	const auto blended{ [](const Image& image)
	{
		int count{};
		for (int y{}; y < 128; ++y)
			for (int x{}; x < 128; ++x)
			{
				const auto p{ image.at(x, y) };
				if (p[0] > 40 && p[0] < 200) ++count;
			}
		return count;
	} };
	env.temporalAntiAliasing = false;
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	const auto aliased{ render() };

	env.temporalAntiAliasing = true;
	std::vector<Image> frames{};
	for (int frame{}; frame < 32; ++frame)
	{
		m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
		frames.push_back(render(frame / 60.0));
	}
	// The block's outline is about 90 pixels long: without anti-aliasing hardly any of it is part covered, with it a
	// good share.
	EXPECT_LT(blended(aliased), 12) << blended(aliased);
	EXPECT_GT(blended(frames.back()), 24) << blended(frames.back());
	EXPECT_GT(blended(frames.back()), blended(aliased) * 3);
	// Converged: the last frames barely differ, though each is jittered.
	int largest{};
	for (std::size_t index{}; index < frames.back().rgba.size(); ++index)
		largest = std::max(largest, std::abs(frames.back().rgba[index] - frames[frames.size() - 2].rgba[index]));
	EXPECT_LE(largest, 16);
	// And the block is still where it was, as bright.
	EXPECT_GT(frames.back().at(64, 64)[0], 220);
}

TEST_F(SceneRendererTest, ReflectionsShowABlockInAMirror)
{
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.lightShafts = 0.0f;
	// A mirror floor, a red block standing on it, the camera looking down at them.
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	for (int z{}; z < 12; ++z)
		for (int x{}; x < 12; ++x) blocks.push_back({ { x, 0, z }, 2 });
	blocks.push_back({ { 6, 1, 4 }, 1 });
	blocks.push_back({ { 6, 2, 4 }, 1 });
	const auto mesh{ material_mesh(blocks) };
	const glm::dvec3 origin{ -6.5, -3.0, -12.0 };
	m_scene.camera().pitch = -0.3f;
	const auto at{ glm::translate(glm::dmat4{ 1.0 }, origin) };
	// The block's reflection: its middle mirrored in the floor's top (y = 1 in the chunk).
	const glm::vec3 mirrored{ glm::vec3{ origin } + glm::vec3{ 6.5f, 1.0f - 1.0f, 4.5f } };
	const auto where{ pixel_of(mirrored) };
	ASSERT_TRUE(where.x > 0 && where.x < 128 && where.y > 0 && where.y < 128);
	env.reflections = false;
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
	const auto sky{ render().at(where.x, where.y) };
	env.reflections = true;
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
	const auto image{ render() };
	const auto reflected{ image.at(where.x, where.y) };
	// Without screen-space reflections the mirror shows the sky; with them, the red block.
	EXPECT_GT(sky[2], sky[0]) << sky[0] << "," << sky[1] << "," << sky[2];
	EXPECT_GT(reflected[0], reflected[2] + 30) << reflected[0] << "," << reflected[1] << "," << reflected[2];
}

TEST_F(SceneRendererTest, TracedReflectionsShowWhatIsBehindTheCamera)
{
	// A mirror wall ahead; behind the camera a red wall with a glowing block in it. The screen holds neither.
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.lightShafts = 0.0f;
	env.clouds = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.sunDirection = glm::normalize(glm::vec3{ 0.1f, 0.6f, -0.8f });	// (onto the red wall)
	env.sunColour = { 2.5f, 2.5f, 2.5f };
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	const auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
	for (int y{ 4 }; y < 28; ++y)
		for (int x{ 4 }; x < 28; ++x)
		{
			blocks.push_back({ { x, y, 8 }, 2 });
			blocks.push_back({ { x, y, 26 }, static_cast<ax::voxel::BlockId>(x < 16 ? 1 : 4) });
		}
	for (const auto& [at, id] : blocks) chunk->set(at.x, at.y, at.z, id);
	// Plants all the way across between them (only the volume has them): far thinner than their voxels, so no ray meets one.
	for (int y{ 4 }; y < 28; ++y)
		for (int x{ 4 }; x < 28; ++x) chunk->set(x, y, 22, 5);
	const auto mesh{ material_mesh(blocks) };
	m_scene.camera().position = { 16.0, 16.0, 17.0 };
	auto& indirect{ m_scene.indirect_light() };
	std::array<ax::IndirectMaterial, 6> materials{};
	materials[5] = { .colour = { 0.004f, 0.004f, 0.9f }, .kind = ax::IndirectKind::Tint, .cover = 0.0f };
	materials[1] = { .colour = { 0.72f, 0.02f, 0.02f }, .kind = ax::IndirectKind::Solid };
	materials[2] = { .colour = { 0.6f, 0.6f, 0.6f }, .kind = ax::IndirectKind::Solid };
	materials[4] = { .colour = { 0.15f, 0.15f, 0.15f }, .kind = ax::IndirectKind::Solid, .emission = { 40.0f, 40.0f, 40.0f } };
	indirect.set_materials(materials);
	indirect.set_source([chunk](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
		{ return coord == ax::voxel::ChunkCoord{ 0, 0, 0 } ? chunk : nullptr; });
	const auto drawn{ [&](int quality)
	{
		env.reflectionQuality = quality;
		Image image{};
		// (Frames enough for the volume's chunks to come in.)
		for (int frame{}; frame < 16; ++frame)
		{
			m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
			image = render(frame / 60.0);
		}
		return image;
	} };
	// The indirect light itself stays off: the reflections keep the voxels for themselves.
	ASSERT_FALSE(indirect.enabled);
	const auto screen{ drawn(0) };
	EXPECT_LT(screen.at(40, 64)[0], screen.at(40, 64)[2] + 10) << "the screen cannot know of the red wall";
	for (const int quality : { 1, 2, 3 })
	{
		const auto traced{ drawn(quality) };
		save(traced, "traced_reflection_" + std::to_string(quality));
		const auto red{ traced.at(40, 64) }, glowing{ traced.at(88, 64) };
		EXPECT_GT(red[0], red[2] + 60) << "quality " << quality << ": " << red[0] << "," << red[1] << "," << red[2];
		EXPECT_GT(glowing[1], red[1] + 80) << "quality " << quality << ": the glowing half should shine";
	}
	env.reflectionQuality = 0;
}

TEST_F(SceneRendererTest, TracedReflectionsNeverShowWhatTheVolumeHasLeftBehind)
{
	// The volume of voxels wraps round as the camera moves, and a chunk's worth of it comes into reach at once, over a few
	// frames. What was in its place before (128 voxels the other way) must not be reflected meanwhile. A mirror ahead, open
	// sky behind the camera, and far beyond the mirror, where only a stale volume would show it, a red wall.
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.lightShafts = 0.0f;
	env.clouds = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.sunDirection = glm::normalize(glm::vec3{ 0.1f, 0.6f, -0.8f });
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	for (int y{}; y < 32; ++y)
		for (int x{}; x < 32; ++x) blocks.push_back({ { x, y, 8 }, 2 });
	const auto mesh{ material_mesh(blocks) };
	const auto mirror{ std::make_shared<ax::voxel::VoxelChunk>() }, wall{ std::make_shared<ax::voxel::VoxelChunk>() };
	for (const auto& [at, id] : blocks) mirror->set(at.x, at.y, at.z, id);
	for (int y{}; y < 32; ++y)
		for (int x{}; x < 32; ++x) wall->set(x, y, 16, 1);
	std::array<ax::IndirectMaterial, 3> materials{};
	materials[1] = { .colour = { 0.72f, 0.02f, 0.02f }, .kind = ax::IndirectKind::Solid };
	materials[2] = { .colour = { 0.6f, 0.6f, 0.6f }, .kind = ax::IndirectKind::Solid };
	auto& indirect{ m_scene.indirect_light() };
	indirect.set_materials(materials);
	indirect.set_source([&](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
		{ return coord == ax::voxel::ChunkCoord{ 0, 0, 0 } ? mirror : coord.z == -2 ? wall : nullptr; });
	env.reflectionQuality = 1;
	int frame{};
	const auto drawn{ [&]
	{
		m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
		return render(frame++ / 60.0);
	} };
	m_scene.camera().position = { 16.0, 16.0, 15.9 };
	for (int n{}; n < 20; ++n) drawn();
	// Over the edge of a chunk: the chunks at 64 to 96 come in where those of the red wall were.
	m_scene.camera().position.z = 16.1;
	std::vector<Image> after{};
	for (int n{}; n < 20; ++n) after.push_back(drawn());
	env.reflectionQuality = 0;
	save(after.front(), "reflection_volume_moved");
	save(after.back(), "reflection_volume_settled");
	for (std::size_t n{}; n + 1 < after.size(); ++n)
	{
		int wrong{};
		for (int y{}; y < 128; ++y)
			for (int x{}; x < 128; ++x)
			{
				const auto a{ after[n].at(x, y) }, b{ after.back().at(x, y) };
				if (std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]) > 12) ++wrong;
			}
		EXPECT_LT(wrong, 20) << "frame " << n << " after the volume moved";
	}
	// Nor may what is only now within the volume be there all at once. A red wall 64 blocks behind the camera, on the far side
	// of what comes in: a fifth of a block's step changes nothing.
	indirect.set_source([&](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
		{ return coord == ax::voxel::ChunkCoord{ 0, 0, 0 } ? mirror : coord.z == 2 ? wall : nullptr; });
	env.reflectionQuality = 3;
	m_scene.camera().position.z = 15.9;
	Image near_side{}, far_side{};
	for (int n{}; n < 20; ++n) near_side = drawn();
	m_scene.camera().position.z = 16.1;
	for (int n{}; n < 20; ++n) far_side = drawn();
	env.reflectionQuality = 0;
	int jumped{};
	for (int y{}; y < 128; ++y)
		for (int x{}; x < 128; ++x)
		{
			const auto a{ near_side.at(x, y) }, b{ far_side.at(x, y) };
			if (std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]) > 12) ++jumped;
		}
	EXPECT_LT(jumped, 100) << "the reflection jumped as the volume moved";
	// A source that has to make its chunks first is never asked for one that is not ready, and once it is, it is reflected: a
	// red wall behind the camera this time.
	bool made{};
	int asked{}, early{};
	const ax::voxel::ChunkCoord behind{ 0, 0, 1 };
	indirect.set_source([&](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
		{
			if (coord == behind && !made) ++early;
			return coord == ax::voxel::ChunkCoord{ 0, 0, 0 } ? mirror : coord == behind ? wall : nullptr;
		},
		[&](ax::voxel::ChunkCoord coord)
		{
			if (coord == behind) ++asked;
			return coord != behind || made;
		});
	indirect.clear();
	env.reflectionQuality = 1;
	Image without{}, with{};
	for (int n{}; n < 20; ++n) without = drawn();
	EXPECT_EQ(early, 0);
	EXPECT_GE(asked, 20) << "it is asked about every frame until it is there";
	made = true;
	for (int n{}; n < 3; ++n) with = drawn();
	env.reflectionQuality = 0;
	EXPECT_LT(without.at(40, 64)[0], without.at(40, 64)[2] + 10) << "the sky";
	EXPECT_GT(with.at(40, 64)[0], with.at(40, 64)[2] + 40) << "the wall";
}

TEST_F(SceneRendererTest, GlassAndWaterShowWhatIsBehindThem)
{
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.lightShafts = 0.0f;
	// A red wall, and in front of it a pane of glass (top half of the view) above a body of water (bottom half).
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	for (int y{}; y < 12; ++y)
		for (int x{}; x < 12; ++x)
		{
			blocks.push_back({ { x, y, 0 }, 1 });
			if (y >= 6) blocks.push_back({ { x, y, 6 }, 3 });
			else
				for (int z{ 3 }; z < 7; ++z) blocks.push_back({ { x, y, z }, 5 });
		}
	const auto mesh{ material_mesh(blocks) };
	const auto at{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -6.0, -6.0, -12.0 }) };
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
	const auto image{ render() };
	// Through the glass: the red wall, barely dimmed.
	const auto glass{ image.at(64, 40) };
	EXPECT_GT(glass[0], glass[2] + 60) << glass[0] << "," << glass[1] << "," << glass[2];
	// Through four blocks of water: still the wall, but darker and less red (water takes the red first).
	const auto water{ image.at(64, 88) };
	EXPECT_LT(water[0], glass[0]) << water[0] << "," << water[1] << "," << water[2];
	EXPECT_GT(water[0], 15) << water[0] << "," << water[1] << "," << water[2] << " glass " << glass[0] << "," << glass[1] << "," << glass[2];
	// The wall's own red share is higher than the water's.
	EXPECT_GT(glass[0] * (water[1] + water[2] + 1), water[0] * (glass[1] + glass[2] + 1));
}

TEST_F(SceneRendererTest, GpuCullingDrawsTheSameAsCpuCulling)
{
	if (!m_voxels.gpu_culling_available()) GTEST_SKIP() << "The device has no multi-draw indirect";
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	const std::array<std::pair<glm::ivec3, ax::voxel::BlockId>, 3> blocks{ { { { 0, 0, 0 }, 1 }, { { 2, 0, 0 }, 3 }, { { 1, 1, 0 }, 4 } } };
	const auto mesh{ material_mesh(blocks) };
	// Five in view, three behind the camera, one far to the side.
	const std::array<glm::dvec3, 9> places{ glm::dvec3{ -1.5, -0.5, -6.0 }, { 3.0, -2.0, -9.0 }, { -5.0, 1.0, -12.0 }, { 0.0, 3.0, -20.0 },
		{ -3.0, -3.0, -8.0 }, { 0.0, 0.0, 6.0 }, { 4.0, 0.0, 9.0 }, { -2.0, 1.0, 3.0 }, { 60.0, 0.0, -5.0 } };
	const auto submit{ [&]()
	{
		for (const auto& place : places) m_voxels.draw(mesh, glm::translate(glm::dmat4{ 1.0 }, place), glm::vec3{ 0.0f }, glm::vec3{ 3.0f, 2.0f, 1.0f });
	} };
	m_voxels.set_gpu_culling(false);
	submit();
	const auto cpu{ render() };
	const auto cpuDrawn{ m_voxels.stats().drawn };
	EXPECT_EQ(cpuDrawn, 5u);
	EXPECT_FALSE(m_voxels.stats().gpuCulling);

	m_voxels.set_gpu_culling(true);
	Image gpu{};
	// The GPU's counts come back a few frames late.
	for (int frame{}; frame < 6; ++frame)
	{
		submit();
		gpu = render();
		s_instance.ProcessEvents();
		s_device.Tick();
	}
	EXPECT_TRUE(m_voxels.stats().gpuCulling);
	int largest{};
	for (std::size_t index{}; index < gpu.rgba.size(); ++index) largest = std::max(largest, std::abs(gpu.rgba[index] - cpu.rgba[index]));
	EXPECT_LE(largest, 2);
	EXPECT_EQ(m_voxels.stats().drawn, cpuDrawn);
	EXPECT_EQ(m_voxels.stats().culled, 4u);
}

TEST_F(SceneRendererTest, HeightfieldIsOneSmoothSurface)
{
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.lightShafts = 0.0f;
	env.clouds = false;
	env.shadowDistance = 0.0f;
	env.sunDirection = glm::normalize(glm::vec3{ 0.6f, 0.6f, 0.2f });
	env.sunColour = { 2.0f, 2.0f, 2.0f };
	ax::HeightfieldRenderer heights{};
	ASSERT_TRUE(heights.init(m_scene));
	m_scene.add_layer(&heights);
	using Heights = ax::HeightfieldRenderer;
	// Two tiles side by side: one long green slope rising to the left, seen from above. It crosses from one to the other.
	const auto slope{ [](float from)
	{
		Heights::Tile tile{};
		for (int z{}; z < Heights::side; ++z)
			for (int x{}; x < Heights::side; ++x)
				tile.vertices.push_back(Heights::pack({ .height = from - static_cast<float>(x) * 0.5f, .normal = glm::normalize(glm::vec3{ 0.5f, 1.0f, 0.0f }),
					.top = { 0.05f, 0.4f, 0.05f }, .side = { 0.05f, 0.4f, 0.05f } }));
		tile.low = from - 32.0f;
		tile.high = from;
		return tile;
	} };
	const auto left{ heights.upload(slope(64.0f)) }, right{ heights.upload(slope(32.0f)) };
	ASSERT_NE(left, 0u);
	ASSERT_NE(right, 0u);
	EXPECT_EQ(heights.upload({}), 0u) << "a tile without its vertices is none";
	m_scene.camera().position = { 0.0, 150.0, 0.0 };
	m_scene.camera().pitch = -1.55f;
	heights.draw(left, { -64.0, 0.0, -32.0 }, 1.0f);
	heights.draw(right, { 0.0, 0.0, -32.0 }, 1.0f);
	const auto image{ render() };
	save(image, "heightfield");
	int least{ 255 }, most{};
	for (int x{ 40 }; x < 88; ++x)
	{
		const auto pixel{ image.at(x, 64) };
		EXPECT_GT(pixel[1], pixel[0] + 40) << "not the ground's green at " << x;
		least = std::min(least, static_cast<int>(pixel[1]));
		most = std::max(most, static_cast<int>(pixel[1]));
	}
	// (Its colour varies a little on purpose; a crack or a facet would stand out.)
	EXPECT_LT(most - least, 60) << "the slope should be even, over the seam as well";
	// Gone once released, and its place used again.
	heights.release(left);
	EXPECT_EQ(heights.upload(slope(64.0f)), left);
	heights.release(right);
	heights.draw(right, { 0.0, 0.0, -32.0 }, 1.0f);
	const auto empty{ render() };
	EXPECT_LT(empty.at(80, 64)[1], empty.at(80, 64)[0] + 40) << "a released tile is still drawn";
	m_scene.remove_layer(&heights);
	heights.shutdown();
}

TEST_F(SceneRendererTest, OcclusionCullingLeavesOutOnlyWhatIsHidden)
{
	if (!m_voxels.gpu_culling_available()) GTEST_SKIP() << "The device cannot cull on the GPU";
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	for (int y{}; y < 8; ++y)
		for (int x{}; x < 8; ++x)
			if (x != 6 || y != 4) blocks.push_back({ { x, y, 0 }, 1 });	// (a gap to look through)
	const auto wall{ material_mesh(blocks) };
	const auto block{ material_mesh(std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>>{ { { 0, 0, 0 }, 2 } }) };
	const auto drawn{ [&](bool culled, const glm::dvec3& eye)
	{
		m_voxels.set_occlusion_culling(culled);
		m_scene.camera().position = eye;
		Image image{};
		// (The GPU's counts come back a few frames late.)
		for (int frame{}; frame < 6; ++frame)
		{
			m_voxels.draw(wall, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -4.0, -4.0, -8.0 }), glm::vec3{ 0.0f }, glm::vec3{ 8.0f, 8.0f, 1.0f });
			// A field of blocks behind it: most are hidden, some show past its edges, over it and through the gap.
			for (int z{}; z < 4; ++z)
				for (int y{ -4 }; y <= 4; ++y)
					for (int x{ -4 }; x <= 4; ++x)
						m_voxels.draw(block, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ x * 2.5, y * 2.5, -12.0 - z * 4.0 }), glm::vec3{ 0.0f },
							glm::vec3{ 1.0f });
			image = render();
			s_instance.ProcessEvents();
			s_device.Tick();
		}
		return image;
	} };
	for (const auto& eye : { glm::dvec3{ 0.0 }, glm::dvec3{ 3.0, 2.0, 1.0 }, glm::dvec3{ -5.0, 4.5, -3.0 } })
	{
		const auto all{ drawn(false, eye) };
		EXPECT_EQ(m_voxels.stats().quadsHidden, 0u);
		const auto culled{ drawn(true, eye) };
		// (How many depends on how much of the field is in view from there.)
		EXPECT_GT(m_voxels.stats().quadsHidden, 6u * 15u) << "many of the blocks are behind the wall";
		int largest{};
		for (std::size_t index{}; index < all.rgba.size(); ++index) largest = std::max(largest, std::abs(all.rgba[index] - culled.rgba[index]));
		EXPECT_LE(largest, 2) << "something in sight was left out";
	}
	m_voxels.set_occlusion_culling(true);
}

TEST_F(SceneRendererTest, InsetsKeepTheirOwnHistoryAndSurviveResizing)
{
	const auto mesh{ red_block() };
	const auto behind{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, 2.5 }) };
	const auto id{ m_scene.add_inset() };
	auto* inset{ m_scene.inset(id) };
	ASSERT_NE(inset, nullptr);
	inset->camera.yaw = 3.14159265f;
	inset->x = 80;
	inset->y = 16;
	inset->width = 32;
	inset->height = 32;
	Image image{};
	for (int frame{}; frame < 10; ++frame)
	{
		// Resized half way through: its history starts again.
		if (frame == 5)
		{
			inset->width = 40;
			inset->height = 36;
		}
		m_voxels.draw(mesh, behind, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
		image = render(frame / 60.0);
	}
	const auto inside{ image.at(100, 34) };
	EXPECT_GT(inside[0], inside[2] + 40) << inside[0] << "," << inside[1] << "," << inside[2];
	const auto sky{ image.at(64, 64) };
	EXPECT_GT(sky[2], sky[0]);
}

TEST_F(SceneRendererTest, ShadowEdgesHoldSteadyAsTheSunCreeps)
{
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	// A floor with a wall standing on it, far from the origin, seen from above.
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	for (int z{}; z < 32; ++z)
		for (int x{}; x < 32; ++x) blocks.push_back({ { x, 0, z }, 1 });
	for (int z{ 8 }; z < 24; ++z)
		for (int y{ 1 }; y < 7; ++y) blocks.push_back({ { 14, y, z }, 1 });
	const auto mesh{ material_mesh(blocks) };
	const glm::dvec3 centre{ 3000.0, 64.0, -2000.0 };
	m_scene.camera().position = centre + glm::dvec3{ 5.0, 9.0, 7.0 };
	m_scene.camera().pitch = -0.9f;
	const auto at{ glm::translate(glm::dmat4{ 1.0 }, centre - glm::dvec3{ 16.0, 1.0, 16.0 }) };
	// The sun turning as it does from one tick of a twenty minute day to the next.
	constexpr int frames{ 240 };
	std::vector<Image> images{};
	for (int frame{}; frame < frames; ++frame)
	{
		const float angle{ 0.8f + static_cast<float>(frame) * 8.7e-5f };
		env.sunDirection = glm::normalize(glm::vec3{ -std::cos(angle) * 0.9f, std::sin(angle), 0.35f });
		m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
		images.push_back(render());
	}
	// Over four seconds the shadows barely move, so a pixel should change one way if at all: what it changes back and forth
	// by is flicker.
	long long flicker{};
	// The most a pixel changes from one frame to the next: shadows that step along the shadow map's texels pulse.
	int jump{};
	int shadowed{}, largest{}, smallest{ 255 };
	for (int y{}; y < 128; ++y)
		for (int x{}; x < 128; ++x)
		{
			int travelled{};
			for (int frame{ 1 }; frame < frames; ++frame)
			{
				const int change{ std::abs(images[frame].at(x, y)[0] - images[frame - 1].at(x, y)[0]) };
				travelled += change;
				jump = std::max(jump, change);
			}
			flicker += travelled - std::abs(images.back().at(x, y)[0] - images.front().at(x, y)[0]);
			const int red{ images.front().at(x, y)[0] };
			if (red < 150) ++shadowed;
			largest = std::max(largest, red);
			smallest = std::min(smallest, red);
		}
	EXPECT_GT(shadowed, 200);
	EXPECT_LE(jump, 8) << "flicker " << flicker;
	EXPECT_LT(flicker, 2000) << flicker << " over " << shadowed << " shadowed pixels, red " << smallest << ".." << largest;
}

TEST_F(SceneRendererTest, ShadowsFollowWhatMovesAtOnce)
{
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.sunDirection = glm::normalize(glm::vec3{ 1.0f, 1.0f, 0.0f });
	// A floor 35 blocks below a still camera (in the middle cascade, which is kept between frames while nothing still
	// changes), and a slab hovering over it whose shadow falls six blocks to its -X side.
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> floor{};
	for (int z{}; z < 32; ++z)
		for (int x{}; x < 32; ++x) floor.push_back({ { x, 0, z }, 1 });
	const auto floorMesh{ material_mesh(floor) };
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> slab{};
	for (int z{}; z < 4; ++z)
		for (int y{}; y < 2; ++y)
			for (int x{}; x < 4; ++x) slab.push_back({ { x, y, z }, 1 });
	const auto slabMesh{ material_mesh(slab) };
	m_scene.camera().position = { 0.0, 10.0, -35.0 };
	m_scene.camera().pitch = -1.4f;
	const auto slab_at{ [](double x) { return glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ x, -21.0, -37.0 }); } };
	const auto lit{ [&](const Image& image, double x)
	{
		const auto pixel{ pixel_of(glm::vec3{ glm::dvec3{ x, -25.0, -35.0 } - m_scene.camera().position }) };
		return image.at(pixel.x, pixel.y)[0];
	} };
	for (const bool moving : { true, false })
	{
		const auto frame{ [&](double x)
		{
			m_voxels.draw(floorMesh, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -16.0, -26.0, -51.0 }));
			if (moving) m_voxels.draw_moving(slabMesh, slab_at(x), glm::vec3{ 0.0f }, glm::vec3{ 4.0f, 2.0f, 4.0f }, 7);
			else m_voxels.draw(slabMesh, slab_at(x), glm::vec3{ 0.0f }, glm::vec3{ 4.0f, 2.0f, 4.0f }, 7, false);
			return render();
		} };
		Image image{};
		for (int settle{}; settle < 10; ++settle) image = frame(-4.0);
		const int shadowedBefore{ lit(image, -7.0) }, litBefore{ lit(image, 7.0) };
		EXPECT_LT(shadowedBefore + 40, litBefore) << (moving ? "moving" : "still");
		// The slab moves fourteen blocks: in the very next frame its shadow has gone from where it was and is where it is.
		image = frame(10.0);
		EXPECT_GT(lit(image, -7.0), shadowedBefore + 40) << (moving ? "moving" : "still") << ": the old shadow lingers";
		EXPECT_LT(lit(image, 7.0) + 40, litBefore) << (moving ? "moving" : "still") << ": the new shadow is missing";
		for (int settle{}; settle < 10; ++settle) image = frame(10.0);
		EXPECT_LT(lit(image, 7.0) + 40, litBefore) << (moving ? "moving" : "still") << ": the shadow went when the slab stopped";
		for (int settle{}; settle < 10; ++settle) image = frame(-4.0);
	}
}

TEST_F(SceneRendererTest, SunlightThroughColouredGlassIsTinted)
{
	// 1: a white floor, 2: red glass (a clear pane, no cover), 3: water.
	const std::array<std::uint8_t, 16> colours{ 255, 255, 255, 255, 240, 240, 240, 255, 255, 40, 40, 0, 40, 90, 140, 255 };
	const std::array<std::uint8_t, 16> detail{ 128, 128, 217, 0, 128, 128, 217, 0, 128, 128, 5, 0, 128, 128, 8, 0 };
	ASSERT_TRUE(m_voxels.set_textures(1, 1, 4, colours, detail));
	std::vector<ax::VoxelMaterial> materials(4);
	materials[3].absorption = { 0.45f, 0.12f, 0.06f };
	m_voxels.set_materials(materials);
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.sunDirection = glm::normalize(glm::vec3{ 1.0f, 1.0f, 0.0f });
	// A floor, a red pane hovering four blocks over it at x -8..-4, z -2..2 (its light falls on x -13..-8), and water the
	// same at z 6..10. Seen from above where neither is in the way.
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	for (int z{}; z < 32; ++z)
		for (int x{}; x < 32; ++x) blocks.push_back({ { x, 0, z }, 1 });
	for (int z{ 14 }; z < 18; ++z)
		for (int x{ 8 }; x < 12; ++x)
		{
			blocks.push_back({ { x, 5, z }, 2 });
			blocks.push_back({ { x, 5, z + 8 }, 3 });
		}
	ax::voxel::VoxelChunk chunk{};
	for (const auto& [at, id] : blocks) chunk.set(at.x, at.y, at.z, id);
	std::array<const ax::voxel::VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<ax::voxel::PaddedBlocks>() };
	ax::voxel::gather_padded(chunks, *padded);
	std::vector<ax::voxel::BlockAppearance> look(4);
	look[1] = { .layers = { 1, 1, 1, 1, 1, 1 }, .visible = true, .opaque = true };
	look[2] = { .layers = { 2, 2, 2, 2, 2, 2 }, .visible = true, .opaque = false, .translucentGroup = 1 };
	look[3] = { .layers = { 3, 3, 3, 3, 3, 3 }, .visible = true, .opaque = false, .translucentGroup = 2 };
	ax::voxel::VoxelMesh mesh{};
	ax::voxel::mesh_chunk(*padded, look, mesh);
	const auto id{ m_voxels.upload(mesh) };
	m_scene.camera().position = { -10.0, 14.0, 3.0 };
	m_scene.camera().pitch = -1.5f;
	const auto pixel{ [&](const Image& image, double z)
	{
		const auto at{ pixel_of(glm::vec3{ glm::dvec3{ -10.0, 1.0, z } - m_scene.camera().position }) };
		return image.at(at.x, at.y);
	} };
	Image image{};
	for (int frame{}; frame < 3; ++frame)
	{
		m_voxels.draw(id, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -16.0, 0.0, -16.0 }));
		image = render();
	}
	const auto under{ pixel(image, 0.0) }, open{ pixel(image, 4.0) }, water{ pixel(image, 8.0) };
	// Red light under the red pane; white in the open; water casts no coloured light.
	EXPECT_GT(under[0], under[1] + 60) << under[0] << "," << under[1] << "," << under[2];
	EXPECT_LT(std::abs(open[0] - open[1]), 12) << open[0] << "," << open[1] << "," << open[2];
	EXPECT_GT(open[1], under[1] + 60);
	EXPECT_LT(std::abs(water[0] - water[1]), 12) << water[0] << "," << water[1] << "," << water[2];
}

TEST_F(SceneRendererTest, PointLightsCastShadowsThatFollowWhatMoves)
{
	material_blocks();
	darkness();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.reflections = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	// A floor lit by a light six blocks above it, with a slab hanging between them.
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> floor{};
	for (int z{}; z < 32; ++z)
		for (int x{}; x < 32; ++x) floor.push_back({ { x, 0, z }, 1 });
	const auto floorMesh{ material_mesh(floor) };
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> slab{};
	for (int z{}; z < 3; ++z)
		for (int x{}; x < 3; ++x) slab.push_back({ { x, 0, z }, 1 });
	const auto slabMesh{ material_mesh(slab) };
	// High above, so the shadow (wider than the slab, the light being close) shows round the slab's top.
	m_scene.camera().position = { 0.0, 30.0, 0.5 };
	m_scene.camera().pitch = -1.5707f;
	const auto red{ [&](const Image& image, double x, double z)
	{
		const auto at{ pixel_of(glm::vec3{ glm::dvec3{ x, 1.0, z } - m_scene.camera().position }) };
		return image.at(at.x, at.y)[0];
	} };
	const auto frame{ [&](bool shadows, double slabX, bool moving)
	{
		m_scene.point_lights().clear();
		m_scene.point_lights().push_back({ .position = { 0.5, 7.5, 0.5 }, .colour = glm::vec3{ 60.0f }, .radius = 20.0f, .shadows = shadows });
		m_voxels.draw(floorMesh, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -16.0, 0.0, -16.0 }));
		const auto at{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ slabX - 1.0, 4.0, -1.0 }) };
		if (moving) m_voxels.draw_moving(slabMesh, at, glm::vec3{ 0.0f }, glm::vec3{ 3.0f, 1.0f, 3.0f });
		else m_voxels.draw(slabMesh, at, glm::vec3{ 0.0f }, glm::vec3{ 3.0f, 1.0f, 3.0f });
		return render();
	} };
	const auto unshadowed{ frame(false, 0.0, false) };
	auto shadowed{ frame(true, 0.0, false) };
	// Round the slab is lit without shadows and dark with them; well beside it, lit either way.
	EXPECT_GT(red(unshadowed, -1.8, 0.5), red(shadowed, -1.8, 0.5) + 40);
	EXPECT_LT(std::abs(red(unshadowed, 5.0, 0.5) - red(shadowed, 5.0, 0.5)), 8);
	// The slab slides along: its shadow follows it at once, still or moving.
	for (const bool moving : { true, false })
	{
		for (int settle{}; settle < 3; ++settle) shadowed = frame(true, 0.0, moving);
		const int before{ red(shadowed, -1.8, 0.5) };
		shadowed = frame(true, 4.0, moving);
		EXPECT_GT(red(shadowed, -1.8, 0.5), before + 40) << (moving ? "moving" : "still");
		EXPECT_LT(red(shadowed, 8.5, 0.5) + 40, red(unshadowed, 8.5, 0.5)) << (moving ? "moving" : "still");
	}
}

TEST_F(SceneRendererTest, CrossBlocksSwayInTheWind)
{
	const std::array<std::uint8_t, 8> layers{ 255, 255, 255, 255, 220, 30, 30, 255 };
	ASSERT_TRUE(m_voxels.set_textures(1, 1, 2, layers));
	ax::voxel::VoxelChunk chunk{};
	chunk.set(0, 0, 0, 1);
	std::array<const ax::voxel::VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<ax::voxel::PaddedBlocks>() };
	ax::voxel::gather_padded(chunks, *padded);
	std::vector<ax::voxel::BlockAppearance> look(2);
	look[1] = { .layers = { 1, 1, 1, 1, 1, 1 }, .visible = true, .cutout = true, .shape = ax::voxel::VoxelShape::Cross,
		.sway = ax::voxel::VoxelSway::Tip };
	ax::voxel::VoxelMesh voxelMesh{};
	ax::voxel::mesh_chunk(*padded, look, voxelMesh);
	EXPECT_EQ(voxelMesh.opaque.size(), 4u);
	const auto mesh{ m_voxels.upload(voxelMesh) };
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	const auto at{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, -4.5 }) };
	const auto count_red{ [](const Image& image)
	{
		long long sum{};
		for (int y{}; y < 128; ++y)
			for (int x{}; x < 128; ++x) sum += image.at(x, y)[0] > image.at(x, y)[2] + 40 ? x : 0;
		return sum;
	} };
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	const auto still{ render(0.0) };
	EXPECT_GT(count_red(still), 0) << "the cross shows";
	// No wind: time changes nothing.
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	EXPECT_EQ(count_red(render(0.7)), count_red(still));
	env.wind = { 2.0f, 0.0f, 1.0f, 1.0f };
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	const auto blown{ render(0.0) };
	// The tip leans with the wind (towards +x, to the right of the image).
	EXPECT_GT(count_red(blown), count_red(still));
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	EXPECT_NE(count_red(render(0.35)), count_red(blown)) << "and moves with time";
}

TEST_F(SceneRendererTest, VolumetricCloudsRenderInSkyAndCastShadows)
{
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.sunDirection = glm::normalize(glm::vec3{ 0.0f, 1.0f, 0.0f });
	env.sunColour = { 2.5f, 2.5f, 2.5f };

	// Look up into the sky: enabling clouds changes the rendered sky pixels.
	m_scene.camera().pitch = 0.75f;
	env.cloudCoverage = 0.0f;
	const auto clearSky{ render(0.0) };
	env.cloudCoverage = 0.9f;
	env.cloudDensity = 1.4f;
	env.cloudBase = 120.0f;
	env.cloudThickness = 80.0f;
	const auto cloudySky{ render(0.0) };
	long long skyDiff{};
	for (int y{}; y < 128; ++y)
		for (int x{}; x < 128; ++x)
			for (int c{}; c < 3; ++c)
				skyDiff += std::abs(cloudySky.at(x, y)[c] - clearSky.at(x, y)[c]);
	EXPECT_GT(skyDiff, 20000) << "volumetric clouds should visibly alter the sky";

	// Look down at a sunlit block below the cloud deck: clouds cast shadows onto it.
	const auto mesh{ red_block() };
	m_scene.camera().position = { 0.5, 4.0, 0.5 };
	m_scene.camera().pitch = -1.45f;
	const auto at{ glm::dmat4{ 1.0 } };
	env.shadowDistance = 0.0f;
	env.cloudCoverage = 0.0f;
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	const auto litBlock{ render(0.0) };

	env.cloudCoverage = 0.98f;
	env.cloudDensity = 1.8f;
	env.cloudShadowStrength = 1.0f;
	env.cloudBase = 100.0f;
	env.cloudThickness = 80.0f;
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	const auto shadowedBlock{ render(0.0) };
	EXPECT_LT(shadowedBlock.at(64, 64)[0], litBlock.at(64, 64)[0] - 15) << "cloud shadow should darken surfaces below the deck";

	// Above the cloud deck: the same block is unshadowed by clouds.
	m_scene.camera().position = { 0.5, 254.0, 0.5 };
	const auto highAt{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ 0.0, 250.0, 0.0 }) };
	m_voxels.draw(mesh, highAt, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	const auto aboveClouds{ render(0.0) };
	EXPECT_GE(aboveClouds.at(64, 64)[0], litBlock.at(64, 64)[0] - 4) << "surfaces above the cloud deck stay sunlit";
}

TEST_F(SceneRendererTest, DistantBlocksSmallerThanAPixelDoNotFlicker)
{
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = true;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.shadowDistance = 0.0f;
	env.cloudCoverage = 0.0f;
	env.sunDirection = glm::normalize(glm::vec3{ 0.3f, 0.7f, 0.5f });
	env.sunColour = { 2.5f, 2.4f, 2.2f };
	// Steps of scattered blocks of two kinds, each well under a pixel at this distance, with the sky between.
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	for (int y{}; y < 32; ++y)
		for (int x{}; x < 32; ++x)
		{
			const unsigned roll{ (static_cast<unsigned>(x) * 73856093u ^ static_cast<unsigned>(y) * 19349663u) >> 4 };
			if (roll % 3 != 0) blocks.push_back({ { x, y, 0 }, static_cast<ax::voxel::BlockId>(roll % 2 + 1) });
		}
	const auto mesh{ material_mesh(blocks) };
	m_scene.camera().position = { 0.0, 0.0, 0.0 };
	const auto frame{ [&](int index)
	{
		for (int side{ -6 }; side < 6; ++side)
			for (int up{ -4 }; up < 4; ++up)
				m_voxels.draw(mesh, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ side * 32.0, up * 32.0, -700.0 }), glm::vec3{ 0.0f },
					glm::vec3{ 32.0f, 32.0f, 1.0f });
		return render(index / 60.0);
	} };
	for (int index{}; index < 90; ++index) (void)frame(index);
	auto last{ frame(90) };
	int jumps{};
	for (int index{ 91 }; index < 107; ++index)
	{
		const auto now{ frame(index) };
		for (int y{}; y < 128; ++y)
			for (int x{}; x < 128; ++x)
				if (std::abs(now.at(x, y)[1] - last.at(x, y)[1]) > 12) ++jumps;
		last = now;
	}
	EXPECT_LT(jumps, 40) << "still, distant pixels jump from frame to frame";
	// Averaged, not tinted: over the whole picture each colour is as bright as without anti-aliasing.
	const auto mean{ [](const Image& image, int channel)
	{
		double sum{};
		for (int y{}; y < 128; ++y)
			for (int x{}; x < 128; ++x) sum += image.at(x, y)[channel];
		return sum / (128.0 * 128.0);
	} };
	env.temporalAntiAliasing = false;
	const auto plain{ frame(107) };
	for (int channel{}; channel < 3; ++channel) EXPECT_NEAR(mean(last, channel), mean(plain, channel), 4.0) << "channel " << channel;
}

TEST_F(SceneRendererTest, SomethingNearLeavesNoGhostOverTheDistance)
{
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = true;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.shadowDistance = 0.0f;
	env.cloudCoverage = 0.0f;
	env.sunDirection = glm::normalize(glm::vec3{ 0.3f, 0.7f, 0.5f });
	env.sunColour = { 2.5f, 2.4f, 2.2f };
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	for (int y{}; y < 32; ++y)
		for (int x{}; x < 32; ++x) blocks.push_back({ { x, y, 0 }, ax::voxel::BlockId{ 1 } });
	const auto wall{ material_mesh(blocks) };
	const auto block{ material_mesh(std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>>{ { { 0, 0, 0 }, ax::voxel::BlockId{ 2 } } }) };
	m_scene.camera().position = { 0.0, 0.0, 0.0 };
	int index{};
	const auto frame{ [&](bool covered)
	{
		for (int side{ -6 }; side < 6; ++side)
			for (int up{ -4 }; up < 4; ++up)
				m_voxels.draw(wall, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ side * 32.0, up * 32.0, -700.0 }), glm::vec3{ 0.0f },
					glm::vec3{ 32.0f, 32.0f, 1.0f });
		if (covered)
			m_voxels.draw(block, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -0.5, -0.5, -4.0 }), glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
		return render(index++ / 60.0);
	} };
	Image before{};
	for (int i{}; i < 60; ++i) before = frame(false);
	Image over{};
	for (int i{}; i < 30; ++i) over = frame(true);
	const auto difference{ [](const Image& a, const Image& b)
	{
		int most{};
		for (int y{ 58 }; y < 70; ++y)
			for (int x{ 58 }; x < 70; ++x)
				for (int channel{}; channel < 3; ++channel) most = std::max(most, std::abs(a.at(x, y)[channel] - b.at(x, y)[channel]));
		return most;
	} };
	ASSERT_GT(difference(over, before), 25) << "the block should stand out from the wall behind it";
	Image after{};
	for (int i{}; i < 3; ++i) after = frame(false);
	EXPECT_LT(difference(after, before), 8) << "the block is still seen after it has gone";
}

TEST_F(SceneRendererTest, BrokenCloudShadesSomePlacesAndNotOthers)
{
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.lightShafts = 0.0f;
	env.shadowDistance = 0.0f;
	env.sunDirection = glm::normalize(glm::vec3{ 0.3f, 1.0f, 0.2f });
	env.sunColour = { 2.5f, 2.5f, 2.5f };
	env.cloudCoverage = 0.55f;
	env.cloudDensity = 1.0f;
	env.cloudBase = 300.0f;
	env.cloudThickness = 800.0f;
	env.cloudShadowStrength = 1.0f;
	const auto mesh{ red_block() };
	m_scene.camera().pitch = -1.45f;
	// The top of a block, looked down on from close by, at places far apart.
	int darkest{ 255 }, brightest{ 0 };
	for (int place{}; place < 24; ++place)
	{
		const double x{ place * 230.0 };
		m_scene.camera().position = { x + 0.5, 4.0, 0.5 };
		m_voxels.draw(mesh, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ x, 0.0, 0.0 }), glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
		const int red{ render(0.0).at(64, 64)[0] };
		darkest = std::min(darkest, red);
		brightest = std::max(brightest, red);
	}
	EXPECT_GT(brightest, darkest + 50) << "cloud shadows should stand out (darkest " << darkest << ", brightest " << brightest << ")";
}

TEST_F(SceneRendererTest, CloudWeatherMapVariesTheSkyFromPlaceToPlace)
{
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.sunDirection = glm::normalize(glm::vec3{ 0.3f, 1.0f, 0.2f });
	env.sunColour = { 2.5f, 2.5f, 2.5f };
	env.cloudCoverage = 0.5f;
	env.cloudDensity = 1.4f;
	env.cloudBase = 120.0f;
	env.cloudThickness = 120.0f;
	env.cloudShadowStrength = 0.0f;
	const auto difference{ [](const Image& a, const Image& b, int y0, int y1)
	{
		long long sum{};
		for (int y{ y0 }; y < y1; ++y)
			for (int x{}; x < 128; ++x)
				for (int c{}; c < 3; ++c) sum += std::abs(a.at(x, y)[c] - b.at(x, y)[c]);
		return sum;
	} };
	// Ahead (-Z, from eight texels ahead of the camera, clear of where the map blends across the edge) one weather,
	// behind another.
	const auto map_of{ [](glm::vec4 ahead, glm::vec4 behind)
	{
		ax::CloudWeatherMap map{};
		const double span{ map.cell * ax::CloudWeatherMap::texels };
		map.origin = glm::dvec2{ -span / 2.0 };
		map.weather.resize(std::size_t{ ax::CloudWeatherMap::texels } * ax::CloudWeatherMap::texels);
		for (std::uint32_t z{}; z < ax::CloudWeatherMap::texels; ++z)
			for (std::uint32_t x{}; x < ax::CloudWeatherMap::texels; ++x)
				map.weather[std::size_t{ z } * ax::CloudWeatherMap::texels + x] = z < ax::CloudWeatherMap::texels / 2 - 8 ? ahead : behind;
		return map;
	} };
	const glm::vec4 clear{ 0.0f, 1.0f, 0.0f, 0.0f }, storm{ 1.0f, 2.0f, 0.9f, 1.0f };
	// The clouds are accumulated over frames (8% of each new one): some frames after a change, they show it fully.
	const auto settled{ [&]
	{
		for (int frame{}; frame < 60; ++frame) render(0.0);
		return render(0.0);
	} };

	// Looking up and ahead: the map's weather there, not the environment's, decides the clouds.
	m_scene.camera().pitch = 0.6f;
	const auto uniform{ settled() };
	m_scene.set_cloud_weather(map_of(clear, clear));
	ASSERT_TRUE(m_scene.has_cloud_weather());
	const auto clearAhead{ settled() };
	EXPECT_GT(difference(uniform, clearAhead, 0, 128), 20000) << "clear sky in the map removes the environment's clouds";
	m_scene.set_cloud_weather(map_of(storm, clear));
	const auto stormAhead{ settled() };
	EXPECT_GT(difference(stormAhead, clearAhead, 0, 128), 20000) << "a storm in the map fills that part of the sky";
	// Turned round, the same map shows clear sky behind.
	m_scene.camera().yaw = 3.14159265f;
	const auto clearBehind{ settled() };
	m_scene.set_cloud_weather(map_of(clear, clear));
	EXPECT_LT(difference(clearBehind, settled(), 0, 128), 3000) << "and only there";

	// Looking along the ground beneath the deck towards rain: grey veils hang below the clouds.
	m_scene.camera().yaw = 0.0f;
	m_scene.camera().pitch = 0.02f;
	m_scene.set_cloud_weather(map_of({ 1.0f, 2.0f, 0.9f, 0.0f }, clear));
	const auto dry{ settled() };
	m_scene.set_cloud_weather(map_of(storm, clear));
	const auto raining{ settled() };
	EXPECT_GT(difference(raining, dry, 54, 74), 20000) << "rain veils show on the horizon under rain clouds";
	// An empty map hands the clouds back to the environment.
	m_scene.set_cloud_weather({});
	EXPECT_FALSE(m_scene.has_cloud_weather());
	m_scene.camera().pitch = 0.6f;
	EXPECT_LT(difference(uniform, settled(), 0, 128), 5000);
}

TEST_F(SceneRendererTest, PrecipitationAndLightningRender)
{
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.skyZenith = { 0.01f, 0.015f, 0.03f };
	env.skyHorizon = { 0.02f, 0.03f, 0.05f };
	env.ambient = { 0.3f, 0.35f, 0.45f };
	env.sunColour = { 0.2f, 0.2f, 0.25f };

	const auto dry{ render(1.0) };

	const auto total_luma{ [](const Image& image)
	{
		long long sum{};
		for (int y{}; y < 128; ++y)
			for (int x{}; x < 128; ++x)
				sum += image.at(x, y)[0] + image.at(x, y)[1] + image.at(x, y)[2];
		return sum;
	} };

	env.precipitation = 1.0f;
	env.precipitationSnow = 0.0f;
	const auto rain{ render(1.0) };
	EXPECT_GT(total_luma(rain), total_luma(dry) + 500) << "rain streaks should render";

	// Under cover (a roof over every column round the camera) nothing falls.
	constexpr int half{ static_cast<int>(ax::PrecipitationCover::texels / 2) };
	m_scene.set_precipitation_cover({ .origin = { -half, -half },
		.tops = std::vector<float>(std::size_t{ ax::PrecipitationCover::texels } * ax::PrecipitationCover::texels, 1.0e6f) });
	const auto covered{ render(1.0) };
	EXPECT_LT(std::abs(total_luma(covered) - total_luma(dry)), 100) << "no rain should fall under cover";
	m_scene.set_precipitation_cover({});

	env.precipitationSnow = 1.0f;
	const auto snow{ render(1.0) };
	EXPECT_GT(total_luma(snow), total_luma(dry) + 500) << "snowflakes should render";

	// A snow map decides rain or snow from place to place instead of the environment's mix.
	env.precipitationSnow = 0.0f;
	constexpr std::size_t snowTexels{ std::size_t{ ax::PrecipitationSnowMap::texels } * ax::PrecipitationSnowMap::texels };
	m_scene.set_precipitation_snow({ .origin = glm::dvec2{ -1024.0 }, .cell = 16.0, .snow = std::vector<float>(snowTexels, 1.0f) });
	ASSERT_TRUE(m_scene.has_precipitation_snow());
	EXPECT_LT(std::abs(total_luma(render(1.0)) - total_luma(snow)), 100) << "snow where the map says, though the environment says rain";
	m_scene.set_precipitation_snow({});
	EXPECT_FALSE(m_scene.has_precipitation_snow());
	EXPECT_LT(std::abs(total_luma(render(1.0)) - total_luma(rain)), 100) << "an empty map hands it back to the environment";

	// A cloud weather map decides how heavy it is from place to place: none falls where the map has none, though the
	// environment's (the heaviest near the camera) says it does.
	env.clouds = false;
	const auto weather_map{ [](float precipitation)
	{
		ax::CloudWeatherMap map{};
		map.origin = glm::dvec2{ -map.cell * ax::CloudWeatherMap::texels / 2.0 };
		map.weather.assign(std::size_t{ ax::CloudWeatherMap::texels } * ax::CloudWeatherMap::texels, { 1.0f, 1.0f, 0.5f, precipitation });
		return map;
	} };
	m_scene.set_cloud_weather(weather_map(0.0f));
	const auto noneHere{ render(1.0) };
	m_scene.set_cloud_weather(weather_map(1.0f));
	const auto rainHere{ render(1.0) };
	EXPECT_GT(total_luma(rainHere), total_luma(noneHere) + 500) << "rain falls only where the map has it";
	m_scene.set_cloud_weather({});
	env.clouds = true;

	// A lightning bolt directly in front of the camera produces bright pixels.
	env.precipitation = 0.0f;
	env.lightningPosition = { 0.0, 60.0, -90.0 };
	env.lightningGroundY = -40.0f;
	env.lightningIntensity = 1.0f;
	env.lightningSeed = 12345u;
	const auto bolt{ render(1.0) };
	int brightPixels{};
	for (int y{}; y < 128; ++y)
		for (int x{}; x < 128; ++x)
			if (bolt.at(x, y)[2] > 180) ++brightPixels;
	EXPECT_GT(brightPixels, 20) << "lightning bolt should render bright pixels";
}

TEST_F(SceneRendererTest, VolumetricCloudsHoldSteadyAtGeometryEdges)
{
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = true;
	env.volumetricDivisor = 3;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.shadowDistance = 0.0f;
	env.sunDirection = glm::normalize(glm::vec3{ 0.3f, 0.7f, 0.5f });
	env.sunColour = { 2.5f, 2.4f, 2.2f };
	env.cloudCoverage = 0.75f;
	env.cloudDensity = 1.4f;
	env.cloudBase = 120.0f;
	env.cloudThickness = 90.0f;

	// A perforated grid of blocks in front of the cloudy sky, creating many solid edges and narrow sky gaps.
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	for (int y{}; y < 12; ++y)
		for (int x{}; x < 16; ++x)
			if (((x + y) & 1) == 0 && (x % 3 != 0))
				blocks.push_back({ { x, y, 0 }, 1 });
	const auto mesh{ material_mesh(blocks) };
	const auto at{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -8.0, 2.0, -14.0 }) };
	m_scene.camera().position = { 0.0, 0.0, 0.0 };
	m_scene.camera().pitch = 0.45f;

	for (int frame{}; frame < 24; ++frame)
	{
		m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 16.0f, 12.0f, 1.0f });
		(void)render(frame / 60.0);
	}
	std::vector<Image> burst{};
	for (int frame{}; frame < 10; ++frame)
	{
		m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 16.0f, 12.0f, 1.0f });
		burst.push_back(render((24 + frame) / 60.0));
	}

	long long totalDiff{};
	int maxJump{};
	for (std::size_t f{ 1 }; f < burst.size(); ++f)
		for (int y{}; y < 128; ++y)
			for (int x{}; x < 128; ++x)
				for (int c{}; c < 3; ++c)
				{
					const int d{ std::abs(burst[f].at(x, y)[c] - burst[f - 1].at(x, y)[c]) };
					totalDiff += d;
					maxJump = std::max(maxJump, d);
				}
	const double meanDiff{ static_cast<double>(totalDiff) / static_cast<double>((burst.size() - 1) * 128 * 128 * 3) };
	EXPECT_LT(meanDiff, 1.5) << "mean per-channel frame-to-frame diff " << meanDiff << ", max jump " << maxJump;
}

TEST_F(SceneRendererTest, WaterReflectsClouds)
{
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.lightShafts = 0.0f;
	env.shadowDistance = 0.0f;
	env.sunDirection = glm::normalize(glm::vec3{ 0.2f, 0.85f, 0.4f });
	env.sunColour = { 2.8f, 2.7f, 2.5f };
	env.skyZenith = { 0.08f, 0.16f, 0.42f };
	env.skyHorizon = { 0.16f, 0.25f, 0.48f };
	env.cloudShadowStrength = 0.0f;
	env.cloudBase = 120.0f;
	env.cloudThickness = 80.0f;

	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	for (int z{}; z < 32; ++z)
		for (int x{}; x < 32; ++x)
		{
			blocks.push_back({ { x, 0, z }, 1 });
			blocks.push_back({ { x, 1, z }, 5 });
			blocks.push_back({ { x, 2, z }, 5 });
		}
	const auto mesh{ material_mesh(blocks) };
	const auto at{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -16.0, -3.0, -34.0 }) };
	m_scene.camera().position = { 0.0, 2.0, 0.0 };
	m_scene.camera().pitch = -0.22f;

	env.cloudCoverage = 0.0f;
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 32.0f, 3.0f, 32.0f });
	const auto clearWater{ render(0.0) };

	env.cloudCoverage = 0.92f;
	env.cloudDensity = 1.6f;
	m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 32.0f, 3.0f, 32.0f });
	const auto cloudyWater{ render(0.0) };

	long long clearSum{}, cloudySum{};
	for (int y{ 72 }; y < 120; ++y)
		for (int x{ 24 }; x < 104; ++x)
			for (int c{}; c < 3; ++c)
			{
				clearSum += clearWater.at(x, y)[c];
				cloudySum += cloudyWater.at(x, y)[c];
			}
	EXPECT_GT(cloudySum, clearSum + 5000) << "water should reflect sunlit clouds overhead (clear=" << clearSum << ", cloudy=" << cloudySum << ")";
}

TEST_F(SceneRendererTest, CloudsCoverWaterAndReflectionsBelowThem)
{
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.lightShafts = 0.0f;
	env.shadowDistance = 0.0f;
	env.sunDirection = glm::normalize(glm::vec3{ 0.2f, 0.85f, 0.4f });
	env.sunColour = { 1.4f, 1.35f, 1.25f };
	env.cloudShadowStrength = 0.0f;
	env.cloudBase = 40.0f;
	env.cloudThickness = 100.0f;
	env.cloudDensity = 2.0f;

	// A red floor far below the deck, bare or under water, and a mirror with red pillars standing on it.
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> bare{}, wet{}, mirror{};
	for (int z{}; z < 32; ++z)
		for (int x{}; x < 32; ++x)
		{
			bare.push_back({ { x, 0, z }, 1 });
			wet.push_back({ { x, 0, z }, 1 });
			wet.push_back({ { x, 1, z }, 5 });
			mirror.push_back({ { x, 0, z }, 2 });
			if (z % 8 == 0)
				for (int y{ 1 }; y < 5; ++y) mirror.push_back({ { x, y, z }, 1 });
		}
	const auto bareMesh{ material_mesh(bare) }, wetMesh{ material_mesh(wet) }, mirrorMesh{ material_mesh(mirror) };
	const auto at{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -160.0, -20.0, -300.0 }) * glm::scale(glm::dmat4{ 1.0 }, glm::dvec3{ 10.0 }) };
	m_scene.camera().position = { 0.0, 170.0, 0.0 };
	m_scene.camera().pitch = -0.85f;

	const auto draw{ [&](ax::VoxelMeshId mesh, float coverage)
	{
		env.cloudCoverage = coverage;
		Image image{};
		// (Frames enough for the accumulated clouds to settle.)
		for (int frame{}; frame < 40; ++frame)
		{
			m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
			image = render(0.0);
		}
		return image;
	} };
	const auto difference{ [](const Image& a, const Image& b)
	{
		long long sum{};
		for (int y{ 32 }; y < 96; ++y)
			for (int x{ 32 }; x < 96; ++x)
				for (int c{}; c < 3; ++c) sum += std::abs(a.at(x, y)[c] - b.at(x, y)[c]);
		return static_cast<double>(sum) / (64.0 * 64.0 * 3.0);
	} };

	// Without clouds the water shows; from above a solid deck it must not.
	EXPECT_GT(difference(draw(bareMesh, 0.0f), draw(wetMesh, 0.0f)), 10.0);
	const auto coveredWater{ draw(wetMesh, 1.0f) };
	save(coveredWater, "clouds_over_water");
	EXPECT_LT(difference(draw(bareMesh, 1.0f), coveredWater), 2.0) << "water below the clouds shows through them";

	// The same for what the mirror reflects (under a dark sky, so reflected cloud would stand out against it).
	env.skyZenith = env.skyHorizon = glm::vec3{ 0.002f };
	env.reflections = false;
	const auto plainClear{ draw(mirrorMesh, 0.0f) }, plainCovered{ draw(mirrorMesh, 1.0f) };
	env.reflections = true;
	EXPECT_GT(difference(plainClear, draw(mirrorMesh, 0.0f)), 4.0);
	EXPECT_LT(difference(plainCovered, draw(mirrorMesh, 1.0f)), 1.0) << "reflections below the clouds show through them";
}

TEST_F(SceneRendererTest, CloudsCoverGroundWithGapsBelowThem)
{
	material_blocks();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.lightShafts = 0.0f;
	env.shadowDistance = 0.0f;
	env.sunDirection = glm::normalize(glm::vec3{ 0.2f, 0.85f, 0.4f });
	env.sunColour = { 1.4f, 1.35f, 1.25f };
	env.cloudShadowStrength = 0.0f;
	env.cloudCoverage = 1.0f;
	env.cloudBase = 40.0f;
	env.cloudThickness = 100.0f;
	env.cloudDensity = 2.0f;

	// Red blocks with a gap to the sky beside each, a few pixels across, far below a solid deck.
	std::vector<std::pair<glm::ivec3, ax::voxel::BlockId>> blocks{};
	for (int z{}; z < 32; ++z)
		for (int x{}; x < 32; ++x)
			if ((x + z) % 2 == 0) blocks.push_back({ { x, 0, z }, 1 });
	const auto mesh{ material_mesh(blocks) };
	const auto at{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -80.0, -20.0, -230.0 }) * glm::scale(glm::dmat4{ 1.0 }, glm::dvec3{ 5.0 }) };
	m_scene.camera().position = { 0.0, 170.0, 0.0 };
	m_scene.camera().pitch = -0.85f;
	Image covered{};
	for (int frame{}; frame < 40; ++frame)
	{
		m_voxels.draw(mesh, at, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
		covered = render(0.0);
	}
	save(covered, "clouds_over_gaps");
	int red{};
	for (int y{ 32 }; y < 96; ++y)
		for (int x{ 32 }; x < 96; ++x)
			if (covered.at(x, y)[0] > covered.at(x, y)[1] + 25) ++red;
	EXPECT_EQ(red, 0) << "ground beside gaps shows through the clouds";
}

TEST_F(SceneRendererTest, ScreenEffectDrawsTheFrameThroughItsShader)
{
	// A red block left of the middle; an effect that mirrors the frame shows it on the right instead.
	const auto mesh{ red_block() };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);
	const auto transform{ glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ -2.5, -0.5, -4.5 }) };
	const auto at{ pixel_of({ -2.0f, 0.0f, -4.0f }) };
	const auto mirrored{ static_cast<int>(s_size) - 1 - at.x };
	ASSERT_LT(at.x, 56);
	const auto red{ [](const std::array<int, 4>& c) { return c[0] > c[2] + 40; } };

	m_voxels.draw(mesh, transform, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	auto image{ render() };
	EXPECT_TRUE(red(image.at(at.x, at.y)));
	EXPECT_FALSE(red(image.at(mirrored, at.y)));

	EXPECT_FALSE(m_scene.has_screen_effect());
	m_scene.set_screen_effect("fn screen_effect(pixel: vec2f, uv: vec2f) -> vec3f { return frame_colour(vec2f(1.0 - uv.x, uv.y)); }");
	EXPECT_TRUE(m_scene.has_screen_effect());
	m_voxels.draw(mesh, transform, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	image = render(1.0 / 60.0);
	EXPECT_FALSE(red(image.at(at.x, at.y)));
	EXPECT_TRUE(red(image.at(mirrored, at.y))) << image.at(mirrored, at.y)[0] << "," << image.at(mirrored, at.y)[2];

	// Its values and strength reach the shader: green over everything at full strength.
	m_scene.set_screen_effect("fn screen_effect(pixel: vec2f, uv: vec2f) -> vec3f { return mix(frame_colour(uv), effect.params[1].rgb, effect.strength); }");
	m_scene.screen_effect().params[1] = { 0.0f, 1.0f, 0.0f, 0.0f };
	image = render(2.0 / 60.0);
	const auto green{ image.at(64, 64) };
	EXPECT_LT(green[0], 5);
	EXPECT_GT(green[1], 250);
	EXPECT_LT(green[2], 5);

	// At strength 0 the effect is skipped, and an empty source removes it.
	m_scene.screen_effect().strength = 0.0f;
	m_voxels.draw(mesh, transform, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	image = render(3.0 / 60.0);
	EXPECT_TRUE(red(image.at(at.x, at.y)));
	m_scene.screen_effect().strength = 1.0f;
	m_scene.set_screen_effect("");
	EXPECT_FALSE(m_scene.has_screen_effect());
	m_voxels.draw(mesh, transform, glm::vec3{ 0.0f }, glm::vec3{ 1.0f });
	image = render(4.0 / 60.0);
	EXPECT_TRUE(red(image.at(at.x, at.y)));
}

TEST_F(SceneRendererTest, IndirectLightBouncesSunColour)
{
	// A sunlit red floor beneath a shadowed white ceiling: with indirect light on, the underside of the white ceiling
	// picks up warm red bounce light from the floor.
	constexpr std::uint32_t texSize{ 4 };
	constexpr std::size_t layerBytes{ texSize * texSize * 4 };
	std::vector<std::uint8_t> colours(2 * layerBytes), details(2 * layerBytes);
	for (std::size_t i{}; i < texSize * texSize; ++i)
	{
		// Layer 0: red floor
		colours[i * 4 + 0] = 240; colours[i * 4 + 1] = 20; colours[i * 4 + 2] = 20; colours[i * 4 + 3] = 255;
		// Layer 1: white ceiling
		colours[layerBytes + i * 4 + 0] = 230; colours[layerBytes + i * 4 + 1] = 230;
		colours[layerBytes + i * 4 + 2] = 230; colours[layerBytes + i * 4 + 3] = 255;
		// Flat normal, rough matte finish
		for (std::size_t l{}; l < 2; ++l)
		{
			details[l * layerBytes + i * 4 + 0] = 128;
			details[l * layerBytes + i * 4 + 1] = 128;
			details[l * layerBytes + i * 4 + 2] = 240;
			details[l * layerBytes + i * 4 + 3] = 0;
		}
	}
	m_voxels.set_textures(texSize, texSize, 2, colours, details);
	std::array<ax::VoxelMaterial, 2> mats{};
	m_voxels.set_materials(mats);

	auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
	// Large red floor at y=1, and a white ceiling slab at y=5 covering x=10..20, z=10..20 (sun comes from the side).
	for (int z{ 2 }; z < 30; ++z)
		for (int x{ 2 }; x < 30; ++x)
			chunk->set(x, 1, z, 1);
	for (int z{ 12 }; z < 20; ++z)
		for (int x{ 12 }; x < 20; ++x)
			chunk->set(x, 5, z, 2);

	std::array<ax::voxel::BlockAppearance, 3> appearance{};
	appearance[1] = { .layers = { 0, 0, 0, 0, 0, 0 }, .visible = true, .opaque = true };
	appearance[2] = { .layers = { 1, 1, 1, 1, 1, 1 }, .visible = true, .opaque = true };
	ax::voxel::PaddedBlocks padded{};
	std::array<const ax::voxel::VoxelChunk*, 27> neighbours{};
	neighbours[13] = chunk.get();
	ax::voxel::gather_padded(neighbours, padded);
	ax::voxel::VoxelMesh voxelMesh{};
	ax::voxel::mesh_chunk(padded, appearance, voxelMesh);
	const auto mesh{ m_voxels.upload(voxelMesh) };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);

	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.clouds = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.ambient = { 0.06f, 0.06f, 0.06f };
	env.sunDirection = glm::normalize(glm::vec3{ 0.7f, 0.55f, 0.3f });
	env.sunColour = { 6.0f, 6.0f, 6.0f };

	// Camera looking up at the underside of the white ceiling at (16, 5, 16).
	m_scene.camera().position = { 16.0, 2.5, 19.5 };
	m_scene.camera().yaw = 0.0f;
	m_scene.camera().pitch = 0.65f;

	const auto draw{ [&]() { m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f }); } };
	draw();
	const auto offImage{ render(0.0) };
	const auto offPixel{ offImage.at(64, 64) };
	EXPECT_LE(std::abs(offPixel[0] - offPixel[2]), 5);

	auto& indirect{ m_scene.indirect_light() };
	std::array<ax::IndirectMaterial, 3> indirectMats{
		ax::IndirectMaterial{ .colour = {}, .kind = ax::IndirectKind::Empty },
		ax::IndirectMaterial{ .colour = { 0.9f, 0.04f, 0.04f }, .kind = ax::IndirectKind::Solid },
		ax::IndirectMaterial{ .colour = { 0.85f, 0.85f, 0.85f }, .kind = ax::IndirectKind::Solid },
	};
	indirect.set_materials(indirectMats);
	indirect.set_source([chunk](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
	{
		if (coord == ax::voxel::ChunkCoord{ 0, 0, 0 }) return chunk;
		return nullptr;
	});
	indirect.rays = 8;
	indirect.enabled = true;

	Image onImage{};
	for (int f{ 1 }; f <= 24; ++f)
	{
		draw();
		onImage = render(static_cast<double>(f) / 60.0);
	}
	const auto onPixel{ onImage.at(64, 64) };
	EXPECT_GT(onPixel[0], onPixel[2] + 15) << "white ceiling should pick up red bounce light (r=" << onPixel[0]
		<< ", g=" << onPixel[1] << ", b=" << onPixel[2] << ")";
}

TEST_F(SceneRendererTest, IndirectCascadesLightARoomFromAGlowingBlock)
{
	// At night, a closed white room lit only by a glowing block on its floor (its light gathered by radiance cascades): the
	// far wall is lit, except where a pillar shades it, and nothing gets through the walls to the outside.
	const std::array<std::uint8_t, 8> colours{ 220, 220, 220, 255, 255, 230, 180, 255 };
	const std::array<std::uint8_t, 8> details{ 128, 128, 240, 0, 128, 128, 240, 0 };
	ASSERT_TRUE(m_voxels.set_textures(1, 1, 2, colours, details));
	std::array<ax::VoxelMaterial, 2> mats{};
	m_voxels.set_materials(mats);

	// The room, with and without a pillar between the glowing block and the far wall.
	std::array<ax::voxel::BlockAppearance, 3> appearance{};
	appearance[1] = { .layers = { 0, 0, 0, 0, 0, 0 }, .visible = true, .opaque = true };
	appearance[2] = { .layers = { 1, 1, 1, 1, 1, 1 }, .visible = true, .opaque = true };
	const auto room{ [&](bool pillar)
	{
		auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
		for (int y{ 1 }; y <= 8; ++y)
			for (int z{ 4 }; z <= 20; ++z)
				for (int x{ 4 }; x <= 20; ++x)
					if (y == 1 || y == 8 || x == 4 || x == 20 || z == 4 || z == 20) chunk->set(x, y, z, 1);
		chunk->set(12, 2, 12, 2);
		if (pillar)
			for (int y{ 2 }; y <= 6; ++y) chunk->set(12, y, 9, 1);
		return chunk;
	} };
	const auto mesh_of{ [&](const ax::voxel::VoxelChunk& chunk)
	{
		ax::voxel::PaddedBlocks padded{};
		std::array<const ax::voxel::VoxelChunk*, 27> neighbours{};
		neighbours[13] = &chunk;
		ax::voxel::gather_padded(neighbours, padded);
		ax::voxel::VoxelMesh voxelMesh{};
		ax::voxel::mesh_chunk(padded, appearance, voxelMesh);
		return m_voxels.upload(voxelMesh);
	} };
	const auto withPillar{ room(true) }, withoutPillar{ room(false) };
	const auto pillarMesh{ mesh_of(*withPillar) }, emptyMesh{ mesh_of(*withoutPillar) };
	ASSERT_NE(pillarMesh, ax::invalid_voxel_mesh);
	ASSERT_NE(emptyMesh, ax::invalid_voxel_mesh);
	auto chunk{ withPillar };
	auto mesh{ pillarMesh };

	darkness();
	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.clouds = false;
	env.reflections = false;
	env.ambientOcclusion = false;

	auto& indirect{ m_scene.indirect_light() };
	std::array<ax::IndirectMaterial, 3> indirectMats{
		ax::IndirectMaterial{ .colour = {}, .kind = ax::IndirectKind::Empty },
		ax::IndirectMaterial{ .colour = { 0.7f, 0.7f, 0.7f }, .kind = ax::IndirectKind::Solid },
		ax::IndirectMaterial{ .colour = { 1.0f, 0.9f, 0.7f }, .kind = ax::IndirectKind::Solid, .emission = { 12.0f, 10.0f, 7.0f } },
	};
	indirect.set_materials(indirectMats);
	indirect.set_source([&chunk](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
	{
		if (coord == ax::voxel::ChunkCoord{ 0, 0, 0 }) return chunk;
		return nullptr;
	});
	indirect.enabled = true;
	indirect.cascades = true;

	const auto view{ [&](const glm::dvec3& eye, const glm::dvec3& target)
	{
		const glm::dvec3 dir{ glm::normalize(target - eye) };
		m_scene.camera().position = eye;
		m_scene.camera().yaw = static_cast<float>(std::atan2(-dir.x, -dir.z));
		m_scene.camera().pitch = static_cast<float>(std::asin(dir.y));
		Image image{};
		for (int f{ 1 }; f <= 12; ++f)
		{
			m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
			image = render(static_cast<double>(f) / 60.0);
		}
		return image;
	} };
	const auto brightness{ [&](const Image& image, const glm::dvec3& world)
	{
		const auto at{ pixel_of(glm::vec3{ world - m_scene.camera().position }) };
		int sum{};
		for (int dy{ -1 }; dy <= 1; ++dy)
			for (int dx{ -1 }; dx <= 1; ++dx)
			{
				const auto p{ image.at(std::clamp(at.x + dx, 0, 127), std::clamp(at.y + dy, 0, 127)) };
				sum += p[0] + p[1] + p[2];
			}
		return sum / 27;
	} };

	// Inside, looking at the floor just behind the pillar, straight across from the glowing block: lit without the pillar,
	// shaded with it (softly: the probes carrying light from a few blocks away are a few blocks apart).
	const glm::dvec3 behind{ 12.5, 2.0, 7.5 };
	const auto shadedImage{ view({ 17.5, 5.0, 18.0 }, { 10.0, 3.5, 5.0 }) };
	save(shadedImage, "cascades_room_pillar");
	const int shaded{ brightness(shadedImage, behind) };
	chunk = withoutPillar;
	mesh = emptyMesh;
	indirect.invalidate({ 0, 0, 0 });
	const auto openImage{ view({ 17.5, 5.0, 18.0 }, { 10.0, 3.5, 5.0 }) };
	save(openImage, "cascades_room_open");
	const int open{ brightness(openImage, behind) };
	EXPECT_GT(open, 40) << "the glowing block does not light the room";
	EXPECT_GT(open * 4, shaded * 5) << "the pillar casts no shadow (without it " << open << ", with it " << shaded << ")";
	chunk = withPillar;
	mesh = pillarMesh;
	indirect.invalidate({ 0, 0, 0 });

	// Outside, looking at the room's side wall (x = 21, its outer face): dark.
	const auto outside{ view({ 28.0, 4.0, 12.5 }, { 21.0, 3.5, 12.5 }) };
	save(outside, "cascades_room_outside");
	EXPECT_LE(brightness(outside, { 21.0, 3.5, 12.5 }), 3) << "light leaks through the wall";
}

TEST_F(SceneRendererTest, IndirectLightTintsThroughGlass)
{
	// A white box enclosed on 5 sides with a green tinted glass front wall: sky light entering through the glass tints
	// the interior white back wall green.
	constexpr std::uint32_t texSize{ 4 };
	constexpr std::size_t layerBytes{ texSize * texSize * 4 };
	std::vector<std::uint8_t> colours(layerBytes), details(layerBytes);
	for (std::size_t i{}; i < texSize * texSize; ++i)
	{
		colours[i * 4 + 0] = 235; colours[i * 4 + 1] = 235; colours[i * 4 + 2] = 235; colours[i * 4 + 3] = 255;
		details[i * 4 + 0] = 128; details[i * 4 + 1] = 128; details[i * 4 + 2] = 240; details[i * 4 + 3] = 0;
	}
	m_voxels.set_textures(texSize, texSize, 1, colours, details);
	std::array<ax::VoxelMaterial, 1> mats{};
	m_voxels.set_materials(mats);

	auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
	// Hollow room at x=12..19, y=10..17, z=10..17: solid white walls/floor/ceiling, green glass on the +Z wall (z=17).
	for (int y{ 10 }; y <= 17; ++y)
		for (int z{ 10 }; z <= 17; ++z)
			for (int x{ 12 }; x <= 19; ++x)
			{
				const bool onWall{ x == 12 || x == 19 || y == 10 || y == 17 || z == 10 };
				if (onWall) chunk->set(x, y, z, 1);
				else if (z == 17) chunk->set(x, y, z, 2);
			}

	// Only mesh the solid white walls (block 1) so the camera inside looks directly at the back wall (z=10).
	std::array<ax::voxel::BlockAppearance, 3> appearance{};
	appearance[1] = { .layers = { 0, 0, 0, 0, 0, 0 }, .visible = true, .opaque = true };
	ax::voxel::PaddedBlocks padded{};
	std::array<const ax::voxel::VoxelChunk*, 27> neighbours{};
	neighbours[13] = chunk.get();
	ax::voxel::gather_padded(neighbours, padded);
	ax::voxel::VoxelMesh voxelMesh{};
	ax::voxel::mesh_chunk(padded, appearance, voxelMesh);
	const auto mesh{ m_voxels.upload(voxelMesh) };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);

	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.clouds = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.ambient = { 0.9f, 0.9f, 0.9f };
	env.sunColour = { 0.0f, 0.0f, 0.0f };

	// Camera inside the room looking at the back wall (z=11 face, facing +Z).
	m_scene.camera().position = { 16.0, 14.0, 15.0 };
	m_scene.camera().yaw = 0.0f;
	m_scene.camera().pitch = 0.0f;

	auto& indirect{ m_scene.indirect_light() };
	std::array<ax::IndirectMaterial, 3> indirectMats{
		ax::IndirectMaterial{ .colour = {}, .kind = ax::IndirectKind::Empty },
		ax::IndirectMaterial{ .colour = { 0.85f, 0.85f, 0.85f }, .kind = ax::IndirectKind::Solid },
		ax::IndirectMaterial{ .colour = { 0.04f, 0.95f, 0.04f }, .kind = ax::IndirectKind::Tint },
	};
	indirect.set_materials(indirectMats);
	indirect.set_source([chunk](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
	{
		if (coord == ax::voxel::ChunkCoord{ 0, 0, 0 }) return chunk;
		return nullptr;
	});
	indirect.rays = 8;
	indirect.enabled = true;

	Image image{};
	for (int f{ 1 }; f <= 24; ++f)
	{
		m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
		image = render(static_cast<double>(f) / 60.0);
	}
	const auto px{ image.at(64, 64) };
	EXPECT_GT(px[1], px[0] + 15) << "interior wall should be tinted green through glass (r=" << px[0]
		<< ", g=" << px[1] << ", b=" << px[2] << ")";
	EXPECT_GT(px[1], px[2] + 15) << "interior wall should be tinted green through glass (r=" << px[0]
		<< ", g=" << px[1] << ", b=" << px[2] << ")";
}

TEST_F(SceneRendererTest, ReliefSideFaceDoesNotWrapIntoFloor)
{
	// A two-tone side texture (bright green top rows, brown bottom rows) with relief, sitting on a grey floor and
	// viewed steeply from above: rays stepping through bottom-row pits into the solid block underneath must clamp
	// inside the starting block rather than wrap to the texture's green top edge.
	constexpr std::uint32_t texSize{ 16 };
	constexpr std::size_t layerBytes{ texSize * texSize * 4 };
	std::vector<std::uint8_t> colours(2 * layerBytes), details(2 * layerBytes);
	for (std::uint32_t y{}; y < texSize; ++y)
		for (std::uint32_t x{}; x < texSize; ++x)
		{
			const std::size_t i{ (y * texSize + x) * 4 };
			// Layer 0: grey floor/top
			colours[i + 0] = 160; colours[i + 1] = 160; colours[i + 2] = 160; colours[i + 3] = 255;
			// Layer 1: bright green in the top 2 rows (y < 2), brown everywhere below.
			const bool topBand{ y < 2 };
			colours[layerBytes + i + 0] = topBand ? 20 : 140;
			colours[layerBytes + i + 1] = topBand ? 235 : 70;
			colours[layerBytes + i + 2] = topBand ? 20 : 35;
			colours[layerBytes + i + 3] = 255;
			for (std::size_t l{}; l < 2; ++l)
			{
				details[l * layerBytes + i + 0] = 128;
				details[l * layerBytes + i + 1] = 128;
				details[l * layerBytes + i + 2] = 240;
				details[l * layerBytes + i + 3] = 0;
			}
		}
	m_voxels.set_textures(texSize, texSize, 2, colours, details);
	std::array<ax::VoxelMaterial, 2> mats{};
	mats[0].relief = 1.0f; mats[0].bevel = 1.0f;
	mats[1].relief = 3.0f; mats[1].bevel = 2.0f;
	m_voxels.set_materials(mats);

	auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
	for (int z{ 12 }; z <= 20; ++z)
		for (int x{ 12 }; x <= 20; ++x)
			chunk->set(x, 10, z, 1);
	for (int z{ 14 }; z <= 18; ++z)
		for (int x{ 16 }; x <= 18; ++x)
			chunk->set(x, 11, z, 2);

	std::array<ax::voxel::BlockAppearance, 3> appearance{};
	appearance[1] = { .layers = { 0, 0, 0, 0, 0, 0 }, .visible = true, .opaque = true };
	appearance[2] = { .layers = { 1, 1, 0, 0, 1, 1 }, .visible = true, .opaque = true };
	ax::voxel::PaddedBlocks padded{};
	std::array<const ax::voxel::VoxelChunk*, 27> neighbours{};
	neighbours[13] = chunk.get();
	ax::voxel::gather_padded(neighbours, padded);
	ax::voxel::VoxelMesh voxelMesh{};
	ax::voxel::mesh_chunk(padded, appearance, voxelMesh);
	const auto mesh{ m_voxels.upload(voxelMesh) };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);

	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.clouds = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.ambient = { 0.4f, 0.4f, 0.4f };
	env.sunDirection = glm::normalize(glm::vec3{ 0.4f, 0.85f, 0.2f });
	env.sunColour = { 3.5f, 3.5f, 3.5f };

	auto& indirect{ m_scene.indirect_light() };
	std::array<ax::IndirectMaterial, 3> indirectMats{
		ax::IndirectMaterial{ .colour = {}, .kind = ax::IndirectKind::Empty },
		ax::IndirectMaterial{ .colour = { 0.5f, 0.5f, 0.5f }, .kind = ax::IndirectKind::Solid },
		ax::IndirectMaterial{ .colour = { 0.4f, 0.2f, 0.1f }, .kind = ax::IndirectKind::Solid },
	};
	indirect.set_materials(indirectMats);
	indirect.set_source([chunk](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
	{
		if (coord == ax::voxel::ChunkCoord{ 0, 0, 0 }) return chunk;
		return nullptr;
	});
	indirect.rays = 4;
	indirect.enabled = true;

	// Look steeply down at the bottom seam of the -X face (x = 16, y = 11, z = 16).
	m_scene.camera().position = { 14.3, 13.0, 16.5 };
	m_scene.camera().yaw = -1.5707963f;	// look along +X
	m_scene.camera().pitch = -0.82f;

	Image image{};
	for (int f{ 1 }; f <= 4; ++f)
	{
		m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
		image = render(static_cast<double>(f) / 60.0);
	}
	// The bottom seam (y = 11) projects into the lower half of the viewport; no wrapped bright-green pixels should
	// appear there (the green band is only at the top of the block, y = 12, in the upper half).
	int greenInBottomHalf{};
	for (std::uint32_t y{ 68 }; y < 120; ++y)
		for (std::uint32_t x{ 16 }; x < 112; ++x)
		{
			const auto p{ image.at(x, y) };
			if (p[1] > p[0] + 25 && p[1] > p[2] + 25) ++greenInBottomHalf;
		}
	EXPECT_EQ(greenInBottomHalf, 0) << "bottom edge of relief side face wrapped to the texture's green top band";
}

TEST_F(SceneRendererTest, ReliefBevelDiscardsAtGrazingSilhouette)
{
	// A single beveled red block in open air viewed at a steep grazing angle to one face: rays entering the beveled
	// corner and leaving through an open edge must discard to sky rather than fall back to the flat un-beveled quad.
	constexpr std::uint32_t texSize{ 16 };
	constexpr std::size_t layerBytes{ texSize * texSize * 4 };
	std::vector<std::uint8_t> colours(layerBytes), details(layerBytes);
	for (std::size_t i{}; i < texSize * texSize; ++i)
	{
		colours[i * 4 + 0] = 235; colours[i * 4 + 1] = 25; colours[i * 4 + 2] = 25; colours[i * 4 + 3] = 255;
		details[i * 4 + 0] = 128; details[i * 4 + 1] = 128; details[i * 4 + 2] = 240; details[i * 4 + 3] = 0;
	}
	m_voxels.set_textures(texSize, texSize, 1, colours, details);
	std::array<ax::VoxelMaterial, 1> mats{};
	mats[0].relief = 0.0f;
	mats[0].bevel = 4.0f;
	m_voxels.set_materials(mats);

	auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
	chunk->set(16, 16, 16, 1);

	std::array<ax::voxel::BlockAppearance, 2> appearance{};
	appearance[1] = { .layers = { 0, 0, 0, 0, 0, 0 }, .visible = true, .opaque = true };
	ax::voxel::PaddedBlocks padded{};
	std::array<const ax::voxel::VoxelChunk*, 27> neighbours{};
	neighbours[13] = chunk.get();
	ax::voxel::gather_padded(neighbours, padded);
	ax::voxel::VoxelMesh voxelMesh{};
	ax::voxel::mesh_chunk(padded, appearance, voxelMesh);
	const auto mesh{ m_voxels.upload(voxelMesh) };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);

	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.clouds = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.ambient = { 0.4f, 0.4f, 0.4f };
	env.sunDirection = glm::normalize(glm::vec3{ -0.4f, 0.8f, -0.4f });
	env.sunColour = { 3.0f, 3.0f, 3.0f };

	auto& indirect{ m_scene.indirect_light() };
	std::array<ax::IndirectMaterial, 2> indirectMats{
		ax::IndirectMaterial{ .colour = {}, .kind = ax::IndirectKind::Empty },
		ax::IndirectMaterial{ .colour = { 0.8f, 0.1f, 0.1f }, .kind = ax::IndirectKind::Solid },
	};
	indirect.set_materials(indirectMats);
	indirect.set_source([chunk](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
	{
		if (coord == ax::voxel::ChunkCoord{ 0, 0, 0 }) return chunk;
		return nullptr;
	});
	indirect.rays = 4;
	indirect.enabled = true;

	// Aim at the beveled top-front edge (16.05, 16.95, 16.0) from a grazing angle to the -Z face (z = 16), so the ray
	// stays within 2 texels of both the +Y and -Z open faces across the whole block and must exit into air and discard.
	const glm::dvec3 target{ 16.05, 16.95, 16.0 };
	const glm::dvec3 eye{ 14.5, 17.02, 15.85 };
	const glm::dvec3 dir{ glm::normalize(target - eye) };
	m_scene.camera().position = eye;
	m_scene.camera().yaw = static_cast<float>(std::atan2(-dir.x, -dir.z));
	m_scene.camera().pitch = static_cast<float>(std::asin(dir.y));

	Image image{};
	for (int f{ 1 }; f <= 4; ++f)
	{
		m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
		image = render(static_cast<double>(f) / 60.0);
	}
	// The centre pixel looks right through the beveled-off corner: it must show sky, not the red block.
	const auto corner{ image.at(64, 64) };
	EXPECT_LE(corner[0], corner[2] + 20) << "grazing beveled corner should discard to sky (r=" << corner[0]
		<< ", g=" << corner[1] << ", b=" << corner[2] << ")";
}

TEST_F(SceneRendererTest, PointLightsDoNotLeakIntoSealedBox)
{
	// A 10x10x10 hollow outer box of glowing blocks ([10..19]) surrounding a sealed 6x6x6 hollow box ([12..17],
	// interior [13..16]), with more point lights than shadow slots and the camera moved across several positions
	// inside the inner box: every pixel inside the sealed box must stay uniformly dark.
	constexpr std::uint32_t texSize{ 16 };
	constexpr std::size_t layerBytes{ texSize * texSize * 4 };
	std::vector<std::uint8_t> colours(layerBytes), details(layerBytes);
	for (std::size_t i{}; i < texSize * texSize; ++i)
	{
		colours[i * 4 + 0] = 200; colours[i * 4 + 1] = 200; colours[i * 4 + 2] = 200; colours[i * 4 + 3] = 255;
		details[i * 4 + 0] = 128; details[i * 4 + 1] = 128; details[i * 4 + 2] = 240; details[i * 4 + 3] = 0;
	}
	m_voxels.set_textures(texSize, texSize, 1, colours, details);
	std::array<ax::VoxelMaterial, 1> mats{};
	mats[0].relief = 2.0f;
	mats[0].bevel = 2.0f;
	m_voxels.set_materials(mats);

	auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
	for (int y{ 10 }; y <= 19; ++y)
		for (int z{ 10 }; z <= 19; ++z)
			for (int x{ 10 }; x <= 19; ++x)
			{
				const bool onOuter{ x == 10 || x == 19 || y == 10 || y == 19 || z == 10 || z == 19 };
				const bool inInner{ x >= 12 && x <= 17 && y >= 12 && y <= 17 && z >= 12 && z <= 17 };
				const bool onInner{ inInner && (x == 12 || x == 17 || y == 12 || y == 17 || z == 12 || z == 17) };
				if (onOuter || onInner) chunk->set(x, y, z, 1);
			}

	std::array<ax::voxel::BlockAppearance, 2> appearance{};
	appearance[1] = { .layers = { 0, 0, 0, 0, 0, 0 }, .visible = true, .opaque = true };
	ax::voxel::PaddedBlocks padded{};
	std::array<const ax::voxel::VoxelChunk*, 27> neighbours{};
	neighbours[13] = chunk.get();
	ax::voxel::gather_padded(neighbours, padded);
	ax::voxel::VoxelMesh voxelMesh{};
	ax::voxel::mesh_chunk(padded, appearance, voxelMesh);
	const auto mesh{ m_voxels.upload(voxelMesh) };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);

	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.clouds = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.ambient = { 0.0f, 0.0f, 0.0f };
	env.sunColour = { 0.0f, 0.0f, 0.0f };

	// Place 24 bright shadowed lights in the 1-block gap around the sealed 6x6x6 box (more than the 8 shadow slots:
	// tests both shadow cubemap tightness and that overflow voxel-backed lights do not leak unshadowed).
	m_scene.set_point_shadow_slots(8);
	std::vector<glm::dvec3> lightPositions{};
	for (const double u : { 13.0, 17.0 })
		for (const double v : { 13.0, 17.0 })
		{
			lightPositions.push_back({ 11.08, u, v });
			lightPositions.push_back({ 18.92, u, v });
			lightPositions.push_back({ u, 11.08, v });
			lightPositions.push_back({ u, 18.92, v });
			lightPositions.push_back({ u, v, 11.08 });
			lightPositions.push_back({ u, v, 18.92 });
		}

	// Test multiple camera positions and look directions inside the sealed 6x6x6 box (interior [13..17]).
	struct ViewPose { glm::dvec3 pos; float yaw; float pitch; };
	const std::array<ViewPose, 3> poses{ {
		{ { 15.0, 15.0, 15.0 }, -0.6f, 0.25f },
		{ { 13.5, 14.0, 13.5 }, -2.35f, -0.35f },
		{ { 16.4, 16.3, 14.2 }, 0.8f, 0.45f },
	} };

	int frameIndex{ 1 };
	for (const auto& pose : poses)
	{
		m_scene.camera().position = pose.pos;
		m_scene.camera().yaw = pose.yaw;
		m_scene.camera().pitch = pose.pitch;
		Image image{};
		for (int f{}; f < 2; ++f, ++frameIndex)
		{
			m_scene.point_lights().clear();
			// First 8 lights have voxelShadow = 0 so the shadow cubemaps themselves are exercised directly; the rest
			// use voxelShadow = 0.75 (like glowing blocks) so overflow lights beyond the 8 slots must not leak.
			for (std::size_t i{}; i < lightPositions.size(); ++i)
				m_scene.point_lights().push_back({ .position = lightPositions[i], .colour = { 10.0f, 8.0f, 4.0f },
					.radius = 15.0f, .shadows = true, .shadowNear = 0.12f, .voxelShadow = i < 8 ? 0.0f : 0.75f });
			m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
			image = render(static_cast<double>(frameIndex) / 60.0);
		}
		int maxLuma{};
		int litPixels{};
		for (std::uint32_t y{}; y < s_size; ++y)
			for (std::uint32_t x{}; x < s_size; ++x)
			{
				const auto p{ image.at(x, y) };
				const int m{ std::max({ static_cast<int>(p[0]), static_cast<int>(p[1]), static_cast<int>(p[2]) }) };
				if (m > maxLuma) maxLuma = m;
				if (m > 2) ++litPixels;
			}
		EXPECT_EQ(litPixels, 0) << "point lights leaked into sealed 6x6x6 box from pos=(" << pose.pos.x << "," << pose.pos.y
			<< "," << pose.pos.z << ") (litPixels=" << litPixels << ", maxLuma=" << maxLuma << ")";
	}
}

TEST_F(SceneRendererTest, ReliefUniformMaterialHasNoRandomNoise)
{
	// A flat uniform grey floor rendered with reliefNoise=0 must stay completely uniform (no random pits or shadows),
	// whereas the same floor with reliefNoise=1 and reliefGrain=0.95 must show strong lumpy relief variation.
	constexpr std::uint32_t texSize{ 16 };
	constexpr std::size_t layerBytes{ texSize * texSize * 4 };
	std::vector<std::uint8_t> colours(layerBytes), details(layerBytes);
	for (std::size_t i{}; i < texSize * texSize; ++i)
	{
		colours[i * 4 + 0] = 190; colours[i * 4 + 1] = 190; colours[i * 4 + 2] = 190; colours[i * 4 + 3] = 255;
		details[i * 4 + 0] = 128; details[i * 4 + 1] = 128; details[i * 4 + 2] = 230; details[i * 4 + 3] = 0;
	}
	m_voxels.set_textures(texSize, texSize, 1, colours, details);

	auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
	for (int z{ 14 }; z <= 18; ++z)
		for (int x{ 14 }; x <= 18; ++x)
			chunk->set(x, 16, z, 1);

	std::array<ax::voxel::BlockAppearance, 2> appearance{};
	appearance[1] = { .layers = { 0, 0, 0, 0, 0, 0 }, .visible = true, .opaque = true };
	ax::voxel::PaddedBlocks padded{};
	std::array<const ax::voxel::VoxelChunk*, 27> neighbours{};
	neighbours[13] = chunk.get();
	ax::voxel::gather_padded(neighbours, padded);
	ax::voxel::VoxelMesh voxelMesh{};
	ax::voxel::mesh_chunk(padded, appearance, voxelMesh);
	const auto mesh{ m_voxels.upload(voxelMesh) };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);

	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.clouds = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.ambient = { 0.3f, 0.3f, 0.3f };
	env.sunDirection = glm::normalize(glm::vec3{ 0.6f, 0.5f, 0.4f });
	env.sunColour = { 3.5f, 3.5f, 3.5f };

	auto& indirect{ m_scene.indirect_light() };
	std::array<ax::IndirectMaterial, 2> indirectMats{
		ax::IndirectMaterial{ .colour = {}, .kind = ax::IndirectKind::Empty },
		ax::IndirectMaterial{ .colour = { 0.6f, 0.6f, 0.6f }, .kind = ax::IndirectKind::Solid },
	};
	indirect.set_materials(indirectMats);
	indirect.set_source([chunk](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
	{
		if (coord == ax::voxel::ChunkCoord{ 0, 0, 0 }) return chunk;
		return nullptr;
	});
	indirect.rays = 4;
	indirect.enabled = true;

	const glm::dvec3 target{ 16.5, 17.0, 16.5 };
	const glm::dvec3 eye{ 16.5, 18.8, 17.8 };
	const glm::dvec3 dir{ glm::normalize(target - eye) };
	m_scene.camera().position = eye;
	m_scene.camera().yaw = static_cast<float>(std::atan2(-dir.x, -dir.z));
	m_scene.camera().pitch = static_cast<float>(std::asin(dir.y));

	const auto measure_spread{ [&](const ax::VoxelMaterial& mat, int startFrame) -> int
	{
		std::array<ax::VoxelMaterial, 1> mats{ mat };
		m_voxels.set_materials(mats);
		Image image{};
		for (int f{}; f < 4; ++f)
		{
			m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
			image = render(static_cast<double>(startFrame + f) / 60.0);
		}
		int lo{ 255 }, hi{ 0 };
		for (std::uint32_t y{ 48 }; y < 80; ++y)
			for (std::uint32_t x{ 48 }; x < 80; ++x)
			{
				const int r{ image.at(x, y)[0] };
				lo = std::min(lo, r);
				hi = std::max(hi, r);
			}
		return hi - lo;
	} };

	ax::VoxelMaterial uniformMat{};
	uniformMat.relief = 2.0f;
	uniformMat.bevel = 0.0f;
	uniformMat.reliefNoise = 0.0f;
	uniformMat.reliefTexture = 1.0f;
	const int uniformSpread{ measure_spread(uniformMat, 1) };

	ax::VoxelMaterial noisyMat{};
	noisyMat.relief = 3.0f;
	noisyMat.bevel = 0.0f;
	noisyMat.reliefNoise = 1.0f;
	noisyMat.reliefGrain = 0.95f;
	noisyMat.reliefTexture = 1.0f;
	const int noisySpread{ measure_spread(noisyMat, 10) };

	EXPECT_LE(uniformSpread, 12) << "uniform material with reliefNoise=0 should not show random noise (spread=" << uniformSpread << ")";
	EXPECT_GE(noisySpread, 40) << "high-grain noisy material should show strong relief shading variation (spread=" << noisySpread << ")";
}

TEST_F(SceneRendererTest, ReliefOfATurnedMeshTurnsWithIt)
{
	// A mesh uploaded with its own occupancy, without the indirect light volume: it has relief, and turned (with the
	// camera and the sun turned alike) it looks the same. The same mesh without occupancy stays flat.
	constexpr std::uint32_t texSize{ 16 };
	constexpr std::size_t layerBytes{ texSize * texSize * 4 };
	std::vector<std::uint8_t> colours(layerBytes), details(layerBytes);
	for (std::size_t i{}; i < texSize * texSize; ++i)
	{
		colours[i * 4 + 0] = 190; colours[i * 4 + 1] = 190; colours[i * 4 + 2] = 190; colours[i * 4 + 3] = 255;
		details[i * 4 + 0] = 128; details[i * 4 + 1] = 128; details[i * 4 + 2] = 230; details[i * 4 + 3] = 0;
	}
	m_voxels.set_textures(texSize, texSize, 1, colours, details);
	std::array<ax::VoxelMaterial, 1> mats{};
	mats[0].relief = 3.0f;
	mats[0].bevel = 2.0f;
	mats[0].reliefNoise = 1.0f;
	mats[0].reliefGrain = 0.5f;
	m_voxels.set_materials(mats);

	auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
	for (int z{ 14 }; z <= 18; ++z)
		for (int x{ 14 }; x <= 18; ++x)
			chunk->set(x, 16, z, 1);
	std::array<ax::voxel::BlockAppearance, 2> appearance{};
	appearance[1] = { .layers = { 0, 0, 0, 0, 0, 0 }, .visible = true, .opaque = true };
	ax::voxel::PaddedBlocks padded{};
	std::array<const ax::voxel::VoxelChunk*, 27> neighbours{};
	neighbours[13] = chunk.get();
	ax::voxel::gather_padded(neighbours, padded);
	ax::voxel::VoxelMesh voxelMesh{};
	ax::voxel::mesh_chunk(padded, appearance, voxelMesh);
	ax::voxel::VoxelOccupancy occupancy{};
	ax::voxel::pack_occupancy(padded, appearance, { -1, 2, -3 }, occupancy);
	const auto flat{ m_voxels.upload(voxelMesh) };
	const auto worn{ m_voxels.upload(voxelMesh, false, &occupancy) };
	ASSERT_NE(flat, ax::invalid_voxel_mesh);
	ASSERT_NE(worn, ax::invalid_voxel_mesh);

	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.clouds = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.ambient = { 0.3f, 0.3f, 0.3f };
	env.sunColour = { 3.5f, 3.5f, 3.5f };
	m_scene.indirect_light().enabled = false;

	int frameIndex{ 1 };
	const auto view{ [&](ax::VoxelMeshId mesh, double angle)
	{
		// All turned about the middle of the slab.
		const glm::dvec3 middle{ 16.5, 17.0, 16.5 };
		const auto turn{ glm::rotate(glm::dmat4{ 1.0 }, angle, glm::dvec3{ 0.0, 1.0, 0.0 }) };
		const auto model{ glm::translate(glm::dmat4{ 1.0 }, middle) * turn * glm::translate(glm::dmat4{ 1.0 }, -middle) };
		const glm::dvec3 eye{ model * glm::dvec4{ 16.5, 18.8, 17.8, 1.0 } };
		const auto dir{ glm::normalize(middle - eye) };
		env.sunDirection = glm::vec3{ glm::normalize(glm::dvec3{ turn * glm::dvec4{ 0.6, 0.5, 0.4, 0.0 } }) };
		m_scene.camera().position = eye;
		m_scene.camera().yaw = static_cast<float>(std::atan2(-dir.x, -dir.z));
		m_scene.camera().pitch = static_cast<float>(std::asin(dir.y));
		Image image{};
		for (int f{}; f < 3; ++f, ++frameIndex)
		{
			m_voxels.draw(mesh, model, glm::vec3{ 0.0f }, glm::vec3{ 32.0f }, 0, false);
			image = render(static_cast<double>(frameIndex) / 60.0);
		}
		return image;
	} };
	const auto spread{ [](const Image& image)
	{
		int lo{ 255 }, hi{ 0 };
		for (std::uint32_t y{ 48 }; y < 80; ++y)
			for (std::uint32_t x{ 48 }; x < 80; ++x)
			{
				const int r{ image.at(x, y)[0] };
				lo = std::min(lo, r);
				hi = std::max(hi, r);
			}
		return hi - lo;
	} };
	EXPECT_LE(spread(view(flat, 0.7)), 12) << "without occupancy a turned mesh is flat";
	const auto straight{ view(worn, 0.0) };
	EXPECT_GE(spread(straight), 40) << "with it, it has relief";
	for (const double angle : { 0.7, 2.5 })
	{
		const auto turned{ view(worn, angle) };
		EXPECT_GE(spread(turned), 40);
		int different{};
		for (std::uint32_t y{ 48 }; y < 80; ++y)
			for (std::uint32_t x{ 48 }; x < 80; ++x)
				if (std::abs(static_cast<int>(straight.at(x, y)[0]) - static_cast<int>(turned.at(x, y)[0])) > 24) ++different;
		// (Pixels on the edges of the texels may fall either way.)
		EXPECT_LE(different, 32 * 32 / 12) << "turned by " << angle << " the relief should look the same";
	}
	m_voxels.release(flat);
	m_voxels.release(worn);
	EXPECT_EQ(m_voxels.upload({}), ax::invalid_voxel_mesh);
}

TEST_F(SceneRendererTest, ReliefPairedTopAndSideCarveConsistently)
{
	// A multi-material block with a noisy top (layer 0, green) paired with clumpy sides (layer 1, brown) must render
	// both faces cleanly without edge holes and discard rays passing through the shared beveled corner.
	constexpr std::uint32_t texSize{ 16 };
	constexpr std::size_t layerBytes{ texSize * texSize * 4 };
	std::vector<std::uint8_t> colours(layerBytes * 2), details(layerBytes * 2);
	for (std::size_t i{}; i < texSize * texSize; ++i)
	{
		// Layer 0: green top.
		colours[i * 4 + 0] = 60; colours[i * 4 + 1] = 180; colours[i * 4 + 2] = 50; colours[i * 4 + 3] = 255;
		details[i * 4 + 0] = 128; details[i * 4 + 1] = 128; details[i * 4 + 2] = 230; details[i * 4 + 3] = 0;
		// Layer 1: brown side.
		const auto j{ layerBytes + i * 4 };
		colours[j + 0] = 150; colours[j + 1] = 95; colours[j + 2] = 55; colours[j + 3] = 255;
		details[j + 0] = 128; details[j + 1] = 128; details[j + 2] = 240; details[j + 3] = 0;
	}
	m_voxels.set_textures(texSize, texSize, 2, colours, details);

	std::array<ax::VoxelMaterial, 2> mats{};
	mats[0].relief = 3.0f;
	mats[0].bevel = 2.0f;
	mats[0].reliefNoise = 1.0f;
	mats[0].reliefGrain = 0.95f;
	mats[0].reliefSideLayer = 1;

	mats[1].relief = 2.0f;
	mats[1].bevel = 2.0f;
	mats[1].reliefNoise = 1.0f;
	mats[1].reliefGrain = 0.25f;
	mats[1].reliefTopLayer = 0;
	m_voxels.set_materials(mats);

	auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
	chunk->set(16, 16, 16, 1);

	std::array<ax::voxel::BlockAppearance, 2> appearance{};
	appearance[1] = { .layers = { 1, 1, 0, 1, 1, 1 }, .visible = true, .opaque = true };
	ax::voxel::PaddedBlocks padded{};
	std::array<const ax::voxel::VoxelChunk*, 27> neighbours{};
	neighbours[13] = chunk.get();
	ax::voxel::gather_padded(neighbours, padded);
	ax::voxel::VoxelMesh voxelMesh{};
	ax::voxel::mesh_chunk(padded, appearance, voxelMesh);
	const auto mesh{ m_voxels.upload(voxelMesh) };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);

	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.clouds = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.ambient = { 0.4f, 0.4f, 0.4f };
	env.sunDirection = glm::normalize(glm::vec3{ -0.4f, 0.8f, -0.4f });
	env.sunColour = { 3.0f, 3.0f, 3.0f };

	auto& indirect{ m_scene.indirect_light() };
	std::array<ax::IndirectMaterial, 2> indirectMats{
		ax::IndirectMaterial{ .colour = {}, .kind = ax::IndirectKind::Empty },
		ax::IndirectMaterial{ .colour = { 0.4f, 0.5f, 0.3f }, .kind = ax::IndirectKind::Solid },
	};
	indirect.set_materials(indirectMats);
	indirect.set_source([chunk](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
	{
		if (coord == ax::voxel::ChunkCoord{ 0, 0, 0 }) return chunk;
		return nullptr;
	});
	indirect.rays = 4;
	indirect.enabled = true;

	const glm::dvec3 target{ 16.5, 16.6, 16.5 };
	const glm::dvec3 eye{ 14.8, 17.9, 14.8 };
	const glm::dvec3 dir{ glm::normalize(target - eye) };
	m_scene.camera().position = eye;
	m_scene.camera().yaw = static_cast<float>(std::atan2(-dir.x, -dir.z));
	m_scene.camera().pitch = static_cast<float>(std::asin(dir.y));

	Image image{};
	for (int f{ 1 }; f <= 4; ++f)
	{
		m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
		image = render(static_cast<double>(f) / 60.0);
	}
	int greenTopPixels{}, brownSidePixels{};
	for (std::uint32_t y{}; y < s_size; ++y)
		for (std::uint32_t x{}; x < s_size; ++x)
		{
			const auto p{ image.at(x, y) };
			if (p[1] > p[0] + 25 && p[1] > p[2] + 25) ++greenTopPixels;
			if (p[0] > p[2] + 25 && p[0] > p[1] + 10) ++brownSidePixels;
		}
	EXPECT_GT(greenTopPixels, 200) << "paired top face did not render visibly (greenTopPixels=" << greenTopPixels << ")";
	EXPECT_GT(brownSidePixels, 200) << "paired side faces did not render visibly (brownSidePixels=" << brownSidePixels << ")";
}

TEST_F(SceneRendererTest, ReliefHandOffKeepsNoisyFloorBrightnessSteady)
{
	// A wide floor of a noisy, fine-grained relief material (like grass), seen from several heights under several suns.
	// Its brightness by distance must follow the marched relief's (marched all the way out, as reference): where the
	// march hands off to the distant approximation no brighter band may appear, nor the distance beyond darken.
	constexpr std::uint32_t texSize{ 16 };
	constexpr std::size_t layerBytes{ texSize * texSize * 4 };
	std::vector<std::uint8_t> colours(layerBytes), details(layerBytes);
	for (std::uint32_t i{}; i < texSize * texSize; ++i)
	{
		// Green with darker and lighter texels (a fixed hash), so the texture carves some of the relief too.
		const auto hash{ (i * 2654435761u) >> 24 };
		const float k{ 0.75f + 0.5f * static_cast<float>(hash) / 255.0f };
		colours[i * 4 + 0] = static_cast<std::uint8_t>(70.0f * k);
		colours[i * 4 + 1] = static_cast<std::uint8_t>(150.0f * k);
		colours[i * 4 + 2] = static_cast<std::uint8_t>(45.0f * k);
		colours[i * 4 + 3] = 255;
		details[i * 4 + 0] = 128; details[i * 4 + 1] = 128; details[i * 4 + 2] = 225; details[i * 4 + 3] = 0;
	}
	m_voxels.set_textures(texSize, texSize, 1, colours, details);
	std::array<ax::VoxelMaterial, 1> mats{};
	mats[0].relief = 3.0f;
	mats[0].bevel = 2.0f;
	mats[0].reliefNoise = 1.0f;
	mats[0].reliefGrain = 0.95f;
	mats[0].reliefTexture = 0.6f;
	m_voxels.set_materials(mats);

	// A floor at y 16 across 4x4 chunks (world x and z -64..63), meshed with its neighbours so no inner sides show.
	auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
	for (int z{}; z < ax::voxel::chunk_size; ++z)
		for (int x{}; x < ax::voxel::chunk_size; ++x)
			chunk->set(x, 16, z, 1);
	std::array<ax::voxel::BlockAppearance, 2> appearance{};
	appearance[1] = { .layers = { 0, 0, 0, 0, 0, 0 }, .visible = true, .opaque = true };
	std::array<const ax::voxel::VoxelChunk*, 27> neighbours{};
	for (int dz{}; dz < 3; ++dz)
		for (int dx{}; dx < 3; ++dx)
			neighbours[static_cast<std::size_t>((1 * 3 + dz) * 3 + dx)] = chunk.get();
	auto padded{ std::make_unique<ax::voxel::PaddedBlocks>() };
	ax::voxel::gather_padded(neighbours, *padded);
	ax::voxel::VoxelMesh voxelMesh{};
	ax::voxel::mesh_chunk(*padded, appearance, voxelMesh);
	const auto mesh{ m_voxels.upload(voxelMesh) };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);

	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.clouds = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.ambient = { 0.35f, 0.35f, 0.35f };
	env.sunDirection = glm::normalize(glm::vec3{ 0.3f, 0.8f, 0.45f });
	env.sunColour = { 3.0f, 3.0f, 3.0f };

	auto& indirect{ m_scene.indirect_light() };
	std::array<ax::IndirectMaterial, 2> indirectMats{
		ax::IndirectMaterial{ .colour = {}, .kind = ax::IndirectKind::Empty },
		ax::IndirectMaterial{ .colour = { 0.3f, 0.55f, 0.2f }, .kind = ax::IndirectKind::Solid },
	};
	indirect.set_materials(indirectMats);
	indirect.set_source([chunk](ax::voxel::ChunkCoord coord) -> std::shared_ptr<const ax::voxel::VoxelChunk>
	{
		if (coord.y == 0 && coord.x >= -2 && coord.x < 2 && coord.z >= -2 && coord.z < 2) return chunk;
		return nullptr;
	});
	indirect.rays = 4;
	indirect.enabled = true;

	// Standing on the floor, eyes `eyeHeight` above it, looking slightly down along it: the floor's brightness by distance
	// (8 to 64 blocks, every 2), from rows of the image (several places averaged, as the wear differs from place to place).
	const std::array<glm::dvec2, 8> places{ glm::dvec2{ -6.3, 30.0 }, glm::dvec2{ 5.7, 26.4 }, glm::dvec2{ 0.4, 34.2 },
		glm::dvec2{ -1.9, 22.7 }, glm::dvec2{ 9.2, 41.5 }, glm::dvec2{ -11.6, 37.1 }, glm::dvec2{ 3.3, 45.8 },
		glm::dvec2{ -4.4, 19.3 } };
	// Both profiles are taken together, place by place (the indirect light is still settling under a new sun): with the
	// material's usual relief distance, and marched all the way out (the reference).
	int frame{ 1 };
	const auto draw_floor{ [&](int frames)
	{
		Image image{};
		for (int f{}; f < frames; ++f)
		{
			for (int cz{ -2 }; cz < 2; ++cz)
				for (int cx{ -2 }; cx < 2; ++cx)
					m_voxels.draw(mesh, glm::translate(glm::dmat4{ 1.0 }, glm::dvec3{ cx * 32.0, 0.0, cz * 32.0 }));
			image = render(static_cast<double>(frame++) / 60.0);
		}
		return image;
	} };
	const auto profiles_of{ [&](double eyeHeight, float pitch, const glm::vec3& sun)
	{
		env.sunDirection = glm::normalize(sun);
		std::array<std::vector<double>, 2> brightness{ std::vector<double>(29, 0.0), std::vector<double>(29, 0.0) };
		for (std::size_t p{}; p < places.size(); ++p)
		{
			const auto& place{ places[p] };
			m_scene.camera().position = glm::dvec3{ place.x, 17.0 + eyeHeight, place.y };
			m_scene.camera().yaw = 0.0f;
			m_scene.camera().pitch = pitch;
			for (std::size_t which{}; which < 2; ++which)
			{
				mats[0].reliefDistance = which == 0 ? 20.0f : 100.0f;
				m_voxels.set_materials(mats);
				const auto image{ draw_floor(which == 1 ? 2 : (p == 0 ? 40 : 8)) };
				for (std::size_t i{}; i < brightness[which].size(); ++i)
				{
					// The row where the floor is this far away (straight ahead, along -Z).
					const double distance{ 8.0 + 2.0 * static_cast<double>(i) };
					const double ahead{ std::sqrt(std::max(distance * distance - eyeHeight * eyeHeight, 0.0)) };
					const auto row{ pixel_of(glm::vec3{ 0.0f, static_cast<float>(-eyeHeight), static_cast<float>(-ahead) }).y };
					if (row < 0 || row >= static_cast<int>(s_size) || distance <= eyeHeight)
					{
						brightness[which][i] = -1.0;
						continue;
					}
					double sum{};
					for (std::uint32_t x{ 16 }; x < 112; ++x)
					{
						const auto c{ image.at(static_cast<int>(x), row) };
						sum += 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2];
					}
					if (brightness[which][i] >= 0.0) brightness[which][i] += sum / (96.0 * static_cast<double>(places.size()));
				}
			}
		}
		return brightness;
	} };

	struct View
	{
		double eyeHeight;
		float pitch;
		glm::vec3 sun;
	};
	const std::array<View, 8> views{ View{ 3.6, -0.12f, { 0.3f, 0.8f, 0.45f } }, View{ 1.8, -0.06f, { 0.3f, 0.8f, 0.45f } },
		View{ 8.0, -0.25f, { 0.3f, 0.8f, 0.45f } }, View{ 3.6, -0.12f, { 0.5f, 0.3f, -0.6f } },
		View{ 3.6, -0.12f, { -0.4f, 0.3f, 0.7f } }, View{ 3.6, -0.12f, { 0.9f, 0.35f, 0.0f } },
		View{ 20.0, -0.7f, { 0.3f, 0.8f, 0.45f } }, View{ 20.0, -0.7f, { 0.5f, 0.3f, -0.6f } } };
	const auto describe{ [](const std::vector<double>& brightness)
	{
		std::string profile{};
		for (std::size_t i{}; i < brightness.size(); ++i)
			if (brightness[i] >= 0.0) profile += std::to_string(8 + 2 * static_cast<int>(i)) + ":" + std::to_string(static_cast<int>(brightness[i] + 0.5)) + " ";
		return profile;
	} };
	for (const auto& view : views)
	{
		const auto [brightness, reference]{ profiles_of(view.eyeHeight, view.pitch, view.sun) };

		// Out to 46 blocks (short of where the approximation itself starts fading, at 56, which rows near the horizon
		// span), over 6 blocks at a time (rows of the image are noisy), the two may differ by only a little.
		double worst{};
		for (std::size_t i{ 1 }; i + 1 < brightness.size() && 8 + 2 * (i + 1) <= 46; ++i)
		{
			if (brightness[i - 1] < 0.0 || brightness[i] < 0.0 || brightness[i + 1] < 0.0) continue;
			const double a{ (brightness[i - 1] + brightness[i] + brightness[i + 1]) / 3.0 };
			const double b{ (reference[i - 1] + reference[i] + reference[i + 1]) / 3.0 };
			worst = std::max(worst, std::abs(a - b));
		}
		EXPECT_LT(worst, 5.0) << "eye " << view.eyeHeight << ", sun " << view.sun.x << " " << view.sun.y << " " << view.sun.z
			<< ": the relief's hand-off strays from the marched relief\n  hand-off:  " << describe(brightness)
			<< "\n  reference: " << describe(reference);
	}
}

TEST_F(SceneRendererTest, RainSplashesRenderIn3DAboveSurface)
{
	// With precipitation cover set over a dark flat floor in heavy rain (snowMix=0), 3D rain splashes must draw
	// visibly above the surface and disappear when snowMix=1.
	constexpr std::uint32_t texSize{ 16 };
	constexpr std::size_t layerBytes{ texSize * texSize * 4 };
	std::vector<std::uint8_t> colours(layerBytes), details(layerBytes);
	for (std::size_t i{}; i < texSize * texSize; ++i)
	{
		colours[i * 4 + 0] = 20; colours[i * 4 + 1] = 22; colours[i * 4 + 2] = 24; colours[i * 4 + 3] = 255;
		details[i * 4 + 0] = 128; details[i * 4 + 1] = 128; details[i * 4 + 2] = 230; details[i * 4 + 3] = 0;
	}
	m_voxels.set_textures(texSize, texSize, 1, colours, details);
	std::array<ax::VoxelMaterial, 1> mats{};
	m_voxels.set_materials(mats);

	auto chunk{ std::make_shared<ax::voxel::VoxelChunk>() };
	for (int z{ 8 }; z <= 24; ++z)
		for (int x{ 8 }; x <= 24; ++x)
			chunk->set(x, 16, z, 1);

	std::array<ax::voxel::BlockAppearance, 2> appearance{};
	appearance[1] = { .layers = { 0, 0, 0, 0, 0, 0 }, .visible = true, .opaque = true };
	ax::voxel::PaddedBlocks padded{};
	std::array<const ax::voxel::VoxelChunk*, 27> neighbours{};
	neighbours[13] = chunk.get();
	ax::voxel::gather_padded(neighbours, padded);
	ax::voxel::VoxelMesh voxelMesh{};
	ax::voxel::mesh_chunk(padded, appearance, voxelMesh);
	const auto mesh{ m_voxels.upload(voxelMesh) };
	ASSERT_NE(mesh, ax::invalid_voxel_mesh);

	ax::PrecipitationCover cover{};
	cover.origin = { -48, -48 };
	cover.tops.assign(std::size_t{ ax::PrecipitationCover::texels } * ax::PrecipitationCover::texels, 17.0f);
	m_scene.set_precipitation_cover(cover);

	auto& env{ m_scene.environment() };
	env.temporalAntiAliasing = false;
	env.tonemap.autoExposure = false;
	env.tonemap.bloom = false;
	env.clouds = false;
	env.lightShafts = 0.0f;
	env.reflections = false;
	env.ambient = { 0.8f, 0.85f, 0.9f };
	env.sunDirection = glm::normalize(glm::vec3{ -0.4f, 0.8f, -0.4f });
	env.sunColour = { 2.0f, 2.0f, 2.0f };
	env.precipitation = 1.0f;
	env.precipitationSnow = 0.0f;
	env.precipitationInnerRadius = 0.5f;

	// Look down across the wet floor at a low angle so 3D splashes sit in front of the dark ground.
	const glm::dvec3 target{ 16.0, 17.1, 13.0 };
	const glm::dvec3 eye{ 16.0, 18.2, 20.0 };
	const glm::dvec3 dir{ glm::normalize(target - eye) };
	m_scene.camera().position = eye;
	m_scene.camera().yaw = static_cast<float>(std::atan2(-dir.x, -dir.z));
	m_scene.camera().pitch = static_cast<float>(std::asin(dir.y));

	m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
	const Image rainImage{ render(1.5) };

	env.precipitation = 0.0f;
	m_voxels.draw(mesh, glm::dmat4{ 1.0 }, glm::vec3{ 0.0f }, glm::vec3{ 32.0f });
	const Image dryImage{ render(1.5) };

	int brighterPixels{};
	for (std::uint32_t y{ 40 }; y < s_size; ++y)
		for (std::uint32_t x{}; x < s_size; ++x)
		{
			const auto rp{ rainImage.at(x, y) };
			const auto dp{ dryImage.at(x, y) };
			if (static_cast<int>(rp[2]) > static_cast<int>(dp[2]) + 10) ++brighterPixels;
		}
	EXPECT_GT(brighterPixels, 20) << "3D rain splashes/precipitation did not brighten pixels over the dark floor";
}
