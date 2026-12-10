#include "axeng/core/render3d/scene_renderer.h"

#include "axeng/core/window.h"

#include <spdlog/spdlog.h>
#include <tracy/Tracy.hpp>

#include <algorithm>
#include <array>
#include <cmath>

namespace
{
	constexpr unsigned char s_common_shader[] = {
#embed "scene_common.wgsl"
	};
	constexpr unsigned char s_sky_shader[] = {
#embed "scene_sky.wgsl"
	};
	constexpr unsigned char s_tonemap_shader[] = {
#embed "scene_tonemap.wgsl"
	};

	// struct Frame in scene_common.wgsl.
	struct FrameGpu
	{
		glm::mat4 viewProjection;
		glm::mat4 inverseViewProjection;
		glm::vec4 sunDirection;
		glm::vec4 sunColour;
		glm::vec4 skyZenith;
		glm::vec4 skyHorizon;
		glm::vec4 groundColour;
		glm::vec4 ambient;
		glm::vec4 fog;
		glm::vec4 screen;
		glm::vec4 time;
	};
	static_assert(sizeof(FrameGpu) == 2 * 64 + 9 * 16);

	// struct Tonemap in scene_tonemap.wgsl.
	struct TonemapGpu
	{
		std::uint32_t op;
		std::uint32_t encodeSrgb;
		float exposure;
		float white;
		float contrast;
		float saturation;
		float pad0;
		float pad1;
	};
	static_assert(sizeof(TonemapGpu) == 32);

	wgpu::ShaderModule create_shader(const wgpu::Device& device, std::string_view source, const char* label)
	{
		wgpu::ShaderSourceWGSL wgsl{};
		wgsl.code = { source.data(), source.size() };
		wgpu::ShaderModuleDescriptor desc{};
		desc.nextInChain = &wgsl;
		desc.label = label;
		return device.CreateShaderModule(&desc);
	}

	bool is_srgb(wgpu::TextureFormat format)
	{
		return format == wgpu::TextureFormat::BGRA8UnormSrgb || format == wgpu::TextureFormat::RGBA8UnormSrgb;
	}
}

namespace ax
{
	const char* tonemap_operator_name(TonemapOperator op) noexcept
	{
		switch (op)
		{
		case TonemapOperator::AcesFitted: return "ACES (fitted)";
		case TonemapOperator::AgX: return "AgX";
		case TonemapOperator::Reinhard: return "Reinhard (extended)";
		case TonemapOperator::Uncharted2: return "Uncharted 2 (Hable)";
		case TonemapOperator::Neutral: return "PBR Neutral";
		case TonemapOperator::Clamp: return "Clamp (none)";
		}
		return "";
	}

	std::string_view SceneRenderer::common_shader_source() noexcept
	{
		return { reinterpret_cast<const char*>(s_common_shader), sizeof(s_common_shader) };
	}

	bool SceneRenderer::init(const wgpu::Device& device, const wgpu::Queue& queue)
	{
		m_device = device;
		m_queue = queue;

		{
			wgpu::BindGroupLayoutEntry entry{};
			entry.binding = 0;
			entry.visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment | wgpu::ShaderStage::Compute;
			entry.buffer.type = wgpu::BufferBindingType::Uniform;
			entry.buffer.minBindingSize = sizeof(FrameGpu);
			wgpu::BindGroupLayoutDescriptor desc{};
			desc.label = "SceneFrame";
			desc.entryCount = 1;
			desc.entries = &entry;
			m_frameLayout = device.CreateBindGroupLayout(&desc);

			wgpu::BufferDescriptor bufferDesc{};
			bufferDesc.label = "SceneFrame";
			bufferDesc.size = sizeof(FrameGpu);
			bufferDesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
			m_frameBuffer = gpu::create_buffer(device, bufferDesc, "Scene3D");

			wgpu::BindGroupEntry groupEntry{};
			groupEntry.binding = 0;
			groupEntry.buffer = m_frameBuffer;
			groupEntry.size = sizeof(FrameGpu);
			wgpu::BindGroupDescriptor groupDesc{};
			groupDesc.layout = m_frameLayout;
			groupDesc.entryCount = 1;
			groupDesc.entries = &groupEntry;
			m_frameGroup = device.CreateBindGroup(&groupDesc);
		}

		{
			std::string source{ common_shader_source() };
			source.append(reinterpret_cast<const char*>(s_sky_shader), sizeof(s_sky_shader));
			const auto shader{ create_shader(device, source, "SceneSky") };
			wgpu::PipelineLayoutDescriptor layoutDesc{};
			layoutDesc.bindGroupLayoutCount = 1;
			layoutDesc.bindGroupLayouts = &m_frameLayout;
			const auto layout{ device.CreatePipelineLayout(&layoutDesc) };

			wgpu::ColorTargetState target{};
			target.format = hdr_format;
			wgpu::FragmentState fragment{};
			fragment.module = shader;
			fragment.entryPoint = "fs_sky";
			fragment.targetCount = 1;
			fragment.targets = &target;
			wgpu::DepthStencilState depth{};
			depth.format = depth_format;
			depth.depthWriteEnabled = wgpu::OptionalBool::False;
			depth.depthCompare = wgpu::CompareFunction::GreaterEqual;
			wgpu::RenderPipelineDescriptor desc{};
			desc.label = "SceneSky";
			desc.layout = layout;
			desc.vertex.module = shader;
			desc.vertex.entryPoint = "vs_sky";
			desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
			desc.depthStencil = &depth;
			desc.multisample.count = 1;
			desc.fragment = &fragment;
			m_skyPipeline = device.CreateRenderPipeline(&desc);
		}

		{
			std::array<wgpu::BindGroupLayoutEntry, 2> entries{};
			entries[0].binding = 0;
			entries[0].visibility = wgpu::ShaderStage::Fragment;
			entries[0].texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;
			entries[0].texture.viewDimension = wgpu::TextureViewDimension::e2D;
			entries[1].binding = 1;
			entries[1].visibility = wgpu::ShaderStage::Fragment;
			entries[1].buffer.type = wgpu::BufferBindingType::Uniform;
			entries[1].buffer.minBindingSize = sizeof(TonemapGpu);
			wgpu::BindGroupLayoutDescriptor desc{};
			desc.label = "SceneTonemap";
			desc.entryCount = entries.size();
			desc.entries = entries.data();
			m_tonemapLayout = device.CreateBindGroupLayout(&desc);
			wgpu::PipelineLayoutDescriptor layoutDesc{};
			layoutDesc.bindGroupLayoutCount = 1;
			layoutDesc.bindGroupLayouts = &m_tonemapLayout;
			m_tonemapPipelineLayout = device.CreatePipelineLayout(&layoutDesc);
			m_tonemapShader = create_shader(device,
				{ reinterpret_cast<const char*>(s_tonemap_shader), sizeof(s_tonemap_shader) }, "SceneTonemap");

			wgpu::BufferDescriptor bufferDesc{};
			bufferDesc.label = "SceneTonemap";
			bufferDesc.size = sizeof(TonemapGpu);
			bufferDesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
			m_tonemapBuffer = gpu::create_buffer(device, bufferDesc, "Scene3D");
		}
		return m_frameLayout != nullptr && m_skyPipeline != nullptr && m_tonemapShader != nullptr;
	}

	void SceneRenderer::shutdown()
	{
		*this = {};
	}

	void SceneRenderer::add_layer(SceneLayer* layer)
	{
		if (std::find(m_layers.begin(), m_layers.end(), layer) == m_layers.end())
			m_layers.push_back(layer);
	}

	void SceneRenderer::remove_layer(SceneLayer* layer)
	{
		std::erase(m_layers, layer);
	}

	bool SceneRenderer::resize(std::uint32_t width, std::uint32_t height)
	{
		if (width == m_width && height == m_height && m_hdr != nullptr)
			return true;
		if (width == 0 || height == 0)
			return false;
		m_width = width;
		m_height = height;

		wgpu::TextureDescriptor colourDesc{};
		colourDesc.label = "SceneHdr";
		colourDesc.size = { width, height };
		colourDesc.format = hdr_format;
		colourDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
		m_hdr = gpu::create_texture(m_device, colourDesc, "Scene3D");
		m_hdrView = m_hdr.CreateView();

		wgpu::TextureDescriptor depthDesc{};
		depthDesc.label = "SceneDepth";
		depthDesc.size = { width, height };
		depthDesc.format = depth_format;
		depthDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
		m_depth = gpu::create_texture(m_device, depthDesc, "Scene3D");
		m_depthView = m_depth.CreateView();

		std::array<wgpu::BindGroupEntry, 2> entries{};
		entries[0].binding = 0;
		entries[0].textureView = m_hdrView;
		entries[1].binding = 1;
		entries[1].buffer = m_tonemapBuffer;
		entries[1].size = sizeof(TonemapGpu);
		wgpu::BindGroupDescriptor groupDesc{};
		groupDesc.layout = m_tonemapLayout;
		groupDesc.entryCount = entries.size();
		groupDesc.entries = entries.data();
		m_tonemapGroup = m_device.CreateBindGroup(&groupDesc);
		return true;
	}

	const wgpu::RenderPipeline& SceneRenderer::tonemap_pipeline(wgpu::TextureFormat format, std::uint32_t samples)
	{
		for (const auto& existing : m_tonemapPipelines)
			if (existing.format == format && existing.samples == samples)
				return existing.pipeline;
		wgpu::ColorTargetState target{};
		target.format = format;
		wgpu::FragmentState fragment{};
		fragment.module = m_tonemapShader;
		fragment.entryPoint = "fs_tonemap";
		fragment.targetCount = 1;
		fragment.targets = &target;
		wgpu::RenderPipelineDescriptor desc{};
		desc.label = "SceneTonemap";
		desc.layout = m_tonemapPipelineLayout;
		desc.vertex.module = m_tonemapShader;
		desc.vertex.entryPoint = "vs_tonemap";
		desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
		desc.multisample.count = samples;
		desc.fragment = &fragment;
		m_tonemapPipelines.push_back({ format, samples, m_device.CreateRenderPipeline(&desc) });
		return m_tonemapPipelines.back().pipeline;
	}

	void SceneRenderer::encode(const WindowSceneUnderlayEvent& event, double time)
	{
		encode(event.encoder, event.target, event.format, event.sampleCount, event.width, event.height, time,
			event.window.frame_pass_timing("GPU ms: scene 3D"), event.window.frame_pass_timing("GPU ms: tonemap"));
	}

	void SceneRenderer::encode(wgpu::CommandEncoder& encoder, const wgpu::TextureView& target, wgpu::TextureFormat targetFormat,
		std::uint32_t targetSamples, std::uint32_t width, std::uint32_t height, double time,
		const wgpu::PassTimestampWrites* sceneTiming, const wgpu::PassTimestampWrites* tonemapTiming)
	{
		ZoneScopedN("SceneRenderer::encode");
		if (!ready() || !resize(width, height))
			return;

		const float aspect{ static_cast<float>(width) / static_cast<float>(height) };
		const auto viewProjection{ m_camera.view_projection(aspect) };
		const auto& env{ m_environment };
		const auto sun{ glm::normalize(env.sunDirection) };
		const FrameGpu frameData{
			.viewProjection = viewProjection,
			.inverseViewProjection = glm::inverse(viewProjection),
			.sunDirection = { sun, env.sunDiscSize },
			.sunColour = { env.sunColour, 0.0f },
			.skyZenith = { env.skyZenith, 0.0f },
			.skyHorizon = { env.skyHorizon, 0.0f },
			.groundColour = { env.groundColour, 0.0f },
			.ambient = { env.ambient, 0.0f },
			.fog = { env.fogDensity, env.fogHeightFalloff, static_cast<float>(env.fogHeight - m_camera.position.y), 0.0f },
			.screen = { static_cast<float>(width), static_cast<float>(height), 1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height) },
			.time = { static_cast<float>(std::fmod(time, 3600.0)), 0.0f, 0.0f, 0.0f },
		};
		m_queue.WriteBuffer(m_frameBuffer, 0, &frameData, sizeof(frameData));

		const TonemapGpu tonemapData{
			.op = static_cast<std::uint32_t>(env.tonemap.op),
			.encodeSrgb = is_srgb(targetFormat) ? 0u : 1u,
			.exposure = std::exp2(env.tonemap.exposure),
			.white = std::max(env.tonemap.white, 0.01f),
			.contrast = env.tonemap.contrast,
			.saturation = env.tonemap.saturation,
			.pad0 = 0.0f,
			.pad1 = 0.0f,
		};
		m_queue.WriteBuffer(m_tonemapBuffer, 0, &tonemapData, sizeof(tonemapData));

		const SceneFrame frame{ .camera = m_camera, .viewProjection = viewProjection, .width = width, .height = height,
			.frameGroup = m_frameGroup, .time = time };
		for (auto* layer : m_layers)
			layer->prepare(encoder, frame);

		{
			ZoneScopedN("SceneRenderer::scene-pass");
			wgpu::RenderPassColorAttachment colour{};
			colour.view = m_hdrView;
			colour.depthSlice = wgpu::kDepthSliceUndefined;
			colour.loadOp = wgpu::LoadOp::Clear;
			colour.storeOp = wgpu::StoreOp::Store;
			colour.clearValue = { 0.0, 0.0, 0.0, 1.0 };
			wgpu::RenderPassDepthStencilAttachment depth{};
			depth.view = m_depthView;
			depth.depthLoadOp = wgpu::LoadOp::Clear;
			depth.depthStoreOp = wgpu::StoreOp::Store;
			depth.depthClearValue = 0.0f;
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "Scene3D";
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &colour;
			passDesc.depthStencilAttachment = &depth;
			passDesc.timestampWrites = sceneTiming;
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			for (auto* layer : m_layers)
				layer->draw_opaque(pass, frame);
			pass.SetPipeline(m_skyPipeline);
			pass.SetBindGroup(0, m_frameGroup);
			pass.Draw(3);
			for (auto* layer : m_layers)
				layer->draw_translucent(pass, frame);
			pass.End();
		}

		{
			ZoneScopedN("SceneRenderer::tonemap-pass");
			wgpu::RenderPassColorAttachment colour{};
			colour.view = target;
			colour.depthSlice = wgpu::kDepthSliceUndefined;
			colour.loadOp = wgpu::LoadOp::Clear;
			colour.storeOp = wgpu::StoreOp::Store;
			colour.clearValue = { 0.0, 0.0, 0.0, 1.0 };
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneTonemap";
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &colour;
			passDesc.timestampWrites = tonemapTiming;
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			pass.SetPipeline(tonemap_pipeline(targetFormat, targetSamples));
			pass.SetBindGroup(0, m_tonemapGroup);
			pass.Draw(3);
			pass.End();
		}
	}
}
