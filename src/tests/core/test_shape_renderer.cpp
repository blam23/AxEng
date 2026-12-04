#include <gtest/gtest.h>
#include <dawn/native/DawnNative.h>
#include "axeng/core/windows_include.h"

#include "axeng/core/lua/bindings/lua_shape_bindings.h"
#include "axeng/core/lua/bindings/lua_vector_bindings.h"
#include "axeng/core/application.h"
#include "axeng/core/materials/material_renderer.h"
#include "axeng/core/shapes/debug_shapes.h"
#include "axeng/core/shapes/shape_renderer.h"
#include "axeng/core/texture.h"
#include "axeng/core/window.h"
#include "tests/main/log_capture.h"

#include "axeng/external/stb_image.h"
#include "axeng/external/stb_image_write.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <numbers>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
	constexpr std::uint32_t s_size{ 128 };
	constexpr float s_half_pi{ std::numbers::pi_v<float> * 0.5f };
	constexpr unsigned char s_sprite_shader[]{
		#embed "../../../shaders/basic_shader.wgsl"
	};

	constexpr glm::vec4 s_red{ 1.0f, 0.0f, 0.0f, 1.0f };
	constexpr glm::vec4 s_green{ 0.0f, 1.0f, 0.0f, 1.0f };
	constexpr glm::vec4 s_blue{ 0.0f, 0.0f, 1.0f, 1.0f };
	constexpr glm::vec4 s_black{ 0.0f, 0.0f, 0.0f, 1.0f };
	constexpr glm::vec4 s_transparent{ 0.0f };

	using Pixel = std::array<int, 4>;

	struct Image
	{
		std::uint32_t width{};
		std::uint32_t height{};
		std::vector<std::uint8_t> rgba;

		// Pixel containing the given point.
		Pixel at(float x, float y) const
		{
			const auto px{ static_cast<std::uint32_t>(std::floor(x)) };
			const auto py{ static_cast<std::uint32_t>(std::floor(y)) };
			const auto* p{ &rgba[(py * width + px) * 4] };
			return { p[0], p[1], p[2], p[3] };
		}

		bool operator==(const Image&) const = default;
	};

	Pixel to_pixel(const glm::vec4& c)
	{
		return {
			static_cast<int>(std::lround(c.r * 255.0f)), static_cast<int>(std::lround(c.g * 255.0f)),
			static_cast<int>(std::lround(c.b * 255.0f)), static_cast<int>(std::lround(c.a * 255.0f)) };
	}

	testing::AssertionResult pixel_near(const Image& image, glm::vec2 point, const Pixel& expected, int tolerance)
	{
		const auto actual{ image.at(point.x, point.y) };
		for (std::size_t i = 0; i < 4; ++i)
		{
			if (std::abs(actual[i] - expected[i]) > tolerance)
			{
				return testing::AssertionFailure()
					<< "pixel at (" << point.x << ", " << point.y << ") is ("
					<< actual[0] << ", " << actual[1] << ", " << actual[2] << ", " << actual[3] << ") expected ("
					<< expected[0] << ", " << expected[1] << ", " << expected[2] << ", " << expected[3] << ")";
			}
		}
		return testing::AssertionSuccess();
	}

	ax::ShapeView screen_view()
	{
		return { .viewport = { static_cast<float>(s_size), static_cast<float>(s_size) } };
	}
}

namespace ax
{
	struct WindowTestAccess
	{
		static void tick(Window& window, double delta, std::optional<double> frameDelta = {}) { window.handle_tick(delta, frameDelta); }
		static void initialize(Window& window, const wgpu::Device& device)
		{
			window.m_device = device;
			window.m_queue = device.GetQueue();
			window.m_surfaceFormat = wgpu::TextureFormat::RGBA8Unorm;

			wgpu::BufferDescriptor uniformDesc{};
			uniformDesc.size = static_cast<uint64_t>(window.m_uniformStride) * window.m_uniformsCapacity;
			uniformDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Storage;
			window.m_uniforms = device.CreateBuffer(&uniformDesc);

			wgpu::BufferDescriptor viewportDesc{};
			viewportDesc.size = 8 * sizeof(float);
			viewportDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Uniform;
			window.m_viewportBuffer = device.CreateBuffer(&viewportDesc);

			std::array<wgpu::BindGroupLayoutEntry, 3> spriteEntries{};
			spriteEntries[0].binding = 0;
			spriteEntries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
			spriteEntries[0].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
			spriteEntries[0].buffer.minBindingSize = ax::SpriteGpuData::gpuDataSize;
			spriteEntries[1].binding = 1;
			spriteEntries[1].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
			spriteEntries[1].texture.sampleType = wgpu::TextureSampleType::Float;
			spriteEntries[1].texture.viewDimension = wgpu::TextureViewDimension::e2D;
			spriteEntries[2].binding = 2;
			spriteEntries[2].visibility = wgpu::ShaderStage::Fragment;
			spriteEntries[2].sampler.type = wgpu::SamplerBindingType::Filtering;
			wgpu::BindGroupLayoutDescriptor spriteLayoutDesc{};
			spriteLayoutDesc.entryCount = spriteEntries.size();
			spriteLayoutDesc.entries = spriteEntries.data();
			window.m_groupLayout = device.CreateBindGroupLayout(&spriteLayoutDesc);

			wgpu::BindGroupLayoutEntry viewportEntry{};
			viewportEntry.binding = 0;
			viewportEntry.visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
			viewportEntry.buffer.type = wgpu::BufferBindingType::Uniform;
			viewportEntry.buffer.minBindingSize = 8 * sizeof(float);
			wgpu::BindGroupLayoutDescriptor viewportLayoutDesc{};
			viewportLayoutDesc.entryCount = 1;
			viewportLayoutDesc.entries = &viewportEntry;
			window.m_globalLayout = device.CreateBindGroupLayout(&viewportLayoutDesc);

			wgpu::BindGroupEntry viewportBinding{};
			viewportBinding.binding = 0;
			viewportBinding.buffer = window.m_viewportBuffer;
			viewportBinding.size = viewportDesc.size;
			wgpu::BindGroupDescriptor viewportBindDesc{};
			viewportBindDesc.layout = window.m_globalLayout;
			viewportBindDesc.entryCount = 1;
			viewportBindDesc.entries = &viewportBinding;
			window.m_viewportBindGroup = device.CreateBindGroup(&viewportBindDesc);

			wgpu::SamplerDescriptor samplerDesc{};
			samplerDesc.magFilter = wgpu::FilterMode::Linear;
			samplerDesc.minFilter = wgpu::FilterMode::Linear;
			window.m_linearSampler = device.CreateSampler(&samplerDesc);

			wgpu::ShaderSourceWGSL shaderSource{};
			shaderSource.code = {
				reinterpret_cast<const char*>(s_sprite_shader),
				sizeof(s_sprite_shader),
			};
			wgpu::ShaderModuleDescriptor shaderDesc{};
			shaderDesc.nextInChain = &shaderSource;
			window.m_shader = device.CreateShaderModule(&shaderDesc);
		}

		// The interface's stretches (floor, whether a copy is made first) for a frame of these draws and splits.
		static std::vector<std::pair<float, bool>> interface_segments(Window& window, std::vector<MaterialDraw> draws,
			std::vector<float> splits, std::uint32_t limit)
		{
			window.m_frameMaterials = std::move(draws);
			window.m_frameInterfaceSplits = std::move(splits);
			window.set_backdrop_layer_limit(limit);
			std::vector<std::pair<float, bool>> result{};
			for (const auto& segment : window.interface_segments())
				result.emplace_back(segment.floor, segment.blur);
			window.m_frameMaterials.clear();
			window.m_frameInterfaceSplits.clear();
			return result;
		}

		static std::size_t batch_count(const Window& window)
		{
			return window.m_pendingDrawBatches.size();
		}

		static std::size_t batch_shape_count(const Window& window, std::size_t index)
		{
			return window.m_pendingDrawBatches[index].shapes.size();
		}

		static std::size_t batch_texture_count(const Window& window, std::size_t index)
		{
			return window.m_pendingDrawBatches[index].textures.size();
		}

		static bool batch_targets(const Window& window, std::size_t index, const Texture* texture)
		{
			return window.m_pendingDrawBatches[index].target == texture;
		}

		static float batch_shape_x(const Window& window, std::size_t index)
		{
			return std::get<Rectangle>(window.m_pendingDrawBatches[index].shapes.front()).position.x;
		}

		static void execute(Window& window, const wgpu::TextureView& screenView)
		{
			for (const auto& batch : window.m_pendingDrawBatches)
				window.draw_pending_batch(batch, screenView);
			window.m_pendingDrawBatches.clear();
		}

		static WindowFrameImageEvent compare_texture(Window& window, Texture& reference)
		{
			const auto bytesPerRow{ window.m_width * 4 };
			wgpu::BufferDescriptor readbackDesc{};
			readbackDesc.size = static_cast<uint64_t>(bytesPerRow) * window.m_height;
			readbackDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
			auto readback{ window.m_device.CreateBuffer(&readbackDesc) };

			auto encoder{ window.m_device.CreateCommandEncoder() };
			wgpu::TexelCopyTextureInfo source{};
			source.texture = reference.texture();
			wgpu::TexelCopyBufferInfo destination{};
			destination.buffer = readback;
			destination.layout.bytesPerRow = bytesPerRow;
			destination.layout.rowsPerImage = window.m_height;
			const wgpu::Extent3D extent{ window.m_width, window.m_height, 1 };
			encoder.CopyTextureToBuffer(&source, &destination, &extent);
			const auto command{ encoder.Finish() };
			window.m_queue.Submit(1, &command);

			Window::FrameImageRequest request{ .reference = &reference };
			return window.read_frame_image(request, readback, bytesPerRow);
		}
	};
}

#define EXPECT_PIXEL(image, x, y, colour) EXPECT_TRUE(pixel_near(image, { x, y }, to_pixel(colour), 1))
#define EXPECT_PIXEL_NEAR(image, x, y, pixel, tol) EXPECT_TRUE(pixel_near(image, { x, y }, pixel, tol))

class ShapeRendererTest : public testing::Test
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
		if (s_instance == nullptr)
			return;

		wgpu::RequestAdapterOptions options{};
		options.backendType = wgpu::BackendType::D3D12;
		wgpu::Adapter adapter;
		s_instance.WaitAny(s_instance.RequestAdapter(&options, wgpu::CallbackMode::WaitAnyOnly,
			[&adapter](wgpu::RequestAdapterStatus status, wgpu::Adapter result, wgpu::StringView)
			{
				if (status == wgpu::RequestAdapterStatus::Success)
					adapter = std::move(result);
			}), UINT64_MAX);
		if (adapter == nullptr)
			return;

		// Same limits the engine asks for, so the renderer is tested against them.
		wgpu::Limits limits{};
		limits.maxBindGroups = 2;
		limits.maxVertexBuffers = 1;
		limits.maxBufferSize = 150000 * sizeof(wgpu::VertexAttribute);
		limits.maxVertexAttributes = 5;

		wgpu::DeviceDescriptor deviceDesc{};
		deviceDesc.requiredLimits = &limits;
		deviceDesc.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType, wgpu::StringView message)
			{
				ADD_FAILURE() << "WebGPU error: " << std::string_view(message.data, message.length);
			});
		s_instance.WaitAny(adapter.RequestDevice(&deviceDesc, wgpu::CallbackMode::WaitAnyOnly,
			[](wgpu::RequestDeviceStatus status, wgpu::Device result, wgpu::StringView)
			{
				if (status == wgpu::RequestDeviceStatus::Success)
					s_device = std::move(result);
			}), UINT64_MAX);
	}

	static void TearDownTestSuite()
	{
		ax::ShapeRenderer::shutdown();
		s_device = nullptr;
		s_instance = nullptr;
	}

	void SetUp() override
	{
		if (s_device == nullptr)
			GTEST_SKIP() << "No D3D12 WebGPU device is available";
		ASSERT_TRUE(ax::ShapeRenderer::init(s_device, s_config));
	}

	void TearDown() override
	{
		ax::ShapeRenderer::shutdown();
	}

	// Renders each list with its own ShapeRenderer::draw call into a single render pass.
	static Image render(const std::vector<ax::ShapeList>& drawCalls, const ax::ShapeView& view = screen_view())
	{
		return render_pass([&drawCalls](wgpu::RenderPassEncoder& pass)
			{
				for (const auto& shapes : drawCalls)
					ax::ShapeRenderer::draw(pass, shapes);
			}, view);
	}

	// Renders whatever `record` draws into a single offscreen render pass and reads it back.
	static Image render_pass(const std::function<void(wgpu::RenderPassEncoder&)>& record, const ax::ShapeView& view = screen_view())
	{
		const auto makeTexture = [](wgpu::TextureFormat format, std::uint32_t samples, wgpu::TextureUsage usage)
		{
			wgpu::TextureDescriptor desc{};
			desc.size = { s_size, s_size };
			desc.format = format;
			desc.sampleCount = samples;
			desc.usage = usage;
			return s_device.CreateTexture(&desc);
		};
		const auto msaa{ makeTexture(s_config.colourFormat, s_config.sampleCount, wgpu::TextureUsage::RenderAttachment) };
		const auto resolve{ makeTexture(s_config.colourFormat, 1, wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc) };
		const auto depth{ makeTexture(s_config.depthFormat, s_config.sampleCount, wgpu::TextureUsage::RenderAttachment) };

		constexpr std::uint32_t bytesPerRow{ s_size * 4 };
		wgpu::BufferDescriptor readbackDesc{};
		readbackDesc.size = bytesPerRow * s_size;
		readbackDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
		const auto readback{ s_device.CreateBuffer(&readbackDesc) };

		s_device.PushErrorScope(wgpu::ErrorFilter::Validation);

		ax::ShapeRenderer::begin_frame(view);
		auto encoder{ s_device.CreateCommandEncoder() };

		wgpu::RenderPassColorAttachment colour{};
		colour.view = msaa.CreateView();
		colour.resolveTarget = resolve.CreateView();
		colour.loadOp = wgpu::LoadOp::Clear;
		colour.storeOp = wgpu::StoreOp::Store;
		colour.clearValue = { 0.0, 0.0, 0.0, 1.0 };
		wgpu::RenderPassDepthStencilAttachment depthAttachment{};
		depthAttachment.view = depth.CreateView();
		depthAttachment.depthLoadOp = wgpu::LoadOp::Clear;
		depthAttachment.depthStoreOp = wgpu::StoreOp::Store;
		depthAttachment.depthClearValue = 0.0f;
		wgpu::RenderPassDescriptor passDesc{};
		passDesc.colorAttachmentCount = 1;
		passDesc.colorAttachments = &colour;
		passDesc.depthStencilAttachment = &depthAttachment;

		auto pass{ encoder.BeginRenderPass(&passDesc) };
		record(pass);
		pass.End();

		wgpu::TexelCopyTextureInfo source{};
		source.texture = resolve;
		wgpu::TexelCopyBufferInfo destination{};
		destination.buffer = readback;
		destination.layout.bytesPerRow = bytesPerRow;
		destination.layout.rowsPerImage = s_size;
		const wgpu::Extent3D extent{ s_size, s_size };
		encoder.CopyTextureToBuffer(&source, &destination, &extent);
		const auto commands{ encoder.Finish() };
		s_device.GetQueue().Submit(1, &commands);

		std::string validationError;
		s_instance.WaitAny(s_device.PopErrorScope(wgpu::CallbackMode::WaitAnyOnly,
			[&validationError](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView message)
			{
				if (type != wgpu::ErrorType::NoError)
					validationError = std::string(message.data, message.length);
			}), UINT64_MAX);
		EXPECT_TRUE(validationError.empty()) << validationError;

		bool mapped{ false };
		s_instance.WaitAny(readback.MapAsync(wgpu::MapMode::Read, 0, readbackDesc.size, wgpu::CallbackMode::WaitAnyOnly,
			[&mapped](wgpu::MapAsyncStatus status, wgpu::StringView)
			{
				mapped = status == wgpu::MapAsyncStatus::Success;
			}), UINT64_MAX);
		EXPECT_TRUE(mapped);

		Image image{ s_size, s_size, std::vector<std::uint8_t>(readbackDesc.size) };
		if (mapped)
		{
			std::memcpy(image.rgba.data(), readback.GetConstMappedRange(), readbackDesc.size);
			readback.Unmap();
		}
		return image;
	}

	static Image render(const ax::ShapeList& shapes, const ax::ShapeView& view = screen_view())
	{
		return render(std::vector<ax::ShapeList>{ shapes }, view);
	}

	static constexpr ax::ShapeRendererConfig s_config{
		.colourFormat = wgpu::TextureFormat::RGBA8Unorm,
		.depthFormat = wgpu::TextureFormat::Depth24Plus,
		.sampleCount = 4,
	};

	static inline wgpu::Instance s_instance{};
	static inline wgpu::Device s_device{};
};

//
// Rectangles
//

TEST_F(ShapeRendererTest, RectangleFillsExactPixelArea)
{
	const auto image{ render({ ax::Rectangle{ .position = { 32, 32 }, .size = { 64, 32 }, .fill = s_red, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 32, 32, s_red);
	EXPECT_PIXEL(image, 95, 63, s_red);
	EXPECT_PIXEL(image, 64, 48, s_red);
	EXPECT_PIXEL(image, 31, 48, s_black);
	EXPECT_PIXEL(image, 96, 48, s_black);
	EXPECT_PIXEL(image, 64, 31, s_black);
	EXPECT_PIXEL(image, 64, 64, s_black);
}

// Edge smoothing adds a band outside each edge that fades out over half a pixel: a pixel-aligned edge stays crisp,
// one partway into a pixel lends it some of its colour, and cached shapes keep their bands.
TEST_F(ShapeRendererTest, EdgeSmoothingSoftensEdgesButKeepsPixelAlignedOnesCrisp)
{
	struct Restore { ~Restore() { ax::ShapeRenderer::set_edge_smoothing(false); } } restore{};
	const ax::Shape aligned{ ax::Rectangle{ .position = { 32, 32 }, .size = { 64, 32 }, .fill = s_red, .screenSpace = true } };
	const ax::Shape offset{ ax::Rectangle{ .position = { 32, 72 }, .size = { 64.25f, 32 }, .fill = s_red, .screenSpace = true } };
	const auto plain{ render({ aligned, offset }) };
	ax::ShapeRenderer::set_edge_smoothing(true);
	EXPECT_TRUE(ax::ShapeRenderer::edge_smoothing());
	const auto smooth{ render({ aligned, offset }) };

	EXPECT_PIXEL(smooth, 64, 48, s_red);
	EXPECT_PIXEL(smooth, 95, 48, s_red);
	EXPECT_PIXEL(smooth, 96, 48, s_black);
	EXPECT_PIXEL(smooth, 64, 31, s_black);
	EXPECT_GT(smooth.at(96, 88)[0], plain.at(96, 88)[0] + 20);
	EXPECT_PIXEL(smooth, 97, 88, s_black);

	// Drawn often enough to go through the cache, the band stays.
	const ax::Shape rounded{ ax::Rectangle{ .position = { 20, 20 }, .size = { 80.3f, 70.7f }, .cornerRadius = 12.0f, .fill = s_red,
		.outline = { .colour = s_blue, .thickness = 3.0f }, .screenSpace = true } };
	const auto first{ render({ rounded }) };
	render({ rounded });
	render({ rounded });
	EXPECT_EQ(render({ rounded }), first);
	ax::ShapeRenderer::set_edge_smoothing(false);
	EXPECT_NE(render({ rounded }), first);
}

// Shapes that take a while to tessellate go into a cache on their third draw and are copied from it after; a cached
// shape must draw as it first did, and wherever, however turned and at whatever z it is drawn next.
TEST_F(ShapeRendererTest, RepeatedShapesDrawTheSameFromTheCache)
{
	const ax::ShapeList shapes{
		ax::Circle{ .position = { 30, 30 }, .radius = 18, .fill = s_red, .outline = { .colour = s_blue, .thickness = 3 }, .screenSpace = true },
		ax::Rectangle{ .position = { 60, 12 }, .size = { 50, 30 }, .cornerRadius = 8, .fill = s_green, .rotation = 0.3f, .screenSpace = true },
		ax::Polygon{ .position = { 30, 90 }, .points = { { -20, -20 }, { 20, -20 }, { 0, 0 }, { 20, 20 }, { -20, 20 } }, .fill = s_blue,
			.outline = { .colour = s_red, .thickness = 2 }, .screenSpace = true },
		ax::Line{ .start = { 70, 70 }, .end = { 115, 110 }, .thickness = 10, .cap = ax::LineCap::Round, .fill = s_red, .screenSpace = true },
	};
	const auto first{ render(shapes) };
	const auto second{ render(shapes) };
	const auto third{ render(shapes) };
	const auto fourth{ render(shapes) };
	EXPECT_EQ(first.rgba, second.rgba);
	EXPECT_EQ(first.rgba, third.rgba);
	EXPECT_EQ(first.rgba, fourth.rgba);

	// The rectangle again, cached now: moved, turned a quarter and drawn over a red square.
	const ax::Rectangle rect{ .position = { 44, 24 }, .size = { 40, 80 }, .cornerRadius = 2, .fill = s_green, .z = 0.5f,
		.screenSpace = true };
	for (int draw{}; draw < 3; ++draw)
		render({ rect });
	auto moved{ rect };
	moved.position = { 34, 24 };
	moved.rotation = s_half_pi;
	moved.z = 1.0f;
	const auto image{ render({ ax::Rectangle{ .position = { 0, 0 }, .size = { 128, 128 }, .fill = s_red, .z = 0.9f, .screenSpace = true },
		moved }) };
	EXPECT_PIXEL(image, 54, 64, s_green);
	EXPECT_PIXEL(image, 20, 64, s_green);
	EXPECT_PIXEL(image, 88, 64, s_green);
	EXPECT_PIXEL(image, 54, 30, s_red);
	EXPECT_PIXEL(image, 54, 98, s_red);
}

TEST_F(ShapeRendererTest, AZRangeDrawsOnlyTheShapesInIt)
{
	const ax::ShapeList shapes{
		ax::Rectangle{ .position = { 8, 32 }, .size = { 32, 32 }, .fill = s_red, .z = 0.5f, .screenSpace = true },
		ax::Rectangle{ .position = { 48, 32 }, .size = { 32, 32 }, .fill = s_green, .z = 1.0f, .screenSpace = true },
		ax::Rectangle{ .position = { 88, 32 }, .size = { 32, 32 }, .fill = s_blue, .z = 2.0f, .screenSpace = true },
	};
	const auto image{ render_pass([&shapes](wgpu::RenderPassEncoder& pass) { ax::ShapeRenderer::draw(pass, shapes, 1.0f, 2.0f); }) };

	// [1, 2): the bottom bound is in, the top one out.
	EXPECT_PIXEL(image, 24, 48, s_black);
	EXPECT_PIXEL(image, 64, 48, s_green);
	EXPECT_PIXEL(image, 104, 48, s_black);
}

TEST_F(ShapeRendererTest, RectangleOutlineIsDrawnInsideBoundary)
{
	const auto image{ render({ ax::Rectangle{
		.position = { 32, 32 }, .size = { 64, 64 }, .fill = s_red,
		.outline = { .colour = s_blue, .thickness = 4 }, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 32, 64, s_blue);
	EXPECT_PIXEL(image, 35, 64, s_blue);
	EXPECT_PIXEL(image, 95, 64, s_blue);
	EXPECT_PIXEL(image, 64, 32, s_blue);
	EXPECT_PIXEL(image, 64, 95, s_blue);
	EXPECT_PIXEL(image, 36, 64, s_red);
	EXPECT_PIXEL(image, 64, 64, s_red);
	EXPECT_PIXEL(image, 31, 64, s_black);
	EXPECT_PIXEL(image, 96, 64, s_black);
}

TEST_F(ShapeRendererTest, RectangleRotatesAroundCentre)
{
	const ax::Rectangle rect{ .position = { 44, 24 }, .size = { 40, 80 }, .fill = s_red, .screenSpace = true };

	const auto upright{ render({ rect }) };
	EXPECT_PIXEL(upright, 64, 30, s_red);
	EXPECT_PIXEL(upright, 30, 64, s_black);

	auto rotated{ rect };
	rotated.rotation = s_half_pi;
	const auto image{ render({ rotated }) };
	EXPECT_PIXEL(image, 64, 64, s_red);
	EXPECT_PIXEL(image, 30, 64, s_red);
	EXPECT_PIXEL(image, 98, 64, s_red);
	EXPECT_PIXEL(image, 64, 30, s_black);
	EXPECT_PIXEL(image, 64, 98, s_black);
}

TEST_F(ShapeRendererTest, RoundedRectangleCutsCorners)
{
	const auto image{ render({ ax::Rectangle{
		.position = { 32, 32 }, .size = { 64, 64 }, .cornerRadius = 16, .fill = s_red, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 33, 33, s_black);
	EXPECT_PIXEL(image, 94, 94, s_black);
	EXPECT_PIXEL(image, 64, 33, s_red);
	EXPECT_PIXEL(image, 33, 64, s_red);
	EXPECT_PIXEL(image, 40, 40, s_red); // inside the corner arc
}

TEST_F(ShapeRendererTest, OutlineThickerThanCornerRadiusKeepsTheFill)
{
	// The corners' inset points would cross over (thickness 8 > radius 3); the fill still shows inside a ring.
	const ax::Rectangle rect{ .position = { 32, 32 }, .size = { 64, 64 }, .cornerRadius = 3, .fill = s_red,
		.outline = { .colour = s_blue, .thickness = 8 }, .screenSpace = true };
	const auto image{ render({ rect }) };
	EXPECT_PIXEL(image, 64, 64, s_red);
	EXPECT_PIXEL(image, 41, 41, s_red);
	EXPECT_PIXEL(image, 86, 86, s_red);
	EXPECT_PIXEL(image, 34, 64, s_blue);
	EXPECT_PIXEL(image, 64, 34, s_blue);
	EXPECT_PIXEL(image, 36, 36, s_blue);
	EXPECT_PIXEL(image, 92, 92, s_blue);
	EXPECT_PIXEL(image, 32, 32, s_black);
	EXPECT_PIXEL(image, 31, 64, s_black);

	auto rotated{ rect };
	rotated.rotation = 0.4f;
	const auto turned{ render({ rotated }) };
	EXPECT_PIXEL(turned, 64, 64, s_red);
}

TEST(ShapeOutlineFit, SaysHowEachOutlineIsDrawnWithoutADevice)
{
	ax::Rectangle rect{ .position = { 32, 32 }, .size = { 64, 64 }, .cornerRadius = 3, .fill = s_red,
		.outline = { .colour = s_blue, .thickness = 2 }, .screenSpace = true };
	EXPECT_EQ(ax::ShapeRenderer::outline_fit(rect, 1.0f), ax::OutlineFit::Ring);
	rect.outline.thickness = 8;
	EXPECT_EQ(ax::ShapeRenderer::outline_fit(rect, 1.0f), ax::OutlineFit::Clamped);
	rect.outline.thickness = 40;
	EXPECT_EQ(ax::ShapeRenderer::outline_fit(rect, 1.0f), ax::OutlineFit::Covers);
	rect.outline.thickness = 0;
	EXPECT_EQ(ax::ShapeRenderer::outline_fit(rect, 1.0f), ax::OutlineFit::None);
	// World space outlines follow the zoom they are drawn at.
	const ax::Circle circle{ .position = { 0, 0 }, .radius = 10, .fill = s_red, .outline = { .colour = s_blue, .thickness = 15 } };
	EXPECT_EQ(ax::ShapeRenderer::outline_fit(circle, 1.0f), ax::OutlineFit::Covers);
}

TEST_F(ShapeRendererTest, OutlineCoveringARoundedRectangleFillsWithOutlineColour)
{
	const auto image{ render({ ax::Rectangle{
		.position = { 48, 48 }, .size = { 32, 32 }, .cornerRadius = 3, .fill = s_red,
		.outline = { .colour = s_blue, .thickness = 20 }, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 64, 64, s_blue);
	EXPECT_PIXEL(image, 50, 64, s_blue);
	EXPECT_PIXEL(image, 46, 64, s_black);
}

//
// Circles and ellipses
//

TEST_F(ShapeRendererTest, CircleCoversRadius)
{
	const auto image{ render({ ax::Circle{ .position = { 64, 64 }, .radius = 20, .fill = s_red, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 64, 64, s_red);
	EXPECT_PIXEL(image, 64 + 18, 64, s_red);
	EXPECT_PIXEL(image, 64 - 18, 64, s_red);
	EXPECT_PIXEL(image, 64, 64 - 18, s_red);
	EXPECT_PIXEL(image, 64 + 12, 64 + 12, s_red);
	EXPECT_PIXEL(image, 64 + 22, 64, s_black);
	EXPECT_PIXEL(image, 64, 64 + 22, s_black);
	EXPECT_PIXEL(image, 64 + 15.5f, 64 + 15.5f, s_black);
}

TEST_F(ShapeRendererTest, SmallCirclesFarFromTheOriginAreStillDrawn)
{
	// Far from the origin the raw coordinates' products swamp a small shape's area, which once gave it the wrong winding
	// and no triangles (a player's eyes in the world, 6000 pixels out).
	ax::ShapeView view{ .viewport = { static_cast<float>(s_size), static_cast<float>(s_size) },
		.cameraPosition = { -5840.37f, -6440.61f }, .zoom = 4.0f };
	ax::ShapeList shapes{};
	std::vector<glm::vec2> centres{};
	for (int j = 0; j < 4; ++j)
		for (int i = 0; i < 4; ++i)
		{
			const glm::vec2 screen{ 16.0f + 32.0f * static_cast<float>(i), 16.0f + 32.0f * static_cast<float>(j) };
			const auto world{ view.cameraPosition + (screen - view.viewport * 0.5f) / view.zoom
				+ glm::vec2{ 0.0037f * static_cast<float>(i * 7 + j), 0.0051f * static_cast<float>(j * 5 + i) } };
			shapes.push_back(ax::Circle{ .position = world, .radius = 0.96f, .fill = s_red });
			centres.push_back(screen);
		}
	const auto image{ render(shapes, view) };
	for (const auto& centre : centres)
		EXPECT_PIXEL(image, centre.x, centre.y, s_red);
}

TEST_F(ShapeRendererTest, RectangleBlendsBetweenItsCornerColours)
{
	ax::Rectangle rectangle{ .position = { 32, 32 }, .size = { 64, 64 }, .screenSpace = true };
	rectangle.cornerColours = std::array<glm::vec4, 4>{ s_red, s_blue, s_red, s_blue };
	const auto image{ render({ rectangle }) };

	const auto left{ image.at(33, 64) }, middle{ image.at(64, 64) }, right{ image.at(94, 64) };
	EXPECT_GT(left[0], 220);
	EXPECT_LT(left[2], 35);
	EXPECT_GT(right[2], 220);
	EXPECT_LT(right[0], 35);
	EXPECT_NEAR(middle[0], 128, 12);
	EXPECT_NEAR(middle[2], 128, 12);
	EXPECT_EQ(image.at(20, 64), to_pixel(s_black));
}

TEST_F(ShapeRendererTest, LinearSurfaceRunsAcrossTheShapesBounds)
{
	ax::ShapeSurface surface{};
	surface.paint = ax::ShapeSurface::Paint::Linear;
	surface.colours = { s_red, s_blue, s_blue, s_blue };
	surface.stopCount = 2;
	surface.from = { 0.0f, 0.5f };
	surface.to = { 1.0f, 0.5f };
	ax::Rectangle rectangle{ .position = { 32, 32 }, .size = { 64, 64 }, .fill = s_green, .screenSpace = true };
	rectangle.surface = std::make_shared<const ax::ShapeSurface>(surface);
	const auto image{ render({ rectangle }) };

	const auto left{ image.at(33, 64) }, middle{ image.at(64, 64) }, right{ image.at(94, 64) };
	EXPECT_GT(left[0], 220);
	EXPECT_LT(left[2], 35);
	EXPECT_GT(right[2], 220);
	EXPECT_LT(right[0], 35);
	EXPECT_NEAR(middle[0], 128, 12);
	EXPECT_EQ(middle[1], 0);
	EXPECT_EQ(image.at(20, 64), to_pixel(s_black));
}

TEST_F(ShapeRendererTest, RadialSurfaceFadesOutFromItsCentre)
{
	ax::ShapeSurface surface{};
	surface.paint = ax::ShapeSurface::Paint::Radial;
	surface.colours = { s_red, s_blue, s_blue, s_blue };
	surface.from = { 0.5f, 0.5f };
	surface.radius = 0.5f;
	ax::Circle circle{ .position = { 64, 64 }, .radius = 32, .fill = s_green, .screenSpace = true };
	circle.surface = std::make_shared<const ax::ShapeSurface>(surface);
	const auto image{ render({ circle }) };

	EXPECT_GT(image.at(64, 64)[0], 240);
	EXPECT_GT(image.at(93, 64)[2], 200);
	EXPECT_LT(image.at(93, 64)[0], 50);
}

TEST_F(ShapeRendererTest, PatternSurfaceMixesItsColoursInSurfaceUnits)
{
	// A checker of 16 pixel cells: unit 4 and scale 4.
	ax::ShapeSurface surface{};
	surface.paint = ax::ShapeSurface::Paint::Pattern;
	surface.pattern = 5;
	surface.colours = { s_red, s_blue, s_blue, s_blue };
	surface.unit = 4.0f;
	surface.scale = 4.0f;
	ax::Rectangle rectangle{ .position = { 32, 32 }, .size = { 64, 64 }, .fill = s_green, .screenSpace = true };
	rectangle.surface = std::make_shared<const ax::ShapeSurface>(surface);
	const auto image{ render({ rectangle }) };

	// Cells are measured from the rectangle's centre (64, 64).
	EXPECT_PIXEL(image, 72, 72, s_red);
	EXPECT_PIXEL(image, 56, 72, s_blue);
	EXPECT_PIXEL(image, 72, 56, s_blue);
	EXPECT_PIXEL(image, 56, 56, s_red);
	EXPECT_PIXEL(image, 88, 72, s_blue);
}

TEST_F(ShapeRendererTest, OutlineOfAPaintedShapeKeepsItsColour)
{
	ax::ShapeSurface surface{};
	surface.paint = ax::ShapeSurface::Paint::Pattern;
	surface.pattern = 5;
	surface.colours = { s_red, s_red, s_red, s_red };
	ax::Rectangle rectangle{ .position = { 32, 32 }, .size = { 64, 64 }, .fill = s_green,
		.outline = { .colour = s_blue, .thickness = 6.0f }, .screenSpace = true };
	rectangle.surface = std::make_shared<const ax::ShapeSurface>(surface);
	const auto image{ render({ rectangle }) };

	EXPECT_PIXEL(image, 34, 64, s_blue);
	EXPECT_PIXEL(image, 64, 64, s_red);
}

TEST_F(ShapeRendererTest, ReliefLightShadesARaisedShapeBySlope)
{
	// A chamfered square lit from the left: its left slope faces the light, its right one faces away, its top is flat.
	ax::ShapeSurface surface{};
	surface.height = 16.0f;
	surface.bevel = 16.0f;
	surface.profile = ax::ShapeSurface::Profile::Chamfer;
	surface.paint = ax::ShapeSurface::Paint::Pattern;
	surface.pattern = 5;
	surface.scale = 1000.0f;
	surface.colours = { glm::vec4{ 0.5f, 0.5f, 0.5f, 1.0f }, glm::vec4{ 0.5f, 0.5f, 0.5f, 1.0f }, s_red, s_red };
	ax::Rectangle rectangle{ .position = { 16, 16 }, .size = { 96, 96 }, .fill = s_green, .screenSpace = true };
	rectangle.surface = std::make_shared<const ax::ShapeSurface>(surface);
	ax::ShapeRenderer::set_relief_light({ -1.0f, 0.0f, 1.0f }, 1.0f);
	const auto image{ render({ rectangle }) };
	ax::ShapeRenderer::set_relief_light({}, 0.0f);

	const auto lit{ image.at(24, 64) }, flat{ image.at(64, 64) }, shaded{ image.at(104, 64) };
	EXPECT_NEAR(flat[0], 128, 3);
	EXPECT_GT(lit[0], flat[0] + 20);
	EXPECT_LT(shaded[0], flat[0] - 20);
}

TEST_F(ShapeRendererTest, HeightDrawsOnlyRaisedShapesAndAddsOrReplaces)
{
	ax::ShapeSurface base{};
	base.height = 0.25f;
	ax::ShapeSurface bump{};
	bump.height = 0.25f;
	bump.blend = ax::ShapeSurface::Blend::Add;
	ax::Rectangle plate{ .position = { 16, 16 }, .size = { 96, 96 }, .fill = s_green, .screenSpace = true };
	plate.surface = std::make_shared<const ax::ShapeSurface>(base);
	ax::Circle rivet{ .position = { 40, 64 }, .radius = 8, .fill = s_green, .z = 1.0f, .screenSpace = true };
	rivet.surface = std::make_shared<const ax::ShapeSurface>(bump);
	ax::Rectangle flat{ .position = { 80, 56 }, .size = { 16, 16 }, .fill = s_red, .z = 2.0f, .screenSpace = true };
	const auto image{ render_pass([&](wgpu::RenderPassEncoder& pass) { ax::ShapeRenderer::draw_height(pass, { plate, rivet, flat }); }) };

	// Cleared to opaque black; the plate replaces it with height 0.25 (red), roughness 0.5 (green).
	EXPECT_NEAR(image.at(64, 64)[0], 64, 2);
	EXPECT_NEAR(image.at(64, 64)[1], 128, 2);
	EXPECT_NEAR(image.at(40, 64)[0], 128, 2);
	// A shape with no surface draws no height.
	EXPECT_NEAR(image.at(88, 64)[0], 64, 2);
	EXPECT_EQ(image.at(8, 8), to_pixel(s_black));
}

TEST_F(ShapeRendererTest, CircleOutline)
{
	const auto image{ render({ ax::Circle{
		.position = { 64, 64 }, .radius = 20, .fill = s_red,
		.outline = { .colour = s_green, .thickness = 5 }, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 64 + 17, 64, s_green);
	EXPECT_PIXEL(image, 64, 64 - 18, s_green);
	EXPECT_PIXEL(image, 64 + 12, 64, s_red);
	EXPECT_PIXEL(image, 64, 64, s_red);
	EXPECT_PIXEL(image, 64 + 22, 64, s_black);
}

TEST_F(ShapeRendererTest, OutlineThickerThanShapeFillsWithOutlineColour)
{
	const auto image{ render({ ax::Circle{
		.position = { 64, 64 }, .radius = 10, .fill = s_red,
		.outline = { .colour = s_blue, .thickness = 15 }, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 64, 64, s_blue);
	EXPECT_PIXEL(image, 64 + 8, 64, s_blue);
	EXPECT_PIXEL(image, 64 + 12, 64, s_black);
}

TEST_F(ShapeRendererTest, EllipseUsesBothRadiiAndRotation)
{
	const ax::Ellipse ellipse{ .position = { 64, 64 }, .radii = { 40, 15 }, .fill = s_red, .screenSpace = true };

	const auto image{ render({ ellipse }) };
	EXPECT_PIXEL(image, 64 + 37, 64, s_red);
	EXPECT_PIXEL(image, 64 - 37, 64, s_red);
	EXPECT_PIXEL(image, 64, 64 + 12, s_red);
	EXPECT_PIXEL(image, 64, 64 + 18, s_black);
	EXPECT_PIXEL(image, 64 + 43, 64, s_black);

	auto rotated{ ellipse };
	rotated.rotation = s_half_pi;
	const auto rotatedImage{ render({ rotated }) };
	EXPECT_PIXEL(rotatedImage, 64, 64 + 37, s_red);
	EXPECT_PIXEL(rotatedImage, 64 + 18, 64, s_black);
}

//
// Disks
//

TEST_F(ShapeRendererTest, DiskFillsBetweenItsRadiiAndAngles)
{
	// A ring: filled between the radii, empty in its hole and outside.
	const auto ring{ render({ ax::Disk{ .position = { 64, 64 }, .innerRadius = 20, .outerRadius = 40, .fill = s_red,
		.screenSpace = true } }) };
	EXPECT_PIXEL(ring, 64, 64, s_black);
	EXPECT_PIXEL(ring, 64 + 15, 64, s_black);
	EXPECT_PIXEL(ring, 64 + 30, 64, s_red);
	EXPECT_PIXEL(ring, 64, 64 - 30, s_red);
	EXPECT_PIXEL(ring, 64 - 30, 64, s_red);
	EXPECT_PIXEL(ring, 64 + 45, 64, s_black);

	// A quarter of it, from +x round to +y (clockwise on screen).
	const auto quarter{ render({ ax::Disk{ .position = { 64, 64 }, .innerRadius = 20, .outerRadius = 40, .startAngle = 0.0f,
		.endAngle = s_half_pi, .fill = s_red, .screenSpace = true } }) };
	EXPECT_PIXEL(quarter, 64 + 21, 64 + 21, s_red);
	EXPECT_PIXEL(quarter, 64 + 21, 64 - 21, s_black);
	EXPECT_PIXEL(quarter, 64 - 21, 64 + 21, s_black);
	EXPECT_PIXEL(quarter, 64 + 8, 64 + 8, s_black);

	// Turned a quarter: now from +y round to -x.
	const auto turned{ render({ ax::Disk{ .position = { 64, 64 }, .innerRadius = 20, .outerRadius = 40, .startAngle = 0.0f,
		.endAngle = s_half_pi, .fill = s_red, .rotation = s_half_pi, .screenSpace = true } }) };
	EXPECT_PIXEL(turned, 64 - 21, 64 + 21, s_red);
	EXPECT_PIXEL(turned, 64 + 21, 64 + 21, s_black);

	// No hole: a wedge from the centre, here three quarters (concave).
	const auto wedge{ render({ ax::Disk{ .position = { 64, 64 }, .outerRadius = 40, .startAngle = s_half_pi,
		.endAngle = 4.0f * s_half_pi, .fill = s_red, .screenSpace = true } }) };
	EXPECT_PIXEL(wedge, 64 - 20, 64 + 20, s_red);
	EXPECT_PIXEL(wedge, 64 - 20, 64 - 20, s_red);
	EXPECT_PIXEL(wedge, 64 + 20, 64 - 20, s_red);
	EXPECT_PIXEL(wedge, 64 + 20, 64 + 20, s_black);
}

TEST_F(ShapeRendererTest, DiskOutlineRunsRoundEveryEdge)
{
	// A ring's outline goes round its outside and its hole, with the fill between.
	const auto ring{ render({ ax::Disk{ .position = { 64, 64 }, .innerRadius = 20, .outerRadius = 44, .fill = s_red,
		.outline = { .colour = s_blue, .thickness = 4 }, .screenSpace = true } }) };
	EXPECT_PIXEL(ring, 64 + 42, 64, s_blue);
	EXPECT_PIXEL(ring, 64 + 22, 64, s_blue);
	EXPECT_PIXEL(ring, 64 + 32, 64, s_red);
	EXPECT_PIXEL(ring, 64 + 10, 64, s_black);

	// A slice's outline also runs along its straight sides.
	const auto slice{ render({ ax::Disk{ .position = { 64, 64 }, .innerRadius = 20, .outerRadius = 44, .startAngle = 0.0f,
		.endAngle = s_half_pi, .fill = s_red, .outline = { .colour = s_blue, .thickness = 4 }, .screenSpace = true } }) };
	EXPECT_PIXEL(slice, 64 + 32, 64 + 1.5f, s_blue);
	EXPECT_PIXEL(slice, 64 + 1.5f, 64 + 32, s_blue);
	EXPECT_PIXEL(slice, 64 + 22, 64 + 22, s_red);

	// An outline thicker than the ring covers it all.
	const auto covered{ render({ ax::Disk{ .position = { 64, 64 }, .innerRadius = 30, .outerRadius = 36, .fill = s_red,
		.outline = { .colour = s_blue, .thickness = 10 }, .screenSpace = true } }) };
	EXPECT_PIXEL(covered, 64 + 33, 64, s_blue);
	EXPECT_PIXEL(covered, 64 + 25, 64, s_black);
}

//
// Triangles and polygons
//

TEST_F(ShapeRendererTest, TriangleFillsBetweenPoints)
{
	const ax::Triangle triangle{ .position = { 20, 20 }, .points = { { { 0, 0 }, { 60, 0 }, { 0, 60 } } }, .fill = s_red, .screenSpace = true };
	const auto image{ render({ triangle }) };

	EXPECT_PIXEL(image, 25, 25, s_red);
	EXPECT_PIXEL(image, 70, 22, s_red);
	EXPECT_PIXEL(image, 22, 70, s_red);
	EXPECT_PIXEL(image, 55, 55, s_black);
	EXPECT_PIXEL(image, 18, 40, s_black);

	// Winding order does not matter.
	auto reversed{ triangle };
	std::swap(reversed.points[1], reversed.points[2]);
	EXPECT_EQ(render({ reversed }), image);
}

TEST_F(ShapeRendererTest, TriangleScalesAndRotatesAroundPosition)
{
	const ax::Triangle triangle{
		.position = { 64, 64 }, .points = { { { 0, 0 }, { 20, 0 }, { 0, 5 } } }, .scale = { 2, 2 },
		.fill = s_red, .screenSpace = true };

	const auto image{ render({ triangle }) };
	EXPECT_PIXEL(image, 74, 67, s_red);
	EXPECT_PIXEL(image, 61, 74, s_black);

	auto rotated{ triangle };
	rotated.rotation = s_half_pi;
	const auto rotatedImage{ render({ rotated }) };
	EXPECT_PIXEL(rotatedImage, 61, 74, s_red);
	EXPECT_PIXEL(rotatedImage, 74, 67, s_black);
}

TEST_F(ShapeRendererTest, ConcavePolygonLeavesNotchEmpty)
{
	const ax::Polygon polygon{
		.position = { 20, 20 },
		.points = { { 0, 0 }, { 60, 0 }, { 60, 20 }, { 20, 20 }, { 20, 60 }, { 0, 60 } },
		.fill = s_red, .screenSpace = true };

	const auto image{ render({ polygon }) };
	EXPECT_PIXEL(image, 30, 30, s_red);
	EXPECT_PIXEL(image, 75, 30, s_red);
	EXPECT_PIXEL(image, 30, 75, s_red);
	EXPECT_PIXEL(image, 60, 60, s_black);
	EXPECT_PIXEL(image, 45, 45, s_black);

	auto reversed{ polygon };
	std::reverse(reversed.points.begin(), reversed.points.end());
	EXPECT_EQ(render({ reversed }), image);
}

TEST_F(ShapeRendererTest, ConcavePolygonOutline)
{
	const auto image{ render({ ax::Polygon{
		.position = { 20, 20 },
		.points = { { 0, 0 }, { 60, 0 }, { 60, 20 }, { 20, 20 }, { 20, 60 }, { 0, 60 } },
		.fill = s_red, .outline = { .colour = s_blue, .thickness = 4 }, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 21, 50, s_blue);
	EXPECT_PIXEL(image, 50, 21, s_blue);
	EXPECT_PIXEL(image, 38, 50, s_blue); // inner edge of the vertical arm
	EXPECT_PIXEL(image, 50, 38, s_blue); // inner edge of the horizontal arm
	EXPECT_PIXEL(image, 30, 30, s_red);
	EXPECT_PIXEL(image, 30, 70, s_red);
	EXPECT_PIXEL(image, 60, 60, s_black);
}

//
// Lines
//

TEST_F(ShapeRendererTest, LineButtCapEndsAtEndPoints)
{
	const auto image{ render({ ax::Line{
		.start = { 40, 64 }, .end = { 88, 64 }, .thickness = 16, .cap = ax::LineCap::Butt, .fill = s_red, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 64, 64, s_red);
	EXPECT_PIXEL(image, 40, 57, s_red);
	EXPECT_PIXEL(image, 87, 71, s_red);
	EXPECT_PIXEL(image, 36, 64, s_black);
	EXPECT_PIXEL(image, 92, 64, s_black);
	EXPECT_PIXEL(image, 64, 74, s_black);
}

TEST_F(ShapeRendererTest, LineSquareCapExtendsByHalfThickness)
{
	const auto image{ render({ ax::Line{
		.start = { 40, 64 }, .end = { 88, 64 }, .thickness = 16, .cap = ax::LineCap::Square, .fill = s_red, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 36, 64, s_red);
	EXPECT_PIXEL(image, 92, 64, s_red);
	EXPECT_PIXEL(image, 33, 57, s_red);
	EXPECT_PIXEL(image, 94, 70, s_red);
	EXPECT_PIXEL(image, 30, 64, s_black);
	EXPECT_PIXEL(image, 97, 64, s_black);
}

TEST_F(ShapeRendererTest, LineRoundCapIsSemicircle)
{
	const auto image{ render({ ax::Line{
		.start = { 40, 64 }, .end = { 88, 64 }, .thickness = 16, .cap = ax::LineCap::Round, .fill = s_red, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 36, 64, s_red);
	EXPECT_PIXEL(image, 33, 64, s_red);
	EXPECT_PIXEL(image, 94, 64, s_red);
	EXPECT_PIXEL(image, 33, 57, s_black); // square corner is cut off
	EXPECT_PIXEL(image, 94, 70, s_black);
	EXPECT_PIXEL(image, 30, 64, s_black);
}

TEST_F(ShapeRendererTest, LineRotatesAroundMidpointWithOutline)
{
	const auto image{ render({ ax::Line{
		.start = { 40, 64 }, .end = { 88, 64 }, .thickness = 16, .fill = s_red,
		.outline = { .colour = s_blue, .thickness = 3 }, .rotation = s_half_pi, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 64, 44, s_red);
	EXPECT_PIXEL(image, 64, 84, s_red);
	EXPECT_PIXEL(image, 57, 64, s_blue);
	EXPECT_PIXEL(image, 70, 64, s_blue);
	EXPECT_PIXEL(image, 64, 41, s_blue);
	EXPECT_PIXEL(image, 44, 64, s_black);
	EXPECT_PIXEL(image, 64, 36, s_black);
}

TEST_F(ShapeRendererTest, ZeroLengthLineCaps)
{
	const ax::Line dot{ .start = { 64, 64 }, .end = { 64, 64 }, .thickness = 16, .fill = s_red, .screenSpace = true };

	auto butt{ dot };
	EXPECT_PIXEL(render({ butt }), 64, 64, s_black);

	auto square{ dot };
	square.cap = ax::LineCap::Square;
	const auto squareImage{ render({ square }) };
	EXPECT_PIXEL(squareImage, 64, 64, s_red);
	EXPECT_PIXEL(squareImage, 57, 57, s_red);

	auto round{ dot };
	round.cap = ax::LineCap::Round;
	const auto roundImage{ render({ round }) };
	EXPECT_PIXEL(roundImage, 64, 64, s_red);
	EXPECT_PIXEL(roundImage, 57, 57, s_black);
}

//
// Ordering and blending
//

TEST_F(ShapeRendererTest, HigherZDrawsOnTopRegardlessOfSubmissionOrder)
{
	const ax::Rectangle red{ .position = { 20, 20 }, .size = { 60, 60 }, .fill = s_red, .z = 5, .screenSpace = true };
	const ax::Rectangle blue{ .position = { 50, 50 }, .size = { 60, 60 }, .fill = s_blue, .z = 1, .screenSpace = true };

	const auto image{ render({ red, blue }) };
	EXPECT_PIXEL(image, 65, 65, s_red);
	EXPECT_PIXEL(image, 100, 100, s_blue);
	EXPECT_EQ(render({ blue, red }), image);
}

TEST_F(ShapeRendererTest, EqualZUsesSubmissionOrder)
{
	const ax::Rectangle red{ .position = { 20, 20 }, .size = { 60, 60 }, .fill = s_red, .screenSpace = true };
	const ax::Rectangle blue{ .position = { 50, 50 }, .size = { 60, 60 }, .fill = s_blue, .screenSpace = true };

	EXPECT_PIXEL(render({ red, blue }), 65, 65, s_blue);
	EXPECT_PIXEL(render({ blue, red }), 65, 65, s_red);
}

TEST_F(ShapeRendererTest, ZIsRespectedAcrossSeparateDrawCalls)
{
	const ax::Rectangle red{ .position = { 20, 20 }, .size = { 60, 60 }, .fill = s_red, .z = 2, .screenSpace = true };
	const ax::Rectangle blue{ .position = { 50, 50 }, .size = { 60, 60 }, .fill = s_blue, .z = 1, .screenSpace = true };

	const auto image{ render(std::vector<ax::ShapeList>{ { red }, { blue } }) };
	EXPECT_PIXEL(image, 65, 65, s_red);
	EXPECT_PIXEL(image, 100, 100, s_blue);
}

TEST_F(ShapeRendererTest, TranslucentFillBlendsOverOpaque)
{
	const ax::Rectangle blue{ .position = { 0, 0 }, .size = { 128, 128 }, .fill = s_blue, .z = 0, .screenSpace = true };
	const ax::Rectangle red{ .position = { 32, 32 }, .size = { 64, 64 }, .fill = { 1, 0, 0, 0.5f }, .z = 1, .screenSpace = true };

	const Pixel expected{ 128, 0, 127, 255 };
	EXPECT_PIXEL_NEAR(render({ blue, red }), 64, 64, expected, 2);
	// Translucent shapes blend over opaque ones even when submitted first.
	const auto image{ render({ red, blue }) };
	EXPECT_PIXEL_NEAR(image, 64, 64, expected, 2);
	EXPECT_PIXEL(image, 10, 10, s_blue);
}

TEST_F(ShapeRendererTest, TranslucentOverlayDoesNotOccludeLaterLowerZDraws)
{
	const ax::Rectangle blue{ .position = { 0, 0 }, .size = { 128, 128 }, .fill = s_blue, .z = 1, .screenSpace = true };
	const ax::Rectangle overlay{ .position = { 0, 0 }, .size = { 128, 128 }, .fill = { 0, 0, 0, 0.5f }, .z = 1000, .screenSpace = true };
	const ax::Rectangle red{ .position = { 32, 32 }, .size = { 64, 64 }, .fill = s_red, .z = 2, .screenSpace = true };

	const auto image{ render(std::vector<ax::ShapeList>{ { blue }, { overlay }, { red } }) };
	EXPECT_PIXEL(image, 64, 64, s_red);
	EXPECT_PIXEL_NEAR(image, 10, 10, (Pixel{ 0, 0, 127, 255 }), 2);
}

TEST_F(ShapeRendererTest, TranslucentShapesBlendInZOrder)
{
	const ax::Rectangle green{ .position = { 32, 32 }, .size = { 64, 64 }, .fill = { 0, 1, 0, 0.5f }, .z = 2, .screenSpace = true };
	const ax::Rectangle red{ .position = { 32, 32 }, .size = { 64, 64 }, .fill = { 1, 0, 0, 0.5f }, .z = 1, .screenSpace = true };

	const auto image{ render({ green, red }) };
	// Red over black, then green over that.
	EXPECT_PIXEL_NEAR(image, 64, 64, (Pixel{ 64, 128, 0, 255 }), 2);
	EXPECT_EQ(render({ red, green }), image);
}

TEST_F(ShapeRendererTest, TransparentFillDrawsOnlyOutline)
{
	const auto image{ render({
		ax::Rectangle{ .position = { 0, 0 }, .size = { 128, 128 }, .fill = s_red, .screenSpace = true },
		ax::Rectangle{ .position = { 32, 32 }, .size = { 64, 64 }, .fill = s_transparent,
			.outline = { .colour = s_blue, .thickness = 4 }, .z = 1, .screenSpace = true } }) };

	EXPECT_PIXEL(image, 33, 64, s_blue);
	EXPECT_PIXEL(image, 64, 64, s_red);
	EXPECT_PIXEL(image, 10, 10, s_red);
}

//
// Coordinate spaces
//

TEST_F(ShapeRendererTest, WorldSpaceShapesFollowCamera)
{
	const ax::Rectangle world{ .position = { -10, -10 }, .size = { 20, 20 }, .fill = s_red };
	const ax::Rectangle ui{ .position = { 0, 0 }, .size = { 8, 8 }, .fill = s_green, .screenSpace = true };

	auto view{ screen_view() };
	const auto centred{ render({ world, ui }, view) };
	EXPECT_PIXEL(centred, 64, 64, s_red);
	EXPECT_PIXEL(centred, 56, 64, s_red);
	EXPECT_PIXEL(centred, 76, 64, s_black);
	EXPECT_PIXEL(centred, 2, 2, s_green);

	view.cameraPosition = { 30, 0 };
	const auto panned{ render({ world, ui }, view) };
	EXPECT_PIXEL(panned, 34, 64, s_red);
	EXPECT_PIXEL(panned, 64, 64, s_black);
	EXPECT_PIXEL(panned, 2, 2, s_green);

	view.cameraPosition = { 0, 0 };
	view.zoom = 2.0f;
	const auto zoomed{ render({ world, ui }, view) };
	EXPECT_PIXEL(zoomed, 64 + 17, 64, s_red);
	EXPECT_PIXEL(zoomed, 64 + 22, 64, s_black);
	EXPECT_PIXEL(zoomed, 2, 2, s_green);
	EXPECT_PIXEL(zoomed, 10, 10, s_black);
}

//
// Batching, consistency and robustness
//

TEST_F(ShapeRendererTest, EachDrawCallIsBatched)
{
	ax::ShapeList opaque;
	for (int i = 0; i < 100; ++i)
		opaque.push_back(ax::Circle{ .position = { static_cast<float>(i), 64 }, .radius = 4, .fill = s_red, .screenSpace = true });

	render(opaque);
	EXPECT_EQ(ax::ShapeRenderer::last_draw_stats().drawCalls, 1u);

	auto mixed{ opaque };
	for (int i = 0; i < 100; ++i)
		mixed.push_back(ax::Rectangle{ .position = { static_cast<float>(i), 10 }, .size = { 4, 4 }, .fill = { 0, 1, 0, 0.5f }, .screenSpace = true });
	render(mixed);
	EXPECT_EQ(ax::ShapeRenderer::last_draw_stats().drawCalls, 2u);

	render(ax::ShapeList{});
	EXPECT_EQ(ax::ShapeRenderer::last_draw_stats().drawCalls, 0u);
}

TEST_F(ShapeRendererTest, MultipleDrawCallsInOnePassAreAllRendered)
{
	std::vector<ax::ShapeList> calls;
	for (int i = 0; i < 8; ++i)
		calls.push_back({ ax::Rectangle{ .position = { 16.0f * static_cast<float>(i), 0 }, .size = { 16, 16 }, .fill = i % 2 ? s_red : s_green, .screenSpace = true } });

	const auto image{ render(calls) };
	for (int i = 0; i < 8; ++i)
		EXPECT_PIXEL(image, 16.0f * static_cast<float>(i) + 8.0f, 8.0f, i % 2 ? s_red : s_green) << "draw call " << i;
	EXPECT_PIXEL(image, 64, 32, s_black);
}

TEST_F(ShapeRendererTest, LargeBatchesAreSplitToFitBufferLimits)
{
	ax::ShapeList shapes;
	shapes.push_back(ax::Rectangle{ .position = { 0, 0 }, .size = { 16, 16 }, .fill = s_red, .screenSpace = true });
	for (int i = 0; i < 20000; ++i)
		shapes.push_back(ax::Circle{ .position = { 64, 64 }, .radius = 4, .fill = s_blue, .screenSpace = true, .segments = 128 });
	shapes.push_back(ax::Rectangle{ .position = { 112, 112 }, .size = { 16, 16 }, .fill = s_green, .screenSpace = true });

	const auto image{ render(shapes) };
	EXPECT_GT(ax::ShapeRenderer::last_draw_stats().drawCalls, 1u);
	EXPECT_PIXEL(image, 8, 8, s_red);
	EXPECT_PIXEL(image, 64, 64, s_blue);
	EXPECT_PIXEL(image, 120, 120, s_green);
}

TEST_F(ShapeRendererTest, RenderingIsDeterministic)
{
	const ax::ShapeList scene{
		ax::Rectangle{ .position = { 10, 10 }, .size = { 50, 30 }, .cornerRadius = 6, .fill = s_red, .outline = { s_blue, 2 }, .rotation = 0.3f, .z = 1, .screenSpace = true },
		ax::Circle{ .position = { 80, 40 }, .radius = 25, .fill = { 0, 1, 0, 0.6f }, .outline = { s_red, 3 }, .z = 2, .screenSpace = true },
		ax::Ellipse{ .position = { 40, 90 }, .radii = { 30, 12 }, .fill = s_blue, .rotation = -0.7f, .screenSpace = true },
		ax::Triangle{ .position = { 90, 90 }, .points = { { { -20, 20 }, { 20, 20 }, { 0, -20 } } }, .fill = { 1, 1, 0, 1 }, .outline = { s_black, 2 }, .rotation = 1.0f, .z = 3, .screenSpace = true },
		ax::Line{ .start = { 5, 120 }, .end = { 120, 5 }, .thickness = 5, .cap = ax::LineCap::Round, .fill = { 1, 1, 1, 0.8f }, .z = 4, .screenSpace = true },
		ax::Polygon{ .position = { 64, 64 }, .points = { { 0, -15 }, { 5, -5 }, { 15, 0 }, { 5, 5 }, { 0, 15 }, { -5, 5 }, { -15, 0 }, { -5, -5 } }, .fill = { 1, 0, 1, 1 }, .z = 5, .screenSpace = true },
	};

	const auto first{ render(scene) };
	EXPECT_EQ(render(scene), first);
	EXPECT_EQ(render(scene), first);

	// Distinct, opaque z values make the result independent of how shapes are split across calls.
	ax::ShapeList opaque;
	for (int i = 0; i < 6; ++i)
		opaque.push_back(ax::Circle{ .position = { 20.0f + 15.0f * static_cast<float>(i), 64 }, .radius = 18, .fill = i % 2 ? s_red : s_blue, .z = static_cast<float>(i % 3), .screenSpace = true });
	const auto batched{ render(opaque) };
	std::vector<ax::ShapeList> separate;
	for (const auto& shape : opaque)
		separate.push_back({ shape });
	EXPECT_EQ(render(separate), batched);
}

TEST_F(ShapeRendererTest, DegenerateShapesDrawNothing)
{
	const auto image{ render({
		ax::Rectangle{ .position = { 10, 10 }, .size = { 0, 20 }, .fill = s_red, .screenSpace = true },
		ax::Circle{ .position = { 30, 30 }, .radius = 0, .fill = s_red, .screenSpace = true },
		ax::Line{ .start = { 50, 50 }, .end = { 50, 50 }, .thickness = 4, .fill = s_red, .screenSpace = true },
		ax::Line{ .start = { 50, 50 }, .end = { 80, 50 }, .thickness = 0, .fill = s_red, .screenSpace = true },
		ax::Polygon{ .position = { 60, 60 }, .points = { { 0, 0 }, { 10, 10 } }, .fill = s_red, .screenSpace = true },
		ax::Polygon{ .position = { 60, 60 }, .points = { { 0, 0 }, { 10, 10 }, { 20, 20 } }, .fill = s_red, .screenSpace = true },
		ax::Triangle{ .position = { 60, 60 }, .fill = s_red, .screenSpace = true },
		ax::Rectangle{ .position = { 10, 10 }, .size = { 20, 20 }, .fill = s_transparent, .screenSpace = true },
	}) };

	EXPECT_EQ(ax::ShapeRenderer::last_draw_stats().indices, 0u);
	EXPECT_TRUE(std::all_of(image.rgba.begin(), image.rgba.end(), [i = 0](std::uint8_t v) mutable { return (i++ % 4 == 3) ? v == 255 : v == 0; }));
}

TEST_F(ShapeRendererTest, DrawWithoutViewLogsError)
{
	testlog::LogCapture::instance().expect_total_error_count(1);

	auto encoder{ s_device.CreateCommandEncoder() };
	wgpu::RenderPassDescriptor passDesc{};
	wgpu::TextureDescriptor desc{};
	desc.size = { 4, 4 };
	desc.format = s_config.colourFormat;
	desc.sampleCount = s_config.sampleCount;
	desc.usage = wgpu::TextureUsage::RenderAttachment;
	const auto texture{ s_device.CreateTexture(&desc) };
	wgpu::RenderPassColorAttachment colour{};
	colour.view = texture.CreateView();
	colour.loadOp = wgpu::LoadOp::Clear;
	colour.storeOp = wgpu::StoreOp::Store;
	passDesc.colorAttachmentCount = 1;
	passDesc.colorAttachments = &colour;
	auto pass{ encoder.BeginRenderPass(&passDesc) };
	ax::ShapeRenderer::draw(pass, { ax::Circle{ .radius = 4 } });
	pass.End();

	EXPECT_EQ(ax::ShapeRenderer::last_draw_stats().drawCalls, 0u);
	EXPECT_LOG_CONTAINS("begin_frame");
}

//
// Lua bindings
//

namespace
{
	sol::state make_lua_state()
	{
		sol::state state;
		state.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table);
		ax::lua::bindings::setup_vector_bindings(state);
		state["shapes"] = ax::lua::bindings::create_shape_table(state);
		return state;
	}

	sol::protected_function load_lua(sol::state& state, const char* code)
	{
		auto result{ state.safe_script(code, sol::script_pass_on_error) };
		if (!result.valid())
		{
			const sol::error error = result;
			ADD_FAILURE() << error.what();
			return {};
		}
		return result.get<sol::protected_function>();
	}

	void call_lua(const sol::protected_function& fn, wgpu::RenderPassEncoder& pass)
	{
		// Mirrors how app.window.on_render passes the pass to Lua.
		const auto result{ fn(pass) };
		if (!result.valid())
		{
			const sol::error error = result;
			ADD_FAILURE() << error.what();
		}
	}
}

TEST(WindowUpdates, CommandsPrecedeSimulationAndResultsWithinEveryCatchUpTick)
{
	if (!ax::setup_glfw()) GTEST_SKIP() << "GLFW unavailable";
	struct Cleanup { ~Cleanup() { ax::teardown_glfw(); } } cleanup;
	glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
	ax::Window window({ .width = 128, .height = 128, .title = "Update ordering test" });
	ASSERT_NE(window.glfw_handle(), nullptr);
	std::vector<int> order{};
	bool inputEdge{ true };
	int commands{}, simulatedCommands{}, results{}, uiCommands{}, simulatedUiCommands{};
	// Register in reverse phase order to detect accidental subscription-order dependence.
	window.get_post_update_event_handler().subscribe([&](const ax::WindowUpdateEvent&)
	{
		order.push_back(3);
		results = simulatedCommands;
	});
	window.get_simulation_event_handler().subscribe([&](const ax::WindowUpdateEvent& event)
	{
		order.push_back(2);
		EXPECT_DOUBLE_EQ(event.delta, 1.0 / 60.0);
		simulatedCommands = commands;
		simulatedUiCommands = uiCommands;
	});
	window.get_prepare_frame_event_handler().subscribe([&](const ax::WindowPreRenderEvent& event)
	{
		order.push_back(4);
		EXPECT_DOUBLE_EQ(event.delta, 1.0 / 30.0);
		++uiCommands;
	});
	window.get_update_event_handler().subscribe([&](const ax::WindowUpdateEvent&)
	{
		order.push_back(1);
		if (inputEdge) { ++commands; inputEdge = false; }
	});
	for (int tick{}; tick < 2; ++tick) ax::WindowTestAccess::tick(window, 1.0 / 60.0);
	ax::WindowTestAccess::tick(window, 1.0 / 60.0, 1.0 / 30.0);
	EXPECT_EQ(order, (std::vector<int>{ 1, 2, 3, 1, 2, 3, 1, 4, 2, 3 }));
	EXPECT_EQ(commands, 1);
	EXPECT_EQ(results, 1);
	EXPECT_EQ(simulatedUiCommands, 1);
}

TEST(WindowUpdates, SlowRenderingRunsSeveralFixedUpdatesPerFrame)
{
	if (!ax::setup_glfw()) GTEST_SKIP() << "GLFW unavailable";
	struct Cleanup { ~Cleanup() { ax::teardown_glfw(); } } cleanup;
	glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
	const auto originalPath{ std::filesystem::current_path() };
	auto projectPath{ originalPath };
	while (!std::filesystem::exists(projectPath / "shaders" / "basic_shader.wgsl") && projectPath.has_parent_path())
		projectPath = projectPath.parent_path();
	ASSERT_TRUE(std::filesystem::exists(projectPath / "shaders" / "basic_shader.wgsl"));
	struct RestorePath
	{
		std::filesystem::path path;
		~RestorePath() { std::filesystem::current_path(path); }
	} restorePath{ originalPath };
	std::filesystem::current_path(projectPath);
	ax::Window window({ .width = 128, .height = 128, .title = "Slow rendering test", .vsync = false });
	ASSERT_NE(window.glfw_handle(), nullptr);
	if (!window.init_webgpu(wgpu::BackendType::D3D12)) GTEST_SKIP() << "No D3D12 device";
	ASSERT_TRUE(window.init_imgui());
	window.set_fixed_update_rate(60.0);
	std::uint64_t previousRenderedUpdate{};
	window.get_update_event_handler().subscribe([&](const ax::WindowUpdateEvent& event)
	{
		EXPECT_DOUBLE_EQ(event.delta, 1.0 / 60.0);
		if (window.loop_statistics().frames >= 30) glfwSetWindowShouldClose(window.glfw_handle(), GLFW_TRUE);
	});
	window.get_render_event_handler().subscribe([&](const ax::WindowRenderEvent&)
	{
		EXPECT_GT(window.loop_statistics().updates, previousRenderedUpdate);
		previousRenderedUpdate = window.loop_statistics().updates;
		std::this_thread::sleep_for(std::chrono::milliseconds{ 35 });
	});
	window.run_loop();
	const auto& stats{ window.loop_statistics() };
	EXPECT_EQ(stats.frames, 30u);
	EXPECT_GT(stats.updates, stats.frames * 2);
	EXPECT_GT(stats.catchUpTicks, 0u);
	EXPECT_LE(stats.updates, stats.activeSeconds * 60.0 + 1.0);
	EXPECT_LE(stats.renderedUpdate, stats.updates);
	std::cout << "Slow render: " << stats.updates / stats.activeSeconds << " updates/s, "
		<< stats.frames / stats.activeSeconds << " frames/s, " << stats.discardedSeconds << " discarded seconds\n";
}

TEST_F(ShapeRendererTest, LuaShapeListMatchesNativeShapes)
{
	const ax::ShapeList native{
		ax::Rectangle{ .position = { 8, 8 }, .size = { 48, 32 }, .cornerRadius = 6, .fill = s_red,
			.outline = { .colour = s_blue, .thickness = 3 }, .rotation = 0.3f, .z = 1, .screenSpace = true },
		ax::Circle{ .position = { 90, 30 }, .radius = 20, .fill = s_green, .z = 2, .screenSpace = true },
		ax::Ellipse{ .position = { 30, 90 }, .radii = { 24, 12 }, .fill = { 1, 1, 0, 0.5f }, .rotation = -0.4f, .z = 3, .screenSpace = true },
		ax::Triangle{ .position = { 90, 90 }, .points = { glm::vec2{ 0, -20 }, { 20, 20 }, { -20, 20 } }, .scale = { 0.8f, 0.8f },
			.fill = s_blue, .outline = { .colour = s_red, .thickness = 2 }, .z = 4, .screenSpace = true },
		ax::Polygon{ .position = { 64, 64 }, .points = { { -10, -10 }, { 10, -10 }, { 0, 0 }, { 10, 10 }, { -10, 10 } },
			.fill = { 1, 0, 1, 1 }, .z = 5, .screenSpace = true },
		ax::Line{ .start = { 10, 120 }, .end = { 118, 70 }, .thickness = 6, .cap = ax::LineCap::Round,
			.fill = { 0, 1, 1, 1 }, .z = 6, .screenSpace = true },
		ax::Disk{ .position = { 100, 100 }, .innerRadius = 6, .outerRadius = 14, .startAngle = 0.5f, .endAngle = 4.0f,
			.fill = { 1, 0.5f, 0, 1 }, .outline = { .colour = s_blue, .thickness = 2 }, .z = 7, .screenSpace = true },
	};

	auto state{ make_lua_state() };
	const auto draw{ load_lua(state, R"(
		local list = shapes.list()
		list:add({ type = "rectangle", position = vec2:new(8, 8), size = { 48, 32 }, corner_radius = 6, fill = { 1, 0, 0 },
			outline = { colour = vec4:new(0, 0, 1, 1), thickness = 3 }, rotation = 0.3, z = 1, screen_space = true })
		list:add({ type = "circle", x = 90, y = 30, radius = 20, fill = { r = 0, g = 1, b = 0 }, z = 2, screen_space = true })
		list:add({ type = "ellipse", position = { x = 30, y = 90 }, rx = 24, ry = 12, fill = { 1, 1, 0, 0.5 }, rotation = -0.4, z = 3, screen_space = true })
		list:add({ type = "triangle", position = { 90, 90 }, points = { { 0, -20 }, { 20, 20 }, { -20, 20 } }, scale = 0.8,
			fill = { 0, 0, 1 }, outline = { color = { 1, 0, 0 }, thickness = 2 }, z = 4, screen_space = true })
		list:add({ type = "polygon", position = { 64, 64 }, points = { { -10, -10 }, { 10, -10 }, { 0, 0 }, { 10, 10 }, { -10, 10 } },
			fill = { 1, 0, 1 }, z = 5, screen_space = true })
		list:add({ type = "line", start = { 10, 120 }, finish = { 118, 70 }, thickness = 6, cap = shapes.cap.round,
			fill = { 0, 1, 1 }, z = 6, screen_space = true })
		list:add({ type = "disk", x = 100, y = 100, inner_radius = 6, outer_radius = 14, start_angle = 0.5, end_angle = 4,
			fill = { 1, 0.5, 0 }, outline = { colour = { 0, 0, 1 }, thickness = 2 }, z = 7, screen_space = true })
		assert(#list == 7)
		return function(pass) shapes.draw(pass, list) end
	)") };
	ASSERT_TRUE(draw.valid());

	const auto expected{ render(native) };
	const auto actual{ render_pass([&draw](wgpu::RenderPassEncoder& pass) { call_lua(draw, pass); }) };
	EXPECT_EQ(actual, expected);
	EXPECT_EQ(ax::ShapeRenderer::last_draw_stats().drawCalls, 2u);
}

TEST_F(ShapeRendererTest, LuaImmediateTablesAreBatchedPerCall)
{
	auto state{ make_lua_state() };
	const auto draw{ load_lua(state, R"(
		return function(pass)
			shapes.draw(pass, {
				{ type = "rect", x = 32, y = 32, width = 64, height = 32, fill = { 1, 0, 0 }, screen_space = true },
				{ type = "circle", position = { 64, 96 }, radius = 10, fill = { 0, 1, 0 }, z = 1, screen_space = true },
			})
			local stats = shapes.stats()
			assert(stats.draw_calls == 1 and stats.vertices > 0 and stats.indices > 0)
			shapes.draw(pass, { type = "line", x1 = 0, y1 = 10, x2 = 127, y2 = 10, thickness = 4, fill = { 0, 0, 1 }, screen_space = true })
		end
	)") };
	ASSERT_TRUE(draw.valid());

	const auto image{ render_pass([&draw](wgpu::RenderPassEncoder& pass) { call_lua(draw, pass); }) };
	EXPECT_PIXEL(image, 64, 48, s_red);
	EXPECT_PIXEL(image, 64, 96, s_green);
	EXPECT_PIXEL(image, 64, 10, s_blue);
	EXPECT_PIXEL(image, 64, 20, s_black);
}

TEST_F(ShapeRendererTest, LuaShapeListSettersUpdateShapes)
{
	auto state{ make_lua_state() };
	const auto draw{ load_lua(state, R"(
		local list = shapes.list()
		local rect = list:add({ type = "rectangle", x = 0, y = 0, width = 20, height = 20, fill = { 1, 0, 0 }, screen_space = true })
		local line = list:add({ type = "line", start = { 0, 0 }, ["end"] = { 20, 0 }, thickness = 4, fill = { 1, 1, 1 }, screen_space = true })
		local gone = list:add({ type = "circle", x = 100, y = 100, radius = 10, fill = { 1, 1, 1 }, screen_space = true })

		list:set_position(rect, 54, 54)
		list:set_fill(rect, 0, 0, 1)
		list:set_outline(rect, 2, 0, 1, 0)
		list:set_z(rect, 1)
		list:set_position(line, 10, 110)
		local x, y = list:get_position(line)
		assert(x == 10 and y == 110)
		list:remove(gone)
		assert(list:size() == 2)
		return function(pass) shapes.draw(pass, list) end
	)") };
	ASSERT_TRUE(draw.valid());

	const auto image{ render_pass([&draw](wgpu::RenderPassEncoder& pass) { call_lua(draw, pass); }) };
	EXPECT_PIXEL(image, 64, 64, s_blue);
	EXPECT_PIXEL(image, 55, 64, s_green);
	EXPECT_PIXEL(image, 20, 110, glm::vec4(1.0f));
	EXPECT_PIXEL(image, 20, 120, s_black);
	EXPECT_PIXEL(image, 100, 100, s_black);
}

TEST_F(ShapeRendererTest, LuaDebugShapesDrawOnFlush)
{
	ax::DebugShapes::clear();
	auto state{ make_lua_state() };
	const auto draw{ load_lua(state, R"(
		return function(pass)
			pass.debug_rect_fill(16, 16, 32, 32, { 1, 0, 0 })
			pass.debug_rect_outline(64, 16, 48, 48, { 0, 1, 0 }, 4)
			pass:debug_line(0, 100, 127, 100, { 0, 0, 1 }, 4)
		end
	)") };
	ASSERT_TRUE(draw.valid());

	const auto image{ render_pass([&draw](wgpu::RenderPassEncoder& pass)
		{
			call_lua(draw, pass);
			// Debug shapes go on top of shapes drawn with a lower z.
			ax::ShapeRenderer::draw(pass, { ax::Rectangle{ .position = { 0, 0 }, .size = { 24, 24 }, .fill = s_blue, .z = 10 } });
			ax::DebugShapes::flush(pass);
		}, { .viewport = glm::vec2{ s_size }, .cameraPosition = glm::vec2{ s_size * 0.5f } }) };
	EXPECT_TRUE(ax::DebugShapes::queued().empty());
	EXPECT_EQ(ax::ShapeRenderer::last_draw_stats().drawCalls, 1u);

	EXPECT_PIXEL(image, 32, 32, s_red);
	EXPECT_PIXEL(image, 20, 20, s_red);
	EXPECT_PIXEL(image, 8, 8, s_blue);
	EXPECT_PIXEL(image, 66, 40, s_green);
	EXPECT_PIXEL(image, 88, 40, s_black);
	EXPECT_PIXEL(image, 64, 100, s_blue);
	EXPECT_PIXEL(image, 64, 90, s_black);
}

class WindowPendingDrawTest : public ShapeRendererTest
{
};

TEST_F(WindowPendingDrawTest, ConcurrentTargetBatchesStayIsolated)
{
	auto app{ ax::Application::from_embedded({}, ax::EmbeddedResourceLayout{}) };
	app.textures().set_device(s_device);

	const auto suffix{ std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) };
	std::vector<std::unique_ptr<ax::Texture>> targets{};
	for (std::size_t i{}; i < 4; ++i)
	{
		targets.push_back(app.textures().create_temporary(
			"concurrent_target_" + suffix + "_" + std::to_string(i), {},
			static_cast<float>(s_size), static_cast<float>(s_size)));
		ASSERT_NE(targets.back(), nullptr);
	}

	if (!ax::setup_glfw())
		GTEST_SKIP() << "GLFW could not create a hidden test window";
	struct GlfwGuard
	{
		~GlfwGuard() { ax::teardown_glfw(); }
	} glfwGuard;
	glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);

	ax::Window window({ .width = s_size, .height = s_size, .title = "AxEng concurrent render queue test" });
	ASSERT_NE(window.glfw_handle(), nullptr);
	ax::WindowTestAccess::initialize(window, s_device);

	constexpr std::size_t s_batches_per_thread{ 16 };
	std::array<std::thread, 4> workers{};
	std::array<bool, 4> submitted{};
	for (std::size_t worker{}; worker < workers.size(); ++worker)
	{
		workers[worker] = std::thread([&, worker]
		{
			for (std::size_t i{}; i < s_batches_per_thread; ++i)
			{
				ax::Window::PendingDrawBatch batch{};
				batch.target = targets[worker].get();
				batch.shapes.push_back(ax::Rectangle{
					.position = { static_cast<float>(worker), static_cast<float>(i) },
					.size = { 1.0f, 1.0f },
					.fill = s_red,
				});
				if (!window.submit_pending_draw_batch(std::move(batch)))
					return;
			}
			submitted[worker] = true;
		});
	}
	for (auto& worker : workers)
		worker.join();

	for (const auto complete : submitted)
		EXPECT_TRUE(complete);
	ASSERT_EQ(ax::WindowTestAccess::batch_count(window), workers.size() * s_batches_per_thread);
	for (std::size_t i{}; i < ax::WindowTestAccess::batch_count(window); ++i)
	{
		const auto targetIndex{ static_cast<std::size_t>(ax::WindowTestAccess::batch_shape_x(window, i)) };
		ASSERT_LT(targetIndex, targets.size());
		EXPECT_TRUE(ax::WindowTestAccess::batch_targets(window, i, targets[targetIndex].get()));
		EXPECT_EQ(ax::WindowTestAccess::batch_shape_count(window, i), 1u);
	}
}

TEST_F(WindowPendingDrawTest, TemporaryRenderTargetFlushesShapesAndSpritesAndSavesGoldenPng)
{
	auto app{ ax::Application::from_embedded({}, ax::EmbeddedResourceLayout{}) };
	app.textures().set_device(s_device);

	const auto suffix{ std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) };
	auto target{ app.textures().create_temporary("pending_target_" + suffix, {}, static_cast<float>(s_size), static_cast<float>(s_size)) };
	ASSERT_NE(target, nullptr);
	EXPECT_EQ(target->width(), s_size);
	EXPECT_EQ(target->height(), s_size);
	EXPECT_NE(target->view(), nullptr);

	std::vector<std::uint8_t> sourcePixels(4 * 4 * 4);
	for (std::size_t i{ 0 }; i < sourcePixels.size(); i += 4)
	{
		sourcePixels[i + 1] = 255;
		sourcePixels[i + 3] = 255;
	}
	auto source{ app.textures().create_temporary("pending_source_" + suffix, std::move(sourcePixels), 4.0f, 4.0f) };
	ASSERT_NE(source, nullptr);

	auto screenTarget{ app.textures().create_temporary("pending_screen_" + suffix, {}, static_cast<float>(s_size), static_cast<float>(s_size)) };
	ASSERT_NE(screenTarget, nullptr);

	if (!ax::setup_glfw())
		GTEST_SKIP() << "GLFW could not create a hidden test window";
	struct GlfwGuard
	{
		~GlfwGuard() { ax::teardown_glfw(); }
	} glfwGuard;
	glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);

	ax::Window window({ .width = s_size, .height = s_size, .title = "AxEng pending draw test" });
	ASSERT_NE(window.glfw_handle(), nullptr);
	ax::WindowTestAccess::initialize(window, s_device);

	ax::Window::PendingDrawBatch targetBatch{};
	targetBatch.target = target.get();
	ax::SpriteDefinition sourceSprite{};
	sourceSprite.tex = source.get();
	sourceSprite.gpuData.pos = { 8.0f, 8.0f };
	sourceSprite.gpuData.region = { 0.0f, 0.0f, 4.0f, 4.0f };
	sourceSprite.gpuData.useRegion = 1;
	sourceSprite.gpuData.screenSpace = 1;
	sourceSprite.gpuData.clipRect = { 10.0f, 10.0f, 12.0f, 12.0f };
	targetBatch.textures.push_back(std::move(sourceSprite));
	targetBatch.shapes.push_back(ax::Rectangle{
		.position = { 32.0f, 32.0f },
		.size = { 64.0f, 32.0f },
		.fill = s_red,
		.screenSpace = true,
		.clipRect = { 48.0f, 40.0f, 80.0f, 56.0f },
	});
	ASSERT_TRUE(window.submit_pending_draw_batch(std::move(targetBatch)));

	ASSERT_EQ(ax::WindowTestAccess::batch_count(window), 1u);
	EXPECT_TRUE(ax::WindowTestAccess::batch_targets(window, 0, target.get()));
	EXPECT_EQ(ax::WindowTestAccess::batch_shape_count(window, 0), 1u);
	EXPECT_EQ(ax::WindowTestAccess::batch_texture_count(window, 0), 1u);
	EXPECT_TRUE(ax::DebugShapes::queued().empty());
	ax::WindowTestAccess::execute(window, screenTarget->view());

	const auto saveAndLoad = [&suffix](const ax::Texture& texture, const std::string& name)
	{
		const auto path{ std::filesystem::temp_directory_path() / ("AxEng_" + name + "_" + suffix + ".png") };
		struct FileGuard
		{
			std::filesystem::path path;
			~FileGuard()
			{
				std::error_code error{};
				std::filesystem::remove(path, error);
			}
		} fileGuard{ path };
		EXPECT_EQ(texture.save_png(path), ax::Error::Success);

		int width{ 0 };
		int height{ 0 };
		int channels{ 0 };
		std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> decoded{
			stbi_load(path.string().c_str(), &width, &height, &channels, 4),
			&stbi_image_free,
		};
		EXPECT_NE(decoded, nullptr);
		if (!decoded)
			return std::vector<std::uint8_t>{};
		EXPECT_EQ(width, static_cast<int>(s_size));
		EXPECT_EQ(height, static_cast<int>(s_size));
		auto loadedPixels{ std::vector<std::uint8_t>(decoded.get(), decoded.get() + static_cast<std::size_t>(width) * height * 4) };
		return loadedPixels;
	};

	std::vector<std::uint8_t> targetGolden(static_cast<std::size_t>(s_size) * s_size * 4, 0);
	const auto setGoldenPixel = [&targetGolden](std::uint32_t x, std::uint32_t y, const Pixel& colour)
	{
		const auto offset{ (static_cast<std::size_t>(y) * s_size + x) * 4 };
		for (std::size_t channel{ 0 }; channel < 4; ++channel)
			targetGolden[offset + channel] = static_cast<std::uint8_t>(colour[channel]);
	};
	for (std::uint32_t y{ 10 }; y < 12; ++y)
		for (std::uint32_t x{ 10 }; x < 12; ++x)
			setGoldenPixel(x, y, to_pixel(s_green));
	for (std::uint32_t y{ 40 }; y < 56; ++y)
		for (std::uint32_t x{ 48 }; x < 80; ++x)
			setGoldenPixel(x, y, to_pixel(s_red));
	const auto renderedTarget{ saveAndLoad(*target, "render_target") };
	EXPECT_TRUE(renderedTarget == targetGolden);

	ax::DebugShapes::add(ax::Rectangle{
		.position = { 100.0f, 100.0f },
		.size = { 8.0f, 8.0f },
		.fill = s_blue,
		.screenSpace = true,
	});
	window.draw_pending();
	ASSERT_EQ(ax::WindowTestAccess::batch_count(window), 1u);
	EXPECT_TRUE(ax::WindowTestAccess::batch_targets(window, 0, nullptr));
	EXPECT_EQ(ax::WindowTestAccess::batch_shape_count(window, 0), 1u);
	ax::WindowTestAccess::execute(window, screenTarget->view());

	std::vector<std::uint8_t> screenGolden(static_cast<std::size_t>(s_size) * s_size * 4, 0);
	for (std::uint32_t y{ 100 }; y < 108; ++y)
		for (std::uint32_t x{ 100 }; x < 108; ++x)
		{
			const auto offset{ (static_cast<std::size_t>(y) * s_size + x) * 4 };
			const auto blue{ to_pixel(s_blue) };
			for (std::size_t channel{ 0 }; channel < 4; ++channel)
				screenGolden[offset + channel] = static_cast<std::uint8_t>(blue[channel]);
		}
	const auto renderedScreen{ saveAndLoad(*screenTarget, "screen_target") };
	EXPECT_TRUE(renderedScreen == screenGolden);
}

TEST_F(WindowPendingDrawTest, SavesRgbLoadedRenderTargetWithRgbaReadback)
{
	auto app{ ax::Application::from_embedded({}, ax::EmbeddedResourceLayout{}) };
	app.textures().set_device(s_device);

	const auto suffix{ std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) };
	std::vector<std::uint8_t> rgbPixels(static_cast<std::size_t>(s_size) * s_size * 3);
	for (std::size_t i{ 0 }; i < rgbPixels.size(); i += 3)
	{
		rgbPixels[i] = 32;
		rgbPixels[i + 1] = 64;
		rgbPixels[i + 2] = 96;
	}

	std::vector<std::uint8_t> rgbPng{};
	const auto appendPng = [](void* context, void* data, int size)
		{
			auto* output{ static_cast<std::vector<std::uint8_t>*>(context) };
			const auto* bytes{ static_cast<const std::uint8_t*>(data) };
			output->insert(output->end(), bytes, bytes + size);
		};
	ASSERT_NE(stbi_write_png_to_func(appendPng, &rgbPng, s_size, s_size, 3,
		rgbPixels.data(), static_cast<int>(s_size * 3)), 0);
	auto* target{ app.textures().load_from_raw("rgb_render_target_" + suffix, {}, rgbPng) };
	ASSERT_NE(target, nullptr);
	EXPECT_EQ(target->width(), s_size);
	EXPECT_EQ(target->height(), s_size);

	auto screenTarget{ app.textures().create_temporary("rgb_screen_target_" + suffix, {}, static_cast<float>(s_size), static_cast<float>(s_size)) };
	ASSERT_NE(screenTarget, nullptr);

	if (!ax::setup_glfw())
		GTEST_SKIP() << "GLFW could not create a hidden test window";
	struct GlfwGuard
	{
		~GlfwGuard() { ax::teardown_glfw(); }
	} glfwGuard;
	glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);

	ax::Window window({ .width = s_size, .height = s_size, .title = "AxEng RGB texture save test" });
	ASSERT_NE(window.glfw_handle(), nullptr);
	ax::WindowTestAccess::initialize(window, s_device);

	ax::Window::PendingDrawBatch batch{};
	batch.target = target;
	batch.shapes.push_back(ax::Rectangle{
		.position = { 48.0f, 48.0f },
		.size = { 16.0f, 16.0f },
		.fill = s_red,
		.screenSpace = true,
	});
	ASSERT_TRUE(window.submit_pending_draw_batch(std::move(batch)));
	ax::WindowTestAccess::execute(window, screenTarget->view());

	const auto path{ std::filesystem::temp_directory_path() / ("AxEng_rgb_render_target_" + suffix + ".png") };
	struct FileGuard
	{
		std::filesystem::path path;
		~FileGuard()
		{
			std::error_code error{};
			std::filesystem::remove(path, error);
		}
	} fileGuard{ path };
	ASSERT_EQ(target->save_png(path), ax::Error::Success);

	int width{ 0 };
	int height{ 0 };
	std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> decoded{
		stbi_load(path.string().c_str(), &width, &height, nullptr, 4),
		&stbi_image_free,
	};
	ASSERT_NE(decoded, nullptr);
	EXPECT_EQ(width, static_cast<int>(s_size));
	EXPECT_EQ(height, static_cast<int>(s_size));

	const auto pixel{ [&](std::uint32_t x, std::uint32_t y)
		{
			const auto offset{ (static_cast<std::size_t>(y) * s_size + x) * 4 };
			return Pixel{ decoded.get()[offset], decoded.get()[offset + 1], decoded.get()[offset + 2], decoded.get()[offset + 3] };
		} };
	EXPECT_EQ(pixel(52, 52), to_pixel(s_red));
	EXPECT_EQ(pixel(16, 16), (Pixel{ 32, 64, 96, 255 }));
}

TEST_F(WindowPendingDrawTest, ComparesTemporaryRenderTargetsUsingGpuReadback)
{
	auto app{ ax::Application::from_embedded({}, ax::EmbeddedResourceLayout{}) };
	app.textures().set_device(s_device);

	const auto suffix{ std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) };
	auto target{ app.textures().create_temporary("compare_target_" + suffix, {}, static_cast<float>(s_size), static_cast<float>(s_size)) };
	ASSERT_NE(target, nullptr);
	auto cpuTarget{ app.textures().create_temporary("compare_cpu_target_" + suffix,
		std::vector<std::uint8_t>(static_cast<std::size_t>(s_size) * s_size * 4, 0),
		static_cast<float>(s_size), static_cast<float>(s_size)) };
	ASSERT_NE(cpuTarget, nullptr);

	if (!ax::setup_glfw())
		GTEST_SKIP() << "GLFW could not create a hidden test window";
	struct GlfwGuard
	{
		~GlfwGuard() { ax::teardown_glfw(); }
	} glfwGuard;
	glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);

	ax::Window window({ .width = s_size, .height = s_size, .title = "AxEng frame comparison test" });
	ASSERT_NE(window.glfw_handle(), nullptr);
	ax::WindowTestAccess::initialize(window, s_device);

	auto comparison{ ax::WindowTestAccess::compare_texture(window, *target) };
	EXPECT_TRUE(comparison.success);
	EXPECT_TRUE(comparison.matches);

	ax::Window::PendingDrawBatch batch{};
	batch.target = target.get();
	batch.shapes.push_back(ax::Rectangle{
		.position = { 32.0f, 32.0f },
		.size = { 32.0f, 32.0f },
		.fill = s_red,
		.screenSpace = true,
	});
	ASSERT_TRUE(window.submit_pending_draw_batch(std::move(batch)));
	ax::WindowTestAccess::execute(window, target->view());

	comparison = ax::WindowTestAccess::compare_texture(window, *target);
	EXPECT_TRUE(comparison.success);
	EXPECT_TRUE(comparison.matches);

	ax::Window::PendingDrawBatch cpuBatch{};
	cpuBatch.target = cpuTarget.get();
	cpuBatch.shapes.push_back(ax::Rectangle{
		.position = { 32.0f, 32.0f },
		.size = { 32.0f, 32.0f },
		.fill = s_red,
		.screenSpace = true,
	});
	ASSERT_TRUE(window.submit_pending_draw_batch(std::move(cpuBatch)));
	ax::WindowTestAccess::execute(window, cpuTarget->view());

	comparison = ax::WindowTestAccess::compare_texture(window, *cpuTarget);
	EXPECT_TRUE(comparison.success);
	EXPECT_TRUE(comparison.matches);
}

TEST_F(ShapeRendererTest, UnlitCaptureHoldsBackUnlitAndScreenSpaceShapes)
{
	const ax::ShapeView view{ .viewport = { static_cast<float>(s_size), static_cast<float>(s_size) },
		.cameraPosition = { 64.0f, 64.0f } };
	const ax::ShapeList shapes{
		ax::Rectangle{ .position = { 0, 0 }, .size = { 16, 16 }, .fill = s_red },
		ax::Rectangle{ .position = { 32, 0 }, .size = { 16, 16 }, .fill = s_green, .unlit = true },
		ax::Rectangle{ .position = { 64, 0 }, .size = { 16, 16 }, .fill = s_blue, .screenSpace = true },
	};
	const ax::ShapeList litOnly{ ax::Rectangle{ .position = { 96, 0 }, .size = { 16, 16 }, .fill = s_red } };
	const ax::ShapeList secondCall{
		ax::Rectangle{ .position = { 32, 32 }, .size = { 16, 16 }, .fill = s_blue, .screenSpace = true } };
	ax::UnlitShapeCapture captured;
	ax::ShapeRenderer::set_unlit_capture(&captured);
	const auto image{ render(std::vector<ax::ShapeList>{ shapes, litOnly, secondCall }, view) };
	ax::ShapeRenderer::set_unlit_capture(nullptr);

	EXPECT_PIXEL(image, 8, 8, s_red);
	EXPECT_PIXEL(image, 40, 8, s_black);
	EXPECT_PIXEL(image, 72, 8, s_black);
	EXPECT_PIXEL(image, 40, 40, s_black);
	// One list per draw call that held anything back, in call order.
	ASSERT_EQ(captured.calls().size(), 2u);
	const auto& first{ captured.calls()[0] };
	ASSERT_EQ(first.size(), 2u);
	EXPECT_TRUE(ax::shape_unlit(first[0]));
	EXPECT_TRUE(std::get<ax::Rectangle>(first[1]).screenSpace);
	EXPECT_EQ(captured.calls()[1].size(), 1u);

	const auto later{ render(std::vector<ax::ShapeList>{ captured.calls().begin(), captured.calls().end() }, view) };
	EXPECT_PIXEL(later, 40, 8, s_green);
	EXPECT_PIXEL(later, 72, 8, s_blue);
	EXPECT_PIXEL(later, 40, 40, s_blue);

	// Storage is kept: a cleared capture refills the same lists.
	const auto* storage{ captured.calls()[0].data() };
	captured.clear();
	EXPECT_TRUE(captured.empty());
	ax::ShapeRenderer::set_unlit_capture(&captured);
	render(shapes, view);
	ax::ShapeRenderer::set_unlit_capture(nullptr);
	ASSERT_EQ(captured.calls().size(), 1u);
	EXPECT_EQ(captured.calls()[0].data(), storage);
}

//
// Static meshes
//

TEST_F(ShapeRendererTest, StaticMeshDrawsWhatTheShapesWould)
{
	// World space, opaque and translucent, in z order: the same pixels from the mesh as from draw().
	const ax::ShapeView view{ .viewport = { static_cast<float>(s_size), static_cast<float>(s_size) } };
	const ax::ShapeList shapes{
		ax::Circle{ .position = { 50, 54 }, .radius = 18, .fill = s_red, .z = 1.0f },
		ax::Rectangle{ .position = { 60, 60 }, .size = { 30, 20 }, .fill = { 0.0f, 1.0f, 0.0f, 0.5f },
			.outline = { .colour = { 0.0f, 0.0f, 1.0f, 1.0f }, .thickness = 2.0f }, .z = 2.0f },
		ax::Line{ .start = { 20, 100 }, .end = { 110, 100 }, .thickness = 3.0f, .fill = s_red, .z = 3.0f },
	};
	const auto expected{ render(shapes, view) };
	const auto mesh{ ax::ShapeRenderer::build_static(shapes, 1.0f) };
	ASSERT_NE(mesh, nullptr);
	const auto actual{ render_pass([&mesh](wgpu::RenderPassEncoder& pass) { ax::ShapeRenderer::draw_static(pass, *mesh); }, view) };
	EXPECT_EQ(actual.rgba, expected.rgba);
}

TEST_F(ShapeRendererTest, StaticMeshOfNothingIsNull)
{
	EXPECT_EQ(ax::ShapeRenderer::build_static({}, 1.0f), nullptr);
	// Screen space shapes are left out of static meshes.
	EXPECT_EQ(ax::ShapeRenderer::build_static({ ax::Circle{ .position = { 10, 10 }, .radius = 5, .fill = s_red,
		.screenSpace = true } }, 1.0f), nullptr);
}

// The interface is drawn in stretches of z: what lies below every backdrop draw, then one per backdrop draw from its
// lowest quad (each over a fresh copy of the frame), and split points with no copy of their own.
TEST_F(WindowPendingDrawTest, InterfaceSegmentsFollowTheBackdropDrawsTheLimitAndTheSplits)
{
	if (!ax::setup_glfw())
		GTEST_SKIP() << "GLFW could not create a hidden test window";
	struct GlfwGuard
	{
		~GlfwGuard() { ax::teardown_glfw(); }
	} glfwGuard;
	glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
	ax::Window window({ .width = s_size, .height = s_size, .title = "AxEng interface segment test" });
	ASSERT_NE(window.glfw_handle(), nullptr);

	ASSERT_TRUE(ax::MaterialRenderer::define({ .name = "segment_test_backdrop",
		.fragment = "fn material(in : MaterialInput) -> vec4<f32> { return vec4<f32>(backdrop(in.world, 0.0), 1.0); }",
		.backdrop = true }));
	ASSERT_TRUE(ax::MaterialRenderer::define({ .name = "segment_test_plain",
		.fragment = "fn material(in : MaterialInput) -> vec4<f32> { return vec4<f32>(1.0); }" }));
	const auto backdrop{ [](std::vector<float> zs, bool screenSpace = true)
	{
		ax::MaterialDraw draw{ .material = "segment_test_backdrop", .screenSpace = screenSpace };
		for (const auto z : zs) draw.quads.push_back({ .z = z });
		return draw;
	} };
	const auto bottom{ -std::numeric_limits<float>::max() };
	using Segments = std::vector<std::pair<float, bool>>;

	// Three layers, each from its draw's lowest quad, below which the rest goes first with no copy.
	const std::vector<ax::MaterialDraw> three{ backdrop({ 12.5f, 12.0f }), backdrop({ 14.0f }), backdrop({ 16.0f, 17.0f }),
		backdrop({ 3.0f }, false), { .material = "segment_test_plain", .quads = { { .z = 1.0f } }, .screenSpace = true } };
	EXPECT_EQ(ax::WindowTestAccess::interface_segments(window, three, {}, 4),
		(Segments{ { bottom, false }, { 12.0f, true }, { 14.0f, true }, { 16.0f, true } }));
	// A limit of 1: one copy for everything, before any of it.
	EXPECT_EQ(ax::WindowTestAccess::interface_segments(window, three, {}, 1), (Segments{ { bottom, true } }));
	// Past the limit the lowest layers share a copy.
	EXPECT_EQ(ax::WindowTestAccess::interface_segments(window, three, {}, 2),
		(Segments{ { bottom, false }, { 12.0f, true }, { 16.0f, true } }));
	// A split adds a stretch with no copy, wherever it falls, and one at a floor adds nothing.
	EXPECT_EQ(ax::WindowTestAccess::interface_segments(window, three, { 25.5f, 14.0f }, 4),
		(Segments{ { bottom, false }, { 12.0f, true }, { 14.0f, true }, { 16.0f, true }, { 25.5f, false } }));
	EXPECT_EQ(ax::WindowTestAccess::interface_segments(window, three, { 25.5f }, 1),
		(Segments{ { bottom, true }, { 25.5f, false } }));
	// Splits work without any backdrop draw.
	EXPECT_EQ(ax::WindowTestAccess::interface_segments(window, {}, { 25.5f }, 4),
		(Segments{ { bottom, false }, { 25.5f, false } }));
	// The limit is kept between 1 and max_backdrop_layers.
	window.set_backdrop_layer_limit(0);
	EXPECT_EQ(window.backdrop_layer_limit(), 1u);
	window.set_backdrop_layer_limit(100);
	EXPECT_EQ(window.backdrop_layer_limit(), ax::Window::max_backdrop_layers);
}
