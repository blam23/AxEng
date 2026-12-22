#include "axeng/core/render3d/heightfield_renderer.h"

#include <spdlog/spdlog.h>
#include <tracy/Tracy.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <string_view>

namespace
{
	constexpr unsigned char s_heightfield_shader[] = {
#embed "heightfield.wgsl"
	};

	constexpr std::uint32_t s_index_count{ ax::HeightfieldRenderer::cells * ax::HeightfieldRenderer::cells * 6 };
	constexpr std::uint64_t s_tile_bytes{ std::uint64_t{ ax::HeightfieldRenderer::side } * ax::HeightfieldRenderer::side * sizeof(glm::uvec2) };
	constexpr std::uint32_t s_initial_tiles{ 256 };

	// struct Tile in heightfield.wgsl.
	struct TileGpu
	{
		glm::vec3 origin;
		float spacing;
		glm::vec4 fadeOut, fadeIn;
		std::uint32_t slot;
		float outBand, inBand;
		std::uint32_t pad;
	};
	static_assert(sizeof(TileGpu) == 64);

	std::uint32_t pack_colour(const glm::vec3& colour) noexcept
	{
		const auto root{ glm::sqrt(glm::clamp(colour, glm::vec3{ 0.0f }, glm::vec3{ 1.0f })) };
		return static_cast<std::uint32_t>(root.r * 31.0f + 0.5f) | static_cast<std::uint32_t>(root.g * 63.0f + 0.5f) << 5
			| static_cast<std::uint32_t>(root.b * 31.0f + 0.5f) << 11;
	}

	// True when the box is certainly outside the view: all eight corners beyond one clip plane.
	bool outside_view(const glm::mat4& viewProjection, const glm::vec3& lo, const glm::vec3& hi)
	{
		std::array<int, 5> beyond{};
		for (int i{}; i < 8; ++i)
		{
			const auto c{ viewProjection * glm::vec4{ (i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y, (i & 4) ? hi.z : lo.z, 1.0f } };
			beyond[0] += c.x < -c.w;
			beyond[1] += c.x > c.w;
			beyond[2] += c.y < -c.w;
			beyond[3] += c.y > c.w;
			beyond[4] += c.z > c.w;	// (reverse depth: in front of the near plane)
		}
		return std::ranges::find(beyond, 8) != beyond.end();
	}
}

namespace ax
{
	glm::uvec2 HeightfieldRenderer::pack(const Vertex& vertex) noexcept
	{
		const auto height{ static_cast<std::uint32_t>(std::clamp(vertex.height * 128.0f + 0.5f, 0.0f, 65535.0f)) };
		const auto slope{ [](float value) { return static_cast<std::uint32_t>(static_cast<std::uint8_t>(static_cast<std::int8_t>(
			std::lround(std::clamp(value, -1.0f, 1.0f) * 127.0f)))); } };
		return { height | slope(vertex.normal.x) << 16 | slope(vertex.normal.z) << 24, pack_colour(vertex.top) | pack_colour(vertex.side) << 16 };
	}

	bool HeightfieldRenderer::init(SceneRenderer& scene)
	{
		m_device = scene.device();
		m_queue = scene.queue();
		std::array<wgpu::BindGroupLayoutEntry, 2> entries{};
		entries[0].binding = 0;
		entries[0].visibility = wgpu::ShaderStage::Vertex;
		entries[0].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
		entries[1].binding = 1;
		entries[1].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
		entries[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
		wgpu::BindGroupLayoutDescriptor layoutDesc{};
		layoutDesc.label = "Heightfield";
		layoutDesc.entryCount = entries.size();
		layoutDesc.entries = entries.data();
		m_layout = m_device.CreateBindGroupLayout(&layoutDesc);

		std::string source{ SceneRenderer::common_shader_source() };
		source.append(std::string_view{ reinterpret_cast<const char*>(s_heightfield_shader), sizeof(s_heightfield_shader) });
		wgpu::ShaderSourceWGSL wgsl{};
		wgsl.code = { source.data(), source.size() };
		wgpu::ShaderModuleDescriptor shaderDesc{};
		shaderDesc.nextInChain = &wgsl;
		shaderDesc.label = "Heightfield";
		const auto shader{ m_device.CreateShaderModule(&shaderDesc) };

		const std::array<wgpu::BindGroupLayout, 2> layouts{ scene.frame_layout(), m_layout };
		wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{};
		pipelineLayoutDesc.bindGroupLayoutCount = layouts.size();
		pipelineLayoutDesc.bindGroupLayouts = layouts.data();
		const auto targets{ SceneRenderer::opaque_targets() };
		wgpu::FragmentState fragment{};
		fragment.module = shader;
		fragment.entryPoint = "fs_heightfield";
		fragment.targetCount = targets.size();
		fragment.targets = targets.data();
		wgpu::DepthStencilState depth{};
		depth.format = SceneRenderer::depth_format;
		depth.depthWriteEnabled = wgpu::OptionalBool::True;
		depth.depthCompare = wgpu::CompareFunction::Greater;
		wgpu::RenderPipelineDescriptor desc{};
		desc.label = "Heightfield";
		desc.layout = m_device.CreatePipelineLayout(&pipelineLayoutDesc);
		desc.vertex.module = shader;
		desc.vertex.entryPoint = "vs_heightfield";
		desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
		desc.primitive.frontFace = wgpu::FrontFace::CCW;
		desc.primitive.cullMode = wgpu::CullMode::Back;
		desc.depthStencil = &depth;
		desc.multisample.count = 1;
		desc.fragment = &fragment;
		m_pipeline = m_device.CreateRenderPipeline(&desc);

		// Each cell's two triangles, the diagonal turned from one cell to the next so none runs on across the ground.
		std::vector<std::uint16_t> indices{};
		indices.reserve(s_index_count);
		for (int z{}; z < cells; ++z)
			for (int x{}; x < cells; ++x)
			{
				const auto a{ static_cast<std::uint16_t>(z * side + x) }, b{ static_cast<std::uint16_t>(a + 1) }, c{ static_cast<std::uint16_t>(a + side) },
					d{ static_cast<std::uint16_t>(c + 1) };
				if ((x + z) % 2 == 0) indices.insert(indices.end(), { a, c, d, a, d, b });
				else indices.insert(indices.end(), { a, c, b, b, c, d });
			}
		wgpu::BufferDescriptor indexDesc{};
		indexDesc.label = "HeightfieldIndices";
		indexDesc.size = indices.size() * sizeof(std::uint16_t);
		indexDesc.usage = wgpu::BufferUsage::Index | wgpu::BufferUsage::CopyDst;
		m_indices = gpu::create_buffer(m_device, indexDesc, "Heightfield");
		m_queue.WriteBuffer(m_indices, 0, indices.data(), indexDesc.size);
		return m_pipeline != nullptr && grow(s_initial_tiles);
	}

	void HeightfieldRenderer::shutdown()
	{
		*this = {};
	}

	bool HeightfieldRenderer::grow(std::uint32_t slots)
	{
		wgpu::Limits limits{};
		m_device.GetLimits(&limits);
		const auto most{ static_cast<std::uint32_t>(std::min<std::uint64_t>(std::min(limits.maxBufferSize, limits.maxStorageBufferBindingSize) / s_tile_bytes, 1u << 20)) };
		const auto capacity{ std::min(slots, most) };
		if (capacity <= m_capacity)
		{
			spdlog::error("HeightfieldRenderer: no room for more than {} tiles", m_capacity);
			return false;
		}
		wgpu::BufferDescriptor desc{};
		desc.label = "HeightfieldVertices";
		desc.size = capacity * s_tile_bytes;
		desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc;
		auto vertices{ gpu::create_buffer(m_device, desc, "Heightfield") };
		if (m_vertices != nullptr)
		{
			auto encoder{ m_device.CreateCommandEncoder() };
			encoder.CopyBufferToBuffer(m_vertices, 0, vertices, 0, m_capacity * s_tile_bytes);
			const auto commands{ encoder.Finish() };
			m_queue.Submit(1, &commands);
		}
		m_vertices = std::move(vertices);
		m_capacity = capacity;
		for (auto& [index, view] : m_views) view.group = nullptr;
		return true;
	}

	HeightfieldId HeightfieldRenderer::upload(const Tile& tile)
	{
		if (m_device == nullptr || tile.vertices.size() != static_cast<std::size_t>(side) * side) return 0;
		std::uint32_t slot{};
		if (!m_free.empty())
		{
			slot = m_free.back();
			m_free.pop_back();
		}
		else
		{
			slot = static_cast<std::uint32_t>(m_slots.size());
			if (slot >= m_capacity && !grow(m_capacity * 2)) return 0;
			m_slots.emplace_back();
		}
		m_slots[slot] = { .used = true, .low = tile.low, .high = tile.high };
		m_queue.WriteBuffer(m_vertices, slot * s_tile_bytes, tile.vertices.data(), s_tile_bytes);
		return slot + 1;
	}

	void HeightfieldRenderer::release(HeightfieldId id)
	{
		if (id == 0 || id > m_slots.size() || !m_slots[id - 1].used) return;
		m_slots[id - 1].used = false;
		m_free.push_back(id - 1);
	}

	void HeightfieldRenderer::draw(HeightfieldId id, const glm::dvec3& origin, float spacing, const Fade& fade)
	{
		if (id == 0 || id > m_slots.size() || !m_slots[id - 1].used) return;
		m_draws.push_back({ .slot = id - 1, .origin = origin, .spacing = spacing, .fade = fade });
	}

	void HeightfieldRenderer::prepare(wgpu::CommandEncoder&, const SceneFrame& frame)
	{
		ZoneScopedN("HeightfieldRenderer::prepare");
		auto& v{ m_views[frame.view] };
		v.count = 0;
		std::vector<TileGpu> tiles{};
		for (const auto& draw : m_draws)
		{
			const auto& bounds{ m_slots[draw.slot] };
			const glm::vec3 origin{ draw.origin - frame.camera.position };
			const float width{ draw.spacing * cells };
			if (outside_view(frame.viewProjection, origin + glm::vec3{ 0.0f, bounds.low, 0.0f }, origin + glm::vec3{ width, bounds.high, width })) continue;
			const auto rectangle{ [&](const glm::dvec4& rect) { return glm::vec4{ rect - glm::dvec4{ frame.camera.position.x, frame.camera.position.x,
				frame.camera.position.z, frame.camera.position.z } }; } };
			const auto on{ [](const glm::dvec4& rect, float band) { return band > 0.0f && rect.y > rect.x && rect.w > rect.z ? band : 0.0f; } };
			tiles.push_back({ .origin = origin, .spacing = draw.spacing, .fadeOut = rectangle(draw.fade.out), .fadeIn = rectangle(draw.fade.in),
				.slot = draw.slot, .outBand = on(draw.fade.out, draw.fade.outBand), .inBand = on(draw.fade.in, draw.fade.inBand), .pad = 0 });
		}
		if (tiles.empty()) return;
		// Nearest first, so what they hide of each other is not shaded.
		const auto away{ [](const TileGpu& t) { const auto c{ glm::vec2{ t.origin.x, t.origin.z } + t.spacing * cells * 0.5f }; return glm::dot(c, c); } };
		std::ranges::sort(tiles, {}, away);
		if (tiles.size() > v.capacity)
		{
			v.capacity = std::max<std::uint64_t>(tiles.size() * 3 / 2, 64);
			wgpu::BufferDescriptor desc{};
			desc.label = "HeightfieldTiles";
			desc.size = v.capacity * sizeof(TileGpu);
			desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
			v.tiles = gpu::create_buffer(m_device, desc, "Heightfield");
			v.group = nullptr;
		}
		if (v.group == nullptr)
		{
			std::array<wgpu::BindGroupEntry, 2> entries{};
			entries[0].binding = 0;
			entries[0].buffer = m_vertices;
			entries[0].size = m_capacity * s_tile_bytes;
			entries[1].binding = 1;
			entries[1].buffer = v.tiles;
			entries[1].size = v.capacity * sizeof(TileGpu);
			wgpu::BindGroupDescriptor desc{};
			desc.label = "Heightfield";
			desc.layout = m_layout;
			desc.entryCount = entries.size();
			desc.entries = entries.data();
			v.group = m_device.CreateBindGroup(&desc);
		}
		m_queue.WriteBuffer(v.tiles, 0, tiles.data(), tiles.size() * sizeof(TileGpu));
		v.count = static_cast<std::uint32_t>(tiles.size());
	}

	void HeightfieldRenderer::draw_opaque(wgpu::RenderPassEncoder& pass, const SceneFrame& frame)
	{
		const auto found{ m_views.find(frame.view) };
		if (found == m_views.end() || found->second.count == 0 || found->second.group == nullptr || m_pipeline == nullptr) return;
		pass.SetPipeline(m_pipeline);
		pass.SetBindGroup(0, frame.frameGroup);
		pass.SetBindGroup(1, found->second.group);
		pass.SetIndexBuffer(m_indices, wgpu::IndexFormat::Uint16);
		pass.DrawIndexed(s_index_count, found->second.count);
	}

	void HeightfieldRenderer::end_frame()
	{
		m_draws.clear();
	}

	void HeightfieldRenderer::forget_view(std::uint32_t view)
	{
		m_views.erase(view);
	}
}
