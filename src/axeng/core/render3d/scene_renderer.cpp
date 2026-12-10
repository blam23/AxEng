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
	constexpr unsigned char s_volume_shader[] = {
#embed "scene_volumetric.wgsl"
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
		glm::mat4 shadowMatrices[3];
		glm::vec4 shadowSplits;
		glm::vec4 shadowTexels;
	};
	static_assert(sizeof(FrameGpu) == 5 * 64 + 11 * 16);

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
			std::array<wgpu::BindGroupLayoutEntry, 3> entries{};
			entries[0].binding = 0;
			entries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment | wgpu::ShaderStage::Compute;
			entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
			entries[0].buffer.minBindingSize = sizeof(FrameGpu);
			entries[1].binding = 1;
			entries[1].visibility = wgpu::ShaderStage::Fragment;
			entries[1].texture.sampleType = wgpu::TextureSampleType::Depth;
			entries[1].texture.viewDimension = wgpu::TextureViewDimension::e2DArray;
			entries[2].binding = 2;
			entries[2].visibility = wgpu::ShaderStage::Fragment;
			entries[2].sampler.type = wgpu::SamplerBindingType::Comparison;
			wgpu::BindGroupLayoutDescriptor desc{};
			desc.label = "SceneFrame";
			desc.entryCount = entries.size();
			desc.entries = entries.data();
			m_frameLayout = device.CreateBindGroupLayout(&desc);
			desc.label = "SceneShadowFrame";
			desc.entryCount = 1;
			m_shadowFrameLayout = device.CreateBindGroupLayout(&desc);

			wgpu::BufferDescriptor bufferDesc{};
			bufferDesc.label = "SceneFrame";
			bufferDesc.size = sizeof(FrameGpu);
			bufferDesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
			m_frameBuffer = gpu::create_buffer(device, bufferDesc, "Scene3D");

			wgpu::TextureDescriptor shadowDesc{};
			shadowDesc.label = "SceneShadows";
			shadowDesc.size = { shadow_resolution, shadow_resolution, shadow_cascades };
			shadowDesc.format = shadow_format;
			shadowDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
			m_shadowMap = gpu::create_texture(device, shadowDesc, "Scene3D");
			wgpu::TextureViewDescriptor arrayView{};
			arrayView.dimension = wgpu::TextureViewDimension::e2DArray;
			m_shadowView = m_shadowMap.CreateView(&arrayView);
			for (std::uint32_t layer{}; layer < shadow_cascades; ++layer)
			{
				wgpu::TextureViewDescriptor layerView{};
				layerView.dimension = wgpu::TextureViewDimension::e2D;
				layerView.baseArrayLayer = layer;
				layerView.arrayLayerCount = 1;
				m_shadowLayers.push_back(m_shadowMap.CreateView(&layerView));
			}
			wgpu::SamplerDescriptor samplerDesc{};
			samplerDesc.label = "SceneShadows";
			samplerDesc.magFilter = wgpu::FilterMode::Linear;
			samplerDesc.minFilter = wgpu::FilterMode::Linear;
			samplerDesc.compare = wgpu::CompareFunction::LessEqual;
			m_shadowSampler = device.CreateSampler(&samplerDesc);
			build_frame_group();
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
			wgpu::BindGroupLayoutEntry entry{};
			entry.binding = 0;
			entry.visibility = wgpu::ShaderStage::Fragment;
			entry.texture.sampleType = wgpu::TextureSampleType::Depth;
			entry.texture.viewDimension = wgpu::TextureViewDimension::e2D;
			wgpu::BindGroupLayoutDescriptor layoutDesc{};
			layoutDesc.label = "SceneVolume";
			layoutDesc.entryCount = 1;
			layoutDesc.entries = &entry;
			m_volumeLayout = device.CreateBindGroupLayout(&layoutDesc);
			const std::array<wgpu::BindGroupLayout, 2> layouts{ m_frameLayout, m_volumeLayout };
			wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{};
			pipelineLayoutDesc.bindGroupLayoutCount = layouts.size();
			pipelineLayoutDesc.bindGroupLayouts = layouts.data();
			std::string source{ common_shader_source() };
			source.append(reinterpret_cast<const char*>(s_volume_shader), sizeof(s_volume_shader));
			const auto shader{ create_shader(device, source, "SceneVolume") };
			wgpu::BlendState additive{};
			additive.color = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::One, .dstFactor = wgpu::BlendFactor::One };
			additive.alpha = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero, .dstFactor = wgpu::BlendFactor::One };
			wgpu::ColorTargetState target{};
			target.format = hdr_format;
			target.blend = &additive;
			wgpu::FragmentState fragment{};
			fragment.module = shader;
			fragment.entryPoint = "fs_volume";
			fragment.targetCount = 1;
			fragment.targets = &target;
			wgpu::RenderPipelineDescriptor desc{};
			desc.label = "SceneVolume";
			desc.layout = device.CreatePipelineLayout(&pipelineLayoutDesc);
			desc.vertex.module = shader;
			desc.vertex.entryPoint = "vs_volume";
			desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
			desc.multisample.count = 1;
			desc.fragment = &fragment;
			m_volumePipeline = device.CreateRenderPipeline(&desc);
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

	void SceneRenderer::build_frame_group()
	{
		std::array<wgpu::BindGroupEntry, 3> entries{};
		entries[0].binding = 0;
		entries[0].buffer = m_frameBuffer;
		entries[0].size = sizeof(FrameGpu);
		entries[1].binding = 1;
		entries[1].textureView = m_shadowView;
		entries[2].binding = 2;
		entries[2].sampler = m_shadowSampler;
		wgpu::BindGroupDescriptor groupDesc{};
		groupDesc.layout = m_frameLayout;
		groupDesc.entryCount = entries.size();
		groupDesc.entries = entries.data();
		m_frameGroup = m_device.CreateBindGroup(&groupDesc);
		groupDesc.layout = m_shadowFrameLayout;
		groupDesc.entryCount = 1;
		m_shadowFrameGroup = m_device.CreateBindGroup(&groupDesc);
	}

	std::array<glm::mat4, SceneRenderer::shadow_cascades> SceneRenderer::cascade_matrices(float aspect, const glm::vec3& sun,
		glm::vec4& splits, glm::vec4& texels) const
	{
		// Each cascade covers a slice of the view out to its split; a sphere round the slice is fitted with an
		// orthographic box looking along the sun. The box is moved in whole texels in world terms, so shadows hold still
		// as the camera moves.
		const float far{ m_environment.shadowDistance };
		const float edges[shadow_cascades + 1]{ m_camera.nearPlane, far * 0.08f, far * 0.3f, far };
		splits = { edges[1], edges[2], edges[3], 0.0f };
		const float tanY{ std::tan(m_camera.verticalFov * 0.5f) }, tanX{ tanY * aspect };
		const auto forward{ m_camera.forward() };
		const auto up{ std::abs(sun.y) > 0.99f ? glm::vec3{ 0.0f, 0.0f, 1.0f } : glm::vec3{ 0.0f, 1.0f, 0.0f } };
		const auto lightRight{ glm::normalize(glm::cross(up, -sun)) };
		const auto lightUp{ glm::cross(-sun, lightRight) };
		std::array<glm::mat4, shadow_cascades> out{};
		for (std::uint32_t index{}; index < shadow_cascades; ++index)
		{
			const float a{ edges[index] }, b{ edges[index + 1] };
			const float middle{ (a + b) * 0.5f };
			const auto centreRelative{ forward * middle };
			// The farthest corner of the slice from its centre bounds the sphere.
			const float radius{ glm::length(glm::vec3{ b * tanX, b * tanY, b - middle }) };
			const float texel{ 2.0f * radius / static_cast<float>(shadow_resolution) };
			// Snap the centre to texels in world space, in the light's axes.
			const auto worldCentre{ m_camera.position + glm::dvec3{ centreRelative } };
			const auto snap{ [texel](double v) { return std::floor(v / texel) * texel; } };
			const glm::dvec3 lr{ lightRight }, lu{ lightUp }, ld{ -sun };
			const auto snapped{ lr * snap(glm::dot(worldCentre, lr)) + lu * snap(glm::dot(worldCentre, lu)) + ld * glm::dot(worldCentre, ld) };
			const glm::vec3 centre{ snapped - m_camera.position };
			// Casters up to 300 blocks towards the sun from the slice still shadow it.
			const float depthReach{ radius + 300.0f };
			const auto view{ glm::lookAt(centre + sun * depthReach, centre, lightUp) };
			glm::mat4 projection{ 1.0f };
			projection[0][0] = 1.0f / radius;
			projection[1][1] = 1.0f / radius;
			projection[2][2] = -1.0f / (depthReach + radius);
			projection[3][2] = 0.0f;
			out[index] = projection * view;
			splits[static_cast<int>(index)] = b;
			texels[static_cast<int>(index)] = texel;
		}
		return out;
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
		{
			wgpu::BindGroupEntry entry{};
			entry.binding = 0;
			entry.textureView = m_depthView;
			wgpu::BindGroupDescriptor groupDesc{};
			groupDesc.layout = m_volumeLayout;
			groupDesc.entryCount = 1;
			groupDesc.entries = &entry;
			m_volumeGroup = m_device.CreateBindGroup(&groupDesc);
		}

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
		// No sun shadows with the sun below the horizon (or turned off).
		const bool shadows{ env.shadowDistance > 0.0f && env.shadowStrength > 0.0f && sun.y > 0.02f };
		glm::vec4 splits{}, texels{};
		const auto cascades{ cascade_matrices(aspect, sun, splits, texels) };
		splits.w = shadows ? env.shadowStrength : 0.0f;
		FrameGpu frameData{
			.viewProjection = viewProjection,
			.inverseViewProjection = glm::inverse(viewProjection),
			.sunDirection = { sun, env.sunDiscSize },
			.sunColour = { env.sunColour, 0.0f },
			.skyZenith = { env.skyZenith, 0.0f },
			.skyHorizon = { env.skyHorizon, 0.0f },
			.groundColour = { env.groundColour, 0.0f },
			.ambient = { env.ambient, 0.0f },
			.fog = { env.fogDensity, env.fogHeightFalloff, static_cast<float>(env.fogHeight - m_camera.position.y), env.lightShafts },
			.screen = { static_cast<float>(width), static_cast<float>(height), 1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height) },
			.time = { static_cast<float>(std::fmod(time, 3600.0)), 0.0f, 0.0f, 0.0f },
			.shadowMatrices = {},
			.shadowSplits = splits,
			.shadowTexels = texels,
		};
		for (std::uint32_t index{}; index < shadow_cascades; ++index) frameData.shadowMatrices[index] = cascades[index];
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
			.frameGroup = m_frameGroup, .shadowFrameGroup = m_shadowFrameGroup, .time = time };
		for (auto* layer : m_layers)
			layer->prepare(encoder, frame);

		// The sun's shadow map, a cascade at a time (cleared even without shadows, so sampling finds it lit).
		for (std::uint32_t index{}; index < shadow_cascades; ++index)
		{
			ZoneScopedN("SceneRenderer::shadow-pass");
			wgpu::RenderPassDepthStencilAttachment depth{};
			depth.view = m_shadowLayers[index];
			depth.depthLoadOp = wgpu::LoadOp::Clear;
			depth.depthStoreOp = wgpu::StoreOp::Store;
			depth.depthClearValue = 1.0f;
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneShadow";
			passDesc.depthStencilAttachment = &depth;
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			if (shadows)
				for (auto* layer : m_layers)
					layer->draw_shadow(pass, frame, { .viewProjection = cascades[index], .index = index });
			pass.End();
		}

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

		if (shadows && env.lightShafts > 0.0f)
		{
			ZoneScopedN("SceneRenderer::light-shafts");
			wgpu::RenderPassColorAttachment colour{};
			colour.view = m_hdrView;
			colour.depthSlice = wgpu::kDepthSliceUndefined;
			colour.loadOp = wgpu::LoadOp::Load;
			colour.storeOp = wgpu::StoreOp::Store;
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneLightShafts";
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &colour;
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			pass.SetPipeline(m_volumePipeline);
			pass.SetBindGroup(0, m_frameGroup);
			pass.SetBindGroup(1, m_volumeGroup);
			pass.Draw(3);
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
