#include <gtest/gtest.h>
#include <dawn/native/DawnNative.h>
#include "axeng/core/windows_include.h"

#include "axeng/core/render3d/scene_renderer.h"
#include "axeng/core/render3d/voxel_renderer.h"

#include <glm/gtc/matrix_transform.hpp>

#include <array>
#include <cstring>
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

	Image render(wgpu::TextureFormat format = wgpu::TextureFormat::RGBA8Unorm)
	{
		wgpu::TextureDescriptor desc{};
		desc.size = { s_size, s_size };
		desc.format = format;
		desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
		const auto target{ s_device.CreateTexture(&desc) };
		auto encoder{ s_device.CreateCommandEncoder() };
		m_scene.encode(encoder, target.CreateView(), format, 1, s_size, s_size, 0.0);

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
