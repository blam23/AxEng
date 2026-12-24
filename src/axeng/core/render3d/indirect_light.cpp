#include "axeng/core/render3d/indirect_light.h"

#include <tracy/Tracy.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

namespace
{
	constexpr unsigned char s_indirect_shader[] = {
#embed "indirect_light.wgsl"
	};
	constexpr unsigned char s_cascades_shader[] = {
#embed "indirect_cascades.wgsl"
	};

	// struct CascadeParams in indirect_cascades.wgsl, one per dispatch at its own aligned offset: the sun cache, the
	// cascades 1.. (slot = cascade) and the gather (the last slot).
	struct CascadeParamsGpu
	{
		glm::ivec4 origin;
		glm::uvec4 frame;	// x: frame number, y: which eighth of the sun cache, z: the cascade
	};
	constexpr std::uint64_t s_param_stride{ 256 };
	constexpr std::uint32_t s_gather_slot{ ax::IndirectLight::cascade_count };
	constexpr std::uint32_t s_param_slots{ ax::IndirectLight::cascade_count + 1 };

	// Probes in cascade i, and the directions of cascade i (as in indirect_cascades.wgsl).
	std::uint64_t cascade_probes(std::uint32_t i) noexcept
	{
		const auto size{ ax::IndirectLight::size };
		return static_cast<std::uint64_t>(size.x >> i) * static_cast<std::uint64_t>(size.y >> i) * static_cast<std::uint64_t>(size.z >> i);
	}

	std::uint64_t cascade_dirs(std::uint32_t i) noexcept
	{
		return std::uint64_t{ 6 } << (2 * i);
	}

	// The cascades' kept light: cascade i (1..) keeps probes(i) * dirs(i - 1) entries of 4 bytes (rgb9e5).
	std::uint64_t cascade_light_bytes() noexcept
	{
		std::uint64_t entries{};
		for (std::uint32_t i{ 1 }; i < ax::IndirectLight::cascade_count; ++i) entries += cascade_probes(i) * cascade_dirs(i - 1);
		return entries * 4;
	}

	// Which coarser probes each probe of cascades 1..count-2 sees: a u32 each.
	std::uint64_t probe_visibility_bytes() noexcept
	{
		std::uint64_t probes{};
		for (std::uint32_t i{ 1 }; i + 1 < ax::IndirectLight::cascade_count; ++i) probes += cascade_probes(i);
		return probes * 4;
	}

	// Shared-exponent RGB (as rgb9e5_unpack in indirect_cascades.wgsl).
	std::uint32_t pack_rgb9e5(glm::vec3 colour) noexcept
	{
		constexpr float s_max{ 65408.0f };
		const glm::vec3 c{ glm::clamp(colour, glm::vec3{ 0.0f }, glm::vec3{ s_max }) };
		const float largest{ std::max({ c.r, c.g, c.b }) };
		if (largest <= 0.0f) return 0;
		int exponent{ std::max(-16, static_cast<int>(std::floor(std::log2(largest)))) + 1 + 15 };
		float scale{ std::exp2(static_cast<float>(exponent - 15 - 9)) };
		if (static_cast<int>(std::floor(largest / scale + 0.5f)) == 512)
		{
			scale *= 2.0f;
			++exponent;
		}
		const auto channel{ [&](float v) { return static_cast<std::uint32_t>(std::clamp(std::floor(v / scale + 0.5f), 0.0f, 511.0f)); } };
		return channel(c.r) | channel(c.g) << 9 | channel(c.b) << 18 | static_cast<std::uint32_t>(std::clamp(exponent, 0, 31)) << 27;
	}

	// struct IndirectParams in indirect_light.wgsl.
	struct ParamsGpu
	{
		glm::ivec4 origin;	// the volume's least corner (world voxels); w: rays a voxel
		glm::uvec4 frame;	// x: frame number, y: which eighth of the voxels is updated
	};

	int wrap(int value, int size) noexcept
	{
		const int r{ value % size };
		return r < 0 ? r + size : r;
	}

	std::uint32_t pack_material(const ax::IndirectMaterial& material) noexcept
	{
		if (material.kind == ax::IndirectKind::Empty) return 0;
		const auto channel{ [](float value) { return static_cast<std::uint32_t>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f); } };
		// Alpha is the kind (over 3/4 solid, over 1/4 tinted; the light needs no more), and within it, for traced
		// reflections, how brightly a solid voxel glows or how much a tinted one covers (scene_inputs.wgsl reads them).
		const float glow{ std::max({ material.emission.r, material.emission.g, material.emission.b }) };
		const std::uint32_t alpha{ material.kind == ax::IndirectKind::Solid
			? 255u - static_cast<std::uint32_t>(std::sqrt(std::clamp(glow / 64.0f, 0.0f, 1.0f)) * 50.0f + 0.5f)
			: 77u + static_cast<std::uint32_t>(std::clamp(material.cover, 0.0f, 1.0f) * 102.0f + 0.5f) };
		return channel(material.colour.r) | channel(material.colour.g) << 8 | channel(material.colour.b) << 16 | alpha << 24;
	}
}

namespace ax
{
	bool IndirectLight::init(const wgpu::Device& device, const wgpu::Queue& queue, const wgpu::BindGroupLayout& shadowFrameLayout,
		std::string_view commonShader)
	{
		m_device = device;
		m_queue = queue;

		wgpu::BufferDescriptor stateDesc{};
		stateDesc.label = "IndirectLightState";
		stateDesc.size = state_bytes();
		stateDesc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
		m_state = gpu::create_buffer(m_device, stateDesc, "Scene3D");
		wgpu::BufferDescriptor paramsDesc{};
		paramsDesc.label = "IndirectLightParams";
		paramsDesc.size = sizeof(ParamsGpu);
		paramsDesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
		m_params = gpu::create_buffer(m_device, paramsDesc, "Scene3D");

		wgpu::TextureDescriptor voxelsDesc{};
		voxelsDesc.label = "IndirectLightVoxels";
		voxelsDesc.dimension = wgpu::TextureDimension::e3D;
		voxelsDesc.size = { static_cast<std::uint32_t>(size.x), static_cast<std::uint32_t>(size.y), static_cast<std::uint32_t>(size.z) };
		voxelsDesc.format = wgpu::TextureFormat::RGBA8Unorm;
		voxelsDesc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
		// (Level 0 the voxels, level 2 which bricks of them are empty; level 1 is not used.)
		voxelsDesc.mipLevelCount = 3;
		m_voxels =gpu::create_texture(m_device, voxelsDesc, "Scene3D");
		m_voxelsView = m_voxels.CreateView();

		std::array<wgpu::BindGroupLayoutEntry, 3> entries{};
		entries[0].binding = 0;
		entries[0].visibility = wgpu::ShaderStage::Compute;
		entries[0].buffer.type = wgpu::BufferBindingType::Storage;
		entries[1].binding = 1;
		entries[1].visibility = wgpu::ShaderStage::Compute;
		entries[1].texture.sampleType = wgpu::TextureSampleType::Float;
		entries[1].texture.viewDimension = wgpu::TextureViewDimension::e3D;
		entries[2].binding = 2;
		entries[2].visibility = wgpu::ShaderStage::Compute;
		entries[2].buffer.type = wgpu::BufferBindingType::Uniform;
		wgpu::BindGroupLayoutDescriptor layoutDesc{};
		layoutDesc.label = "IndirectLight";
		layoutDesc.entryCount = entries.size();
		layoutDesc.entries = entries.data();
		m_layout = m_device.CreateBindGroupLayout(&layoutDesc);

		std::array<wgpu::BindGroupEntry, 3> groupEntries{};
		groupEntries[0].binding = 0;
		groupEntries[0].buffer = m_state;
		groupEntries[0].size = state_bytes();
		groupEntries[1].binding = 1;
		groupEntries[1].textureView = m_voxelsView;
		groupEntries[2].binding = 2;
		groupEntries[2].buffer = m_params;
		groupEntries[2].size = sizeof(ParamsGpu);
		wgpu::BindGroupDescriptor groupDesc{};
		groupDesc.label = "IndirectLight";
		groupDesc.layout = m_layout;
		groupDesc.entryCount = groupEntries.size();
		groupDesc.entries = groupEntries.data();
		m_group = m_device.CreateBindGroup(&groupDesc);

		std::string source{ commonShader };
		source.append(reinterpret_cast<const char*>(s_indirect_shader), sizeof(s_indirect_shader));
		wgpu::ShaderSourceWGSL wgsl{};
		wgsl.code = { source.data(), source.size() };
		wgpu::ShaderModuleDescriptor shaderDesc{};
		shaderDesc.nextInChain = &wgsl;
		shaderDesc.label = "IndirectLight";
		const auto shader{ m_device.CreateShaderModule(&shaderDesc) };
		const std::array<wgpu::BindGroupLayout, 2> layouts{ shadowFrameLayout, m_layout };
		wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{};
		pipelineLayoutDesc.bindGroupLayoutCount = layouts.size();
		pipelineLayoutDesc.bindGroupLayouts = layouts.data();
		wgpu::ComputePipelineDescriptor pipelineDesc{};
		pipelineDesc.label = "IndirectLight";
		pipelineDesc.layout = m_device.CreatePipelineLayout(&pipelineLayoutDesc);
		pipelineDesc.compute.module = shader;
		pipelineDesc.compute.entryPoint = "cs_indirect";
		m_pipeline = m_device.CreateComputePipeline(&pipelineDesc);
		const bool cascadesReady{ init_cascades(shadowFrameLayout, commonShader) };
		clear();
		return m_pipeline != nullptr && m_state != nullptr && m_voxels != nullptr && cascadesReady;
	}

	bool IndirectLight::init_cascades(const wgpu::BindGroupLayout& shadowFrameLayout, std::string_view commonShader)
	{
		wgpu::TextureDescriptor emissionDesc{};
		emissionDesc.label = "IndirectLightEmission";
		emissionDesc.dimension = wgpu::TextureDimension::e3D;
		emissionDesc.size = { static_cast<std::uint32_t>(size.x), static_cast<std::uint32_t>(size.y), static_cast<std::uint32_t>(size.z) };
		emissionDesc.format = wgpu::TextureFormat::R32Uint;
		emissionDesc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
		m_emission = gpu::create_texture(m_device, emissionDesc, "Scene3D");
		m_emissionView = m_emission.CreateView();

		const auto buffer{ [&](const char* label, std::uint64_t bytes, wgpu::BufferUsage usage)
		{
			wgpu::BufferDescriptor desc{};
			desc.label = label;
			desc.size = bytes;
			desc.usage = usage;
			return gpu::create_buffer(m_device, desc, "Scene3D");
		} };
		m_sunCache = buffer("IndirectLightSun", std::uint64_t{ voxel_count } * 8, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);
		m_cascadeLight = buffer("IndirectLightCascades", cascade_light_bytes(), wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);
		m_cascadeParams = buffer("IndirectLightCascadeParams", s_param_stride * s_param_slots, wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst);
		m_probeVisibility = buffer("IndirectLightProbeVisibility", probe_visibility_bytes(), wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);

		std::array<wgpu::BindGroupLayoutEntry, 7> entries{};
		for (std::uint32_t i{}; i < entries.size(); ++i)
		{
			entries[i].binding = i;
			entries[i].visibility = wgpu::ShaderStage::Compute;
		}
		entries[0].buffer.type = wgpu::BufferBindingType::Storage;
		entries[1].texture.sampleType = wgpu::TextureSampleType::Float;
		entries[1].texture.viewDimension = wgpu::TextureViewDimension::e3D;
		entries[2].texture.sampleType = wgpu::TextureSampleType::Uint;
		entries[2].texture.viewDimension = wgpu::TextureViewDimension::e3D;
		entries[3].buffer.type = wgpu::BufferBindingType::Storage;
		entries[4].buffer.type = wgpu::BufferBindingType::Storage;
		entries[5].buffer.type = wgpu::BufferBindingType::Uniform;
		entries[5].buffer.hasDynamicOffset = true;
		entries[5].buffer.minBindingSize = sizeof(CascadeParamsGpu);
		entries[6].buffer.type = wgpu::BufferBindingType::Storage;
		wgpu::BindGroupLayoutDescriptor layoutDesc{};
		layoutDesc.label = "IndirectLightCascades";
		layoutDesc.entryCount = entries.size();
		layoutDesc.entries = entries.data();
		m_cascadeLayout = m_device.CreateBindGroupLayout(&layoutDesc);

		std::array<wgpu::BindGroupEntry, 7> groupEntries{};
		for (std::uint32_t i{}; i < groupEntries.size(); ++i) groupEntries[i].binding = i;
		groupEntries[0].buffer = m_state;
		groupEntries[0].size = state_bytes();
		groupEntries[1].textureView = m_voxelsView;
		groupEntries[2].textureView = m_emissionView;
		groupEntries[3].buffer = m_sunCache;
		groupEntries[3].size = std::uint64_t{ voxel_count } * 8;
		groupEntries[4].buffer = m_cascadeLight;
		groupEntries[4].size = cascade_light_bytes();
		groupEntries[5].buffer = m_cascadeParams;
		groupEntries[5].size = sizeof(CascadeParamsGpu);
		groupEntries[6].buffer = m_probeVisibility;
		groupEntries[6].size = probe_visibility_bytes();
		wgpu::BindGroupDescriptor groupDesc{};
		groupDesc.label = "IndirectLightCascades";
		groupDesc.layout = m_cascadeLayout;
		groupDesc.entryCount = groupEntries.size();
		groupDesc.entries = groupEntries.data();
		m_cascadeGroup = m_device.CreateBindGroup(&groupDesc);

		std::string source{ commonShader };
		source.append(reinterpret_cast<const char*>(s_cascades_shader), sizeof(s_cascades_shader));
		wgpu::ShaderSourceWGSL wgsl{};
		wgsl.code = { source.data(), source.size() };
		wgpu::ShaderModuleDescriptor shaderDesc{};
		shaderDesc.nextInChain = &wgsl;
		shaderDesc.label = "IndirectLightCascades";
		const auto shader{ m_device.CreateShaderModule(&shaderDesc) };
		const std::array<wgpu::BindGroupLayout, 2> layouts{ shadowFrameLayout, m_cascadeLayout };
		wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{};
		pipelineLayoutDesc.bindGroupLayoutCount = layouts.size();
		pipelineLayoutDesc.bindGroupLayouts = layouts.data();
		const auto pipelineLayout{ m_device.CreatePipelineLayout(&pipelineLayoutDesc) };
		const auto pipeline{ [&](const char* entry)
		{
			wgpu::ComputePipelineDescriptor desc{};
			desc.label = entry;
			desc.layout = pipelineLayout;
			desc.compute.module = shader;
			desc.compute.entryPoint = entry;
			return m_device.CreateComputePipeline(&desc);
		} };
		m_sunPipeline = pipeline("cs_sun");
		m_visibilityPipeline = pipeline("cs_visibility");
		m_cascadePipeline = pipeline("cs_cascade");
		m_gatherPipeline = pipeline("cs_gather");
		return m_sunPipeline != nullptr && m_visibilityPipeline != nullptr && m_cascadePipeline != nullptr && m_gatherPipeline != nullptr
			&& m_emission != nullptr && m_sunCache != nullptr && m_cascadeLight != nullptr && m_probeVisibility != nullptr;
	}

	void IndirectLight::shutdown()
	{
		m_pipeline = nullptr;
		m_group = nullptr;
		m_layout = nullptr;
		m_sunPipeline = nullptr;
		m_visibilityPipeline = nullptr;
		m_cascadePipeline = nullptr;
		m_gatherPipeline = nullptr;
		m_cascadeGroup = nullptr;
		m_cascadeLayout = nullptr;
		m_emissionView = nullptr;
		m_emission = {};
		m_sunCache = {};
		m_cascadeLight = {};
		m_cascadeParams = {};
		m_probeVisibility = {};
		m_materialEmission.clear();
		m_emissionScratch.clear();
		m_emissionOrdered.clear();
		m_cascadesValid = false;
		m_voxelsView = nullptr;
		m_voxels = {};
		m_state = {};
		m_params = {};
		m_source = nullptr;
		m_ready = nullptr;
		m_materials.clear();
		m_materialColours.clear();
		m_scratch.clear();
		m_ordered.clear();
		m_slots = {};
		m_origin = {};
		m_frame = 0;
		m_cleared = false;
		m_queue = nullptr;
		m_device = nullptr;
	}

	void IndirectLight::set_source(ChunkSource source, ChunkReady ready)
	{
		m_source = std::move(source);
		m_ready = std::move(ready);
		for (auto& slot : m_slots) slot.loaded = false;
	}

	void IndirectLight::set_materials(std::span<const IndirectMaterial> materials)
	{
		m_materials.assign(materials.begin(), materials.end());
		m_materialColours.resize(m_materials.size());
		m_materialEmission.resize(m_materials.size());
		for (std::size_t index{}; index < m_materials.size(); ++index)
		{
			m_materialColours[index] = pack_material(m_materials[index]);
			m_materialEmission[index] = m_materials[index].kind != IndirectKind::Empty ? pack_rgb9e5(m_materials[index].emission) : 0u;
		}
		for (auto& slot : m_slots) slot.loaded = false;
	}

	void IndirectLight::invalidate(voxel::ChunkCoord coord)
	{
		for (auto& slot : m_slots)
			if (slot.loaded && slot.coord == coord) slot.loaded = false;
	}

	void IndirectLight::clear()
	{
		for (auto& slot : m_slots) slot.loaded = false;
		m_cleared = false;
		m_cascadesValid = false;
	}

	void IndirectLight::upload(const voxel::ChunkCoord& coord)
	{
		// The chunk's voxels as colours (rgb) and kinds (alpha: 0 empty, 1/2 tinted, 1 solid); a missing chunk is empty.
		constexpr std::size_t bytes{ voxel::chunk_volume * 4 };
		const std::uint8_t* data{};
		const std::uint8_t* emission{};
		// The texture's rows run along y within a z layer, so the chunk's x-z-y order is rearranged to x-y-z first.
		const auto reorder{ [](const std::vector<std::uint8_t>& from, std::vector<std::uint8_t>& to)
		{
			to.resize(bytes);
			for (int y{}; y < voxel::chunk_size; ++y)
				for (int z{}; z < voxel::chunk_size; ++z)
					std::memcpy(to.data() + (static_cast<std::size_t>(z) * voxel::chunk_size + static_cast<std::size_t>(y)) * voxel::chunk_size * 4,
						from.data() + static_cast<std::size_t>(voxel::voxel_index(0, y, z)) * 4, voxel::chunk_size * 4);
		} };
		if (const auto chunk{ m_source(coord) }; chunk && !chunk->empty())
		{
			m_scratch.resize(bytes);
			m_emissionScratch.resize(bytes);
			const auto colourCount{ m_materialColours.size() };
			for (int index{}; index < voxel::chunk_volume; ++index)
			{
				const auto id{ chunk->get_index(index) };
				const std::uint32_t value{ id < colourCount ? m_materialColours[id] : 0u };
				const std::uint32_t glow{ id < colourCount ? m_materialEmission[id] : 0u };
				std::memcpy(m_scratch.data() + static_cast<std::size_t>(index) * 4, &value, 4);
				std::memcpy(m_emissionScratch.data() + static_cast<std::size_t>(index) * 4, &glow, 4);
			}
			reorder(m_scratch, m_ordered);
			reorder(m_emissionScratch, m_emissionOrdered);
			data = m_ordered.data();
			emission = m_emissionOrdered.data();
		}
		else
		{
			m_scratch.assign(bytes, 0);
			data = m_scratch.data();
			emission = m_scratch.data();
		}
		// Chunks sit whole in the wrapped volume (its sizes are whole chunks).
		wgpu::TexelCopyTextureInfo destination{};
		destination.texture = m_voxels;
		destination.origin = { static_cast<std::uint32_t>(wrap(coord.x * voxel::chunk_size, size.x)),
			static_cast<std::uint32_t>(wrap(coord.y * voxel::chunk_size, size.y)), static_cast<std::uint32_t>(wrap(coord.z * voxel::chunk_size, size.z)) };
		wgpu::TexelCopyBufferLayout layout{};
		layout.bytesPerRow = voxel::chunk_size * 4;
		layout.rowsPerImage = voxel::chunk_size;
		const wgpu::Extent3D extent{ voxel::chunk_size, voxel::chunk_size, voxel::chunk_size };
		m_queue.WriteTexture(&destination, data, bytes, &layout, &extent);
		{
			// Which bricks of 4x4x4 voxels hold anything (level 2), for rays to cross the empty ones at once.
			constexpr int brick{ 4 }, side{ voxel::chunk_size / brick };
			std::array<std::uint32_t, static_cast<std::size_t>(side * side * side)> bricks{};
			for (int z{}; z < voxel::chunk_size; ++z)
				for (int y{}; y < voxel::chunk_size; ++y)
					for (int x{}; x < voxel::chunk_size; ++x)
						if (data[((static_cast<std::size_t>(z) * voxel::chunk_size + static_cast<std::size_t>(y)) * voxel::chunk_size + static_cast<std::size_t>(x)) * 4 + 3] != 0)
							bricks[static_cast<std::size_t>((z / brick * side + y / brick) * side + x / brick)] = 0xFFFFFFFFu;
			auto coarse{ destination };
			coarse.mipLevel = 2;
			coarse.origin = { destination.origin.x / brick, destination.origin.y / brick, destination.origin.z / brick };
			wgpu::TexelCopyBufferLayout coarseLayout{};
			coarseLayout.bytesPerRow = side * 4;
			coarseLayout.rowsPerImage = side;
			const wgpu::Extent3D coarseExtent{ side, side, side };
			m_queue.WriteTexture(&coarse, bricks.data(), sizeof(bricks), &coarseLayout, &coarseExtent);
		}
		if (m_emission)
		{
			destination.texture = m_emission;
			m_queue.WriteTexture(&destination, emission, bytes, &layout, &extent);
		}
	}

	void IndirectLight::blank(const voxel::ChunkCoord& coord)
	{
		// (What light a voxel gives off is only read where there is one, so that can stay.)
		m_scratch.assign(voxel::chunk_volume * 4, 0);
		wgpu::TexelCopyTextureInfo destination{};
		destination.texture = m_voxels;
		for (const std::uint32_t level : { 0u, 2u })
		{
			const auto side{ static_cast<std::uint32_t>(voxel::chunk_size) >> level };
			destination.mipLevel = level;
			destination.origin = { static_cast<std::uint32_t>(wrap(coord.x, chunks.x)) * side, static_cast<std::uint32_t>(wrap(coord.y, chunks.y)) * side,
				static_cast<std::uint32_t>(wrap(coord.z, chunks.z)) * side };
			wgpu::TexelCopyBufferLayout layout{};
			layout.bytesPerRow = side * 4;
			layout.rowsPerImage = side;
			const wgpu::Extent3D extent{ side, side, side };
			m_queue.WriteTexture(&destination, m_scratch.data(), std::size_t{ side } * side * side * 4, &layout, &extent);
		}
	}

	void IndirectLight::update(const glm::dvec3& camera)
	{
		ZoneScopedN("IndirectLight::update");
		if (!voxels_kept()) return;
		// The volume's least chunk: the camera stays at least a chunk and a half from every side.
		const glm::ivec3 centre{ static_cast<int>(std::floor(camera.x / voxel::chunk_size + 0.5)) - chunks.x / 2,
			static_cast<int>(std::floor(camera.y / voxel::chunk_size + 0.5)) - chunks.y / 2,
			static_cast<int>(std::floor(camera.z / voxel::chunk_size + 0.5)) - chunks.z / 2 };
		m_origin = centre * voxel::chunk_size;
		std::uint32_t uploads{};
		// Nearest chunks first: the camera's own, then outwards.
		std::vector<std::pair<int, voxel::ChunkCoord>> wanted{};
		for (int y{}; y < chunks.y; ++y)
			for (int z{}; z < chunks.z; ++z)
				for (int x{}; x < chunks.x; ++x)
				{
					const voxel::ChunkCoord coord{ centre.x + x, centre.y + y, centre.z + z };
					const int dx{ 2 * x - chunks.x + 1 }, dy{ 2 * y - chunks.y + 1 }, dz{ 2 * z - chunks.z + 1 };
					wanted.emplace_back(dx * dx + dy * dy + dz * dz, coord);
				}
		std::stable_sort(wanted.begin(), wanted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		for (const auto& [distance, coord] : wanted)
		{
			const auto slotIndex{ static_cast<std::size_t>(wrap(coord.x, chunks.x) + chunks.x * (wrap(coord.z, chunks.z) + chunks.z * wrap(coord.y, chunks.y))) };
			auto& slot{ m_slots[slotIndex] };
			const bool here{ slot.held && slot.coord == coord };
			if (slot.loaded && here) continue;
			// (Asked even when no more can go in this frame, so a source has as long as possible to get it.)
			const bool ready{ !m_ready || m_ready(coord) };
			if (ready && uploads < uploads_per_frame)
			{
				upload(coord);
				slot = { .coord = coord, .loaded = true, .held = true };
				++uploads;
			}
			else if (!here)
			{
				// It waits its turn. (A chunk that only changed can stay as it was meanwhile.) But one that has just come into
				// reach finds in its slot what the volume left behind on its other side, which rays would meet: nothing is
				// better.
				blank(coord);
				slot = { .coord = coord, .loaded = false, .held = true };
			}
		}
	}

	void IndirectLight::encode(wgpu::CommandEncoder& encoder, const wgpu::BindGroup& shadowFrameGroup,
		const wgpu::PassTimestampWrites* timestamps)
	{
		if (!active() || !m_pipeline) return;
		ZoneScopedN("IndirectLight::encode");
		if (!m_cleared)
		{
			// Nothing gathered yet (each voxel's tag will not match until it is first updated).
			encoder.ClearBuffer(m_state, 0, state_bytes());
			m_cleared = true;
		}
		++m_frame;
		wgpu::ComputePassDescriptor passDesc{};
		passDesc.label = "IndirectLight";
		passDesc.timestampWrites = timestamps;
		auto pass{ encoder.BeginComputePass(&passDesc) };
		pass.SetBindGroup(0, shadowFrameGroup);
		if (cascades && m_cascadePipeline)
		{
			encode_cascades(pass);
			pass.End();
			return;
		}
		m_cascadesValid = false;
		const ParamsGpu params{ .origin = { m_origin, static_cast<int>(std::clamp(rays, 1u, 16u)) }, .frame = { m_frame, m_frame % 8u, 0u, 0u } };
		m_queue.WriteBuffer(m_params, 0, &params, sizeof(params));
		pass.SetPipeline(m_pipeline);
		pass.SetBindGroup(1, m_group);
		// One invocation for every eighth voxel (one corner of each 2x2x2 block, a different one each frame).
		pass.DispatchWorkgroups(static_cast<std::uint32_t>(size.x / 2 / 4), static_cast<std::uint32_t>(size.y / 2 / 4),
			static_cast<std::uint32_t>(size.z / 2 / 4));
		pass.End();
	}

	void IndirectLight::encode_cascades(wgpu::ComputePassEncoder& pass)
	{
		// Half the cascades' probes at a time (a checkerboard, alternating), the coarse cascades on one frame and the finest
		// with what is gathered from it on the next (what a pass reads of another is kept between frames). All of it at once
		// when the volume has moved (its probes then stand somewhere else) or nothing was gathered before.
		const bool all{ !m_cascadesValid || m_origin != m_cascadeOrigin };
		const std::uint32_t update{ m_frame / 2u };
		const std::uint32_t half{ all ? 0u : 1u + (update & 1u) };
		const bool coarse{ all || (m_frame & 1u) == 0u }, fine{ all || !coarse };
		m_cascadesValid = true;
		m_cascadeOrigin = m_origin;
		std::array<std::uint8_t, s_param_stride * s_param_slots> slots{};
		for (std::uint32_t slot{}; slot < s_param_slots; ++slot)
		{
			const CascadeParamsGpu params{ .origin = { m_origin, 0 }, .frame = { m_frame, update % 8u, slot, half } };
			std::memcpy(slots.data() + slot * s_param_stride, &params, sizeof(params));
		}
		m_queue.WriteBuffer(m_cascadeParams, 0, slots.data(), slots.size());
		const auto bind{ [&](std::uint32_t slot)
		{
			const std::uint32_t offset{ static_cast<std::uint32_t>(slot * s_param_stride) };
			pass.SetBindGroup(1, m_cascadeGroup, 1, &offset);
		} };
		// Whether the sun reaches the voxels, an eighth of them (one corner of each 2x2x2 block, a different one each time).
		if (coarse)
		{
			pass.SetPipeline(m_sunPipeline);
			bind(0);
			pass.DispatchWorkgroups(static_cast<std::uint32_t>(size.x / 2 / 4), static_cast<std::uint32_t>(size.y / 2 / 4),
				static_cast<std::uint32_t>(size.z / 2 / 4));
		}
		const auto dispatch{ [&](std::uint64_t invocations)
		{
			const auto groups{ (invocations + 63) / 64 };
			const auto x{ static_cast<std::uint32_t>(std::min<std::uint64_t>(groups, 65535)) };
			pass.DispatchWorkgroups(x, static_cast<std::uint32_t>((groups + x - 1) / x));
		} };
		// Which coarser probes each probe sees (once a probe, not for each of its directions).
		pass.SetPipeline(m_visibilityPipeline);
		const std::uint64_t share{ half != 0 ? 2u : 1u };
		for (std::uint32_t i{ 1 }; coarse && i + 1 < cascade_count; ++i)
		{
			bind(i);
			dispatch(cascade_probes(i) / share);
		}
		// The cascades, coarsest first: one invocation for each of a cascade's probes and the finer cascade's directions.
		pass.SetPipeline(m_cascadePipeline);
		for (std::uint32_t i{ cascade_count - 1 }; i >= 1; --i)
		{
			if (!(i > 1 ? coarse : fine)) continue;
			bind(i);
			dispatch(cascade_probes(i) / share * cascade_dirs(i - 1));
		}
		if (!fine) return;
		// Every voxel (or half of them) gathers from cascade 1.
		pass.SetPipeline(m_gatherPipeline);
		bind(s_gather_slot);
		pass.DispatchWorkgroups(static_cast<std::uint32_t>(size.x / 4 / share), static_cast<std::uint32_t>(size.y / 4),
			static_cast<std::uint32_t>(size.z / 4));
	}
}
