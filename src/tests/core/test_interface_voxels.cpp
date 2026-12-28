#include <gtest/gtest.h>
#include <dawn/native/DawnNative.h>
#include "axeng/core/windows_include.h"

#include "axeng/core/microvoxel/interface_voxels.h"
#include "tests/main/log_capture.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace ax::microvoxel;
using Kind = InterfaceVoxels::Kind;

namespace
{
	constexpr std::uint32_t s_size{ 128 };

	struct Colour
	{
		int r{}, g{}, b{};
		int sum() const { return r + g + b; }
	};
}

class InterfaceVoxelsTest : public testing::Test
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
		wgpu::DeviceDescriptor deviceDesc{};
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
		voxels = std::make_unique<InterfaceVoxels>();
		ASSERT_TRUE(voxels->init(s_device, s_device.GetQueue()));
		voxels->begin({ .viewport = { s_size, s_size }, .lampStrength = 0.0f });
	}

	void TearDown() override { EXPECT_EQ(s_errors, ""); }

	// Over a dark grey, in the stretches of z given.
	void render(std::initializer_list<glm::vec2> stretches = { { -1000.0f, 1000.0f } })
	{
		wgpu::TextureDescriptor textureDesc{};
		textureDesc.size = { s_size, s_size, 1 };
		textureDesc.format = wgpu::TextureFormat::RGBA8Unorm;
		textureDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
		const auto texture{ s_device.CreateTexture(&textureDesc) };
		wgpu::TextureDescriptor depthDesc{};
		depthDesc.size = textureDesc.size;
		depthDesc.format = wgpu::TextureFormat::Depth24Plus;
		depthDesc.usage = wgpu::TextureUsage::RenderAttachment;
		const auto depthTexture{ s_device.CreateTexture(&depthDesc) };
		wgpu::BufferDescriptor bufferDesc{};
		bufferDesc.size = s_size * s_size * 4;
		bufferDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
		const auto readback{ s_device.CreateBuffer(&bufferDesc) };
		auto encoder{ s_device.CreateCommandEncoder() };
		wgpu::RenderPassColorAttachment colour{};
		colour.view = texture.CreateView();
		colour.loadOp = wgpu::LoadOp::Clear;
		colour.storeOp = wgpu::StoreOp::Store;
		colour.clearValue = { 0.2, 0.2, 0.2, 1.0 };
		wgpu::RenderPassDepthStencilAttachment depth{};
		depth.view = depthTexture.CreateView();
		depth.depthLoadOp = wgpu::LoadOp::Clear;
		depth.depthStoreOp = wgpu::StoreOp::Store;
		depth.depthClearValue = 0.0f;
		wgpu::RenderPassDescriptor passDesc{};
		passDesc.colorAttachmentCount = 1;
		passDesc.colorAttachments = &colour;
		passDesc.depthStencilAttachment = &depth;
		auto pass{ encoder.BeginRenderPass(&passDesc) };
		for (const auto& one : stretches) voxels->draw(pass, { textureDesc.format, 1 }, one.x, one.y);
		pass.End();
		wgpu::TexelCopyTextureInfo from{};
		from.texture = texture;
		wgpu::TexelCopyBufferInfo to{};
		to.buffer = readback;
		to.layout.bytesPerRow = s_size * 4;
		to.layout.rowsPerImage = s_size;
		encoder.CopyTextureToBuffer(&from, &to, &textureDesc.size);
		const auto commands{ encoder.Finish() };
		s_device.GetQueue().Submit(1, &commands);
		s_instance.WaitAny(readback.MapAsync(wgpu::MapMode::Read, 0, bufferDesc.size, wgpu::CallbackMode::WaitAnyOnly,
			[](wgpu::MapAsyncStatus, wgpu::StringView) {}), UINT64_MAX);
		pixels.resize(bufferDesc.size);
		const auto* mapped{ readback.GetConstMappedRange(0, bufferDesc.size) };
		ASSERT_NE(mapped, nullptr);
		std::memcpy(pixels.data(), mapped, pixels.size());
	}

	Colour at(std::size_t x, std::size_t y) const
	{
		const auto* p{ &pixels[(y * s_size + x) * 4] };
		return { p[0], p[1], p[2] };
	}
	static bool untouched(Colour one) { return one.r == 51 && one.g == 51 && one.b == 51; }

	static InterfaceVoxels::Piece plate(glm::vec4 rect, glm::vec3 core, glm::vec3 rim, float z = 0.0f)
	{
		return { .rect = rect, .core = { core, 1.0f }, .rim = { rim, 0.0f }, .a = { 2.0f, 3.0f, 0.0f, 0.0f }, .z = z, .cell = 4.0f, .kind = Kind::Plate };
	}

	static inline wgpu::Instance s_instance{};
	static inline wgpu::Device s_device{};
	static inline std::string s_errors{};
	std::unique_ptr<InterfaceVoxels> voxels{};
	std::vector<unsigned char> pixels{};
};

TEST_F(InterfaceVoxelsTest, APlateHasAFaceAnEdgeAndASideInTheShade)
{
	voxels->add(plate({ 24.0f, 24.0f, 80.0f, 80.0f }, { 0.1f, 0.1f, 0.8f }, { 0.9f, 0.2f, 0.1f }));
	render();
	EXPECT_GT(at(64, 64).b, at(64, 64).r * 2);
	EXPECT_GT(at(26, 64).r, at(26, 64).b * 2);
	// The edge stands three cells up, so its lower part shows its side, darker than its top.
	EXPECT_GT(at(64, 93).r, at(64, 102).r + 20);
	EXPECT_TRUE(untouched(at(8, 64)));
	EXPECT_TRUE(untouched(at(64, 120)));
	// It rises above its rectangle by as much.
	EXPECT_GT(at(64, 20).r, 90);
}

TEST_F(InterfaceVoxelsTest, AnOpenPlateShowsWhatIsBehindAndCutCornersAreCut)
{
	auto open{ plate({ 24.0f, 24.0f, 80.0f, 80.0f }, {}, { 0.9f, 0.2f, 0.1f }) };
	open.core.a = 0.0f;
	open.b.w = 3.0f;
	voxels->add(open);
	render();
	for (std::size_t y{ 40 }; y < 84; ++y) EXPECT_TRUE(untouched(at(64, y))) << y;
	EXPECT_TRUE(untouched(at(25, 102)));
	EXPECT_GT(at(26, 64).r, 90);
}

TEST_F(InterfaceVoxelsTest, FillingGoesFromTheLeft)
{
	auto bar{ plate({ 24.0f, 50.0f, 80.0f, 24.0f }, glm::vec3{ 0.02f }, glm::vec3{ 0.3f }) };
	bar.a.x = 1.0f;
	bar.fill = { 0.1f, 0.9f, 0.2f, 1.0f };
	bar.b = { 0.5f, 1.0f, 0.0f, 0.0f };
	voxels->add(bar);
	render();
	EXPECT_GT(at(40, 60).g, 90);
	EXPECT_LT(at(84, 60).g, 45);
}

TEST_F(InterfaceVoxelsTest, TheHigherOneShowsWhateverOrderTheyCameIn)
{
	const glm::vec3 red{ 0.9f, 0.05f, 0.05f }, green{ 0.05f, 0.9f, 0.05f };
	voxels->add(plate({ 44.0f, 44.0f, 40.0f, 40.0f }, green, green, 5.0f));
	voxels->add(plate({ 24.0f, 24.0f, 80.0f, 80.0f }, red, red, 1.0f));
	render();
	EXPECT_GT(at(64, 64).g, at(64, 64).r * 2);
	EXPECT_GT(at(30, 64).r, at(30, 64).g * 2);
	// The same in stretches, whichever is drawn first; and only what lies in them.
	render({ { 3.0f, 1000.0f }, { -1000.0f, 3.0f } });
	EXPECT_GT(at(64, 64).g, at(64, 64).r * 2);
	EXPECT_GT(at(30, 64).r, at(30, 64).g * 2);
	render({ { -1000.0f, 3.0f } });
	EXPECT_GT(at(64, 64).r, at(64, 64).g * 2);
}

TEST_F(InterfaceVoxelsTest, NothingIsDrawnOutsideTheClip)
{
	auto one{ plate({ 24.0f, 24.0f, 80.0f, 80.0f }, glm::vec3{ 0.8f }, glm::vec3{ 0.8f }) };
	one.clip = { 40.0f, 40.0f, 60.0f, 60.0f };
	voxels->add(one);
	render();
	EXPECT_GT(at(50, 50).r, 90);
	EXPECT_TRUE(untouched(at(38, 50)));
	EXPECT_TRUE(untouched(at(61, 50)));
	EXPECT_TRUE(untouched(at(50, 62)));
}

TEST_F(InterfaceVoxelsTest, AVesselFillsFromTheBottomAndItsOutlineLights)
{
	constexpr auto size{ InterfaceVoxels::vessel_size(12.0f, 5.0f) };
	const InterfaceVoxels::Piece vessel{ .rect = { 64.0f - size.x * 0.5f, 64.0f - size.y * 0.5f, size.x, size.y }, .core = glm::vec4{ 0.1f, 0.1f, 0.1f, 1.0f }, .rim = { 0.3f, 0.3f, 0.3f, 1.0f }, .fill = { 0.9f, 0.05f, 0.05f, 1.0f },
		.extra = { 0.1f, 0.3f, 1.0f, 1.0f }, .a = { 0.5f, 0.0f, 0.4f, 0.0f }, .b = { 0.5f, 12.0f, 0.0f, 1.0f }, .cell = 5.0f, .kind = Kind::Vessel };
	voxels->add(vessel);
	render();
	// Full below, on both of the near sides, and empty above.
	for (const int x : { 45, 83 }) EXPECT_GT(at(x, 80).r, at(x, 80).g * 2) << x;
	EXPECT_LT(at(64, 30).r, at(64, 30).b + 30);
	// Half of the outline, from the top round by the right.
	EXPECT_GT(at(104, 64).b, at(104, 64).r + 30);
	EXPECT_LT(at(24, 64).b, at(24, 64).r + 30);
	EXPECT_TRUE(untouched(at(4, 4)));

	// What it has just lost still shows, paler.
	auto losing{ vessel };
	losing.a.w = 1.0f;
	voxels->begin({ .viewport = { 128.0f, 128.0f } });
	voxels->add(losing);
	render();
	EXPECT_GT(at(64, 40).r, 120);
	EXPECT_GT(at(64, 40).g, 70);
	EXPECT_GT(at(45, 80).r, at(45, 80).g * 2);
}

TEST_F(InterfaceVoxelsTest, ModelsTurnAndShineAndEmptyVoxelsAreEmpty)
{
	// Red in front of blue, with a hole through both.
	std::vector<std::uint32_t> cells(8 * 8 * 2, 0xff0000e0u);
	for (std::size_t i{ 64 }; i < 128; ++i) cells[i] = 0xff000000u | 0xe0u;
	for (std::size_t i{}; i < 64; ++i) cells[i] = 0xffe00000u;
	for (const std::size_t z : { std::size_t{}, std::size_t{ 64 } }) for (const std::size_t y : { std::size_t{ 3 }, std::size_t{ 4 } }) for (const std::size_t x : { std::size_t{ 3 }, std::size_t{ 4 } }) cells[z + y * 8 + x] = 0;
	const auto model{ voxels->add_model({ 8, 8, 2 }, cells) };
	ASSERT_GT(model.w, 0.0f);
	InterfaceVoxels::Piece piece{ .rect = { 8.0f, 8.0f, 112.0f, 112.0f }, .core = glm::vec4{ 1.0f }, .a = model, .b = { 1.0f, 0.0f, 0.0f, 1.0f }, .turn = { 0.0f, 0.0f, 0.0f, 1.0f }, .cell = 10.0f, .kind = Kind::Model };
	voxels->add(piece);
	render();
	EXPECT_GT(at(40, 40).r, at(40, 40).b * 2);
	EXPECT_TRUE(untouched(at(64, 64)));
	EXPECT_TRUE(untouched(at(12, 64)));
	// Turned half round it is the other side that shows.
	voxels->begin({ .viewport = { s_size, s_size }, .lampStrength = 0.0f });
	piece.turn = { 0.0f, 1.0f, 0.0f, 0.0f };
	voxels->add(piece);
	render();
	EXPECT_GT(at(40, 40).b, at(40, 40).r * 2);
}

TEST_F(InterfaceVoxelsTest, ARemovedModelsRoomIsUsedAgain)
{
	const std::vector<std::uint32_t> cells(64 * 64 * 64, 0xfe0000ffu);
	const auto all{ voxels->free_words() };
	std::vector<glm::vec4> added{};
	for (auto model{ voxels->add_model({ 64, 64, 64 }, cells) }; model.w > 0.0f; model = voxels->add_model({ 64, 64, 64 }, cells)) added.push_back(model);
	ASSERT_GT(added.size(), 3u);
	// Full, as the last refusal said, until something is given back.
	testlog::LogCapture::instance().expect_total_error_count(1);
	voxels->remove_model(added[1]);
	voxels->remove_model(added[1]);
	const std::span<const std::uint32_t> half{ cells.data(), 64 * 64 * 32 };
	EXPECT_EQ(voxels->add_model({ 64, 64, 32 }, half).x, added[1].x);
	EXPECT_EQ(voxels->add_model({ 64, 64, 32 }, half).x, added[1].x + 64.0f * 64.0f * 32.0f);
	// Neighbours join, and what is at the end goes back to it.
	for (const auto& model : added) voxels->remove_model(model);
	EXPECT_EQ(voxels->free_words(), all);
}

TEST_F(InterfaceVoxelsTest, SomeOfAModelTakesTheTintAndSomeKeepsItsColour)
{
	// Four white strips: tinted, not tinted, shining and tinted, shining and not.
	std::vector<std::uint32_t> cells(8 * 8);
	constexpr std::array<std::uint32_t, 4> kinds{ 255u, 254u, 60u, 187u };
	for (std::size_t i{}; i < cells.size(); ++i) cells[i] = 0xa0a0a0u | kinds[i % 8 / 2] << 24;
	const auto model{ voxels->add_model({ 8, 8, 1 }, cells) };
	voxels->add({ .rect = { 8.0f, 8.0f, 112.0f, 112.0f }, .core = { 1.0f, 0.2f, 0.2f, 1.0f }, .a = model, .b = { 1.0f, 0.0f, 0.0f, 1.0f }, .turn = { 0.0f, 0.0f, 0.0f, 1.0f }, .cell = 10.0f, .kind = Kind::Model });
	render();
	const std::array<Colour, 4> seen{ at(34, 64), at(54, 64), at(74, 64), at(94, 64) };
	for (const std::size_t i : { std::size_t{ 0 }, std::size_t{ 2 } }) EXPECT_GT(seen[i].r, seen[i].g + 50) << i;
	for (const std::size_t i : { std::size_t{ 1 }, std::size_t{ 3 } }) EXPECT_LT(std::abs(seen[i].r - seen[i].g), 30) << i;
	EXPECT_GT(seen[2].r, seen[0].r + 15);
	EXPECT_GT(seen[3].g, seen[1].g + 15);
}

TEST_F(InterfaceVoxelsTest, AMapShowsItsCellsTurnedAndNothingWhereItIsUnknown)
{
	std::vector<std::uint32_t> cells(16 * 16, 0u);
	// Along x is up and to the left of the middle, along z up and to the right.
	for (int z{}; z < 16; ++z) for (int x{}; x < 16; ++x)
		if (x + z < 24) cells[static_cast<std::size_t>(x + 16 * z)] = (x > z ? 0x0000e0u : 0x00e000u) | 1u << 24;
	const auto field{ voxels->set_field(0, { 16, 16 }, cells) };
	ASSERT_GT(field.y, 0.0f);
	voxels->add({ .rect = { 0.0f, 0.0f, 128.0f, 128.0f }, .core = glm::vec4{ 1.0f }, .a = field, .b = { 8.0f, 8.0f, 8.0f, 4.0f }, .cell = 8.0f, .kind = Kind::Field });
	render();
	EXPECT_GT(at(44, 64).r, at(44, 64).g * 2);
	EXPECT_GT(at(84, 64).g, at(84, 64).r * 2);
	EXPECT_TRUE(untouched(at(64, 6)));
}

TEST_F(InterfaceVoxelsTest, AChainRunsBetweenItsEndsAndHazeDarkensOrLightens)
{
	voxels->add({ .rect = { 20.0f, 20.0f, 88.0f, 24.0f }, .core = glm::vec4{ 0.2f, 0.2f, 0.2f, 1.0f }, .fill = { 0.9f, 0.5f, 0.1f, 1.0f }, .a = { 8.0f, 12.0f, 80.0f, 12.0f }, .b = { 0.5f, 1.0f, 0.0f, 2.0f }, .cell = 4.0f, .kind = Kind::Chain });
	voxels->add({ .rect = { 20.0f, 70.0f, 30.0f, 30.0f }, .core = glm::vec4{ 0.0f, 0.0f, 0.0f, 0.6f }, .a = { 8.0f, 0.0f, 0.0f, 0.0f }, .cell = 4.0f, .kind = Kind::Shadow });
	voxels->add({ .rect = { 80.0f, 70.0f, 30.0f, 30.0f }, .core = glm::vec4{ 0.2f, 0.4f, 1.0f, 0.6f }, .a = { 8.0f, 0.0f, 0.0f, 0.0f }, .cell = 4.0f, .kind = Kind::Glow });
	render();
	EXPECT_GT(at(40, 30).r, 110);
	EXPECT_LT(at(90, 30).r, 90);
	EXPECT_FALSE(untouched(at(90, 30)));
	EXPECT_TRUE(untouched(at(64, 42)));
	EXPECT_LT(at(35, 85).sum(), 100);
	EXPECT_GT(at(95, 85).b, 120);
	EXPECT_TRUE(untouched(at(64, 85)));
}

TEST_F(InterfaceVoxelsTest, WhatDoesNotFitIsRefused)
{
	const std::vector<std::uint32_t> one(8, 0xffffffffu);
	EXPECT_EQ(voxels->set_field(4, { 2, 4 }, one).y, 0.0f);
	EXPECT_EQ(voxels->set_field(0, { 3, 4 }, one).y, 0.0f);
	for (std::size_t i{}; i < InterfaceVoxels::max_pieces + 20; ++i) voxels->add(plate({ 0.0f, 0.0f, 8.0f, 8.0f }, {}, {}));
	EXPECT_EQ(voxels->count(), InterfaceVoxels::max_pieces);
	render();
}
