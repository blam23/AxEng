#include "axeng/core/imgui_helper.h"
#include "axeng/core/imgui_style.h"
#include "axeng/core/log_timer.h"
#include "axeng/debug/gpu_errors.h"
#include <tracy/Tracy.hpp>
#include "axeng/core/window.h"
#include "axeng/core/fixed_update_scheduler.h"
#include "axeng/core/input/mouse.h"
#include "axeng/core/shapes/debug_shapes.h"
#include "axeng/core/shapes/shape_renderer.h"
#include "axeng/core/meshes/mesh_renderer.h"
#include "axeng/core/materials/texture_filter.h"

#include "spdlog/spdlog.h"

#include "axeng/external/imgui_impl_glfw.h"
#include "axeng/external/imgui_impl_wgpu.h"
#include "axeng/external/IconsFontAwesome6.h"
#include "axeng/external/ImGuiNotify.hpp"
#include <imgui.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>
#include <GLFW/emscripten_glfw3.h>

// The page may define window.__ax to watch the loop (the AxFactory page counts frames for its automated tests).
EM_ASYNC_JS(void, ax_wait_animation_frame, (), {
	const watcher = globalThis.__ax;
	if (watcher) watcher.onFrame?.();
	await new Promise(resolve => requestAnimationFrame(resolve));
});
#else
#include <dawn/native/DawnNative.h>
#endif
#ifdef _WIN32
#include "axeng/core/windows_include.h"
#include <commctrl.h>
#include <timeapi.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

#pragma comment(lib, "winmm.lib")
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <iostream>
#include <iterator>
#include <limits>
#include <numbers>
#include <span>
#include <thread>

namespace
{
	// #embed paths are resolved relative to this file. The data is not null terminated.
	constexpr unsigned char s_basic_shader[] = {
#embed "../../../shaders/basic_shader.wgsl"
	};
	constexpr unsigned char s_sdf_shader[] = {
#embed "../../../shaders/sdf_shader.wgsl"
	};
	constexpr unsigned char s_ao_discs_shader[] = {
#embed "../../../shaders/ao_discs.wgsl"
	};
	// The ambient occlusion cuts as the caster shaders read them (AoCuts in basic_shader.wgsl and ao_discs.wgsl).
	struct AoCutGpu
	{
		glm::vec4 ab{}, cd{};
		// x: the depth a caster must reach to stand above the cut.
		glm::vec4 depth{};
	};
	struct AoCutsGpu
	{
		// xy: what moves a mask's view of the world to where its shadows fall; z: the count.
		glm::vec4 shift{};
		std::array<AoCutGpu, ax::max_ao_cuts> cuts{};
	};
	constexpr std::uint64_t s_ao_cuts_bytes{ sizeof(AoCutsGpu) };
	static_assert(sizeof(AoCutsGpu) == 16 + 48 * ax::max_ao_cuts);

	AoCutsGpu ao_cuts_gpu(std::span<const ax::AmbientOcclusionCut2D> cuts, glm::vec2 shift)
	{
		AoCutsGpu gpu{};
		const auto count{ std::min(cuts.size(), ax::max_ao_cuts) };
		gpu.shift = { shift, static_cast<float>(count), 0.0f };
		for (std::size_t index{}; index < count; ++index)
		{
			const auto& cut{ cuts[index] };
			// As basic_shader.wgsl turns a sprite's z into depth; a hair lower, so casters at the cut's own z stand above it.
			const auto depth{ 0.5f + std::atan(cut.z) / std::numbers::pi_v<float> - 1e-5f };
			gpu.cuts[index] = { { cut.corners[0], cut.corners[1] }, { cut.corners[2], cut.corners[3] }, { depth, 0.0f, 0.0f, 0.0f } };
		}
		return gpu;
	}

	constexpr unsigned char s_composite_shader[] = {
#embed "../../../shaders/composite_shader.wgsl"
	};
	constexpr unsigned char s_composite_shader_single[] = {
#embed "../../../shaders/composite_shader_single.wgsl"
	};

#ifdef __EMSCRIPTEN__
	// WebGPU objects belong to the thread that created them, so the surface texture is acquired when it is waited for.
	constexpr auto s_surface_acquire_policy{ std::launch::deferred };
#else
	constexpr auto s_surface_acquire_policy{ std::launch::async };
#endif

	wgpu::StringView embedded_text(std::span<const unsigned char> data)
	{
		return { reinterpret_cast<const char*>(data.data()), data.size() };
	}

	bool window_is_iconified([[maybe_unused]] GLFWwindow* window)
	{
#ifdef __EMSCRIPTEN__
		// A canvas has no native minimized-window state; browser visibility is managed by the page.
		return false;
#else
		return glfwGetWindowAttrib(window, GLFW_ICONIFIED) == GLFW_TRUE;
#endif
	}
}

std::map<GLFWwindow*, ax::Window*> s_windows{};
std::mutex s_windows_mutex{};
bool s_imgui_initialized{ false };
#ifdef _WIN32
static std::mutex s_redirectMutex{};
static std::map<HWND, HWND> s_redirectHandles{};
static constexpr UINT_PTR s_window_subclass_id{ 1 };
#endif

static void glfw_error_callback(int error, const char* description)
{
	spdlog::error("glfw error {}: {}", error, description);
}

ax::Window::Window(const WindowDefinition& def)
	: m_width{ def.width }
	, m_height{ def.height }
	, m_vsync{ def.vsync }
{
	m_camera.set_position({ 0.0f, 0.0f });
	if (!def.gpuCacheDirectory.empty())
		m_gpuCache = std::make_unique<GpuBlobCache>(def.gpuCacheDirectory);

	LogTimer _timer{ "create window" };

	glfwWindowHint(GLFW_RESIZABLE, def.resizable ? GLFW_TRUE : GLFW_FALSE);

	// A background window is shown without taking focus and put behind every other window, so automated runs do not
	// interrupt whatever the user is doing.
	const bool background = def.background;
	if (background)
	{
		glfwWindowHint(GLFW_FOCUSED, GLFW_FALSE);
		glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
	}

	m_window = glfwCreateWindow(m_width, m_height, def.title.data(), NULL, NULL);
#ifdef __EMSCRIPTEN__
	// The canvas follows the size of the browser window; resizes reach the game as the usual resize events.
	if (m_window)
		emscripten_glfw_make_canvas_resizable(m_window, "window", nullptr);
#endif

	if (background)
	{
		glfwWindowHint(GLFW_FOCUSED, GLFW_TRUE);
		glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_TRUE);
#ifdef _WIN32
		if (m_window)
		{
			HWND handle = glfwGetWin32Window(m_window);
			SetWindowPos(handle, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		}
#endif
	}

	std::lock_guard lock{ s_windows_mutex };
	s_windows.emplace(m_window, this);
}

ax::Window::~Window()
{
	m_particleSystem.shutdown();
	if (m_window)
	{
		{
			std::lock_guard lock{ s_windows_mutex };
			s_windows.erase(m_window);

			if (s_windows.size() == 0)
			{
				// The last window takes down the shared GPU state while the device is still alive, in this order:
				// users of the renderers first, then the renderers, then the destroys their releases queued.
				DebugShapes::clear();
				TextureFilter::shutdown();
				ShapeRenderer::shutdown();
				MeshRenderer::shutdown();
				MaterialRenderer::shutdown();
				gpu::destroy_released();
				if (s_imgui_initialized)
				{
					ImGui_ImplGlfw_Shutdown();
					ImGui_ImplWGPU_Shutdown();
					s_imgui_initialized = false;
				}
			}
		}
#ifdef _WIN32
		const auto hwnd{ glfwGetWin32Window(m_window) };
		{
			std::lock_guard lock{ s_redirectMutex };
			::RemoveWindowSubclass(hwnd, raw_windows_event, s_window_subclass_id);
			s_redirectHandles.erase(hwnd);
		}
#endif
		glfwDestroyWindow(m_window);
	}

	if (m_surface.Get() != nullptr)
		m_surface.Unconfigure();
}

void ax::Window::resize_event_handler(GLFWwindow* window, int width, int height)
{
	std::lock_guard lock{ s_windows_mutex };
	auto it = s_windows.find(window);
	if (it != s_windows.end())
	{
		if (it->second == nullptr)
		{
			spdlog::error("Window list contains null window?");
			return;
		}

		it->second->m_width = width == 0 ? 1 : width;
		it->second->m_height = height == 0 ? 1 : height;
		it->second->create_surfaces();
		it->second->m_resizeEventHandler.fire({ static_cast<uint32_t>(it->second->m_width), static_cast<uint32_t>(it->second->m_height) });
	}
}

bool ax::setup_glfw()
{
	LogTimer _timer{ "glfw setup" };

	glfwSetErrorCallback(glfw_error_callback);

	if (!glfwInit())
	{
		spdlog::error("glfw init failed");
		return false;
	}

	glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
	glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
	
	return true;
}

void ax::teardown_glfw()
{
	glfwTerminate();
}

bool ax::Window::create_surfaces()
{
	//
	// Surface
	//
	wgpu::SurfaceCapabilities capabilities{};
	if (m_surface.GetCapabilities(m_adapter, &capabilities) == wgpu::Status::Success)
		m_surfaceFormat = capabilities.formats[0];
	else
	{
		spdlog::error("Failed to get surface capabilities..");
		return false;
	}
	m_surfaceSupportsCopySource =
		(static_cast<uint32_t>(capabilities.usages) & static_cast<uint32_t>(wgpu::TextureUsage::CopySrc)) != 0;
#ifdef __EMSCRIPTEN__
	// A canvas can be configured with any texture usage, though the capabilities the port reports list only rendering.
	m_surfaceSupportsCopySource = true;
#endif

	auto surfaceUsage{ wgpu::TextureUsage::RenderAttachment };
	if (m_surfaceSupportsCopySource)
		surfaceUsage |= wgpu::TextureUsage::CopySrc;

	wgpu::SurfaceConfiguration config
	{
		.nextInChain = nullptr,
		.device = m_device,
		.format = m_surfaceFormat,
		.usage = surfaceUsage,
		.width = m_width,
		.height = m_height,
		.viewFormatCount = 0,
		.viewFormats = nullptr,
		.alphaMode = wgpu::CompositeAlphaMode::Auto,
#ifdef __EMSCRIPTEN__
		// A browser presents every frame in step with the display.
		.presentMode = wgpu::PresentMode::Fifo,
#else
		.presentMode = m_vsync ? wgpu::PresentMode::Fifo : wgpu::PresentMode::Immediate,
#endif
	};

	m_surface.Configure(&config);

	//
	// Depth Texture
	//
	wgpu::TextureDescriptor depthTextureDesc
	{
		.label = "WindowDepth",
		.usage = wgpu::TextureUsage::RenderAttachment,
		.dimension = wgpu::TextureDimension::e2D,
		.size = { m_width, m_height },
		.format = m_depthTextureFormat,
		.mipLevelCount = 1,
		.sampleCount = m_sampleCount,
		.viewFormatCount = 1,
		.viewFormats = &m_depthTextureFormat,
	};
	m_depthTexture = gpu::create_texture(m_device, depthTextureDesc, "Window");

	wgpu::TextureViewDescriptor depthTextureViewDesc
	{
		.format = m_depthTextureFormat,
		.dimension = wgpu::TextureViewDimension::e2D,
		.baseMipLevel = 0,
		.mipLevelCount = 1,
		.baseArrayLayer = 0,
		.arrayLayerCount = 1,
		.aspect = wgpu::TextureAspect::DepthOnly,
	};
	m_depthTextureView = m_depthTexture.CreateView(&depthTextureViewDesc);

	wgpu::TextureDescriptor accumulationTextureDesc{};
	accumulationTextureDesc.label = "WindowOitAccumulation";
	accumulationTextureDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
	accumulationTextureDesc.dimension = wgpu::TextureDimension::e2D;
	accumulationTextureDesc.size = { m_width, m_height };
	accumulationTextureDesc.format = wgpu::TextureFormat::RGBA16Float;
	accumulationTextureDesc.mipLevelCount = 1;
	accumulationTextureDesc.sampleCount = m_sampleCount;
	m_oitAccumulationTexture = gpu::create_texture(m_device, accumulationTextureDesc, "Window");
	m_oitAccumulationView = m_oitAccumulationTexture.CreateView();

	wgpu::TextureDescriptor revealageTextureDesc{};
	revealageTextureDesc.label = "WindowOitRevealage";
	revealageTextureDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
	revealageTextureDesc.dimension = wgpu::TextureDimension::e2D;
	revealageTextureDesc.size = { m_width, m_height };
	revealageTextureDesc.format = wgpu::TextureFormat::R8Unorm;
	revealageTextureDesc.mipLevelCount = 1;
	revealageTextureDesc.sampleCount = m_sampleCount;
	m_oitRevealageTexture = gpu::create_texture(m_device, revealageTextureDesc, "Window");
	m_oitRevealageView = m_oitRevealageTexture.CreateView();

	//
	// Setup Default Samplers
	//
	wgpu::SamplerDescriptor samplerNearestDesc
	{
		.addressModeU = wgpu::AddressMode::ClampToEdge,
		.addressModeV = wgpu::AddressMode::ClampToEdge,
		.addressModeW = wgpu::AddressMode::ClampToEdge,
		.magFilter = wgpu::FilterMode::Nearest,
		.minFilter = wgpu::FilterMode::Nearest,
		.mipmapFilter = wgpu::MipmapFilterMode::Nearest,
	};
	m_nearestSampler = m_device.CreateSampler(&samplerNearestDesc);

	wgpu::SamplerDescriptor samplerLinearDesc
	{
		.addressModeU = wgpu::AddressMode::ClampToEdge,
		.addressModeV = wgpu::AddressMode::ClampToEdge,
		.addressModeW = wgpu::AddressMode::ClampToEdge,
		.magFilter = wgpu::FilterMode::Linear,
		.minFilter = wgpu::FilterMode::Linear,
		.mipmapFilter = wgpu::MipmapFilterMode::Linear,
	};
	m_linearSampler = m_device.CreateSampler(&samplerLinearDesc);

	reload_pipeline();
	return true;
}

void ax::Window::set_msaa_enabled(bool enabled)
{
	const std::uint32_t sampleCount{ enabled ? 4u : 1u };
	if (sampleCount == m_requestedSampleCount)
		return;

	m_requestedSampleCount = sampleCount;
	call_deferred([this, sampleCount]()
	{
		if (sampleCount != m_requestedSampleCount || sampleCount == m_sampleCount)
			return;

		const auto previousSampleCount{ m_sampleCount };
		m_sampleCount = sampleCount;
		m_multisampleTexture = {};
		if (!create_surfaces())
		{
			spdlog::error("Failed to reconfigure the rendering surfaces for {}x MSAA.", sampleCount);
			m_sampleCount = previousSampleCount;
			m_requestedSampleCount = previousSampleCount;
			m_multisampleTexture = {};
			create_surfaces();
			return;
		}

		if (s_imgui_initialized && !ImGui_ImplWGPU_SetMultisampleCount(sampleCount))
		{
			spdlog::error("Failed to rebuild the ImGui pipeline for {}x MSAA; restoring {}x MSAA.",
				sampleCount, previousSampleCount);
			m_sampleCount = previousSampleCount;
			m_requestedSampleCount = previousSampleCount;
			m_multisampleTexture = {};
			create_surfaces();
			if (!ImGui_ImplWGPU_SetMultisampleCount(previousSampleCount))
				spdlog::error("Failed to restore the ImGui pipeline to {}x MSAA.", previousSampleCount);
		}
	});
}

bool ax::Window::capture_next_frame(const std::filesystem::path& path)
{
	if (!m_surfaceSupportsCopySource || path.empty())
		return false;

	std::lock_guard lock{ m_frameImageRequestMutex };
	if (m_frameImageRequest.has_value())
		return false;

	m_frameImageRequest = FrameImageRequest{ .outputPath = path };
	return true;
}

bool ax::Window::compare_next_frame(Texture& reference, std::shared_ptr<Texture> referenceLease)
{
	if (!m_surfaceSupportsCopySource)
		return false;

	std::lock_guard lock{ m_frameImageRequestMutex };
	if (m_frameImageRequest.has_value())
		return false;

	m_frameImageRequest = FrameImageRequest{ .reference = &reference, .referenceLease = std::move(referenceLease) };
	return true;
}

ax::WindowFrameImageEvent ax::Window::read_frame_image
(
	const FrameImageRequest& request,
	wgpu::Buffer& readback,
	uint32_t bytesPerRow
)
{
	WindowFrameImageEvent result
	{
		.compared = request.reference != nullptr,
	};

	struct MapResult
	{
		std::atomic<bool> complete{ false };
		std::atomic<bool> succeeded{ false };
	};
	const auto mapResult{ std::make_shared<MapResult>() };
	const auto bufferSize{ static_cast<uint64_t>(bytesPerRow) * m_height };
	readback.MapAsync(wgpu::MapMode::Read, 0, bufferSize, wgpu::CallbackMode::AllowSpontaneous,
		[mapResult](wgpu::MapAsyncStatus status, wgpu::StringView)
		{
			mapResult->succeeded.store(status == wgpu::MapAsyncStatus::Success, std::memory_order_relaxed);
			mapResult->complete.store(true, std::memory_order_release);
		});

	const auto deadline{ std::chrono::steady_clock::now() + std::chrono::seconds{ 10 } };
	while (!mapResult->complete.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
	{
		ax::poll_device(m_device);
	}
	if (!mapResult->complete.load(std::memory_order_acquire))
	{
		result.message = "Timed out reading back the rendered frame.";
		return result;
	}
	if (!mapResult->succeeded.load(std::memory_order_relaxed))
	{
		result.message = "Failed to map the rendered frame readback buffer.";
		return result;
	}

	const auto* const mapped{ static_cast<const uint8_t*>(readback.GetConstMappedRange()) };
	if (mapped == nullptr)
	{
		readback.Unmap();
		result.message = "Failed to access the rendered frame readback data.";
		return result;
	}

	const auto rowBytes{ static_cast<size_t>(m_width) * 4 };
	std::vector<uint8_t> rgbaPixels{};
	rgbaPixels.resize(rowBytes * m_height);
	const bool bgraFormat{
		m_surfaceFormat == wgpu::TextureFormat::BGRA8Unorm
			|| m_surfaceFormat == wgpu::TextureFormat::BGRA8UnormSrgb
	};
	const bool rgbaFormat{
		m_surfaceFormat == wgpu::TextureFormat::RGBA8Unorm
			|| m_surfaceFormat == wgpu::TextureFormat::RGBA8UnormSrgb
	};
	if (!bgraFormat && !rgbaFormat)
	{
		readback.Unmap();
		result.message = "Unsupported surface format for frame image comparison.";
		return result;
	}

	for (uint32_t y{ 0 }; y < m_height; ++y)
	{
		const auto* const source{ mapped + static_cast<size_t>(y) * bytesPerRow };
		auto* const destination{ rgbaPixels.data() + static_cast<size_t>(y) * rowBytes };
		if (bgraFormat)
		{
			for (uint32_t x{ 0 }; x < m_width; ++x)
			{
				destination[x * 4] = source[x * 4 + 2];
				destination[x * 4 + 1] = source[x * 4 + 1];
				destination[x * 4 + 2] = source[x * 4];
				destination[x * 4 + 3] = source[x * 4 + 3];
			}
		}
		else
			std::memcpy(destination, source, rowBytes);
	}
	readback.Unmap();

	if (request.reference == nullptr)
	{
		// The window is opaque, so saved frames should be too (the clear colour has zero alpha).
		for (size_t i{ 3 }; i < rgbaPixels.size(); i += 4)
			rgbaPixels[i] = 255;
		const auto saveResult{ write_png(request.outputPath, m_width, m_height, 4, rgbaPixels.data(), static_cast<uint32_t>(rowBytes)) };
		result.success = saveResult == Error::Success;
		result.matches = result.success;
		if (!result.success)
			result.message = "Failed to save captured frame to '" + request.outputPath.string() + "'.";
		return result;
	}

	const auto& reference{ *request.reference };
	if (reference.m_width != m_width || reference.m_height != m_height)
	{
		result.message = std::format
		(
			"Reference image is {}x{}, but the rendered frame is {}x{}.",
			reference.m_width, reference.m_height, m_width, m_height
		);
		return result;
	}

	std::vector<uint8_t> gpuReferencePixels{};
	uint32_t referenceChannels{ reference.m_channels };
	const bool hasCpuPixels{ reference.m_stbiPtr != nullptr || !reference.m_pixels.empty() };
	const uint8_t* referencePixels{ reference.m_stbiPtr
		? static_cast<const uint8_t*>(reference.m_stbiPtr)
		: reference.m_pixels.data() };
	if (reference.m_gpuModified || !hasCpuPixels)
	{
		if (reference.m_device.Get() == nullptr || reference.m_texture.Get() == nullptr)
		{
			result.message = "Reference image has no readable GPU texture.";
			return result;
		}

		const uint64_t rowBytes{ static_cast<uint64_t>(reference.m_width) * 4 };
		const uint64_t paddedRowBytes{ (rowBytes + 255) & ~uint64_t{ 255 } };
		if (paddedRowBytes > std::numeric_limits<uint32_t>::max())
		{
			result.message = "Reference image row size exceeds WebGPU limits.";
			return result;
		}
		const uint64_t bufferSize{ paddedRowBytes * reference.m_height };

		wgpu::BufferDescriptor readbackDesc{};
		readbackDesc.size = bufferSize;
		readbackDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
		readbackDesc.label = "Frame comparison reference readback";
		auto referenceReadback{ gpu::create_buffer(reference.m_device, readbackDesc, "Readback") };

		wgpu::CommandEncoderDescriptor encoderDesc{};
		encoderDesc.label = "Frame comparison reference readback encoder";
		auto encoder{ reference.m_device.CreateCommandEncoder(&encoderDesc) };
		wgpu::TexelCopyTextureInfo source{};
		source.texture = reference.m_texture;
		wgpu::TexelCopyBufferInfo destination{};
		destination.buffer = referenceReadback;
		destination.layout.bytesPerRow = static_cast<uint32_t>(paddedRowBytes);
		destination.layout.rowsPerImage = reference.m_height;
		const wgpu::Extent3D extent{ reference.m_width, reference.m_height, 1 };
		encoder.CopyTextureToBuffer(&source, &destination, &extent);
		auto command{ encoder.Finish() };
		reference.m_device.GetQueue().Submit(1, &command);

		struct ReferenceMapResult
		{
			std::atomic<bool> complete{ false };
			std::atomic<bool> succeeded{ false };
		};
		const auto mapResult{ std::make_shared<ReferenceMapResult>() };
		referenceReadback.MapAsync(wgpu::MapMode::Read, 0, bufferSize, wgpu::CallbackMode::AllowSpontaneous,
			[mapResult](wgpu::MapAsyncStatus status, wgpu::StringView)
			{
				mapResult->succeeded.store(status == wgpu::MapAsyncStatus::Success, std::memory_order_relaxed);
				mapResult->complete.store(true, std::memory_order_release);
			});

		const auto deadline{ std::chrono::steady_clock::now() + std::chrono::seconds{ 10 } };
		while (!mapResult->complete.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
		{
			ax::poll_device(reference.m_device);
		}
		if (!mapResult->complete.load(std::memory_order_acquire))
		{
			result.message = "Timed out reading back the reference image.";
			return result;
		}
		if (!mapResult->succeeded.load(std::memory_order_relaxed))
		{
			result.message = "Failed to map the reference image readback buffer.";
			return result;
		}

		const auto* const mapped{ static_cast<const uint8_t*>(referenceReadback.GetConstMappedRange()) };
		if (mapped == nullptr)
		{
			referenceReadback.Unmap();
			result.message = "Failed to access the reference image readback data.";
			return result;
		}
		gpuReferencePixels.resize(static_cast<size_t>(rowBytes) * reference.m_height);
		for (uint32_t y{ 0 }; y < reference.m_height; ++y)
			std::memcpy(gpuReferencePixels.data() + static_cast<size_t>(y) * rowBytes,
				mapped + static_cast<size_t>(y) * paddedRowBytes, static_cast<size_t>(rowBytes));
		referenceReadback.Unmap();
		referencePixels = gpuReferencePixels.data();
		referenceChannels = 4;
	}

	if (referencePixels == nullptr || referenceChannels == 0 || referenceChannels > 4)
	{
		result.message = "Reference image has no readable pixel data.";
		return result;
	}

	const auto pixelCount{ static_cast<uint64_t>(m_width) * m_height };
	constexpr uint8_t s_channelTolerance{ 2 };
	uint64_t differingPixels{ 0 };
	uint32_t maxChannelDifference{ 0 };
	for (uint64_t i{ 0 }; i < pixelCount; ++i)
	{
		const auto* const source{ referencePixels + i * referenceChannels };
		const std::array<uint8_t, 4> expected
		{
			source[0],
			referenceChannels <= 2 ? source[0] : source[1],
			referenceChannels <= 2 ? source[0] : source[2],
			referenceChannels == 2 ? source[1] : referenceChannels == 4 ? source[3] : uint8_t{ 255 },
		};

		bool pixelDiffers{ false };
		for (uint32_t channel{ 0 }; channel < 4; ++channel)
		{
			const auto actual{ rgbaPixels[i * 4 + channel] };
			const auto difference{ static_cast<uint32_t>(std::abs(static_cast<int>(actual) - expected[channel])) };
			maxChannelDifference = std::max(maxChannelDifference, difference);
			pixelDiffers = pixelDiffers || difference > s_channelTolerance;
		}
		if (pixelDiffers)
			++differingPixels;
	}

	result.success = true;
	result.pixelCount = static_cast<uint32_t>(pixelCount);
	result.differingPixels = static_cast<uint32_t>(differingPixels);
	result.maxChannelDifference = maxChannelDifference;
	result.matches = differingPixels <= std::max<uint64_t>(1, pixelCount / 1000);
	if (!result.matches)
	{
		result.message = std::format
		(
			"{} of {} pixels differ by more than {} channel levels (maximum difference {}).",
			result.differingPixels, result.pixelCount, s_channelTolerance, result.maxChannelDifference
		);

		std::vector<uint8_t> encodedImage{};
		const auto encodeResult{ encode_png(m_width, m_height, 4, rgbaPixels.data(), static_cast<uint32_t>(rowBytes), encodedImage) };
		if (encodeResult == Error::Success)
			result.imageData.assign(reinterpret_cast<const char*>(encodedImage.data()), encodedImage.size());
		else
		{
			result.message += std::format(" Failed to encode the actual frame preview ({})", get_error_name(encodeResult));
			spdlog::error("Failed to encode the actual frame preview: {}", get_error_name(encodeResult));
		}
	}
	return result;
}

bool ax::Window::init_webgpu(wgpu::BackendType backendType)
{
	//
	// Get wgpu Instance
	//
	wgpu::InstanceDescriptor desc{};
	wgpu::Instance& instance{ m_instance };
	desc.nextInChain = nullptr;

	static const auto s_timed_wait_any = wgpu::InstanceFeatureName::TimedWaitAny;
#ifdef __EMSCRIPTEN__
	wgpu::InstanceDescriptor instanceDesc
	{
		.requiredFeatureCount = 1,
		.requiredFeatures = &s_timed_wait_any
	};
	instance = wgpu::CreateInstance(&instanceDesc);

	//
	// Get Adapter
	//
	// The browser picks the backend, so the requested one is ignored.
	wgpu::RequestAdapterOptions options
	{
		.featureLevel = wgpu::FeatureLevel::Core,
	};
	(void)backendType;
#else
	// Dawn loads d3dcompiler_47.dll / vulkan-1.dll with LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR, which only
	// accepts absolute paths, so the system directory has to be given to it explicitly.
	dawn::native::DawnInstanceDescriptor dawnDesc{};
#ifdef _WIN32
	char systemDir[MAX_PATH]{};
	const UINT systemDirLen{ ::GetSystemDirectoryA(systemDir, MAX_PATH) };
	std::string systemPath{ systemDir, systemDirLen };
	systemPath += '\\';
	const char* searchPaths[]{ systemPath.c_str() };
	dawnDesc.additionalRuntimeSearchPathsCount = 1;
	dawnDesc.additionalRuntimeSearchPaths = searchPaths;
#endif

	wgpu::InstanceDescriptor instanceDesc
	{
		.nextInChain = &dawnDesc,
		.requiredFeatureCount = 1,
		.requiredFeatures = &s_timed_wait_any
	};
	instance = wgpu::CreateInstance(&instanceDesc);

	//
	// Get Adapter
	//
	// D3D12 compiles shaders with FXC (d3dcompiler_47.dll, part of Windows) rather than DXC, so dxcompiler.dll and
	// dxil.dll need not ship with the application. The engine uses no feature that requires DXC.
	static const char* const s_disabled_adapter_toggles[]{ "use_dxc" };
	wgpu::DawnTogglesDescriptor adapterToggles{};
	adapterToggles.disabledToggleCount = std::size(s_disabled_adapter_toggles);
	adapterToggles.disabledToggles = s_disabled_adapter_toggles;

	wgpu::RequestAdapterOptions options
	{
		.nextInChain = &adapterToggles,
		.featureLevel = wgpu::FeatureLevel::Core,
		.backendType = backendType
	};
#endif

	auto adapter_callback =
		[](wgpu::RequestAdapterStatus status, wgpu::Adapter adapter, wgpu::StringView message, void* userdata)
		{
			if (status != wgpu::RequestAdapterStatus::Success)
			{
				spdlog::error("Failed to get an adapter: {}", message.data);
				return;
			}
			*static_cast<wgpu::Adapter*>(userdata) = adapter;
		};

	const auto callbackMode{ wgpu::CallbackMode::WaitAnyOnly };
	void* userdata{ &m_adapter };
	instance.WaitAny(instance.RequestAdapter(&options, callbackMode, adapter_callback, userdata), UINT64_MAX);
	if (m_adapter == nullptr)
	{
		spdlog::error("RequestAdapter failed");
		return false;
	}

	//
	// Get Device
	//
	wgpu::Limits limits
	{
		.nextInChain = nullptr,
		.maxBindGroups = 2,
		.maxVertexBuffers = 1,
		.maxBufferSize = 150000 * sizeof(wgpu::VertexAttribute),
		.maxVertexAttributes = 5,
	};
	// Compute-heavy modules (GPU simulations) may use as much storage as the adapter offers. Stay within the WebGPU
	// defaults (8 storage buffers a stage, 128 MiB a binding) to run everywhere; these only raise what is allowed.
	{
		wgpu::Limits supported{};
		if (m_adapter.GetLimits(&supported) == wgpu::Status::Success)
		{
			constexpr std::uint64_t s_storage_cap{ 1ull << 30 };
			limits.maxStorageBufferBindingSize = std::min<std::uint64_t>(supported.maxStorageBufferBindingSize, s_storage_cap);
			limits.maxBufferSize = std::max<std::uint64_t>(limits.maxBufferSize,
				std::min<std::uint64_t>(supported.maxBufferSize, s_storage_cap));
			limits.maxStorageBuffersPerShaderStage = std::min<std::uint32_t>(supported.maxStorageBuffersPerShaderStage, 16u);
			limits.maxComputeWorkgroupStorageSize = supported.maxComputeWorkgroupStorageSize;
			// 3D renderers bind more (per-frame, per-material, per-object and per-pass groups), write G-buffers and
			// sample texture arrays: raise these to what the adapter offers, within the WebGPU defaults' spirit.
			limits.maxBindGroups = std::min<std::uint32_t>(supported.maxBindGroups, 4u);
			limits.maxVertexBuffers = std::min<std::uint32_t>(supported.maxVertexBuffers, 8u);
			limits.maxVertexAttributes = std::min<std::uint32_t>(supported.maxVertexAttributes, 16u);
			limits.maxColorAttachments = std::min<std::uint32_t>(supported.maxColorAttachments, 8u);
			limits.maxColorAttachmentBytesPerSample = std::min<std::uint32_t>(supported.maxColorAttachmentBytesPerSample, 64u);
			limits.maxSampledTexturesPerShaderStage = std::min<std::uint32_t>(supported.maxSampledTexturesPerShaderStage, 16u);
			limits.maxTextureArrayLayers = std::min<std::uint32_t>(supported.maxTextureArrayLayers, 2048u);
			limits.maxTextureDimension2D = std::min<std::uint32_t>(supported.maxTextureDimension2D, 16384u);
			limits.maxTextureDimension3D = std::min<std::uint32_t>(supported.maxTextureDimension3D, 2048u);
		}
	}

	wgpu::DeviceDescriptor deviceDescriptor{};
	deviceDescriptor.requiredLimits = &limits;
	// Optional features, each used where the adapter has it: timestamp queries time passes on the GPU for profiling
	// (GpuPassTimer); the others let 3D renderers draw many objects from GPU-built indirect buffers and filter
	// floating point textures.
	std::vector<wgpu::FeatureName> features{};
	for (const auto feature : { wgpu::FeatureName::TimestampQuery, wgpu::FeatureName::IndirectFirstInstance,
		wgpu::FeatureName::MultiDrawIndirect, wgpu::FeatureName::Float32Filterable, wgpu::FeatureName::RG11B10UfloatRenderable })
		if (m_adapter.HasFeature(feature))
			features.push_back(feature);
	deviceDescriptor.requiredFeatureCount = features.size();
	deviceDescriptor.requiredFeatures = features.data();

	// Keeps compiled shaders between runs, so only the first run pays for compiling them.
#ifndef __EMSCRIPTEN__
	wgpu::DawnCacheDeviceDescriptor cacheDescriptor{};
	if (m_gpuCache)
	{
		cacheDescriptor.SetDawnLoadCacheDataCallback
		(
			[](std::span<const std::byte> key, std::span<std::byte> value, GpuBlobCache* cache) -> size_t
			{
				return cache->load(key, value);
			},
			m_gpuCache.get()
		);
		cacheDescriptor.SetDawnStoreCacheDataCallback
		(
			[](std::span<const std::byte> key, std::span<const std::byte> value, GpuBlobCache* cache)
			{
				cache->store(key, value);
			},
			m_gpuCache.get()
		);
		deviceDescriptor.nextInChain = &cacheDescriptor;
	}
	// Dawn rounds timestamps (to blur timing attacks in browsers); profiling wants them exact.
	static const char* s_disabled_toggles[]{ "timestamp_quantization" };
	wgpu::DawnTogglesDescriptor togglesDescriptor{};
	togglesDescriptor.disabledToggleCount = 1;
	togglesDescriptor.disabledToggles = s_disabled_toggles;
	togglesDescriptor.nextInChain = deviceDescriptor.nextInChain;
	deviceDescriptor.nextInChain = &togglesDescriptor;
#endif

	deviceDescriptor.SetUncapturedErrorCallback
	(
		[](const wgpu::Device&, wgpu::ErrorType error_type, wgpu::StringView message)
		{
			spdlog::error("Error: {} - message: {}", (uint32_t)error_type, message.data);
			ax::gpu::record_error(std::string_view{ message.data, message.length });
		}
	);
	deviceDescriptor.SetDeviceLostCallback
	(
		// Whenever it happens: nothing processes the instance's events, so a loss would otherwise never be reported.
		wgpu::CallbackMode::AllowSpontaneous,
		[](const wgpu::Device&, wgpu::DeviceLostReason reason, wgpu::StringView message)
		{
			// Destroying the device at shutdown reports a loss too; that one is expected.
			if (reason != wgpu::DeviceLostReason::Destroyed)
			{
				spdlog::error("Device Lost: {} - message: {}", (uint32_t)reason, message.data);
				ax::gpu::record_error("device lost: " + std::string{ message.data, message.length });
				ax::gpu::set_device_lost(true);
			}
		}
	);

	auto device_callback =
		[](wgpu::RequestDeviceStatus status, wgpu::Device device, wgpu::StringView message, void* userData)
		{
			if (status != wgpu::RequestDeviceStatus::Success)
			{
				spdlog::error("Failed to get a device: {}", message.data);
				return;
			}
			*static_cast<wgpu::Device*>(userData) = device;
		};

	instance.WaitAny(m_adapter.RequestDevice(&deviceDescriptor, callbackMode, device_callback, (void*)&m_device), UINT64_MAX);
	if (m_device == nullptr)
	{
		spdlog::error("RequestDevice failed");
		return false;
	}

	m_queue = m_device.GetQueue();
	m_interfaceTimer.init(m_device);
	m_frameTimer.init(m_device);

	//
	// Main Surface
	//
#ifdef __EMSCRIPTEN__
	wgpu::EmscriptenSurfaceSourceCanvasHTMLSelector canvasSource{};
	canvasSource.selector = "#canvas";
	wgpu::SurfaceDescriptor surfaceDescriptor{ .nextInChain = &canvasSource };
	m_surface = instance.CreateSurface(&surfaceDescriptor);
#else
	m_surface = wgpu::Surface{ glfwGetWGPUSurface(instance.Get(), m_window) };
#endif

	return create_surfaces();
}

void ax::Window::reload_pipeline()
{
	LogTimer _timer{ "pipeline load" };

	wgpu::ShaderModuleDescriptor shaderDesc{};
	wgpu::ShaderSourceWGSL shaderCodeDesc;
	shaderCodeDesc.code = embedded_text(s_basic_shader);
	shaderDesc.nextInChain = &shaderCodeDesc;
	m_shader = m_device.CreateShaderModule(&shaderDesc);

	wgpu::ShaderModuleDescriptor sdfShaderDesc{};
	wgpu::ShaderSourceWGSL sdfShaderCodeDesc;
	sdfShaderCodeDesc.code = embedded_text(s_sdf_shader);
	sdfShaderDesc.nextInChain = &sdfShaderCodeDesc;
	m_sdfShader = m_device.CreateShaderModule(&sdfShaderDesc);

	wgpu::RenderPipelineDescriptor pipelineDesc{};

	// Depth buffer
	wgpu::DepthStencilState depthStencilState = {};
	depthStencilState.format = m_depthTextureFormat;
	// Use reverse depth so higher z-index values are closer to the camera.
	depthStencilState.depthWriteEnabled = wgpu::OptionalBool::True;
	depthStencilState.depthCompare = wgpu::CompareFunction::GreaterEqual;
	depthStencilState.stencilFront.compare = wgpu::CompareFunction::Always;
	depthStencilState.stencilFront.failOp = wgpu::StencilOperation::Keep;
	depthStencilState.stencilFront.depthFailOp = wgpu::StencilOperation::Keep;
	depthStencilState.stencilFront.passOp = wgpu::StencilOperation::Keep;
	depthStencilState.stencilBack.compare = wgpu::CompareFunction::Always;
	depthStencilState.stencilBack.failOp = wgpu::StencilOperation::Keep;
	depthStencilState.stencilBack.depthFailOp = wgpu::StencilOperation::Keep;
	depthStencilState.stencilBack.passOp = wgpu::StencilOperation::Keep;
	pipelineDesc.depthStencil = &depthStencilState;

	// Vertex
	pipelineDesc.vertex.bufferCount = 0;
	pipelineDesc.vertex.buffers = nullptr;
	pipelineDesc.vertex.module = m_shader;
	pipelineDesc.vertex.entryPoint = "vs_main";
	pipelineDesc.vertex.constantCount = 0;
	pipelineDesc.vertex.constants = nullptr;

	// Topology
	pipelineDesc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
	pipelineDesc.primitive.stripIndexFormat = wgpu::IndexFormat::Undefined;
	pipelineDesc.primitive.frontFace = wgpu::FrontFace::CCW;
	pipelineDesc.primitive.cullMode = wgpu::CullMode::None;

	// Fragment Setup
	wgpu::FragmentState fragmentState;
	fragmentState.module = m_shader;
	fragmentState.entryPoint = "fs_opaque";
	fragmentState.constantCount = 0;
	fragmentState.constants = nullptr;
	wgpu::ColorTargetState colorTarget;
	colorTarget.format = m_surfaceFormat;
	colorTarget.blend = nullptr;
	colorTarget.writeMask = wgpu::ColorWriteMask::All;
	fragmentState.targetCount = 1;
	fragmentState.targets = &colorTarget;
	pipelineDesc.fragment = &fragmentState;

	// Multisampling (x4)
	pipelineDesc.multisample.count = m_sampleCount;
	pipelineDesc.multisample.mask = ~0u;
	pipelineDesc.multisample.alphaToCoverageEnabled = false;

	// SpriteGpuData matches the WGSL instance layout.
	m_uniformStride = SpriteGpuData::gpuDataSize;
	wgpu::BufferDescriptor bufferDesc{};
	bufferDesc.size = static_cast<uint64_t>(m_uniformStride) * static_cast<uint64_t>(m_uniformsCapacity);
	bufferDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Storage;
	bufferDesc.mappedAtCreation = false;
	bufferDesc.label = "SpriteBatch";
	m_uniforms = gpu::create_buffer(m_device, bufferDesc, "Window");
	bufferDesc.size = static_cast<uint64_t>(SdfSpriteGpuData::gpuDataSize) * static_cast<uint64_t>(m_sdfUniformsCapacity);
	bufferDesc.label = "SdfSpriteBatch";
	m_sdfUniforms = gpu::create_buffer(m_device, bufferDesc, "Window");

	// Viewport
	wgpu::BufferDescriptor vpDesc{};
	vpDesc.size = 8 * sizeof(float);
	vpDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Uniform;
	vpDesc.mappedAtCreation = false;
	vpDesc.label = "ViewportUBO";
	m_viewportBuffer = gpu::create_buffer(m_device, vpDesc, "Window");

	auto vpEntries{ std::vector<wgpu::BindGroupEntry>{ 1 } };
	vpEntries[0].binding = 0;
	vpEntries[0].buffer = m_viewportBuffer;
	vpEntries[0].offset = 0;
	vpEntries[0].size = vpDesc.size;

	//
	// Bind Groups
	//

	auto bindGroupEntries{ std::vector<wgpu::BindGroupLayoutEntry>{ 3 } };

	// Uniforms
	bindGroupEntries[0].binding = 0;
	bindGroupEntries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
	bindGroupEntries[0].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
	// Ordinary and distance-field sprites bind buffers of different element sizes to the same layout.
	bindGroupEntries[0].buffer.minBindingSize = 0;
	bindGroupEntries[0].buffer.hasDynamicOffset = false;
	

	// Texture
	bindGroupEntries[1].binding = 1;
	bindGroupEntries[1].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
	bindGroupEntries[1].texture.sampleType = wgpu::TextureSampleType::Float;
	bindGroupEntries[1].texture.viewDimension = wgpu::TextureViewDimension::e2D;
	
	// Sampler
	bindGroupEntries[2].binding = 2;
	bindGroupEntries[2].visibility = wgpu::ShaderStage::Fragment;
	bindGroupEntries[2].sampler.type = wgpu::SamplerBindingType::Filtering;

	// Viewport
	auto globalEntries{ std::vector<wgpu::BindGroupLayoutEntry>{ 1 } };
	globalEntries[0].binding = 0;
	globalEntries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
	globalEntries[0].buffer.type = wgpu::BufferBindingType::Uniform;
	globalEntries[0].buffer.minBindingSize = static_cast<uint64_t>(8 * sizeof(float));

	//
	// Layout
	//
	
	// Group 0
	wgpu::BindGroupLayoutDescriptor layoutDesc{};
	layoutDesc.entryCount = bindGroupEntries.size();
	layoutDesc.entries = bindGroupEntries.data();
	m_groupLayout = m_device.CreateBindGroupLayout(&layoutDesc);

	// Group 1
	wgpu::BindGroupLayoutDescriptor globalLayoutDesc{};
	globalLayoutDesc.entryCount = globalEntries.size();
	globalLayoutDesc.entries = globalEntries.data();
	m_globalLayout = m_device.CreateBindGroupLayout(&globalLayoutDesc);

	// Bind em
	wgpu::BindGroupLayout layouts[2] = { m_groupLayout, m_globalLayout };
	wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{};
	pipelineLayoutDesc.bindGroupLayoutCount = 2;
	pipelineLayoutDesc.bindGroupLayouts = layouts;
	wgpu::PipelineLayout layout{ m_device.CreatePipelineLayout(&pipelineLayoutDesc) };

	wgpu::BindGroupDescriptor vpBindDesc{};
	vpBindDesc.layout = m_globalLayout;
	vpBindDesc.entryCount = vpEntries.size();
	vpBindDesc.entries = vpEntries.data();
	m_viewportBindGroup = m_device.CreateBindGroup(&vpBindDesc);
	for (std::size_t segment{}; segment < m_segmentViewportBuffers.size(); ++segment)
	{
		vpDesc.label = "InterfaceSegmentViewportUBO";
		m_segmentViewportBuffers[segment] = gpu::create_buffer(m_device, vpDesc, "Window");
		auto segmentEntries{ vpEntries };
		segmentEntries[0].buffer = m_segmentViewportBuffers[segment];
		auto segmentBindDesc{ vpBindDesc };
		segmentBindDesc.entries = segmentEntries.data();
		m_segmentViewportBindGroups[segment] = m_device.CreateBindGroup(&segmentBindDesc);
	}

	//
	// Pipeline
	//
	pipelineDesc.layout = layout;
	m_pipeline = m_device.CreateRenderPipeline(&pipelineDesc);

	{
		// Sprite silhouettes for the radiance cascades: single sampled, no depth, into the scene format.
		auto occluderDesc{ pipelineDesc };
		auto occluderFragment{ fragmentState };
		auto occluderTarget{ colorTarget };
		occluderTarget.format = radiance_scene_format;
		occluderTarget.blend = nullptr;
		occluderFragment.entryPoint = "fs_radiance_occluder";
		occluderFragment.targets = &occluderTarget;
		occluderDesc.fragment = &occluderFragment;
		occluderDesc.depthStencil = nullptr;
		occluderDesc.multisample.count = 1;
		// The cuts in group 2: what is drawn beneath one casts no ambient occlusion, blocks no traced light and shows no
		// surface.
		wgpu::BindGroupLayoutEntry cutEntry{};
		cutEntry.binding = 0;
		cutEntry.visibility = wgpu::ShaderStage::Fragment;
		cutEntry.buffer.type = wgpu::BufferBindingType::Uniform;
		cutEntry.buffer.minBindingSize = s_ao_cuts_bytes;
		wgpu::BindGroupLayoutDescriptor cutLayoutDesc{};
		cutLayoutDesc.entryCount = 1;
		cutLayoutDesc.entries = &cutEntry;
		m_aoCutLayout = m_device.CreateBindGroupLayout(&cutLayoutDesc);
		for (std::size_t set{}; set < m_aoCutBuffers.size(); ++set)
		{
			wgpu::BufferDescriptor cutDesc{};
			cutDesc.label = "AmbientOcclusionCutsUBO";
			cutDesc.size = s_ao_cuts_bytes;
			cutDesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
			m_aoCutBuffers[set] = gpu::create_buffer(m_device, cutDesc, "Window");
			wgpu::BindGroupEntry entry{};
			entry.binding = 0;
			entry.buffer = m_aoCutBuffers[set];
			entry.size = s_ao_cuts_bytes;
			wgpu::BindGroupDescriptor bindDesc{};
			bindDesc.layout = m_aoCutLayout;
			bindDesc.entryCount = 1;
			bindDesc.entries = &entry;
			m_aoCutBindGroups[set] = m_device.CreateBindGroup(&bindDesc);
		}
		const wgpu::BindGroupLayout aoLayouts[3]{ m_groupLayout, m_globalLayout, m_aoCutLayout };
		wgpu::PipelineLayoutDescriptor aoLayoutDesc{};
		aoLayoutDesc.bindGroupLayoutCount = 3;
		aoLayoutDesc.bindGroupLayouts = aoLayouts;
		occluderDesc.layout = m_device.CreatePipelineLayout(&aoLayoutDesc);
		occluderDesc.label = "Radiance occluder sprites";
		m_radianceOccluderPipeline = m_device.CreateRenderPipeline(&occluderDesc);
		// And for ambient occlusion: coverage only, into its single channel masks.
		occluderTarget.format = ao_mask_format;
		occluderFragment.entryPoint = "fs_ao_silhouette";
		occluderDesc.label = "Ambient occlusion caster sprites";
		m_aoCasterPipeline = m_device.CreateRenderPipeline(&occluderDesc);
		{
			// Surfaces: normals and glow into the lighting's two surface targets, depth tested among themselves, with the
			// cuts beside the surface texture.
			std::array<wgpu::BindGroupLayoutEntry, 2> surfaceEntries{ cutEntry, {} };
			auto& surfaceEntry{ surfaceEntries[1] };
			surfaceEntry.binding = 1;
			surfaceEntry.visibility = wgpu::ShaderStage::Fragment;
			surfaceEntry.texture.sampleType = wgpu::TextureSampleType::Float;
			surfaceEntry.texture.viewDimension = wgpu::TextureViewDimension::e2D;
			wgpu::BindGroupLayoutDescriptor surfaceLayoutDesc{};
			surfaceLayoutDesc.entryCount = surfaceEntries.size();
			surfaceLayoutDesc.entries = surfaceEntries.data();
			m_surfaceTextureLayout = m_device.CreateBindGroupLayout(&surfaceLayoutDesc);
			const wgpu::BindGroupLayout surfaceLayouts[3]{ m_groupLayout, m_globalLayout, m_surfaceTextureLayout };
			wgpu::PipelineLayoutDescriptor surfacePipelineLayoutDesc{};
			surfacePipelineLayoutDesc.bindGroupLayoutCount = 3;
			surfacePipelineLayoutDesc.bindGroupLayouts = surfaceLayouts;
			auto surfaceDesc{ pipelineDesc };
			surfaceDesc.layout = m_device.CreatePipelineLayout(&surfacePipelineLayoutDesc);
			std::array<wgpu::ColorTargetState, 2> surfaceTargets{};
			for (auto& target : surfaceTargets)
			{
				target.format = LightRenderer::surface_format;
				target.writeMask = wgpu::ColorWriteMask::All;
			}
			auto surfaceFragment{ fragmentState };
			surfaceFragment.entryPoint = "fs_surface";
			surfaceFragment.targetCount = surfaceTargets.size();
			surfaceFragment.targets = surfaceTargets.data();
			surfaceDesc.fragment = &surfaceFragment;
			wgpu::DepthStencilState surfaceDepth{};
			surfaceDepth.format = LightRenderer::surface_depth_format;
			surfaceDepth.depthWriteEnabled = wgpu::OptionalBool::True;
			surfaceDepth.depthCompare = wgpu::CompareFunction::GreaterEqual;
			surfaceDesc.depthStencil = &surfaceDepth;
			surfaceDesc.multisample.count = 1;
			surfaceDesc.label = "Sprite surfaces";
			m_surfacePipeline = m_device.CreateRenderPipeline(&surfaceDesc);
		}
		vpDesc.label = "RadianceViewportUBO";
		m_radianceViewportBuffer = gpu::create_buffer(m_device, vpDesc, "Window");
		auto radianceEntries{ vpEntries };
		radianceEntries[0].buffer = m_radianceViewportBuffer;
		auto radianceBindDesc{ vpBindDesc };
		radianceBindDesc.entries = radianceEntries.data();
		m_radianceViewportBindGroup = m_device.CreateBindGroup(&radianceBindDesc);
		for (std::size_t slot{}; slot < m_aoViewportBuffers.size(); ++slot)
		{
			vpDesc.label = "AmbientOcclusionViewportUBO";
			m_aoViewportBuffers[slot] = gpu::create_buffer(m_device, vpDesc, "Window");
			auto aoEntries{ vpEntries };
			aoEntries[0].buffer = m_aoViewportBuffers[slot];
			auto aoBindDesc{ vpBindDesc };
			aoBindDesc.entries = aoEntries.data();
			m_aoViewportBindGroups[slot] = m_device.CreateBindGroup(&aoBindDesc);
		}
	}
	{
		// The disc stand-ins: instanced capsules into the ambient occlusion masks, coverage only.
		wgpu::ShaderModuleDescriptor discShaderDesc{};
		wgpu::ShaderSourceWGSL discShaderCode;
		discShaderCode.code = embedded_text(s_ao_discs_shader);
		discShaderDesc.nextInChain = &discShaderCode;
		const auto discShader{ m_device.CreateShaderModule(&discShaderDesc) };
		std::array<wgpu::BindGroupLayoutEntry, 2> viewEntries{};
		viewEntries[0].binding = 0;
		viewEntries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
		viewEntries[0].buffer.type = wgpu::BufferBindingType::Uniform;
		// The cuts, as the sprites' group 2.
		viewEntries[1].binding = 1;
		viewEntries[1].visibility = wgpu::ShaderStage::Fragment;
		viewEntries[1].buffer.type = wgpu::BufferBindingType::Uniform;
		viewEntries[1].buffer.minBindingSize = s_ao_cuts_bytes;
		wgpu::BindGroupLayoutDescriptor viewLayoutDesc{};
		viewLayoutDesc.entryCount = viewEntries.size();
		viewLayoutDesc.entries = viewEntries.data();
		const auto viewLayout{ m_device.CreateBindGroupLayout(&viewLayoutDesc) };
		wgpu::PipelineLayoutDescriptor discLayoutDesc{};
		discLayoutDesc.bindGroupLayoutCount = 1;
		discLayoutDesc.bindGroupLayouts = &viewLayout;
		wgpu::VertexAttribute discAttribute{ .format = wgpu::VertexFormat::Float32x3, .offset = 0, .shaderLocation = 0 };
		wgpu::VertexBufferLayout discBuffer{};
		discBuffer.stepMode = wgpu::VertexStepMode::Instance;
		discBuffer.arrayStride = sizeof(glm::vec3);
		discBuffer.attributeCount = 1;
		discBuffer.attributes = &discAttribute;
		wgpu::ColorTargetState discTarget{};
		discTarget.format = ao_mask_format;
		discTarget.writeMask = wgpu::ColorWriteMask::All;
		wgpu::FragmentState discFragment{};
		discFragment.module = discShader;
		discFragment.entryPoint = "fs_main";
		discFragment.targetCount = 1;
		discFragment.targets = &discTarget;
		wgpu::RenderPipelineDescriptor discDesc{};
		discDesc.label = "Ambient occlusion disc stand-ins";
		discDesc.layout = m_device.CreatePipelineLayout(&discLayoutDesc);
		discDesc.vertex.module = discShader;
		discDesc.vertex.entryPoint = "vs_main";
		discDesc.vertex.bufferCount = 1;
		discDesc.vertex.buffers = &discBuffer;
		discDesc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
		discDesc.multisample.count = 1;
		discDesc.fragment = &discFragment;
		m_aoDiscPipeline = m_device.CreateRenderPipeline(&discDesc);
		for (std::size_t slot{}; slot < m_aoDiscViewBuffers.size(); ++slot)
		{
			wgpu::BufferDescriptor viewDesc{};
			viewDesc.label = "AmbientOcclusionDiscViewUBO";
			viewDesc.size = 12 * sizeof(float);
			viewDesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
			m_aoDiscViewBuffers[slot] = gpu::create_buffer(m_device, viewDesc, "Window");
			std::array<wgpu::BindGroupEntry, 2> entries{};
			entries[0].binding = 0;
			entries[0].buffer = m_aoDiscViewBuffers[slot];
			entries[0].size = viewDesc.size;
			// Slot 2 sweeps the shadows, slot 3 marks where the discs stand.
			entries[1].binding = 1;
			entries[1].buffer = m_aoCutBuffers[slot];
			entries[1].size = s_ao_cuts_bytes;
			wgpu::BindGroupDescriptor bindDesc{};
			bindDesc.layout = viewLayout;
			bindDesc.entryCount = entries.size();
			bindDesc.entries = entries.data();
			m_aoDiscViewBindGroups[slot] = m_device.CreateBindGroup(&bindDesc);
		}
	}

	wgpu::BlendState spriteBlend{};
	spriteBlend.color.srcFactor = wgpu::BlendFactor::SrcAlpha;
	spriteBlend.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
	spriteBlend.color.operation = wgpu::BlendOperation::Add;
	spriteBlend.alpha.srcFactor = wgpu::BlendFactor::One;
	spriteBlend.alpha.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
	spriteBlend.alpha.operation = wgpu::BlendOperation::Add;
	wgpu::ConstantEntry screenSpaceConstant{};
	screenSpaceConstant.key = "screen_space";
	screenSpaceConstant.value = 1.0;
	colorTarget.blend = &spriteBlend;
	fragmentState.entryPoint = "fs_main";
	pipelineDesc.vertex.constantCount = 1;
	pipelineDesc.vertex.constants = &screenSpaceConstant;
	m_screenSpacePipeline = m_device.CreateRenderPipeline(&pipelineDesc);
	pipelineDesc.vertex.constantCount = 0;
	pipelineDesc.vertex.constants = nullptr;
	colorTarget.blend = nullptr;
	fragmentState.entryPoint = "fs_opaque";

	pipelineDesc.vertex.module = m_sdfShader;
	fragmentState.module = m_sdfShader;
	m_sdfPipeline = m_device.CreateRenderPipeline(&pipelineDesc);
	colorTarget.blend = &spriteBlend;
	fragmentState.entryPoint = "fs_main";
	pipelineDesc.vertex.constantCount = 1;
	pipelineDesc.vertex.constants = &screenSpaceConstant;
	m_sdfScreenSpacePipeline = m_device.CreateRenderPipeline(&pipelineDesc);
	pipelineDesc.vertex.constantCount = 0;
	pipelineDesc.vertex.constants = nullptr;
	colorTarget.blend = nullptr;
	fragmentState.entryPoint = "fs_opaque";
	pipelineDesc.vertex.module = m_shader;
	fragmentState.module = m_shader;

	ShapeRenderer::init(m_device, {
		.colourFormat = m_surfaceFormat,
		.depthFormat = m_depthTextureFormat,
		.sampleCount = m_sampleCount,
	});

	depthStencilState.depthWriteEnabled = wgpu::OptionalBool::False;
	depthStencilState.depthCompare = wgpu::CompareFunction::Greater;
	wgpu::BlendState accumulationBlend{};
	accumulationBlend.color.srcFactor = wgpu::BlendFactor::One;
	accumulationBlend.color.dstFactor = wgpu::BlendFactor::One;
	accumulationBlend.color.operation = wgpu::BlendOperation::Add;
	accumulationBlend.alpha.srcFactor = wgpu::BlendFactor::One;
	accumulationBlend.alpha.dstFactor = wgpu::BlendFactor::One;
	accumulationBlend.alpha.operation = wgpu::BlendOperation::Add;
	wgpu::BlendState revealageBlend{};
	revealageBlend.color.srcFactor = wgpu::BlendFactor::Zero;
	revealageBlend.color.dstFactor = wgpu::BlendFactor::OneMinusSrc;
	revealageBlend.color.operation = wgpu::BlendOperation::Add;
	wgpu::ColorTargetState oitTargets[2]{};
	oitTargets[0].format = wgpu::TextureFormat::RGBA16Float;
	oitTargets[0].blend = &accumulationBlend;
	oitTargets[0].writeMask = wgpu::ColorWriteMask::All;
	oitTargets[1].format = wgpu::TextureFormat::R8Unorm;
	oitTargets[1].blend = &revealageBlend;
	oitTargets[1].writeMask = wgpu::ColorWriteMask::All;
	fragmentState.entryPoint = "fs_oit";
	fragmentState.targetCount = 2;
	fragmentState.targets = oitTargets;
	m_oitPipeline = m_device.CreateRenderPipeline(&pipelineDesc);
	pipelineDesc.vertex.module = m_sdfShader;
	fragmentState.module = m_sdfShader;
	m_sdfOitPipeline = m_device.CreateRenderPipeline(&pipelineDesc);
	pipelineDesc.vertex.module = m_shader;
	fragmentState.module = m_shader;

	wgpu::ShaderModuleDescriptor compositeShaderDesc{};
	wgpu::ShaderSourceWGSL compositeShaderCodeDesc;
	compositeShaderCodeDesc.code = m_sampleCount > 1
		? embedded_text(s_composite_shader) : embedded_text(s_composite_shader_single);
	compositeShaderDesc.nextInChain = &compositeShaderCodeDesc;
	m_compositeShader = m_device.CreateShaderModule(&compositeShaderDesc);

	wgpu::BindGroupLayoutEntry compositeEntries[2]{};
	for (uint32_t i = 0; i < 2; ++i)
	{
		compositeEntries[i].binding = i;
		compositeEntries[i].visibility = wgpu::ShaderStage::Fragment;
		compositeEntries[i].texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;
		compositeEntries[i].texture.viewDimension = wgpu::TextureViewDimension::e2D;
		compositeEntries[i].texture.multisampled = m_sampleCount > 1;
	}
	wgpu::BindGroupLayoutDescriptor compositeLayoutDesc{};
	compositeLayoutDesc.entryCount = 2;
	compositeLayoutDesc.entries = compositeEntries;
	m_compositeGroupLayout = m_device.CreateBindGroupLayout(&compositeLayoutDesc);
	create_composite_bind_group();

	wgpu::PipelineLayoutDescriptor compositePipelineLayoutDesc{};
	compositePipelineLayoutDesc.bindGroupLayoutCount = 1;
	compositePipelineLayoutDesc.bindGroupLayouts = &m_compositeGroupLayout;
	wgpu::PipelineLayout compositePipelineLayout = m_device.CreatePipelineLayout(&compositePipelineLayoutDesc);
	wgpu::RenderPipelineDescriptor compositePipelineDesc{};
	compositePipelineDesc.layout = compositePipelineLayout;
	compositePipelineDesc.vertex.module = m_compositeShader;
	compositePipelineDesc.vertex.entryPoint = "vs_main";
	compositePipelineDesc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
	compositePipelineDesc.primitive.frontFace = wgpu::FrontFace::CCW;
	compositePipelineDesc.primitive.cullMode = wgpu::CullMode::None;
	compositePipelineDesc.multisample.count = m_sampleCount;
	compositePipelineDesc.multisample.mask = ~0u;
	wgpu::BlendState compositeBlend{};
	compositeBlend.color.srcFactor = wgpu::BlendFactor::SrcAlpha;
	compositeBlend.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
	compositeBlend.color.operation = wgpu::BlendOperation::Add;
	compositeBlend.alpha.srcFactor = wgpu::BlendFactor::One;
	compositeBlend.alpha.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
	compositeBlend.alpha.operation = wgpu::BlendOperation::Add;
	wgpu::ColorTargetState compositeTarget{};
	compositeTarget.format = m_surfaceFormat;
	compositeTarget.blend = &compositeBlend;
	compositeTarget.writeMask = wgpu::ColorWriteMask::All;
	wgpu::FragmentState compositeFragment{};
	compositeFragment.module = m_compositeShader;
	compositeFragment.entryPoint = "fs_main";
	compositeFragment.targetCount = 1;
	compositeFragment.targets = &compositeTarget;
	compositePipelineDesc.fragment = &compositeFragment;
	m_compositePipeline = m_device.CreateRenderPipeline(&compositePipelineDesc);

	{
		std::lock_guard lock{ m_textureBindGroupsMutex };
		m_textureBindGroups.clear();
	}
	m_pendingPipelines.clear();
}

void ax::Window::create_composite_bind_group()
{
	wgpu::BindGroupEntry entries[2]{};
	entries[0].binding = 0;
	entries[0].textureView = m_oitAccumulationView;
	entries[1].binding = 1;
	entries[1].textureView = m_oitRevealageView;
	wgpu::BindGroupDescriptor bindGroupDesc{};
	bindGroupDesc.layout = m_compositeGroupLayout;
	bindGroupDesc.entryCount = 2;
	bindGroupDesc.entries = entries;
	m_compositeBindGroup = m_device.CreateBindGroup(&bindGroupDesc);
}

ax::SpriteDefinition* ax::Window::allocate_sprite()
{
	SpriteDefinition* sprite;
	if (m_freeSpriteSlots.empty())
	{
		m_spriteSlots.emplace_back();
		sprite = &m_spriteSlots.back();
	}
	else
	{
		sprite = m_freeSpriteSlots.back();
		m_freeSpriteSlots.pop_back();
		*sprite = {};
	}

	m_activeSprites.push_back(sprite);
	++m_spriteAllocations;
	sprite->activeIndex = m_activeSprites.size() - 1;
	sprite->allocated = true;
	sprite->generation = ++m_spriteGeneration;
	return sprite;
}

std::shared_ptr<ax::SpriteGroup> ax::Window::create_sprite_group()
{
	if (m_rendererThread != std::this_thread::get_id())
		throw sol::error("Sprite groups must be created on the renderer thread");
	auto group{ std::make_shared<SpriteGroup>() };
	group->m_owner = this;
	m_spriteVisibilityGroups.push_back(group);
	return group;
}

ax::SpriteDefinition* ax::Window::allocate_group_sprite(const std::shared_ptr<SpriteGroup>& group)
{
	if (!group || group->m_released || group->m_owner != this)
		throw sol::error("Invalid sprite group");
	group->check_thread();
	auto sprite{ allocate_sprite() };
	transfer_sprite(sprite, group);
	return sprite;
}

void ax::Window::transfer_sprite(SpriteDefinition* sprite, const std::shared_ptr<SpriteGroup>& group)
{
	if (!sprite || !sprite->allocated || !group || group->m_released || group->m_owner != this)
		throw sol::error("Invalid sprite or sprite group");
	group->check_thread();
	if (sprite->group == group.get())
		return;
	if (sprite->group)
	{
		auto& old{ sprite->group->m_sprites };
		old.back()->groupIndex = sprite->groupIndex;
		old[sprite->groupIndex] = old.back();
		old.pop_back();
	}
	sprite->group = group.get();
	sprite->groupIndex = group->m_sprites.size();
	group->m_sprites.push_back(sprite);
}

void ax::Window::release_sprite_group(const std::shared_ptr<SpriteGroup>& group)
{
	if (!group || group->m_owner != this)
		throw sol::error("Invalid sprite group");
	group->check_thread();
	if (group->m_released)
		return;
	while (!group->m_sprites.empty())
		free_sprite(group->m_sprites.back());
	group->m_released = true;
	group->m_visible = false;
	std::erase(m_spriteVisibilityGroups, group);
}

std::shared_ptr<ax::StaticSpriteBatch> ax::Window::attach_sprite_batch(Texture* texture,
	std::shared_ptr<SpriteBuffer> data, glm::vec2 atlasOffset, std::int64_t order)
{
	if (m_rendererThread != std::this_thread::get_id())
		throw sol::error("Static batches must be attached on the renderer thread");
	if (!texture || !data || !data->sealed() || data->size() * SpriteGpuData::gpuDataSize > 65536)
		throw sol::error("Static sprite batches require a texture and 1-1024 sealed records");
	if (texture->distance_field())
		throw sol::error("Static sprite batches cannot use distance-field textures");
	auto batch{ std::make_shared<StaticSpriteBatch>() };
	batch->m_texture = texture;
	batch->m_data = std::move(data);
	batch->m_atlasOffset = atlasOffset;
	batch->m_order = order;
	m_staticSpriteBatches.push_back(batch);
	std::stable_sort(m_staticSpriteBatches.begin(), m_staticSpriteBatches.end(),
		[](const auto& a, const auto& b) { return a->m_order < b->m_order; });
	return batch;
}

void ax::Window::stage_sprite_batches()
{
	std::erase_if(m_staticSpriteBatches, [](const auto& batch) { return batch->released(); });
	if (const auto batch{ next_static_sprite_batch(m_staticSpriteBatches) })
	{
		try
		{
			auto buffer{ upload_static_sprites(m_device, *batch->m_data, batch->m_atlasOffset) };
			batch->m_bindGroup = setup_bind_groups(batch->m_texture->view(), buffer);
			batch->m_buffer = std::move(buffer);
			++m_staticUploads;
		}
		catch (const std::exception& error)
		{
			batch->m_error = error.what();
			spdlog::error("Static sprite batch staging failed: {}", batch->m_error);
		}
	}
	m_spriteSetupDeadline = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() + 0.001;
}

void ax::Window::free_sprite(SpriteDefinition* sprite)
{
	if (!sprite || !sprite->allocated)
		return;
	const auto index{ sprite->activeIndex };
	if (sprite->group)
	{
		auto& members{ sprite->group->m_sprites };
		members.back()->groupIndex = sprite->groupIndex;
		members[sprite->groupIndex] = members.back();
		members.pop_back();
	}

	if (sprite->groupedTexture != nullptr)
	{
		auto group = m_spriteGroups.find(sprite->groupedTexture);
		if (group != m_spriteGroups.end())
			group->second.erase(std::remove(group->second.begin(), group->second.end(), sprite), group->second.end());
	}

	m_activeSprites.back()->activeIndex = index;
	m_activeSprites[index] = m_activeSprites.back();
	m_activeSprites.pop_back();
	*sprite = {};
	m_freeSpriteSlots.push_back(sprite);
	++m_spriteFrees;
}

std::size_t ax::Window::static_batch_count() const
{
	return std::count_if(m_staticSpriteBatches.begin(), m_staticSpriteBatches.end(),
		[](const auto& batch) { return !batch->released(); });
}

std::size_t ax::Window::get_sprite_count() const
{
	return m_activeSprites.size();
}

void ax::Window::invalidate_texture_bind_group(Texture* texture)
{
	if (texture == nullptr)
		return;

	std::lock_guard lock{ m_textureBindGroupsMutex };
	m_textureBindGroups.erase(texture);
	m_surfaceBindGroups.erase(texture);
}

wgpu::BindGroup ax::Window::surface_bind_group(Texture* texture)
{
	if (texture == nullptr || texture->surface() == nullptr || !m_surfaceTextureLayout)
		return {};
	std::lock_guard lock{ m_textureBindGroupsMutex };
	auto& entry{ m_surfaceBindGroups[texture] };
	const auto serial{ texture->surface()->serial() };
	if (entry.group && entry.serial == serial)
		return entry.group;
	// The cuts where things stand (not shifted along the shadows' offset), and the surface texture.
	std::array<wgpu::BindGroupEntry, 2> bindings{};
	bindings[0].binding = 0;
	bindings[0].buffer = m_aoCutBuffers[1];
	bindings[0].size = s_ao_cuts_bytes;
	bindings[1].binding = 1;
	bindings[1].textureView = texture->surface()->view();
	wgpu::BindGroupDescriptor desc{};
	desc.layout = m_surfaceTextureLayout;
	desc.entryCount = bindings.size();
	desc.entries = bindings.data();
	entry.group = m_device.CreateBindGroup(&desc);
	entry.serial = serial;
	return entry.group;
}

bool ax::Window::submit_pending_draw_batch(PendingDrawBatch batch)
{
	if (batch.target != nullptr && (batch.target->texture().Get() == nullptr || batch.target->view().Get() == nullptr
		|| batch.target->width() == 0 || batch.target->height() == 0))
	{
		spdlog::error("Cannot submit pending draws to an invalid render texture.");
		return false;
	}

	if (batch.shapes.empty() && batch.textures.empty() && !batch.after)
		return true;

	std::lock_guard lock{ m_pendingDrawMutex };
	m_pendingDrawBatches.push_back(std::move(batch));
	return true;
}

void ax::Window::draw_pending()
{
	PendingDrawBatch batch{};
	batch.shapes = DebugShapes::take_queued();
	{
		std::lock_guard lock{ m_pendingTextureMutex };
		batch.textures = std::move(m_queuedTextures);
		m_queuedTextures.clear();
	}
	submit_pending_draw_batch(std::move(batch));
}

wgpu::RenderPipeline ax::Window::setup_pending_pipeline(wgpu::TextureFormat format, bool distanceField, bool screenSpace)
{
	const auto key{ std::tuple{ format, distanceField, screenSpace } };
	const auto found{ m_pendingPipelines.find(key) };
	if (found != m_pendingPipelines.end())
		return found->second;
	const auto& shader{ distanceField ? m_sdfShader : m_shader };

	wgpu::BindGroupLayout layouts[2]{ m_groupLayout, m_globalLayout };
	wgpu::PipelineLayoutDescriptor layoutDesc{};
	layoutDesc.bindGroupLayoutCount = 2;
	layoutDesc.bindGroupLayouts = layouts;
	const auto layout{ m_device.CreatePipelineLayout(&layoutDesc) };

	wgpu::BlendState blend{};
	blend.color.srcFactor = wgpu::BlendFactor::SrcAlpha;
	blend.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
	blend.color.operation = wgpu::BlendOperation::Add;
	blend.alpha.srcFactor = wgpu::BlendFactor::One;
	blend.alpha.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
	blend.alpha.operation = wgpu::BlendOperation::Add;

	wgpu::ColorTargetState target{};
	target.format = format;
	target.blend = &blend;
	target.writeMask = wgpu::ColorWriteMask::All;
	wgpu::FragmentState fragment{};
	fragment.module = shader;
	fragment.entryPoint = "fs_main";
	fragment.targetCount = 1;
	fragment.targets = &target;

	wgpu::RenderPipelineDescriptor desc{};
	desc.layout = layout;
	desc.vertex.module = shader;
	desc.vertex.entryPoint = "vs_main";
	wgpu::ConstantEntry screenSpaceConstant{};
	screenSpaceConstant.key = "screen_space";
	screenSpaceConstant.value = 1.0;
	if (screenSpace)
	{
		desc.vertex.constantCount = 1;
		desc.vertex.constants = &screenSpaceConstant;
	}
	desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
	desc.primitive.frontFace = wgpu::FrontFace::CCW;
	desc.primitive.cullMode = wgpu::CullMode::None;
	desc.multisample.count = 1;
	desc.multisample.mask = ~0u;
	desc.fragment = &fragment;

	auto pipeline{ m_device.CreateRenderPipeline(&desc) };
	if (pipeline.Get() == nullptr)
	{
		spdlog::error("Failed to create a pending-draw pipeline for texture format {}.", static_cast<uint32_t>(format));
		return {};
	}

	m_pendingPipelines.emplace(key, pipeline);
	return pipeline;
}

void ax::Window::draw_pending_batch(const PendingDrawBatch& batch, const wgpu::TextureView& screenView)
{
	ZoneScopedN("Window::pending-batch");
	wgpu::TextureView targetView{};
	{
		ZoneScopedN("Pending batch: target view");
		targetView = batch.target != nullptr ? batch.target->view() : screenView;
	}
	const auto format{ batch.target != nullptr ? batch.target->texture().GetFormat() : m_surfaceFormat };
	const auto width{ batch.target != nullptr ? batch.target->width() : m_width };
	const auto height{ batch.target != nullptr ? batch.target->height() : m_height };

	std::vector<const SpriteDefinition*> sprites{};
	sprites.reserve(batch.textures.size());
	for (const auto& sprite : batch.textures)
	{
		if (sprite.tex == nullptr)
			continue;
		if (sprite.tex == batch.target)
		{
			spdlog::error("Cannot sample a texture while drawing pending content into that same texture.");
			continue;
		}
		sprites.push_back(&sprite);
	}

	if (batch.height)
		sprites.clear();
	const auto runAfter = [&batch, this]
	{
		if (batch.after)
		{
			ZoneScopedN("Pending batch: after");
			batch.after(m_device, m_queue);
		}
	};
	if (batch.shapes.empty() && sprites.empty())
	{
		runAfter();
		return;
	}

	{
		ZoneScopedN("Pending batch: sprite pipelines");
		std::optional<std::pair<bool, bool>> checked{};
		for (const auto* sprite : sprites)
		{
			const std::pair variant{ sprite->tex->distance_field(), sprite->gpuData.screenSpace != 0 };
			if (checked == variant)
				continue;
			if (setup_pending_pipeline(format, variant.first, variant.second).Get() == nullptr)
				return;
			checked = variant;
		}
	}

	{
		ZoneScopedN("Pending batch: shape renderer init");
		if (!ShapeRenderer::init(m_device, {
			.colourFormat = format,
			.depthFormat = wgpu::TextureFormat::Undefined,
			.sampleCount = 1,
		}))
			return;
	}

	const ShapeView shapeView
	{
		.viewport = { static_cast<float>(width), static_cast<float>(height) },
		.cameraPosition = m_camera.position(),
		.zoom = m_camera.zoom(),
	};
	ShapeRenderer::begin_frame(shapeView);

	const float vp[8]{
		static_cast<float>(width), static_cast<float>(height), 0.f, 0.f,
		m_camera.position().x, m_camera.position().y, m_camera.zoom(), 0.f,
	};
	m_queue.WriteBuffer(m_viewportBuffer, 0, vp, sizeof(vp));

	wgpu::CommandEncoderDescriptor encoderDesc{};
	encoderDesc.label = "pending draw encoder";
	wgpu::CommandEncoder encoder{};
	wgpu::RenderPassEncoder pass{};
	{
		ZoneScopedN("Pending batch: begin pass");
		encoder = m_device.CreateCommandEncoder(&encoderDesc);
		wgpu::RenderPassColorAttachment colorAttachment{};
		colorAttachment.view = targetView;
		colorAttachment.depthSlice = wgpu::kDepthSliceUndefined;
		colorAttachment.loadOp = wgpu::LoadOp::Load;
		colorAttachment.storeOp = wgpu::StoreOp::Store;
		wgpu::RenderPassDescriptor passDesc{};
		passDesc.colorAttachmentCount = 1;
		passDesc.colorAttachments = &colorAttachment;
		pass = encoder.BeginRenderPass(&passDesc);
	}

	if (!sprites.empty())
	{
		// Sprites are drawn in submission order; each kind of sprite has its own buffer, so runs index into either.
		struct Run
		{
			Texture* tex;
			bool distanceField;
			bool screenSpace;
			uint32_t first;
			uint32_t count;
		};
		std::vector<Run> runs{};
		m_spriteUploadData.clear();
		m_sdfUploadData.clear();
		for (const auto* sprite : sprites)
		{
			const bool distanceField{ sprite->tex->distance_field() };
			const bool screenSpace{ sprite->gpuData.screenSpace != 0 };
			if (runs.empty() || runs.back().tex != sprite->tex || runs.back().screenSpace != screenSpace)
				runs.push_back({ sprite->tex, distanceField, screenSpace,
					static_cast<uint32_t>(distanceField ? m_sdfUploadData.size() : m_spriteUploadData.size()), 0 });
			++runs.back().count;
			if (distanceField)
				m_sdfUploadData.push_back(sprite->tex->sdf_gpu_data_for(*sprite));
			else
				m_spriteUploadData.push_back(sprite->tex->gpu_data_for(sprite->gpuData));
		}
		ensure_uniform_capacity(static_cast<uint32_t>(m_spriteUploadData.size()));
		ensure_sdf_uniform_capacity(static_cast<uint32_t>(m_sdfUploadData.size()));
		if (!m_spriteUploadData.empty())
			m_queue.WriteBuffer(m_uniforms, 0, m_spriteUploadData.data(), m_spriteUploadData.size() * m_uniformStride);
		if (!m_sdfUploadData.empty())
			m_queue.WriteBuffer(m_sdfUniforms, 0, m_sdfUploadData.data(),
				m_sdfUploadData.size() * SdfSpriteGpuData::gpuDataSize);

		pass.SetBindGroup(1, m_viewportBindGroup);
		std::optional<std::pair<bool, bool>> current{};
		for (const auto& run : runs)
		{
			const std::pair variant{ run.distanceField, run.screenSpace };
			if (current != variant)
			{
				pass.SetPipeline(setup_pending_pipeline(format, run.distanceField, run.screenSpace));
				current = variant;
			}
			pass.SetBindGroup(0, get_texture_bind_group(run.tex));
			pass.Draw(6, run.count, 0, run.first);
		}
	}

	if (!batch.shapes.empty())
	{
		if (batch.height)
			ShapeRenderer::draw_height(pass, batch.shapes);
		else
			ShapeRenderer::draw(pass, batch.shapes);
	}

	{
		ZoneScopedN("Pending batch: finish and submit");
		pass.End();
		wgpu::CommandBufferDescriptor commandDesc{};
		commandDesc.label = "pending draw command buffer";
		auto command{ encoder.Finish(&commandDesc) };
		m_queue.Submit(1, &command);
	}
	if (batch.target != nullptr)
		batch.target->m_gpuModified = true;
	runAfter();
}

void ax::Window::queue_texture(SpriteDefinition sprite)
{
	std::lock_guard lock{ m_pendingTextureMutex };
	m_queuedTextures.push_back(std::move(sprite));
}

void ax::Window::render_sprite(SpriteDefinition sprite)
{
	queue_texture(std::move(sprite));
}

void ax::Window::render_textures(std::vector<SpriteDefinition> sprites)
{
	std::lock_guard lock{ m_pendingTextureMutex };
	m_queuedTextures.reserve(m_queuedTextures.size() + sprites.size());
	for (auto& sprite : sprites)
		m_queuedTextures.push_back(std::move(sprite));
}

void ax::Window::render_texture(Texture* tex, glm::vec2 position, std::shared_ptr<Texture> keepAlive)
{
	SpriteDefinition sprite{};
	sprite.tex = tex;
	sprite.gpuData.pos = position;
	sprite.keepAlive = std::move(keepAlive);
	queue_texture(std::move(sprite));
}

void ax::Window::render_texture(Texture* tex, glm::vec2 position, rectf region, std::shared_ptr<Texture> keepAlive)
{
	SpriteDefinition sprite{};
	sprite.tex = tex;
	sprite.gpuData.pos = position;
	sprite.gpuData.region = region;
	sprite.gpuData.useRegion = 1;
	sprite.keepAlive = std::move(keepAlive);
	queue_texture(std::move(sprite));
}

void ax::Window::render_texture(Texture* tex, glm::vec2 position, float r, rectf region, float z, glm::vec4 color, glm::vec2 scale, std::shared_ptr<Texture> keepAlive)
{
	SpriteDefinition sprite{};
	sprite.tex = tex;
	sprite.gpuData.pos = position;
	sprite.gpuData.rotation = r;
	sprite.gpuData.region = region;
	sprite.gpuData.useRegion = 1;
	sprite.gpuData.z = z;
	sprite.gpuData.tint = color;
	sprite.gpuData.scale = scale;
	sprite.keepAlive = std::move(keepAlive);
	queue_texture(std::move(sprite));
}

void ax::Window::render_texture(Texture* tex, glm::vec2 position, float z, std::shared_ptr<Texture> keepAlive)
{
	SpriteDefinition sprite{};
	sprite.tex = tex;
	sprite.gpuData.pos = position;
	sprite.gpuData.z = z;
	sprite.keepAlive = std::move(keepAlive);
	queue_texture(std::move(sprite));
}

void ax::Window::render_texture(Texture* tex, glm::vec2 position, rectf region, float z, std::shared_ptr<Texture> keepAlive)
{
	SpriteDefinition sprite{};
	sprite.tex = tex;
	sprite.gpuData.pos = position;
	sprite.gpuData.region = region;
	sprite.gpuData.useRegion = 1;
	sprite.gpuData.z = z;
	sprite.keepAlive = std::move(keepAlive);
	queue_texture(std::move(sprite));
}

void ax::Window::render_ui_texture(Texture* tex, glm::vec2 position, std::shared_ptr<Texture> keepAlive, glm::vec4 clipRect)
{
	SpriteDefinition sprite{};
	sprite.tex = tex;
	sprite.gpuData.pos = position;
	sprite.gpuData.screenSpace = 1;
	sprite.gpuData.clipRect = clipRect;
	sprite.keepAlive = std::move(keepAlive);
	queue_texture(std::move(sprite));
}

void ax::Window::render_ui_texture(Texture* tex, glm::vec2 position, rectf region, std::shared_ptr<Texture> keepAlive, glm::vec4 clipRect)
{
	SpriteDefinition sprite{};
	sprite.tex = tex;
	sprite.gpuData.pos = position;
	sprite.gpuData.region = region;
	sprite.gpuData.useRegion = 1;
	sprite.gpuData.screenSpace = 1;
	sprite.gpuData.clipRect = clipRect;
	sprite.keepAlive = std::move(keepAlive);
	queue_texture(std::move(sprite));
}

void ax::Window::render_ui_texture(Texture* tex, glm::vec2 position, float r, rectf region, float z, glm::vec4 color, glm::vec2 scale, std::shared_ptr<Texture> keepAlive, glm::vec4 clipRect)
{
	SpriteDefinition sprite{};
	sprite.tex = tex;
	sprite.gpuData.pos = position;
	sprite.gpuData.rotation = r;
	sprite.gpuData.region = region;
	sprite.gpuData.useRegion = 1;
	sprite.gpuData.z = z;
	sprite.gpuData.tint = color;
	sprite.gpuData.scale = scale;
	sprite.gpuData.screenSpace = 1;
	sprite.gpuData.clipRect = clipRect;
	sprite.keepAlive = std::move(keepAlive);
	queue_texture(std::move(sprite));
}

void ax::Window::render_ui_texture(Texture* tex, glm::vec2 position, float z, std::shared_ptr<Texture> keepAlive, glm::vec4 clipRect)
{
	SpriteDefinition sprite{};
	sprite.tex = tex;
	sprite.gpuData.pos = position;
	sprite.gpuData.z = z;
	sprite.gpuData.screenSpace = 1;
	sprite.gpuData.clipRect = clipRect;
	sprite.keepAlive = std::move(keepAlive);
	queue_texture(std::move(sprite));
}

void ax::Window::render_ui_texture(Texture* tex, glm::vec2 position, rectf region, float z, std::shared_ptr<Texture> keepAlive, glm::vec4 clipRect)
{
	SpriteDefinition sprite{};
	sprite.tex = tex;
	sprite.gpuData.pos = position;
	sprite.gpuData.region = region;
	sprite.gpuData.useRegion = 1;
	sprite.gpuData.z = z;
	sprite.gpuData.screenSpace = 1;
	sprite.gpuData.clipRect = clipRect;
	sprite.keepAlive = std::move(keepAlive);
	queue_texture(std::move(sprite));
}

void ax::Window::call_deferred(std::function<void()> func)
{
	std::lock_guard lock{ m_deferredMutex };
	m_deferred.push_back(std::move(func));
}

void ax::Window::discard_deferred()
{
	for (;;)
	{
		std::vector<std::function<void()>> deferred;
		{
			std::lock_guard lock{ m_deferredMutex };
			if (m_deferred.empty())
				return;
			deferred.swap(m_deferred);
		}
	}
}

#ifdef _WIN32
#include "glfw/glfw3native.h"
bool ax::Window::try_embed_child(ProcessId procid)
{
	const auto my_hwnd{ glfwGetWin32Window(m_window) };

	struct EnumWindowContext
	{
		DWORD process_id;
		HWND child_handle;
	} context{ procid, nullptr };

	::EnumWindows
	(
		[](HWND hwnd, LPARAM lParam) -> BOOL
		{
			auto* context{ reinterpret_cast<EnumWindowContext*>(lParam) };
			DWORD windowProcId;

			if (!::IsWindowVisible(hwnd))
				return TRUE;

			::GetWindowThreadProcessId(hwnd, &windowProcId);
			if (windowProcId == context->process_id)
			{
				context->child_handle = hwnd;
				return FALSE;
			}

			return TRUE;
		},
		reinterpret_cast<LPARAM>(&context)
	);

	if (context.child_handle != nullptr)
	{
		::SetParent(context.child_handle, my_hwnd);
		LONG style = ::GetWindowLong(context.child_handle, GWL_STYLE);
		style &= ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE);
		::SetWindowLong(context.child_handle, GWL_STYLE, style | WS_CHILD);
		::SetWindowPos(context.child_handle, NULL, 0, 0, 0, 0, SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOOWNERZORDER);

		m_childWindows[context.process_id] = context.child_handle;

		return true;
	}

	return false;
}

void ax::Window::try_kill_child(ProcessId processID)
{
	auto it = m_childWindows.find(processID);
	if (it != m_childWindows.end())
	{
		HWND childHandle = it->second;
		if (::IsWindow(childHandle))
		{
			::SendMessage(childHandle, WM_CLOSE, 0, 0);
			::SetParent(childHandle, NULL);
		}
		m_childWindows.erase(it);
	}
}

void ax::Window::set_embedded_child_position(ProcessId processID, int x, int y, int width, int height)
{
	auto it = m_childWindows.find(processID);
	if (it != m_childWindows.end())
	{
		HWND childHandle = it->second;

		if (!(::IsWindow(childHandle)))
			m_childWindows.erase(it);
		else
			::SetWindowPos(childHandle, NULL, x, y, width, height, SWP_SHOWWINDOW | SWP_NOZORDER | SWP_NOOWNERZORDER);
	}
}

void ax::Window::focus_child(ProcessId processID)
{
	auto it = m_childWindows.find(processID);
	if (it != m_childWindows.end())
	{
		HWND childHandle = it->second;
		if (!(::IsWindow(childHandle)))
			m_childWindows.erase(it);
		else
			::SetFocus(childHandle);
	}
}

void ax::Window::redirect_input_to_child(ProcessId processID)
{
	auto it = m_childWindows.find(processID);
	if (it != m_childWindows.end())
	{
		HWND childHandle = it->second;
		if (!(::IsWindow(childHandle)))
			m_childWindows.erase(it);
		else
		{
			std::lock_guard lock{ s_redirectMutex };

			HWND hWnd = ::glfwGetWin32Window(m_window);

			ImGui_ImplGlfw_RestoreCallbacks(m_window);

			s_redirectHandles[hWnd] = childHandle;
			if (!::SetWindowSubclass(hWnd, raw_windows_event, s_window_subclass_id, 0))
				spdlog::error("Failed to install input redirection subclass: {}", ::GetLastError());

			register_window_events();
			ImGui_ImplGlfw_InstallCallbacks(m_window);
		}
	}
}


LRESULT CALLBACK ax::Window::raw_windows_event(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
	UINT_PTR, DWORD_PTR)
{
	if (msg == WM_APPCOMMAND)
	{
		const auto command{ GET_APPCOMMAND_LPARAM(lParam) };
		switch (command)
		{
		case APPCOMMAND_MEDIA_PLAY_PAUSE:
			ax::input::KeyEventHandler::dispatch_external_key(ax::input::media_key_play_pause, true);
			return TRUE;
		case APPCOMMAND_MEDIA_NEXTTRACK:
			ax::input::KeyEventHandler::dispatch_external_key(ax::input::media_key_next, true);
			return TRUE;
		case APPCOMMAND_MEDIA_PREVIOUSTRACK:
			ax::input::KeyEventHandler::dispatch_external_key(ax::input::media_key_previous, true);
			return TRUE;
		default:
			break;
		}
	}

	switch (msg)
	{
	case WM_KEYDOWN:
	case WM_KEYUP:
	{
		HWND redirect{};
		{
			std::lock_guard lock{ s_redirectMutex };
			const auto it{ s_redirectHandles.find(hwnd) };
			if (it != s_redirectHandles.end())
				redirect = it->second;
		}
		if (redirect != nullptr)
		{
			::SendMessage(redirect, msg, wParam, lParam);
			return 0;
		}
		break;
	}
	default:
		break;
	}

	return ::DefSubclassProc(hwnd, msg, wParam, lParam);
}


void ax::Window::reset_input_redirection()
{
	std::lock_guard lock{ s_redirectMutex };

	const auto hwnd{ ::glfwGetWin32Window(m_window) };
	const auto redirect{ s_redirectHandles.find(hwnd) };
	if (redirect == s_redirectHandles.end())
		return;

	ImGui_ImplGlfw_RestoreCallbacks(m_window);
	s_redirectHandles.erase(hwnd);

	register_window_events();
	ImGui_ImplGlfw_InstallCallbacks(m_window);
}
#else
bool ax::Window::try_embed_child(ProcessId) { return false; }
void ax::Window::try_kill_child(ProcessId) {}
void ax::Window::set_embedded_child_position(ProcessId, int, int, int, int) {}
void ax::Window::focus_child(ProcessId) {}
void ax::Window::redirect_input_to_child(ProcessId) {}
void ax::Window::reset_input_redirection() {}
#endif

void ax::Window::ensure_uniform_capacity(uint32_t required)
{
	if (required <= m_uniformsCapacity)
		return;

	while (m_uniformsCapacity < required)
		m_uniformsCapacity *= 2;

	wgpu::BufferDescriptor bufferDesc{};
	bufferDesc.size = static_cast<uint64_t>(m_uniformStride) * static_cast<uint64_t>(m_uniformsCapacity);
	bufferDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Storage;
	bufferDesc.mappedAtCreation = false;
	bufferDesc.label = "SpriteBatch";
	m_uniforms = gpu::create_buffer(m_device, bufferDesc, "Window");
	{
		std::lock_guard lock{ m_textureBindGroupsMutex };
		m_textureBindGroups.clear();
	}
}

void ax::Window::ensure_sdf_uniform_capacity(uint32_t required)
{
	if (required <= m_sdfUniformsCapacity)
		return;

	while (m_sdfUniformsCapacity < required)
		m_sdfUniformsCapacity *= 2;

	wgpu::BufferDescriptor bufferDesc{};
	bufferDesc.size = static_cast<uint64_t>(SdfSpriteGpuData::gpuDataSize) * static_cast<uint64_t>(m_sdfUniformsCapacity);
	bufferDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Storage;
	bufferDesc.mappedAtCreation = false;
	bufferDesc.label = "SdfSpriteBatch";
	m_sdfUniforms = gpu::create_buffer(m_device, bufferDesc, "Window");
	{
		std::lock_guard lock{ m_textureBindGroupsMutex };
		m_textureBindGroups.clear();
	}
}

glm::vec2 ax::Window::global_to_viewport(const glm::vec2& position) const
{
	const glm::vec2 viewportCenter{ m_width * 0.5f, m_height * 0.5f };
	return ((position - viewportCenter) / m_camera.zoom()) + m_camera.position();
}

glm::vec4 ax::Window::global_to_viewport(const glm::vec4& rect) const
{
	return glm::vec4(global_to_viewport({ rect.x, rect.y }), rect.z / m_camera.zoom(), rect.w / m_camera.zoom());
}

glm::vec2 ax::Window::viewport_to_global(const glm::vec2& position) const
{
	const glm::vec2 viewportCenter{ m_width * 0.5f, m_height * 0.5f };
	return ((position - m_camera.position()) * m_camera.zoom()) + viewportCenter;
}

glm::vec4 ax::Window::viewport_to_global(const glm::vec4& rect) const
{
	return glm::vec4(viewport_to_global({ rect.x, rect.y }), rect.z * m_camera.zoom(), rect.w * m_camera.zoom());
}

bool ax::Window::screen_contains_region(const glm::vec4& rect) const
{
	const auto transformedRect { viewport_to_global(rect) };
	return transformedRect.x + transformedRect.z >= 0
			&& transformedRect.y + transformedRect.w >= 0
			&& transformedRect.x <= m_width
			&& transformedRect.y <= m_height;
}

wgpu::BindGroup ax::Window::setup_bind_groups(const wgpu::TextureView& view)
{
	return setup_bind_groups(view, m_uniforms);
}

wgpu::BindGroup ax::Window::setup_bind_groups(const wgpu::TextureView& view, const wgpu::Buffer& buffer)
{
	auto bindGroups{ std::vector<wgpu::BindGroupEntry>{ 3 } };

	// Uniforms
	bindGroups[0].binding = 0;
	bindGroups[0].buffer = buffer;
	bindGroups[0].offset = 0;
	bindGroups[0].size = buffer.GetSize();

	// Texture
	bindGroups[1].binding = 1;
	bindGroups[1].textureView = view;

	// Sampler
	bindGroups[2].binding = 2;
	bindGroups[2].sampler = m_linearSampler;

	wgpu::BindGroupDescriptor bindGroupDesc{};
	bindGroupDesc.layout = m_groupLayout;
	bindGroupDesc.entryCount = bindGroups.size();
	bindGroupDesc.entries = bindGroups.data();
	wgpu::BindGroup binds = m_device.CreateBindGroup(&bindGroupDesc);
	return binds;
}

wgpu::BindGroup ax::Window::get_texture_bind_group(Texture* texture)
{
	if (texture == nullptr)
		return {};

	std::lock_guard lock{ m_textureBindGroupsMutex };
	auto& entry{ m_textureBindGroups[texture] };
	if (entry.group && entry.serial == texture->serial())
		return entry.group;

	entry.group = setup_bind_groups(texture->view(), texture->distance_field() ? m_sdfUniforms : m_uniforms);
	entry.serial = texture->serial();
	return entry.group;
}

void ax::Window::handle_tick(double delta, std::optional<double> frameDelta)
{
	{
		ZoneScopedN("Window::input-update");
		m_updateEventHandler.fire({ .delta = delta });
	}
	// Frame preparation may emit UI commands. Commit these before the batch's final simulation tick.
	if (frameDelta)
	{
		ZoneScopedN("Window::frame-prepare");
		m_prepareFrameEventHandler.fire({ .delta = *frameDelta });
	}
	{
		ZoneScopedN("Window::simulation-update");
		m_simulationEventHandler.fire({ .delta = delta });
	}
	{
		ZoneScopedN("Window::post-update");
		m_postUpdateEventHandler.fire({ .delta = delta });
	}
	m_particleDeltaPending += delta;
}

void ax::Window::prevent_close()
{
	m_can_close = false;
}

bool ax::Window::init_imgui()
{
	LogTimer _timer{ "imgui setup" };

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGui::GetIO();

	ImGui_ImplGlfw_InitForOther(m_window, false);

	ImGui_ImplWGPU_InitInfo info{};
	info.Device = m_device.Get();
	info.DepthStencilFormat = static_cast<WGPUTextureFormat>(m_depthTextureFormat);
	info.RenderTargetFormat = static_cast<WGPUTextureFormat>(m_surfaceFormat);
	info.PipelineMultisampleState.count = m_sampleCount;
	ImGui_ImplWGPU_Init(&info);

	ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
	ax::setup_imgui_style();
	s_imgui_initialized = true;

	// Default font
	ImGuiIO& io = ImGui::GetIO();
	ImFontConfig default_font_config{};
	const auto baseFontSize = 15.0f;
	default_font_config.SizePixels = baseFontSize;
	default_font_config.ExtraSizeScale = 1.0f;
	io.Fonts->AddFontFromFileTTF("fonts/Montserrat-Medium.ttf", baseFontSize, &default_font_config);

	// Merge in icons from Font Awesome
	const auto iconFontSize = baseFontSize * 2.0f / 3.0f;
	static const ImWchar icons_ranges[] = { ICON_MIN_FA, ICON_MAX_16_FA, 0 };
	ImFontConfig icons_config{};
	icons_config.MergeMode = true;
	icons_config.PixelSnapH = true;
	icons_config.GlyphMinAdvanceX = iconFontSize;
	icons_config.SizePixels = iconFontSize;
	icons_config.ExtraSizeScale = 1.0f;
	const auto merged_font{ io.Fonts->AddFontFromFileTTF("fonts/" FONT_ICON_FILE_NAME_FAS, iconFontSize, &icons_config, icons_ranges) };
	ax::ImGuiHelper::add_font("default", merged_font);

	// Add a monospace font
	ImFontConfig mono_font_config{};
	mono_font_config.SizePixels = baseFontSize;
	mono_font_config.ExtraSizeScale = 1.0f;
	const auto mono_font{ io.Fonts->AddFontFromFileTTF("fonts/SourceCodePro-Medium.ttf", baseFontSize, &mono_font_config) };
	ax::ImGuiHelper::add_font("mono", mono_font);

	return true;
}

void ax::Window::register_window_events()
{
	glfwSetWindowSizeCallback(m_window, &resize_event_handler);
	// A resize before the callback was set (a script going fullscreen at start-up) went unseen: catch up with it, or the
	// surface keeps its old size and is stretched over the window.
	int width{}, height{};
	glfwGetWindowSize(m_window, &width, &height);
	if (width > 0 && height > 0 && (static_cast<std::uint32_t>(width) != m_width || static_cast<std::uint32_t>(height) != m_height))
		resize_event_handler(m_window, width, height);
#ifndef __EMSCRIPTEN__
	glfwSetWindowCloseCallback(m_window, ax::Window::window_close_handler);
#endif

	ax::input::KeyEventHandler::register_events(m_window);
	ax::input::MouseButtonEventHandler::register_events(m_window);
	ax::input::MouseMoveEventHandler::register_events(m_window);
	ax::input::MouseScrollEventHandler::register_events(m_window);
}

void ax::Window::window_close_handler(GLFWwindow* window)
{
	const auto idx{ s_windows.find(window) };
	if (idx != s_windows.end())
	{
		if (idx->second != nullptr)
		{
			// Set m_can_close to false here (Window::prevent_close()) to stop window closing.
			idx->second->get_request_close_event_handler().fire({ idx->second });

			if (!idx->second->m_can_close)
			{
				glfwSetWindowShouldClose(window, false);
				idx->second->m_can_close = true;
			}
		}
	}
}

void ax::Window::set_fixed_update_rate(double rate)
{
	if (!std::isfinite(rate) || rate < 0.0 || rate > 1000.0)
		throw std::invalid_argument("Fixed update rate must be between 0 and 1000 Hz");
	m_fixedUpdateRate = rate;
}

void ax::Window::set_application_lock(std::function<void()> acquire, std::function<void(bool)> release)
{
	m_acquireApplication = std::move(acquire);
	m_releaseApplication = std::move(release);
}

void ax::Window::run_loop()
{
	// Holds the application's lock for the scope of the callbacks that need it.
	struct ApplicationScope
	{
		Window& window;
		bool held{};
		void acquire()
		{
			if (held || !window.m_acquireApplication) return;
			window.m_acquireApplication();
			held = true;
		}
		void release(bool rendering = false)
		{
			if (!held) return;
			held = false;
			if (window.m_releaseApplication) window.m_releaseApplication(rendering);
		}
		~ApplicationScope() { release(); }
	};
	ApplicationScope application{ *this };
#ifdef __EMSCRIPTEN__
	// A browser presents a frame when the task that drew it ends, so the loop suspends until the next animation frame
	// instead of sleeping. The browser paces the loop.
	struct FrameTimer
	{
		void wait(double) const { ax_wait_animation_frame(); }
	} frameTimer;
	register_window_events();
	ImGui_ImplGlfw_InstallCallbacks(m_window);
#elif !defined(_WIN32)
	// Other desktop platforms: GLFW's timed wait, which also ends when an event arrives.
	struct FrameTimer
	{
		void wait(double seconds) const { glfwWaitEventsTimeout(seconds); }
	} frameTimer;
	register_window_events();
	ImGui_ImplGlfw_InstallCallbacks(m_window);
#else
	// Timed waits only end on a system timer tick, 15.6 ms apart by default: a 14 ms wait for the next frame would
	// last 15 to 31 ms. Ask for 1 ms ticks while the loop runs.
	struct TimerResolution
	{
		TimerResolution() { timeBeginPeriod(1); }
		~TimerResolution() { timeEndPeriod(1); }
	} timerResolution;
	// Waits for the next frame on a high-resolution timer, which ends within a fraction of a millisecond, and also ends
	// when a window message arrives. Without one (before Windows 10 1803) it falls back to GLFW's coarser wait.
	struct FrameTimer
	{
		HANDLE handle{ CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS) };
		FrameTimer() = default;
		FrameTimer(const FrameTimer&) = delete;
		FrameTimer& operator=(const FrameTimer&) = delete;
		~FrameTimer() { if (handle) CloseHandle(handle); }
		void wait(double seconds) const
		{
			LARGE_INTEGER due{};
			due.QuadPart = -static_cast<LONGLONG>(seconds * 1e7);
			if (!handle || !SetWaitableTimer(handle, &due, 0, nullptr, nullptr, FALSE))
			{
				glfwWaitEventsTimeout(seconds);
				return;
			}
			MsgWaitForMultipleObjects(1, &handle, FALSE, INFINITE, QS_ALLINPUT);
		}
	} frameTimer;
	register_window_events();
	{
		const auto hwnd{ glfwGetWin32Window(m_window) };
		std::lock_guard lock{ s_redirectMutex };
		if (!::SetWindowSubclass(hwnd, raw_windows_event, s_window_subclass_id, 0))
			spdlog::error("Failed to install Windows input subclass: {}", ::GetLastError());
	}
	ImGui_ImplGlfw_InstallCallbacks(m_window);
#endif

	using Clock = std::chrono::steady_clock;
	auto previous{ Clock::now() };
	auto previousRender{ previous };
	FixedUpdateScheduler scheduler{ m_fixedUpdateRate > 0.0 ? m_fixedUpdateRate : 60.0 };
	auto schedulerRate{ m_fixedUpdateRate };
	bool suspended{};
	m_loopStatistics = {};

	while (!glfwWindowShouldClose(m_window))
	{
		{
			// The system may keep this for as long as it likes: while a title bar is held, for one.
			ZoneScopedN("Window::poll-events");
			glfwPollEvents();
		}
		if (glfwWindowShouldClose(m_window)) break;
		// The rate can be changed while the loop runs (from an update callback).
		if (m_fixedUpdateRate != schedulerRate)
		{
			schedulerRate = m_fixedUpdateRate;
			scheduler = FixedUpdateScheduler{ schedulerRate > 0.0 ? schedulerRate : 60.0 };
			previousRender = Clock::now();
		}
		const auto now{ Clock::now() };
		const auto elapsed{ std::chrono::duration<double>(now - previous).count() };
		previous = now;
		if (m_fixedUpdateRate > 0.0 && window_is_iconified(m_window))
		{
			suspended = true;
			m_suspended.store(true, std::memory_order_release);
			scheduler.reset_timing();
			glfwWaitEventsTimeout(0.05);
			continue;
		}
		if (suspended)
		{
			suspended = false;
			m_suspended.store(false, std::memory_order_release);
			scheduler.reset_timing();
			previousRender = now;
			continue;
		}
		m_loopStatistics.activeSeconds += elapsed;
		const auto steps{ m_fixedUpdateRate > 0.0 ? scheduler.advance(elapsed) : 1u };
		m_loopStatistics.discardedSeconds = scheduler.discarded_seconds();
		const bool uncapped{ m_uncappedRender && m_fixedUpdateRate > 0.0 };
		m_fixedUpdateAlpha = uncapped ? scheduler.alpha() : 1.0;
		const bool activeWindow{ !glfwWindowShouldClose(m_window)
			&& !(m_fixedUpdateRate > 0.0 && window_is_iconified(m_window)) };
		if (steps > 0 || (uncapped && activeWindow)) application.acquire();
		for (std::uint32_t step{}; step < steps; ++step)
		{
			if (step != 0) glfwPollEvents();
			if (glfwWindowShouldClose(m_window) || (m_fixedUpdateRate > 0.0 && window_is_iconified(m_window))) break;
			ZoneScopedN("Window::tick");
			const auto updateStarted{ Clock::now() };
			handle_tick(m_fixedUpdateRate > 0.0 ? scheduler.delta() : elapsed,
				step + 1 == steps ? std::optional<double>{ std::chrono::duration<double>(now - previousRender).count() } : std::nullopt);
			scheduler.complete_update();
			++m_loopStatistics.updates;
			if (step > 0) ++m_loopStatistics.catchUpTicks;
			m_loopStatistics.updateMilliseconds = std::chrono::duration<double, std::milli>(Clock::now() - updateStarted).count();
		}
		const bool rendering{ (scheduler.render_due() || uncapped) && !glfwWindowShouldClose(m_window)
			&& !(m_fixedUpdateRate > 0.0 && window_is_iconified(m_window)) };
		if (rendering && steps == 0)
		{
			ZoneScopedN("Window::frame-prepare");
			m_prepareFrameEventHandler.fire({ .delta = std::chrono::duration<double>(now - previousRender).count() });
		}
		application.release(rendering);
		if (rendering)
		{
			stage_sprite_batches();
			const auto renderStarted{ Clock::now() };
			auto surfaceFuture =
				std::async(s_surface_acquire_policy,
					[this]()
					{
						// Get current render surface
						ZoneScopedN("Window::surface-acquire");
						wgpu::SurfaceTexture surfaceTexture;
						m_surface.GetCurrentTexture(&surfaceTexture);
						if (surfaceTexture.status != wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal
							&& surfaceTexture.status != wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal)
						{
							return wgpu::SurfaceTexture{};
						}
						return surfaceTexture;
					}
				);

			FrameMark;
			{
				ZoneScopedN("Window::render");
				const auto renderDelta{ std::chrono::duration<double>(now - previousRender).count() };
				if (run_wgpu_render_pass(renderDelta, std::move(surfaceFuture)))
				{
					scheduler.complete_render();
					previousRender = now;
					++m_loopStatistics.frames;
					m_loopStatistics.renderedUpdate = scheduler.updates();
				}
				else ++m_loopStatistics.failedFrames;
			}
			m_loopStatistics.renderMilliseconds = std::chrono::duration<double, std::milli>(Clock::now() - renderStarted).count();
			TracyPlot("Render CPU ms", m_loopStatistics.renderMilliseconds);
			TracyPlot("Update CPU ms", m_loopStatistics.updateMilliseconds);
			TracyPlot("Catch-up ticks", static_cast<std::int64_t>(m_loopStatistics.catchUpTicks));
			TracyPlot("Discarded seconds", m_loopStatistics.discardedSeconds);
		}

		{
			ZoneScopedN("Window::deferred");
			std::vector<std::function<void()>> deferred;
			{
				std::lock_guard lock{ m_deferredMutex };
				deferred.swap(m_deferred);
			}
			if (!deferred.empty()) application.acquire();
			for (auto& func : deferred)
				func();
			application.release();
		}
		if (m_fixedUpdateRate > 0.0 && !uncapped)
		{
			const auto workSeconds{ std::chrono::duration<double>(Clock::now() - now).count() };
			const auto wait{ scheduler.wait_seconds() - workSeconds };
			if (wait > 0.0)
			{
				ZoneScopedN("Window::idle-wait");
				frameTimer.wait(wait);
			}
#ifdef __EMSCRIPTEN__
			// The browser only runs its own work (input, presenting the frame) while the game is suspended, so an
			// iteration that took longer than its time must still give control back.
			else
			{
				frameTimer.wait(0.0);
			}
#endif
		}
#ifdef __EMSCRIPTEN__
		else
		{
			frameTimer.wait(0.0);
		}
#endif
	}

	ax::input::KeyEventHandler::cleanup_events(m_window);
}

bool ax::Window::run_wgpu_render_pass(double delta, std::future<wgpu::SurfaceTexture> surfaceFuture)
{
	wgpu::SurfaceTexture surfaceTexture{};
	{
		ZoneScopedN("Window::surface-wait");
		surfaceTexture = surfaceFuture.get();
	}
	if (surfaceTexture.texture.Get() == nullptr)
	{
		create_surfaces();
		return false;
	}
	{
		ZoneScopedN("Window::pre-render");

		m_preRenderEventHandler.fire({ .delta = delta });
	}

	{
		ZoneScopedN("Window::surface-setup");

		wgpu::TextureView surfaceView{};
		const bool multisampled{ m_sampleCount > 1 };
		wgpu::TextureView targetView{};
		{
		ZoneScopedN("Window::view-setup");
		surfaceView = surfaceTexture.texture.CreateView();
		if (multisampled && (m_multisampleTexture.Get() == nullptr
			|| m_multisampleTexture.GetWidth() != m_width || m_multisampleTexture.GetHeight() != m_height))
		{
			wgpu::TextureDescriptor msaaDesc
			{
				.label = "WindowMsaa",
				.usage = wgpu::TextureUsage::RenderAttachment,
				.dimension = wgpu::TextureDimension::e2D,
				.size = { m_width, m_height },
				.format = m_surfaceFormat,
				.mipLevelCount = 1,
				.sampleCount = m_sampleCount,
				.viewFormatCount = 1,
				.viewFormats = &m_surfaceFormat,
			};
			m_multisampleTexture = gpu::create_texture(m_device, msaaDesc, "Window");
		}

		targetView = surfaceView;
		if (multisampled)
		{
			wgpu::TextureViewDescriptor view
			{
				.nextInChain = nullptr,
				.label = "frame view",
				.format = m_multisampleTexture.GetFormat(),
				.dimension = wgpu::TextureViewDimension::e2D,
				.baseMipLevel = 0,
				.mipLevelCount = 1,
				.baseArrayLayer = 0,
				.arrayLayerCount = 1,
				.aspect = wgpu::TextureAspect::All,
			};
			targetView = m_multisampleTexture.CreateView(&view);
		}
		}

		std::optional<FrameImageRequest> frameImageRequest{};
		{
			std::lock_guard lock{ m_frameImageRequestMutex };
			frameImageRequest = std::move(m_frameImageRequest);
			m_frameImageRequest.reset();
		}

		gpu::TrackedBuffer frameImageReadback{};
		uint32_t frameImageBytesPerRow{};
		WindowFrameImageEvent frameImageError{};
		bool frameImageCopyQueued{ false };
		if (frameImageRequest)
		{
			const bool supportedFormat{
				m_surfaceFormat == wgpu::TextureFormat::BGRA8Unorm
					|| m_surfaceFormat == wgpu::TextureFormat::BGRA8UnormSrgb
					|| m_surfaceFormat == wgpu::TextureFormat::RGBA8Unorm
					|| m_surfaceFormat == wgpu::TextureFormat::RGBA8UnormSrgb
			};
			const auto rowBytes{ static_cast<uint64_t>(m_width) * 4 };
			const auto paddedRowBytes{ (rowBytes + 255) & ~uint64_t{ 255 } };
			if (!supportedFormat)
				frameImageError.message = "Unsupported surface format for frame image capture.";
			else if (surfaceTexture.texture.Get() == nullptr)
				frameImageError.message = "Cannot capture an invalid surface texture.";
			else if (paddedRowBytes > std::numeric_limits<uint32_t>::max())
				frameImageError.message = "Rendered frame row size exceeds WebGPU limits.";
			else
			{
				frameImageBytesPerRow = static_cast<uint32_t>(paddedRowBytes);
				wgpu::BufferDescriptor readbackDesc{};
				readbackDesc.size = paddedRowBytes * m_height;
				readbackDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
				readbackDesc.label = "Frame image readback";
				frameImageReadback = gpu::create_buffer(m_device, readbackDesc, "Readback");
				if (frameImageReadback.Get() == nullptr)
					frameImageError.message = "Failed to create frame image readback buffer.";
			}
		}

		wgpu::CommandEncoderDescriptor encoderDesc
		{
			.nextInChain = nullptr,
			.label = "frame encoder",
		};
		wgpu::CommandEncoder encoder{};
		{
		ZoneScopedN("Window::encoder-setup");
		encoder = m_device.CreateCommandEncoder(&encoderDesc);

		ZoneNamedN(encoderShapesZone, "Window::encoder-setup shapes", true);
		float vp[8] = {
			static_cast<float>(m_width), static_cast<float>(m_height), 0.f, 0.f,
			m_camera.position().x, m_camera.position().y, m_camera.zoom(), 0.f,
		};
		m_queue.WriteBuffer(m_viewportBuffer, 0, vp, sizeof(vp));
		ShapeRenderer::init(m_device, {
			.colourFormat = m_surfaceFormat,
			.depthFormat = m_depthTextureFormat,
			.sampleCount = m_sampleCount,
		});
		ShapeRenderer::begin_frame({
			.viewport = { static_cast<float>(m_width), static_cast<float>(m_height) },
			.cameraPosition = m_camera.position(),
			.zoom = m_camera.zoom(),
		});
		MeshRenderer::init(m_device, {
			.colourFormat = m_surfaceFormat,
			.depthFormat = m_depthTextureFormat,
			.sampleCount = m_sampleCount,
		});
		MeshRenderer::begin_frame({
			.viewport = { static_cast<float>(m_width), static_cast<float>(m_height) },
			.cameraPosition = m_camera.position(),
			.zoom = m_camera.zoom(),
		});
		MaterialRenderer::init(m_device, {
			.colourFormat = m_surfaceFormat,
			.depthFormat = m_depthTextureFormat,
			.sampleCount = m_sampleCount,
		});
		MaterialRenderer::begin_frame({
			.viewport = { static_cast<float>(m_width), static_cast<float>(m_height) },
			.cameraPosition = m_camera.position(),
			.zoom = m_camera.zoom(),
			.time = glfwGetTime(),
		});
		}
		const auto zoom{ std::max(m_camera.zoom(), 0.001f) };
		const auto halfWidth{ static_cast<float>(m_width) / (2.0f * zoom) };
		const auto halfHeight{ static_cast<float>(m_height) / (2.0f * zoom) };
		const auto cameraPosition{ m_camera.position() };
		m_frameTimer.begin_frame();
		{
			ZoneScopedN("Window::particle-compute-encode");
			const auto particleDelta{ m_uncappedRender && m_fixedUpdateRate > 0.0
				? std::clamp(delta, 0.0, 0.1) : m_particleDeltaPending };
			m_particleSystem.encode_compute(m_device, m_queue, encoder, particleDelta,
				{ cameraPosition.x - halfWidth, cameraPosition.y - halfHeight,
					cameraPosition.x + halfWidth, cameraPosition.y + halfHeight },
				{ static_cast<float>(m_width), static_cast<float>(m_height) }, zoom,
				m_surfaceFormat, m_sampleCount, &m_frameTimer);
			m_particleDeltaPending = 0.0;
		}

		LightingSettings lightingSettings{};
		bool lightingActive{};
		{
			std::lock_guard lock{ m_lightingMutex };
			lightingSettings = m_lightingSettings;
			const auto particleLights{ lightingSettings.particleLights
				? m_particleSystem.lights().size() + m_particleSystem.emission_light_emitters() : std::size_t{} };
			const auto hasNegativeLights{ std::any_of(m_queuedLights.begin(), m_queuedLights.end(),
				[](const Light2D& light) { return light.intensity < 0.0f; }) };
			lightingActive = lighting_active(lightingSettings, m_queuedLights.size() + particleLights,
				m_queuedGlows.size(), hasNegativeLights || (m_queuedNoiseShadow && m_queuedNoiseShadow->darkness > 0.0f)
					|| (m_queuedAmbientOcclusion && m_queuedAmbientOcclusion->darkness > 0.0f)
					|| (m_queuedMist && mist_visible(*m_queuedMist)));
		}
		if (lightingActive && !m_lightRenderer.init(m_device, m_surfaceFormat, m_sampleCount))
			lightingActive = false;
		m_lightingRan = lightingActive;

		// A renderer with its own targets (a 3D scene) draws first; the scene pass then keeps its colour.
		const bool underlaid{ m_sceneUnderlayEventHandler.has_subscribers() };
		if (underlaid)
		{
			ZoneScopedN("Window::scene-underlay");
			m_sceneUnderlayEventHandler.fire({ .delta = delta, .encoder = encoder, .target = targetView, .format = m_surfaceFormat,
				.sampleCount = m_sampleCount, .width = m_width, .height = m_height, .window = *this });
		}

		const auto beginScenePass{ [&](bool clear, const char* timing)
		{
			wgpu::RenderPassColorAttachment colorAttachment
			{
				.view = targetView,
				.depthSlice = wgpu::kDepthSliceUndefined,
				.resolveTarget = nullptr,
				.loadOp = clear && !underlaid ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load,
				.storeOp = wgpu::StoreOp::Store,
				.clearValue = m_clearColor,
			};
			wgpu::RenderPassDepthStencilAttachment depthAttachment
			{
				.view = m_depthTextureView,
				.depthLoadOp = clear ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load,
				.depthStoreOp = wgpu::StoreOp::Store,
				.depthClearValue = 0.0f,
				.depthReadOnly = false,
				.stencilLoadOp = wgpu::LoadOp::Undefined,
				.stencilStoreOp = wgpu::StoreOp::Undefined,
				.stencilClearValue = 0,
				.stencilReadOnly = true,
			};
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &colorAttachment;
			passDesc.depthStencilAttachment = &depthAttachment;
			passDesc.timestampWrites = m_frameTimer.pass(timing);
			return encoder.BeginRenderPass(&passDesc);
		} };

		// Transparent sprites (and, with the lit sprites, particles) accumulate order independently and are then
		// composited over the target.
		const auto encodeTransparent{ [&](SpriteLayer layer)
		{
			{
			ZoneScopedN("Window::oit-pass");
			wgpu::RenderPassColorAttachment oitColorAttachments[2]
			{
				{
					.view = m_oitAccumulationView,
					.depthSlice = wgpu::kDepthSliceUndefined,
					.resolveTarget = nullptr,
					.loadOp = wgpu::LoadOp::Clear,
					.storeOp = wgpu::StoreOp::Store,
					.clearValue = { 0.0, 0.0, 0.0, 0.0 },
				},
				{
					.view = m_oitRevealageView,
					.depthSlice = wgpu::kDepthSliceUndefined,
					.resolveTarget = nullptr,
					.loadOp = wgpu::LoadOp::Clear,
					.storeOp = wgpu::StoreOp::Store,
					.clearValue = { 1.0, 1.0, 1.0, 1.0 },
				},
			};
			wgpu::RenderPassDepthStencilAttachment oitDepthAttachment
			{
				.view = m_depthTextureView,
				.depthLoadOp = wgpu::LoadOp::Undefined,
				.depthStoreOp = wgpu::StoreOp::Undefined,
				.depthClearValue = 0.0f,
				.depthReadOnly = true,
				.stencilLoadOp = wgpu::LoadOp::Undefined,
				.stencilStoreOp = wgpu::StoreOp::Undefined,
				.stencilClearValue = 0,
				.stencilReadOnly = true,
			};
			wgpu::RenderPassDescriptor oitPassDesc{};
			oitPassDesc.colorAttachmentCount = 2;
			oitPassDesc.colorAttachments = oitColorAttachments;
			oitPassDesc.depthStencilAttachment = &oitDepthAttachment;
			oitPassDesc.timestampWrites = m_frameTimer.pass("GPU ms: transparency");
			auto oitPass = encoder.BeginRenderPass(&oitPassDesc);
			draw_transparent_sprites(oitPass, layer);
			if (layer != SpriteLayer::Unlit)
				m_particleSystem.draw(oitPass);
			oitPass.End();
			}

			{
			ZoneScopedN("Window::composite-pass");
			wgpu::RenderPassColorAttachment compositeColorAttachment
			{
				.view = targetView,
				.depthSlice = wgpu::kDepthSliceUndefined,
				.resolveTarget = nullptr,
				.loadOp = wgpu::LoadOp::Load,
				.storeOp = wgpu::StoreOp::Store,
			};
			wgpu::RenderPassDescriptor compositePassDesc{};
			compositePassDesc.colorAttachmentCount = 1;
			compositePassDesc.colorAttachments = &compositeColorAttachment;
			compositePassDesc.timestampWrites = m_frameTimer.pass("GPU ms: transparency");
			auto compositePass = encoder.BeginRenderPass(&compositePassDesc);
			compositePass.SetPipeline(m_compositePipeline);
			compositePass.SetBindGroup(0, m_compositeBindGroup);
			compositePass.Draw(3, 1, 0, 0);
			compositePass.End();
			}
		} };

		const auto drawOverlay{ [&](const ShapeList& shapes, const std::vector<std::shared_ptr<const StaticShapeMesh>>& statics)
		{
			if (shapes.empty() && statics.empty())
				return;
			ZoneScopedN("Window::overlay-pass");
			wgpu::RenderPassColorAttachment overlayColorAttachment
			{
				.view = targetView,
				.depthSlice = wgpu::kDepthSliceUndefined,
				.resolveTarget = nullptr,
				.loadOp = wgpu::LoadOp::Load,
				.storeOp = wgpu::StoreOp::Store,
			};
			wgpu::RenderPassDepthStencilAttachment overlayDepthAttachment
			{
				.view = m_depthTextureView,
				.depthLoadOp = wgpu::LoadOp::Load,
				.depthStoreOp = wgpu::StoreOp::Store,
				.depthClearValue = 0.0f,
				.depthReadOnly = false,
				.stencilLoadOp = wgpu::LoadOp::Undefined,
				.stencilStoreOp = wgpu::StoreOp::Undefined,
				.stencilClearValue = 0,
				.stencilReadOnly = true,
			};
			wgpu::RenderPassDescriptor overlayPassDesc{};
			overlayPassDesc.colorAttachmentCount = 1;
			overlayPassDesc.colorAttachments = &overlayColorAttachment;
			overlayPassDesc.depthStencilAttachment = &overlayDepthAttachment;
			overlayPassDesc.timestampWrites = m_frameTimer.pass("GPU ms: overlay shapes");
			auto overlayPass = encoder.BeginRenderPass(&overlayPassDesc);
			for (const auto& mesh : statics)
				ShapeRenderer::draw_static(overlayPass, *mesh);
			ShapeRenderer::draw(overlayPass, shapes);
			overlayPass.End();
		} };

		{
			std::lock_guard lock{ m_materialMutex };
			m_frameMaterials.swap(m_queuedMaterials);
			m_queuedMaterials.clear();
			m_frameInterfaceSplits.swap(m_queuedInterfaceSplits);
			m_queuedInterfaceSplits.clear();
		}
		// Which of this frame's material draws go in a pass: world space ones that light (or all of them when
		// there is no lighting), the unlit ones after lighting, or the screen space ones.
		enum class MaterialPass { Scene, Unlit, Screen, Backdrop, Refraction };
		const auto drawMaterials{ [&](wgpu::RenderPassEncoder& target, MaterialPass which)
		{
			for (const auto& call : m_frameMaterials)
			{
				const bool refracts{ !call.screenSpace && MaterialRenderer::is_refraction(call.material) };
				const bool wanted{ which == MaterialPass::Refraction ? refracts
					: which == MaterialPass::Backdrop ? call.screenSpace && MaterialRenderer::is_backdrop(call.material)
					: which == MaterialPass::Screen ? call.screenSpace && !(m_interfaceActive && MaterialRenderer::is_backdrop(call.material))
					: !call.screenSpace && !refracts && (which == MaterialPass::Unlit
						? lightingActive && MaterialRenderer::is_unlit(call.material)
						: !(lightingActive && MaterialRenderer::is_unlit(call.material))) };
				if (wanted)
					MaterialRenderer::draw(target, call);
			}
		} };

		const bool interfaceActive{ (!m_frameInterfaceSplits.empty() || std::ranges::any_of(m_frameMaterials,
			[](const MaterialDraw& call) { return call.screenSpace && MaterialRenderer::is_backdrop(call.material); }))
			&& (multisampled || m_surfaceSupportsCopySource)
			&& m_backdropBlur.init(m_device, m_surfaceFormat, MaterialRenderer::backdropLevels) };
		m_interfaceActive = interfaceActive;

		{
		ZoneScopedN("Window::scene-pass");
		auto scenePass{ beginScenePass(true, "GPU ms: scene") };
		{
			std::lock_guard lock{ m_pendingTextureMutex };
			m_pendingTextures.swap(m_queuedTextures);
			m_queuedTextures.clear();
		}
		m_collectOccluders = lightingActive && lightingSettings.radiance.enabled;
		if (m_collectOccluders)
			m_occluderStep = radiance_still_step(radiance_grid({ .viewport = { static_cast<float>(m_width), static_cast<float>(m_height) },
				.cameraPosition = cameraPosition, .zoom = zoom }, lightingSettings.radiance, 1.0f));
		{
			std::lock_guard lock{ m_lightingMutex };
			m_collectAoCasters = lightingActive && ((m_queuedAmbientOcclusion && m_queuedAmbientOcclusion->darkness > 0.0f)
				|| (m_queuedMist && mist_visible(*m_queuedMist) && m_queuedMist->tallThinning > 0.0f));
		}
		handle_render_pass(scenePass, delta, lightingActive);
		drawMaterials(scenePass, MaterialPass::Scene);
		m_postSceneRenderEventHandler.fire({ .delta = delta, .pass = scenePass });
		if (!lightingActive)
			m_postUnlitRenderEventHandler.fire({ .delta = delta, .pass = scenePass });
		scenePass.End();
		}

		encodeTransparent(lightingActive ? SpriteLayer::Lit : SpriteLayer::All);

		auto overlayShapes = DebugShapes::take_queued();
		m_unlitOverlayShapes.clear();
		m_interfaceOverlayShapes.clear();
		if (lightingActive || interfaceActive)
		{
			// Interface and unlit shapes move out in order; lit ones close up behind them.
			std::size_t lit{};
			for (auto& shape : overlayShapes)
			{
				if (interfaceActive && shape_screen_space(shape)) m_interfaceOverlayShapes.push_back(std::move(shape));
				else if (lightingActive && shape_unlit(shape)) m_unlitOverlayShapes.push_back(std::move(shape));
				else if (&overlayShapes[lit++] != &shape) overlayShapes[lit - 1] = std::move(shape);
			}
			overlayShapes.resize(lit);
		}
		// Static meshes are lit world shapes: they go with the lit ones.
		drawOverlay(overlayShapes, DebugShapes::take_queued_static());

		// Surfaces that look through themselves (water) go over a copy of the world drawn so far, its shapes included,
		// before lighting.
		if (std::ranges::any_of(m_frameMaterials, [](const MaterialDraw& call)
				{ return !call.screenSpace && MaterialRenderer::is_refraction(call.material); })
			&& (multisampled || m_surfaceSupportsCopySource) && m_sceneCopy.init(m_device, m_surfaceFormat, 2))
		{
			ZoneScopedN("Window::refraction-pass");
			if (m_sceneCopy.encode(encoder, multisampled ? targetView : wgpu::TextureView{}, surfaceTexture.texture,
				m_width, m_height))
			{
				MaterialRenderer::set_backdrop(m_sceneCopy.view());
				auto refractionPass{ beginScenePass(false, "GPU ms: refraction") };
				drawMaterials(refractionPass, MaterialPass::Refraction);
				refractionPass.End();
				MaterialRenderer::set_backdrop({});
			}
		}
		if (!lightingActive && !interfaceActive && !m_screenSpaceSpriteGroupRanges.empty())
		{
			ZoneScopedN("Window::screen-space-sprites");
			auto screenSpacePass{ beginScenePass(false, "GPU ms: screen sprites") };
			draw_sprite_batches(screenSpacePass, m_screenSpacePipeline, m_sdfScreenSpacePipeline, SpriteLayer::ScreenSpace);
			screenSpacePass.End();
		}
		// After the overlay shapes: depth decides what covers what, so panels sit under a screen space material and
		// popups over it.
		if (!interfaceActive && std::ranges::any_of(m_frameMaterials, [](const MaterialDraw& call) { return call.screenSpace; }))
		{
			ZoneScopedN("Window::screen-materials");
			wgpu::RenderPassColorAttachment materialColour
			{
				.view = targetView,
				.depthSlice = wgpu::kDepthSliceUndefined,
				.resolveTarget = nullptr,
				.loadOp = wgpu::LoadOp::Load,
				.storeOp = wgpu::StoreOp::Store,
			};
			wgpu::RenderPassDepthStencilAttachment materialDepth
			{
				.view = m_depthTextureView,
				.depthLoadOp = wgpu::LoadOp::Load,
				.depthStoreOp = wgpu::StoreOp::Store,
				.depthClearValue = 0.0f,
				.depthReadOnly = false,
				.stencilLoadOp = wgpu::LoadOp::Undefined,
				.stencilStoreOp = wgpu::StoreOp::Undefined,
				.stencilClearValue = 0,
				.stencilReadOnly = true,
			};
			wgpu::RenderPassDescriptor materialDesc{};
			materialDesc.colorAttachmentCount = 1;
			materialDesc.colorAttachments = &materialColour;
			materialDesc.depthStencilAttachment = &materialDepth;
			materialDesc.timestampWrites = m_frameTimer.pass("GPU ms: screen materials");
			auto materialPass = encoder.BeginRenderPass(&materialDesc);
			drawMaterials(materialPass, MaterialPass::Screen);
			materialPass.End();
		}

		std::optional<NoiseShadow2D> frameNoiseShadow{};
		std::optional<AmbientOcclusion2D> frameAmbientOcclusion{};
		std::optional<MistFrame> frameMist{};
		// Held for the frame, so replacing it meanwhile cannot free it.
		std::shared_ptr<const MistMask> frameMistMask{};
		{
			std::lock_guard lock{ m_lightingMutex };
			m_frameLights.swap(m_queuedLights);
			m_frameGlows.swap(m_queuedGlows);
			m_frameOccluders.swap(m_queuedOccluders);
			m_frameRadianceCircles.swap(m_queuedRadianceCircles);
			frameNoiseShadow = std::exchange(m_queuedNoiseShadow, std::nullopt);
			frameAmbientOcclusion = std::exchange(m_queuedAmbientOcclusion, std::nullopt);
			m_frameAoDiscs.swap(m_queuedAoDiscs);
			m_queuedAoDiscs.clear();
			m_frameAoCuts.swap(m_queuedAoCuts);
			m_queuedAoCuts.clear();
			m_frameMistMovers.swap(m_queuedMistMovers);
			m_queuedMistMovers.clear();
			frameMistMask = m_mistMask;
			if (m_queuedMist)
				frameMist = MistFrame{ .mist = *m_queuedMist, .movers = m_frameMistMovers, .mask = frameMistMask.get() };
			m_queuedMist.reset();
			m_queuedLights.clear();
			m_queuedGlows.clear();
			m_queuedOccluders.clear();
			m_queuedRadianceCircles.clear();
		}
		if (m_aoCutBuffers[0] && m_aoCutBuffers[1])
		{
			// The shifted masks see the world moved back along the offset, so their shadows fall the offset on from it.
			const auto shifted{ ao_cuts_gpu(m_frameAoCuts, frameAmbientOcclusion ? frameAmbientOcclusion->offset : glm::vec2{}) };
			const auto standing{ ao_cuts_gpu(m_frameAoCuts, {}) };
			m_queue.WriteBuffer(m_aoCutBuffers[0], 0, &shifted, sizeof(shifted));
			m_queue.WriteBuffer(m_aoCutBuffers[1], 0, &standing, sizeof(standing));
		}
		if (lightingActive)
		{
			ZoneScopedN("Window::lighting");
			// A particle layer with no occluder this frame is drawn with layer 0, beneath them all.
			const auto occluded{ [this](std::uint32_t layer)
			{
				return layer != 0 && std::ranges::any_of(m_frameOccluders,
					[layer](const LightOccluder2D& occluder) { return occluder.layer == layer; });
			} };
			if (lightingSettings.particleLights && !m_particleSystem.lights().empty())
			{
				// Each emitter light goes in with its layer: layer 0 before the first occluder, others just after theirs.
				const auto particleLights{ m_particleSystem.lights() };
				const auto layers{ m_particleSystem.light_layers() };
				m_mergedLights.clear();
				const auto addLayer{ [&](std::uint32_t layer, bool unoccluded)
				{
					for (std::size_t index{}; index < particleLights.size(); ++index)
						if (layers[index] == layer || (unoccluded && !occluded(layers[index])))
							m_mergedLights.push_back(particleLights[index]);
				} };
				addLayer(0, true);
				std::size_t source{};
				for (auto& occluder : m_frameOccluders)
				{
					const auto end{ std::min<std::size_t>(occluder.firstLight, m_frameLights.size()) };
					m_mergedLights.insert(m_mergedLights.end(), m_frameLights.begin() + static_cast<std::ptrdiff_t>(source),
						m_frameLights.begin() + static_cast<std::ptrdiff_t>(end));
					source = std::max(source, end);
					occluder.firstLight = static_cast<std::uint32_t>(m_mergedLights.size());
					if (occluder.layer != 0) addLayer(occluder.layer, false);
				}
				m_mergedLights.insert(m_mergedLights.end(), m_frameLights.begin() + static_cast<std::ptrdiff_t>(source),
					m_frameLights.end());
				m_frameLights.swap(m_mergedLights);
			}
			m_lightRenderer.encode(m_device, m_queue, encoder, targetView, m_width, m_height,
				{ .viewport = { static_cast<float>(m_width), static_cast<float>(m_height) },
					.cameraPosition = cameraPosition, .zoom = zoom },
				lightingSettings, m_frameLights, m_frameGlows,
				[this, &lightingSettings, &occluded, &cameraPosition, zoom](wgpu::RenderPassEncoder& pass, std::uint32_t layer)
				{
					if (layer == 0)
						m_lightMapDrawEventHandler.fire({ .pass = pass, .viewportX = static_cast<float>(m_width),
							.viewportY = static_cast<float>(m_height), .cameraX = cameraPosition.x,
							.cameraY = cameraPosition.y, .zoom = zoom, .slot = 0 });
					if (!lightingSettings.particleLights) return;
					if (layer == 0)
						m_particleSystem.draw_lights(pass, [&](std::uint32_t emitter) { return !occluded(emitter); });
					else
						m_particleSystem.draw_lights(pass, [layer](std::uint32_t emitter) { return emitter == layer; });
				}, frameNoiseShadow ? &*frameNoiseShadow : nullptr, m_frameOccluders, m_frameRadianceCircles,
				[this](wgpu::RenderPassEncoder& pass, const LightView& gridView)
				{
					m_radianceOccluderDrawEventHandler.fire({ .pass = pass, .viewportX = gridView.viewport.x,
						.viewportY = gridView.viewport.y, .cameraX = gridView.cameraPosition.x,
						.cameraY = gridView.cameraPosition.y, .zoom = gridView.zoom, .slot = 0 });
					if (m_occluderSpriteGroupRanges.empty()) return;
					const float vp[8]{ gridView.viewport.x, gridView.viewport.y, 0.0f, 0.0f,
						gridView.cameraPosition.x, gridView.cameraPosition.y, gridView.zoom, 0.0f };
					m_queue.WriteBuffer(m_radianceViewportBuffer, 0, vp, sizeof(vp));
					pass.SetPipeline(m_radianceOccluderPipeline);
					pass.SetBindGroup(1, m_radianceViewportBindGroup);
					// The cuts where things stand: nothing beneath one blocks light.
					pass.SetBindGroup(2, m_aoCutBindGroups[1]);
					for (const auto& range : m_occluderSpriteGroupRanges)
					{
						pass.SetBindGroup(0, get_texture_bind_group(range.tex));
						pass.Draw(6, range.count, 0, range.start);
					}
				}, m_radianceOccluderDrawEventHandler.has_subscribers() ? 0ull : m_occluderSignature,
				frameAmbientOcclusion ? &*frameAmbientOcclusion : nullptr,
				[this, &frameAmbientOcclusion](wgpu::RenderPassEncoder& pass, const LightView& aoView, std::uint32_t slot)
				{
					// Sprites cast and mark where they stand; stand-ins cast (slot 2) apart from their silhouettes (3).
					constexpr std::array<std::size_t, 4> lists{ 0, 0, 1, 2 };
					if (slot >= m_aoViewportBuffers.size()) return;
					if (slot < 2)
						m_aoCasterDrawEventHandler.fire({ .pass = pass, .viewportX = aoView.viewport.x,
							.viewportY = aoView.viewport.y, .cameraX = aoView.cameraPosition.x,
							.cameraY = aoView.cameraPosition.y, .zoom = aoView.zoom, .slot = slot });
					if (!m_aoSpriteGroupRanges[lists[slot]].empty())
					{
						const float vp[8]{ aoView.viewport.x, aoView.viewport.y, 0.0f, 0.0f,
							aoView.cameraPosition.x, aoView.cameraPosition.y, aoView.zoom, 0.0f };
						m_queue.WriteBuffer(m_aoViewportBuffers[slot], 0, vp, sizeof(vp));
						pass.SetPipeline(m_aoCasterPipeline);
						pass.SetBindGroup(1, m_aoViewportBindGroups[slot]);
						pass.SetBindGroup(2, m_aoCutBindGroups[slot % 2]);
						for (const auto& range : m_aoSpriteGroupRanges[lists[slot]])
						{
							pass.SetBindGroup(0, get_texture_bind_group(range.tex));
							pass.Draw(6, range.count, 0, range.start);
						}
					}
					// The disc stand-ins: swept along the offset for their shadow, three quarters size for their silhouettes.
					// A disc sprite is 31.5 pixels across its 64 and covers where it is half opaque.
					if ((slot != 2 && slot != 3) || m_frameAoDiscs.empty()) return;
					const auto sweep{ slot == 2 && frameAmbientOcclusion ? frameAmbientOcclusion->offset : glm::vec2{} };
					const float view[12]{ aoView.viewport.x, aoView.viewport.y, 0.0f, 0.0f,
						aoView.cameraPosition.x, aoView.cameraPosition.y, aoView.zoom, 0.0f,
						sweep.x, sweep.y, (slot == 2 ? 1.0f : 0.75f) * 31.5f / 32.0f, 0.0f };
					m_queue.WriteBuffer(m_aoDiscViewBuffers[slot - 2], 0, view, sizeof(view));
					pass.SetPipeline(m_aoDiscPipeline);
					pass.SetBindGroup(0, m_aoDiscViewBindGroups[slot - 2]);
					for (const auto& batch : m_frameAoDiscs)
					{
						pass.SetVertexBuffer(0, batch->buffer, 0, static_cast<std::uint64_t>(batch->count) * sizeof(glm::vec3));
						pass.Draw(6, batch->count);
					}
				}, frameMist ? &*frameMist : nullptr,
				[this, &cameraPosition, zoom](wgpu::RenderPassEncoder& pass)
				{
					const auto fireSurfaceDraw{ [&]
					{
						m_surfaceDrawEventHandler.fire({ .pass = pass, .viewportX = static_cast<float>(m_width),
							.viewportY = static_cast<float>(m_height), .cameraX = cameraPosition.x,
							.cameraY = cameraPosition.y, .zoom = zoom, .slot = 0 });
					} };
					// The lit sprites with surfaces, as the scene pass drew them.
					if (!m_surfacePipeline)
					{
						fireSurfaceDraw();
						return;
					}
					bool bound{};
					for (const auto& range : m_spriteGroupRanges)
					{
						if (range.distanceField || range.tex == nullptr || range.tex->surface() == nullptr) continue;
						const auto group{ surface_bind_group(range.tex) };
						if (!group) continue;
						if (!bound)
						{
							pass.SetPipeline(m_surfacePipeline);
							pass.SetBindGroup(1, m_viewportBindGroup);
							bound = true;
						}
						pass.SetBindGroup(0, get_texture_bind_group(range.tex));
						pass.SetBindGroup(2, group);
						pass.Draw(6, range.count, 0, range.start);
					}
					fireSurfaceDraw();
				});

			{
			ZoneScopedN("Window::unlit-scene-pass");
			MaterialRenderer::set_light_map(m_lightRenderer.light_map_view());
			auto unlitPass{ beginScenePass(false, "GPU ms: unlit scene") };
			for (const auto& call : m_unlitShapes.calls())
				ShapeRenderer::draw(unlitPass, call);
			draw_sprite_batches(unlitPass, m_pipeline, m_sdfPipeline, SpriteLayer::Unlit);
			drawMaterials(unlitPass, MaterialPass::Unlit);
			m_postUnlitRenderEventHandler.fire({ .delta = delta, .pass = unlitPass });
			unlitPass.End();
			MaterialRenderer::set_light_map({});
			}
			const bool unlitBatches{ std::ranges::any_of(m_staticSpriteBatches,
				[](const auto& batch) { return batch->unlit() && batch->ready() && batch->visible(); }) };
			if (!m_unlitSpriteGroupRanges.empty() || unlitBatches)
				encodeTransparent(SpriteLayer::Unlit);
			drawOverlay(m_unlitOverlayShapes, {});
			if (!interfaceActive && !m_screenSpaceSpriteGroupRanges.empty())
			{
				ZoneScopedN("Window::screen-space-sprites");
				auto screenSpacePass{ beginScenePass(false, "GPU ms: screen sprites") };
				draw_sprite_batches(screenSpacePass, m_screenSpacePipeline, m_sdfScreenSpacePipeline, SpriteLayer::ScreenSpace);
				screenSpacePass.End();
			}
			m_unlitShapes.clear();
		}
		m_pendingTextures.clear();

		if (interfaceActive)
		{
			ZoneScopedN("Window::interface");
			m_interfaceTimer.begin_frame();
			// Depth starts over, so the interface covers the world whatever the depths in either.
			bool firstPass{ true };
			const auto beginInterfacePass{ [&]
			{
				wgpu::RenderPassColorAttachment interfaceColour
				{
					.view = targetView,
					.depthSlice = wgpu::kDepthSliceUndefined,
					.resolveTarget = nullptr,
					.loadOp = wgpu::LoadOp::Load,
					.storeOp = wgpu::StoreOp::Store,
				};
				wgpu::RenderPassDepthStencilAttachment interfaceDepth
				{
					.view = m_depthTextureView,
					.depthLoadOp = firstPass ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load,
					.depthStoreOp = wgpu::StoreOp::Store,
					.depthClearValue = 0.0f,
					.depthReadOnly = false,
					.stencilLoadOp = wgpu::LoadOp::Undefined,
					.stencilStoreOp = wgpu::StoreOp::Undefined,
					.stencilClearValue = 0,
					.stencilReadOnly = true,
				};
				firstPass = false;
				wgpu::RenderPassDescriptor interfaceDesc{};
				interfaceDesc.label = "interface pass";
				interfaceDesc.colorAttachmentCount = 1;
				interfaceDesc.colorAttachments = &interfaceColour;
				interfaceDesc.depthStencilAttachment = &interfaceDepth;
				interfaceDesc.timestampWrites = m_interfaceTimer.pass("GPU ms: interface");
				return encoder.BeginRenderPass(&interfaceDesc);
			} };
			// Copies and blurs everything drawn so far for the backdrop materials drawn next.
			const auto blurBackdrop{ [&]
			{
				const auto blurred{ m_backdropBlur.encode(encoder, multisampled ? targetView : wgpu::TextureView{},
					surfaceTexture.texture, m_width, m_height, &m_interfaceTimer, "GPU ms: backdrop blur") };
				MaterialRenderer::set_backdrop(blurred ? m_backdropBlur.view() : wgpu::TextureView{});
			} };

			const auto segments{ interface_segments() };
			if (segments.size() <= 1)
			{
				// One layer: every backdrop draw looks through one copy of the frame, and the interface goes over it.
				blurBackdrop();
				auto interfacePass{ beginInterfacePass() };
				drawMaterials(interfacePass, MaterialPass::Backdrop);
				fire_interface_event(interfacePass, -std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
				for (const auto& call : m_interfaceShapes.calls())
					ShapeRenderer::draw(interfacePass, call);
				if (!m_interfaceOverlayShapes.empty())
					ShapeRenderer::draw(interfacePass, m_interfaceOverlayShapes);
				draw_sprite_batches(interfacePass, m_screenSpacePipeline, m_sdfScreenSpacePipeline, SpriteLayer::ScreenSpace);
				drawMaterials(interfacePass, MaterialPass::Screen);
				interfacePass.End();
			}
			else
				encode_interface_layers(segments, beginInterfacePass, blurBackdrop);
			m_interfaceTimer.end_frame(encoder);
			MaterialRenderer::set_backdrop({});
			m_interfaceShapes.clear();
		}

		wgpu::RenderPassColorAttachment uiColorAttachment
		{
			.view = targetView,
			.depthSlice = wgpu::kDepthSliceUndefined,
			.resolveTarget = multisampled ? surfaceView : wgpu::TextureView{},
			.loadOp = wgpu::LoadOp::Load,
			.storeOp = wgpu::StoreOp::Store,
		};
		wgpu::RenderPassDepthStencilAttachment uiDepthAttachment
		{
			.view = m_depthTextureView,
			.depthLoadOp = wgpu::LoadOp::Undefined,
			.depthStoreOp = wgpu::StoreOp::Undefined,
			.depthClearValue = 0.0f,
			.depthReadOnly = true,
			.stencilLoadOp = wgpu::LoadOp::Undefined,
			.stencilStoreOp = wgpu::StoreOp::Undefined,
			.stencilClearValue = 0,
			.stencilReadOnly = true,
		};
		wgpu::RenderPassDescriptor uiPassDesc{};
		uiPassDesc.colorAttachmentCount = 1;
		uiPassDesc.colorAttachments = &uiColorAttachment;
		uiPassDesc.depthStencilAttachment = &uiDepthAttachment;
		uiPassDesc.timestampWrites = m_frameTimer.pass("GPU ms: gui and resolve");
		auto uiPass = encoder.BeginRenderPass(&uiPassDesc);
		{
			ZoneScopedN("Window::ui");
			render_gui(uiPass, delta);
		}
		uiPass.End();
		m_frameTimer.end_frame(encoder);

		// Submit commands to GPU
		{
			ZoneScopedN("Window::finalise");

			wgpu::CommandBufferDescriptor bufferDesc
			{
				.nextInChain = nullptr,
				.label = "frame cmd buffer",
			};
			wgpu::CommandBuffer command{};
			{
				ZoneScopedN("Window::command-finish");
				command = encoder.Finish(&bufferDesc);
			}
			{
				ZoneScopedN("Window::queue-submit");
				m_queue.Submit(1, &command);
				// The GPU timings may now be read back.
				m_lightRenderer.submitted();
				m_interfaceTimer.submitted();
				m_frameTimer.submitted();
			}

			std::vector<PendingDrawBatch> pendingBatches{};
			{
				std::lock_guard lock{ m_pendingDrawMutex };
				pendingBatches = std::move(m_pendingDrawBatches);
				m_pendingDrawBatches.clear();
			}
			for (const auto& batch : pendingBatches)
				draw_pending_batch(batch, surfaceView);

			if (frameImageRequest && frameImageReadback.Get() != nullptr)
			{
				wgpu::TexelCopyTextureInfo source{};
				source.texture = surfaceTexture.texture;
				source.aspect = wgpu::TextureAspect::All;
				wgpu::TexelCopyBufferInfo destination{};
				destination.buffer = frameImageReadback;
				destination.layout.bytesPerRow = frameImageBytesPerRow;
				destination.layout.rowsPerImage = m_height;
				const wgpu::Extent3D extent{ m_width, m_height, 1 };
				wgpu::CommandEncoderDescriptor copyEncoderDesc{};
				copyEncoderDesc.label = "frame image copy encoder";
				auto copyEncoder{ m_device.CreateCommandEncoder(&copyEncoderDesc) };
				copyEncoder.CopyTextureToBuffer(&source, &destination, &extent);
				wgpu::CommandBufferDescriptor copyBufferDesc{};
				copyBufferDesc.label = "frame image copy command";
				auto copyCommand{ copyEncoder.Finish(&copyBufferDesc) };
				m_queue.Submit(1, &copyCommand);
				frameImageCopyQueued = true;
			}

			// Every submit of the frame is in: what was released during it can be destroyed now.
			{
				ZoneScopedN("Window::destroy-released");
				gpu::destroy_released();
			}

			{
				ZoneScopedN("Window::present");
#ifndef __EMSCRIPTEN__
				m_surface.Present();
#endif
			}

			// Let the device progress
			{
				ZoneScopedN("Window::device-tick");
#ifndef __EMSCRIPTEN__
				// (This ticks the device as well. Its tick alone runs read-backs' callbacks only when it is the first to notice
				// that work has finished; other calls in a frame often are before it, which left them waiting for seconds.)
				m_instance.ProcessEvents();
#endif
			}
		}

		if (frameImageRequest)
		{
			if (frameImageCopyQueued)
				m_frameImageEventHandler.fire(read_frame_image(*frameImageRequest, frameImageReadback, frameImageBytesPerRow));
			else
			{
				frameImageError.compared = frameImageRequest->reference != nullptr;
				m_frameImageEventHandler.fire(std::move(frameImageError));
			}
		}
	}
	return true;
}


std::vector<ax::GpuPassTimer::Timing> ax::Window::gpu_timings() const
{
	auto timings{ m_lightRenderer.gpu_timings() };
	const auto& interfaceTimings{ m_interfaceTimer.last() };
	timings.insert(timings.end(), interfaceTimings.begin(), interfaceTimings.end());
	const auto& frameTimings{ m_frameTimer.last() };
	timings.insert(timings.end(), frameTimings.begin(), frameTimings.end());
	return timings;
}

void ax::Window::fire_interface_event(wgpu::RenderPassEncoder& pass, float low, float high)
{
	if (m_interfaceEventHandler.has_subscribers())
		m_interfaceEventHandler.fire({ .pass = pass, .low = low, .high = high, .format = m_surfaceFormat, .sampleCount = m_sampleCount, .width = m_width, .height = m_height });
}

void ax::Window::handle_render_pass(wgpu::RenderPassEncoder& pass, double delta, bool splitUnlit)
{
	{
		ZoneScopedN("Window::render-event");

		m_unlitShapes.clear();
		m_interfaceShapes.clear();
		// Stops capturing even if a handler throws.
		struct Capture
		{
			Capture(UnlitShapeCapture* unlit, UnlitShapeCapture* screen) noexcept
			{
				ShapeRenderer::set_unlit_capture(unlit);
				ShapeRenderer::set_screen_capture(screen);
			}
			~Capture()
			{
				ShapeRenderer::set_unlit_capture(nullptr);
				ShapeRenderer::set_screen_capture(nullptr);
			}
		} capture{ splitUnlit ? &m_unlitShapes : nullptr, m_interfaceActive ? &m_interfaceShapes : nullptr };
		if (!m_interfaceActive) fire_interface_event(pass, -std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
		// Send out the draw event
		m_renderEventHandler.fire
		({
			.delta = delta,
			.pass = pass
		});
	}

	{
		ZoneScopedN("Window::sprite-batch");

		// Group sprite records by texture so we can issue one instanced draw per texture.
		{
			ZoneScopedN("Window::sprite-grouping");
			m_spriteGroupRanges.clear();
			m_unlitSpriteGroupRanges.clear();
			m_screenSpaceSpriteGroupRanges.clear();
			m_occluderSpriteGroupRanges.clear();
			for (auto& ranges : m_aoSpriteGroupRanges) ranges.clear();
			m_aoCasterSprites = 0;
			m_occluderSignature = 14695981039346656037ull;
			m_occluderSprites = 0;
			for (auto* sprite : m_activeSprites)
			{
				if (sprite->tex == sprite->groupedTexture)
					continue;

				if (sprite->groupedTexture != nullptr)
				{
					auto& oldGroup = m_spriteGroups[sprite->groupedTexture];
					oldGroup.erase(std::remove(oldGroup.begin(), oldGroup.end(), sprite), oldGroup.end());
				}

				sprite->groupedTexture = sprite->tex;
				if (sprite->tex != nullptr)
					m_spriteGroups[sprite->tex].push_back(sprite);
			}

			for (auto& group : m_pendingSpriteGroups)
				group.second.clear();
			for (const auto& sprite : m_pendingTextures)
				if (sprite.tex != nullptr)
					m_pendingSpriteGroups[sprite.tex].push_back(&sprite);

		}

		size_t spriteCount = 0;
		size_t sdfSpriteCount = 0;
		// Groups of destroyed textures linger empty, so only a group with sprites may touch its texture.
		const auto countGroups = [&](const auto& groups)
		{
			for (const auto& group : groups)
				if (!group.second.empty())
				{
					(group.first->distance_field() ? sdfSpriteCount : spriteCount) += group.second.size();
					// Occluders are uploaded a second time for the radiance cascades' scene.
					if (m_collectOccluders && !group.first->distance_field())
						for (const auto* sprite : group.second)
							spriteCount += (sprite->gpuData.useRegion & sprite_flag_occluder) != 0 ? 1 : 0;
					// And ambient occlusion casters for its mask.
					if (m_collectAoCasters && !group.first->distance_field())
						for (const auto* sprite : group.second)
							spriteCount += (sprite->gpuData.useRegion & sprite_flag_ao_caster) != 0 ? 1 : 0;
				}
		};
		countGroups(m_spriteGroups);
		countGroups(m_pendingSpriteGroups);

		ensure_uniform_capacity(static_cast<uint32_t>(spriteCount));
		ensure_sdf_uniform_capacity(static_cast<uint32_t>(sdfSpriteCount));
		m_spriteGroupRanges.reserve(m_spriteGroups.size());
		m_screenSpaceSpriteGroupRanges.reserve(m_spriteGroups.size());
		// Every group's instances go into one array per pipeline, uploaded with a single write after the groups.
		m_spriteUploadData.clear();
		m_sdfUploadData.clear();
		m_spriteUploadData.reserve(spriteCount);
		m_sdfUploadData.reserve(sdfSpriteCount);

		auto uploadGroup = [this, splitUnlit](Texture* tex, const std::vector<const SpriteDefinition*>& activeSprites, const std::vector<const SpriteDefinition*>* pendingSprites)
		{
			ZoneScopedN("Window::sprite-upload-group");
			m_spriteUploadSources.clear();
			if (pendingSprites != nullptr)
				for (const auto* sprite : *pendingSprites)
					m_spriteUploadSources.push_back(sprite);
			for (const auto* sprite : activeSprites)
				if (!sprite->group || sprite->group->visible())
					m_spriteUploadSources.push_back(sprite);

			if (m_spriteUploadSources.empty())
				return;

			// Keep screen-space sprites after scene rendering even when no lighting split is active.
			m_litUploadScratch.clear();
			m_unlitUploadScratch.clear();
			m_screenSpaceUploadScratch.clear();
			m_occluderUploadScratch.clear();
			for (auto& scratch : m_aoUploadScratch) scratch.clear();
			const bool distanceField{ tex->distance_field() };
			for (const auto* sprite : m_spriteUploadSources)
			{
				if ((sprite->gpuData.useRegion & sprite_flag_ao_only) != 0)
				{
					if (m_collectAoCasters && !distanceField && (sprite->gpuData.useRegion & sprite_flag_ao_caster) != 0)
						m_aoUploadScratch[(sprite->gpuData.useRegion & sprite_flag_ao_silhouette) != 0 ? 2 : 1].push_back(sprite);
				}
				else if (sprite->gpuData.screenSpace != 0)
					m_screenSpaceUploadScratch.push_back(sprite);
				else if (splitUnlit && sprite_unlit(sprite->gpuData))
					m_unlitUploadScratch.push_back(sprite);
				else
				{
					m_litUploadScratch.push_back(sprite);
					if (m_collectOccluders && !distanceField && (sprite->gpuData.useRegion & sprite_flag_occluder) != 0)
						m_occluderUploadScratch.push_back(sprite);
					if (m_collectAoCasters && !distanceField && (sprite->gpuData.useRegion & sprite_flag_ao_caster) != 0)
						m_aoUploadScratch[0].push_back(sprite);
				}
			}

			const auto append = [&](const std::vector<const SpriteDefinition*>& sprites,
				std::vector<SpriteGroupRange>& ranges)
			{
				if (sprites.empty())
					return;
				ranges.push_back({ tex, static_cast<uint32_t>(distanceField ? m_sdfUploadData.size() : m_spriteUploadData.size()),
					static_cast<uint32_t>(sprites.size()), distanceField });
				for (const auto* sprite : sprites)
				{
					if (distanceField)
						m_sdfUploadData.push_back(tex->sdf_gpu_data_for(*sprite));
					else
						m_spriteUploadData.push_back(tex->gpu_data_for(sprite->gpuData));
				}
			};
			append(m_litUploadScratch, m_spriteGroupRanges);
			append(m_unlitUploadScratch, m_unlitSpriteGroupRanges);
			append(m_screenSpaceUploadScratch, m_screenSpaceSpriteGroupRanges);
			// Occluders are never distance field sprites, so theirs are the ordinary instances appended next.
			const auto occluderStart{ m_spriteUploadData.size() };
			append(m_occluderUploadScratch, m_occluderSpriteGroupRanges);
			for (std::size_t set{}; set < m_aoUploadScratch.size(); ++set)
			{
				append(m_aoUploadScratch[set], m_aoSpriteGroupRanges[set]);
				m_aoCasterSprites += static_cast<std::uint32_t>(m_aoUploadScratch[set].size());
			}
			// What the shadows' occluders are this frame, so unchanged ones need not be traced again.
			m_occluderSprites += static_cast<std::uint32_t>(m_occluderUploadScratch.size());
			if (!m_occluderUploadScratch.empty())
			{
				static_assert(sizeof(SpriteGpuData) % sizeof(std::uint64_t) == 0);
				for (std::size_t index{ occluderStart }; index < occluderStart + m_occluderUploadScratch.size(); ++index)
				{
					// Where it lies, to a step the grid cannot show: one swaying in place is not traced again every frame.
					auto still{ m_spriteUploadData[index] };
					const glm::vec2 size{ still.region.y != 0
						? glm::vec2{ static_cast<float>(still.region.y & 0xFFFFu), static_cast<float>(still.region.y >> 16) }
						: glm::vec2{ static_cast<float>(tex->width()), static_cast<float>(tex->height()) } };
					still.pos = radiance_still(still.pos, m_occluderStep);
					still.rotation = radiance_still(still.rotation * std::max(glm::length(size * still.scale), 1.0f), m_occluderStep);
					const auto words{ std::bit_cast<std::array<std::uint64_t, sizeof(SpriteGpuData) / sizeof(std::uint64_t)>>(still) };
					for (const auto word : words)
						m_occluderSignature = (m_occluderSignature ^ word) * 1099511628211ull;
				}
			}
		};

		for (const auto& group : m_spriteGroups)
		{
			auto pendingGroup = m_pendingSpriteGroups.find(group.first);
			uploadGroup(group.first, group.second, pendingGroup == m_pendingSpriteGroups.end() ? nullptr : &pendingGroup->second);
		}
		static const std::vector<const SpriteDefinition*> emptyGroup;
		for (const auto& group : m_pendingSpriteGroups)
		{
			if (m_spriteGroups.find(group.first) == m_spriteGroups.end())
				uploadGroup(group.first, emptyGroup, &group.second);
		}
		if (!m_spriteUploadData.empty())
			m_queue.WriteBuffer(m_uniforms, 0, m_spriteUploadData.data(), m_spriteUploadData.size() * m_uniformStride);
		if (!m_sdfUploadData.empty())
			m_queue.WriteBuffer(m_sdfUniforms, 0, m_sdfUploadData.data(), m_sdfUploadData.size() * SdfSpriteGpuData::gpuDataSize);

		draw_sprite_batches(pass, m_pipeline, m_sdfPipeline, splitUnlit ? SpriteLayer::Lit : SpriteLayer::All);
	}

}


void ax::Window::draw_sprite_batches(wgpu::RenderPassEncoder& pass, const wgpu::RenderPipeline& pipeline,
	const wgpu::RenderPipeline& sdfPipeline, SpriteLayer layer, const wgpu::BindGroup* viewport)
{
	ZoneScopedN("Window::sprite-draw");
	const auto& viewportGroup{ viewport ? *viewport : m_viewportBindGroup };
	pass.SetPipeline(pipeline);
	pass.SetBindGroup(1, viewportGroup);
	// Static batches precede ordinary sprites in both passes, with stable caller-specified order.
	for (const auto& batch : m_staticSpriteBatches)
	{
		if (!batch->ready() || !batch->visible()
			|| layer == SpriteLayer::ScreenSpace
			|| (layer == SpriteLayer::Lit && batch->unlit()) || (layer == SpriteLayer::Unlit && !batch->unlit()))
			continue;
		pass.SetBindGroup(0, batch->m_bindGroup);
		pass.Draw(6, static_cast<std::uint32_t>(batch->size()));
	}
	const auto& ranges{ layer == SpriteLayer::Unlit ? m_unlitSpriteGroupRanges
		: layer == SpriteLayer::ScreenSpace ? m_screenSpaceSpriteGroupRanges : m_spriteGroupRanges };
	// Distance-field ranges follow the ordinary ones; depth decides the order between them.
	for (const auto distanceField : { false, true })
	{
		bool pipelineSet{};
		for (const auto& range : ranges)
		{
			if (range.distanceField != distanceField)
				continue;
			if (!pipelineSet)
			{
				pass.SetPipeline(distanceField ? sdfPipeline : pipeline);
				pass.SetBindGroup(1, viewportGroup);
				pipelineSet = true;
			}
			pass.SetBindGroup(0, get_texture_bind_group(range.tex));
			pass.Draw(6, range.count, 0, range.start);
		}
	}
}

void ax::Window::draw_transparent_sprites(wgpu::RenderPassEncoder& pass, SpriteLayer layer)
{
	draw_sprite_batches(pass, m_oitPipeline, m_sdfOitPipeline, layer);
}

void ax::Window::set_lighting(const LightingSettings& settings)
{
	std::lock_guard lock{ m_lightingMutex };
	m_lightingSettings = settings;
}

ax::LightingSettings ax::Window::lighting() const
{
	std::lock_guard lock{ m_lightingMutex };
	return m_lightingSettings;
}

void ax::Window::submit_material_draw(MaterialDraw draw)
{
	std::lock_guard lock{ m_materialMutex };
	m_queuedMaterials.push_back(std::move(draw));
}

void ax::Window::set_backdrop_layer_limit(std::uint32_t limit) noexcept
{
	m_backdropLayerLimit = std::clamp(limit, 1u, max_backdrop_layers);
}

void ax::Window::split_interface_at(float z)
{
	std::lock_guard lock{ m_materialMutex };
	if (m_queuedInterfaceSplits.size() < max_interface_splits && std::isfinite(z))
		m_queuedInterfaceSplits.push_back(z);
}

std::vector<ax::Window::InterfaceSegment> ax::Window::interface_segments() const
{
	// The floors of the backdrop draws, lowest first.
	std::vector<float> floors{};
	for (const auto& call : m_frameMaterials)
		if (call.screenSpace && !call.quads.empty() && MaterialRenderer::is_backdrop(call.material))
			floors.push_back(std::ranges::min(call.quads, {}, &MaterialQuad::z).z);
	std::ranges::sort(floors);
	floors.erase(std::unique(floors.begin(), floors.end()), floors.end());

	std::vector<InterfaceSegment> segments{};
	const auto limit{ m_backdropLayerLimit.load() };
	if (limit <= 1 || floors.empty())
		// Everything over one copy, made before anything of the interface is drawn.
		segments.push_back({ -std::numeric_limits<float>::max(), !floors.empty() });
	else
	{
		// What lies below every layer goes first, with no copy of its own; past the limit the lowest layers merge.
		segments.push_back({ -std::numeric_limits<float>::max(), false });
		const auto kept{ std::min<std::size_t>(floors.size(), limit) };
		segments.push_back({ floors.front(), true });
		for (auto index{ floors.size() - kept + 1 }; index < floors.size(); ++index)
			segments.push_back({ floors[index], true });
	}
	for (const auto split : m_frameInterfaceSplits)
		if (std::ranges::none_of(segments, [split](const InterfaceSegment& segment) { return segment.floor == split; }))
			segments.push_back({ split, false });
	std::ranges::stable_sort(segments, {}, &InterfaceSegment::floor);
	return segments;
}

void ax::Window::encode_interface_layers(const std::vector<InterfaceSegment>& segments,
	const std::function<wgpu::RenderPassEncoder()>& beginPass, const std::function<void()>& blurBackdrop)
{
	ZoneScopedN("Window::interface-layers");
	TracyPlot("Interface segments", static_cast<std::int64_t>(segments.size()));
	const auto count{ std::min(segments.size(), m_segmentViewportBuffers.size()) };
	const auto top{ std::numeric_limits<float>::max() };
	// Each stretch's z window, for the screen space sprites.
	for (std::size_t index{}; index < count; ++index)
	{
		const float vp[8]{
			static_cast<float>(m_width), static_cast<float>(m_height), segments[index].floor,
			index + 1 < count ? segments[index + 1].floor : top,
			m_camera.position().x, m_camera.position().y, m_camera.zoom(), 0.f,
		};
		m_queue.WriteBuffer(m_segmentViewportBuffers[index], 0, vp, sizeof(vp));
	}
	// A material draw's quads in [low, high): all of it, none, or a copy of the share.
	const auto drawMaterialsIn{ [this](wgpu::RenderPassEncoder& pass, bool backdrop, float low, float high)
	{
		for (const auto& call : m_frameMaterials)
		{
			if (!call.screenSpace || MaterialRenderer::is_backdrop(call.material) != backdrop)
				continue;
			const auto inside{ [low, high](const MaterialQuad& quad) { return quad.z >= low && quad.z < high; } };
			const auto share{ std::ranges::count_if(call.quads, inside) };
			if (share == 0)
				continue;
			if (static_cast<std::size_t>(share) == call.quads.size())
			{
				MaterialRenderer::draw(pass, call);
				continue;
			}
			m_segmentDraw.material = call.material;
			m_segmentDraw.params = call.params;
			m_segmentDraw.screenSpace = true;
			m_segmentDraw.quads.clear();
			std::ranges::copy_if(call.quads, std::back_inserter(m_segmentDraw.quads), inside);
			MaterialRenderer::draw(pass, m_segmentDraw);
		}
	} };

	wgpu::RenderPassEncoder pass{};
	bool open{};
	for (std::size_t index{}; index < count; ++index)
	{
		ZoneScopedN("Window::interface-layer");
		if (segments[index].blur)
		{
			if (open) pass.End();
			open = false;
			blurBackdrop();
		}
		if (!open)
		{
			pass = beginPass();
			open = true;
		}
		const auto low{ segments[index].floor };
		const auto high{ index + 1 < count ? segments[index + 1].floor : top };
		drawMaterialsIn(pass, true, low, high);
		fire_interface_event(pass, low, high);
		for (const auto& call : m_interfaceShapes.calls())
			ShapeRenderer::draw(pass, call, low, high);
		if (!m_interfaceOverlayShapes.empty())
			ShapeRenderer::draw(pass, m_interfaceOverlayShapes, low, high);
		draw_sprite_batches(pass, m_screenSpacePipeline, m_sdfScreenSpacePipeline, SpriteLayer::ScreenSpace,
			&m_segmentViewportBindGroups[index]);
		drawMaterialsIn(pass, false, low, high);
	}
	if (open) pass.End();
}

void ax::Window::submit_lights(std::vector<Light2D>& lights, std::vector<Glow2D>& glows)
{
	std::lock_guard lock{ m_lightingMutex };
	m_queuedLights.swap(lights);
	m_queuedGlows.swap(glows);
	m_queuedOccluders.clear();
	lights.clear();
	glows.clear();
}

void ax::Window::submit_lights(std::vector<Light2D>& lights, std::vector<Glow2D>& glows,
	std::vector<LightOccluder2D>& occluders)
{
	std::lock_guard lock{ m_lightingMutex };
	m_queuedLights.swap(lights);
	m_queuedGlows.swap(glows);
	m_queuedOccluders.swap(occluders);
	lights.clear();
	glows.clear();
	occluders.clear();
}

void ax::Window::submit_radiance_circles(std::vector<RadianceCircle>& circles)
{
	std::lock_guard lock{ m_lightingMutex };
	m_queuedRadianceCircles.swap(circles);
	circles.clear();
}

void ax::Window::submit_noise_shadow(std::optional<NoiseShadow2D> shadow)
{
	std::lock_guard lock{ m_lightingMutex };
	m_queuedNoiseShadow = std::move(shadow);
}

void ax::Window::submit_mist(std::optional<Mist2D> mist, std::vector<MistMover>& movers)
{
	std::lock_guard lock{ m_lightingMutex };
	m_queuedMist = std::move(mist);
	m_queuedMistMovers.swap(movers);
	movers.clear();
}

void ax::Window::submit_mist_mask(std::shared_ptr<const MistMask> mask)
{
	std::lock_guard lock{ m_lightingMutex };
	m_mistMask = std::move(mask);
}

void ax::Window::submit_ambient_occlusion(std::optional<AmbientOcclusion2D> occlusion)
{
	std::lock_guard lock{ m_lightingMutex };
	m_queuedAmbientOcclusion = std::move(occlusion);
}

std::shared_ptr<const ax::Window::AoDiscBatch> ax::Window::create_ao_disc_batch(std::span<const glm::vec3> discs)
{
	if (discs.empty()) return nullptr;
	auto batch{ std::make_shared<AoDiscBatch>() };
	wgpu::BufferDescriptor desc{};
	desc.label = "AmbientOcclusionDiscs";
	desc.size = discs.size_bytes();
	desc.usage = wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst;
	batch->buffer = gpu::create_buffer(m_device, desc, "Lighting");
	m_queue.WriteBuffer(batch->buffer, 0, discs.data(), discs.size_bytes());
	batch->count = static_cast<std::uint32_t>(discs.size());
	return batch;
}

void ax::Window::submit_ao_discs(std::shared_ptr<const AoDiscBatch> batch)
{
	if (!batch || batch->count == 0) return;
	std::lock_guard lock{ m_lightingMutex };
	m_queuedAoDiscs.push_back(std::move(batch));
}

void ax::Window::submit_ao_cuts(std::vector<AmbientOcclusionCut2D>& cuts)
{
	std::lock_guard lock{ m_lightingMutex };
	m_queuedAoCuts.swap(cuts);
	cuts.clear();
}

void ax::Window::render_gui(wgpu::RenderPassEncoder& pass, double delta)
{
	ImGui_ImplWGPU_NewFrame();
	ImGui_ImplGlfw_NewFrame();

	ImGui::NewFrame();
	{
		m_uiEventHandler.fire({ .delta = delta });

		// Render notifications
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f); 
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
		ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.10f, 0.10f, 0.10f, 1.00f));
		{
			ImGui::RenderNotifications();
		}
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor(1);
	}
	ImGui::EndFrame();

	ImGui::Render();

	ImGui_ImplWGPU_RenderDrawData(ImGui::GetDrawData(), pass.Get());
}
