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
		// Where the view's top left lands in the target, in pixels (an inset's corner; 0 for the main view).
		float offsetX;
		float offsetY;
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

			wgpu::SamplerDescriptor samplerDesc{};
			samplerDesc.label = "SceneShadows";
			samplerDesc.magFilter = wgpu::FilterMode::Linear;
			samplerDesc.minFilter = wgpu::FilterMode::Linear;
			samplerDesc.compare = wgpu::CompareFunction::LessEqual;
			m_shadowSampler = device.CreateSampler(&samplerDesc);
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
		}
		return m_frameLayout != nullptr && m_skyPipeline != nullptr && m_tonemapShader != nullptr
			&& create_view(m_main, shadow_resolution, "Scene");
	}

	void SceneRenderer::shutdown()
	{
		*this = {};
	}

	bool SceneRenderer::create_view(ViewTargets& view, std::uint32_t shadowResolution, const char* label)
	{
		view = {};
		wgpu::BufferDescriptor bufferDesc{};
		bufferDesc.label = label;
		bufferDesc.size = sizeof(FrameGpu);
		bufferDesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
		view.frameBuffer = gpu::create_buffer(m_device, bufferDesc, "Scene3D");
		bufferDesc.size = sizeof(TonemapGpu);
		view.tonemapBuffer = gpu::create_buffer(m_device, bufferDesc, "Scene3D");

		// The sun's shadow map: a depth layer per cascade, and a view of each to draw into.
		view.shadowResolution = shadowResolution;
		wgpu::TextureDescriptor shadowDesc{};
		shadowDesc.label = label;
		shadowDesc.size = { shadowResolution, shadowResolution, shadow_cascades };
		shadowDesc.format = shadow_format;
		shadowDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
		view.shadowMap = gpu::create_texture(m_device, shadowDesc, "Scene3D");
		wgpu::TextureViewDescriptor arrayView{};
		arrayView.dimension = wgpu::TextureViewDimension::e2DArray;
		view.shadowView = view.shadowMap.CreateView(&arrayView);
		for (std::uint32_t layer{}; layer < shadow_cascades; ++layer)
		{
			wgpu::TextureViewDescriptor layerView{};
			layerView.dimension = wgpu::TextureViewDimension::e2D;
			layerView.baseArrayLayer = layer;
			layerView.arrayLayerCount = 1;
			view.shadowLayers.push_back(view.shadowMap.CreateView(&layerView));
		}

		std::array<wgpu::BindGroupEntry, 3> entries{};
		entries[0].binding = 0;
		entries[0].buffer = view.frameBuffer;
		entries[0].size = sizeof(FrameGpu);
		entries[1].binding = 1;
		entries[1].textureView = view.shadowView;
		entries[2].binding = 2;
		entries[2].sampler = m_shadowSampler;
		wgpu::BindGroupDescriptor groupDesc{};
		groupDesc.layout = m_frameLayout;
		groupDesc.entryCount = entries.size();
		groupDesc.entries = entries.data();
		view.frameGroup = m_device.CreateBindGroup(&groupDesc);
		groupDesc.layout = m_shadowFrameLayout;
		groupDesc.entryCount = 1;
		view.shadowFrameGroup = m_device.CreateBindGroup(&groupDesc);
		return view.frameGroup != nullptr && view.shadowFrameGroup != nullptr;
	}

	SceneInsetId SceneRenderer::add_inset()
	{
		InsetSlot slot{ .id = m_nextInset++, .settings = {}, .targets = {} };
		if (ready()) create_view(slot.targets, inset_shadow_resolution, "SceneInset");
		m_insets.push_back(std::move(slot));
		return m_insets.back().id;
	}

	void SceneRenderer::remove_inset(SceneInsetId id)
	{
		const auto found{ std::find_if(m_insets.begin(), m_insets.end(), [id](const InsetSlot& slot) { return slot.id == id; }) };
		if (found == m_insets.end()) return;
		m_insets.erase(found);
		for (auto* layer : m_layers) layer->forget_view(id);
	}

	SceneInset* SceneRenderer::inset(SceneInsetId id) noexcept
	{
		for (auto& slot : m_insets)
			if (slot.id == id) return &slot.settings;
		return nullptr;
	}

	std::array<glm::mat4, SceneRenderer::shadow_cascades> SceneRenderer::cascade_matrices(const Camera3D& camera, float aspect,
		const glm::vec3& sun, std::uint32_t resolution, glm::vec4& splits, glm::vec4& texels) const
	{
		// Each cascade covers a slice of the view out to its split; a sphere round the slice is fitted with an
		// orthographic box looking along the sun. The box is moved in whole texels in world terms, so shadows hold still
		// as the camera moves.
		const float far{ m_environment.shadowDistance };
		const float edges[shadow_cascades + 1]{ camera.nearPlane, far * 0.08f, far * 0.3f, far };
		splits = { edges[1], edges[2], edges[3], 0.0f };
		const float tanY{ std::tan(camera.verticalFov * 0.5f) }, tanX{ tanY * aspect };
		const auto forward{ camera.forward() };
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
			const float texel{ 2.0f * radius / static_cast<float>(resolution) };
			// Snap the centre to texels in world space, in the light's axes.
			const auto worldCentre{ camera.position + glm::dvec3{ centreRelative } };
			const auto snap{ [texel](double v) { return std::floor(v / texel) * texel; } };
			const glm::dvec3 lr{ lightRight }, lu{ lightUp }, ld{ -sun };
			const auto snapped{ lr * snap(glm::dot(worldCentre, lr)) + lu * snap(glm::dot(worldCentre, lu)) + ld * glm::dot(worldCentre, ld) };
			const glm::vec3 centre{ snapped - camera.position };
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

	bool SceneRenderer::resize_view(ViewTargets& view, std::uint32_t width, std::uint32_t height)
	{
		if (width == view.width && height == view.height && view.hdr != nullptr)
			return true;
		if (width == 0 || height == 0 || view.frameBuffer == nullptr)
			return false;
		view.width = width;
		view.height = height;

		wgpu::TextureDescriptor colourDesc{};
		colourDesc.label = "SceneHdr";
		colourDesc.size = { width, height };
		colourDesc.format = hdr_format;
		colourDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
		view.hdr = gpu::create_texture(m_device, colourDesc, "Scene3D");
		view.hdrView = view.hdr.CreateView();

		wgpu::TextureDescriptor depthDesc{};
		depthDesc.label = "SceneDepth";
		depthDesc.size = { width, height };
		depthDesc.format = depth_format;
		depthDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
		view.depth = gpu::create_texture(m_device, depthDesc, "Scene3D");
		view.depthView = view.depth.CreateView();
		{
			wgpu::BindGroupEntry entry{};
			entry.binding = 0;
			entry.textureView = view.depthView;
			wgpu::BindGroupDescriptor groupDesc{};
			groupDesc.layout = m_volumeLayout;
			groupDesc.entryCount = 1;
			groupDesc.entries = &entry;
			view.volumeGroup = m_device.CreateBindGroup(&groupDesc);
		}

		std::array<wgpu::BindGroupEntry, 2> entries{};
		entries[0].binding = 0;
		entries[0].textureView = view.hdrView;
		entries[1].binding = 1;
		entries[1].buffer = view.tonemapBuffer;
		entries[1].size = sizeof(TonemapGpu);
		wgpu::BindGroupDescriptor groupDesc{};
		groupDesc.layout = m_tonemapLayout;
		groupDesc.entryCount = entries.size();
		groupDesc.entries = entries.data();
		view.tonemapGroup = m_device.CreateBindGroup(&groupDesc);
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
		if (!ready() || !resize_view(m_main, width, height))
			return;
		render_view(encoder, m_main, 0, m_camera, true, time, sceneTiming);
		tonemap_view(encoder, m_main, target, targetFormat, targetSamples, width, height, true, 0, 0, tonemapTiming);

		// Insets over it, in the order they were added.
		for (auto& slot : m_insets)
		{
			const auto& inset{ slot.settings };
			if (!inset.visible || inset.width == 0 || inset.height == 0) continue;
			// Wholly off the frame: nothing to draw.
			if (inset.x >= static_cast<std::int64_t>(width) || inset.y >= static_cast<std::int64_t>(height)
				|| inset.x + static_cast<std::int64_t>(inset.width) <= 0 || inset.y + static_cast<std::int64_t>(inset.height) <= 0)
				continue;
			if (slot.targets.frameBuffer == nullptr && !create_view(slot.targets, inset_shadow_resolution, "SceneInset")) continue;
			if (!resize_view(slot.targets, inset.width, inset.height)) continue;
			ZoneScopedN("SceneRenderer::inset");
			render_view(encoder, slot.targets, slot.id, inset.camera, inset.shadows, time, nullptr);
			tonemap_view(encoder, slot.targets, target, targetFormat, targetSamples, width, height, false, inset.x, inset.y, nullptr);
		}
		for (auto* layer : m_layers)
			layer->end_frame();
	}

	void SceneRenderer::render_view(wgpu::CommandEncoder& encoder, ViewTargets& view, std::uint32_t viewIndex, const Camera3D& camera,
		bool shadowsWanted, double time, const wgpu::PassTimestampWrites* sceneTiming)
	{
		const auto width{ view.width }, height{ view.height };
		const float aspect{ static_cast<float>(width) / static_cast<float>(height) };
		const auto viewProjection{ camera.view_projection(aspect) };
		const auto& env{ m_environment };
		const auto sun{ glm::normalize(env.sunDirection) };
		// No sun shadows with the sun below the horizon (or turned off).
		const bool shadows{ shadowsWanted && env.shadowDistance > 0.0f && env.shadowStrength > 0.0f && sun.y > 0.02f };
		glm::vec4 splits{}, texels{};
		const auto cascades{ cascade_matrices(camera, aspect, sun, view.shadowResolution, splits, texels) };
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
			.fog = { env.fogDensity, env.fogHeightFalloff, static_cast<float>(env.fogHeight - camera.position.y), env.lightShafts },
			.screen = { static_cast<float>(width), static_cast<float>(height), 1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height) },
			.time = { static_cast<float>(std::fmod(time, 3600.0)), 0.0f, 0.0f, 0.0f },
			.shadowMatrices = {},
			.shadowSplits = splits,
			.shadowTexels = texels,
		};
		for (std::uint32_t index{}; index < shadow_cascades; ++index) frameData.shadowMatrices[index] = cascades[index];
		m_queue.WriteBuffer(view.frameBuffer, 0, &frameData, sizeof(frameData));

		const SceneFrame frame{ .view = viewIndex, .camera = camera, .viewProjection = viewProjection, .width = width, .height = height,
			.frameGroup = view.frameGroup, .shadowFrameGroup = view.shadowFrameGroup, .time = time };
		for (auto* layer : m_layers)
			layer->prepare(encoder, frame);

		// The sun's shadow map, a cascade at a time (cleared even without shadows, so sampling finds it lit).
		for (std::uint32_t index{}; index < shadow_cascades; ++index)
		{
			ZoneScopedN("SceneRenderer::shadow-pass");
			wgpu::RenderPassDepthStencilAttachment depth{};
			depth.view = view.shadowLayers[index];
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
			colour.view = view.hdrView;
			colour.depthSlice = wgpu::kDepthSliceUndefined;
			colour.loadOp = wgpu::LoadOp::Clear;
			colour.storeOp = wgpu::StoreOp::Store;
			colour.clearValue = { 0.0, 0.0, 0.0, 1.0 };
			wgpu::RenderPassDepthStencilAttachment depth{};
			depth.view = view.depthView;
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
			pass.SetBindGroup(0, view.frameGroup);
			pass.Draw(3);
			for (auto* layer : m_layers)
				layer->draw_translucent(pass, frame);
			pass.End();
		}

		if (shadows && env.lightShafts > 0.0f)
		{
			ZoneScopedN("SceneRenderer::light-shafts");
			wgpu::RenderPassColorAttachment colour{};
			colour.view = view.hdrView;
			colour.depthSlice = wgpu::kDepthSliceUndefined;
			colour.loadOp = wgpu::LoadOp::Load;
			colour.storeOp = wgpu::StoreOp::Store;
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneLightShafts";
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &colour;
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			pass.SetPipeline(m_volumePipeline);
			pass.SetBindGroup(0, view.frameGroup);
			pass.SetBindGroup(1, view.volumeGroup);
			pass.Draw(3);
			pass.End();
		}
	}

	void SceneRenderer::tonemap_view(wgpu::CommandEncoder& encoder, ViewTargets& view, const wgpu::TextureView& target,
		wgpu::TextureFormat targetFormat, std::uint32_t targetSamples, std::uint32_t targetWidth, std::uint32_t targetHeight, bool whole,
		std::int32_t x, std::int32_t y, const wgpu::PassTimestampWrites* timing)
	{
		ZoneScopedN("SceneRenderer::tonemap-pass");
		const auto& env{ m_environment };
		const TonemapGpu tonemapData{
			.op = static_cast<std::uint32_t>(env.tonemap.op),
			.encodeSrgb = is_srgb(targetFormat) ? 0u : 1u,
			.exposure = std::exp2(env.tonemap.exposure),
			.white = std::max(env.tonemap.white, 0.01f),
			.contrast = env.tonemap.contrast,
			.saturation = env.tonemap.saturation,
			.offsetX = static_cast<float>(x),
			.offsetY = static_cast<float>(y),
		};
		m_queue.WriteBuffer(view.tonemapBuffer, 0, &tonemapData, sizeof(tonemapData));

		wgpu::RenderPassColorAttachment colour{};
		colour.view = target;
		colour.depthSlice = wgpu::kDepthSliceUndefined;
		colour.loadOp = whole ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load;
		colour.storeOp = wgpu::StoreOp::Store;
		colour.clearValue = { 0.0, 0.0, 0.0, 1.0 };
		wgpu::RenderPassDescriptor passDesc{};
		passDesc.label = whole ? "SceneTonemap" : "SceneInsetTonemap";
		passDesc.colorAttachmentCount = 1;
		passDesc.colorAttachments = &colour;
		passDesc.timestampWrites = timing;
		auto pass{ encoder.BeginRenderPass(&passDesc) };
		pass.SetPipeline(tonemap_pipeline(targetFormat, targetSamples));
		pass.SetBindGroup(0, view.tonemapGroup);
		if (!whole)
		{
			// A full-target triangle cut to the inset's rectangle (within the target); the shader reads the inset's own
			// pixels by taking off its corner.
			const auto left{ std::clamp<std::int64_t>(x, 0, targetWidth) }, top{ std::clamp<std::int64_t>(y, 0, targetHeight) };
			const auto right{ std::clamp<std::int64_t>(static_cast<std::int64_t>(x) + view.width, 0, targetWidth) };
			const auto bottom{ std::clamp<std::int64_t>(static_cast<std::int64_t>(y) + view.height, 0, targetHeight) };
			pass.SetScissorRect(static_cast<std::uint32_t>(left), static_cast<std::uint32_t>(top), static_cast<std::uint32_t>(right - left),
				static_cast<std::uint32_t>(bottom - top));
		}
		pass.Draw(3);
		pass.End();
	}
}
