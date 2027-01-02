#include <gtest/gtest.h>
#include <dawn/native/DawnNative.h>
#include "axeng/core/windows_include.h"

#include "axeng/core/microvoxel/microvoxel_renderer.h"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <cmath>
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
		if (limits.maxStorageBuffersPerShaderStage < 14) return;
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

TEST_F(MicrovoxelRendererTest, APartMayBeScaledAlongItsOwnAxes)
{
	PartModel model{ .size = { 8, 2, 2 }, .voxels = std::vector<MaterialId>(32, s_red) };
	const auto bar{ renderer->add_model(model) };
	// Twice as long and as wide, then turned a quarter: along z, sixteen long and four across.
	auto placed{ glm::rotate(glm::translate(glm::mat4{ 1.0f }, { 32.0f, 12.0f, 32.0f }), glm::radians(90.0f), { 0.0f, 1.0f, 0.0f }) };
	placed = glm::translate(glm::scale(placed, { 2.0f, 1.0f, 2.0f }), { -4.0f, -1.0f, -1.0f });
	renderer->parts().push_back({ .transform = glm::mat4x3{ placed }, .model = bar });
	render();
	const auto red{ [this](float x, float z) { return at(x, z).r > at(x, z).g * 2; } };
	EXPECT_TRUE(red(32.0f, 38.0f));
	EXPECT_TRUE(red(32.0f, 26.0f));
	EXPECT_TRUE(red(33.0f, 32.0f));
	EXPECT_FALSE(red(36.0f, 32.0f));
	EXPECT_FALSE(red(32.0f, 42.0f));
}

TEST_F(MicrovoxelRendererTest, GlossAndMetalMakeAPartShine)
{
	constexpr MaterialId s_plate{ 3 };
	renderer->set_material(s_plate, { .colour = glm::vec3{ 0.2f }, .variation = 0.0f });
	const PartModel model{ .size = glm::ivec3{ 8 }, .voxels = std::vector<MaterialId>(512, s_plate) };
	const auto cube{ renderer->add_model(model) };
	renderer->parts().push_back({ .transform = glm::mat4x3{ glm::translate(glm::mat4{ 1.0f }, { 28.0f, 8.0f, 28.0f }) }, .model = cube });
	// A lamp right over it, between it and the eye, so that a mirror looking down catches it.
	renderer->lights().push_back({ .position = { 32.0f, 40.0f, 32.0f }, .reach = 80.0f, .colour = glm::vec3{ 3.0f } });
	render();
	const auto dull{ at(32.0f, 32.0f) };
	renderer->set_material(s_plate, { .colour = glm::vec3{ 0.2f }, .variation = 0.0f, .gloss = 1.0f, .metal = 1.0f });
	render();
	EXPECT_GT(at(32.0f, 32.0f).sum(), dull.sum() + 30);
}

TEST_F(MicrovoxelRendererTest, ARemovedModelsPlaceIsUsedAgain)
{
	const auto cube{ [](MaterialId material, int side) { return PartModel{ .size = glm::ivec3{ side }, .voxels = std::vector<MaterialId>(static_cast<std::size_t>(side) * side * side, material) }; } };
	const auto kept{ renderer->add_model(cube(s_red, 6)) }, gone{ renderer->add_model(cube(s_grey, 6)) };
	const auto last{ renderer->add_model(cube(s_red, 7)) };
	const auto place{ [&](std::uint32_t model, float x) { renderer->parts().push_back({ .transform = glm::mat4x3{ glm::translate(glm::mat4{ 1.0f }, { x, 10.0f, 29.0f }) }, .model = model }); } };
	place(kept, 14.0f);
	place(last, 42.0f);
	render(2);
	const auto red{ [this](float x) { return at(x, 32.0f).r > at(x, 32.0f).g * 2; } };
	EXPECT_TRUE(red(17.0f));
	EXPECT_TRUE(red(45.0f));
	renderer->remove_model(gone);
	renderer->remove_model(gone);
	EXPECT_EQ(renderer->model_count(), 2u);
	// Two small ones share the gap it left; a large one makes the buffer grow.
	EXPECT_EQ(renderer->add_model(cube(s_red, 4)), gone);
	place(gone, 30.0f);
	const auto large{ renderer->add_model(cube(s_grey, 64)) };
	EXPECT_NE(large, gone);
	render(2);
	EXPECT_TRUE(red(17.0f));
	EXPECT_TRUE(red(32.0f));
	EXPECT_TRUE(red(45.0f));
	EXPECT_FALSE(red(24.0f));
}

TEST_F(MicrovoxelRendererTest, ParticlesFallRestOnTheVolumeAndGo)
{
	const auto reds{ [this]
	{
		int count{};
		for (std::size_t i{}; i < pixels.size(); i += 4) count += pixels[i] > pixels[i + 1] * 2 && pixels[i] > 30;
		return count;
	} };
	render(1);
	EXPECT_EQ(reds(), 0);
	std::vector<Particle> thrown;
	for (int i{}; i < 40; ++i) thrown.push_back({ .position = { 12.5f + static_cast<float>(i), 20.5f, 32.5f }, .life = 1.0f, .side = 2.0f, .material = s_red });
	renderer->add_particles(thrown);
	render(1);
	EXPECT_EQ(renderer->stats().particles, 40u);
	EXPECT_GT(reds(), 60);
	// Half a second on they lie on the floor, where they were dropped.
	render(29);
	EXPECT_GT(at(32.0f, 32.5f).r, at(32.0f, 32.5f).g * 2);
	render(40);
	EXPECT_EQ(reds(), 0) << "their time is up";
	EXPECT_EQ(renderer->stats().particles, 0u);
}

TEST_F(MicrovoxelRendererTest, MoreParticlesThanFitReplaceTheOldest)
{
	const std::vector<Particle> many(Renderer::max_particles / 2 + 100, { .position = { 32.0f, 30.0f, 32.0f }, .life = 3.0f, .material = s_red });
	for (int i{}; i < 5; ++i)
	{
		renderer->add_particles(many);
		render(1);
	}
	EXPECT_EQ(renderer->stats().particles, Renderer::max_particles);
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

TEST_F(MicrovoxelRendererTest, AnOpeningTakesOutOnlyItsBox)
{
	volume.fill({ 8, 7, 8 }, { 56, 8, 56 }, s_red);
	volume.fill({ 0, 40, 0 }, { 64, 42, 64 }, s_grey);
	renderer->settings().debugView = DebugView::Colour;
	const auto red{ [this](float x) { return at(x, 32.0f).r > at(x, 32.0f).g * 2; } };
	render(2);
	EXPECT_FALSE(red(24.0f));
	EXPECT_FALSE(red(42.0f));
	// By itself, with no cut anywhere.
	renderer->settings().openings[0] = { { 0.0f, 30.0f, 0.0f }, { 32.0f, 64.0f, 64.0f } };
	render(2);
	EXPECT_TRUE(red(24.0f));
	EXPECT_FALSE(red(42.0f));
	renderer->settings().openings[1] = { { 32.0f, 30.0f, 0.0f }, { 64.0f, 64.0f, 64.0f } };
	render(2);
	EXPECT_TRUE(red(42.0f));
	// One that does not reach the roof takes nothing from it.
	renderer->settings().openings = {};
	renderer->settings().openings[0] = { { 0.0f, 10.0f, 0.0f }, { 64.0f, 39.0f, 64.0f } };
	render(2);
	EXPECT_FALSE(red(24.0f));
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

TEST_F(MicrovoxelRendererTest, ASmallerPictureIsScaledUpInPlace)
{
	volume.fill({ 0, 7, 0 }, { 32, 8, 64 }, s_red);
	auto& settings{ renderer->settings() };
	settings.debugView = DebugView::Colour;
	const auto red{ [this](float x) { return at(x, 32.0f).r > at(x, 32.0f).g * 2; } };
	for (const float scale : { 1.0f, 0.75f, 0.5f, 0.1f })
	{
		settings.renderScale = scale;
		render(2);
		EXPECT_TRUE(red(12.0f)) << scale;
		EXPECT_TRUE(red(30.5f)) << scale;
		EXPECT_FALSE(red(33.5f)) << scale;
		EXPECT_FALSE(red(52.0f)) << scale;
	}
	// With everything that has a size of its own.
	settings.debugView = DebugView::None;
	settings.temporalAntiAliasing = true;
	settings.bloom = 0.1f;
	settings.fogDensity = 0.05f;
	settings.tiltShift.blur = 0.02f;
	renderer->shocks() = { { .centre = { 32.0f, 8.0f, 32.0f }, .radius = 12.0f, .width = 6.0f, .strength = 1.0f } };
	settings.renderScale = 0.6f;
	render(4);
	EXPECT_GT(at(48.0f, 32.0f).sum(), 60);
}

TEST_F(MicrovoxelRendererTest, FacesTakeTurnsToBeLit)
{
	volume.fill({ 36, 8, 0 }, { 38, 18, 64 }, s_grey);
	const auto total{ [this]
	{
		long long sum{};
		for (std::size_t i{}; i < pixels.size(); i += 4) sum += pixels[i] + pixels[i + 1] + pixels[i + 2];
		return static_cast<double>(sum);
	} };
	render(120);
	const auto usual{ total() };
	renderer = std::make_unique<Renderer>();
	SetUp();
	renderer->settings().lightInterval = 4;
	// Nothing waits for its turn the first time it is seen.
	render(1);
	EXPECT_GT(at(20.0f, 32.0f).sum(), at(31.0f, 32.0f).sum() * 2);
	EXPECT_NEAR(total() / usual, 1.0, 0.1);
	render(240);
	EXPECT_NEAR(total() / usual, 1.0, 0.03);
	// The sun goes out: by the next frame only some have noticed, and after a turn each they all are on their way.
	renderer->settings().sunColour = {};
	render(1);
	const auto some{ total() };
	EXPECT_LT(some, usual * 0.95);
	render(3);
	EXPECT_LT(total(), some * 0.8);
}

TEST_F(MicrovoxelRendererTest, FogTakesAsManyStepsAsItIsGiven)
{
	// Grey fog over a red floor shows in the green.
	volume.fill({ 0, 7, 0 }, { 64, 8, 64 }, s_red);
	auto& settings{ renderer->settings() };
	settings.skyTop = settings.skyHorizon = glm::vec3{ 0.6f };
	render(4);
	const auto clear{ at(32.0f, 32.0f).g };
	settings.fogDensity = 1.0f;
	settings.fogSteps = 0;
	render(1);
	EXPECT_NEAR(at(32.0f, 32.0f).g, clear, 4);
	settings.fogSteps = 6;
	render(1);
	const auto full{ at(32.0f, 32.0f).g };
	EXPECT_GT(full, clear + 30);
	settings.fogSteps = 3;
	render(1);
	EXPECT_NEAR(at(32.0f, 32.0f).g, full, 15);
}
TEST_F(MicrovoxelRendererTest, FogDoesNotShinePastTheEdge)
{
	auto& settings{ renderer->settings() };
	settings.skyTop = settings.skyHorizon = glm::vec3{ 0.6f };
	settings.fogDensity = 0.08f;
	// The volume's corner is in the middle of the picture, so three quarters of it look at nothing.
	renderer->view().position = { 0.0f, 128.0f, 0.0f };
	render(4);
	const auto pixel{ [this](std::size_t x, std::size_t y) { const auto* p{ &pixels[(y * s_size + x) * 4] }; return p[0] + p[1] + p[2]; } };
	EXPECT_GT(pixel(96, 96), 60);
	EXPECT_LT(pixel(20, 20), 12);
	EXPECT_LT(pixel(20, 96), 12);
}

TEST_F(MicrovoxelRendererTest, MarksShowInTheDarkAndFillUp)
{
	auto& settings{ renderer->settings() };
	settings.sunColour = settings.skyTop = settings.skyHorizon = glm::vec3{ 0.0f };
	renderer->marks().push_back({ .centre = { 24.0f, 8.0f, 32.0f }, .radius = 10.0f, .colour = { 0.9f, 0.05f, 0.05f } });
	render(2);
	const auto empty{ at(24.0f, 34.0f) }, edge{ at(33.2f, 32.0f) };
	EXPECT_GT(empty.r, 40);
	EXPECT_GT(edge.r, empty.r + 40) << "the edge should be the clearest part";
	EXPECT_LT(at(40.0f, 32.0f).sum(), 6);
	renderer->marks().front().fill = 0.6f;
	render(2);
	EXPECT_GT(at(24.0f, 34.0f).r, empty.r + 30);
	EXPECT_NEAR(at(31.0f, 32.0f).r, empty.r, 30) << "between the fill and the edge";

	// Brightening the scene must not change them.
	settings.exposure = 4.0f;
	render(2);
	EXPECT_NEAR(at(33.2f, 32.0f).r, edge.r, 12);
	renderer->marks().clear();
	render(2);
	EXPECT_LT(at(24.0f, 34.0f).sum(), 6);
}

TEST_F(MicrovoxelRendererTest, TheLastMarkShowsOverAnyNumberOfGlows)
{
	const Mark glow{ .centre = { 32.0f, 8.0f, 32.0f }, .radius = 24.0f, .colour = { 0.9f, 0.9f, 0.8f }, .pattern = Mark::Pattern::Glow };
	const Mark last{ .centre = { 32.0f, 8.0f, 32.0f }, .radius = 12.0f, .fill = 1.0f, .colour = { 0.9f, 0.03f, 0.03f }, .opacity = 0.8f };
	// As many as a square takes with the mark itself, then far more.
	for (const std::size_t glows : { std::size_t{ 22 }, std::size_t{ 60 }, std::size_t{ Renderer::max_marks + 40 } })
	{
		SCOPED_TRACE(glows);
		renderer->marks().assign(glows, glow);
		renderer->marks().push_back(last);
		render(4);
		EXPECT_GT(at(36.0f, 32.0f).r, at(36.0f, 32.0f).g + 50) << "filled";
		EXPECT_GT(at(43.4f, 32.0f).r, at(43.4f, 32.0f).g * 2) << "its edge";
	}
}

TEST_F(MicrovoxelRendererTest, MarksKeepTheirShapes)
{
	renderer->settings().sunColour = renderer->settings().skyTop = renderer->settings().skyHorizon = glm::vec3{ 0.0f };
	const auto lit{ [this](float x, float z) { return at(x, z).g > 30; } };
	const Mark base{ .centre = { 32.0f, 8.0f, 32.0f }, .colour = { 0.05f, 0.9f, 0.05f } };
	auto mark{ base };
	mark.shape = Mark::Shape::Ring;
	mark.radius = 20.0f;
	mark.width = 10.0f;
	renderer->marks() = { mark };
	render(2);
	EXPECT_FALSE(lit(32.0f, 32.0f));
	EXPECT_TRUE(lit(47.0f, 32.0f));
	EXPECT_FALSE(lit(54.0f, 32.0f));

	mark = base;
	mark.shape = Mark::Shape::Cone;
	mark.radius = 18.0f;
	mark.way = { 1.0f, 0.0f };
	mark.width = 1.4f;
	renderer->marks() = { mark };
	render(2);
	EXPECT_TRUE(lit(44.0f, 32.0f));
	EXPECT_FALSE(lit(20.0f, 32.0f));
	EXPECT_FALSE(lit(34.0f, 44.0f));

	mark = base;
	mark.shape = Mark::Shape::Line;
	mark.radius = 18.0f;
	mark.way = { 0.0f, 1.0f };
	mark.width = 8.0f;
	renderer->marks() = { mark };
	render(2);
	EXPECT_TRUE(lit(32.0f, 44.0f));
	EXPECT_FALSE(lit(32.0f, 26.0f));
	EXPECT_FALSE(lit(40.0f, 44.0f));

	mark = base;
	mark.pattern = Mark::Pattern::Outline;
	mark.radius = 18.0f;
	mark.fill = 0.9f;
	renderer->marks() = { mark };
	render(2);
	EXPECT_FALSE(lit(32.0f, 32.0f)) << "an outline has nothing in it, however full";
	EXPECT_FALSE(lit(43.0f, 32.0f));
	EXPECT_TRUE(lit(49.0f, 32.0f));
}

TEST_F(MicrovoxelRendererTest, GroupsHaveALineRoundThemAsAWhole)
{
	const auto cube{ renderer->add_model({ .size = glm::ivec3{ 8 }, .voxels = std::vector<MaterialId>(512, s_grey) }) };
	renderer->settings().styles[1] = { .outline = { 0.95f, 0.05f, 0.05f }, .strength = 1.0f };
	const auto place{ [&](float x, std::uint32_t group) { renderer->parts().push_back({ .transform = glm::mat4x3{ glm::translate(glm::mat4{ 1.0f }, { x, 10.0f, 28.0f }) }, .model = cube, .group = group, .style = static_cast<std::uint8_t>(group ? 1 : 0) }); } };
	place(24.0f, 5);
	place(32.0f, 5);
	render(2);
	const auto reddest{ [this](float from, float to)
	{
		int most{};
		for (float x{ from }; x <= to; x += 0.3f) most = std::max(most, at(x, 32.0f).r - at(x, 32.0f).g);
		return most;
	} };
	EXPECT_GT(reddest(21.0f, 24.5f), 80) << "the outside edge";
	EXPECT_GT(reddest(39.5f, 43.0f), 80);
	EXPECT_LT(reddest(29.0f, 35.0f), 20) << "none between two parts of one group";
}

TEST_F(MicrovoxelRendererTest, FillLightShowsAFigureInTheDark)
{
	auto& settings{ renderer->settings() };
	settings.sunColour = settings.skyTop = settings.skyHorizon = glm::vec3{ 0.0f };
	settings.styles[2] = { .fill = 0.5f };
	const auto cube{ renderer->add_model({ .size = glm::ivec3{ 8 }, .voxels = std::vector<MaterialId>(512, s_red) }) };
	renderer->parts().push_back({ .transform = glm::mat4x3{ glm::translate(glm::mat4{ 1.0f }, { 28.0f, 10.0f, 28.0f }) }, .model = cube, .group = 1, .style = 2 });
	render(2);
	EXPECT_GT(at(32.0f, 32.0f).r, 60);
	EXPECT_LT(at(16.0f, 32.0f).sum(), 6);
}

TEST_F(MicrovoxelRendererTest, ShiningFloorsMirrorWhatStandsOnThem)
{
	// Seen from an angle, a red wall shows in the floor before it.
	volume.fill({ 0, 8, 40 }, { 64, 30, 44 }, s_red);
	renderer->view() = { .position = { 32.0f, 60.0f, -40.0f }, .forward = glm::normalize(glm::vec3{ 0.0f, -0.7f, 1.0f }), .verticalFov = 0.5f };
	const auto redness{ [this]
	{
		// The picture's middle column, over the floor before the wall.
		int most{};
		for (std::size_t y{ 40 }; y < 100; ++y)
		{
			const auto* p{ &pixels[(y * s_size + s_size / 2) * 4] };
			if (p[1] > 25) most = std::max(most, p[0] - p[1]);
		}
		return most;
	} };
	render();
	const int plain{ redness() };
	renderer->set_material(s_grey, { .colour = glm::vec3{ 0.5f }, .variation = 0.0f, .gloss = 0.9f });
	render();
	EXPECT_GE(redness(), plain + 8);
}

TEST_F(MicrovoxelRendererTest, LampsBounceOffWhatIsOutOfThePicture)
{
	// A red wall past the edge of the picture, lit by a lamp the floor in view cannot see over the low wall between them.
	auto& settings{ renderer->settings() };
	settings.sunColour = {};
	settings.skyTop = settings.skyHorizon = glm::vec3{ 0.002f };
	settings.exposure = 6.0f;
	volume.fill({ 58, 8, 0 }, { 62, 40, 64 }, s_red);
	volume.fill({ 50, 8, 0 }, { 52, 22, 64 }, s_grey);
	const auto redness{ [this] { render(90); const auto seen{ at(40.0f, 32.0f) }; return seen.r - (seen.g + seen.b) / 2; } };
	const int dark{ redness() };
	renderer->lights() = { { .position = { 55.0f, 16.0f, 32.0f }, .reach = 120.0f, .colour = glm::vec3{ 6.0f }, .radius = 1.0f } };
	EXPECT_GT(redness(), dark + 3);
}

TEST_F(MicrovoxelRendererTest, ShocksBendThePictureAndLeaveNothingBehind)
{
	for (int x{}; x < 64; x += 8) volume.fill({ x, 7, 0 }, { x + 4, 8, 64 }, s_red);
	renderer->settings().temporalAntiAliasing = true;
	render(40);
	const auto before{ pixels };
	const auto changed{ [&]
	{
		int count{};
		for (std::size_t i{}; i < pixels.size(); i += 4) count += std::abs(pixels[i] - before[i]) > 24;
		return count;
	} };
	renderer->shocks() = { { .centre = { 32.0f, 8.0f, 32.0f }, .radius = 12.0f, .width = 6.0f, .strength = 1.0f } };
	render(1);
	const int bent{ changed() };
	EXPECT_GT(bent, 300);
	renderer->shocks().clear();
	render(1);
	EXPECT_LT(changed(), bent / 6);
	// More than there is room for, and one behind the view.
	renderer->shocks().assign(20, { .centre = { 32.0f, 900.0f, 32.0f }, .radius = 5.0f });
	render(2);
}

TEST_F(MicrovoxelRendererTest, TiltShiftSoftensAllButABand)
{
	for (int x{}; x < 64; x += 4) volume.fill({ x, 7, 0 }, { x + 2, 8, 64 }, s_red);
	renderer->settings().temporalAntiAliasing = true;
	render(40);
	const auto before{ pixels };
	// How much a tenth of the picture has changed, from the top.
	const auto changed{ [&](std::size_t tenth)
	{
		const auto part{ pixels.size() / 10 };
		std::int64_t sum{};
		for (auto i{ tenth * part }; i < (tenth + 1) * part; ++i) sum += std::abs(pixels[i] - before[i]);
		return sum;
	} };
	for (const float depth : { 0.0f, 1.0f })
	{
		renderer->settings().tiltShift = { .blur = 0.04f, .middle = 0.5f, .band = 0.3f, .falloff = 0.1f, .depth = depth };
		render(1);
		EXPECT_GT(changed(1) + changed(8), 4 * (changed(4) + changed(5))) << depth;
	}
	renderer->settings().tiltShift = {};
	render(1);
	EXPECT_LT(changed(1) + changed(8), 6 * (changed(4) + changed(5)) + 2000);
}
TEST_F(MicrovoxelRendererTest, RainDarkensTheGroundAndWaterMoves)
{
	const auto total{ [this] { int sum{}; for (const auto one : pixels) sum += one; return sum; } };
	render();
	const int dry{ total() };
	renderer->settings().wetness = 1.0f;
	render();
	EXPECT_LT(total(), dry * 97 / 100);
	renderer->settings().wetness = 0.0f;
	// A light mirrored in it shifts from one moment to the next.
	renderer->set_material(s_grey, { .colour = glm::vec3{ 0.05f }, .variation = 0.0f, .gloss = 0.9f, .ripple = 1.0f });
	renderer->lights() = { { .position = { 32.0f, 60.0f, 32.0f }, .reach = 200.0f, .colour = glm::vec3{ 8.0f }, .radius = 1.0f } };
	render(60);
	const auto before{ pixels };
	render(12);
	int moved{};
	for (std::size_t i{}; i < pixels.size(); i += 4) moved += std::abs(pixels[i] - before[i]) > 12;
	EXPECT_GT(moved, 20);
}

TEST_F(MicrovoxelRendererTest, WaterIsPalerAtItsEdgesAndMirrorsClouds)
{
	const auto mean{ [this](float low, float high, int channel) { int sum{}, count{}; for (float x{ low }; x <= high; x += 1.0f) for (float z{ 24.0f }; z <= 40.0f; z += 2.0f) { const auto c{ at(x, z) }; sum += channel == 0 ? c.r : channel == 1 ? c.g : c.b; ++count; } return sum / count; } };
	auto& settings{ renderer->settings() };
	renderer->set_material(s_grey, { .colour = { 0.0f, 0.02f, 0.2f }, .variation = 0.0f, .gloss = 0.3f, .ripple = 0.5f, .shallows = { 0.0f, 0.5f, 0.2f } });
	// A bank along one side.
	volume.fill({ 0, 0, 0 }, { 18, 10, 64 }, s_red);
	render();
	EXPECT_GT(mean(20.0f, 24.0f, 1), mean(48.0f, 54.0f, 1) + 25) << "green where it is shallow";
	// Clouds and stars are seen in it, and only in what mirrors.
	const int clear{ mean(46.0f, 54.0f, 0) };
	settings.clouds = 1.0f;
	render();
	EXPECT_GT(mean(46.0f, 54.0f, 0), clear);
	renderer->set_material(s_grey, { .colour = glm::vec3{ 0.2f }, .variation = 0.0f });
	settings.clouds = 0.0f;
	render();
	const auto plain{ pixels };
	const auto count{ [&](auto&& differs) { int out{}; for (std::size_t i{}; i < pixels.size(); i += 4) out += differs(static_cast<int>(pixels[i]), static_cast<int>(plain[i])); return out; } };
	settings.stars = 1.0f;
	render();
	EXPECT_LT(count([](int now, int before) { return std::abs(now - before) > 6; }), 60) << "stars light nothing";
	// Clouds stand between it and the sun: they take light away, and never all of it.
	settings.clouds = 1.0f;
	render();
	EXPECT_GT(count([](int now, int before) { return now < before - 6; }), 60) << "their shadows are seen";
	EXPECT_LT(count([](int now, int before) { return now > before + 6; }), 60) << "nothing is brighter for them";
	EXPECT_LT(count([](int now, int before) { return before > 20 && now < before / 3; }), 60) << "nor is it dark";
}

TEST_F(MicrovoxelRendererTest, SeveralPlacesCanBeCutOpen)
{
	volume.fill({ 0, 40, 0 }, { 64, 42, 64 }, s_red);
	// Colours alone: under a red roof all the light is red.
	renderer->settings().debugView = DebugView::Colour;
	render(2);
	const auto red{ [this](float x) { return at(x, 32.0f).r > at(x, 32.0f).g * 2; } };
	EXPECT_TRUE(red(20.0f));
	renderer->settings().cutCentre = { 20.0f, 8.0f, 32.0f };
	renderer->settings().cutRadius = 5.0f;
	renderer->settings().moreCuts[0] = { 44.0f, 8.0f, 32.0f, 5.0f };
	render(2);
	EXPECT_FALSE(red(21.0f));
	EXPECT_FALSE(red(43.0f));
	EXPECT_TRUE(red(32.0f));
}

TEST_F(MicrovoxelRendererTest, TheViewMayLean)
{
	volume.fill({ 42, 7, 28 }, { 50, 8, 36 }, s_red);
	render(2);
	const auto red{ [this](std::uint32_t x, std::uint32_t y) { const auto* p{ &pixels[(y * s_size + x) * 4] }; return p[0] > p[1] * 2; } };
	constexpr std::uint32_t s_middle{ s_size / 2 }, s_out{ 35 };
	EXPECT_TRUE(red(s_middle + s_out, s_middle));
	EXPECT_FALSE(red(s_middle, s_middle - s_out));
	// What was to the right is at the top.
	renderer->view().up = { 1.0f, 0.0f, 0.0f };
	render(2);
	EXPECT_FALSE(red(s_middle + s_out, s_middle));
	EXPECT_TRUE(red(s_middle, s_middle - s_out));
}

TEST_F(MicrovoxelRendererTest, TheSkyIsOnlyShownWhereNothingIs)
{
	auto& settings{ renderer->settings() };
	settings.skyTop = { 0.0f, 0.0f, 0.6f };
	settings.skyHorizon = { 0.5f, 0.3f, 0.1f };
	settings.sunDirection = { 0.0f, 1.0f, 1.0f };
	renderer->view() = { .position = { 32.0f, 12.0f, 60.0f }, .forward = { 0.0f, 0.0f, -1.0f }, .verticalFov = 1.4f };
	const auto at_row{ [this](std::uint32_t y) { const auto* p{ &pixels[(y * s_size + s_size / 2) * 4] }; return Colour{ p[0], p[1], p[2] }; } };
	render();
	EXPECT_LT(at_row(4).sum(), 6);
	const auto ground{ at_row(s_size - 8) };
	settings.showSky = true;
	render();
	EXPECT_GT(at_row(4).b, at_row(s_size / 2 - 3).b) << "blue above";
	EXPECT_GT(at_row(s_size / 2 - 3).r, at_row(s_size / 2 - 3).b + 20) << "and not at the horizon";
	EXPECT_NEAR(at_row(s_size - 8).sum(), ground.sum(), 12);
	// With everything else there is, without errors.
	settings.clouds = settings.stars = settings.rain = 1.0f;
	settings.temporalAntiAliasing = true;
	render();
	settings.showSky = false;
	render(4);
	EXPECT_LT(at_row(4).sum(), 6);
}

TEST_F(MicrovoxelRendererTest, DeepCloudsAreInTheSkyAndNothingElse)
{
	auto& settings{ renderer->settings() };
	settings.skyTop = { 0.0f, 0.0f, 0.4f };
	settings.skyHorizon = { 0.0f, 0.0f, 0.3f };
	settings.sunDirection = { 0.0f, 1.0f, 1.0f };
	settings.showSky = true;
	renderer->view() = { .position = { 32.0f, 12.0f, 60.0f }, .forward = { 0.0f, 0.0f, -1.0f }, .verticalFov = 1.4f };
	render();
	const auto clear{ pixels };
	settings.deepClouds = { .cover = 0.7f };
	render();
	// The sky has no red in it, so what has is cloud, lit by the sun.
	const auto clouded{ [&](std::uint32_t from, std::uint32_t to)
	{
		int out{};
		for (std::uint32_t i{ from * s_size }; i < to * s_size; ++i) out += pixels[i * 4] > clear[i * 4] + 30;
		return out;
	} };
	EXPECT_GT(clouded(0, s_size / 2), static_cast<int>(s_size * s_size / 40));
	EXPECT_LT(clouded(s_size * 3 / 4, s_size), 4) << "the ground is as it was";
	// With everything else there is, without errors, and gone again.
	settings.stars = settings.rain = settings.wetness = 1.0f;
	settings.temporalAntiAliasing = true;
	render();
	settings.stars = settings.rain = settings.wetness = 0.0f;
	settings.temporalAntiAliasing = false;
	settings.deepClouds = {};
	render();
	EXPECT_LT(clouded(0, s_size / 2), 4);
}

TEST_F(MicrovoxelRendererTest, GatheredFramesSettleOnSmoothEdges)
{
	auto& settings{ renderer->settings() };
	settings.showSky = true;
	settings.bloom = 0.0f;
	// Askew, so that every edge of the ground crosses pixels at all angles.
	renderer->view() = { .position = { 20.0f, 30.0f, 70.0f }, .forward = { 0.25f, -0.45f, -1.0f }, .verticalFov = 1.2f };
	settings.temporalAntiAliasing = true;
	render(64);
	const auto usual{ pixels };
	settings.gather = true;
	render(256);
	const auto some{ pixels };
	render(64);
	int most{}, apart{};
	double sum{};
	for (std::size_t i{}; i < pixels.size(); ++i)
	{
		most = std::max(most, std::abs(pixels[i] - some[i]));
		apart += pixels[i] != usual[i];
		sum += static_cast<double>(pixels[i]) - usual[i];
	}
	EXPECT_LE(most, 3) << "it has settled";
	EXPECT_GT(apart, 0);
	EXPECT_LT(std::abs(sum / static_cast<double>(pixels.size())), 1.0) << "and is the same picture";
	// It begins anew after a reset, at another size, and lets go without errors.
	renderer->reset_history();
	settings.renderScale = 2.0f;
	render(4);
	settings.gather = false;
	settings.renderScale = 1.0f;
	render(64);
	double back{};
	for (std::size_t i{}; i < pixels.size(); ++i) back += std::abs(pixels[i] - usual[i]);
	EXPECT_LT(back / static_cast<double>(pixels.size()), 1.0);
}

TEST_F(MicrovoxelRendererTest, ALensIsSharpAtItsFocusAlone)
{
	for (int x{}; x < 64; x += 4) volume.fill({ x, 7, 0 }, { x + 2, 8, 64 }, s_red);
	auto& settings{ renderer->settings() };
	// How much one pixel differs from the next, which softness takes away, and how bright it all is.
	const auto seen{ [&]
	{
		double edges{}, sum{};
		for (std::size_t i{ 4 }; i < pixels.size(); ++i)
		{
			if (i % (s_size * 4) >= 4) edges += std::abs(pixels[i] - pixels[i - 4]);
			if (i % 4 != 3) sum += std::pow(pixels[i] / 255.0, 2.2);	// as light, which is what is spread
		}
		return std::pair{ edges, sum };
	} };
	for (const bool gather : { false, true })
	{
		settings.temporalAntiAliasing = true;
		settings.gather = gather;
		settings.depthOfField = {};
		renderer->reset_history();
		render(64);
		const auto [edges, sum]{ seen() };
		// The floor is 120 away.
		settings.depthOfField = { .radius = 6.0f, .focus = 120.0f };
		renderer->reset_history();
		render(gather ? 256 : 64);
		const auto [sharpEdges, sharpSum]{ seen() };
		EXPECT_NEAR(sharpEdges / edges, 1.0, 0.08) << gather;
		EXPECT_NEAR(sharpSum / sum, 1.0, 0.02) << gather;
		for (const float focus : { 60.0f, 400.0f })
		{
			settings.depthOfField.focus = focus;
			renderer->reset_history();
			render(gather ? 256 : 64);
			const auto [softEdges, softSum]{ seen() };
			EXPECT_LT(softEdges / edges, 0.5) << gather << " " << focus;
			EXPECT_NEAR(softSum / sum, 1.0, 0.05) << gather << " " << focus;
		}
	}
}

TEST_F(MicrovoxelRendererTest, MeasuresHowFarAwaySomethingIs)
{
	volume.fill({ 40, 8, 24 }, { 56, 28, 40 }, s_red);
	const auto measured{ [&](glm::vec2 at) -> float
	{
		renderer->measure(at);
		for (int i{}; i < 200; ++i)
		{
			render(1);
			if (const auto out{ renderer->measured() }) return *out;
		}
		return -1.0f;
	} };
	EXPECT_FALSE(renderer->measured());
	EXPECT_NEAR(measured({ 0.2f, 0.5f }), 120.0f, 0.5f);
	EXPECT_NEAR(measured({ 0.83f, 0.5f }), 100.0f, 0.5f);
	EXPECT_FALSE(renderer->measured()) << "only once";
	renderer->view().forward = { 0.0f, 1.0f, -0.0001f };
	EXPECT_GE(measured({ 0.5f, 0.5f }), 1e4f) << "nothing is there";
}

TEST_F(MicrovoxelRendererTest, ATurningViewStaysSharp)
{
	for (int z{}; z < 64; ++z) for (int x{}; x < 64; ++x) if ((x / 2 + z / 2) % 2) volume.fill({ x, 7, z }, { x + 1, 8, z + 1 }, s_red);
	auto& settings{ renderer->settings() };
	settings.temporalAntiAliasing = true;
	settings.debugView = DebugView::Colour;
	const auto look{ [&](float turn) { renderer->view() = { .position = { 32.0f, 40.0f, 32.0f }, .forward = { std::sin(turn) * 0.7f, -0.7f, std::cos(turn) * 0.7f }, .verticalFov = 0.6f }; } };
	constexpr float s_turn{ 0.011f };
	look(s_turn * 24.0f);
	render(40);
	const auto still{ pixels };
	const auto off{ [&](bool turns)
	{
		settings.viewTurns = turns;
		renderer->reset_history();
		for (int i{}; i <= 24; ++i) { look(s_turn * static_cast<float>(i)); render(1); }
		double sum{};
		for (std::size_t i{}; i < pixels.size(); ++i) sum += std::abs(static_cast<int>(pixels[i]) - static_cast<int>(still[i]));
		return sum;
	} };
	const double before{ off(false) };
	EXPECT_LT(off(true), before * 0.7);
	// A view that stands still is the same either way, where the jitter is at the same place: it repeats every 8 frames.
	look(s_turn * 24.0f);
	settings.viewTurns = false;
	render(160);
	const auto ordinary{ pixels };
	settings.viewTurns = true;
	render(160);
	int most{};
	for (std::size_t i{}; i < pixels.size(); ++i) most = std::max(most, std::abs(static_cast<int>(pixels[i]) - static_cast<int>(ordinary[i])));
	EXPECT_LE(most, 2);
}
