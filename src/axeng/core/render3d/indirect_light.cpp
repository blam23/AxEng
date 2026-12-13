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
		const std::uint32_t alpha{ material.kind == ax::IndirectKind::Solid ? 255u : 128u };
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
		m_voxels = gpu::create_texture(m_device, voxelsDesc, "Scene3D");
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
		clear();
		return m_pipeline != nullptr && m_state != nullptr && m_voxels != nullptr;
	}

	void IndirectLight::shutdown()
	{
		m_pipeline = nullptr;
		m_group = nullptr;
		m_layout = nullptr;
		m_voxelsView = nullptr;
		m_voxels = {};
		m_state = {};
		m_params = {};
		m_source = nullptr;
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

	void IndirectLight::set_source(ChunkSource source)
	{
		m_source = std::move(source);
		for (auto& slot : m_slots) slot.loaded = false;
	}

	void IndirectLight::set_materials(std::span<const IndirectMaterial> materials)
	{
		m_materials.assign(materials.begin(), materials.end());
		m_materialColours.resize(m_materials.size());
		for (std::size_t index{}; index < m_materials.size(); ++index)
			m_materialColours[index] = pack_material(m_materials[index]);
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
	}

	void IndirectLight::upload(const voxel::ChunkCoord& coord)
	{
		// The chunk's voxels as colours (rgb) and kinds (alpha: 0 empty, 1/2 tinted, 1 solid); a missing chunk is empty.
		constexpr std::size_t bytes{ voxel::chunk_volume * 4 };
		const std::uint8_t* data{};
		if (const auto chunk{ m_source(coord) }; chunk && !chunk->empty())
		{
			m_scratch.resize(bytes);
			const auto colourCount{ m_materialColours.size() };
			for (int index{}; index < voxel::chunk_volume; ++index)
			{
				const auto id{ chunk->get_index(index) };
				const std::uint32_t value{ id < colourCount ? m_materialColours[id] : 0u };
				std::memcpy(m_scratch.data() + static_cast<std::size_t>(index) * 4, &value, 4);
			}
			// The texture's rows run along y within a z layer, so the chunk's x-z-y order is rearranged to x-y-z first.
			m_ordered.resize(bytes);
			for (int y{}; y < voxel::chunk_size; ++y)
				for (int z{}; z < voxel::chunk_size; ++z)
					std::memcpy(m_ordered.data() + (static_cast<std::size_t>(z) * voxel::chunk_size + static_cast<std::size_t>(y)) * voxel::chunk_size * 4,
						m_scratch.data() + static_cast<std::size_t>(voxel::voxel_index(0, y, z)) * 4, voxel::chunk_size * 4);
			data = m_ordered.data();
		}
		else
		{
			m_scratch.assign(bytes, 0);
			data = m_scratch.data();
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
	}

	void IndirectLight::update(const glm::dvec3& camera)
	{
		ZoneScopedN("IndirectLight::update");
		if (!active()) return;
		// The volume's least chunk: the camera stays at least a chunk and a half from each side across, half a chunk up and down.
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
			if (slot.loaded && slot.coord == coord) continue;
			if (uploads >= uploads_per_frame) break;
			upload(coord);
			slot = { .coord = coord, .loaded = true };
			++uploads;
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
		const ParamsGpu params{ .origin = { m_origin, static_cast<int>(std::clamp(rays, 1u, 16u)) }, .frame = { m_frame, m_frame % 8u, 0u, 0u } };
		m_queue.WriteBuffer(m_params, 0, &params, sizeof(params));
		wgpu::ComputePassDescriptor passDesc{};
		passDesc.label = "IndirectLight";
		passDesc.timestampWrites = timestamps;
		auto pass{ encoder.BeginComputePass(&passDesc) };
		pass.SetPipeline(m_pipeline);
		pass.SetBindGroup(0, shadowFrameGroup);
		pass.SetBindGroup(1, m_group);
		// One invocation for every eighth voxel (one corner of each 2x2x2 block, a different one each frame).
		pass.DispatchWorkgroups(static_cast<std::uint32_t>(size.x / 2 / 4), static_cast<std::uint32_t>(size.y / 2 / 4),
			static_cast<std::uint32_t>(size.z / 2 / 4));
		pass.End();
	}
}
