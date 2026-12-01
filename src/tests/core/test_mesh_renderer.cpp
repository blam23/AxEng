#include <gtest/gtest.h>
#include <dawn/native/DawnNative.h>
#include "axeng/core/windows_include.h"

#include "axeng/core/lighting/light_renderer.h"
#include "axeng/core/meshes/mesh_renderer.h"
#include "tests/main/log_capture.h"

#include "glm/gtc/matrix_transform.hpp"

#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <numbers>
#include <string>
#include <vector>

namespace
{
	constexpr std::uint32_t s_size{ 128 };
	constexpr float s_pi{ std::numbers::pi_v<float> };

	constexpr glm::vec4 s_red{ 1.0f, 0.0f, 0.0f, 1.0f };
	constexpr glm::vec4 s_green{ 0.0f, 1.0f, 0.0f, 1.0f };
	constexpr glm::vec4 s_blue{ 0.0f, 0.0f, 1.0f, 1.0f };
	constexpr glm::vec4 s_black{ 0.0f, 0.0f, 0.0f, 1.0f };

	using Pixel = std::array<int, 4>;

	struct Image
	{
		std::vector<std::uint8_t> rgba;

		Pixel at(int x, int y) const
		{
			const auto* p{ &rgba[(static_cast<std::size_t>(y) * s_size + static_cast<std::size_t>(x)) * 4] };
			return { p[0], p[1], p[2], p[3] };
		}
	};

	Pixel to_pixel(const glm::vec4& c)
	{
		return {
			static_cast<int>(std::lround(c.r * 255.0f)), static_cast<int>(std::lround(c.g * 255.0f)),
			static_cast<int>(std::lround(c.b * 255.0f)), static_cast<int>(std::lround(c.a * 255.0f)) };
	}

	testing::AssertionResult pixel_near(const Image& image, int x, int y, const Pixel& expected, int tolerance)
	{
		const auto actual{ image.at(x, y) };
		for (std::size_t i{}; i < 4; ++i)
		{
			if (std::abs(actual[i] - expected[i]) > tolerance)
			{
				return testing::AssertionFailure()
					<< "pixel at (" << x << ", " << y << ") is (" << actual[0] << ", " << actual[1] << ", " << actual[2]
					<< ", " << actual[3] << ") expected (" << expected[0] << ", " << expected[1] << ", " << expected[2]
					<< ", " << expected[3] << ")";
			}
		}
		return testing::AssertionSuccess();
	}

	// World pixels map onto the 128x128 target one to one.
	ax::MeshView centred_view()
	{
		return { .viewport = { static_cast<float>(s_size), static_cast<float>(s_size) }, .cameraPosition = { 64.0f, 64.0f } };
	}

	// An axis-aligned square at height z, its points clockwise on the screen so its front faces the viewer.
	std::array<glm::vec3, 4> square(float x0, float y0, float x1, float y1, float z = 0.0f)
	{
		return { glm::vec3{ x0, y0, z }, glm::vec3{ x1, y0, z }, glm::vec3{ x1, y1, z }, glm::vec3{ x0, y1, z } };
	}

	ax::MeshDraw plain(std::shared_ptr<const ax::Mesh> mesh)
	{
		ax::MeshDraw draw{ .mesh = std::move(mesh) };
		draw.outline.a = 0.0f;
		return draw;
	}
}

#define EXPECT_PIXEL(image, x, y, colour) EXPECT_TRUE(pixel_near(image, x, y, to_pixel(colour), 1))
#define EXPECT_PIXEL_NEAR(image, x, y, pixel, tol) EXPECT_TRUE(pixel_near(image, x, y, pixel, tol))

TEST(MeshData, AddPolygonFansTrianglesWithVerticesOfTheirOwn)
{
	ax::MeshData data;
	const auto points{ square(0, 0, 10, 10) };
	data.add_polygon(points, 3, 1u, 2u);
	ASSERT_EQ(data.vertices.size(), 6u);
	ASSERT_EQ(data.indices.size(), 6u);
	for (std::uint32_t i{}; i < 6; ++i)
	{
		EXPECT_EQ(data.indices[i], i);
		EXPECT_EQ(data.vertices[i].packed & ax::MeshVertex::part_mask, 3u);
		EXPECT_EQ(data.vertices[i].packed >> ax::MeshVertex::corner_shift & 3u, i % 3);
	}
	// Only the square's own edges are outlined, not the diagonal between the triangles.
	EXPECT_EQ(data.vertices[0].packed >> ax::MeshVertex::edge_shift & 7u, 0b011u);
	EXPECT_EQ(data.vertices[3].packed >> ax::MeshVertex::edge_shift & 7u, 0b110u);

	ax::MeshData unoutlined;
	unoutlined.add_polygon(points, 0, 1u, 2u, false);
	EXPECT_EQ(unoutlined.vertices[0].packed >> ax::MeshVertex::edge_shift & 7u, 0u);

	ax::MeshData tooFew;
	tooFew.add_polygon(std::span{ points }.first(2), 0, 1u, 2u);
	EXPECT_TRUE(tooFew.empty());
}

TEST(MeshData, AddPolygonFacesTheViewerWhenClockwiseOnScreen)
{
	ax::MeshData data;
	data.add_polygon(square(0, 0, 10, 10), 0, 1u, 2u);
	EXPECT_EQ(data.vertices[0].normal, glm::vec3(0.0f, 0.0f, 1.0f));

	auto reversed{ square(0, 0, 10, 10) };
	std::swap(reversed[1], reversed[3]);
	ax::MeshData back;
	back.add_polygon(reversed, 0, 1u, 2u);
	EXPECT_EQ(back.vertices[0].normal, glm::vec3(0.0f, 0.0f, -1.0f));
}

TEST(MeshData, PackColourPutsRedInTheLowByte)
{
	EXPECT_EQ(ax::pack_mesh_colour({ 1.0f, 0.0f, 0.0f, 1.0f }), 0xFF0000FFu);
	EXPECT_EQ(ax::pack_mesh_colour({ 0.0f, 0.0f, 1.0f, 0.0f }), 0x00FF0000u);
	EXPECT_EQ(ax::pack_mesh_colour({ 2.0f, -1.0f, 0.0f, 1.0f }), 0xFF0000FFu);
}

TEST(MeshHinge, TurnsAboutTheLineAndKeepsItFixed)
{
	const auto flip{ ax::mesh_hinge({ 4.0f, 0.0f, 0.0f }, { 4.0f, 10.0f, 0.0f }, s_pi) };
	const auto moved{ flip * glm::vec4{ 9.0f, 3.0f, 0.0f, 1.0f } };
	EXPECT_NEAR(moved.x, -1.0f, 1e-4f);
	EXPECT_NEAR(moved.y, 3.0f, 1e-4f);
	EXPECT_NEAR(moved.z, 0.0f, 1e-4f);
	const auto onAxis{ flip * glm::vec4{ 4.0f, 7.0f, 0.0f, 1.0f } };
	EXPECT_NEAR(onAxis.x, 4.0f, 1e-4f);
	EXPECT_NEAR(onAxis.y, 7.0f, 1e-4f);

	// A quarter turn about +y lifts what lay along -x towards the viewer.
	const auto lift{ ax::mesh_hinge({ 0.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, s_pi * 0.5f) * glm::vec4{ -2.0f, 0.0f, 0.0f, 1.0f } };
	EXPECT_NEAR(lift.x, 0.0f, 1e-4f);
	EXPECT_NEAR(lift.z, 2.0f, 1e-4f);

	EXPECT_EQ(ax::mesh_hinge({ 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }, 1.0f), glm::mat4{ 1.0f });
}

class MeshRendererTest : public testing::Test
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
		ax::MeshRenderer::shutdown();
		s_device = nullptr;
		s_instance = nullptr;
	}

	void SetUp() override
	{
		if (s_device == nullptr)
			GTEST_SKIP() << "No D3D12 WebGPU device is available";
		ASSERT_TRUE(ax::MeshRenderer::init(s_device, s_config));
		// Unshaded unless a test asks: faces keep their own colour.
		ax::MeshRenderer::set_shading({ .strength = 0.0f });
	}

	void TearDown() override
	{
		ax::MeshRenderer::set_shading({});
		ax::MeshRenderer::shutdown();
	}

	static std::shared_ptr<const ax::Mesh> mesh_of(std::span<const glm::vec3> points, const glm::vec4& front,
		const glm::vec4& back = s_blue, std::uint32_t part = 0)
	{
		ax::MeshData data;
		data.add_polygon(points, part, ax::pack_mesh_colour(front), ax::pack_mesh_colour(back));
		return ax::MeshRenderer::create_mesh(data);
	}

	static std::shared_ptr<const ax::Mesh> square_mesh(float x0, float y0, float x1, float y1, const glm::vec4& front,
		const glm::vec4& back = s_blue, float z = 0.0f)
	{
		const auto points{ square(x0, y0, x1, y1, z) };
		return mesh_of(points, front, back);
	}

	static Image read_back(wgpu::CommandEncoder& encoder, const wgpu::Texture& texture)
	{
		constexpr std::uint32_t bytesPerRow{ s_size * 4 };
		wgpu::BufferDescriptor readbackDesc{};
		readbackDesc.size = bytesPerRow * s_size;
		readbackDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
		const auto readback{ s_device.CreateBuffer(&readbackDesc) };

		wgpu::TexelCopyTextureInfo source{};
		source.texture = texture;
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
			[&mapped](wgpu::MapAsyncStatus status, wgpu::StringView)
			{
				mapped = status == wgpu::MapAsyncStatus::Success;
			}), UINT64_MAX);
		EXPECT_TRUE(mapped);
		Image image{ std::vector<std::uint8_t>(readbackDesc.size) };
		if (mapped)
		{
			std::memcpy(image.rgba.data(), readback.GetConstMappedRange(), readbackDesc.size);
			readback.Unmap();
		}
		return image;
	}

	static wgpu::Texture make_texture(wgpu::TextureFormat format, std::uint32_t samples, wgpu::TextureUsage usage)
	{
		wgpu::TextureDescriptor desc{};
		desc.size = { s_size, s_size };
		desc.format = format;
		desc.sampleCount = samples;
		desc.usage = usage;
		return s_device.CreateTexture(&desc);
	}

	static void expect_no_validation_error()
	{
		std::string validationError;
		s_instance.WaitAny(s_device.PopErrorScope(wgpu::CallbackMode::WaitAnyOnly,
			[&validationError](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView message)
			{
				if (type != wgpu::ErrorType::NoError)
					validationError = std::string(message.data, message.length);
			}), UINT64_MAX);
		EXPECT_TRUE(validationError.empty()) << validationError;
	}

	// Renders whatever `record` draws into one 4x MSAA scene-like pass (cleared to black, reverse-Z depth cleared to 0).
	static Image render(const std::function<void(wgpu::RenderPassEncoder&)>& record, const ax::MeshView& view = centred_view())
	{
		const auto msaa{ make_texture(s_config.colourFormat, s_config.sampleCount, wgpu::TextureUsage::RenderAttachment) };
		const auto resolve{ make_texture(s_config.colourFormat, 1, wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc) };
		const auto depth{ make_texture(s_config.depthFormat, s_config.sampleCount, wgpu::TextureUsage::RenderAttachment) };

		s_device.PushErrorScope(wgpu::ErrorFilter::Validation);
		ax::MeshRenderer::begin_frame(view);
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
		auto image{ read_back(encoder, resolve) };
		expect_no_validation_error();
		return image;
	}

	static Image render(std::span<const ax::MeshDraw> draws)
	{
		return render([draws](wgpu::RenderPassEncoder& pass) { ax::MeshRenderer::draw(pass, draws); });
	}

	// Renders draw_surfaces into targets like the lighting's surface pass and reads back the normal target.
	static Image render_surfaces(std::span<const ax::MeshDraw> draws)
	{
		const auto usage{ wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc };
		const auto normal{ make_texture(ax::LightRenderer::surface_format, 1, usage) };
		const auto emissive{ make_texture(ax::LightRenderer::surface_format, 1, usage) };
		const auto depth{ make_texture(ax::LightRenderer::surface_depth_format, 1, wgpu::TextureUsage::RenderAttachment) };

		s_device.PushErrorScope(wgpu::ErrorFilter::Validation);
		ax::MeshRenderer::begin_frame(centred_view());
		auto encoder{ s_device.CreateCommandEncoder() };
		std::array<wgpu::RenderPassColorAttachment, 2> attachments{};
		for (std::size_t i{}; i < attachments.size(); ++i)
		{
			attachments[i].view = i == 0 ? normal.CreateView() : emissive.CreateView();
			attachments[i].loadOp = wgpu::LoadOp::Clear;
			attachments[i].storeOp = wgpu::StoreOp::Store;
			attachments[i].clearValue = { 0.0, 0.0, 0.0, 0.0 };
		}
		wgpu::RenderPassDepthStencilAttachment depthAttachment{};
		depthAttachment.view = depth.CreateView();
		depthAttachment.depthLoadOp = wgpu::LoadOp::Clear;
		depthAttachment.depthStoreOp = wgpu::StoreOp::Discard;
		depthAttachment.depthClearValue = 0.0f;
		wgpu::RenderPassDescriptor passDesc{};
		passDesc.colorAttachmentCount = attachments.size();
		passDesc.colorAttachments = attachments.data();
		passDesc.depthStencilAttachment = &depthAttachment;
		auto pass{ encoder.BeginRenderPass(&passDesc) };
		ax::MeshRenderer::draw_surfaces(pass, draws);
		pass.End();
		auto image{ read_back(encoder, normal) };
		expect_no_validation_error();
		return image;
	}

	static constexpr ax::MeshRendererConfig s_config{
		.colourFormat = wgpu::TextureFormat::RGBA8Unorm,
		.depthFormat = wgpu::TextureFormat::Depth24Plus,
		.sampleCount = 4,
	};

	static inline wgpu::Instance s_instance{};
	static inline wgpu::Device s_device{};
};

TEST_F(MeshRendererTest, FlatPolygonDrawsItsFrontColourOverItsArea)
{
	const std::array draws{ plain(square_mesh(32, 32, 96, 64, s_red)) };
	const auto image{ render(draws) };
	EXPECT_PIXEL(image, 32, 32, s_red);
	EXPECT_PIXEL(image, 95, 63, s_red);
	EXPECT_PIXEL(image, 64, 48, s_red);
	EXPECT_PIXEL(image, 31, 48, s_black);
	EXPECT_PIXEL(image, 96, 48, s_black);
	EXPECT_PIXEL(image, 64, 64, s_black);
	EXPECT_EQ(ax::MeshRenderer::last_draw_stats().triangles, 2u);
}

TEST_F(MeshRendererTest, TransformAndCameraPlaceTheMesh)
{
	auto draw{ plain(square_mesh(0, 0, 16, 16, s_red)) };
	draw.transform = glm::translate(glm::mat4{ 1.0f }, glm::vec3{ 40.0f, 8.0f, 0.0f });
	const std::array draws{ draw };
	ax::MeshView view{ centred_view() };
	view.cameraPosition = { 48.0f, 16.0f };
	view.zoom = 2.0f;
	// World (40..56, 8..24) about the camera at (48, 16), twice the size: the screen's (48..80, 48..80).
	const auto image{ render([&](wgpu::RenderPassEncoder& pass) { ax::MeshRenderer::draw(pass, draws); }, view) };
	EXPECT_PIXEL(image, 49, 49, s_red);
	EXPECT_PIXEL(image, 79, 79, s_red);
	EXPECT_PIXEL(image, 47, 64, s_black);
	EXPECT_PIXEL(image, 80, 64, s_black);
}

TEST_F(MeshRendererTest, PartFlippedOverAHingeShowsItsBack)
{
	const std::array parts{ ax::mesh_hinge({ 64.0f, 0.0f, 0.0f }, { 64.0f, 1.0f, 0.0f }, s_pi) };
	auto draw{ plain(square_mesh(32, 32, 64, 96, s_red, s_blue)) };
	draw.parts = parts;
	const std::array draws{ draw };
	const auto image{ render(draws) };
	EXPECT_PIXEL(image, 80, 64, s_blue);
	EXPECT_PIXEL(image, 48, 64, s_black);
}

TEST_F(MeshRendererTest, EachPartFollowsItsOwnTransform)
{
	ax::MeshData data;
	data.add_polygon(square(0, 0, 16, 16), 0, ax::pack_mesh_colour(s_red), ax::pack_mesh_colour(s_red));
	data.add_polygon(square(0, 0, 16, 16), 1, ax::pack_mesh_colour(s_green), ax::pack_mesh_colour(s_green));
	// A third part past the end of the parts given takes the last one.
	data.add_polygon(square(0, 64, 16, 80), 2, ax::pack_mesh_colour(s_blue), ax::pack_mesh_colour(s_blue));
	const std::array parts{
		glm::translate(glm::mat4{ 1.0f }, glm::vec3{ 8.0f, 8.0f, 0.0f }),
		glm::translate(glm::mat4{ 1.0f }, glm::vec3{ 64.0f, 8.0f, 0.0f }),
	};
	auto draw{ plain(ax::MeshRenderer::create_mesh(data)) };
	draw.parts = parts;
	const std::array draws{ draw };
	const auto image{ render(draws) };
	EXPECT_PIXEL(image, 16, 16, s_red);
	EXPECT_PIXEL(image, 72, 16, s_green);
	EXPECT_PIXEL(image, 72, 80, s_blue);
	EXPECT_PIXEL(image, 40, 16, s_black);
}

TEST_F(MeshRendererTest, HigherPointsAreInFrontWhateverTheDrawOrder)
{
	auto raised{ plain(square_mesh(32, 32, 80, 80, s_red, s_red, 8.0f)) };
	auto flat{ plain(square_mesh(48, 48, 96, 96, s_green, s_green, 0.0f)) };
	const std::array draws{ raised, flat };
	const auto image{ render(draws) };
	EXPECT_PIXEL(image, 64, 64, s_red);
	EXPECT_PIXEL(image, 90, 90, s_green);

	// z orders draws as it orders sprites and shapes, past any height.
	flat.z = 1.0f;
	const std::array lifted{ raised, flat };
	EXPECT_PIXEL(render(lifted), 64, 64, s_green);
}

TEST_F(MeshRendererTest, OutlineFollowsThePolygonsEdgesNotItsTriangles)
{
	auto draw{ plain(square_mesh(32, 32, 96, 96, s_red)) };
	draw.outline = { 0.0f, 0.0f, 0.0f, 1.0f };
	draw.outlineWidth = 2.0f;
	const std::array draws{ draw };
	const auto image{ render(draws) };
	// Within two pixels of the square's edge it is the outline's colour.
	EXPECT_PIXEL_NEAR(image, 32, 64, to_pixel(s_black), 8);
	EXPECT_PIXEL_NEAR(image, 64, 95, to_pixel(s_black), 8);
	EXPECT_PIXEL(image, 40, 64, s_red);
	// The diagonal between its two triangles is not outlined.
	EXPECT_PIXEL(image, 60, 60, s_red);
	EXPECT_PIXEL(image, 70, 70, s_red);
}

TEST_F(MeshRendererTest, TiltedFaceIsShadedByLambertAgainstAFlatOne)
{
	ax::MeshRenderer::set_shading({ .light = { 0.0f, 0.0f, 1.0f }, .strength = 1.0f });
	// Half the square turned 60 degrees about x = 64: its normal leans 60 degrees from the light.
	const std::array parts{ ax::mesh_hinge({ 64.0f, 0.0f, 0.0f }, { 64.0f, 1.0f, 0.0f }, s_pi / 3.0f) };
	ax::MeshData data;
	data.add_polygon(square(32, 32, 64, 96), 0, ax::pack_mesh_colour(s_red), ax::pack_mesh_colour(s_red));
	data.add_polygon(square(64, 32, 96, 96), 1, ax::pack_mesh_colour(s_red), ax::pack_mesh_colour(s_red));
	auto draw{ plain(ax::MeshRenderer::create_mesh(data)) };
	const std::array allParts{ glm::mat4{ 1.0f }, parts[0] };
	draw.parts = allParts;
	const std::array draws{ draw };
	const auto image{ render(draws) };
	EXPECT_PIXEL(image, 48, 64, s_red);
	// Turned, it covers 64..80 and is lit at cos 60 = a half.
	EXPECT_PIXEL_NEAR(image, 72, 64, (Pixel{ 128, 0, 0, 255 }), 2);
	EXPECT_PIXEL(image, 88, 64, s_black);
}

TEST_F(MeshRendererTest, SurfacesWriteTheSeenSidesNormalAndRoughness)
{
	// Flipped past upright: the back is seen, tilted the other way.
	const std::array parts{ ax::mesh_hinge({ 64.0f, 0.0f, 0.0f }, { 64.0f, 1.0f, 0.0f }, s_pi * 2.0f / 3.0f) };
	auto draw{ plain(square_mesh(32, 32, 64, 96, s_red)) };
	draw.parts = parts;
	draw.roughness = 0.5f;
	const std::array draws{ draw };
	const auto image{ render_surfaces(draws) };
	// Turned 120 degrees the front faces away, so the back's normal (the front's reversed) is written.
	const glm::vec3 turned{ parts[0] * glm::vec4{ 0.0f, 0.0f, 1.0f, 0.0f } };
	const auto seen{ turned.z >= 0.0f ? turned : -turned };
	const Pixel expected{ static_cast<int>(std::lround((seen.x * 0.5f + 0.5f) * 255.0f)),
		static_cast<int>(std::lround((seen.y * 0.5f + 0.5f) * 255.0f)), 128, 255 };
	EXPECT_LT(turned.z, 0.0f);
	EXPECT_PIXEL_NEAR(image, 72, 64, expected, 2);
	EXPECT_PIXEL_NEAR(image, 40, 64, (Pixel{ 0, 0, 0, 0 }), 0);
}

TEST_F(MeshRendererTest, ConsecutiveDrawsOfOneMeshShareADrawCall)
{
	const auto mesh{ square_mesh(0, 0, 16, 16, s_red) };
	auto a{ plain(mesh) };
	auto b{ plain(mesh) };
	b.transform = glm::translate(glm::mat4{ 1.0f }, glm::vec3{ 64.0f, 64.0f, 0.0f });
	b.tint = { 0.0f, 1.0f, 1.0f, 1.0f };
	auto c{ plain(square_mesh(0, 64, 16, 80, s_green)) };
	const std::array draws{ a, b, c };
	const auto image{ render(draws) };
	EXPECT_PIXEL(image, 8, 8, s_red);
	// Tinted: red times (0, 1, 1) is black, still drawn over the clear.
	EXPECT_PIXEL(image, 72, 72, s_black);
	EXPECT_PIXEL(image, 8, 72, s_green);
	const auto stats{ ax::MeshRenderer::last_draw_stats() };
	EXPECT_EQ(stats.drawCalls, 2u);
	EXPECT_EQ(stats.meshes, 3u);
}

TEST_F(MeshRendererTest, CreateMeshRejectsEmptyAndOutOfRangeData)
{
	EXPECT_EQ(ax::MeshRenderer::create_mesh({}), nullptr);
	ax::MeshData data;
	data.vertices.resize(3);
	data.indices = { 0, 1, 3 };
	testlog::LogCapture::instance().expect_total_error_count(1);
	EXPECT_EQ(ax::MeshRenderer::create_mesh(data), nullptr);
}
