#include "axeng/core/lighting/radiance_cascades.h"
#include "axeng/core/lighting/light_renderer.h"

#include <spdlog/spdlog.h>
#include <tracy/Tracy.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <string_view>

namespace
{
	// #embed paths are resolved relative to this file. The data is not null terminated.
	constexpr unsigned char s_radiance_shader[] = {
#embed "radiance.wgsl"
	};

	constexpr auto s_jump_format{ wgpu::TextureFormat::RG16Uint };
	constexpr auto s_distance_format{ wgpu::TextureFormat::R32Uint };
	constexpr auto s_cascade_format{ wgpu::TextureFormat::RGBA16Float };
	constexpr std::uint32_t s_max_cascades{ 7 };
	constexpr std::uint32_t s_max_texels{ 4096 };
	// The most texels in a grid, about 45 bytes each over the targets (and a second set while the density fades): the
	// browser's GPU process gives far less memory than native.
#ifdef __EMSCRIPTEN__
	constexpr std::uint64_t s_max_area{ 2560ull * 1600ull };
#else
	constexpr std::uint64_t s_max_area{ 4096ull * 2304ull };
#endif
	// Out of memory never lowers the budget below this.
	constexpr std::uint64_t s_min_area{ 512ull * 512ull };
	std::atomic<std::uint64_t> s_area_budget{ s_max_area };
	// Uniform slots, one per pass, at the minimum dynamic offset alignment.
	constexpr std::uint32_t s_slot_stride{ 256 };
	constexpr std::uint32_t s_slots{ 32 };
	// Values gathered per traced light about its own body: as BODY_VALUES in radiance.wgsl.
	constexpr std::size_t s_body_values{ 5 };
	// Cascade 0's interval, in probe spacings.
	constexpr float s_interval0{ 0.5f };

	struct Uniforms
	{
		glm::vec4 grid{};
		glm::vec4 probes{};
		glm::vec4 cascade{};
		glm::vec4 params{};
		glm::vec4 ambient{};
		glm::vec4 view{};
		glm::vec4 viewport{};
		glm::vec4 previous{};
	};
	static_assert(sizeof(Uniforms) == 128);

	// The interval reach of n cascades, in texels: interval0 * (4^n - 1) / 3.
	float reach_of(std::uint32_t cascades, float interval0) noexcept
	{
		return interval0 * (std::ldexp(1.0f, static_cast<int>(2 * cascades)) - 1.0f) / 3.0f;
	}

	std::uint32_t cascades_for(float reachTexels, float interval0) noexcept
	{
		std::uint32_t count{ 2 };
		while (count < s_max_cascades && reach_of(count, interval0) < reachTexels)
			++count;
		return count;
	}
}

std::uint64_t ax::radiance_texel_budget() noexcept
{
	return s_area_budget.load(std::memory_order_relaxed);
}

void ax::set_radiance_texel_budget(std::uint64_t texels) noexcept
{
	s_area_budget.store(std::clamp(texels, s_min_area, s_max_area), std::memory_order_relaxed);
}

void ax::reset_radiance_texel_budget() noexcept
{
	s_area_budget.store(s_max_area, std::memory_order_relaxed);
}

ax::LightView ax::RadianceGrid::view() const noexcept
{
	const glm::vec2 size{ static_cast<float>(width), static_cast<float>(height) };
	return { .viewport = size, .cameraPosition = origin + size * 0.5f / texelsPerPixel, .zoom = texelsPerPixel };
}

ax::RadianceGrid ax::radiance_grid(const LightView& view, const RadianceSettings& settings, float reach,
	float texelsPerPixel) noexcept
{
	RadianceGrid grid{};
	if (view.viewport.x <= 0.0f || view.viewport.y <= 0.0f || view.zoom <= 0.0f)
		return grid;
	const auto divisor{ std::clamp(settings.divisor, 1.0f, 8.0f) };
	grid.probeSpacing = std::clamp<std::uint32_t>(settings.probeSpacing, 1, 2);
	// Texels a power of the square root of two in world pixels, the nearest to divisor screen pixels: the probes then stay
	// where they are in the world as the view zooms (within a half octave), instead of every zoom shifting them all, and
	// the light sampled at them, which would flicker.
	grid.texelsPerPixel = texelsPerPixel > 0.0f ? texelsPerPixel
		: std::exp2(std::round(std::log2(view.zoom / divisor) * 2.0f) * 0.5f);
	const auto halfView{ view.viewport * 0.5f / view.zoom };
	const auto margin{ std::clamp(settings.margin, 0.0f,
		std::max(halfView.x, halfView.y) * 2.0f * std::max(settings.maxMarginFraction, 0.0f)) };
	auto low{ view.cameraPosition - halfView - margin };
	auto high{ view.cameraPosition + halfView + margin };
	// Too many texels: coarsen the grid rather than drop the margin.
	const auto texels{ (high - low) * grid.texelsPerPixel };
	// (Within a side or the area, less a little for the snapping's padding.)
	const auto areaOver{ std::sqrt(texels.x * texels.y / static_cast<float>(radiance_texel_budget())) * 1.05f };
	const auto over{ std::max(std::max(texels.x, texels.y) / static_cast<float>(s_max_texels - 128), areaOver) };
	if (over > 1.0f)
		grid.texelsPerPixel /= std::exp2(std::ceil(std::log2(over) * 2.0f) * 0.5f);

	const auto interval0{ s_interval0 * static_cast<float>(grid.probeSpacing) };
	grid.cascades = cascades_for(std::max(reach, 1.0f) * grid.texelsPerPixel, interval0);
	// Snapped to the coarsest probe spacing, in texels and in world pixels.
	const auto snap{ grid.probeSpacing << (grid.cascades - 1) };
	const auto snapWorld{ static_cast<float>(snap) / grid.texelsPerPixel };
	grid.origin = glm::floor(low / snapWorld) * snapWorld;
	// Sized for wherever the snapping puts the origin (it lies less than one snap below low), so the grid keeps its size
	// as the view moves: sized from the origin, it gained and lost a column as the snapping moved, and every change made
	// all its targets again and traced afresh.
	const auto extent{ (high - low) * grid.texelsPerPixel + glm::vec2{ static_cast<float>(snap) } };
	const auto padded{ [&](float texelsNeeded)
	{
		return std::max<std::uint32_t>(snap, static_cast<std::uint32_t>(std::ceil(texelsNeeded / static_cast<float>(snap))) * snap);
	} };
	grid.width = std::min(padded(extent.x), s_max_texels / snap * snap);
	grid.height = std::min(padded(extent.y), s_max_texels / snap * snap);
	return grid;
}

bool ax::radiance_traces(const Light2D& light, const RadianceGrid& grid, const RadianceSettings& settings) noexcept
{
	// Marched lights are drawn, not traced.
	if (!settings.enabled || grid.width == 0 || light.shadows <= 0.0f || light.shadows >= 1.5f || light.length > 0.0f || light.intensity <= 0.0f
		|| light.radius * grid.texelsPerPixel < settings.minLightTexels)
		return false;
	const auto inset{ std::max(light.sourceRadius, 2.5f * static_cast<float>(grid.probeSpacing) / grid.texelsPerPixel) };
	const auto low{ grid.world_min() + inset };
	const auto high{ grid.world_max() - inset };
	return light.position.x >= low.x && light.position.y >= low.y && light.position.x <= high.x && light.position.y <= high.y;
}

ax::Light2D ax::radiance_near_part(const Light2D& light, const RadianceGrid& grid) noexcept
{
	// In texels, as radiance.wgsl: the source as drawn, then twice it plus four probe spacings.
	const auto spacing{ static_cast<float>(grid.probeSpacing) };
	const auto source{ std::max(light.sourceRadius * grid.texelsPerPixel, 2.5f * spacing) };
	const auto reach{ source * radiance_near_scale + radiance_near_spacings * spacing };
	auto part{ light };
	part.sourceRadius = source / grid.texelsPerPixel;
	part.nearReach = std::min(reach / grid.texelsPerPixel, light.radius);
	// Its shadows are marched: exact, and steady as it moves.
	part.shadows = Light2D::marched_shadows;
	return part;
}

bool ax::RadianceCascades::init(const wgpu::Device& device, wgpu::TextureFormat lightMapFormat)
{
	if (m_cascadePipeline && m_device.Get() == device.Get() && m_lightMapFormat == lightMapFormat)
		return true;
	m_device = device;
	m_lightMapFormat = lightMapFormat;
	m_width = m_height = m_probeSpacing = 0;
	m_ready = false;

	wgpu::ShaderSourceWGSL source{};
	source.code = { reinterpret_cast<const char*>(s_radiance_shader), sizeof(s_radiance_shader) };
	wgpu::ShaderModuleDescriptor shaderDesc{};
	shaderDesc.nextInChain = &source;
	shaderDesc.label = "Radiance cascades shader";
	const auto shader{ device.CreateShaderModule(&shaderDesc) };

	std::array<wgpu::BindGroupLayoutEntry, 10> entries{};
	const auto stages{ wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment };
	// How far each light's own body reaches: written by the combine pass (8), read by the cascades (9).
	entries[8].binding = 8;
	entries[8].visibility = wgpu::ShaderStage::Fragment;
	entries[8].buffer.type = wgpu::BufferBindingType::Storage;
	entries[9].binding = 9;
	entries[9].visibility = wgpu::ShaderStage::Fragment;
	entries[9].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
	entries[0].binding = 0;
	entries[0].visibility = stages;
	entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
	entries[0].buffer.hasDynamicOffset = true;
	entries[0].buffer.minBindingSize = sizeof(Uniforms);
	for (const auto binding : { 1u, 2u, 4u, 7u })
	{
		entries[binding].binding = binding;
		entries[binding].visibility = wgpu::ShaderStage::Fragment;
		entries[binding].texture.sampleType = wgpu::TextureSampleType::Float;
		entries[binding].texture.viewDimension = wgpu::TextureViewDimension::e2D;
	}
	entries[3].binding = 3;
	entries[3].visibility = wgpu::ShaderStage::Fragment;
	entries[3].texture.sampleType = wgpu::TextureSampleType::Uint;
	entries[3].texture.viewDimension = wgpu::TextureViewDimension::e2D;
	entries[5].binding = 5;
	entries[5].visibility = wgpu::ShaderStage::Fragment;
	entries[5].sampler.type = wgpu::SamplerBindingType::Filtering;
	entries[6].binding = 6;
	entries[6].visibility = stages;
	entries[6].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
	wgpu::BindGroupLayoutDescriptor layoutDesc{};
	layoutDesc.entryCount = entries.size();
	layoutDesc.entries = entries.data();
	m_layout = device.CreateBindGroupLayout(&layoutDesc);
	wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{};
	pipelineLayoutDesc.bindGroupLayoutCount = 1;
	pipelineLayoutDesc.bindGroupLayouts = &m_layout;
	const auto pipelineLayout{ device.CreatePipelineLayout(&pipelineLayoutDesc) };

	const auto pipeline{ [&](const char* vertex, const char* fragment, std::initializer_list<wgpu::TextureFormat> formats,
		const wgpu::BlendState* blend = nullptr)
	{
		std::array<wgpu::ColorTargetState, 2> targets{};
		std::uint32_t count{};
		for (const auto format : formats)
		{
			targets[count].format = format;
			targets[count].writeMask = wgpu::ColorWriteMask::All;
			targets[count].blend = blend;
			++count;
		}
		wgpu::FragmentState fragmentState{};
		fragmentState.module = shader;
		fragmentState.entryPoint = fragment;
		fragmentState.targetCount = count;
		fragmentState.targets = targets.data();
		wgpu::RenderPipelineDescriptor desc{};
		desc.label = fragment;
		desc.layout = pipelineLayout;
		desc.vertex.module = shader;
		desc.vertex.entryPoint = vertex;
		desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
		desc.primitive.cullMode = wgpu::CullMode::None;
		desc.multisample.count = 1;
		desc.multisample.mask = ~0u;
		desc.fragment = &fragmentState;
		return device.CreateRenderPipeline(&desc);
	} };
	m_circlePipeline = pipeline("vs_circle", "fs_instance", { radiance_scene_format });
	m_emitterPipeline = pipeline("vs_emitter", "fs_emitter", { radiance_scene_format });
	m_seedPipeline = pipeline("vs_full", "fs_seed", { s_jump_format });
	m_jumpPipeline = pipeline("vs_full", "fs_jump", { s_jump_format });
	m_distancePipeline = pipeline("vs_full", "fs_distance", { s_distance_format });
	m_resolvePipeline = pipeline("vs_full", "fs_resolve", { lightMapFormat });
	// constant * this + (1 - constant) * what is there.
	wgpu::BlendState fade{};
	fade.color = { wgpu::BlendOperation::Add, wgpu::BlendFactor::Constant, wgpu::BlendFactor::OneMinusConstant };
	fade.alpha = fade.color;
	m_resolveBlendPipeline = pipeline("vs_full", "fs_resolve", { lightMapFormat }, &fade);
	m_cascadePipeline = pipeline("vs_full", "fs_cascade", { s_cascade_format });
	m_combinePipeline = pipeline("vs_full", "fs_combine", { radiance_scene_format });
	m_stampPipeline = pipeline("vs_full", "fs_stamp", { radiance_scene_format });
	m_interiorPipeline = pipeline("vs_full", "fs_interior", { radiance_scene_format });

	wgpu::BufferDescriptor uniformDesc{};
	uniformDesc.size = s_slot_stride * s_slots;
	uniformDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Uniform;
	uniformDesc.label = "Radiance cascades uniforms";
	m_uniforms = gpu::create_buffer(device, uniformDesc, "Lighting");
	wgpu::BufferDescriptor bodiesDesc{};
	bodiesDesc.size = radiance_max_lights * s_body_values * sizeof(std::uint32_t);
	bodiesDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Storage;
	bodiesDesc.label = "Radiance light bodies";
	m_bodies = gpu::create_buffer(device, bodiesDesc, "Lighting");
	// Stand-ins for whichever of the two body bindings a pass does not use (a buffer cannot be both at once).
	bodiesDesc.size = 16;
	bodiesDesc.label = "Radiance light bodies stand-in (written)";
	m_bodiesWriteStandIn = gpu::create_buffer(device, bodiesDesc, "Lighting");
	bodiesDesc.label = "Radiance light bodies stand-in (read)";
	m_bodiesReadStandIn = gpu::create_buffer(device, bodiesDesc, "Lighting");
	m_lights = {};
	m_circles = {};
	m_lightCapacity = m_circleCapacity = 0;
	ensure_storage(device, m_lights, m_lightCapacity, 64, "Radiance lights");
	ensure_storage(device, m_circles, m_circleCapacity, 64, "Radiance circles");

	wgpu::SamplerDescriptor samplerDesc{};
	samplerDesc.addressModeU = wgpu::AddressMode::ClampToEdge;
	samplerDesc.addressModeV = wgpu::AddressMode::ClampToEdge;
	samplerDesc.magFilter = wgpu::FilterMode::Linear;
	samplerDesc.minFilter = wgpu::FilterMode::Linear;
	m_sampler = device.CreateSampler(&samplerDesc);

	const auto dummy{ [&](wgpu::TextureFormat format, const char* label)
	{
		wgpu::TextureDescriptor desc{};
		desc.label = label;
		desc.size = { 1, 1 };
		desc.format = format;
		desc.usage = wgpu::TextureUsage::TextureBinding;
		Target target{ gpu::create_texture(device, desc, "Lighting"), {} };
		target.view = target.texture.CreateView();
		return target;
	} };
	m_dummyFloat = dummy(wgpu::TextureFormat::RGBA16Float, "Radiance dummy float");
	m_dummyUint = dummy(wgpu::TextureFormat::R32Uint, "Radiance dummy uint");

	if (!m_circlePipeline || !m_emitterPipeline || !m_seedPipeline || !m_jumpPipeline || !m_distancePipeline
		|| !m_resolvePipeline || !m_resolveBlendPipeline || !m_cascadePipeline || !m_combinePipeline || !m_stampPipeline
		|| !m_interiorPipeline)
	{
		spdlog::error("Failed to create the radiance cascades pipelines.");
		m_cascadePipeline = {};
		return false;
	}
	return true;
}

void ax::RadianceCascades::ensure_storage(const wgpu::Device& device, gpu::TrackedBuffer& buffer, std::size_t& capacity,
	std::size_t bytes, const char* label)
{
	if (buffer && capacity >= bytes)
		return;
	capacity = std::bit_ceil(std::max<std::size_t>(bytes, 4096));
	wgpu::BufferDescriptor desc{};
	desc.size = capacity;
	desc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Storage;
	desc.label = label;
	buffer = gpu::create_buffer(device, desc, "Lighting");
}

void ax::RadianceCascades::release_targets()
{
	for (auto* target : { &m_occluders, &m_discs, &m_scene, &m_jump[0], &m_jump[1], &m_distance, &m_cascade[0], &m_cascade[1], &m_interior })
	{
		if (target->texture)
			target->texture.Destroy();
		*target = {};
	}
	m_resolveGroup = {};
}

bool ax::RadianceCascades::ensure_targets(const wgpu::Device& device, std::uint32_t width, std::uint32_t height,
	std::uint32_t probeSpacing)
{
	if (m_width == width && m_height == height && m_probeSpacing == probeSpacing && m_scene.texture)
		return true;
	const auto make{ [&](std::uint32_t w, std::uint32_t h, wgpu::TextureFormat format, const char* label)
	{
		wgpu::TextureDescriptor desc{};
		desc.label = label;
		desc.size = { w, h };
		desc.format = format;
		desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::RenderAttachment;
		Target target{ gpu::create_texture(device, desc, "Lighting"), {} };
		if (target.texture)
			target.view = target.texture.CreateView();
		return target;
	} };
	// The old targets go first, so the new ones need not fit beside them (nothing this frame has used them yet).
	release_targets();
	// Out of memory makes valid looking but unusable textures: caught here, acted on in encode when it is reported.
	device.PushErrorScope(wgpu::ErrorFilter::OutOfMemory);
	m_occluders = make(width, height, radiance_scene_format, "Radiance occluders");
	m_discs = make(width, height, radiance_scene_format, "Radiance light discs");
	m_scene = make(width, height, radiance_scene_format, "Radiance scene");
	m_jump[0] = make(width, height, s_jump_format, "Radiance jump flood A");
	m_jump[1] = make(width, height, s_jump_format, "Radiance jump flood B");
	m_distance = make(width, height, s_distance_format, "Radiance distance");
	m_cascade[0] = make(width / probeSpacing, height / probeSpacing, s_cascade_format, "Radiance cascade A");
	m_cascade[1] = make(width / probeSpacing, height / probeSpacing, s_cascade_format, "Radiance cascade B");
	m_interior = make(width, height, radiance_scene_format, "Radiance interior light");
	device.PopErrorScope(wgpu::CallbackMode::AllowSpontaneous,
		[flag = m_outOfMemory](wgpu::PopErrorScopeStatus status, wgpu::ErrorType type, wgpu::StringView)
		{
			if (status == wgpu::PopErrorScopeStatus::Success && type == wgpu::ErrorType::OutOfMemory)
				flag->store(true);
		});
	const bool ok{ m_occluders.view && m_discs.view && m_scene.view && m_jump[0].view && m_jump[1].view && m_distance.view
		&& m_cascade[0].view && m_cascade[1].view && m_interior.view };
	m_width = ok ? width : 0;
	m_height = ok ? height : 0;
	m_probeSpacing = ok ? probeSpacing : 0;
	return ok;
}

wgpu::BindGroup ax::RadianceCascades::bind(const wgpu::Device& device, const wgpu::TextureView& a,
	const wgpu::TextureView& b, const wgpu::TextureView& uintTexture, const wgpu::TextureView& filtered,
	const wgpu::TextureView& e, const wgpu::Buffer& storage, Bodies bodies) const
{
	const auto orFloat{ [this](const wgpu::TextureView& view) { return view ? view : m_dummyFloat.view; } };
	std::array<wgpu::BindGroupEntry, 10> entries{};
	entries[8].binding = 8;
	entries[8].buffer = bodies == Bodies::write ? m_bodies : m_bodiesWriteStandIn;
	entries[9].binding = 9;
	entries[9].buffer = bodies == Bodies::read ? m_bodies : m_bodiesReadStandIn;
	entries[0].binding = 0;
	entries[0].buffer = m_uniforms;
	entries[0].size = sizeof(Uniforms);
	entries[1].binding = 1;
	entries[1].textureView = orFloat(a);
	entries[2].binding = 2;
	entries[2].textureView = orFloat(b);
	entries[3].binding = 3;
	entries[3].textureView = uintTexture ? uintTexture : m_dummyUint.view;
	entries[4].binding = 4;
	entries[4].textureView = orFloat(filtered);
	entries[5].binding = 5;
	entries[5].sampler = m_sampler;
	entries[6].binding = 6;
	entries[6].buffer = storage ? storage : wgpu::Buffer{ m_lights };
	entries[7].binding = 7;
	entries[7].textureView = orFloat(e);
	wgpu::BindGroupDescriptor desc{};
	desc.layout = m_layout;
	desc.entryCount = entries.size();
	desc.entries = entries.data();
	return device.CreateBindGroup(&desc);
}

void ax::RadianceCascades::encode(const wgpu::Device& device, const wgpu::Queue& queue, wgpu::CommandEncoder& encoder,
	const RadianceGrid& grid, const RadianceSettings& settings, const LightView& view, std::uint32_t lightMapDivisor,
	glm::vec3 ambient, std::span<const Light2D> lights, std::span<const RadianceCircle> circles,
	const OccluderDraw& occluders, const Previous& previous, std::uint64_t occluderSignature)
{
	ZoneScopedN("RadianceCascades::encode");
	m_reused = false;
	// Lights: three vec4s each.
	m_lightScratch.clear();
	for (const auto& light : lights)
	{
		const auto colour{ light.colour * light.intensity };
		m_lightScratch.insert(m_lightScratch.end(), { light.position.x, light.position.y, light.radius, light.sourceRadius,
			colour.r, colour.g, colour.b, light.falloff,
			light.direction.x, light.direction.y, light.coneInner, light.coneOuter });
	}
	// Everything the cascade passes read (not what only the resolve does: the view, ambient, sky occlusion's strength,
	// the debug view; nor last frame's light map, so bounce light holds while nothing else changes).
	// The lights' colours go in last: what comes before them is the shape of the scene.
	std::uint64_t signature{ 14695981039346656037ull };
	const auto mix{ [&signature](const void* data, std::size_t bytes)
	{
		const auto* p{ static_cast<const unsigned char*>(data) };
		for (std::size_t index{}; index < bytes; ++index) signature = (signature ^ p[index]) * 1099511628211ull;
	} };
	// (Whether there is a last frame's light map at all counts: the first frame with one traces bounce light.)
	const float gridValues[]{ grid.origin.x, grid.origin.y, grid.texelsPerPixel, settings.aoRange, settings.bounce,
		settings.bilinearFix ? static_cast<float>(settings.fixCascades) : 0.0f,
		previous.lightMap && settings.bounce > 0.0f ? 1.0f : 0.0f };
	const std::uint32_t gridSizes[]{ grid.width, grid.height, grid.cascades, grid.probeSpacing };
	mix(gridValues, sizeof(gridValues));
	mix(gridSizes, sizeof(gridSizes));
	const auto step{ radiance_still_step(grid) };
	for (auto circle : circles)
	{
		circle.centre = radiance_still(circle.centre, step);
		mix(&circle, sizeof(circle));
	}
	mix(&occluderSignature, sizeof(occluderSignature));
	for (std::size_t light{}; light < m_lightScratch.size(); light += 12)
	{
		const glm::vec2 position{ radiance_still(glm::vec2{ m_lightScratch[light], m_lightScratch[light + 1] }, step) };
		mix(&position, sizeof(position));
		mix(&m_lightScratch[light + 2], 2 * sizeof(float));
		mix(&m_lightScratch[light + 7], 5 * sizeof(float));
	}
	const auto shapeSignature{ signature };
	for (std::size_t light{}; light < m_lightScratch.size(); light += 12)
		mix(&m_lightScratch[light + 4], 3 * sizeof(float));
	// Sprite occluders drawn without a signature could be anything: never reused.
	// The targets did not fit: drop them and coarsen every later grid. Skipped this frame (lit analytically).
	if (m_outOfMemory->exchange(false))
	{
		const auto area{ static_cast<std::uint64_t>(m_width) * m_height };
		set_radiance_texel_budget(std::min(radiance_texel_budget(), (area > 0 ? area : radiance_texel_budget()) / 2));
		spdlog::warn("Radiance cascades: out of GPU memory at {}x{}, texel budget now {}.", m_width, m_height,
			radiance_texel_budget());
		release_targets();
		m_width = m_height = m_probeSpacing = 0;
		m_ready = false;
		m_stats = {};
		return;
	}
	const bool knowable{ !occluders || occluderSignature != 0 };
	if (knowable && m_ready && signature == m_signature && m_width == grid.width && m_height == grid.height)
	{
		refresh_resolve(queue, view, lightMapDivisor, ambient, &settings);
		m_reused = true;
		return;
	}
	// Only the lights' colours changed, and the last trace is recent enough: it is resolved again, and traced on a later
	// frame.
	const bool sameShape{ knowable && m_ready && shapeSignature == m_shapeSignature };
	if (sameShape && ++m_sinceTrace < std::max(settings.traceInterval, 1u))
	{
		refresh_resolve(queue, view, lightMapDivisor, ambient, &settings);
		m_reused = true;
		return;
	}
	m_sinceTrace = 0;
	m_signature = knowable ? signature : 0;
	m_shapeSignature = knowable ? shapeSignature : 0;
	m_ready = false;
	m_stats = {};
	if (!m_cascadePipeline || grid.width == 0 || grid.height == 0
		|| !ensure_targets(device, grid.width, grid.height, grid.probeSpacing))
		return;

	// Bound even with no lights.
	ensure_storage(device, m_lights, m_lightCapacity, std::max<std::size_t>(m_lightScratch.size(), 12) * sizeof(float),
		"Radiance lights");
	if (!m_lightScratch.empty())
		queue.WriteBuffer(m_lights, 0, m_lightScratch.data(), m_lightScratch.size() * sizeof(float));
	// The combine pass finds each light's body afresh.
	m_bodyScratch.assign(std::max<std::size_t>(lights.size(), 1) * s_body_values, 0u);
	queue.WriteBuffer(m_bodies, 0, m_bodyScratch.data(), m_bodyScratch.size() * sizeof(std::uint32_t));
	if (!circles.empty())
	{
		ensure_storage(device, m_circles, m_circleCapacity, circles.size_bytes(), "Radiance circles");
		queue.WriteBuffer(m_circles, 0, circles.data(), circles.size_bytes());
	}

	const auto width{ static_cast<float>(grid.width) };
	const auto height{ static_cast<float>(grid.height) };
	const auto spacing{ static_cast<float>(grid.probeSpacing) };
	const auto interval0{ s_interval0 * spacing };
	// The last cascade whose interval ends within the sky occlusion range keeps its visibility.
	const auto aoTexels{ settings.aoRange * grid.texelsPerPixel };
	float aoCascade{ -1.0f };
	for (std::uint32_t c{}; c < grid.cascades && reach_of(c + 1, interval0) <= std::max(aoTexels, interval0); ++c)
		aoCascade = static_cast<float>(c);
	const bool hasPrevious{ previous.lightMap && settings.bounce > 0.0f };
	Uniforms base{
		.grid = { width, height, grid.origin.x, grid.origin.y },
		.probes = { width / spacing, height / spacing, spacing, grid.texelsPerPixel },
		.cascade = { 0.0f, static_cast<float>(grid.cascades), interval0, aoCascade },
		.params = { 0.0f, settings.bounce, std::clamp(settings.aoStrength, 0.0f, 1.0f), static_cast<float>(settings.debugView) },
		.ambient = { ambient, hasPrevious ? 1.0f : 0.0f },
		.view = { view.cameraPosition, std::max(view.zoom, 0.001f), static_cast<float>(std::max(lightMapDivisor, 1u)) },
		.viewport = { view.viewport, previous.view.viewport },
		.previous = { previous.view.cameraPosition, std::max(previous.view.zoom, 0.001f), settings.bilinearFix ? static_cast<float>(settings.fixCascades) : 0.0f },
	};

	// Slots: 0 scene and resolve, 1 seed and distance, then one per jump, then one per cascade.
	std::array<std::uint8_t, s_slot_stride * s_slots> slots{};
	std::uint32_t used{};
	const auto slot{ [&](const Uniforms& uniforms)
	{
		const auto offset{ used * s_slot_stride };
		std::memcpy(slots.data() + offset, &uniforms, sizeof(uniforms));
		++used;
		return offset;
	} };
	const auto sceneOffset{ slot(base) };
	std::vector<std::uint32_t> jumps{};
	for (auto step{ std::bit_ceil(std::max(grid.width, grid.height)) / 2 }; step >= 1; step /= 2)
		jumps.push_back(step);
	// One more single step pass (JFA+1) mends most of the flood's errors.
	jumps.push_back(1);
	std::vector<std::uint32_t> jumpOffsets{};
	for (const auto step : jumps)
	{
		auto uniforms{ base };
		uniforms.params.x = static_cast<float>(step);
		jumpOffsets.push_back(slot(uniforms));
	}
	std::vector<std::uint32_t> cascadeOffsets(grid.cascades);
	for (std::uint32_t c{}; c < grid.cascades; ++c)
	{
		auto uniforms{ base };
		uniforms.cascade.x = static_cast<float>(c);
		cascadeOffsets[c] = slot(uniforms);
	}
	queue.WriteBuffer(m_uniforms, 0, slots.data(), used * s_slot_stride);

	const auto beginPass{ [&](std::initializer_list<wgpu::TextureView> views, const char* label)
	{
		std::array<wgpu::RenderPassColorAttachment, 2> attachments{};
		std::uint32_t count{};
		for (const auto& target : views)
		{
			attachments[count].view = target;
			attachments[count].depthSlice = wgpu::kDepthSliceUndefined;
			attachments[count].loadOp = wgpu::LoadOp::Clear;
			attachments[count].storeOp = wgpu::StoreOp::Store;
			attachments[count].clearValue = { 0.0, 0.0, 0.0, 0.0 };
			++count;
		}
		wgpu::RenderPassDescriptor desc{};
		desc.label = label;
		desc.colorAttachmentCount = count;
		desc.colorAttachments = attachments.data();
		// Timed by stage (GpuPassTimer): the scene, putting it together, the distance field, the cascades.
		if (m_timer)
		{
			const std::string_view name{ label };
			desc.timestampWrites = m_timer->pass(name.starts_with("Radiance cascade") ? "GPU ms: shadow cascades"
				: name == "Radiance occluders" || name == "Radiance light discs" ? "GPU ms: shadow scene"
				: name.starts_with("Radiance scene") ? "GPU ms: shadow combine" : "GPU ms: shadow distance field");
		}
		return encoder.BeginRenderPass(&desc);
	} };
	const auto fullscreen{ [&](const wgpu::RenderPipeline& pipeline, const wgpu::TextureView& target,
		const wgpu::BindGroup& group, std::uint32_t offset, const char* label)
	{
		auto pass{ beginPass({ target }, label) };
		pass.SetPipeline(pipeline);
		pass.SetBindGroup(0, group, 1, &offset);
		pass.Draw(3);
		pass.End();
	} };

	{
		ZoneScopedN("RadianceCascades::scene");
		auto pass{ beginPass({ m_occluders.view }, "Radiance occluders") };
		if (!circles.empty())
		{
			const auto group{ bind(device, {}, {}, {}, {}, {}, m_circles) };
			pass.SetPipeline(m_circlePipeline);
			pass.SetBindGroup(0, group, 1, &sceneOffset);
			pass.Draw(6, static_cast<std::uint32_t>(circles.size()));
		}
		if (occluders)
			occluders(pass, grid.view());
		pass.End();
		auto discs{ beginPass({ m_discs.view }, "Radiance light discs") };
		if (!lights.empty())
		{
			const auto group{ bind(device, {}, {}, {}, {}, {}, m_lights) };
			discs.SetPipeline(m_emitterPipeline);
			discs.SetBindGroup(0, group, 1, &sceneOffset);
			discs.Draw(6, static_cast<std::uint32_t>(lights.size()));
		}
		discs.End();
	}
	fullscreen(m_combinePipeline, m_scene.view, bind(device, m_occluders.view, m_discs.view, {}, {}, {}, m_lights,
		Bodies::write), sceneOffset, "Radiance scene");
	// Stamped into the occluders' target, done with, which then becomes the scene (and the scene's the next occluders').
	fullscreen(m_stampPipeline, m_occluders.view, bind(device, m_scene.view, {}, {}, {}, {}, m_lights, Bodies::read),
		sceneOffset, "Radiance scene bodies");
	std::swap(m_occluders, m_scene);

	{
		ZoneScopedN("RadianceCascades::distance");
		fullscreen(m_seedPipeline, m_jump[0].view, bind(device, m_scene.view, {}, {}, {}, {}, {}), sceneOffset, "Radiance seed");
		const std::array jumpGroups{ bind(device, {}, {}, m_jump[0].view, {}, {}, {}),
			bind(device, {}, {}, m_jump[1].view, {}, {}, {}) };
		std::size_t current{};
		for (std::size_t index{}; index < jumps.size(); ++index)
		{
			fullscreen(m_jumpPipeline, m_jump[1 - current].view, jumpGroups[current], jumpOffsets[index], "Radiance jump");
			current = 1 - current;
		}
		fullscreen(m_distancePipeline, m_distance.view, bind(device, m_scene.view, {}, m_jump[current].view, {}, {}, {}),
			sceneOffset, "Radiance distance");
	}

	{
		ZoneScopedN("RadianceCascades::cascades");
		const auto previousLight{ hasPrevious ? previous.lightMap : wgpu::TextureView{} };
		// Writing cascade c into m_cascade[c % 2] reads cascade c + 1 from the other one.
		const std::array groups{
			bind(device, {}, m_scene.view, m_distance.view, m_cascade[1].view, previousLight, m_lights, Bodies::read),
			bind(device, {}, m_scene.view, m_distance.view, m_cascade[0].view, previousLight, m_lights, Bodies::read) };
		for (auto c{ static_cast<int>(grid.cascades) - 1 }; c >= 0; --c)
			fullscreen(m_cascadePipeline, m_cascade[c % 2].view, groups[c % 2], cascadeOffsets[static_cast<std::size_t>(c)],
				"Radiance cascade");
	}

	// The light inside occluders, at each texel near one, for the resolve to sample.
	fullscreen(m_interiorPipeline, m_interior.view, bind(device, {}, m_scene.view, m_distance.view, m_cascade[0].view, {}, {}),
		sceneOffset, "Radiance cascade interior");
	m_resolveGroup = bind(device, {}, m_scene.view, m_distance.view, m_cascade[0].view, m_interior.view, {});
	m_grid = grid;
	m_resolveOffset = sceneOffset;
	std::memcpy(m_resolveUniforms.data(), &base, sizeof(base));
	m_ready = true;
	m_stats = { grid.width, grid.height, grid.cascades, static_cast<std::uint32_t>(lights.size()),
		static_cast<std::uint32_t>(circles.size()) };
}

ax::RadianceCascades::MarchInputs ax::RadianceCascades::march_inputs(bool current) const noexcept
{
	if (!current || !m_ready)
		return { .distance = m_dummyUint.view, .scene = m_dummyFloat.view };
	return { .distance = m_distance.view, .scene = m_scene.view,
		.grid = { m_grid.origin, m_grid.texelsPerPixel, 1.0f },
		.size = { static_cast<float>(m_grid.width), static_cast<float>(m_grid.height), 0.0f, 0.0f } };
}

void ax::RadianceCascades::refresh_resolve(const wgpu::Queue& queue, const LightView& view, std::uint32_t lightMapDivisor,
	glm::vec3 ambient, const RadianceSettings* settings)
{
	if (!m_ready)
		return;
	// As in encode: ambient (rgb), view and viewport (xy) of the scene and resolve slot, and with settings sky
	// occlusion's strength and the debug view.
	auto uniforms{ m_resolveUniforms };
	if (settings)
	{
		uniforms[3].z = std::clamp(settings->aoStrength, 0.0f, 1.0f);
		uniforms[3].w = static_cast<float>(settings->debugView);
	}
	uniforms[4] = { ambient, uniforms[4].w };
	uniforms[5] = { view.cameraPosition, std::max(view.zoom, 0.001f), static_cast<float>(std::max(lightMapDivisor, 1u)) };
	uniforms[6] = { view.viewport, uniforms[6].z, uniforms[6].w };
	queue.WriteBuffer(m_uniforms, m_resolveOffset, uniforms.data(), sizeof(uniforms));
}

void ax::RadianceCascades::draw_resolve(wgpu::RenderPassEncoder& pass, float weight) const
{
	if (!m_ready || weight <= 0.0f)
		return;
	if (weight < 1.0f)
	{
		pass.SetPipeline(m_resolveBlendPipeline);
		const wgpu::Color constant{ weight, weight, weight, weight };
		pass.SetBlendConstant(&constant);
	}
	else
		pass.SetPipeline(m_resolvePipeline);
	pass.SetBindGroup(0, m_resolveGroup, 1, &m_resolveOffset);
	pass.Draw(3);
}
