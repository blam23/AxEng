#include "axeng/core/render3d/scene_renderer.h"

#include "axeng/core/window.h"

#include <glm/gtc/packing.hpp>
#include <spdlog/spdlog.h>
#include <tracy/Tracy.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <span>

namespace
{
	constexpr unsigned char s_common_shader[] = {
#embed "scene_common.wgsl"
	};
	constexpr unsigned char s_inputs_shader[] = {
#embed "scene_inputs.wgsl"
	};
	constexpr unsigned char s_sky_shader[] = {
#embed "scene_sky.wgsl"
	};
	constexpr unsigned char s_clouds_shader[] = {
#embed "scene_clouds.wgsl"
	};
	constexpr unsigned char s_cloud_noise_shader[] = {
#embed "scene_cloud_noise.wgsl"
	};
	constexpr unsigned char s_shaft_upsample_shader[] = {
#embed "scene_shaft_upsample.wgsl"
	};
	constexpr unsigned char s_cloud_upsample_shader[] = {
#embed "scene_cloud_upsample.wgsl"
	};
	constexpr unsigned char s_cloud_resolve_shader[] = {
#embed "scene_cloud_resolve.wgsl"
	};
	constexpr unsigned char s_cloud_shadow_shader[] = {
#embed "scene_cloud_shadow.wgsl"
	};
	constexpr unsigned char s_weather_shader[] = {
#embed "scene_weather.wgsl"
	};
	constexpr unsigned char s_volume_shader[] = {
#embed "scene_volumetric.wgsl"
	};
	constexpr unsigned char s_reflect_shader[] = {
#embed "scene_reflect.wgsl"
	};
	constexpr unsigned char s_ssao_shader[] = {
#embed "scene_ssao.wgsl"
	};
	constexpr unsigned char s_taa_shader[] = {
#embed "scene_taa.wgsl"
	};
	constexpr unsigned char s_bloom_shader[] = {
#embed "scene_bloom.wgsl"
	};
	constexpr unsigned char s_exposure_shader[] = {
#embed "scene_exposure.wgsl"
	};
	constexpr unsigned char s_tonemap_shader[] = {
#embed "scene_tonemap.wgsl"
	};
	constexpr unsigned char s_screen_effect_shader[] = {
#embed "scene_screen_effect.wgsl"
	};

	std::string_view text(const unsigned char* data, std::size_t size)
	{
		return { reinterpret_cast<const char*>(data), size };
	}

	// struct Frame in scene_common.wgsl.
	struct FrameGpu
	{
		glm::mat4 viewProjection;
		glm::mat4 inverseViewProjection;
		glm::mat4 unjitteredViewProjection;
		glm::mat4 previousViewProjection;
		glm::vec4 sunDirection;
		glm::vec4 sunColour;
		glm::vec4 skyZenith;
		glm::vec4 skyHorizon;
		glm::vec4 groundColour;
		glm::vec4 ambient;
		glm::vec4 fog;
		glm::vec4 screen;
		glm::vec4 time;
		glm::vec4 camera;
		glm::vec4 wrapped;
		glm::vec4 lighting;
		glm::vec4 jitter;
		glm::mat4 shadowMatrices[6];
		glm::vec4 shadowSplits;
		glm::vec4 shadowTexels;
		glm::vec4 wind;
		glm::vec4 cloudParams;
		glm::vec4 cloudStyle;
		glm::vec4 weather;
		glm::vec4 lightningPos;
		glm::vec4 lightningExtra;
		glm::vec4 starParams;
		glm::vec4 starAxis;
		glm::vec4 moonDirection;
		glm::vec4 moonColour;
		glm::vec4 moonLight;
		glm::vec4 twilight;
		glm::vec4 shadowTint;
		glm::vec4 indirectOffset;
		glm::ivec4 indirectOrigin;
		glm::vec4 cloudWeather;
		glm::vec4 precipitationCover;
		glm::vec4 precipitationSnow;
		glm::vec4 blockLightShape;
		glm::vec4 cloudShape;
		glm::vec4 cloudGrid;
	};
	static_assert(sizeof(FrameGpu) == 10 * 64 + 36 * 16);

	// struct PointLight in scene_common.wgsl.
	struct PointLightGpu
	{
		glm::vec4 position;
		glm::vec4 colour;
		glm::vec4 shadow;	// x: its shadow cube's index (-1 for none), y: how much it shadows voxel light, z: its shadow's near distance
	};
	static_assert(sizeof(PointLightGpu) == 48);

	// A point light's cube face looking along +X, -X, +Y, -Y, +Z, -Z from a camera-relative position, out to `far`: depth
	// 0 at `near`, 1 at `far` (right-handed, zero to one).
	glm::mat4 point_face_matrix(const glm::vec3& position, std::uint32_t face, float near, float far)
	{
		static constexpr std::array<glm::vec3, 6> forward{ glm::vec3{ 1, 0, 0 }, glm::vec3{ -1, 0, 0 }, glm::vec3{ 0, 1, 0 },
			glm::vec3{ 0, -1, 0 }, glm::vec3{ 0, 0, 1 }, glm::vec3{ 0, 0, -1 } };
		static constexpr std::array<glm::vec3, 6> up{ glm::vec3{ 0, -1, 0 }, glm::vec3{ 0, -1, 0 }, glm::vec3{ 0, 0, 1 },
			glm::vec3{ 0, 0, -1 }, glm::vec3{ 0, -1, 0 }, glm::vec3{ 0, -1, 0 } };
		const auto view{ glm::lookAt(position, position + forward[face], up[face]) };
		glm::mat4 projection{ 0.0f };
		projection[0][0] = 1.0f;
		projection[1][1] = 1.0f;
		projection[2][2] = far / (near - far);
		projection[2][3] = -1.0f;
		projection[3][2] = near * far / (near - far);
		return projection * view;
	}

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
		float width;
		float height;
		float bloom;
		float bloomLevels;
		// The size of the frame the view is drawn into (the view's own size unless it was drawn smaller).
		float outputWidth;
		float outputHeight;
		float pad0;
		float pad1;
	};
	static_assert(sizeof(TonemapGpu) == 64);

	// struct ScreenEffect in scene_screen_effect.wgsl.
	struct ScreenEffectGpu
	{
		float width;
		float height;
		float time;
		float strength;
		std::uint32_t encodeSrgb;
		std::uint32_t pad[3];
		glm::vec4 params[4];
	};
	static_assert(sizeof(ScreenEffectGpu) == 96);
	// A screen effect's time wraps after this many seconds, to keep a float's precision.
	constexpr double s_effect_time_period{ 3600.0 };

	// struct Taa in scene_taa.wgsl.
	struct TaaGpu
	{
		float width;
		float height;
		float history;
		float blend;
		float nearPlane;
		float uncovering;
		float unused[2];
	};
	static_assert(sizeof(TaaGpu) == 32);

	// struct ExposureSettings in scene_exposure.wgsl.
	struct ExposureSettingsGpu
	{
		float minLog;
		float logRange;
		float key;
		float minExposure;
		float maxExposure;
		float brighten;
		float darken;
		float delta;
		float enabled;
		float pad[3];
	};
	static_assert(sizeof(ExposureSettingsGpu) == 48);

	// The histogram's span of log2 luminance: from starlight to the sun's glare.
	constexpr float s_histogram_min_log{ -12.0f };
	constexpr float s_histogram_log_range{ 18.0f };
	// The smallest bloom level's shorter side, and the most levels.
	constexpr std::uint32_t s_bloom_smallest{ 8 };
	constexpr std::uint32_t s_bloom_levels{ 6 };
	// Rain streaks and snowflakes drawn round the camera at full precipitation (scene_weather.wgsl).
	constexpr std::uint32_t s_precipitation_particles{ 49152 };
	// 3D surface rain splashes (expanding ring + 4 parabolic droplets each) drawn at full rain.
	constexpr std::uint32_t s_rain_splashes{ 1536 };
	// The share of this frame blended into a still pixel's history.
	constexpr float s_taa_blend{ 0.05f };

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

	wgpu::BindGroupLayoutEntry texture_entry(std::uint32_t binding, wgpu::ShaderStage visibility,
		wgpu::TextureSampleType type = wgpu::TextureSampleType::Float)
	{
		wgpu::BindGroupLayoutEntry entry{};
		entry.binding = binding;
		entry.visibility = visibility;
		entry.texture.sampleType = type;
		entry.texture.viewDimension = wgpu::TextureViewDimension::e2D;
		return entry;
	}

	wgpu::BindGroupLayoutEntry sampler_entry(std::uint32_t binding, wgpu::ShaderStage visibility)
	{
		wgpu::BindGroupLayoutEntry entry{};
		entry.binding = binding;
		entry.visibility = visibility;
		entry.sampler.type = wgpu::SamplerBindingType::Filtering;
		return entry;
	}

	wgpu::BindGroupLayoutEntry buffer_entry(std::uint32_t binding, wgpu::ShaderStage visibility, wgpu::BufferBindingType type)
	{
		wgpu::BindGroupLayoutEntry entry{};
		entry.binding = binding;
		entry.visibility = visibility;
		entry.buffer.type = type;
		return entry;
	}

	wgpu::BindGroupLayout create_layout(const wgpu::Device& device, const char* label, std::span<const wgpu::BindGroupLayoutEntry> entries)
	{
		wgpu::BindGroupLayoutDescriptor desc{};
		desc.label = label;
		desc.entryCount = entries.size();
		desc.entries = entries.data();
		return device.CreateBindGroupLayout(&desc);
	}

	// A bind group entry for a texture view, sampler or whole buffer.
	wgpu::BindGroupEntry bind(std::uint32_t binding, const wgpu::TextureView& view)
	{
		wgpu::BindGroupEntry entry{};
		entry.binding = binding;
		entry.textureView = view;
		return entry;
	}

	wgpu::BindGroupEntry bind(std::uint32_t binding, const wgpu::Sampler& sampler)
	{
		wgpu::BindGroupEntry entry{};
		entry.binding = binding;
		entry.sampler = sampler;
		return entry;
	}

	wgpu::BindGroupEntry bind(std::uint32_t binding, const wgpu::Buffer& buffer, std::uint64_t size)
	{
		wgpu::BindGroupEntry entry{};
		entry.binding = binding;
		entry.buffer = buffer;
		entry.size = size;
		return entry;
	}

	wgpu::BindGroup create_group(const wgpu::Device& device, const wgpu::BindGroupLayout& layout, std::span<const wgpu::BindGroupEntry> entries)
	{
		wgpu::BindGroupDescriptor desc{};
		desc.layout = layout;
		desc.entryCount = entries.size();
		desc.entries = entries.data();
		return device.CreateBindGroup(&desc);
	}

	wgpu::PipelineLayout create_pipeline_layout(const wgpu::Device& device, std::span<const wgpu::BindGroupLayout> layouts)
	{
		wgpu::PipelineLayoutDescriptor desc{};
		desc.bindGroupLayoutCount = layouts.size();
		desc.bindGroupLayouts = layouts.data();
		return device.CreatePipelineLayout(&desc);
	}

	// A full-screen triangle pipeline into one colour target, optionally blended.
	wgpu::RenderPipeline create_fullscreen(const wgpu::Device& device, const char* label, const wgpu::ShaderModule& shader,
		const char* vertex, const char* fragmentEntry, const wgpu::PipelineLayout& layout, wgpu::TextureFormat format,
		const wgpu::BlendState* blend)
	{
		wgpu::ColorTargetState target{};
		target.format = format;
		target.blend = blend;
		wgpu::FragmentState fragment{};
		fragment.module = shader;
		fragment.entryPoint = fragmentEntry;
		fragment.targetCount = 1;
		fragment.targets = &target;
		wgpu::RenderPipelineDescriptor desc{};
		desc.label = label;
		desc.layout = layout;
		desc.vertex.module = shader;
		desc.vertex.entryPoint = vertex;
		desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
		desc.multisample.count = 1;
		desc.fragment = &fragment;
		return device.CreateRenderPipeline(&desc);
	}

	wgpu::BlendState additive_blend()
	{
		wgpu::BlendState blend{};
		blend.color = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::One, .dstFactor = wgpu::BlendFactor::One };
		blend.alpha = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero, .dstFactor = wgpu::BlendFactor::One };
		return blend;
	}

	wgpu::BlendState premultiplied_blend()
	{
		wgpu::BlendState blend{};
		blend.color = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::One, .dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha };
		blend.alpha = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero, .dstFactor = wgpu::BlendFactor::One };
		return blend;
	}

	double wrap_period(double value, double period)
	{
		return value - std::floor(value / period) * period;
	}

	// One colour attachment, cleared or loaded.
	wgpu::RenderPassColorAttachment attachment(const wgpu::TextureView& view, bool clear, wgpu::Color colour = { 0.0, 0.0, 0.0, 1.0 })
	{
		wgpu::RenderPassColorAttachment out{};
		out.view = view;
		out.depthSlice = wgpu::kDepthSliceUndefined;
		out.loadOp = clear ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load;
		out.storeOp = wgpu::StoreOp::Store;
		out.clearValue = colour;
		return out;
	}

	// The Halton sequence's value at index (from 1) in a base.
	float halton(std::uint32_t index, std::uint32_t base)
	{
		float result{ 0.0f }, fraction{ 1.0f };
		while (index > 0)
		{
			fraction /= static_cast<float>(base);
			result += fraction * static_cast<float>(index % base);
			index /= base;
		}
		return result;
	}

	ax::gpu::TrackedTexture create_target(const wgpu::Device& device, const char* label, std::uint32_t width, std::uint32_t height,
		wgpu::TextureFormat format, wgpu::TextureUsage usage)
	{
		wgpu::TextureDescriptor desc{};
		desc.label = label;
		desc.size = { width, height };
		desc.format = format;
		desc.usage = usage;
		return ax::gpu::create_texture(device, desc, "Scene3D");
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
		return text(s_common_shader, sizeof(s_common_shader));
	}

	std::string_view SceneRenderer::scene_inputs_shader_source() noexcept
	{
		return text(s_inputs_shader, sizeof(s_inputs_shader));
	}

	std::array<wgpu::ColorTargetState, 3> SceneRenderer::opaque_targets() noexcept
	{
		std::array<wgpu::ColorTargetState, 3> targets{};
		targets[0].format = hdr_format;
		targets[1].format = surface_format;
		targets[2].format = motion_format;
		return targets;
	}

	wgpu::BlendState SceneRenderer::shadow_tint_blend() noexcept
	{
		// The light let through multiplies; the nearest depth is kept.
		wgpu::BlendState blend{};
		blend.color = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero, .dstFactor = wgpu::BlendFactor::Src };
		blend.alpha = { .operation = wgpu::BlendOperation::Min, .srcFactor = wgpu::BlendFactor::One, .dstFactor = wgpu::BlendFactor::One };
		return blend;
	}

	bool SceneRenderer::init(const wgpu::Device& device, const wgpu::Queue& queue)
	{
		m_device = device;
		m_queue = queue;
		constexpr auto fragment{ wgpu::ShaderStage::Fragment };

		{
			// Lighting is read where surfaces are shaded, and by compute passes lighting the world.
			constexpr auto lit{ wgpu::ShaderStage::Fragment | wgpu::ShaderStage::Compute };
			std::array<wgpu::BindGroupLayoutEntry, 16> entries{};
			entries[0] = buffer_entry(0, wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment | wgpu::ShaderStage::Compute,
				wgpu::BufferBindingType::Uniform);
			entries[0].buffer.minBindingSize = sizeof(FrameGpu);
			entries[1].binding = 1;
			entries[1].visibility = lit;
			entries[1].texture.sampleType = wgpu::TextureSampleType::Depth;
			entries[1].texture.viewDimension = wgpu::TextureViewDimension::e2DArray;
			entries[2].binding = 2;
			entries[2].visibility = lit;
			entries[2].sampler.type = wgpu::SamplerBindingType::Comparison;
			entries[3] = buffer_entry(3, lit, wgpu::BufferBindingType::ReadOnlyStorage);
			entries[4] = texture_entry(4, lit);
			entries[5] = sampler_entry(5, lit);
			entries[6] = texture_entry(6, lit);
			entries[6].texture.viewDimension = wgpu::TextureViewDimension::e2DArray;
			entries[7] = texture_entry(7, lit, wgpu::TextureSampleType::Depth);
			entries[7].texture.viewDimension = wgpu::TextureViewDimension::e2DArray;
			entries[8] = buffer_entry(8, lit, wgpu::BufferBindingType::ReadOnlyStorage);
			entries[9] = buffer_entry(9, lit, wgpu::BufferBindingType::ReadOnlyStorage);
			entries[10].binding = 10;
			entries[10].visibility = lit;
			entries[10].texture.sampleType = wgpu::TextureSampleType::Float;
			entries[10].texture.viewDimension = wgpu::TextureViewDimension::e3D;
			// The cloud weather map is read wherever the clouds are, the clouds' shadow map pass among them.
			constexpr auto anywhere{ wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment | wgpu::ShaderStage::Compute };
			entries[11] = texture_entry(11, anywhere);
			entries[12] = sampler_entry(12, anywhere);
			entries[13] = texture_entry(13, anywhere, wgpu::TextureSampleType::UnfilterableFloat);
			entries[14] = texture_entry(14, anywhere);
			entries[15] = texture_entry(15, lit);
			const std::array cloudSunEntries{ entries[0], entries[4], entries[5], entries[11], entries[12] };
			m_cloudSunFrameLayout = create_layout(device, "SceneCloudSunFrame", cloudSunEntries);
			m_frameLayout = create_layout(device, "SceneFrame", entries);
			const std::array shadowEntries{ entries[0], entries[11], entries[12] };
			m_shadowFrameLayout = create_layout(device, "SceneShadowFrame", shadowEntries);

			wgpu::SamplerDescriptor samplerDesc{};
			samplerDesc.label = "SceneShadows";
			samplerDesc.magFilter = wgpu::FilterMode::Linear;
			samplerDesc.minFilter = wgpu::FilterMode::Linear;
			samplerDesc.compare = wgpu::CompareFunction::LessEqual;
			m_shadowSampler = device.CreateSampler(&samplerDesc);

			wgpu::SamplerDescriptor linearDesc{};
			linearDesc.label = "SceneLinear";
			linearDesc.magFilter = wgpu::FilterMode::Linear;
			linearDesc.minFilter = wgpu::FilterMode::Linear;
			m_linearSampler = device.CreateSampler(&linearDesc);

			m_cloudWeather = create_target(device, "SceneCloudWeather", CloudWeatherMap::texels, CloudWeatherMap::texels,
				wgpu::TextureFormat::RGBA16Float, wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst);
			m_cloudWeatherView = m_cloudWeather.CreateView();
			m_precipCover = create_target(device, "ScenePrecipitationCover", PrecipitationCover::texels, PrecipitationCover::texels,
				wgpu::TextureFormat::R32Float, wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst);
			m_precipCoverView = m_precipCover.CreateView();
			m_precipSnow = create_target(device, "ScenePrecipitationSnow", PrecipitationSnowMap::texels, PrecipitationSnowMap::texels,
				wgpu::TextureFormat::R16Float, wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst);
			m_precipSnowView = m_precipSnow.CreateView();
		}
		const bool indirectReady{ m_indirect.init(device, queue, m_shadowFrameLayout, common_shader_source()) };
		{
			const std::array entries{ texture_entry(0, fragment), texture_entry(1, fragment, wgpu::TextureSampleType::Depth),
				sampler_entry(2, fragment), texture_entry(3, fragment) };
			m_sceneInputsLayout = create_layout(device, "SceneInputs", entries);
		}

		{
			std::string source{ common_shader_source() };
			source.append(text(s_sky_shader, sizeof(s_sky_shader)));
			const auto shader{ create_shader(device, source, "SceneSky") };
			const auto layout{ create_pipeline_layout(device, std::span{ &m_frameLayout, 1 }) };
			const auto targets{ opaque_targets() };
			wgpu::FragmentState fragmentState{};
			fragmentState.module = shader;
			fragmentState.entryPoint = "fs_sky";
			fragmentState.targetCount = targets.size();
			fragmentState.targets = targets.data();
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
			desc.fragment = &fragmentState;
			m_skyPipeline = device.CreateRenderPipeline(&desc);
		}

		const auto additive{ additive_blend() };
		const auto premultiplied{ premultiplied_blend() };
		{
			const std::array entries{ texture_entry(0, fragment, wgpu::TextureSampleType::Depth) };
			m_volumeLayout = create_layout(device, "SceneVolume", entries);
			const std::array layouts{ m_frameLayout, m_volumeLayout };
			const auto pipelineLayout{ create_pipeline_layout(device, layouts) };
			std::string source{ common_shader_source() };
			source.append(text(s_volume_shader, sizeof(s_volume_shader)));
			m_volumePipeline = create_fullscreen(device, "SceneVolume", create_shader(device, source, "SceneVolume"), "vs_volume", "fs_volume",
				pipelineLayout, hdr_format, nullptr);

			{
				bake_cloud_noise();
				std::array cloudEntries{ texture_entry(0, fragment, wgpu::TextureSampleType::Depth), texture_entry(1, fragment),
					texture_entry(2, fragment), sampler_entry(3, fragment), texture_entry(4, fragment) };
				for (const std::size_t index : { 1, 2, 4 }) cloudEntries[index].texture.viewDimension = wgpu::TextureViewDimension::e3D;
				m_cloudLayout = create_layout(device, "SceneClouds", cloudEntries);
				const std::array cloudLayouts{ m_frameLayout, m_cloudLayout };
				std::string cloudSource{ common_shader_source() };
				cloudSource.append(text(s_clouds_shader, sizeof(s_clouds_shader)));
				const auto cloudShader{ create_shader(device, cloudSource, "SceneClouds") };
				std::array<wgpu::ColorTargetState, 2> cloudTargets{};
				cloudTargets[0].format = cloud_format;
				cloudTargets[1].format = wgpu::TextureFormat::R32Float;
				wgpu::FragmentState cloudFragment{};
				cloudFragment.module = cloudShader;
				cloudFragment.entryPoint = "fs_clouds";
				cloudFragment.targetCount = cloudTargets.size();
				cloudFragment.targets = cloudTargets.data();
				wgpu::RenderPipelineDescriptor cloudDesc{};
				cloudDesc.label = "SceneClouds";
				cloudDesc.layout = create_pipeline_layout(device, cloudLayouts);
				cloudDesc.vertex.module = cloudShader;
				cloudDesc.vertex.entryPoint = "vs_clouds";
				cloudDesc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
				cloudDesc.multisample.count = 1;
				cloudDesc.fragment = &cloudFragment;
				m_cloudPipeline = device.CreateRenderPipeline(&cloudDesc);
				const std::array sunLayouts{ m_cloudSunFrameLayout, m_cloudLayout };
				m_cloudSunPipeline = create_fullscreen(device, "SceneCloudSun", cloudShader, "vs_clouds", "fs_cloud_sun",
					create_pipeline_layout(device, sunLayouts), wgpu::TextureFormat::R8Unorm, nullptr);

				constexpr auto compute{ wgpu::ShaderStage::Compute };
				std::array depthEntries{ texture_entry(1, compute), texture_entry(2, compute), sampler_entry(3, compute),
					wgpu::BindGroupLayoutEntry{} };
				for (const std::size_t index : { 0, 1 }) depthEntries[index].texture.viewDimension = wgpu::TextureViewDimension::e3D;
				depthEntries[3].binding = 5;
				depthEntries[3].visibility = compute;
				depthEntries[3].storageTexture.access = wgpu::StorageTextureAccess::WriteOnly;
				depthEntries[3].storageTexture.format = wgpu::TextureFormat::RGBA16Float;
				depthEntries[3].storageTexture.viewDimension = wgpu::TextureViewDimension::e3D;
				m_cloudSunDepthLayout = create_layout(device, "SceneCloudSunDepth", depthEntries);
				const std::array depthLayouts{ m_cloudSunFrameLayout, m_cloudSunDepthLayout };
				wgpu::ComputePipelineDescriptor depthDesc{};
				depthDesc.label = "SceneCloudSunDepth";
				depthDesc.layout = create_pipeline_layout(device, depthLayouts);
				depthDesc.compute.module = cloudShader;
				depthDesc.compute.entryPoint = "cs_cloud_sun_depth";
				m_cloudSunDepthPipeline = device.CreateComputePipeline(&depthDesc);
			}

			{
				std::string shadowSource{ common_shader_source() };
				shadowSource.append(text(s_cloud_shadow_shader, sizeof(s_cloud_shadow_shader)));
				m_cloudShadowPipeline = create_fullscreen(device, "SceneCloudShadow", create_shader(device, shadowSource, "SceneCloudShadow"),
					"vs_cloud_shadow", "fs_cloud_shadow", create_pipeline_layout(device, std::span{ &m_shadowFrameLayout, 1 }),
					cloud_shadow_format, nullptr);
			}
			const std::array upsampleEntries{ texture_entry(0, fragment, wgpu::TextureSampleType::Depth), texture_entry(1, fragment) };
			m_upsampleLayout = create_layout(device, "SceneUpsample", upsampleEntries);
			const std::array upsampleLayouts{ m_frameLayout, m_upsampleLayout };
			std::string upsampleSource{ common_shader_source() };
			upsampleSource.append(text(s_shaft_upsample_shader, sizeof(s_shaft_upsample_shader)));
			m_shaftUpsamplePipeline = create_fullscreen(device, "SceneShaftUpsample", create_shader(device, upsampleSource, "SceneShaftUpsample"),
				"vs_shaft_upsample", "fs_shaft_upsample", create_pipeline_layout(device, upsampleLayouts), hdr_format, &additive);
			{
				const std::array cloudUpsampleEntries{ texture_entry(0, fragment, wgpu::TextureSampleType::Depth), texture_entry(1, fragment),
					texture_entry(2, fragment, wgpu::TextureSampleType::UnfilterableFloat), sampler_entry(3, fragment) };
				m_cloudUpsampleLayout = create_layout(device, "SceneCloudUpsample", cloudUpsampleEntries);
				const std::array cloudUpsampleLayouts{ m_frameLayout, m_cloudUpsampleLayout };
				std::string cloudUpsampleSource{ common_shader_source() };
				cloudUpsampleSource.append(text(s_cloud_upsample_shader, sizeof(s_cloud_upsample_shader)));
				const auto cloudUpsampleShader{ create_shader(device, cloudUpsampleSource, "SceneCloudUpsample") };
				// Over the scene, and unblended into the clouds' own layer.
				std::array<wgpu::ColorTargetState, 2> upsampleTargets{};
				upsampleTargets[0].format = hdr_format;
				upsampleTargets[0].blend = &premultiplied;
				upsampleTargets[1].format = cloud_format;
				wgpu::FragmentState upsampleFragment{};
				upsampleFragment.module = cloudUpsampleShader;
				upsampleFragment.entryPoint = "fs_cloud_upsample";
				upsampleFragment.targetCount = upsampleTargets.size();
				upsampleFragment.targets = upsampleTargets.data();
				wgpu::RenderPipelineDescriptor upsampleDesc{};
				upsampleDesc.label = "SceneCloudUpsample";
				upsampleDesc.layout = create_pipeline_layout(device, cloudUpsampleLayouts);
				upsampleDesc.vertex.module = cloudUpsampleShader;
				upsampleDesc.vertex.entryPoint = "vs_cloud_upsample";
				upsampleDesc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
				upsampleDesc.multisample.count = 1;
				upsampleDesc.fragment = &upsampleFragment;
				m_cloudUpsamplePipeline = device.CreateRenderPipeline(&upsampleDesc);
			}
			{
				const std::array resolveEntries{ texture_entry(0, fragment), texture_entry(1, fragment),
					texture_entry(2, fragment, wgpu::TextureSampleType::UnfilterableFloat),
					texture_entry(3, fragment, wgpu::TextureSampleType::UnfilterableFloat), texture_entry(4, fragment, wgpu::TextureSampleType::Depth) };
				m_cloudResolveLayout = create_layout(device, "SceneCloudResolve", resolveEntries);
				const std::array resolveLayouts{ m_frameLayout, m_cloudResolveLayout };
				std::string resolveSource{ common_shader_source() };
				resolveSource.append(text(s_cloud_resolve_shader, sizeof(s_cloud_resolve_shader)));
				const auto resolveShader{ create_shader(device, resolveSource, "SceneCloudResolve") };
				std::array<wgpu::ColorTargetState, 2> resolveTargets{};
				resolveTargets[0].format = cloud_format;
				resolveTargets[1].format = wgpu::TextureFormat::R32Float;
				wgpu::FragmentState resolveFragment{};
				resolveFragment.module = resolveShader;
				resolveFragment.entryPoint = "fs_resolve";
				resolveFragment.targetCount = resolveTargets.size();
				resolveFragment.targets = resolveTargets.data();
				wgpu::RenderPipelineDescriptor resolveDesc{};
				resolveDesc.label = "SceneCloudResolve";
				resolveDesc.layout = create_pipeline_layout(device, resolveLayouts);
				resolveDesc.vertex.module = resolveShader;
				resolveDesc.vertex.entryPoint = "vs_resolve";
				resolveDesc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
				resolveDesc.multisample.count = 1;
				resolveDesc.fragment = &resolveFragment;
				m_cloudResolvePipeline = device.CreateRenderPipeline(&resolveDesc);
			}
		}
		{
			std::string source{ common_shader_source() };
			source.append(text(s_weather_shader, sizeof(s_weather_shader)));
			const auto shader{ create_shader(device, source, "SceneWeather") };
			const auto layout{ create_pipeline_layout(device, std::span{ &m_frameLayout, 1 }) };
			wgpu::DepthStencilState depth{};
			depth.format = depth_format;
			depth.depthWriteEnabled = wgpu::OptionalBool::False;
			depth.depthCompare = wgpu::CompareFunction::Greater;

			const auto create_weather{ [&](const char* label, const char* vs, const char* fs, const wgpu::BlendState* blend)
			{
				wgpu::ColorTargetState target{};
				target.format = hdr_format;
				target.blend = blend;
				wgpu::FragmentState frag{};
				frag.module = shader;
				frag.entryPoint = fs;
				frag.targetCount = 1;
				frag.targets = &target;
				wgpu::RenderPipelineDescriptor desc{};
				desc.label = label;
				desc.layout = layout;
				desc.vertex.module = shader;
				desc.vertex.entryPoint = vs;
				desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
				desc.depthStencil = &depth;
				desc.multisample.count = 1;
				desc.fragment = &frag;
				return device.CreateRenderPipeline(&desc);
			} };
			m_precipPipeline = create_weather("ScenePrecip", "vs_precip", "fs_precip", &premultiplied);
			m_splashPipeline = create_weather("SceneRainSplash", "vs_rain_splash", "fs_rain_splash", &premultiplied);
			m_lightningPipeline = create_weather("SceneLightning", "vs_lightning", "fs_lightning", &additive);
		}
		{
			const std::array entries{ texture_entry(0, fragment, wgpu::TextureSampleType::UnfilterableFloat),
				texture_entry(1, fragment, wgpu::TextureSampleType::UnfilterableFloat) };
			m_reflectLayout = create_layout(device, "SceneReflect", entries);
			const std::array layouts{ m_frameLayout, m_reflectLayout, m_sceneInputsLayout };
			std::string source{ common_shader_source() };
			source.append(scene_inputs_shader_source());
			source.append(text(s_reflect_shader, sizeof(s_reflect_shader)));
			m_reflectPipeline = create_fullscreen(device, "SceneReflect", create_shader(device, source, "SceneReflect"), "vs_reflect",
				"fs_reflect", create_pipeline_layout(device, layouts), hdr_format, &additive);
			// Occlusion darkens what is under it: the scene times the pass's output.
			wgpu::BlendState multiply{};
			multiply.color = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero, .dstFactor = wgpu::BlendFactor::Src };
			multiply.alpha = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero, .dstFactor = wgpu::BlendFactor::One };
			std::string ssaoSource{ common_shader_source() };
			ssaoSource.append(scene_inputs_shader_source());
			ssaoSource.append(text(s_ssao_shader, sizeof(s_ssao_shader)));
			m_ssaoPipeline = create_fullscreen(device, "SceneSsao", create_shader(device, ssaoSource, "SceneSsao"), "vs_ssao", "fs_ssao",
				create_pipeline_layout(device, layouts), hdr_format, &multiply);
		}
		{
			const std::array entries{ texture_entry(0, fragment, wgpu::TextureSampleType::UnfilterableFloat), texture_entry(1, fragment),
				texture_entry(2, fragment, wgpu::TextureSampleType::UnfilterableFloat), texture_entry(3, fragment, wgpu::TextureSampleType::Depth),
				sampler_entry(4, fragment), buffer_entry(5, fragment, wgpu::BufferBindingType::Uniform) };
			m_taaLayout = create_layout(device, "SceneTaa", entries);
			m_taaPipeline = create_fullscreen(device, "SceneTaa", create_shader(device, text(s_taa_shader, sizeof(s_taa_shader)), "SceneTaa"),
				"vs_taa", "fs_taa", create_pipeline_layout(device, std::span{ &m_taaLayout, 1 }), history_format, nullptr);
		}
		{
			const std::array entries{ texture_entry(0, fragment), sampler_entry(1, fragment) };
			m_bloomLayout = create_layout(device, "SceneBloom", entries);
			const auto layout{ create_pipeline_layout(device, std::span{ &m_bloomLayout, 1 }) };
			const auto shader{ create_shader(device, text(s_bloom_shader, sizeof(s_bloom_shader)), "SceneBloom") };
			m_bloomFirstPipeline = create_fullscreen(device, "SceneBloomFirst", shader, "vs_bloom", "fs_downsample_first", layout, hdr_format, nullptr);
			m_bloomDownPipeline = create_fullscreen(device, "SceneBloomDown", shader, "vs_bloom", "fs_downsample", layout, hdr_format, nullptr);
			m_bloomUpPipeline = create_fullscreen(device, "SceneBloomUp", shader, "vs_bloom", "fs_upsample", layout, hdr_format, &additive);
		}
		{
			constexpr auto compute{ wgpu::ShaderStage::Compute };
			const std::array entries{ texture_entry(0, compute, wgpu::TextureSampleType::UnfilterableFloat),
				buffer_entry(1, compute, wgpu::BufferBindingType::Storage), buffer_entry(2, compute, wgpu::BufferBindingType::Storage),
				buffer_entry(3, compute, wgpu::BufferBindingType::Uniform) };
			m_exposureLayout = create_layout(device, "SceneExposure", entries);
			const auto layout{ create_pipeline_layout(device, std::span{ &m_exposureLayout, 1 }) };
			const auto shader{ create_shader(device, text(s_exposure_shader, sizeof(s_exposure_shader)), "SceneExposure") };
			wgpu::ComputePipelineDescriptor desc{};
			desc.label = "SceneHistogram";
			desc.layout = layout;
			desc.compute.module = shader;
			desc.compute.entryPoint = "cs_histogram";
			m_histogramPipeline = device.CreateComputePipeline(&desc);
			desc.label = "SceneExposure";
			desc.compute.entryPoint = "cs_average";
			m_averagePipeline = device.CreateComputePipeline(&desc);
		}
		{
			const std::array entries{ texture_entry(0, fragment),
				buffer_entry(1, fragment, wgpu::BufferBindingType::Uniform), texture_entry(2, fragment), sampler_entry(3, fragment),
				buffer_entry(4, fragment, wgpu::BufferBindingType::ReadOnlyStorage) };
			m_tonemapLayout = create_layout(device, "SceneTonemap", entries);
			m_tonemapPipelineLayout = create_pipeline_layout(device, std::span{ &m_tonemapLayout, 1 });
			m_tonemapShader = create_shader(device, text(s_tonemap_shader, sizeof(s_tonemap_shader)), "SceneTonemap");
		}
		{
			const std::array entries{ buffer_entry(0, fragment, wgpu::BufferBindingType::Uniform), texture_entry(1, fragment),
				sampler_entry(2, fragment) };
			m_effectLayout = create_layout(device, "SceneScreenEffect", entries);
			m_effectPipelineLayout = create_pipeline_layout(device, std::span{ &m_effectLayout, 1 });
			wgpu::BufferDescriptor desc{};
			desc.label = "SceneScreenEffect";
			desc.size = sizeof(ScreenEffectGpu);
			desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
			m_effectBuffer = gpu::create_buffer(device, desc, "Scene3D");
		}
		return indirectReady && m_frameLayout != nullptr && m_skyPipeline != nullptr && m_cloudPipeline != nullptr
			&& m_precipPipeline != nullptr && m_splashPipeline != nullptr && m_lightningPipeline != nullptr && m_tonemapShader != nullptr
			&& create_view(m_main, shadow_resolution, "Scene", true);
	}

	void SceneRenderer::bake_cloud_noise()
	{
		constexpr auto format{ wgpu::TextureFormat::RGBA8Unorm };
		wgpu::BindGroupLayoutEntry entry{};
		entry.binding = 0;
		entry.visibility = wgpu::ShaderStage::Compute;
		entry.storageTexture.access = wgpu::StorageTextureAccess::WriteOnly;
		entry.storageTexture.format = format;
		entry.storageTexture.viewDimension = wgpu::TextureViewDimension::e3D;
		const auto groupLayout{ create_layout(m_device, "SceneCloudNoise", std::span{ &entry, 1 }) };
		const auto layout{ create_pipeline_layout(m_device, std::span{ &groupLayout, 1 }) };
		const auto shader{ create_shader(m_device, text(s_cloud_noise_shader, sizeof(s_cloud_noise_shader)), "SceneCloudNoise") };
		const auto encoder{ m_device.CreateCommandEncoder() };
		const auto bake{ [&](const char* label, const char* entryPoint, std::uint32_t texels, gpu::TrackedTexture& texture, wgpu::TextureView& view)
		{
			wgpu::TextureDescriptor desc{};
			desc.label = label;
			desc.dimension = wgpu::TextureDimension::e3D;
			desc.size = { texels, texels, texels };
			desc.format = format;
			desc.usage = wgpu::TextureUsage::StorageBinding | wgpu::TextureUsage::TextureBinding;
			texture = gpu::create_texture(m_device, desc, "Scene3D");
			view = texture.CreateView();
			wgpu::ComputePipelineDescriptor pipelineDesc{};
			pipelineDesc.label = label;
			pipelineDesc.layout = layout;
			pipelineDesc.compute.module = shader;
			pipelineDesc.compute.entryPoint = entryPoint;
			auto pass{ encoder.BeginComputePass() };
			pass.SetPipeline(m_device.CreateComputePipeline(&pipelineDesc));
			pass.SetBindGroup(0, create_group(m_device, groupLayout, std::array{ bind(0, view) }));
			pass.DispatchWorkgroups(texels / 4, texels / 4, texels / 4);
			pass.End();
		} };
		bake("SceneCloudShapeNoise", "cs_shape", cloud_shape_texels, m_cloudShapeNoise, m_cloudShapeNoiseView);
		bake("SceneCloudDetailNoise", "cs_detail", cloud_detail_texels, m_cloudDetailNoise, m_cloudDetailNoiseView);
		const auto commands{ encoder.Finish() };
		m_queue.Submit(1, &commands);

		wgpu::SamplerDescriptor samplerDesc{};
		samplerDesc.label = "SceneCloudNoise";
		samplerDesc.addressModeU = samplerDesc.addressModeV = samplerDesc.addressModeW = wgpu::AddressMode::Repeat;
		samplerDesc.magFilter = wgpu::FilterMode::Linear;
		samplerDesc.minFilter = wgpu::FilterMode::Linear;
		m_cloudNoiseSampler = m_device.CreateSampler(&samplerDesc);
	}

	void SceneRenderer::set_cloud_weather(const CloudWeatherMap& map)
	{
		constexpr std::size_t count{ std::size_t{ CloudWeatherMap::texels } * CloudWeatherMap::texels };
		m_cloudWeatherActive = ready() && map.weather.size() == count && map.cell > 0.0;
		if (!m_cloudWeatherActive) return;
		m_cloudWeatherOrigin = map.origin;
		m_cloudWeatherCell = map.cell;
		std::vector<std::uint64_t> halves(count);
		for (std::size_t index{}; index < count; ++index)
			halves[index] = glm::packHalf4x16(map.weather[index]);
		wgpu::TexelCopyTextureInfo destination{};
		destination.texture = m_cloudWeather;
		wgpu::TexelCopyBufferLayout layout{};
		layout.bytesPerRow = CloudWeatherMap::texels * sizeof(std::uint64_t);
		layout.rowsPerImage = CloudWeatherMap::texels;
		const wgpu::Extent3D size{ CloudWeatherMap::texels, CloudWeatherMap::texels, 1 };
		m_queue.WriteTexture(&destination, halves.data(), halves.size() * sizeof(std::uint64_t), &layout, &size);
	}

	void SceneRenderer::set_precipitation_cover(const PrecipitationCover& cover)
	{
		constexpr std::size_t count{ std::size_t{ PrecipitationCover::texels } * PrecipitationCover::texels };
		m_precipCoverActive = ready() && cover.tops.size() == count;
		if (!m_precipCoverActive) return;
		m_precipCoverOrigin = cover.origin;
		wgpu::TexelCopyTextureInfo destination{};
		destination.texture = m_precipCover;
		wgpu::TexelCopyBufferLayout layout{};
		layout.bytesPerRow = PrecipitationCover::texels * sizeof(float);
		layout.rowsPerImage = PrecipitationCover::texels;
		const wgpu::Extent3D size{ PrecipitationCover::texels, PrecipitationCover::texels, 1 };
		m_queue.WriteTexture(&destination, cover.tops.data(), cover.tops.size() * sizeof(float), &layout, &size);
	}

	void SceneRenderer::set_precipitation_snow(const PrecipitationSnowMap& map)
	{
		constexpr std::size_t count{ std::size_t{ PrecipitationSnowMap::texels } * PrecipitationSnowMap::texels };
		m_precipSnowActive = ready() && map.snow.size() == count && map.cell > 0.0;
		if (!m_precipSnowActive) return;
		m_precipSnowOrigin = map.origin;
		m_precipSnowCell = map.cell;
		std::vector<std::uint16_t> halves(count);
		for (std::size_t index{}; index < count; ++index)
			halves[index] = static_cast<std::uint16_t>(glm::packHalf1x16(std::clamp(map.snow[index], 0.0f, 1.0f)));
		wgpu::TexelCopyTextureInfo destination{};
		destination.texture = m_precipSnow;
		wgpu::TexelCopyBufferLayout layout{};
		layout.bytesPerRow = PrecipitationSnowMap::texels * sizeof(std::uint16_t);
		layout.rowsPerImage = PrecipitationSnowMap::texels;
		const wgpu::Extent3D size{ PrecipitationSnowMap::texels, PrecipitationSnowMap::texels, 1 };
		m_queue.WriteTexture(&destination, halves.data(), halves.size() * sizeof(std::uint16_t), &layout, &size);
	}

	void SceneRenderer::shutdown()
	{
		m_indirect.shutdown();
		*this = {};
	}

	bool SceneRenderer::create_view(ViewTargets& view, std::uint32_t shadowResolution, const char* label, bool withPointShadows)
	{
		view = {};
		const auto buffer{ [&](std::uint64_t size, wgpu::BufferUsage usage)
		{
			wgpu::BufferDescriptor desc{};
			desc.label = label;
			desc.size = size;
			desc.usage = usage;
			return gpu::create_buffer(m_device, desc, "Scene3D");
		} };
		constexpr auto uniform{ wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst };
		view.frameBuffer = buffer(sizeof(FrameGpu), uniform);
		view.pointLightBuffer = buffer(sizeof(PointLightGpu) * max_point_lights, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);
		view.tonemapBuffer = buffer(sizeof(TonemapGpu), uniform);
		view.taaBuffer = buffer(sizeof(TaaGpu), uniform);
		view.histogram = buffer(256 * sizeof(std::uint32_t), wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);
		view.exposure = buffer(4 * sizeof(float), wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);
		view.exposureSettings = buffer(sizeof(ExposureSettingsGpu), uniform);
		// Exposure 1 until the first frame measures one.
		const std::array<float, 4> initialExposure{ 1.0f, 0.0f, 1.0f, 0.0f };
		m_queue.WriteBuffer(view.exposure, 0, initialExposure.data(), sizeof(initialExposure));

		// The sun's shadow map: a depth layer per cascade, and a view of each to draw into.
		view.shadowResolution = shadowResolution;
		view.shadowDrawn = {};
		view.lastShadowsValid = false;
		view.olderShadowsValid = false;
		wgpu::TextureDescriptor shadowDesc{};
		shadowDesc.label = label;
		shadowDesc.size = { shadowResolution, shadowResolution, shadow_slots };
		shadowDesc.format = shadow_format;
		shadowDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc
			| wgpu::TextureUsage::CopyDst;
		view.shadowMap = gpu::create_texture(m_device, shadowDesc, "Scene3D");
		wgpu::TextureViewDescriptor arrayView{};
		arrayView.dimension = wgpu::TextureViewDimension::e2DArray;
		view.shadowView = view.shadowMap.CreateView(&arrayView);
		for (std::uint32_t layer{}; layer < shadow_slots; ++layer)
		{
			wgpu::TextureViewDescriptor layerView{};
			layerView.dimension = wgpu::TextureViewDimension::e2D;
			layerView.baseArrayLayer = layer;
			layerView.arrayLayerCount = 1;
			view.shadowLayers.push_back(view.shadowMap.CreateView(&layerView));
		}
		shadowDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst;
		view.stillShadowMap = gpu::create_texture(m_device, shadowDesc, "Scene3D");
		view.stillShadowLayers.clear();
		for (std::uint32_t layer{}; layer < shadow_slots; ++layer)
		{
			wgpu::TextureViewDescriptor layerView{};
			layerView.dimension = wgpu::TextureViewDimension::e2D;
			layerView.baseArrayLayer = layer;
			layerView.arrayLayerCount = 1;
			view.stillShadowLayers.push_back(view.stillShadowMap.CreateView(&layerView));
		}
		view.movingDrawn = {};
		wgpu::TextureDescriptor tintDesc{};
		tintDesc.label = "SceneShadowTint";
		tintDesc.size = { shadowResolution / shadow_tint_divisor, shadowResolution / shadow_tint_divisor, shadow_cascades };
		tintDesc.format = shadow_tint_format;
		tintDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
		view.shadowTint = gpu::create_texture(m_device, tintDesc, "Scene3D");
		view.shadowTintView = view.shadowTint.CreateView(&arrayView);
		view.shadowTintLayers.clear();
		for (std::uint32_t layer{}; layer < shadow_cascades; ++layer)
		{
			wgpu::TextureViewDescriptor layerView{};
			layerView.dimension = wgpu::TextureViewDimension::e2D;
			layerView.baseArrayLayer = layer;
			layerView.arrayLayerCount = 1;
			view.shadowTintLayers.push_back(view.shadowTint.CreateView(&layerView));
		}

		// Shadowed point lights' cubes, and the kept maps of their still casters (insets skip point shadows, so a
		// single dummy cube satisfies the shared bind group layout).
		const std::uint32_t pointLayers{ withPointShadows ? point_shadow_layers : 6u };
		wgpu::TextureDescriptor pointDesc{};
		pointDesc.label = "ScenePointShadows";
		pointDesc.size = { point_shadow_resolution, point_shadow_resolution, pointLayers };
		pointDesc.format = shadow_format;
		pointDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
		view.pointShadowMap = gpu::create_texture(m_device, pointDesc, "Scene3D");
		view.pointShadowView = view.pointShadowMap.CreateView(&arrayView);
		view.pointShadowLayers.clear();
		view.pointStillLayers.clear();
		if (withPointShadows)
		{
			pointDesc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
			view.pointStillMap = gpu::create_texture(m_device, pointDesc, "Scene3D");
			for (std::uint32_t layer{}; layer < pointLayers; ++layer)
			{
				wgpu::TextureViewDescriptor layerView{};
				layerView.dimension = wgpu::TextureViewDimension::e2D;
				layerView.baseArrayLayer = layer;
				layerView.arrayLayerCount = 1;
				view.pointShadowLayers.push_back(view.pointShadowMap.CreateView(&layerView));
				view.pointStillLayers.push_back(view.pointStillMap.CreateView(&layerView));
			}
		}
		view.pointSlots = {};
		view.pointShadowMatrices = buffer(sizeof(glm::mat4) * pointLayers, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);

		view.cloudShadow = create_target(m_device, "SceneCloudShadow", cloud_shadow_texels, cloud_shadow_texels, cloud_shadow_format,
			wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding);
		view.cloudShadowView = view.cloudShadow.CreateView();
		view.cloudSun = create_target(m_device, "SceneCloudSun", cloud_sun_texels, cloud_sun_texels, wgpu::TextureFormat::R8Unorm,
			wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding);
		view.cloudSunView = view.cloudSun.CreateView();
		{
			wgpu::TextureDescriptor desc{};
			desc.label = "SceneCloudSunDepth";
			desc.dimension = wgpu::TextureDimension::e3D;
			desc.size = { cloud_sun_depth_cells, cloud_sun_depth_layers, cloud_sun_depth_cells };
			desc.format = wgpu::TextureFormat::RGBA16Float;
			desc.usage = wgpu::TextureUsage::StorageBinding | wgpu::TextureUsage::TextureBinding;
			view.cloudSunDepth = gpu::create_texture(m_device, desc, "Scene3D");
			view.cloudSunDepthView = view.cloudSunDepth.CreateView();
			view.cloudSunDepthGroup = create_group(m_device, m_cloudSunDepthLayout, std::array{ bind(1, m_cloudShapeNoiseView),
				bind(2, m_cloudDetailNoiseView), bind(3, m_cloudNoiseSampler), bind(5, view.cloudSunDepthView) });
			view.cloudSunDepthSun = glm::vec3{ 0.0f };
		}

		const std::array entries{ bind(0, view.frameBuffer, sizeof(FrameGpu)), bind(1, view.shadowView), bind(2, m_shadowSampler),
			bind(3, view.pointLightBuffer, sizeof(PointLightGpu) * max_point_lights), bind(4, view.cloudShadowView), bind(5, m_linearSampler),
			bind(6, view.shadowTintView), bind(7, view.pointShadowView), bind(8, view.pointShadowMatrices, sizeof(glm::mat4) * pointLayers),
			bind(9, m_indirect.state(), m_indirect.state_bytes()), bind(10, m_indirect.voxels_view()), bind(11, m_cloudWeatherView),
			bind(12, m_linearSampler), bind(13, m_precipCoverView), bind(14, m_precipSnowView), bind(15, view.cloudSunView) };
		view.cloudSunFrameGroup = create_group(m_device, m_cloudSunFrameLayout,
			std::array{ entries[0], entries[4], entries[5], entries[11], entries[12] });
		view.frameGroup = create_group(m_device, m_frameLayout, entries);
		const std::array shadowEntries{ entries[0], entries[11], entries[12] };
		view.shadowFrameGroup = create_group(m_device, m_shadowFrameLayout, shadowEntries);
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
		const glm::vec3& sun, std::uint32_t resolution, glm::vec4& splits, glm::vec4& texels,
		std::array<glm::dvec4, shadow_cascades>* boxes) const
	{
		constexpr double shadow_anchor_spacing{ 32.0 };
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
			// Snap the centre to texels fixed in the world, in the light's axes. The texels are counted from a point near the
			// camera, not the world's origin: the axes turn with the sun, and a grid turning about a far point would slide by
			// whole texels each frame and set the shadows' edges flickering.
			const auto worldCentre{ camera.position + glm::dvec3{ centreRelative } };
			const auto anchor{ glm::round(camera.position / shadow_anchor_spacing) * shadow_anchor_spacing };
			const auto offset{ worldCentre - anchor };
			// Snap to whole tint-map texels (a multiple of shadow texels too) so neither shadow map nor shadow tint map
			// shifts by a fractional texel as the camera moves.
			const float snapStep{ texel * static_cast<float>(shadow_tint_divisor) };
			const auto snap{ [snapStep](double v) { return std::floor(v / snapStep) * snapStep; } };
			const glm::dvec3 lr{ lightRight }, lu{ lightUp }, ld{ -sun };
			const auto snapped{ anchor + lr * snap(glm::dot(offset, lr)) + lu * snap(glm::dot(offset, lu)) + ld * snap(glm::dot(offset, ld)) };
			const glm::vec3 centre{ snapped - camera.position };
			if (boxes) (*boxes)[index] = { snapped, radius };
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

	void SceneRenderer::update_shadow_sun()
	{
		// The shadows trail the sun by up to a step: from the direction before last to the last, as far across as the sun
		// has since moved towards the next. A sun that leaps (a change of time, the moon taking over) is followed at once.
		const auto sun{ glm::normalize(glm::dvec3{ m_environment.sunDirection }) };
		const auto angle{ [&sun](const glm::dvec3& from) { return std::atan2(glm::length(glm::cross(from, sun)), glm::dot(from, sun)); } };
		if (m_shadowSunTo == glm::dvec3{} || angle(m_shadowSunTo) > shadow_sun_step * 2.0)
		{
			m_shadowSunFrom = m_shadowSunTo = sun;
			++m_shadowStep;
			m_shadowStepSmooth = false;
		}
		else if (angle(m_shadowSunTo) >= shadow_sun_step)
		{
			m_shadowSunFrom = m_shadowSunTo;
			m_shadowSunTo = sun;
			++m_shadowStep;
			m_shadowStepSmooth = true;
		}
		m_shadowBlend = m_shadowSunFrom == m_shadowSunTo ? 1.0f
			: static_cast<float>(std::clamp(angle(m_shadowSunTo) / shadow_sun_step, 0.0, 1.0));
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

	const wgpu::TextureView& SceneRenderer::source_view(const ViewTargets& view, std::size_t source) const
	{
		return source == 0 ? view.hdrView : view.historyViews[source - 1];
	}

	bool SceneRenderer::resize_view(ViewTargets& view, std::uint32_t width, std::uint32_t height, std::uint32_t divisor)
	{
		if (width == view.width && height == view.height && divisor == view.divisor && view.hdr != nullptr)
			return true;
		if (width == 0 || height == 0 || view.frameBuffer == nullptr)
			return false;
		view.width = width;
		view.height = height;
		view.divisor = divisor;
		// Last frame's images are gone: start the history (and the motion) afresh.
		view.historyValid = false;
		view.hasPrevious = false;

		constexpr auto attach{ wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding };
		view.hdr = create_target(m_device, "SceneHdr", width, height, hdr_format, attach | wgpu::TextureUsage::CopySrc);
		view.hdrView = view.hdr.CreateView();
		view.depth = create_target(m_device, "SceneDepth", width, height, depth_format, attach);
		view.depthView = view.depth.CreateView();
		view.surface = create_target(m_device, "SceneSurface", width, height, surface_format, attach);
		view.surfaceView = view.surface.CreateView();
		view.motion = create_target(m_device, "SceneMotion", width, height, motion_format, attach);
		view.motionView = view.motion.CreateView();
		view.sceneColour = create_target(m_device, "SceneColourCopy", width, height, hdr_format,
			wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst);
		view.sceneColourView = view.sceneColour.CreateView();
		for (std::size_t index{}; index < 2; ++index)
		{
			view.history[index] = create_target(m_device, "SceneHistory", width, height, history_format, attach);
			view.historyViews[index] = view.history[index].CreateView();
		}

		const auto halfWidth{ std::max(width / divisor, 1u) }, halfHeight{ std::max(height / divisor, 1u) };
		// (A quarter of the clouds' pixels are marched each frame, see scene_cloud_resolve.wgsl.)
		view.cloudImage = create_target(m_device, "SceneCloudImage", (halfWidth + 1) / 2, (halfHeight + 1) / 2, cloud_format, attach);
		view.cloudImageView = view.cloudImage.CreateView();
		view.cloudImageDepth = create_target(m_device, "SceneCloudImageDepth", (halfWidth + 1) / 2, (halfHeight + 1) / 2,
			wgpu::TextureFormat::R32Float, attach);
		view.cloudImageDepthView = view.cloudImageDepth.CreateView();
		view.cloudLayer = create_target(m_device, "SceneCloudLayer", width, height, cloud_format, attach);
		view.cloudLayerView = view.cloudLayer.CreateView();
		view.shaftImage = create_target(m_device, "SceneShaftImage", halfWidth, halfHeight, hdr_format, attach);
		view.shaftImageView = view.shaftImage.CreateView();
		for (std::size_t index{}; index < 2; ++index)
		{
			view.cloudHistory[index] = create_target(m_device, "SceneCloudHistory", halfWidth, halfHeight, cloud_format, attach);
			view.cloudHistoryViews[index] = view.cloudHistory[index].CreateView();
			view.cloudDepthHistory[index] = create_target(m_device, "SceneCloudDepthHistory", halfWidth, halfHeight,
				wgpu::TextureFormat::R32Float, attach);
			view.cloudDepthHistoryViews[index] = view.cloudDepthHistory[index].CreateView();
		}
		for (std::size_t index{}; index < 2; ++index)
		{
			view.cloudResolveGroups[index] = create_group(m_device, m_cloudResolveLayout,
				std::array{ bind(0, view.cloudImageView), bind(1, view.cloudHistoryViews[1 - index]),
					bind(2, view.cloudDepthHistoryViews[1 - index]), bind(3, view.cloudImageDepthView), bind(4, view.depthView) });
			view.cloudUpsampleGroups[index] = create_group(m_device, m_cloudUpsampleLayout,
				std::array{ bind(0, view.depthView), bind(1, view.cloudHistoryViews[index]), bind(2, view.cloudDepthHistoryViews[index]),
					bind(3, m_linearSampler) });
		}
		view.cloudHistoryValid = false;
		view.shaftUpsampleGroup = create_group(m_device, m_upsampleLayout, std::array{ bind(0, view.depthView), bind(1, view.shaftImageView) });
		view.volumeGroup = create_group(m_device, m_volumeLayout, std::array{ bind(0, view.depthView) });
		view.cloudGroup = create_group(m_device, m_cloudLayout, std::array{ bind(0, view.depthView), bind(1, m_cloudShapeNoiseView),
			bind(2, m_cloudDetailNoiseView), bind(3, m_cloudNoiseSampler), bind(4, view.cloudSunDepthView) });
		view.sceneInputsGroup = create_group(m_device, m_sceneInputsLayout,
			std::array{ bind(0, view.sceneColourView), bind(1, view.depthView), bind(2, m_linearSampler),
				bind(3, view.cloudLayerView) });
		view.reflectGroup = create_group(m_device, m_reflectLayout, std::array{ bind(0, view.surfaceView), bind(1, view.motionView) });
		for (std::size_t index{}; index < 2; ++index)
			view.taaGroups[index] = create_group(m_device, m_taaLayout, std::array{ bind(0, view.hdrView), bind(1, view.historyViews[1 - index]),
				bind(2, view.motionView), bind(3, view.depthView), bind(4, m_linearSampler), bind(5, view.taaBuffer, sizeof(TaaGpu)) });

		// Bloom: half size, then halving to the smallest level.
		view.bloom.clear();
		view.bloomViews.clear();
		view.bloomDownGroups.clear();
		view.bloomUpGroups.clear();
		auto w{ std::max(width / 2, 1u) }, h{ std::max(height / 2, 1u) };
		for (std::uint32_t level{}; level < s_bloom_levels; ++level)
		{
			view.bloom.push_back(create_target(m_device, "SceneBloom", w, h, hdr_format, attach));
			view.bloomViews.push_back(view.bloom.back().CreateView());
			if (std::min(w, h) / 2 < s_bloom_smallest) break;
			w = std::max(w / 2, 1u);
			h = std::max(h / 2, 1u);
		}
		// Down: level i from level i - 1. Up: level i from level i + 1.
		for (std::size_t level{ 1 }; level < view.bloomViews.size(); ++level)
			view.bloomDownGroups.push_back(create_group(m_device, m_bloomLayout, std::array{ bind(0, view.bloomViews[level - 1]), bind(1, m_linearSampler) }));
		for (std::size_t level{ 0 }; level + 1 < view.bloomViews.size(); ++level)
			view.bloomUpGroups.push_back(create_group(m_device, m_bloomLayout, std::array{ bind(0, view.bloomViews[level + 1]), bind(1, m_linearSampler) }));

		for (std::size_t source{}; source < s_sources; ++source)
		{
			const auto& sourceView{ source_view(view, source) };
			view.bloomFirstGroups[source] = create_group(m_device, m_bloomLayout, std::array{ bind(0, sourceView), bind(1, m_linearSampler) });
			view.exposureGroups[source] = create_group(m_device, m_exposureLayout, std::array{ bind(0, sourceView),
				bind(1, view.histogram, 256 * sizeof(std::uint32_t)), bind(2, view.exposure, 4 * sizeof(float)),
				bind(3, view.exposureSettings, sizeof(ExposureSettingsGpu)) });
			view.tonemapGroups[source] = create_group(m_device, m_tonemapLayout, std::array{ bind(0, sourceView),
				bind(1, view.tonemapBuffer, sizeof(TonemapGpu)), bind(2, view.bloomViews.front()), bind(3, m_linearSampler),
				bind(4, view.exposure, 4 * sizeof(float)) });
		}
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

	const wgpu::PassTimestampWrites* SceneRenderer::timing(const char* category) const
	{
		return m_timing ? m_timing(category) : nullptr;
	}

	void SceneRenderer::encode(const WindowSceneUnderlayEvent& event, double time)
	{
		auto& window{ event.window };
		encode(event.encoder, event.target, event.format, event.sampleCount, event.width, event.height, time,
			[&window](const char* category) { return window.frame_pass_timing(category); });
	}

	void SceneRenderer::encode(wgpu::CommandEncoder& encoder, const wgpu::TextureView& target, wgpu::TextureFormat targetFormat,
		std::uint32_t targetSamples, std::uint32_t width, std::uint32_t height, double time, const PassTiming& passTiming)
	{
		ZoneScopedN("SceneRenderer::encode");
		const auto scale{ std::clamp(m_environment.renderScale, 0.4f, 1.0f) };
		const auto drawWidth{ std::max(1u, static_cast<std::uint32_t>(static_cast<float>(width) * scale + 0.5f)) };
		const auto drawHeight{ std::max(1u, static_cast<std::uint32_t>(static_cast<float>(height) * scale + 0.5f)) };
		if (!ready() || !resize_view(m_main, drawWidth, drawHeight, std::clamp(m_environment.volumetricDivisor, 1u, 8u)))
			return;
		m_timing = passTiming;
		update_shadow_sun();
		render_view(encoder, m_main, 0, m_camera, true, time);

		// With a screen effect, the frame is tone mapped into an image of its own, which the effect then draws into the target.
		const bool effect{ m_effectShader != nullptr && m_screenEffect.strength > 0.0f && prepare_screen_effect(width, height) };
		const auto& frame{ effect ? m_effectImageView : target };
		const auto frameFormat{ effect ? s_effect_image_format : targetFormat };
		const auto frameSamples{ effect ? 1u : targetSamples };
		tonemap_view(encoder, m_main, frame, frameFormat, frameSamples, width, height, true, 0, 0);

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
			if (!resize_view(slot.targets, inset.width, inset.height, std::clamp(m_environment.volumetricDivisor, 1u, 8u))) continue;
			ZoneScopedN("SceneRenderer::inset");
			render_view(encoder, slot.targets, slot.id, inset.camera, inset.shadows, time);
			tonemap_view(encoder, slot.targets, frame, frameFormat, frameSamples, width, height, false, inset.x, inset.y);
		}
		if (effect)
			draw_screen_effect(encoder, target, targetFormat, targetSamples, time);
		for (auto* layer : m_layers)
			layer->end_frame();
		m_timing = {};
	}

	void SceneRenderer::set_screen_effect(std::string_view source)
	{
		m_effectPipelines.clear();
		m_effectShader = nullptr;
		if (source.empty() || !ready()) return;
		std::string full{ text(s_screen_effect_shader, sizeof(s_screen_effect_shader)) };
		full.append(source);
		m_effectShader = create_shader(m_device, full, "SceneScreenEffect");
	}

	bool SceneRenderer::prepare_screen_effect(std::uint32_t width, std::uint32_t height)
	{
		if (m_effectImage != nullptr && m_effectWidth == width && m_effectHeight == height) return true;
		m_effectImage = create_target(m_device, "SceneScreenEffect", width, height, s_effect_image_format,
			wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding);
		if (m_effectImage == nullptr) return false;
		m_effectImageView = m_effectImage.CreateView();
		m_effectGroup = create_group(m_device, m_effectLayout, std::array{ bind(0, m_effectBuffer, sizeof(ScreenEffectGpu)),
			bind(1, m_effectImageView), bind(2, m_linearSampler) });
		m_effectWidth = width;
		m_effectHeight = height;
		return true;
	}

	const wgpu::RenderPipeline& SceneRenderer::screen_effect_pipeline(wgpu::TextureFormat format, std::uint32_t samples)
	{
		for (const auto& existing : m_effectPipelines)
			if (existing.format == format && existing.samples == samples)
				return existing.pipeline;
		wgpu::ColorTargetState colourTarget{};
		colourTarget.format = format;
		wgpu::FragmentState fragment{};
		fragment.module = m_effectShader;
		fragment.entryPoint = "fs_screen_effect";
		fragment.targetCount = 1;
		fragment.targets = &colourTarget;
		wgpu::RenderPipelineDescriptor desc{};
		desc.label = "SceneScreenEffect";
		desc.layout = m_effectPipelineLayout;
		desc.vertex.module = m_effectShader;
		desc.vertex.entryPoint = "vs_screen_effect";
		desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
		desc.multisample.count = samples;
		desc.fragment = &fragment;
		m_effectPipelines.push_back({ format, samples, m_device.CreateRenderPipeline(&desc) });
		return m_effectPipelines.back().pipeline;
	}

	void SceneRenderer::draw_screen_effect(wgpu::CommandEncoder& encoder, const wgpu::TextureView& target, wgpu::TextureFormat format,
		std::uint32_t samples, double time)
	{
		ZoneScopedN("SceneRenderer::screen-effect");
		ScreenEffectGpu data{ .width = static_cast<float>(m_effectWidth), .height = static_cast<float>(m_effectHeight),
			.time = static_cast<float>(wrap_period(time, s_effect_time_period)), .strength = std::clamp(m_screenEffect.strength, 0.0f, 1.0f),
			.encodeSrgb = is_srgb(format) ? 0u : 1u, .pad = {}, .params = {} };
		for (std::size_t index{}; index < m_screenEffect.params.size(); ++index)
			data.params[index] = m_screenEffect.params[index];
		m_queue.WriteBuffer(m_effectBuffer, 0, &data, sizeof(data));

		const auto colour{ attachment(target, true) };
		wgpu::RenderPassDescriptor passDesc{};
		passDesc.label = "SceneScreenEffect";
		passDesc.colorAttachmentCount = 1;
		passDesc.colorAttachments = &colour;
		passDesc.timestampWrites = timing("GPU ms: screen effect");
		auto pass{ encoder.BeginRenderPass(&passDesc) };
		pass.SetPipeline(screen_effect_pipeline(format, samples));
		pass.SetBindGroup(0, m_effectGroup);
		pass.Draw(3);
		pass.End();
	}

	void SceneRenderer::render_view(wgpu::CommandEncoder& encoder, ViewTargets& view, std::uint32_t viewIndex, const Camera3D& viewCamera,
		bool shadowsWanted, double time)
	{
		const auto width{ view.width }, height{ view.height };
		const float aspect{ static_cast<float>(width) / static_cast<float>(height) };
		const auto& env{ m_environment };
		const bool taa{ env.temporalAntiAliasing };

		// Temporal anti-aliasing moves the projection by a sub-pixel each frame (Halton 2, 3 over 16 frames).
		Camera3D camera{ viewCamera };
		if (taa)
		{
			const auto index{ static_cast<std::uint32_t>(view.frameIndex % 16) + 1 };
			camera.jitter = { (halton(index, 2) - 0.5f) * 2.0f / static_cast<float>(width),
				(halton(index, 3) - 0.5f) * 2.0f / static_cast<float>(height) };
		}
		else
			camera.jitter = {};
		Camera3D unjittered{ camera };
		unjittered.jitter = {};
		const auto viewProjection{ camera.view_projection(aspect) };
		const auto unjitteredViewProjection{ unjittered.view_projection(aspect) };
		if (!view.hasPrevious)
		{
			view.previousViewProjection = unjitteredViewProjection;
			view.previousPosition = camera.position;
		}
		const double delta{ view.hasPrevious ? std::clamp(time - view.lastTime, 0.0, 0.25) : 0.0 };

		const auto sun{ glm::normalize(env.sunDirection) };
		// Sun shadows stay active right down to the horizon so dawn and dusk foliage cast 3D shadows and light shafts.
		const float horizonFade{ glm::smoothstep(-0.02f, 0.02f, sun.y) };
		const bool shadows{ shadowsWanted && env.shadowDistance > 0.0f && env.shadowStrength > 0.0f && horizonFade > 0.0f };
		glm::vec4 splits{}, texels{};
		const auto lift_sun{ [](const glm::dvec3& dir) -> glm::vec3
		{
			glm::vec3 s{ dir };
			if (s.y < 0.04f) { s.y = 0.04f; s = glm::normalize(s); }
			return s;
		} };
		std::array<glm::dvec4, shadow_cascades> cascadeBoxes{};
		const auto shadowSun{ lift_sun(m_shadowSunTo) };
		const auto cascades{ cascade_matrices(camera, aspect, shadowSun, view.shadowResolution, splits, texels, &cascadeBoxes) };
		const auto olderCascades{ cascade_matrices(camera, aspect, lift_sun(m_shadowSunFrom), view.shadowResolution, splits, texels) };
		texels.w = m_shadowBlend;
		splits.w = shadows ? env.shadowStrength * horizonFade : 0.0f;

		// The older direction's maps: kept from when they were drawn, in the main view (the others redraw them, as they
		// may not be drawn every frame). When the sun has just stepped, last frame's newer maps are the older direction's.
		const bool blending{ shadows && m_shadowBlend < 1.0f };
		const bool keepOlder{ viewIndex == 0 };
		bool olderInPlace{ false };
		if (keepOlder && view.shadowStepSeen != m_shadowStep)
		{
			if (view.shadowStepSeen + 1 == m_shadowStep && m_shadowStepSmooth && view.lastShadowsValid && blending)
			{
				// The still casters' maps: the moving ones are drawn over them every frame, whichever direction.
				wgpu::TexelCopyTextureInfo source{}, destination{};
				source.texture = view.stillShadowMap;
				destination.texture = view.stillShadowMap;
				destination.origin.z = shadow_cascades;
				const wgpu::Extent3D size{ view.shadowResolution, view.shadowResolution, shadow_cascades };
				encoder.CopyTextureToTexture(&source, &destination, &size);
				view.olderShadowMatrices = view.lastShadowMatrices;
				view.olderShadowCamera = view.lastShadowCamera;
				view.olderShadowsValid = true;
				// The maps in use differ from the kept ones now: copied over below.
				for (std::uint32_t slot{ shadow_cascades }; slot < shadow_slots; ++slot) view.movingDrawn[slot] = true;
			}
			else
				view.olderShadowsValid = false;
			view.shadowStepSeen = m_shadowStep;
		}
		if (keepOlder && blending) olderInPlace = view.olderShadowsValid;

		// The nearest point lights, camera-relative. In the main view, the nearest that ask for shadows get a cube of shadow
		// maps each: a light keeps the slot it had (and its maps) while it stays put.
		std::vector<PointLightGpu> lights{};
		std::array<const ScenePointLight*, max_shadowed_point_lights> shadowedLights{};
		{
			std::vector<std::pair<double, const ScenePointLight*>> nearest{};
			for (const auto& light : m_pointLights)
			{
				const auto offset{ light.position - camera.position };
				nearest.emplace_back(glm::dot(offset, offset), &light);
			}
			const auto count{ std::min<std::size_t>(nearest.size(), max_point_lights) };
			std::partial_sort(nearest.begin(), nearest.begin() + static_cast<std::ptrdiff_t>(count), nearest.end(),
				[](const auto& a, const auto& b) { return a.first < b.first; });
			std::vector<std::int32_t> slotOf(count, -1);
			const auto shadowSlots{ std::min(m_pointShadowSlots, max_shadowed_point_lights) };
			if (viewIndex == 0)
			{
				for (std::uint32_t slot{ shadowSlots }; slot < max_shadowed_point_lights; ++slot)
					view.pointSlots[slot].valid = false;
				std::vector<std::size_t> wanted{};
				for (std::size_t index{}; index < count && wanted.size() < shadowSlots; ++index)
					if (nearest[index].second->shadows && nearest[index].second->radius > nearest[index].second->shadowNear) wanted.push_back(index);
				std::array<bool, max_shadowed_point_lights> taken{};
				for (const auto index : wanted)
				{
					const auto& light{ *nearest[index].second };
					for (std::uint32_t slot{}; slot < shadowSlots; ++slot)
					{
						const auto& state{ view.pointSlots[slot] };
						if (taken[slot] || !state.valid || state.position != light.position || state.radius != light.radius) continue;
						taken[slot] = true;
						slotOf[index] = static_cast<std::int32_t>(slot);
						break;
					}
				}
				for (const auto index : wanted)
				{
					if (slotOf[index] >= 0) continue;
					for (std::uint32_t slot{}; slot < shadowSlots; ++slot)
					{
						if (taken[slot]) continue;
						taken[slot] = true;
						view.pointSlots[slot].valid = false;
						slotOf[index] = static_cast<std::int32_t>(slot);
						break;
					}
				}
			}
			for (std::size_t index{}; index < count; ++index)
			{
				const auto& light{ *nearest[index].second };
				// A shadow-casting light must not fall back to unshadowed when all shadow slots are full, or it would
				// shine straight through solid walls.
				if (slotOf[index] < 0 && light.shadows) continue;
				if (slotOf[index] >= 0) shadowedLights[static_cast<std::size_t>(slotOf[index])] = &light;
				lights.push_back({ .position = { glm::vec3{ light.position - camera.position }, light.radius }, .colour = { light.colour, 0.0f },
					.shadow = { static_cast<float>(slotOf[index]), std::clamp(light.voxelShadow, 0.0f, 1.0f), light.shadowNear, 0.0f } });
			}
			if (!lights.empty())
				m_queue.WriteBuffer(view.pointLightBuffer, 0, lights.data(), lights.size() * sizeof(PointLightGpu));
		}

		// Centred on zero with a long period (a multiple of 1024), so nothing jumps as the camera crosses x, y or z = 0: waves
		// and other patterns that are not periodic in the wrap would otherwise jump there. They only can, once, far out at
		// 32768 blocks, where float precision (a few millimetres) is still fine.
		constexpr double wrap_span{ 65536.0 };
		const glm::dvec3 wrapped{ camera.position - glm::round(camera.position / wrap_span) * wrap_span };
		const glm::vec3 moved{ camera.position - view.previousPosition };
		view.stillFrames = glm::length(moved) > 1e-4f ? 0 : view.stillFrames + 1;
		constexpr double cloud_period{ 16384.0 };
		const bool cloudsOn{ env.clouds && env.cloudCoverage > 0.001f && !env.cameraInVolume };
		if (!cloudsOn)
			view.cloudHistoryValid = false;
		// The clouds' sun depth is drawn whole when the clouds have just come out, the camera has jumped or the sun has (half a
		// degree or more in a frame, or since it was last drawn whole and kept up since).
		const bool cloudSunDepthWhole{ !view.cloudHistoryValid || glm::length(moved) > 64.0f || glm::dot(view.cloudSunDepthSun, sun) < 0.99996f };
		if (cloudsOn) view.cloudSunDepthSun = sun;
		const double cloudOriginX{ wrap_period(camera.position.x - static_cast<double>(env.cloudOffset.x), cloud_period) };
		const double cloudOriginZ{ wrap_period(camera.position.z - static_cast<double>(env.cloudOffset.y), cloud_period) };
		const float headingLength{ glm::length(env.cloudHeading) };
		const glm::vec2 cloudHeading{ headingLength > 1e-6f ? env.cloudHeading / headingLength : glm::vec2{ 1.0f, 0.0f } };
		const float precip{ env.cameraInVolume ? 0.0f : std::clamp(env.precipitation, 0.0f, 1.0f) };
		const float lightning{ std::max(env.lightningIntensity, 0.0f) };
		if (viewIndex == 0)
		{
			m_indirect.keepVoxels = env.reflections && env.reflectionQuality > 0;
			m_indirect.update(camera.position);
		}
		const bool indirectActive{ m_indirect.active() };
		const auto indirectOrigin{ m_indirect.origin() };
		FrameGpu frameData{
			.viewProjection = viewProjection,
			.inverseViewProjection = glm::inverse(viewProjection),
			.unjitteredViewProjection = unjitteredViewProjection,
			.previousViewProjection = view.previousViewProjection,
			.sunDirection = { sun, env.sunDiscSize },
			.sunColour = { env.sunColour, 0.0f },
			.skyZenith = { env.skyZenith, 0.0f },
			.skyHorizon = { env.skyHorizon, 0.0f },
			.groundColour = { env.groundColour, 0.0f },
			.ambient = { env.ambient, 0.0f },
			.fog = { env.fogDensity, env.fogHeightFalloff, static_cast<float>(env.fogHeight - camera.position.y), env.lightShafts },
			.screen = { static_cast<float>(width), static_cast<float>(height), 1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height) },
			// Noise patterns only change from frame to frame when anti-aliasing averages them out.
			.time = { static_cast<float>(std::fmod(time, 3600.0)), static_cast<float>(delta), taa ? static_cast<float>(view.frameIndex % 1024) : 0.0f, 0.0f },
			.camera = { moved, camera.nearPlane },
			.wrapped = { glm::vec3{ wrapped }, env.cameraInVolume ? 1.0f : 0.0f },
			.lighting = { env.blockLight, env.darkestSkyLight, env.reflections ? 1.0f + static_cast<float>(std::clamp(env.reflectionQuality, 0, 3)) : 0.0f,
				env.reflectionRoughness },
			.jitter = { camera.jitter, static_cast<float>(lights.size()), cloudsOn && view.cloudHistoryValid ? 1.0f : 0.0f },
			.shadowMatrices = {},
			.shadowSplits = splits,
			.shadowTexels = texels,
			.wind = env.wind,
			.cloudParams = { cloudsOn ? std::clamp(env.cloudCoverage, 0.0f, 1.0f) : 0.0f, std::max(env.cloudDensity, 0.0f),
				static_cast<float>(static_cast<double>(env.cloudBase) - camera.position.y), std::max(env.cloudThickness, 1.0f) },
			.cloudStyle = { std::clamp(env.cloudShadowStrength, 0.0f, 1.0f), std::clamp(env.cloudDarkness, 0.0f, 1.0f),
				static_cast<float>(cloudOriginX), static_cast<float>(cloudOriginZ) },
			.weather = { precip, std::clamp(env.precipitationSnow, 0.0f, 1.0f), std::max(env.precipitationInnerRadius, 0.25f), lightning },
			.lightningPos = { glm::vec3{ env.lightningPosition - camera.position },
				static_cast<float>(static_cast<double>(env.lightningGroundY) - camera.position.y) },
			.lightningExtra = { static_cast<float>(env.lightningSeed), static_cast<float>(view.frameIndex % cloud_sun_depth_turns),
				cloudSunDepthWhole ? 1.0f : 0.0f, 0.0f },
			.starParams = { std::max(env.starBrightness, 0.0f), std::max(env.galaxyBrightness, 0.0f), std::max(env.shootingStars, 0.0f),
				std::clamp(env.fogLight, 0.0f, 1.0f) },
			.starAxis = { glm::normalize(env.skyAxis), env.skyAngle },
			.moonDirection = { glm::normalize(env.moonDirection), env.moonSize },
			.moonColour = { env.moonColour, 0.0f },
			.moonLight = { glm::normalize(env.moonLightDirection), 0.0f },
			.twilight = { glm::normalize(env.twilightDirection), std::clamp(env.twilight, 0.0f, 1.0f) },
			.shadowTint = {},
			.indirectOffset = { glm::vec3{ camera.position - glm::dvec3{ indirectOrigin } }, indirectActive ? 1.0f : 0.0f },
			.indirectOrigin = { indirectOrigin, indirectActive && m_indirect.cascades ? 1 : 0 },
			.cloudWeather = {},
			.precipitationCover = {},
			.precipitationSnow = {},
			.blockLightShape = { std::max(env.blockLightHotspot, 0.0f), std::clamp(env.blockLightHotspotFrom, 0.0f, 1.0f),
				std::clamp(env.blockLightInCascades, 0.0f, 1.0f), std::clamp(env.softVoxelNormals, 0.0f, 1.0f) },
			.cloudShape = { std::clamp(env.cloudFairLift / std::max(env.cloudThickness, 1.0f), 0.0f, 0.9f), cloudHeading.x, cloudHeading.y,
				m_indirect.voxels_kept() ? 1.0f : 0.0f },
			// (Opposite corners first, so two frames already cover the picture evenly.)
			.cloudGrid = { static_cast<float>(std::max(width / view.divisor, 1u)), static_cast<float>(std::max(height / view.divisor, 1u)),
				view.frameIndex % 4 == 1 || view.frameIndex % 4 == 2 ? 1.0f : 0.0f, view.frameIndex % 4 == 1 || view.frameIndex % 4 == 3 ? 1.0f : 0.0f },
		};
		if (m_precipSnowActive)
			frameData.precipitationSnow = { glm::vec2{ m_precipSnowOrigin - glm::dvec2{ camera.position.x, camera.position.z } },
				static_cast<float>(1.0 / (m_precipSnowCell * PrecipitationSnowMap::texels)), 1.0f };
		if (m_precipCoverActive)
			frameData.precipitationCover = { glm::vec2{ glm::dvec2{ m_precipCoverOrigin } - glm::dvec2{ camera.position.x, camera.position.z } },
				static_cast<float>(camera.position.y), 1.0f };
		if (m_cloudWeatherActive)
		{
			// The map's corner relative to the camera, both in the clouds' own space (world XZ minus the drift).
			const glm::dvec2 cameraInClouds{ camera.position.x - env.cloudOffset.x, camera.position.z - env.cloudOffset.y };
			frameData.cloudWeather = { glm::vec2{ m_cloudWeatherOrigin - cameraInClouds },
				static_cast<float>(1.0 / (m_cloudWeatherCell * CloudWeatherMap::texels)), 1.0f };
		}
		// A cascade whose box in the world has not changed since its kept map was drawn keeps that map: its matrix is the
		// one it was drawn with, moved to where the camera is now (the matrices are camera-relative, so they change with
		// every move of the camera, though the ground they cover does not).
		std::array<bool, shadow_cascades> keptBox{};
		std::array<glm::mat4, shadow_cascades> inUse{ cascades };
		for (std::uint32_t index{}; index < shadow_cascades; ++index)
		{
			keptBox[index] = shadows && view.shadowDrawn[index] && view.drawnShadowBoxes[index] == cascadeBoxes[index]
				&& view.drawnShadowSun[index] == shadowSun;
			if (keptBox[index])
				inUse[index] = view.drawnShadowMatrices[index]
					* glm::translate(glm::mat4{ 1.0f }, glm::vec3{ camera.position - view.drawnShadowCamera[index] });
		}
		for (std::uint32_t index{}; index < shadow_cascades; ++index)
		{
			frameData.shadowMatrices[index] = inUse[index];
			// The kept maps' matrices are relative to where the camera was when they were drawn: moved to now's.
			frameData.shadowMatrices[shadow_cascades + index] = olderInPlace
				? view.olderShadowMatrices[index] * glm::translate(glm::mat4{ 1.0f }, glm::vec3{ camera.position - view.olderShadowCamera })
				: olderCascades[index];
		}
		m_queue.WriteBuffer(view.frameBuffer, 0, &frameData, sizeof(frameData));

		const SceneFrame frame{ .view = viewIndex, .camera = camera, .viewProjection = viewProjection, .width = width, .height = height,
			.frameGroup = view.frameGroup, .shadowFrameGroup = view.shadowFrameGroup, .sceneInputsGroup = view.sceneInputsGroup,
			.previousCameraPosition = view.previousPosition, .time = time, .passTiming = m_timing };
		for (auto* layer : m_layers)
			layer->prepare(encoder, frame);
		if (viewIndex == 0)
			m_indirect.encode(encoder, view.shadowFrameGroup, timing("GPU ms: 3D indirect light"));

		// The clouds' shadow map, for every surface the sun lights (nothing to draw without clouds casting shadows).
		// (The clouds' own march uses it too, to skip empty sky.)
		if (cloudsOn)
		{
			const auto target{ attachment(view.cloudShadowView, false) };
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneCloudShadow";
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &target;
			passDesc.timestampWrites = timing("GPU ms: 3D cloud shadows");
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			pass.SetPipeline(m_cloudShadowPipeline);
			pass.SetBindGroup(0, view.shadowFrameGroup);
			pass.Draw(3);
			pass.End();
			{
				wgpu::ComputePassDescriptor depthDesc{};
				depthDesc.label = "SceneCloudSunDepth";
				depthDesc.timestampWrites = timing("GPU ms: 3D cloud sun depth");
				auto depthPass{ encoder.BeginComputePass(&depthDesc) };
				depthPass.SetPipeline(m_cloudSunDepthPipeline);
				depthPass.SetBindGroup(0, view.cloudSunFrameGroup);
				depthPass.SetBindGroup(1, view.cloudSunDepthGroup);
				depthPass.DispatchWorkgroups(cloud_sun_depth_cells / 4 / (cloudSunDepthWhole ? 1 : cloud_sun_depth_turns),
					cloud_sun_depth_layers / 4, cloud_sun_depth_cells / 4);
				depthPass.End();
			}
			// Then how much sun gets through them.
			if (env.cloudShadowStrength > 0.001f)
			{
				const auto sunTarget{ attachment(view.cloudSunView, true, { 1.0, 1.0, 1.0, 1.0 }) };
				passDesc.label = "SceneCloudSun";
				passDesc.colorAttachments = &sunTarget;
				passDesc.timestampWrites = timing("GPU ms: 3D cloud sun");
				auto sunPass{ encoder.BeginRenderPass(&passDesc) };
				sunPass.SetPipeline(m_cloudSunPipeline);
				sunPass.SetBindGroup(0, view.cloudSunFrameGroup);
				sunPass.SetBindGroup(1, view.cloudGroup);
				sunPass.Draw(3);
				sunPass.End();
			}
		}

		// The sun's shadow map, a cascade at a time (cleared even without shadows, so sampling finds it lit). The older
		// direction's maps only while they are blended in. What holds still is drawn into a kept map, only now and then
		// (the nearest cascade every frame), or when it changes; each frame that is copied and what moves drawn over it.
		ShadowChanges changes{};
		for (const auto* layer : m_layers)
		{
			const auto layerChanges{ layer->shadow_changes(frame) };
			changes.moving = changes.moving || layerChanges.moving;
			changes.stillChanged = changes.stillChanged || layerChanges.stillChanged;
			changes.tinted = changes.tinted || layerChanges.tinted;
		}
		const auto shadow_pass{ [&](const wgpu::TextureView& target, bool clear, std::uint32_t slot, ShadowCasters casters)
		{
			ZoneScopedN("SceneRenderer::shadow-pass");
			wgpu::RenderPassDepthStencilAttachment depth{};
			depth.view = target;
			depth.depthLoadOp = clear ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load;
			depth.depthStoreOp = wgpu::StoreOp::Store;
			depth.depthClearValue = 1.0f;
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneShadow";
			passDesc.depthStencilAttachment = &depth;
			static constexpr std::array<const char*, shadow_slots> shadow_names{ "GPU ms: 3D shadows near", "GPU ms: 3D shadows mid",
				"GPU ms: 3D shadows far", "GPU ms: 3D shadows old near", "GPU ms: 3D shadows old mid", "GPU ms: 3D shadows old far" };
			passDesc.timestampWrites = shadows ? timing(shadow_names[slot]) : nullptr;
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			if (shadows)
				for (auto* layer : m_layers)
					layer->draw_shadow(pass, frame, { .viewProjection = frameData.shadowMatrices[slot], .index = slot % shadow_cascades,
						.slot = slot, .casters = casters });
			pass.End();
		} };
		const auto slots{ blending ? shadow_slots : shadow_cascades };
		for (std::uint32_t slot{}; slot < slots; ++slot)
		{
			if (!shadows)
			{
				if (slot < shadow_cascades) view.shadowDrawn[slot] = false;
				view.movingDrawn[slot] = false;
				shadow_pass(view.shadowLayers[slot], true, slot, ShadowCasters::All);
				continue;
			}
			// A newer cascade whose box holds and has no still change inside it keeps its still map, apart from now and then.
			// The older direction's are kept in place while they are being blended (in the main view), else drawn each frame.
			// (A still change outside a cascade's box cannot be in its map: chunks streaming in far off leave it be.)
			bool stillChangedHere{ false };
			if (changes.stillChanged)
				for (const auto* layer : m_layers)
					stillChangedHere = stillChangedHere || layer->still_changed_in(frame, frameData.shadowMatrices[slot]);
			bool redrawStill{ true };
			if (slot < shadow_cascades)
			{
				static constexpr std::array<std::uint32_t, shadow_cascades> periods{ 1, 4, 8 };
				const bool unchanged{ keptBox[slot] && !stillChangedHere };
				redrawStill = !(unchanged && ++view.shadowAge[slot] < periods[slot]);
				if (redrawStill)
				{
					view.shadowAge[slot] = 0;
					// Redrawn in a box that holds, it keeps the matrix it had (moved to here); else the new box's.
					if (!keptBox[slot])
					{
						view.shadowDrawn[slot] = true;
						view.drawnShadowMatrices[slot] = cascades[slot];
						view.drawnShadowCamera[slot] = camera.position;
						view.drawnShadowBoxes[slot] = cascadeBoxes[slot];
						view.drawnShadowSun[slot] = shadowSun;
					}
				}
			}
			else
				redrawStill = !olderInPlace || stillChangedHere;
			// Nothing to do when the map in use is still the kept one.
			if (!redrawStill && !changes.moving && !view.movingDrawn[slot]) continue;
			if (redrawStill)
				shadow_pass(view.stillShadowLayers[slot], true, slot, ShadowCasters::Still);
			wgpu::TexelCopyTextureInfo source{}, destination{};
			source.texture = view.stillShadowMap;
			source.origin.z = slot;
			destination.texture = view.shadowMap;
			destination.origin.z = slot;
			const wgpu::Extent3D size{ view.shadowResolution, view.shadowResolution, 1 };
			encoder.CopyTextureToTexture(&source, &destination, &size);
			view.movingDrawn[slot] = changes.moving;
			if (changes.moving)
				shadow_pass(view.shadowLayers[slot], false, slot, ShadowCasters::Moving);
		}
		// The light's colour through translucent casters, every frame while there are any (they are few, and may move).
		const bool tinted{ shadows && changes.tinted };
		if (tinted)
			for (std::uint32_t slot{}; slot < shadow_cascades; ++slot)
			{
				ZoneScopedN("SceneRenderer::shadow-tint-pass");
				const auto target{ attachment(view.shadowTintLayers[slot], true, { 1.0, 1.0, 1.0, 1.0 }) };
				wgpu::RenderPassDescriptor passDesc{};
				passDesc.label = "SceneShadowTint";
				passDesc.colorAttachmentCount = 1;
				passDesc.colorAttachments = &target;
				passDesc.timestampWrites = timing("GPU ms: 3D shadow tint");
				auto pass{ encoder.BeginRenderPass(&passDesc) };
				for (auto* layer : m_layers)
					layer->draw_shadow_tint(pass, frame, { .viewProjection = frameData.shadowMatrices[slot], .index = slot, .slot = slot,
						.casters = ShadowCasters::All });
				pass.End();
			}
		const glm::vec4 shadowTint{ tinted ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };
		m_queue.WriteBuffer(view.frameBuffer, offsetof(FrameGpu, shadowTint), &shadowTint, sizeof(shadowTint));

		// Shadowed point lights: a cube of maps each. What holds still is kept while the light stays put (redrawn when it
		// changes, at most every few frames, and now and then anyway); what moves near it is drawn over a copy each frame.
		{
			std::array<glm::mat4, point_shadow_layers> faceMatrices{};
			const auto shadowSlots{ std::min(m_pointShadowSlots, max_shadowed_point_lights) };
			bool anyShadowed{ false };
			std::uint32_t backgroundRedraws{};
			constexpr std::uint32_t max_background_redraws{ 4 };
			for (std::uint32_t slot{}; slot < shadowSlots; ++slot)
			{
				const auto* light{ shadowedLights[slot] };
				if (light == nullptr) continue;
				anyShadowed = true;
				const glm::vec3 centre{ light->position - camera.position };
				const float near{ light->shadowNear }, radius{ light->radius };
				for (std::uint32_t face{}; face < 6; ++face) faceMatrices[slot * 6 + face] = point_face_matrix(centre, face, near, radius);
				auto& state{ view.pointSlots[slot] };
				const bool moved{ !state.valid || state.position != light->position || state.radius != radius || state.near != near };
				bool stillNear{ false };
				if (changes.stillChanged && !moved)
					for (const auto* layer : m_layers)
						stillNear = stillNear || layer->still_changed_near(frame, centre, radius);
				// Stagger periodic refreshes across slots and cap non-urgent redraws per frame so many slots never spike together.
				const bool aged{ state.age >= 240u + slot * 7u };
				const bool wantBackground{ stillNear || aged };
				const bool doBackground{ wantBackground && backgroundRedraws < max_background_redraws };
				const bool redrawStill{ moved || doBackground };
				if (!moved && doBackground) ++backgroundRedraws;
				bool movingNear{ false };
				if (changes.moving)
					for (const auto* layer : m_layers)
						movingNear = movingNear || layer->moving_casters_near(frame, centre, radius);
				const auto point_pass{ [&](const wgpu::TextureView& target, bool clear, std::uint32_t face, ShadowCasters casters)
				{
					ZoneScopedN("SceneRenderer::point-shadow-pass");
					wgpu::RenderPassDepthStencilAttachment depth{};
					depth.view = target;
					depth.depthLoadOp = clear ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load;
					depth.depthStoreOp = wgpu::StoreOp::Store;
					depth.depthClearValue = 1.0f;
					wgpu::RenderPassDescriptor passDesc{};
					passDesc.label = "ScenePointShadow";
					passDesc.depthStencilAttachment = &depth;
					passDesc.timestampWrites = timing("GPU ms: 3D point light shadows");
					auto pass{ encoder.BeginRenderPass(&passDesc) };
					for (auto* layer : m_layers)
						layer->draw_shadow(pass, frame, { .viewProjection = faceMatrices[slot * 6 + face], .index = slot,
							.slot = shadow_slots + slot * 6 + face, .casters = casters, .source = ShadowSource::Point, .light = { centre, radius } });
					pass.End();
				} };
				if (redrawStill)
				{
					for (std::uint32_t face{}; face < 6; ++face) point_pass(view.pointStillLayers[slot * 6 + face], true, face, ShadowCasters::Still);
					state = { .position = light->position, .radius = radius, .near = near, .valid = true, .movingDrawn = state.movingDrawn, .age = 0 };
				}
				else
					++state.age;
				if (redrawStill || movingNear || state.movingDrawn)
				{
					wgpu::TexelCopyTextureInfo source{}, destination{};
					source.texture = view.pointStillMap;
					source.origin.z = slot * 6;
					destination.texture = view.pointShadowMap;
					destination.origin.z = slot * 6;
					const wgpu::Extent3D size{ point_shadow_resolution, point_shadow_resolution, 6 };
					encoder.CopyTextureToTexture(&source, &destination, &size);
					if (movingNear)
						for (std::uint32_t face{}; face < 6; ++face) point_pass(view.pointShadowLayers[slot * 6 + face], false, face, ShadowCasters::Moving);
					state.movingDrawn = movingNear;
				}
			}
			if (anyShadowed)
				m_queue.WriteBuffer(view.pointShadowMatrices, 0, faceMatrices.data(), sizeof(glm::mat4) * shadowSlots * 6);
		}
		if (keepOlder)
		{
			if (blending && !olderInPlace)
			{
				view.olderShadowMatrices = olderCascades;
				view.olderShadowCamera = camera.position;
				view.olderShadowsValid = true;
			}
			else if (!blending)
				view.olderShadowsValid = false;
		}
		// (The maps drawn: the kept ones' matrices, moved to here.)
		view.lastShadowMatrices = inUse;
		view.lastShadowCamera = camera.position;
		view.lastShadowsValid = shadows;

		const bool depthFirst{ std::ranges::any_of(m_layers, [&](const auto* layer) { return layer->has_depth(frame); }) };
		if (depthFirst)
		{
			ZoneScopedN("SceneRenderer::depth-pass");
			wgpu::RenderPassDepthStencilAttachment depth{};
			depth.view = view.depthView;
			depth.depthLoadOp = wgpu::LoadOp::Clear;
			depth.depthStoreOp = wgpu::StoreOp::Store;
			depth.depthClearValue = 0.0f;
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "Scene3DDepth";
			passDesc.depthStencilAttachment = &depth;
			passDesc.timestampWrites = timing("GPU ms: 3D depth");
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			for (auto* layer : m_layers)
				layer->draw_depth(pass, frame);
			pass.End();
			for (auto* layer : m_layers)
				layer->after_depth(encoder, frame, view.depthView);
		}
		{
			ZoneScopedN("SceneRenderer::opaque-pass");
			const std::array colours{ attachment(view.hdrView, true), attachment(view.surfaceView, true, { 0.5, 0.5, 1.0, 0.0 }),
				attachment(view.motionView, true, { 0.0, 0.0, 1.0, 0.0 }) };
			wgpu::RenderPassDepthStencilAttachment depth{};
			depth.view = view.depthView;
			depth.depthLoadOp = depthFirst ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear;
			depth.depthStoreOp = wgpu::StoreOp::Store;
			depth.depthClearValue = 0.0f;
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "Scene3D";
			passDesc.colorAttachmentCount = colours.size();
			passDesc.colorAttachments = colours.data();
			passDesc.depthStencilAttachment = &depth;
			passDesc.timestampWrites = timing("GPU ms: scene 3D");
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			for (auto* layer : m_layers)
				layer->draw_opaque(pass, frame);
			pass.SetPipeline(m_skyPipeline);
			pass.SetBindGroup(0, view.frameGroup);
			pass.Draw(3);
			pass.End();
		}

		if (env.ambientOcclusion)
		{
			ZoneScopedN("SceneRenderer::ssao");
			const auto colour{ attachment(view.hdrView, false) };
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneSsao";
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &colour;
			passDesc.timestampWrites = timing("GPU ms: 3D ssao");
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			pass.SetPipeline(m_ssaoPipeline);
			pass.SetBindGroup(0, view.frameGroup);
			pass.SetBindGroup(1, view.reflectGroup);
			pass.SetBindGroup(2, view.sceneInputsGroup);
			pass.Draw(3);
			pass.End();
		}

		if (cloudsOn)
		{
			ZoneScopedN("SceneRenderer::clouds");
			const auto written{ view.cloudHistoryIndex };
			{
				const std::array cloudAttachments{ attachment(view.cloudImageView, true, { 0.0, 0.0, 0.0, 0.0 }),
					attachment(view.cloudImageDepthView, true, { 0.0, 0.0, 0.0, 0.0 }) };
				wgpu::RenderPassDescriptor passDesc{};
				passDesc.label = "SceneClouds";
				passDesc.colorAttachmentCount = cloudAttachments.size();
				passDesc.colorAttachments = cloudAttachments.data();
				passDesc.timestampWrites = timing("GPU ms: 3D clouds");
				auto pass{ encoder.BeginRenderPass(&passDesc) };
				pass.SetPipeline(m_cloudPipeline);
				pass.SetBindGroup(0, view.frameGroup);
				pass.SetBindGroup(1, view.cloudGroup);
				pass.Draw(3);
				pass.End();
			}
			// Blend with last frame's clouds into the other history image.
			{
				const std::array resolved{ attachment(view.cloudHistoryViews[written], true, { 0.0, 0.0, 0.0, 0.0 }),
					attachment(view.cloudDepthHistoryViews[written], true, { 0.0, 0.0, 0.0, 0.0 }) };
				wgpu::RenderPassDescriptor passDesc{};
				passDesc.label = "SceneCloudResolve";
				passDesc.colorAttachmentCount = resolved.size();
				passDesc.colorAttachments = resolved.data();
				passDesc.timestampWrites = timing("GPU ms: 3D cloud resolve");
				auto pass{ encoder.BeginRenderPass(&passDesc) };
				pass.SetPipeline(m_cloudResolvePipeline);
				pass.SetBindGroup(0, view.frameGroup);
				pass.SetBindGroup(1, view.cloudResolveGroups[written]);
				pass.Draw(3);
				pass.End();
			}
			view.cloudHistoryIndex = 1 - written;
			view.cloudHistoryValid = true;
			const std::array colours{ attachment(view.hdrView, false), attachment(view.cloudLayerView, true, { 0.0, 0.0, 0.0, 0.0 }) };
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneCloudUpsample";
			passDesc.colorAttachmentCount = colours.size();
			passDesc.colorAttachments = colours.data();
			passDesc.timestampWrites = timing("GPU ms: 3D cloud upsample");
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			pass.SetPipeline(m_cloudUpsamplePipeline);
			pass.SetBindGroup(0, view.frameGroup);
			pass.SetBindGroup(1, view.cloudUpsampleGroups[written]);
			pass.Draw(3);
			pass.End();
		}

		wgpu::TexelCopyTextureInfo copySource{};
		copySource.texture = view.hdr;
		wgpu::TexelCopyTextureInfo copyDestination{};
		copyDestination.texture = view.sceneColour;
		const wgpu::Extent3D copySize{ width, height, 1 };
		if (env.reflections)
		{
			ZoneScopedN("SceneRenderer::reflections");
			encoder.CopyTextureToTexture(&copySource, &copyDestination, &copySize);
			const auto colour{ attachment(view.hdrView, false) };
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneReflections";
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &colour;
			passDesc.timestampWrites = timing("GPU ms: 3D reflections");
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			pass.SetPipeline(m_reflectPipeline);
			pass.SetBindGroup(0, view.frameGroup);
			pass.SetBindGroup(1, view.reflectGroup);
			pass.SetBindGroup(2, view.sceneInputsGroup);
			pass.Draw(3);
			pass.End();
		}

		{
			ZoneScopedN("SceneRenderer::translucent-pass");
			// What translucent surfaces see through and refract.
			encoder.CopyTextureToTexture(&copySource, &copyDestination, &copySize);
			const auto colour{ attachment(view.hdrView, false) };
			wgpu::RenderPassDepthStencilAttachment depth{};
			depth.view = view.depthView;
			depth.depthReadOnly = true;
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneTranslucent";
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &colour;
			passDesc.depthStencilAttachment = &depth;
			passDesc.timestampWrites = timing("GPU ms: 3D translucent");
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			for (auto* layer : m_layers)
				layer->draw_translucent(pass, frame);
			pass.End();
		}

		if (precip > 0.001f || (lightning > 0.001f && env.lightningSeed != 0))
		{
			ZoneScopedN("SceneRenderer::weather");
			const auto colour{ attachment(view.hdrView, false) };
			wgpu::RenderPassDepthStencilAttachment depth{};
			depth.view = view.depthView;
			depth.depthReadOnly = true;
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneWeather";
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &colour;
			passDesc.depthStencilAttachment = &depth;
			passDesc.timestampWrites = timing("GPU ms: 3D weather");
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			if (precip > 0.001f)
			{
				const auto instances{ std::max<std::uint32_t>(1, static_cast<std::uint32_t>(static_cast<float>(s_precipitation_particles) * precip)) };
				pass.SetPipeline(m_precipPipeline);
				pass.SetBindGroup(0, view.frameGroup);
				pass.Draw(6, instances);
				// (With a snow map, rain may fall near the camera while snow falls on it: the splashes go by the map.)
				const float rain{ precip * (m_precipSnowActive ? 1.0f : 1.0f - std::clamp(env.precipitationSnow, 0.0f, 1.0f)) };
				if (rain > 0.005f && m_precipCoverActive)
				{
					const auto splashCount{ std::max<std::uint32_t>(1, static_cast<std::uint32_t>(static_cast<float>(s_rain_splashes) * rain)) };
					pass.SetPipeline(m_splashPipeline);
					pass.SetBindGroup(0, view.frameGroup);
					pass.Draw(30, splashCount);
				}
			}
			if (lightning > 0.001f && env.lightningSeed != 0)
			{
				pass.SetPipeline(m_lightningPipeline);
				pass.SetBindGroup(0, view.frameGroup);
				pass.Draw(6, 62);
			}
			pass.End();
		}

		if (env.lightShafts > 0.0f && env.fogDensity > 0.0f && (shadows || env.twilight > 0.01f))
		{
			ZoneScopedN("SceneRenderer::light-shafts");
			{
				const auto colour{ attachment(view.shaftImageView, true, { 0.0, 0.0, 0.0, 0.0 }) };
				wgpu::RenderPassDescriptor passDesc{};
				passDesc.label = "SceneLightShafts";
				passDesc.colorAttachmentCount = 1;
				passDesc.colorAttachments = &colour;
				passDesc.timestampWrites = timing("GPU ms: 3D light shafts");
				auto pass{ encoder.BeginRenderPass(&passDesc) };
				if (taa && view.frameIndex % 1024 != 0)
				{
					// A quarter of the pixels each frame, into a corner of the image (shaft_stride in scene_common.wgsl).
					const auto quarter{ [&](std::uint32_t full) { return (std::max(full / view.divisor, 1u) + 1) / 2; } };
					pass.SetViewport(0.0f, 0.0f, static_cast<float>(quarter(width)), static_cast<float>(quarter(height)), 0.0f, 1.0f);
				}
				pass.SetPipeline(m_volumePipeline);
				pass.SetBindGroup(0, view.frameGroup);
				pass.SetBindGroup(1, view.volumeGroup);
				pass.Draw(3);
				pass.End();
			}
			const auto colour{ attachment(view.hdrView, false) };
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneShaftUpsample";
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &colour;
			passDesc.timestampWrites = timing("GPU ms: 3D shaft upsample");
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			pass.SetPipeline(m_shaftUpsamplePipeline);
			pass.SetBindGroup(0, view.frameGroup);
			pass.SetBindGroup(1, view.shaftUpsampleGroup);
			pass.Draw(3);
			pass.End();
		}

		post_process(encoder, view, delta);

		view.previousViewProjection = unjitteredViewProjection;
		view.previousPosition = camera.position;
		view.hasPrevious = true;
		view.lastTime = time;
		++view.frameIndex;
	}

	void SceneRenderer::post_process(wgpu::CommandEncoder& encoder, ViewTargets& view, double delta)
	{
		ZoneScopedN("SceneRenderer::post-process");
		const auto& env{ m_environment };
		const auto& tonemap{ env.tonemap };
		view.output = 0;

		if (env.temporalAntiAliasing)
		{
			const auto index{ view.historyIndex };
			const TaaGpu data{ .width = static_cast<float>(view.width), .height = static_cast<float>(view.height),
				.history = view.historyValid ? 1.0f : 0.0f, .blend = s_taa_blend,
				.nearPlane = m_camera.nearPlane, .uncovering = view.stillFrames < 8 ? 1.0f : 0.0f, .unused = {} };
			m_queue.WriteBuffer(view.taaBuffer, 0, &data, sizeof(data));
			const auto colour{ attachment(view.historyViews[index], true) };
			wgpu::RenderPassDescriptor passDesc{};
			passDesc.label = "SceneTaa";
			passDesc.colorAttachmentCount = 1;
			passDesc.colorAttachments = &colour;
			passDesc.timestampWrites = timing("GPU ms: 3D anti-aliasing");
			auto pass{ encoder.BeginRenderPass(&passDesc) };
			pass.SetPipeline(m_taaPipeline);
			pass.SetBindGroup(0, view.taaGroups[index]);
			pass.Draw(3);
			pass.End();
			view.output = 1 + index;
			view.historyIndex = 1 - index;
			view.historyValid = true;
		}
		else
			view.historyValid = false;

		{
			const ExposureSettingsGpu settings{ .minLog = s_histogram_min_log, .logRange = s_histogram_log_range,
				.key = std::max(tonemap.exposureKey, 1e-4f), .minExposure = std::exp2(tonemap.autoExposureMin),
				.maxExposure = std::exp2(std::max(tonemap.autoExposureMax, tonemap.autoExposureMin)), .brighten = tonemap.adaptBrighten,
				.darken = tonemap.adaptDarken, .delta = static_cast<float>(delta), .enabled = tonemap.autoExposure ? 1.0f : 0.0f, .pad = {} };
			m_queue.WriteBuffer(view.exposureSettings, 0, &settings, sizeof(settings));
			encoder.ClearBuffer(view.histogram);
			wgpu::ComputePassDescriptor passDesc{};
			passDesc.label = "SceneExposure";
			passDesc.timestampWrites = timing("GPU ms: 3D exposure");
			auto pass{ encoder.BeginComputePass(&passDesc) };
			pass.SetBindGroup(0, view.exposureGroups[view.output]);
			if (tonemap.autoExposure)
			{
				pass.SetPipeline(m_histogramPipeline);
				pass.DispatchWorkgroups((view.width + 63) / 64, (view.height + 63) / 64);
			}
			pass.SetPipeline(m_averagePipeline);
			pass.DispatchWorkgroups(1);
			pass.End();
		}

		if (tonemap.bloom && tonemap.bloomStrength > 0.0f && !view.bloomViews.empty())
		{
			ZoneScopedN("SceneRenderer::bloom");
			const auto levels{ view.bloomViews.size() };
			const auto run{ [&](const wgpu::TextureView& target, bool clear, const wgpu::RenderPipeline& pipeline, const wgpu::BindGroup& group,
				const char* category)
			{
				const auto colour{ attachment(target, clear) };
				wgpu::RenderPassDescriptor passDesc{};
				passDesc.label = "SceneBloom";
				passDesc.colorAttachmentCount = 1;
				passDesc.colorAttachments = &colour;
				passDesc.timestampWrites = timing(category);
				auto pass{ encoder.BeginRenderPass(&passDesc) };
				pass.SetPipeline(pipeline);
				pass.SetBindGroup(0, group);
				pass.Draw(3);
				pass.End();
			} };
			run(view.bloomViews[0], true, m_bloomFirstPipeline, view.bloomFirstGroups[view.output], "GPU ms: 3D bloom");
			for (std::size_t level{ 1 }; level < levels; ++level)
				run(view.bloomViews[level], true, m_bloomDownPipeline, view.bloomDownGroups[level - 1], "GPU ms: 3D bloom");
			for (std::size_t level{ levels - 1 }; level > 0; --level)
				run(view.bloomViews[level - 1], false, m_bloomUpPipeline, view.bloomUpGroups[level - 1], "GPU ms: 3D bloom");
		}
	}

	void SceneRenderer::tonemap_view(wgpu::CommandEncoder& encoder, ViewTargets& view, const wgpu::TextureView& target,
		wgpu::TextureFormat targetFormat, std::uint32_t targetSamples, std::uint32_t targetWidth, std::uint32_t targetHeight, bool whole,
		std::int32_t x, std::int32_t y)
	{
		ZoneScopedN("SceneRenderer::tonemap-pass");
		const auto& tonemap{ m_environment.tonemap };
		const bool bloom{ tonemap.bloom && tonemap.bloomStrength > 0.0f && !view.bloomViews.empty() };
		const TonemapGpu tonemapData{
			.op = static_cast<std::uint32_t>(tonemap.op),
			.encodeSrgb = is_srgb(targetFormat) ? 0u : 1u,
			.exposure = std::exp2(tonemap.exposure),
			.white = std::max(tonemap.white, 0.01f),
			.contrast = tonemap.contrast,
			.saturation = tonemap.saturation,
			.offsetX = static_cast<float>(x),
			.offsetY = static_cast<float>(y),
			.width = static_cast<float>(view.width),
			.height = static_cast<float>(view.height),
			.bloom = bloom ? std::clamp(tonemap.bloomStrength, 0.0f, 1.0f) : 0.0f,
			.bloomLevels = static_cast<float>(std::max<std::size_t>(view.bloomViews.size(), 1)),
			.outputWidth = whole ? static_cast<float>(targetWidth) : static_cast<float>(view.width),
			.outputHeight = whole ? static_cast<float>(targetHeight) : static_cast<float>(view.height),
		};
		m_queue.WriteBuffer(view.tonemapBuffer, 0, &tonemapData, sizeof(tonemapData));

		const auto colour{ attachment(target, whole) };
		wgpu::RenderPassDescriptor passDesc{};
		passDesc.label = whole ? "SceneTonemap" : "SceneInsetTonemap";
		passDesc.colorAttachmentCount = 1;
		passDesc.colorAttachments = &colour;
		passDesc.timestampWrites = whole ? timing("GPU ms: tonemap") : nullptr;
		auto pass{ encoder.BeginRenderPass(&passDesc) };
		pass.SetPipeline(tonemap_pipeline(targetFormat, targetSamples));
		pass.SetBindGroup(0, view.tonemapGroups[view.output]);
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
