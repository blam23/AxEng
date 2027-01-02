#include "microvoxel_renderer.h"

#include "axeng/core/gpu_wait.h"

#include <glm/gtc/constants.hpp>
#include <tracy/Tracy.hpp>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

namespace
{
	constexpr unsigned char s_common[] = {
#embed "mv_common.wgsl"
	};
	constexpr unsigned char s_part_shader[] = {
#embed "mv_parts.wgsl"
	};
	constexpr unsigned char s_splat_shader[] = {
#embed "mv_splat.wgsl"
	};
	constexpr unsigned char s_particle_shader[] = {
#embed "mv_particles.wgsl"
	};
	constexpr unsigned char s_face_shader[] = {
#embed "mv_faces.wgsl"
	};
	constexpr unsigned char s_pixel_shader[] = {
#embed "mv_pixels.wgsl"
	};
	constexpr unsigned char s_mark_shader[] = {
#embed "mv_marks.wgsl"
	};
	constexpr unsigned char s_steady_shader[] = {
#embed "mv_steady.wgsl"
	};
	constexpr unsigned char s_gather_shader[] = {
#embed "mv_gather.wgsl"
	};
	constexpr unsigned char s_lens_shader[] = {
#embed "mv_lens.wgsl"
	};
	constexpr unsigned char s_measure_shader[] = {
#embed "mv_measure.wgsl"
	};
	constexpr unsigned char s_sky_shader[] = {
#embed "mv_sky.wgsl"
	};
	constexpr unsigned char s_flat_sky_shader[] = {
#embed "mv_flat_sky.wgsl"
	};
	constexpr unsigned char s_cloud_shader[] = {
#embed "mv_clouds.wgsl"
	};
	constexpr unsigned char s_cloud_noise_shader[] = {
#embed "../render3d/scene_cloud_noise.wgsl"
	};
	// The sky where nothing else is, and how much of what is beyond it shows.
	constexpr std::string_view s_flat_sky_seen{ R"(
fn seen_sky(d: vec3f, pixel: vec2u) -> vec4f
{
	// Mirrors look steeply up and need no more than what is overhead. Here it goes on to the horizon, where it all draws together.
	let far = d.xz * (9.0 / (max(d.y, 0.0) + 0.06));
	let shifted = frame.camera.xyz - vec3f(frame.forward.w, 0.0, frame.previousCamera.w) + vec3f(1.0, 0.0, 1.0) * (far - d.xz / max(d.y, 0.25) * 9.0).xxy * frame.sunColour.w;
	return vec4f(mix(frame.skyHorizon.rgb, mirrored_sky(shifted, d), smoothstep(0.0, 0.16, d.y)), 1.0);
}
)" };
	// Where something was in the last picture, given the way to it from where the camera was.
	constexpr std::string_view s_still_view{ R"(
fn place_before(before: vec3f) -> vec2f
{
	return vec2f(dot(before, frame.right.xyz) / frame.previousTangents.x, dot(before, frame.up.xyz) / frame.previousTangents.y)
		/ dot(before, frame.forward.xyz);
}
)" };
	constexpr std::string_view s_turning_view{ R"(
struct Axes { forward: vec4f, right: vec4f, up: vec4f };
@group(2) @binding(0) var<uniform> previousAxes: Axes;
fn place_before(before: vec3f) -> vec2f
{
	let away = dot(before, previousAxes.forward.xyz);
	// Nowhere in it, if it was behind.
	if (away <= 0.0) { return vec2f(1e3); }
	return vec2f(dot(before, previousAxes.right.xyz) / frame.previousTangents.x, dot(before, previousAxes.up.xyz) / frame.previousTangents.y) / away;
}
)" };
	constexpr unsigned char s_tilt_shader[] = {
#embed "mv_tilt.wgsl"
	};
	constexpr unsigned char s_warp_shader[] = {
#embed "mv_warp.wgsl"
	};
	constexpr unsigned char s_bloom_shader[] = {
#embed "../render3d/scene_bloom.wgsl"
	};
	constexpr unsigned char s_tonemap_shader[] = {
#embed "../render3d/scene_tonemap.wgsl"
	};

	constexpr std::string_view s_category{ "Microvoxel" };
	constexpr auto s_hdr{ wgpu::TextureFormat::RGBA16Float };
	constexpr glm::ivec3 s_mover_cells{ 320, 64, 320 };
	constexpr std::uint64_t s_mover_words{ 217600 }, s_mover_colours{ 320ull * 64 * 320 };
	constexpr std::uint32_t s_light_cell_words{ 32 }, s_mark_cell_words{ 24 };
	constexpr std::size_t s_max_edits{ 8 };
	constexpr std::uint32_t s_edit_frames{ 24 };

	// struct Frame in mv_common.wgsl.
	struct FrameGpu
	{
		glm::vec4 camera, forward, right, up, previousCamera, previousTangents, jitter, sun, sunColour, skyTop, skyHorizon,
			background, cut, fog;
		glm::uvec4 volume;
		glm::ivec4 movers;
		glm::uvec4 size, lightGrid, table;
		glm::vec4 limits;
		std::array<glm::vec4, s_max_edits> edits;
		std::array<glm::vec4, 3> cuts;
		glm::vec4 finish;
		std::array<glm::vec4, 32> styles;
		glm::vec4 weather;
		std::array<glm::vec4, 16> shocks;
		std::array<glm::vec4, 8> openings;
		glm::vec4 tilt, tiltDepth;
		glm::vec4 maskOrigin;
		glm::uvec4 maskSize;
		std::array<glm::uvec4, 128> maskHeights;
		glm::vec4 maskSection, maskLight;
		std::array<glm::vec4, ax::microvoxel::Renderer::max_wakes> wakes;
		glm::vec4 shadowTint, highlightTint;
	};
	static_assert(sizeof(FrameGpu) == 241 * 16);

	struct MarkGpu
	{
		glm::vec4 centre, way, colour;
		glm::uvec4 look;
	};

	struct PartGpu
	{
		glm::vec4 row0, row1, row2;
		glm::uvec4 info;
	};

	struct ParticleGpu
	{
		glm::vec4 position, velocity;
		glm::uvec4 info;
	};

	struct LightGpu
	{
		glm::vec4 position, colour;
	};

	// struct Tonemap in scene_tonemap.wgsl.
	struct TonemapGpu
	{
		std::uint32_t op, encodeSrgb;
		float exposure, white, contrast, saturation, offsetX, offsetY, width, height, bloom, bloomLevels, outputWidth, outputHeight;
		std::array<float, 2> pad;
	};
	static_assert(sizeof(TonemapGpu) == 64);

	template <std::size_t N>
	std::string_view text(const unsigned char (&data)[N])
	{
		return { reinterpret_cast<const char*>(data), N };
	}

	wgpu::ShaderModule create_shader(const wgpu::Device& device, std::string_view source, std::string_view label)
	{
		wgpu::ShaderSourceWGSL wgsl{};
		wgsl.code = { source.data(), source.size() };
		wgpu::ShaderModuleDescriptor descriptor{};
		descriptor.nextInChain = &wgsl;
		descriptor.label = label;
		return device.CreateShaderModule(&descriptor);
	}

	wgpu::ComputePipeline create_compute(const wgpu::Device& device, const wgpu::ShaderModule& shader, const wgpu::PipelineLayout& layout, const char* entry, const char* label)
	{
		wgpu::ComputePipelineDescriptor descriptor{};
		descriptor.label = label;
		descriptor.layout = layout;
		descriptor.compute.module = shader;
		descriptor.compute.entryPoint = entry;
		return device.CreateComputePipeline(&descriptor);
	}

	std::string joined(std::initializer_list<std::string_view> parts)
	{
		std::string source;
		for (const auto part : parts) source += part;
		return source;
	}

	using Entry = wgpu::BindGroupLayoutEntry;

	Entry buffer_entry(std::uint32_t binding, wgpu::BufferBindingType type, wgpu::ShaderStage visibility = wgpu::ShaderStage::Compute)
	{
		Entry entry{};
		entry.binding = binding;
		entry.visibility = visibility;
		entry.buffer.type = type;
		return entry;
	}

	Entry texture_entry(std::uint32_t binding, wgpu::TextureSampleType type, wgpu::ShaderStage visibility = wgpu::ShaderStage::Compute)
	{
		Entry entry{};
		entry.binding = binding;
		entry.visibility = visibility;
		entry.texture.sampleType = type;
		entry.texture.viewDimension = wgpu::TextureViewDimension::e2D;
		return entry;
	}

	Entry storage_entry(std::uint32_t binding, wgpu::TextureFormat format)
	{
		Entry entry{};
		entry.binding = binding;
		entry.visibility = wgpu::ShaderStage::Compute;
		entry.storageTexture.access = wgpu::StorageTextureAccess::WriteOnly;
		entry.storageTexture.format = format;
		entry.storageTexture.viewDimension = wgpu::TextureViewDimension::e2D;
		return entry;
	}

	Entry sampler_entry(std::uint32_t binding, wgpu::ShaderStage visibility = wgpu::ShaderStage::Compute)
	{
		Entry entry{};
		entry.binding = binding;
		entry.visibility = visibility;
		entry.sampler.type = wgpu::SamplerBindingType::Filtering;
		return entry;
	}

	wgpu::BindGroupLayout create_layout(const wgpu::Device& device, std::string_view label, std::initializer_list<Entry> entries)
	{
		wgpu::BindGroupLayoutDescriptor descriptor{};
		descriptor.label = label;
		descriptor.entryCount = entries.size();
		descriptor.entries = entries.begin();
		return device.CreateBindGroupLayout(&descriptor);
	}

	wgpu::PipelineLayout create_pipeline_layout(const wgpu::Device& device, std::initializer_list<wgpu::BindGroupLayout> layouts)
	{
		wgpu::PipelineLayoutDescriptor descriptor{};
		descriptor.bindGroupLayoutCount = layouts.size();
		descriptor.bindGroupLayouts = layouts.begin();
		return device.CreatePipelineLayout(&descriptor);
	}

	wgpu::BindGroupEntry bind(std::uint32_t binding, const wgpu::Buffer& buffer)
	{
		wgpu::BindGroupEntry entry{};
		entry.binding = binding;
		entry.buffer = buffer;
		return entry;
	}

	wgpu::BindGroupEntry bind(std::uint32_t binding, const wgpu::Texture& texture)
	{
		wgpu::BindGroupEntry entry{};
		entry.binding = binding;
		entry.textureView = texture.CreateView();
		return entry;
	}

	wgpu::BindGroupEntry bind(std::uint32_t binding, const wgpu::Sampler& sampler)
	{
		wgpu::BindGroupEntry entry{};
		entry.binding = binding;
		entry.sampler = sampler;
		return entry;
	}

	wgpu::BindGroup create_group(const wgpu::Device& device, const wgpu::BindGroupLayout& layout, std::string_view label,
		std::initializer_list<wgpu::BindGroupEntry> entries)
	{
		wgpu::BindGroupDescriptor descriptor{};
		descriptor.label = label;
		descriptor.layout = layout;
		descriptor.entryCount = entries.size();
		descriptor.entries = entries.begin();
		return device.CreateBindGroup(&descriptor);
	}

	ax::gpu::TrackedBuffer create_buffer(const wgpu::Device& device, std::string_view label, std::uint64_t bytes, wgpu::BufferUsage usage)
	{
		wgpu::BufferDescriptor descriptor{};
		descriptor.label = label;
		descriptor.size = std::max<std::uint64_t>((bytes + 15) & ~15ull, 16);
		descriptor.usage = usage | wgpu::BufferUsage::CopyDst;
		return ax::gpu::create_buffer(device, descriptor, s_category);
	}

	ax::gpu::TrackedTexture create_texture(const wgpu::Device& device, std::string_view label, std::uint32_t width, std::uint32_t height,
		wgpu::TextureFormat format, wgpu::TextureUsage usage)
	{
		wgpu::TextureDescriptor descriptor{};
		descriptor.label = label;
		descriptor.size = { std::max(width, 1u), std::max(height, 1u), 1 };
		descriptor.format = format;
		descriptor.usage = usage | wgpu::TextureUsage::TextureBinding;
		return ax::gpu::create_texture(device, descriptor, s_category);
	}

	float halton(std::uint32_t index, std::uint32_t base)
	{
		float result{}, fraction{ 1.0f };
		for (; index > 0; index /= base)
		{
			fraction /= static_cast<float>(base);
			result += fraction * static_cast<float>(index % base);
		}
		return result;
	}

	bool is_srgb(wgpu::TextureFormat format)
	{
		return format == wgpu::TextureFormat::BGRA8UnormSrgb || format == wgpu::TextureFormat::RGBA8UnormSrgb;
	}

	// 8-bit 2x2x2 octant occupancy mask (4x4x4 sub-bricks) packed into bits 23..30 of GPU grid entries.
	std::uint32_t pack_grid_entry(std::uint32_t entry, std::span<const ax::microvoxel::BrickVolume::Brick> bricks) noexcept
	{
		if (entry == 0u || (entry & ax::microvoxel::BrickVolume::uniform_flag) != 0u) return entry;
		if (entry >= (1u << 23)) return entry;
		const auto& occ{ bricks[entry - 1].occupancy };
		std::uint32_t m00{}, m01{}, m10{}, m11{};
		for (int y{}; y < 4; ++y) { m00 |= occ[y * 2]; m01 |= occ[y * 2 + 1]; }
		for (int y{ 4 }; y < 8; ++y) { m10 |= occ[y * 2]; m11 |= occ[y * 2 + 1]; }
		std::uint32_t mask{};
		if (m00 & 0x0f0f0f0fu) mask |= 1u << 0;
		if (m00 & 0xf0f0f0f0u) mask |= 1u << 1;
		if (m01 & 0x0f0f0f0fu) mask |= 1u << 2;
		if (m01 & 0xf0f0f0f0u) mask |= 1u << 3;
		if (m10 & 0x0f0f0f0fu) mask |= 1u << 4;
		if (m10 & 0xf0f0f0f0u) mask |= 1u << 5;
		if (m11 & 0x0f0f0f0fu) mask |= 1u << 6;
		if (m11 & 0xf0f0f0f0u) mask |= 1u << 7;
		return entry | (mask << 23u);
	}
}

std::optional<float> ax::microvoxel::Settings::HeightMask::cut_from(glm::vec2 column) const noexcept
{
	if (size.x <= 0 || size.y <= 0 || cell <= 0) return std::nullopt;
	const auto place{ (column - glm::vec2{ origin }) / static_cast<float>(cell) - (smooth ? 0.5f : 0.0f) };
	const glm::ivec2 at{ glm::floor(place) };
	const int over{ smooth ? 1 : 0 };
	if (at.x < 0 || at.y < 0 || at.x + over >= size.x || at.y + over >= size.y) return std::nullopt;
	const auto height{ [&](int x, int z) { return static_cast<float>(heights[static_cast<std::size_t>((at.y + z) * max_side + at.x + x)]); } };
	if (!smooth) return height(0, 0) < 65535.0f ? std::optional{ height(0, 0) } : std::nullopt;
	const auto part{ glm::fract(place) };
	return glm::mix(glm::mix(height(0, 0), height(1, 0), part.x), glm::mix(height(0, 1), height(1, 1), part.x), part.y);
}

bool ax::microvoxel::Renderer::init(const wgpu::Device& device, const wgpu::Queue& queue, std::uint32_t faceTableBits)
{
	m_device = device;
	m_queue = queue;
	m_faceCapacity = 1u << std::clamp(faceTableBits, 12u, 22u);

	using enum wgpu::BufferUsage;
	using wgpu::BufferBindingType::ReadOnlyStorage;
	m_frameBuffer = create_buffer(device, "Microvoxel frame", sizeof(FrameGpu), Uniform);
	m_paletteBuffer = create_buffer(device, "Microvoxel palette", sizeof(m_palette), Uniform);
	for (auto& buffer : m_partBuffers) buffer = create_buffer(device, "Microvoxel parts", max_parts * sizeof(PartGpu), Storage);
	m_moverBuffer = create_buffer(device, "Microvoxel movers", (s_mover_words + s_mover_colours) * 4, Storage);
	m_lightBuffer = create_buffer(device, "Microvoxel lights", max_lights * sizeof(LightGpu), Storage);
	m_markBuffer = create_buffer(device, "Microvoxel marks", max_marks * sizeof(MarkGpu), Storage);
	m_checkBuffer = create_buffer(device, "Microvoxel face checks", m_faceCapacity * 4ull, Storage);
	m_keyBuffer = create_buffer(device, "Microvoxel face keys", m_faceCapacity * 16ull, Storage);
	m_faceBuffer = create_buffer(device, "Microvoxel faces", m_faceCapacity * 32ull, Storage);
	m_smoothBuffer = create_buffer(device, "Microvoxel smooth faces", m_faceCapacity * 16ull, Storage);
	m_shadeBuffer = create_buffer(device, "Microvoxel face shades", m_faceCapacity * 16ull, Storage);
	m_visibleBuffer = create_buffer(device, "Microvoxel visible faces", (m_faceCapacity + 8ull) * 4, Storage | CopySrc);
	m_indirectBuffer = create_buffer(device, "Microvoxel dispatch", 16, Indirect);
	m_particleBuffer = create_buffer(device, "Microvoxel particles", max_particles * sizeof(ParticleGpu), Storage);
	m_particleStepBuffer = create_buffer(device, "Microvoxel particle step", 16, Uniform);
	m_tonemapBuffer = create_buffer(device, "Microvoxel tone map", sizeof(TonemapGpu), Uniform);
	m_exposureBuffer = create_buffer(device, "Microvoxel exposure", 16, Storage);
	constexpr std::array<float, 4> exposure{ 1.0f, 1.0f, 1.0f, 0.0f };
	queue.WriteBuffer(m_exposureBuffer, 0, exposure.data(), sizeof exposure);

	wgpu::SamplerDescriptor samplerDescriptor{};
	samplerDescriptor.magFilter = wgpu::FilterMode::Linear;
	samplerDescriptor.minFilter = wgpu::FilterMode::Linear;
	m_sampler = device.CreateSampler(&samplerDescriptor);

	constexpr auto everywhere{ wgpu::ShaderStage::Compute | wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment };
	constexpr auto drawn{ wgpu::ShaderStage::Fragment };
	using Sample = wgpu::TextureSampleType;
	m_sceneLayout = create_layout(device, "Microvoxel scene", { buffer_entry(0, wgpu::BufferBindingType::Uniform, everywhere),
		buffer_entry(1, wgpu::BufferBindingType::Uniform), buffer_entry(2, ReadOnlyStorage), buffer_entry(3, ReadOnlyStorage),
		buffer_entry(4, ReadOnlyStorage), buffer_entry(5, ReadOnlyStorage, everywhere), buffer_entry(6, ReadOnlyStorage, everywhere) });
	m_splatLayout = create_layout(device, "Microvoxel splat", { buffer_entry(0, wgpu::BufferBindingType::Storage) });
	m_particleMoveLayout = create_layout(device, "Microvoxel particles moving", { buffer_entry(0, wgpu::BufferBindingType::Storage), buffer_entry(1, wgpu::BufferBindingType::Uniform) });
	m_particleDrawLayout = create_layout(device, "Microvoxel particles", { buffer_entry(2, ReadOnlyStorage, wgpu::ShaderStage::Vertex) });
	m_particleMoveGroup = create_group(device, m_particleMoveLayout, "Microvoxel particles moving", { bind(0, m_particleBuffer), bind(1, m_particleStepBuffer) });
	m_particleDrawGroup = create_group(device, m_particleDrawLayout, "Microvoxel particles", { bind(2, m_particleBuffer) });
	m_faceLayout = create_layout(device, "Microvoxel faces", { buffer_entry(0, ReadOnlyStorage), buffer_entry(1, ReadOnlyStorage),
		buffer_entry(2, ReadOnlyStorage), buffer_entry(3, wgpu::BufferBindingType::Storage), buffer_entry(4, wgpu::BufferBindingType::Storage),
		buffer_entry(5, wgpu::BufferBindingType::Storage), buffer_entry(8, wgpu::BufferBindingType::Storage),
		buffer_entry(11, wgpu::BufferBindingType::Storage) });
	m_knownLayout = create_layout(device, "Microvoxel known faces", { buffer_entry(0, ReadOnlyStorage), buffer_entry(1, ReadOnlyStorage),
		buffer_entry(2, ReadOnlyStorage), buffer_entry(4, wgpu::BufferBindingType::Storage), buffer_entry(6, ReadOnlyStorage),
		buffer_entry(7, ReadOnlyStorage), buffer_entry(9, ReadOnlyStorage), buffer_entry(10, wgpu::BufferBindingType::Storage),
		buffer_entry(11, wgpu::BufferBindingType::Storage) });
	m_seeLayout = create_layout(device, "Microvoxel see", { texture_entry(0, Sample::Uint), texture_entry(1, Sample::Depth),
		storage_entry(2, wgpu::TextureFormat::RG32Uint), storage_entry(3, wgpu::TextureFormat::R32Float),
		storage_entry(12, wgpu::TextureFormat::R32Uint) });
	m_collectLayout = create_layout(device, "Microvoxel collect", { texture_entry(4, Sample::Uint) });
	m_scatterLayout = create_layout(device, "Microvoxel scatter", { texture_entry(5, Sample::UnfilterableFloat), storage_entry(6, s_hdr) });
	m_composeLayout = create_layout(device, "Microvoxel compose", { texture_entry(4, Sample::Uint), texture_entry(7, Sample::Float),
		texture_entry(5, Sample::UnfilterableFloat), sampler_entry(8), storage_entry(9, s_hdr), buffer_entry(10, ReadOnlyStorage), buffer_entry(11, ReadOnlyStorage),
		texture_entry(13, Sample::Uint) });
	m_steadyLayout = create_layout(device, "Microvoxel steady", { buffer_entry(0, ReadOnlyStorage), texture_entry(1, Sample::Uint),
		texture_entry(2, Sample::UnfilterableFloat), texture_entry(3, Sample::Float), texture_entry(4, Sample::Float), sampler_entry(5),
		storage_entry(6, s_hdr) });
	m_warpLayout = create_layout(device, "Microvoxel warp", { texture_entry(0, Sample::Float), sampler_entry(1), storage_entry(2, s_hdr), texture_entry(3, Sample::Uint) });
	m_tiltLayout = create_layout(device, "Microvoxel tilt-shift", { texture_entry(0, Sample::Float), sampler_entry(1), storage_entry(2, s_hdr), texture_entry(3, Sample::UnfilterableFloat) });
	m_postLayout = create_layout(device, "Microvoxel bloom", { texture_entry(0, Sample::Float, drawn), sampler_entry(1, drawn) });
	m_tonemapLayout = create_layout(device, "Microvoxel tone map", { texture_entry(0, Sample::Float, drawn),
		buffer_entry(1, wgpu::BufferBindingType::Uniform, drawn), texture_entry(2, Sample::Float, drawn), sampler_entry(3, drawn),
		buffer_entry(4, ReadOnlyStorage, drawn) });

	const auto compute{ [&device](const wgpu::ShaderModule& shader, const wgpu::PipelineLayout& layout, const char* entry, const char* timing)
	{
		return ComputePass{ create_compute(device, shader, layout, entry, timing), timing };
	} };
	const auto common{ text(s_common) };
	m_splat = compute(create_shader(device, joined({ common, text(s_splat_shader) }), "Microvoxel splat"),
		create_pipeline_layout(device, { m_sceneLayout, m_splatLayout }), "splat", "GPU ms: mv mover grid");
	const auto pixels{ create_shader(device, joined({ common, text(s_face_shader), text(s_mark_shader), text(s_pixel_shader), text(s_flat_sky_shader) }), "Microvoxel pixels") };
	const auto faceLayout{ create_pipeline_layout(device, { m_sceneLayout, m_faceLayout }) };
	const auto knownLayout{ create_pipeline_layout(device, { m_sceneLayout, m_knownLayout }) };
	const auto seePipelineLayout{ create_pipeline_layout(device, { m_sceneLayout, m_knownLayout, m_seeLayout }) };
	m_see = compute(pixels, seePipelineLayout, "see", "GPU ms: mv world rays");
	m_seeCut = compute(pixels, seePipelineLayout, "see_cut", "GPU ms: mv world rays");
	m_seeBoxCut = compute(pixels, seePipelineLayout, "see_box_cut", "GPU ms: mv world rays");
	m_collect = compute(pixels, create_pipeline_layout(device, { m_sceneLayout, m_faceLayout, m_collectLayout }), "collect", "GPU ms: mv collect faces");
	m_scatter = compute(pixels, create_pipeline_layout(device, { m_sceneLayout, m_knownLayout, m_scatterLayout }), "scatter", "GPU ms: mv fog");
	m_compose = compute(pixels, create_pipeline_layout(device, { m_sceneLayout, m_knownLayout, m_composeLayout }), "compose", "GPU ms: mv compose");
	m_sizeDispatch = compute(pixels, faceLayout, "size_dispatch", "GPU ms: mv collect faces");
	m_light = compute(pixels, knownLayout, "light_faces", "GPU ms: mv light rays");
	m_filterNear = compute(pixels, knownLayout, "filter_near", "GPU ms: mv filter");
	m_filterFar = compute(pixels, knownLayout, "filter_far", "GPU ms: mv filter");
	m_steady = compute(create_shader(device, joined({ common, s_still_view, text(s_steady_shader) }), "Microvoxel steady"),
		create_pipeline_layout(device, { m_sceneLayout, m_steadyLayout }), "steady", "GPU ms: mv anti-aliasing");
	m_warp = compute(create_shader(device, joined({ common, text(s_warp_shader) }), "Microvoxel warp"),
		create_pipeline_layout(device, { m_sceneLayout, m_warpLayout }), "warp", "GPU ms: mv shocks");
	const auto tilt{ create_shader(device, joined({ common, text(s_tilt_shader) }), "Microvoxel tilt-shift") };
	m_tilt = compute(tilt, create_pipeline_layout(device, { m_sceneLayout, m_tiltLayout }), "tilt", "GPU ms: mv tilt-shift");
	m_tiltFill = compute(tilt, create_pipeline_layout(device, { m_sceneLayout, m_tiltLayout }), "fill", "GPU ms: mv tilt-shift");

	{
		const auto shader{ create_shader(device, joined({ common, text(s_part_shader) }), "Microvoxel parts") };
		wgpu::ColorTargetState colour{};
		colour.format = wgpu::TextureFormat::RG32Uint;
		wgpu::FragmentState fragment{};
		fragment.module = shader;
		fragment.entryPoint = "fs_part";
		fragment.targetCount = 1;
		fragment.targets = &colour;
		wgpu::DepthStencilState depth{};
		depth.format = wgpu::TextureFormat::Depth32Float;
		depth.depthWriteEnabled = true;
		depth.depthCompare = wgpu::CompareFunction::Greater;
		wgpu::RenderPipelineDescriptor descriptor{};
		descriptor.label = "Microvoxel parts";
		descriptor.layout = create_pipeline_layout(device, { m_sceneLayout });
		descriptor.vertex.module = shader;
		descriptor.vertex.entryPoint = "vs_part";
		descriptor.primitive.cullMode = wgpu::CullMode::Back;
		descriptor.depthStencil = &depth;
		descriptor.fragment = &fragment;
		m_partPipeline = device.CreateRenderPipeline(&descriptor);

		const auto particles{ create_shader(device, joined({ common, text(s_particle_shader) }), "Microvoxel particles") };
		m_moveParticles = compute(particles, create_pipeline_layout(device, { m_sceneLayout, m_particleMoveLayout }), "move_particles", "GPU ms: mv particles");
		fragment.module = particles;
		fragment.entryPoint = "fs_particle";
		descriptor.label = "Microvoxel particles";
		descriptor.layout = create_pipeline_layout(device, { m_sceneLayout, m_particleDrawLayout });
		descriptor.vertex.module = particles;
		descriptor.vertex.entryPoint = "vs_particle";
		descriptor.primitive.cullMode = wgpu::CullMode::None;
		m_particlePipeline = device.CreateRenderPipeline(&descriptor);
	}
	{
		const auto shader{ create_shader(device, text(s_bloom_shader), "Microvoxel bloom") };
		const auto layout{ create_pipeline_layout(device, { m_postLayout }) };
		const auto make{ [&](const char* entry, bool add)
		{
			wgpu::BlendState blend{};
			blend.color.dstFactor = wgpu::BlendFactor::One;
			blend.alpha.dstFactor = wgpu::BlendFactor::One;
			wgpu::ColorTargetState colour{};
			colour.format = s_hdr;
			if (add) colour.blend = &blend;
			wgpu::FragmentState fragment{};
			fragment.module = shader;
			fragment.entryPoint = entry;
			fragment.targetCount = 1;
			fragment.targets = &colour;
			wgpu::RenderPipelineDescriptor descriptor{};
			descriptor.label = "Microvoxel bloom";
			descriptor.layout = layout;
			descriptor.vertex.module = shader;
			descriptor.vertex.entryPoint = "vs_bloom";
			descriptor.fragment = &fragment;
			return device.CreateRenderPipeline(&descriptor);
		} };
		m_bloomFirst = make("fs_downsample_first", false);
		m_bloomDown = make("fs_downsample", false);
		m_bloomUp = make("fs_upsample", true);
	}
	m_tonemapShader = create_shader(device, text(s_tonemap_shader), "Microvoxel tone map");
	m_tonemapPipelineLayout = create_pipeline_layout(device, { m_tonemapLayout });
	return m_light.pipeline && m_partPipeline && m_steady.pipeline && m_bloomUp;
}

void ax::microvoxel::Renderer::set_material(MaterialId id, const Material& material)
{
	m_palette[id * 4u] = glm::vec4{ material.colour, material.variation };
	m_palette[id * 4u + 1u] = glm::vec4{ material.emission, material.gloss };
	m_palette[id * 4u + 2u] = glm::vec4{ material.ripple, material.shallows == glm::vec3{} ? material.colour : material.shallows };
	m_palette[id * 4u + 3u] = glm::vec4{ material.metal, material.pulse, material.pulseSpeed, std::clamp(material.flow, 0.0f, 1.0f) };
	m_paletteStale = true;
}

std::uint32_t ax::microvoxel::Renderer::add_model(const PartModel& model)
{
	ZoneScopedN("Microvoxel::add_model");
	const auto count{ static_cast<std::size_t>(model.size.x) * model.size.y * model.size.z };
	if (model_count() >= max_models || glm::any(glm::lessThan(model.size, glm::ivec3{ 1 }))
		|| glm::any(glm::greaterThan(model.size, glm::ivec3{ 64 })) || model.voxels.size() != count)
	{
		spdlog::error("Microvoxel model of {}x{}x{} with {} voxels refused", model.size.x, model.size.y, model.size.z, model.voxels.size());
		return 0;
	}
	const auto words{ (count + 31) / 32 + (count + 3) / 4 };
	// The first gap it fits, or the end.
	ModelRange range{ .offset = m_modelData.size(), .words = words };
	const auto gap{ std::ranges::find_if(m_freeRanges, [words](const ModelRange& one) { return one.words >= words; }) };
	if (gap != m_freeRanges.end())
	{
		range.offset = gap->offset;
		gap->offset += words;
		gap->words -= words;
		if (gap->words == 0) m_freeRanges.erase(gap);
		std::fill_n(m_modelData.begin() + static_cast<std::ptrdiff_t>(range.offset), words, 0u);
	}
	else m_modelData.resize(range.offset + words);
	const auto occupancy{ range.offset }, materials{ occupancy + (count + 31) / 32 };
	for (std::size_t i{}; i < count; ++i)
	{
		if (model.voxels[i] == 0) continue;
		m_modelData[occupancy + i / 32] |= 1u << (i % 32);
		m_modelData[materials + i / 4] |= static_cast<std::uint32_t>(model.voxels[i]) << (i % 4 * 8);
	}
	const auto offset{ static_cast<std::uint32_t>(max_models * 4) };
	auto id{ static_cast<std::uint32_t>(m_modelHeaders.size() / 4) };
	if (m_freeModels.empty())
	{
		m_modelHeaders.resize(m_modelHeaders.size() + 4);
		m_modelRanges.emplace_back();
	}
	else
	{
		id = m_freeModels.back();
		m_freeModels.pop_back();
	}
	const std::array<std::uint32_t, 4> header{ static_cast<std::uint32_t>(model.size.x | model.size.y << 8 | model.size.z << 16),
		offset + static_cast<std::uint32_t>(occupancy), offset + static_cast<std::uint32_t>(materials), 0u };
	std::ranges::copy(header, m_modelHeaders.begin() + id * 4);
	m_modelRanges[id] = range;
	m_modelUploads.push_back(range);
	m_modelsStale = true;
	return id;
}

void ax::microvoxel::Renderer::remove_model(std::uint32_t id)
{
	if (id >= m_modelRanges.size() || m_modelRanges[id].words == 0) return;
	const auto range{ std::exchange(m_modelRanges[id], {}) };
	m_freeModels.push_back(id);
	// Kept in order and joined with the gaps beside it.
	auto at{ std::ranges::lower_bound(m_freeRanges, range.offset, {}, &ModelRange::offset) };
	at = m_freeRanges.insert(at, range);
	if (const auto next{ at + 1 }; next != m_freeRanges.end() && at->offset + at->words == next->offset)
	{
		at->words += next->words;
		m_freeRanges.erase(next);
	}
	if (at != m_freeRanges.begin())
		if (const auto before{ at - 1 }; before->offset + before->words == at->offset)
		{
			before->words += at->words;
			m_freeRanges.erase(at);
		}
}

void ax::microvoxel::Renderer::clear_models()
{
	m_modelHeaders.clear();
	m_modelData.clear();
	m_modelRanges.clear();
	m_freeRanges.clear();
	m_modelUploads.clear();
	m_freeModels.clear();
	m_modelsStale = true;
}

void ax::microvoxel::Renderer::set_volume(BrickVolume* volume)
{
	ZoneScopedN("Microvoxel::set_volume");
	if (volume && volume->size().y > 1024)
	{
		spdlog::error("A microvoxel volume can be at most 1024 voxels high to be drawn");
		volume = nullptr;
	}
	m_volume = volume;
	m_volumeStale = true;
	m_newParticles.clear();
	m_particlesLeft = 0.0f;
	m_hasHistory = false;
	m_edits.clear();
}

void ax::microvoxel::Renderer::note_edit(glm::vec3 centre, float radius)
{
	if (m_edits.size() >= s_max_edits) m_edits.erase(m_edits.begin());
	m_edits.push_back({ { centre, radius }, m_frame + s_edit_frames });
}

void ax::microvoxel::Renderer::upload_volume()
{
	ZoneScopedN("Microvoxel::upload_volume");
	using enum wgpu::BufferUsage;
	const auto grid{ m_volume->grid() }, macros{ m_volume->macros() };
	const auto bricks{ m_volume->bricks() };
	const auto write_brick{ [&](std::uint32_t slot)
	{
		m_queue.WriteBuffer(m_occupancyBuffer, slot * 64ull, bricks[slot].occupancy.data(), 64);
		m_queue.WriteBuffer(m_materialBuffer, slot * 512ull, bricks[slot].materials.data(), 512);
	} };
	const bool grown{ bricks.size() > m_brickCapacity };
	if (m_volumeStale || grown)
	{
		ZoneScopedN("Microvoxel::upload every brick");
		if (m_volumeStale)
		{
			m_gridBuffer = create_buffer(m_device, "Microvoxel grid", (grid.size() + macros.size()) * 4, Storage);
			std::vector<std::uint32_t> packedGrid(grid.size());
			for (std::size_t i{}; i < grid.size(); ++i) packedGrid[i] = pack_grid_entry(grid[i], bricks);
			m_queue.WriteBuffer(m_gridBuffer, 0, packedGrid.data(), packedGrid.size() * 4);
			m_queue.WriteBuffer(m_gridBuffer, grid.size_bytes(), macros.data(), macros.size_bytes());
			const auto cell{ std::max(static_cast<std::uint32_t>(m_settings.voxelsPerMetre * 2.0f), 1u) };
			m_lightCells = (glm::uvec2{ m_volume->size().x, m_volume->size().z } + cell - 1u) / cell;
			m_lightCellData.assign(static_cast<std::size_t>(m_lightCells.x) * m_lightCells.y * s_light_cell_words, 0);
			m_lightCellBuffer = create_buffer(m_device, "Microvoxel light cells", m_lightCellData.size() * 4, Storage);
			m_markCellData.assign(static_cast<std::size_t>(m_lightCells.x) * m_lightCells.y * s_mark_cell_words, 0);
			m_markCellBuffer = create_buffer(m_device, "Microvoxel mark cells", m_markCellData.size() * 4, Storage);
			// Faces of another volume mean nothing here.
			const std::vector<std::uint32_t> zeroes(1u << 18);
			for (std::uint64_t at{}; at < m_faceCapacity * 4ull; at += zeroes.size() * 4)
				m_queue.WriteBuffer(m_checkBuffer, at, zeroes.data(), std::min<std::uint64_t>(zeroes.size() * 4, m_faceCapacity * 4ull - at));
		}
		m_brickCapacity = static_cast<std::uint32_t>(bricks.size() + bricks.size() / 4 + 4096);
		m_occupancyBuffer = create_buffer(m_device, "Microvoxel occupancy", m_brickCapacity * 64ull, Storage);
		m_materialBuffer = create_buffer(m_device, "Microvoxel materials", m_brickCapacity * 512ull, Storage);
		std::vector<std::byte> occupancy(std::min<std::size_t>(bricks.size(), 32768) * 64), materials(std::min<std::size_t>(bricks.size(), 32768) * 512);
		for (std::size_t first{}; first < bricks.size(); first += 32768)
		{
			const auto count{ std::min<std::size_t>(32768, bricks.size() - first) };
			for (std::size_t i{}; i < count; ++i)
			{
				std::memcpy(&occupancy[i * 64], bricks[first + i].occupancy.data(), 64);
				std::memcpy(&materials[i * 512], bricks[first + i].materials.data(), 512);
			}
			m_queue.WriteBuffer(m_occupancyBuffer, first * 64, occupancy.data(), count * 64);
			m_queue.WriteBuffer(m_materialBuffer, first * 512, materials.data(), count * 512);
		}
		m_groupsStale = true;
	}
	m_stats.uploadedBricks = static_cast<std::uint32_t>(m_volume->dirty().size());
	m_stats.volumeBytes = (grid.size() + macros.size()) * 4 + m_brickCapacity * 576ull;
	if (!m_volumeStale)
	{
		const auto size{ m_volume->size_in_bricks() };
		for (const auto index : m_volume->dirty())
		{
			const auto packed{ pack_grid_entry(grid[index], bricks) };
			m_queue.WriteBuffer(m_gridBuffer, index * 4ull, &packed, 4);
			const glm::ivec3 brick{ static_cast<int>(index) % size.x, static_cast<int>(index) / size.x / size.z, static_cast<int>(index) / size.x % size.z };
			const auto macro{ m_volume->macro_index(brick / BrickVolume::macro_bricks) };
			m_queue.WriteBuffer(m_gridBuffer, (grid.size() + macro) * 4ull, &macros[macro], 4);
			const auto entry{ grid[index] };
			if (!grown && entry != 0 && !(entry & BrickVolume::uniform_flag)) write_brick(entry - 1);
		}
	}
	m_volume->clear_dirty();
	m_volumeStale = false;
	// Rays need not look above the highest cell with anything in it.
	const auto cells{ m_volume->size_in_macros() };
	const auto layer{ static_cast<std::size_t>(cells.x) * static_cast<std::size_t>(cells.z) };
	auto top{ static_cast<std::size_t>(cells.y) };
	while (top > 1 && std::ranges::all_of(macros.subspan((top - 1) * layer, layer), [](std::uint32_t one) { return one == 0; })) --top;
	m_ceiling = std::min(static_cast<int>(top) * BrickVolume::macro_bricks * 8, m_volume->size().y);
}

void ax::microvoxel::Renderer::upload_models()
{
	ZoneScopedN("Microvoxel::upload_models");
	const auto headerWords{ max_models * 4ull };
	if (!m_modelBuffer || m_modelData.size() > m_modelCapacity)
	{
		m_modelCapacity = m_modelData.size() + m_modelData.size() / 2 + 65536;
		m_modelBuffer = create_buffer(m_device, "Microvoxel models", (headerWords + m_modelCapacity) * 4, wgpu::BufferUsage::Storage);
		m_modelUploads.assign(1, { 0, m_modelData.size() });
		m_groupsStale = true;
	}
	if (!m_modelHeaders.empty()) m_queue.WriteBuffer(m_modelBuffer, 0, m_modelHeaders.data(), m_modelHeaders.size() * 4);
	for (const auto& range : m_modelUploads)
		if (range.words > 0) m_queue.WriteBuffer(m_modelBuffer, (headerWords + range.offset) * 4, &m_modelData[range.offset], range.words * 4);
	m_modelUploads.clear();
	m_modelsStale = false;
}

void ax::microvoxel::Renderer::add_particles(std::span<const Particle> particles)
{
	m_newParticles.insert(m_newParticles.end(), particles.begin(), particles.end());
}

void ax::microvoxel::Renderer::upload_particles()
{
	ZoneScopedN("Microvoxel::upload_particles");
	m_particlesLeft -= m_settings.frameSeconds;
	if (m_particlesLeft <= 0.0f) m_nextParticle = m_particleCount = 0;
	if (m_newParticles.size() > max_particles) m_newParticles.erase(m_newParticles.begin(), m_newParticles.end() - max_particles);
	std::vector<ParticleGpu> added;
	const auto flush{ [&]
	{
		if (!added.empty()) m_queue.WriteBuffer(m_particleBuffer, (m_nextParticle - added.size()) * sizeof(ParticleGpu), added.data(), added.size() * sizeof(ParticleGpu));
		added.clear();
	} };
	for (const auto& one : m_newParticles)
	{
		if (m_nextParticle == max_particles)
		{
			flush();
			m_nextParticle = 0;
		}
		added.push_back({ { one.position, one.life }, { one.velocity, std::min(one.life * 0.5f, 0.6f) }, { one.material, static_cast<std::uint32_t>(std::clamp(one.side, 0.0f, 16.0f) * 256.0f), std::bit_cast<std::uint32_t>(one.weight), std::bit_cast<std::uint32_t>(std::max(one.drag, 0.0f)) } });
		++m_nextParticle;
		m_particleCount = std::max(m_particleCount, m_nextParticle);
		m_particlesLeft = std::max(m_particlesLeft, one.life);
	}
	flush();
	m_newParticles.clear();
	struct { float seconds, gravity; std::uint32_t count, unused; } const step{ m_settings.frameSeconds, m_settings.particleGravity, m_particleCount, 0u };
	m_queue.WriteBuffer(m_particleStepBuffer, 0, &step, sizeof step);
	m_stats.particles = m_particleCount;
}

void ax::microvoxel::Renderer::upload_lights()
{
	ZoneScopedN("Microvoxel::upload_lights");
	const auto count{ std::min<std::size_t>(m_lights.size(), max_lights) };
	std::vector<LightGpu> lights(count);
	std::ranges::fill(m_lightCellData, 0u);
	const float cell{ static_cast<float>(std::max(static_cast<std::uint32_t>(m_settings.voxelsPerMetre * 2.0f), 1u)) };
	for (std::size_t i{}; i < count; ++i)
	{
		const auto& light{ m_lights[i] };
		lights[i] = { { light.position, light.reach }, { light.colour, light.radius } };
		const auto limit{ glm::ivec2{ m_lightCells } - 1 };
		const glm::vec2 at{ light.position.x, light.position.z };
		const auto low{ glm::clamp(glm::ivec2{ glm::floor((at - light.reach) / cell) }, glm::ivec2{ 0 }, limit) };
		const auto high{ glm::clamp(glm::ivec2{ glm::floor((at + light.reach) / cell) }, glm::ivec2{ 0 }, limit) };
		for (int z{ low.y }; z <= high.y; ++z) for (int x{ low.x }; x <= high.x; ++x)
		{
			// Only cells the light's ball touches.
			const auto nearest{ glm::clamp(at, glm::vec2{ x, z } * cell, glm::vec2{ x + 1, z + 1 } * cell) };
			if (glm::dot(nearest - at, nearest - at) > light.reach * light.reach) continue;
			auto* words{ &m_lightCellData[(static_cast<std::size_t>(z) * m_lightCells.x + x) * s_light_cell_words] };
			if (words[0] < s_light_cell_words - 1) words[1 + words[0]++] = static_cast<std::uint32_t>(i);
		}
	}
	// Where the lights give much more or less than they have been giving, bounced light has to catch up. It goes with the
	// count, above it.
	const auto cells{ static_cast<std::size_t>(m_lightCells.x) * m_lightCells.y };
	const bool fresh{ m_cellLight.size() != cells };
	m_cellLight.resize(cells);
	for (std::size_t i{}; i < cells; ++i)
	{
		auto* words{ &m_lightCellData[i * s_light_cell_words] };
		if (words[0] == 0 && m_cellLight[i] < 1.0f) { m_cellLight[i] = 0.0f; continue; }
		float now{};
		for (std::uint32_t l{}; l < words[0]; ++l)
		{
			const auto& light{ m_lights[words[1 + l]] };
			now += glm::dot(light.colour, glm::vec3{ 0.2126f, 0.7152f, 0.0722f }) * light.reach;
		}
		auto& lately{ m_cellLight[i] };
		if (fresh) lately = now;
		const float change{ std::abs(now - lately) / (lately + 120.0f) };
		words[0] |= static_cast<std::uint32_t>(std::clamp((change - 0.25f) * 1.4f, 0.0f, 1.0f) * 255.0f) << 8;
		lately += (now - lately) * 0.08f;
	}
	if (count > 0) m_queue.WriteBuffer(m_lightBuffer, 0, lights.data(), lights.size() * sizeof(LightGpu));
	m_queue.WriteBuffer(m_lightCellBuffer, 0, m_lightCellData.data(), m_lightCellData.size() * 4);
	m_stats.lights = static_cast<std::uint32_t>(count);
}

void ax::microvoxel::Renderer::upload_marks()
{
	ZoneScopedN("Microvoxel::upload_marks");
	const auto count{ std::min<std::size_t>(m_marks.size(), max_marks) };
	if (count == 0) return;
	std::vector<MarkGpu> marks(count);
	std::ranges::fill(m_markCellData, 0u);
	const float cell{ static_cast<float>(std::max(static_cast<std::uint32_t>(m_settings.voxelsPerMetre * 2.0f), 1u)) };
	const auto limit{ glm::ivec2{ m_lightCells } - 1 };
	for (std::size_t i{}; i < count; ++i)
	{
		const auto& mark{ m_marks[m_marks.size() - count + i] };
		marks[i] = { { mark.centre, std::max(mark.radius, 1.0f) }, { mark.way, mark.width, mark.fill }, { mark.colour, mark.opacity },
			{ static_cast<std::uint32_t>(mark.shape), static_cast<std::uint32_t>(mark.pattern), 0u, 0u } };
		const glm::vec2 at{ mark.centre.x, mark.centre.z };
		glm::vec2 from{ at - mark.radius }, to{ at + mark.radius };
		if (mark.shape == Mark::Shape::Line)
		{
			const auto end{ at + mark.way * mark.radius };
			from = glm::min(at, end) - mark.width * 0.5f;
			to = glm::max(at, end) + mark.width * 0.5f;
		}
		const auto low{ glm::clamp(glm::ivec2{ glm::floor(from / cell) }, glm::ivec2{ 0 }, limit) }, high{ glm::clamp(glm::ivec2{ glm::floor(to / cell) }, glm::ivec2{ 0 }, limit) };
		for (int z{ low.y }; z <= high.y; ++z) for (int x{ low.x }; x <= high.x; ++x)
		{
			auto* words{ &m_markCellData[(static_cast<std::size_t>(z) * m_lightCells.x + x) * s_mark_cell_words] };
			// Full: the oldest gives way, as the last are the ones on top.
			if (words[0] == s_mark_cell_words - 1) { std::copy(words + 2, words + s_mark_cell_words, words + 1); --words[0]; }
			words[1 + words[0]++] = static_cast<std::uint32_t>(i);
		}
	}
	m_queue.WriteBuffer(m_markBuffer, 0, marks.data(), marks.size() * sizeof(MarkGpu));
	m_queue.WriteBuffer(m_markCellBuffer, 0, m_markCellData.data(), m_markCellData.size() * 4);
}

void ax::microvoxel::Renderer::upload_frame(const Target& target)
{
	ZoneScopedN("Microvoxel::upload_frame");
	const auto& settings{ m_settings };
	const auto forward{ glm::normalize(m_view.forward) };
	const auto right{ glm::normalize(glm::cross(forward, m_view.up)) };
	const auto up{ glm::cross(right, forward) };
	const float tanY{ std::tan(m_view.verticalFov * 0.5f) }, tanX{ tanY * static_cast<float>(target.width) / static_cast<float>(target.height) };
	std::erase_if(m_edits, [this](const Edit& edit) { return edit.until < m_frame; });

	FrameGpu frame{};
	frame.camera = { m_view.position, 1.0f };
	frame.forward = { forward, 0.0f };
	frame.right = { right, tanX };
	frame.up = { up, tanY };
	frame.previousCamera = { m_previousCamera, 0.0f };
	frame.previousTangents = { m_previousTangents, m_hasHistory ? 1.0f : 0.0f, static_cast<float>(std::clamp(settings.settledInterval, 1u, 4u)) };
	if (settings.temporalAntiAliasing || settings.gather)
	{
		const auto index{ settings.gather ? m_gathered + 1 : m_frame % 8 + 1 };
		frame.jitter = { (halton(index, 2) - 0.5f) * 2.0f / static_cast<float>(m_width),
			(halton(index, 3) - 0.5f) * 2.0f / static_cast<float>(m_height), 0.0f, 0.0f };
	}
	if (const auto& lens{ settings.depthOfField }; lens.radius > 0.0f)
	{
		const float focus{ std::max(lens.focus, 1.0f) };
		if (settings.gather)
		{
			// From another point of the lens, with the picture shifted so that what is in focus stays where it is.
			const double index{ static_cast<double>(m_gathered) + 0.5 };
			const float away{ lens.radius * std::sqrt(static_cast<float>(glm::fract(index * 0.7548776662466927))) };
			const float angle{ glm::two_pi<float>() * static_cast<float>(glm::fract(index * 0.5698402909980532)) };
			const glm::vec2 at{ away * std::cos(angle), away * std::sin(angle) };
			const auto moved{ right * at.x + up * at.y };
			frame.camera += glm::vec4{ moved, 0.0f };
			frame.forward.w = moved.x;
			frame.previousCamera.w = moved.z;
			frame.jitter.x += at.x / (focus * tanX);
			frame.jitter.y += at.y / (focus * tanY);
		}
		else
		{
			frame.jitter.z = lens.radius / tanY * static_cast<float>(m_height) * 0.5f;
			frame.jitter.w = 1.0f / focus;
		}
	}
	frame.sun = { glm::normalize(settings.sunDirection), settings.sunSoftness };
	frame.sunColour = { settings.sunColour, settings.voxelsPerMetre };
	frame.skyTop = { settings.skyTop, std::clamp(settings.clouds, 0.0f, 1.0f) };
	frame.skyHorizon = { settings.skyHorizon, std::clamp(settings.stars, 0.0f, 1.0f) };
	const auto wakes{ std::min<std::size_t>(m_wakes.size(), max_wakes) };
	frame.background = { settings.background, static_cast<float>(wakes) };
	for (std::size_t i{}; i < wakes; ++i)
	{
		const auto& wake{ m_wakes[m_wakes.size() - wakes + i] };
		frame.wakes[i] = { wake.centre.x, wake.centre.y, wake.radius, wake.strength };
	}
	frame.cut = { settings.cutCentre, settings.cutRadius };
	frame.fog = { settings.fogSteps > 0 ? settings.fogDensity : 0.0f, settings.fogFalloff, settings.fogBase, settings.fogLight };
	frame.volume = { glm::uvec3{ m_volume->size() }, static_cast<std::uint32_t>(m_volume->grid().size()) };
	// The coarse grid is about 12.5 cm a cell, round where the view meets the ground.
	const int cell{ std::max(static_cast<int>(std::lround(settings.voxelsPerMetre / 8.0f)), 1) };
	const auto ground{ m_view.middle ? *m_view.middle : m_view.position + forward * ((settings.fogBase - m_view.position.y) / std::min(forward.y, -0.1f)) };
	auto origin{ glm::ivec3{ glm::floor(ground) } / cell - s_mover_cells / 2 };
	origin.y = static_cast<int>(settings.fogBase) / cell - 12;
	frame.movers = { origin / 8 * 8 * cell, cell };
	frame.size = { m_width, m_height, m_frame, m_partCount };
	frame.lightGrid = { m_lightCells, std::max(static_cast<std::uint32_t>(settings.voxelsPerMetre * 2.0f), 1u), m_stats.lights };
	frame.table = { m_faceCapacity / 16 - 1, 3 + std::min(settings.lightRays, 2u), static_cast<std::uint32_t>(settings.debugView), m_edits.size() };
	frame.limits = { settings.bounceHistory, settings.sunHistory, settings.lightHistory, settings.bounceDistance * settings.voxelsPerMetre };
	for (std::size_t i{}; i < m_edits.size(); ++i) frame.edits[i] = m_edits[i].ball;
	for (std::size_t i{}; i < frame.cuts.size(); ++i) frame.cuts[i] = settings.moreCuts[i];
	for (std::size_t i{}; i < settings.openings.size(); ++i)
	{
		const auto& one{ settings.openings[i] };
		if (glm::any(glm::greaterThanEqual(one.low, one.high))) break;
		frame.openings[i * 2] = { one.low, 1.0f };
		frame.openings[i * 2 + 1] = { one.high, 0.0f };
	}
	frame.maskSize = { 0u, 0u, std::clamp(settings.lightInterval, 1u, 4u), std::min(settings.fogSteps, 6u) };
	const auto& mask{ settings.heightMask };
	const int mw{ std::clamp(mask.size.x, 0, Settings::HeightMask::max_side) };
	const int mh{ std::clamp(mask.size.y, 0, Settings::HeightMask::max_side) };
	if (mw > 0 && mh > 0 && mask.cell > 0)
	{
		frame.maskOrigin = { static_cast<float>(mask.origin.x), static_cast<float>(mask.origin.y), static_cast<float>(mask.cell), mask.smooth ? 2.0f : 1.0f };
		frame.maskSection = { mask.sectionLow, std::max(mask.sectionHigh, mask.sectionLow + 1.0f), 0.0f, 0.0f };
		frame.maskLight = { mask.sectionLight, 0.0f };
		frame.maskSize.x = static_cast<std::uint32_t>(mw);
		frame.maskSize.y = static_cast<std::uint32_t>(mh);
		for (int z{}; z < mh; ++z) for (int x{}; x < mw; ++x)
		{
			const std::uint32_t idx{ static_cast<std::uint32_t>(z * mw + x) };
			const std::uint32_t h{ mask.heights[static_cast<std::size_t>(z * Settings::HeightMask::max_side + x)] };
			frame.maskHeights[idx >> 3u][(idx >> 1u) & 3u] |= h << ((idx & 1u) * 16u);
		}
	}
	m_seconds = std::fmod(m_seconds + settings.frameSeconds, 3600.0f);
	frame.finish = { std::max(settings.exposure, 1e-3f), settings.vignette, m_seconds, m_marks.empty() ? 0.0f : static_cast<float>(m_lightCells.x) };
	for (std::size_t i{ 1 }; i < settings.styles.size(); ++i)
	{
		const auto& style{ settings.styles[i] };
		frame.styles[i * 2] = { style.outline, style.strength };
		frame.styles[i * 2 + 1] = { style.lift, style.fill, 0.0f, 0.0f };
	}
	frame.tilt = { settings.tiltShift.blur, settings.tiltShift.middle, settings.tiltShift.band, settings.tiltShift.falloff };
	frame.tiltDepth = { std::clamp(settings.tiltShift.depth, 0.0f, 1.0f), settings.current.x, settings.current.y, settings.surfGlow };
	const auto shocks{ std::min<std::size_t>(m_shocks.size(), max_shocks) };
	frame.weather = { std::clamp(settings.wetness, 0.0f, 1.0f), settings.indirect, static_cast<float>(shocks), std::clamp(settings.rain, 0.0f, 1.0f) };
	for (std::size_t i{}; i < shocks; ++i)
	{
		const auto& shock{ m_shocks[m_shocks.size() - shocks + i] };
		const auto away{ shock.centre - m_view.position };
		const float deep{ std::max(glm::dot(away, forward), 1.0f) };
		frame.shocks[i * 2] = { shock.centre, shock.radius };
		frame.shocks[i * 2 + 1] = { std::max(shock.width, 1.0f), shock.strength,
			(glm::dot(away, right) / (deep * tanX) * 0.5f + 0.5f) * static_cast<float>(m_width),
			(0.5f - glm::dot(away, up) / (deep * tanY) * 0.5f) * static_cast<float>(m_height) };
	}
	frame.shadowTint = { settings.shadowTint, std::clamp(settings.heatHaze, 0.0f, 1.0f) };
	frame.highlightTint = { settings.highlightTint, static_cast<float>(m_ceiling) };
	m_queue.WriteBuffer(m_frameBuffer, 0, &frame, sizeof frame);

	const TonemapGpu tonemap{ .op = 1, .encodeSrgb = is_srgb(target.format) ? 0u : 1u, .exposure = settings.exposure, .white = 4.0f,
		.contrast = settings.contrast, .saturation = settings.saturation, .offsetX = 0.0f, .offsetY = 0.0f,
		.width = static_cast<float>(m_width), .height = static_cast<float>(m_height), .bloom = settings.bloom,
		.bloomLevels = static_cast<float>(m_bloom.size()), .outputWidth = static_cast<float>(target.width),
		.outputHeight = static_cast<float>(target.height), .pad = {} };
	m_queue.WriteBuffer(m_tonemapBuffer, 0, &tonemap, sizeof tonemap);

	m_previousCamera = m_view.position;
	m_previousTangents = { tanX, tanY };
	if (!settings.viewTurns) { m_previousAxes.reset(); return; }
	const std::array axes{ frame.forward, frame.right, frame.up };
	make_turning();
	const auto before{ m_previousAxes.value_or(axes) };
	m_queue.WriteBuffer(m_axesBuffer, 0, before.data(), sizeof before);
	m_previousAxes = axes;
}

void ax::microvoxel::Renderer::make_sky()
{
	if (m_sky.pipeline) return;
	ZoneScopedN("Microvoxel::make_sky");
	constexpr const char* s_timing{ "GPU ms: mv sky" };
	const auto shader{ create_shader(m_device, joined({ text(s_common), text(s_face_shader), text(s_mark_shader), text(s_pixel_shader), text(s_flat_sky_shader), s_flat_sky_seen, text(s_sky_shader) }), "Microvoxel sky") };
	m_sky = { create_compute(m_device, shader, create_pipeline_layout(m_device, { m_sceneLayout, m_knownLayout, m_composeLayout }), "show_sky", s_timing), s_timing };
}

void ax::microvoxel::Renderer::make_clouds()
{
	if (m_cloudSky.pipeline) return;
	ZoneScopedN("Microvoxel::make_clouds");
	// The noise they are cut from, worked out once.
	constexpr auto s_format{ wgpu::TextureFormat::RGBA8Unorm };
	auto entry{ storage_entry(0, s_format) };
	entry.storageTexture.viewDimension = wgpu::TextureViewDimension::e3D;
	const auto noiseLayout{ create_layout(m_device, "Microvoxel cloud noise", { entry }) };
	const auto noiseShader{ create_shader(m_device, text(s_cloud_noise_shader), "Microvoxel cloud noise") };
	const auto encoder{ m_device.CreateCommandEncoder() };
	const auto bake{ [&](const char* made, std::uint32_t side)
	{
		wgpu::TextureDescriptor descriptor{};
		descriptor.label = "Microvoxel cloud noise";
		descriptor.dimension = wgpu::TextureDimension::e3D;
		descriptor.size = { side, side, side };
		descriptor.format = s_format;
		descriptor.usage = wgpu::TextureUsage::StorageBinding | wgpu::TextureUsage::TextureBinding;
		auto out{ gpu::create_texture(m_device, descriptor, s_category) };
		auto pass{ encoder.BeginComputePass() };
		pass.SetPipeline(create_compute(m_device, noiseShader, create_pipeline_layout(m_device, { noiseLayout }), made, "Microvoxel cloud noise"));
		pass.SetBindGroup(0, create_group(m_device, noiseLayout, "Microvoxel cloud noise", { bind(0, out) }));
		pass.DispatchWorkgroups(side / 4, side / 4, side / 4);
		pass.End();
		return out;
	} };
	m_cloudShape = bake("cs_shape", 128);
	m_cloudDetail = bake("cs_detail", 64);
	const auto commands{ encoder.Finish() };
	m_queue.Submit(1, &commands);

	wgpu::SamplerDescriptor samplerDescriptor{};
	samplerDescriptor.label = "Microvoxel cloud noise";
	samplerDescriptor.addressModeU = samplerDescriptor.addressModeV = samplerDescriptor.addressModeW = wgpu::AddressMode::Repeat;
	samplerDescriptor.magFilter = samplerDescriptor.minFilter = wgpu::FilterMode::Linear;
	auto shape{ texture_entry(1, wgpu::TextureSampleType::Float) }, detail{ texture_entry(2, wgpu::TextureSampleType::Float) };
	shape.texture.viewDimension = detail.texture.viewDimension = wgpu::TextureViewDimension::e3D;
	m_cloudLayout = create_layout(m_device, "Microvoxel clouds", { buffer_entry(0, wgpu::BufferBindingType::Uniform), shape, detail, sampler_entry(3) });
	m_cloudBuffer = create_buffer(m_device, "Microvoxel clouds", 2 * sizeof(glm::vec4), wgpu::BufferUsage::Uniform);
	m_cloudGroup = create_group(m_device, m_cloudLayout, "Microvoxel clouds", { bind(0, m_cloudBuffer), bind(1, m_cloudShape), bind(2, m_cloudDetail),
		bind(3, m_device.CreateSampler(&samplerDescriptor)) });

	// What mirrors the sky mirrors them too, so that is drawn by a pipeline of its own as well.
	constexpr const char* s_timing{ "GPU ms: mv sky" };
	const auto shader{ create_shader(m_device, joined({ text(s_common), text(s_face_shader), text(s_mark_shader), text(s_pixel_shader), text(s_cloud_shader), text(s_sky_shader) }), "Microvoxel clouds") };
	const auto layout{ create_pipeline_layout(m_device, { m_sceneLayout, m_knownLayout, m_composeLayout, m_cloudLayout }) };
	m_cloudCompose = { create_compute(m_device, shader, layout, "compose", m_compose.timing), m_compose.timing };
	m_cloudSky = { create_compute(m_device, shader, layout, "show_sky", s_timing), s_timing };
}

void ax::microvoxel::Renderer::make_turning()
{
	if (m_steadyTurning.pipeline) return;
	ZoneScopedN("Microvoxel::make_turning");
	m_axesLayout = create_layout(m_device, "Microvoxel axes", { buffer_entry(0, wgpu::BufferBindingType::Uniform) });
	m_axesBuffer = create_buffer(m_device, "Microvoxel axes", 3 * sizeof(glm::vec4), wgpu::BufferUsage::Uniform);
	m_axesGroup = create_group(m_device, m_axesLayout, "Microvoxel axes", { bind(0, m_axesBuffer) });
	const auto shader{ create_shader(m_device, joined({ text(s_common), s_turning_view, text(s_steady_shader) }), "Microvoxel steady, turning") };
	m_steadyTurning = { create_compute(m_device, shader, create_pipeline_layout(m_device, { m_sceneLayout, m_steadyLayout, m_axesLayout }), "steady", m_steady.timing), m_steady.timing };
}

void ax::microvoxel::Renderer::make_gather()
{
	if (!m_gather.pipeline)
	{
		ZoneScopedN("Microvoxel::make_gather");
		using Sample = wgpu::TextureSampleType;
		m_gatherLayout = create_layout(m_device, "Microvoxel gather", { buffer_entry(0, wgpu::BufferBindingType::Uniform), texture_entry(1, Sample::Float),
			texture_entry(2, Sample::UnfilterableFloat), storage_entry(3, wgpu::TextureFormat::RGBA32Float), storage_entry(4, s_hdr) });
		m_gatherBuffer = create_buffer(m_device, "Microvoxel gather", sizeof(glm::vec4), wgpu::BufferUsage::Uniform);
		const auto shader{ create_shader(m_device, joined({ text(s_common), text(s_gather_shader) }), "Microvoxel gather") };
		m_gather = { create_compute(m_device, shader, create_pipeline_layout(m_device, { m_sceneLayout, m_gatherLayout }), "gather", m_steady.timing), m_steady.timing };
	}
	if (m_sums[0]) return;
	for (auto& sum : m_sums) sum = create_texture(m_device, "Microvoxel gather", m_width, m_height, wgpu::TextureFormat::RGBA32Float, wgpu::TextureUsage::StorageBinding);
	for (std::size_t i{}; i < 2; ++i)
		m_gatherGroups[i] = create_group(m_device, m_gatherLayout, "Microvoxel gather", { bind(0, m_gatherBuffer), bind(1, m_colour), bind(2, m_sums[1 - i]), bind(3, m_sums[i]), bind(4, m_history[i]) });
}

void ax::microvoxel::Renderer::make_lens()
{
	if (m_lens.pipeline) return;
	ZoneScopedN("Microvoxel::make_lens");
	constexpr const char* s_timing{ "GPU ms: mv depth of field" };
	const auto shader{ create_shader(m_device, joined({ text(s_common), text(s_lens_shader) }), "Microvoxel depth of field") };
	const auto layout{ create_pipeline_layout(m_device, { m_sceneLayout, m_tiltLayout }) };
	m_lens = { create_compute(m_device, shader, layout, "blur", s_timing), s_timing };
	m_lensFill = { create_compute(m_device, shader, layout, "fill", s_timing), s_timing };
}

void ax::microvoxel::Renderer::make_measure()
{
	if (m_measure.pass.pipeline) return;
	ZoneScopedN("Microvoxel::make_measure");
	auto& one{ m_measure };
	one.layout = create_layout(m_device, "Microvoxel measure", { buffer_entry(0, wgpu::BufferBindingType::Uniform), texture_entry(1, wgpu::TextureSampleType::UnfilterableFloat),
		buffer_entry(2, wgpu::BufferBindingType::Storage) });
	one.where = create_buffer(m_device, "Microvoxel measure", sizeof(glm::vec4), wgpu::BufferUsage::Uniform);
	one.out = create_buffer(m_device, "Microvoxel measure", 4, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopySrc);
	one.back = create_buffer(m_device, "Microvoxel measured", 4, wgpu::BufferUsage::MapRead);
	const auto shader{ create_shader(m_device, joined({ text(s_common), text(s_measure_shader) }), "Microvoxel measure") };
	one.pass = { create_compute(m_device, shader, create_pipeline_layout(m_device, { m_sceneLayout, one.layout }), "measure", m_see.timing), m_see.timing };
}

std::optional<float> ax::microvoxel::Renderer::measured()
{
	auto& one{ m_measure };
	if (!one.encoded) return std::nullopt;
	const wgpu::Buffer& back{ one.back };
	if (!one.mapped)
	{
		one.mapped = std::make_shared<std::atomic<int>>(0);
		back.MapAsync(wgpu::MapMode::Read, 0, 4, wgpu::CallbackMode::AllowSpontaneous,
			[mapped = one.mapped](wgpu::MapAsyncStatus status, wgpu::StringView) { mapped->store(status == wgpu::MapAsyncStatus::Success ? 1 : 2); });
	}
	poll_device(m_device);
	const int done{ one.mapped->load() };
	if (!done) return std::nullopt;
	one.encoded = false;
	one.mapped.reset();
	if (done != 1) return std::nullopt;
	float out{};
	if (const auto* data{ back.GetConstMappedRange(0, 4) }) std::memcpy(&out, data, 4);
	back.Unmap();
	return out > 0.0f ? std::optional{ out } : std::nullopt;
}

void ax::microvoxel::Renderer::resize(std::uint32_t width, std::uint32_t height)
{
	ZoneScopedN("Microvoxel::resize");
	if (m_width == width && m_height == height) return;
	m_width = width;
	m_height = height;
	m_hasHistory = false;
	m_gathered = 0;
	m_sums = {};
	m_gatherGroups = {};
	using enum wgpu::TextureUsage;
	m_partKeys = create_texture(m_device, "Microvoxel part keys", width, height, wgpu::TextureFormat::RG32Uint, RenderAttachment);
	m_partDepth = create_texture(m_device, "Microvoxel part depth", width, height, wgpu::TextureFormat::Depth32Float, RenderAttachment);
	m_tileStyled = create_texture(m_device, "Microvoxel tile styled", (width + 7) / 8, (height + 7) / 8, wgpu::TextureFormat::R32Uint, RenderAttachment | StorageBinding);
	m_seenKeys = create_texture(m_device, "Microvoxel seen keys", width, height, wgpu::TextureFormat::RG32Uint, StorageBinding);
	m_seenDistance = create_texture(m_device, "Microvoxel seen distance", width, height, wgpu::TextureFormat::R32Float, StorageBinding);
	m_fog = create_texture(m_device, "Microvoxel fog", (width + 3) / 4, (height + 3) / 4, s_hdr, StorageBinding);
	m_colour = create_texture(m_device, "Microvoxel colour", width, height, s_hdr, StorageBinding);
	for (auto& history : m_history) history = create_texture(m_device, "Microvoxel history", width, height, s_hdr, StorageBinding);
	m_canTilt = false;
	m_tilted = {};
	m_bloom.clear();
	for (auto w{ width / 2 }, h{ height / 2 }; m_bloom.size() < 6 && std::min(w, h) >= 4; w /= 2, h /= 2)
		m_bloom.push_back(create_texture(m_device, "Microvoxel bloom", w, h, s_hdr, RenderAttachment));
	if (m_bloom.empty()) m_bloom.push_back(create_texture(m_device, "Microvoxel bloom", width, height, s_hdr, RenderAttachment));
	create_target_groups();
}

void ax::microvoxel::Renderer::create_scene_groups()
{
	ZoneScopedN("Microvoxel::create_scene_groups");
	for (std::size_t i{}; i < 2; ++i)
		m_sceneGroups[i] = create_group(m_device, m_sceneLayout, "Microvoxel scene", { bind(0, m_frameBuffer), bind(1, m_paletteBuffer),
			bind(2, m_gridBuffer), bind(3, m_occupancyBuffer), bind(4, m_materialBuffer), bind(5, m_modelBuffer), bind(6, m_partBuffers[i]) });
	m_splatGroup = create_group(m_device, m_splatLayout, "Microvoxel splat", { bind(0, m_moverBuffer) });
	m_faceGroup = create_group(m_device, m_faceLayout, "Microvoxel faces", { bind(0, m_moverBuffer), bind(1, m_lightBuffer),
		bind(2, m_lightCellBuffer), bind(3, m_keyBuffer), bind(4, m_faceBuffer), bind(5, m_visibleBuffer), bind(8, m_checkBuffer),
		bind(11, m_shadeBuffer) });
	m_knownGroup = create_group(m_device, m_knownLayout, "Microvoxel known faces", { bind(0, m_moverBuffer), bind(1, m_lightBuffer),
		bind(2, m_lightCellBuffer), bind(4, m_faceBuffer), bind(6, m_keyBuffer), bind(7, m_visibleBuffer), bind(9, m_checkBuffer),
		bind(10, m_smoothBuffer), bind(11, m_shadeBuffer) });
	create_target_groups();
	m_groupsStale = false;
}

void ax::microvoxel::Renderer::create_target_groups()
{
	ZoneScopedN("Microvoxel::create_target_groups");
	m_seeGroup = create_group(m_device, m_seeLayout, "Microvoxel see", { bind(0, m_partKeys), bind(1, m_partDepth), bind(2, m_seenKeys), bind(3, m_seenDistance), bind(12, m_tileStyled) });
	m_collectGroup = create_group(m_device, m_collectLayout, "Microvoxel collect", { bind(4, m_seenKeys) });
	m_scatterGroup = create_group(m_device, m_scatterLayout, "Microvoxel scatter", { bind(5, m_seenDistance), bind(6, m_fog) });
	m_composeGroup = create_group(m_device, m_composeLayout, "Microvoxel compose", { bind(4, m_seenKeys), bind(5, m_seenDistance), bind(7, m_fog), bind(8, m_sampler),
		bind(9, m_colour), bind(10, m_markBuffer), bind(11, m_markCellBuffer), bind(13, m_tileStyled) });
	for (std::size_t i{}; i < 2; ++i)
		m_steadyGroups[i] = create_group(m_device, m_steadyLayout, "Microvoxel steady", { bind(0, m_partBuffers[1 - i]), bind(1, m_seenKeys),
			bind(2, m_seenDistance), bind(3, m_colour), bind(4, m_history[1 - i]), bind(5, m_sampler), bind(6, m_history[i]) });
	// Out of what is kept for the next frame, into what this one is done with.
	m_warpGroups[0] = create_group(m_device, m_warpLayout, "Microvoxel warp", { bind(0, m_history[0]), bind(1, m_sampler), bind(2, m_colour), bind(3, m_seenKeys) });
	m_warpGroups[1] = create_group(m_device, m_warpLayout, "Microvoxel warp", { bind(0, m_history[1]), bind(1, m_sampler), bind(2, m_colour), bind(3, m_seenKeys) });
	const std::array<const wgpu::Texture*, 3> sources{ &m_history[0], &m_history[1], &m_colour };
	if (m_canTilt)
	{
		for (std::size_t i{}; i < m_tiltGroups.size(); ++i) m_tiltGroups[i] = create_group(m_device, m_tiltLayout, "Microvoxel tilt-shift", { bind(0, *sources[i]), bind(1, m_sampler), bind(2, m_tilted), bind(3, m_seenDistance) });
		// Back into what this frame is done with.
		m_tiltFillGroup = create_group(m_device, m_tiltLayout, "Microvoxel tilt-shift", { bind(0, m_tilted), bind(1, m_sampler), bind(2, m_colour), bind(3, m_seenDistance) });
	}
	m_downGroups.clear();
	m_upGroups.clear();
	for (std::size_t i{}; i < sources.size(); ++i)
	{
		m_downGroups.push_back(create_group(m_device, m_postLayout, "Microvoxel bloom", { bind(0, *sources[i]), bind(1, m_sampler) }));
		m_tonemapGroups[i] = create_group(m_device, m_tonemapLayout, "Microvoxel tone map", { bind(0, *sources[i]), bind(1, m_tonemapBuffer),
			bind(2, m_bloom.front()), bind(3, m_sampler), bind(4, m_exposureBuffer) });
	}
	for (const auto& level : m_bloom) m_upGroups.push_back(create_group(m_device, m_postLayout, "Microvoxel bloom", { bind(0, level), bind(1, m_sampler) }));
}

wgpu::RenderPipeline ax::microvoxel::Renderer::tonemap_pipeline(wgpu::TextureFormat format, std::uint32_t samples)
{
	ZoneScopedN("Microvoxel::tonemap_pipeline");
	for (const auto& existing : m_tonemapPipelines) if (existing.format == format && existing.samples == samples) return existing.pipeline;
	wgpu::ColorTargetState colour{};
	colour.format = format;
	wgpu::FragmentState fragment{};
	fragment.module = m_tonemapShader;
	fragment.entryPoint = "fs_tonemap";
	fragment.targetCount = 1;
	fragment.targets = &colour;
	wgpu::RenderPipelineDescriptor descriptor{};
	descriptor.label = "Microvoxel tone map";
	descriptor.layout = m_tonemapPipelineLayout;
	descriptor.vertex.module = m_tonemapShader;
	descriptor.vertex.entryPoint = "vs_tonemap";
	descriptor.multisample.count = samples;
	descriptor.fragment = &fragment;
	m_tonemapPipelines.push_back({ format, samples, m_device.CreateRenderPipeline(&descriptor) });
	return m_tonemapPipelines.back().pipeline;
}

void ax::microvoxel::Renderer::encode(wgpu::CommandEncoder& encoder, const Target& target, const PassTiming& timing)
{
	ZoneScopedN("Microvoxel::encode");
	if (!m_volume || target.width == 0 || target.height == 0) return;
	++m_frame;
	m_flip = 1 - m_flip;
	m_partCount = static_cast<std::uint32_t>(std::min<std::size_t>(m_parts.size(), max_parts));
	if (m_volumeStale || !m_volume->dirty().empty()) upload_volume();
	if (m_modelsStale) upload_models();
	if (m_paletteStale) m_queue.WriteBuffer(m_paletteBuffer, 0, m_palette.data(), sizeof m_palette);
	m_paletteStale = false;
	const float scale{ std::clamp(m_settings.renderScale, 0.4f, 2.0f) };
	const auto scaled{ [scale](std::uint32_t side) { return std::max(static_cast<std::uint32_t>(std::lround(static_cast<float>(side) * scale)), 1u); } };
	resize(scaled(target.width), scaled(target.height));
	if (m_groupsStale) create_scene_groups();
	if (!m_settings.gather && m_sums[0])
	{
		m_sums = {};
		m_gatherGroups = {};
		m_gathered = 0;
	}
	upload_lights();
	upload_marks();
	upload_particles();
	if (m_partCount > 0)
	{
		std::vector<PartGpu> parts(m_partCount);
		for (std::uint32_t i{}; i < m_partCount; ++i)
		{
			const auto& part{ m_parts[i] };
			const auto rows{ glm::transpose(part.transform) };
			parts[i] = { rows[0], rows[1], rows[2], { part.model, part.generation | (part.group & 0xfffffu) << 8 | (part.style & 15u) << 28, static_cast<std::uint32_t>(part.tint.r | part.tint.g << 8 | part.tint.b << 16),
				(part.castsShadow ? 1u : 0u) | static_cast<std::uint32_t>(std::clamp(part.emission, 0.0f, 4000.0f) * 16.0f) << 8 } };
		}
		m_queue.WriteBuffer(m_partBuffers[m_flip], 0, parts.data(), parts.size() * sizeof(PartGpu));
	}
	m_stats.parts = m_partCount;
	upload_frame(target);

	const auto timed{ [&timing](const char* category) { return timing ? timing(category) : nullptr; } };
	const auto dispatch{ [&](const ComputePass& pass, const wgpu::BindGroup& group1, const wgpu::BindGroup* group2, glm::uvec2 groups, const wgpu::BindGroup* group3 = nullptr)
	{
		wgpu::ComputePassDescriptor descriptor{};
		descriptor.timestampWrites = timed(pass.timing);
		auto compute{ encoder.BeginComputePass(&descriptor) };
		compute.SetPipeline(pass.pipeline);
		compute.SetBindGroup(0, m_sceneGroups[m_flip]);
		compute.SetBindGroup(1, group1);
		if (group2) compute.SetBindGroup(2, *group2);
		if (group3) compute.SetBindGroup(3, *group3);
		if (groups.x > 0) compute.DispatchWorkgroups(groups.x, groups.y);
		else compute.DispatchWorkgroupsIndirect(m_indirectBuffer, 0);
		compute.End();
	} };
	const glm::uvec2 tiles{ (m_width + 7) / 8, (m_height + 7) / 8 }, fogTiles{ (m_width / 4 + 8) / 8, (m_height / 4 + 8) / 8 };

	encoder.ClearBuffer(m_visibleBuffer, 0, 32);
	encoder.ClearBuffer(m_moverBuffer, 0, s_mover_words * 4);
	if (m_particleCount > 0) dispatch(m_moveParticles, m_particleMoveGroup, nullptr, { (m_particleCount + 63) / 64, 1 });
	if (m_partCount > 0) dispatch(m_splat, m_splatGroup, nullptr, { m_partCount, 1 });
	{
		wgpu::RenderPassColorAttachment colour{};
		colour.view = m_partKeys.CreateView();
		colour.loadOp = wgpu::LoadOp::Clear;
		colour.storeOp = wgpu::StoreOp::Store;
		wgpu::RenderPassDepthStencilAttachment depth{};
		depth.view = m_partDepth.CreateView();
		depth.depthLoadOp = wgpu::LoadOp::Clear;
		depth.depthStoreOp = wgpu::StoreOp::Store;
		depth.depthClearValue = 0.0f;
		wgpu::RenderPassDescriptor descriptor{};
		descriptor.colorAttachmentCount = 1;
		descriptor.colorAttachments = &colour;
		descriptor.depthStencilAttachment = &depth;
		descriptor.timestampWrites = timed("GPU ms: mv parts");
		auto pass{ encoder.BeginRenderPass(&descriptor) };
		pass.SetPipeline(m_partPipeline);
		pass.SetBindGroup(0, m_sceneGroups[m_flip]);
		if (m_partCount > 0) pass.Draw(36, m_partCount);
		if (m_particleCount > 0)
		{
			pass.SetPipeline(m_particlePipeline);
			pass.SetBindGroup(1, m_particleDrawGroup);
			pass.Draw(18, m_particleCount);
		}
		pass.End();
	}
	{
		wgpu::RenderPassColorAttachment clearStyled{};
		clearStyled.view = m_tileStyled.CreateView();
		clearStyled.loadOp = wgpu::LoadOp::Clear;
		clearStyled.storeOp = wgpu::StoreOp::Store;
		wgpu::RenderPassDescriptor clearDesc{};
		clearDesc.colorAttachmentCount = 1;
		clearDesc.colorAttachments = &clearStyled;
		encoder.BeginRenderPass(&clearDesc).End();
	}
	const bool hasOpening{ glm::all(glm::lessThan(m_settings.openings[0].low, m_settings.openings[0].high)) };
	const bool hasMask{ m_settings.heightMask.size.x > 0 && m_settings.heightMask.size.y > 0 && m_settings.heightMask.cell > 0 };
	const bool hasBoxCut{ hasOpening || hasMask };
	const bool hasCylinderCut{ m_settings.cutRadius > 0.0f || m_settings.moreCuts[0].w > 0.0f };
	const auto& seePass{ hasBoxCut ? m_seeBoxCut : (hasCylinderCut ? m_seeCut : m_see) };
	dispatch(seePass, m_knownGroup, &m_seeGroup, tiles);
	if (m_measure.asked && !m_measure.encoded)
	{
		make_measure();
		const glm::vec4 where{ *std::exchange(m_measure.asked, std::nullopt), 0.0f, 0.0f };
		m_queue.WriteBuffer(m_measure.where, 0, &where, sizeof where);
		dispatch(m_measure.pass, create_group(m_device, m_measure.layout, "Microvoxel measure", { bind(0, m_measure.where), bind(1, m_seenDistance), bind(2, m_measure.out) }), nullptr, { 1, 1 });
		encoder.CopyBufferToBuffer(m_measure.out, 0, m_measure.back, 0, 4);
		m_measure.encoded = true;
	}
	dispatch(m_collect, m_faceGroup, &m_collectGroup, tiles);
	dispatch(m_sizeDispatch, m_faceGroup, nullptr, { 1, 1 });
	encoder.CopyBufferToBuffer(m_visibleBuffer, 16, m_indirectBuffer, 0, 12);
	dispatch(m_light, m_knownGroup, nullptr, { 0, 0 });
	dispatch(m_filterNear, m_knownGroup, nullptr, { 0, 0 });
	dispatch(m_filterFar, m_knownGroup, nullptr, { 0, 0 });
	if (m_settings.fogDensity > 0.0f && m_settings.fogSteps > 0) dispatch(m_scatter, m_knownGroup, &m_scatterGroup, fogTiles);
	const bool deepClouds{ m_settings.showSky && m_settings.deepClouds.cover > 0.0f };
	if (deepClouds)
	{
		make_clouds();
		const auto& clouds{ m_settings.deepClouds };
		const std::array values{ glm::vec4{ std::min(clouds.cover, 1.0f), clouds.base, std::max(clouds.depth, 1.0f), 0.0f }, glm::vec4{ clouds.at, 0.0f, 0.0f } };
		m_queue.WriteBuffer(m_cloudBuffer, 0, values.data(), sizeof values);
		dispatch(m_cloudCompose, m_knownGroup, &m_composeGroup, tiles, &m_cloudGroup);
	}
	else dispatch(m_compose, m_knownGroup, &m_composeGroup, tiles);
	if (m_settings.showSky && m_settings.debugView == DebugView::None)
	{
		if (!deepClouds) make_sky();
		dispatch(deepClouds ? m_cloudSky : m_sky, m_knownGroup, &m_composeGroup, tiles, deepClouds ? &m_cloudGroup : nullptr);
	}
	const bool steady{ m_settings.temporalAntiAliasing || m_settings.gather };
	if (m_settings.gather)
	{
		make_gather();
		const glm::vec4 gathered{ static_cast<float>(m_gathered++), m_settings.depthOfField.radius > 0.0f ? 12.0f : 1.0f, 0.0f, 0.0f };
		m_queue.WriteBuffer(m_gatherBuffer, 0, &gathered, sizeof gathered);
		dispatch(m_gather, m_gatherGroups[m_flip], nullptr, tiles);
	}
	else if (steady && m_settings.viewTurns) dispatch(m_steadyTurning, m_steadyGroups[m_flip], &m_axesGroup, tiles);
	else if (steady) dispatch(m_steady, m_steadyGroups[m_flip], nullptr, tiles);
	m_hasHistory = steady;
	const bool warped{ steady && (!m_shocks.empty() || m_settings.heatHaze > 0.0f) };
	if (warped) dispatch(m_warp, m_warpGroups[m_flip], nullptr, tiles);

	const auto draw{ [&](const wgpu::TextureView& view, const wgpu::RenderPipeline& pipeline, const wgpu::BindGroup& group, bool keep, const char* category)
	{
		wgpu::RenderPassColorAttachment colour{};
		colour.view = view;
		colour.loadOp = keep ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear;
		colour.storeOp = wgpu::StoreOp::Store;
		wgpu::RenderPassDescriptor descriptor{};
		descriptor.colorAttachmentCount = 1;
		descriptor.colorAttachments = &colour;
		descriptor.timestampWrites = timed(category);
		auto pass{ encoder.BeginRenderPass(&descriptor) };
		pass.SetPipeline(pipeline);
		pass.SetBindGroup(0, group);
		pass.Draw(3);
		pass.End();
	} };
	std::size_t source{ steady && !warped ? m_flip : 2u };
	const bool lens{ m_settings.depthOfField.radius > 0.0f && !m_settings.gather }, tilts{ m_settings.tiltShift.blur > 0.0f };
	if ((lens || tilts) && !m_canTilt)
	{
		m_tilted = create_texture(m_device, "Microvoxel tilt-shift", m_width, m_height, s_hdr, wgpu::TextureUsage::StorageBinding);
		m_canTilt = true;
		create_target_groups();
	}
	if (lens)
	{
		make_lens();
		dispatch(m_lens, m_tiltGroups[source], nullptr, tiles);
		dispatch(m_lensFill, m_tiltFillGroup, nullptr, tiles);
		source = 2;
	}
	if (tilts)
	{
		dispatch(m_tilt, m_tiltGroups[source], nullptr, tiles);
		dispatch(m_tiltFill, m_tiltFillGroup, nullptr, tiles);
		source = 2;
	}
	if (m_settings.bloom > 0.0f)
	{
		draw(m_bloom.front().CreateView(), m_bloomFirst, m_downGroups[source], false, "GPU ms: mv bloom");
		for (std::size_t i{ 1 }; i < m_bloom.size(); ++i) draw(m_bloom[i].CreateView(), m_bloomDown, m_upGroups[i - 1], false, "GPU ms: mv bloom");
		for (std::size_t i{ m_bloom.size() - 1 }; i > 0; --i) draw(m_bloom[i - 1].CreateView(), m_bloomUp, m_upGroups[i], true, "GPU ms: mv bloom");
	}
	draw(target.view, tonemap_pipeline(target.format, target.sampleCount), m_tonemapGroups[source], false, "GPU ms: mv tone map");
}
