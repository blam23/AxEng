#include <gtest/gtest.h>
#include <dawn/native/DawnNative.h>
#include "axeng/core/windows_include.h"

#include "axeng/core/microvoxel/microvoxel_renderer.h"

#include <glm/gtc/matrix_transform.hpp>

#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace ax::microvoxel;

namespace
{
	constexpr std::uint32_t s_size{ 128 };
	constexpr MaterialId s_grey{ 1 }, s_red{ 2 };

	struct Colour
	{
		int r{}, g{}, b{};
		int sum() const { return r + g + b; }
	};
}

// Looks straight down on a 64x64 floor whose top is at height 8: the picture is about 48 voxels across, x to the right.
class MicrovoxelRendererTest : public testing::Test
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

		wgpu::RequestAdapterOptions options{};
		options.backendType = wgpu::BackendType::D3D12;
		wgpu::Adapter adapter{};
		s_instance.WaitAny(s_instance.RequestAdapter(&options, wgpu::CallbackMode::WaitAnyOnly,
			[&adapter](wgpu::RequestAdapterStatus status, wgpu::Adapter result, wgpu::StringView)
			{
				if (status == wgpu::RequestAdapterStatus::Success) adapter = std::move(result);
			}), UINT64_MAX);
		if (!adapter) return;
		wgpu::Limits limits{};
		adapter.GetLimits(&limits);
		if (limits.maxStorageBuffersPerShaderStage < 12) return;
		wgpu::DeviceDescriptor deviceDesc{};
		deviceDesc.requiredLimits = &limits;
		deviceDesc.SetUncapturedErrorCallback(
			[](const wgpu::Device&, wgpu::ErrorType, wgpu::StringView message) { s_errors.append(message.data, message.length); });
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
		if (!s_device) GTEST_SKIP() << "No suitable D3D12 device";
		s_errors.clear();
		renderer = std::make_unique<Renderer>();
		ASSERT_TRUE(renderer->init(s_device, s_device.GetQueue(), 14));
		renderer->set_material(s_grey, { .colour = glm::vec3{ 0.5f }, .variation = 0.0f });
		renderer->set_material(s_red, { .colour = { 0.8f, 0.02f, 0.02f }, .variation = 0.0f });
		volume.fill({ 0, 0, 0 }, { 64, 8, 64 }, s_grey);
		renderer->set_volume(&volume);
		// Not quite straight down: that has no sideways direction.
		renderer->view() = { .position = { 32.0f, 128.0f, 32.0f }, .forward = { 0.0f, -1.0f, -0.0001f }, .verticalFov = 0.4f };
		auto& settings{ renderer->settings() };
		settings.sunDirection = { 1.0f, 1.0f, 0.0f };
		settings.sunColour = glm::vec3{ 1.0f };
		settings.skyTop = settings.skyHorizon = glm::vec3{ 0.05f };
		settings.background = {};
		settings.fogDensity = 0.0f;
		settings.bloom = 0.0f;
		settings.temporalAntiAliasing = false;
	}

	void TearDown() override { EXPECT_EQ(s_errors, ""); }

	void render(int frames = 24)
	{
		wgpu::TextureDescriptor textureDesc{};
		textureDesc.size = { s_size, s_size, 1 };
		textureDesc.format = wgpu::TextureFormat::RGBA8Unorm;
		textureDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
		const auto texture{ s_device.CreateTexture(&textureDesc) };
		wgpu::BufferDescriptor bufferDesc{};
		bufferDesc.size = s_size * s_size * 4;
		bufferDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
		const auto readback{ s_device.CreateBuffer(&bufferDesc) };
		for (int i{}; i < frames; ++i)
		{
			auto encoder{ s_device.CreateCommandEncoder() };
			renderer->encode(encoder, { .view = texture.CreateView(), .format = textureDesc.format, .sampleCount = 1, .width = s_size, .height = s_size });
			if (i == frames - 1)
			{
				wgpu::TexelCopyTextureInfo from{};
				from.texture = texture;
				wgpu::TexelCopyBufferInfo to{};
				to.buffer = readback;
				to.layout.bytesPerRow = s_size * 4;
				to.layout.rowsPerImage = s_size;
				encoder.CopyTextureToBuffer(&from, &to, &textureDesc.size);
			}
			const auto commands{ encoder.Finish() };
			s_device.GetQueue().Submit(1, &commands);
		}
		s_instance.WaitAny(readback.MapAsync(wgpu::MapMode::Read, 0, bufferDesc.size, wgpu::CallbackMode::WaitAnyOnly,
			[](wgpu::MapAsyncStatus, wgpu::StringView) {}), UINT64_MAX);
		pixels.resize(bufferDesc.size);
		const auto* mapped{ readback.GetConstMappedRange(0, bufferDesc.size) };
		ASSERT_NE(mapped, nullptr);
		std::memcpy(pixels.data(), mapped, pixels.size());
	}

	// The colour over a place on the floor.
	Colour at(float x, float z) const
	{
		const float half{ 120.0f * std::tan(0.2f) };
		const auto px{ static_cast<std::size_t>((x - 32.0f) / half * 64.0f + 64.0f) }, py{ static_cast<std::size_t>((z - 32.0f) / half * 64.0f + 64.0f) };
		const auto* p{ &pixels[(py * s_size + px) * 4] };
		return { p[0], p[1], p[2] };
	}

	static inline wgpu::Instance s_instance{};
	static inline wgpu::Device s_device{};
	static inline std::string s_errors{};
	std::unique_ptr<Renderer> renderer{};
	BrickVolume volume{ { 8, 8, 8 } };
	std::vector<std::uint8_t> pixels{};
};

TEST_F(MicrovoxelRendererTest, WallsCastTheSunsShadow)
{
	volume.fill({ 36, 8, 0 }, { 38, 18, 64 }, s_grey);
	render();
	// The sun is to the right at 45 degrees, so the ten voxels left of the wall are dark.
	EXPECT_GT(at(20.0f, 32.0f).sum(), at(31.0f, 32.0f).sum() * 2);
	EXPECT_GT(at(48.0f, 32.0f).sum(), at(31.0f, 32.0f).sum() * 2);
}

TEST_F(MicrovoxelRendererTest, EditsShowAtOnce)
{
	render();
	const auto before{ at(32.0f, 32.0f) };
	EXPECT_NEAR(before.r, before.g, 6);
	volume.fill({ 28, 7, 28 }, { 36, 8, 36 }, s_red);
	render(1);
	EXPECT_GT(at(32.0f, 32.0f).r, at(32.0f, 32.0f).g * 2);
	EXPECT_NEAR(at(20.0f, 20.0f).r, before.r, 12);
}

TEST_F(MicrovoxelRendererTest, GrowingPastTheFirstBuffersKeepsEverything)
{
	render(1);
	// Every other voxel, so each brick needs storage of its own.
	for (int y{ 40 }; y < 64; ++y) for (int z{}; z < 64; ++z) for (int x{}; x < 24; ++x)
		if ((x + y + z) % 2 == 0) volume.set({ x, y, z }, s_red);
	volume.fill({ 36, 7, 28 }, { 44, 8, 36 }, s_red);
	render(2);
	EXPECT_GT(at(40.0f, 32.0f).r, at(40.0f, 32.0f).g * 2);
	EXPECT_GT(at(14.0f, 32.0f).r, at(14.0f, 32.0f).g * 2);
}

TEST_F(MicrovoxelRendererTest, PartsAreDrawnTurnedAndHiddenByTheVolume)
{
	PartModel model{ .size = { 8, 2, 2 }, .voxels = std::vector<MaterialId>(32, s_red) };
	const auto bar{ renderer->add_model(model) };
	// Turned a quarter, so it lies along z; the second is under the floor.
	auto turned{ glm::translate(glm::mat4{ 1.0f }, { 32.0f, 12.0f, 32.0f }) };
	turned = glm::translate(glm::rotate(turned, glm::radians(90.0f), { 0.0f, 1.0f, 0.0f }), { -4.0f, -1.0f, -1.0f });
	renderer->parts().push_back({ .transform = glm::mat4x3{ turned }, .model = bar });
	renderer->parts().push_back({ .transform = glm::mat4x3{ glm::translate(glm::mat4{ 1.0f }, { 44.0f, 2.0f, 31.0f }) }, .model = bar });
	render();
	const auto red{ [this](float x, float z) { return at(x, z).r > at(x, z).g * 2; } };
	EXPECT_TRUE(red(32.0f, 35.0f));
	EXPECT_TRUE(red(32.0f, 29.0f));
	EXPECT_FALSE(red(35.5f, 32.0f));
	EXPECT_FALSE(red(48.0f, 32.0f));
}

TEST_F(MicrovoxelRendererTest, PartsCastShadowsUnlessToldNotTo)
{
	const auto block{ renderer->add_model({ .size = { 8, 8, 8 }, .voxels = std::vector<MaterialId>(512, s_grey) }) };
	renderer->parts().push_back({ .transform = glm::mat4x3{ glm::translate(glm::mat4{ 1.0f }, { 36.0f, 18.0f, 28.0f }) }, .model = block });
	render();
	const auto shaded{ at(26.0f, 32.0f) };
	EXPECT_LT(shaded.sum() * 2, at(26.0f, 14.0f).sum());
	renderer->parts().front().castsShadow = false;
	render(60);
	EXPECT_GT(at(26.0f, 32.0f).sum(), shaded.sum() * 3 / 2);
}

TEST_F(MicrovoxelRendererTest, LightsColourWhatTheyReachAndWallsStopThem)
{
	renderer->settings().sunColour = {};
	volume.fill({ 36, 8, 0 }, { 38, 40, 64 }, s_grey);
	renderer->lights().push_back({ .position = { 28.0f, 16.0f, 32.0f }, .reach = 60.0f, .colour = { 0.3f, 0.015f, 0.015f } });	// dim: the tone map bleaches bright light
	render(60);
	EXPECT_GT(at(26.0f, 32.0f).r, at(26.0f, 32.0f).g * 2);
	EXPECT_GT(at(26.0f, 32.0f).r, at(46.0f, 32.0f).r * 3);
	// Put out, its light goes the same frame but for what still bounces.
	const auto lit{ at(26.0f, 32.0f).r };
	renderer->lights().clear();
	render(1);
	EXPECT_LT(at(26.0f, 32.0f).r, lit * 2 / 3);
}

TEST_F(MicrovoxelRendererTest, CuttingAwayShowsWhatARoofHides)
{
	volume.fill({ 28, 7, 28 }, { 36, 8, 36 }, s_red);
	volume.fill({ 0, 40, 0 }, { 64, 42, 64 }, s_grey);
	renderer->settings().skyTop = renderer->settings().skyHorizon = glm::vec3{ 0.5f };
	render();
	EXPECT_LT(at(32.0f, 32.0f).r, at(32.0f, 32.0f).g * 2);
	renderer->settings().cutCentre = { 32.0f, 9.0f, 32.0f };
	renderer->settings().cutRadius = 10.0f;
	render();
	EXPECT_GT(at(32.0f, 32.0f).r, at(32.0f, 32.0f).g * 2);
}

TEST_F(MicrovoxelRendererTest, StaysCleanWithEveryEffectAcrossResizes)
{
	auto& settings{ renderer->settings() };
	settings.temporalAntiAliasing = true;
	settings.bloom = 0.1f;
	settings.fogDensity = 0.05f;
	for (std::uint32_t i{}; i < 5; ++i)
	{
		settings.debugView = static_cast<DebugView>(i);
		render(2);
	}
	settings.debugView = DebugView::None;
	render(20);
	EXPECT_GT(at(32.0f, 32.0f).sum(), 90);
}
