#include "axeng/core/render3d/voxel_renderer.h"

#include <glm/gtc/matrix_transform.hpp>
#include <spdlog/spdlog.h>
#include <tracy/Tracy.hpp>

#include <algorithm>
#include <array>
#include <cmath>

namespace
{
	constexpr unsigned char s_voxel_shader[] = {
#embed "voxel_render.wgsl"
	};

	// struct Section in voxel_render.wgsl.
	struct SectionGpu
	{
		glm::mat4 model;
		std::uint32_t quadOffset;
		std::uint32_t pad[3];
	};
	static_assert(sizeof(SectionGpu) == 80);

	constexpr std::uint64_t s_initial_pool_quads{ 1u << 18 };	// 2 MiB
	constexpr std::uint64_t s_cascade_stride{ 256 };	// uniform dynamic offsets are 256-byte aligned
	constexpr std::uint64_t s_quad_bytes{ sizeof(ax::voxel::VoxelQuad) };

	// True when the box (in local coordinates) is certainly outside the view: all eight corners beyond one clip plane.
	bool outside_view(const glm::mat4& localToClip, const glm::vec3& lo, const glm::vec3& hi)
	{
		std::array<glm::vec4, 8> clip{};
		for (int i{}; i < 8; ++i)
		{
			const glm::vec3 corner{ (i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y, (i & 4) ? hi.z : lo.z };
			clip[static_cast<std::size_t>(i)] = localToClip * glm::vec4{ corner, 1.0f };
		}
		const auto allOutside{ [&](auto&& test) { return std::all_of(clip.begin(), clip.end(), test); } };
		if (allOutside([](const glm::vec4& c) { return c.x < -c.w; })) return true;
		if (allOutside([](const glm::vec4& c) { return c.x > c.w; })) return true;
		if (allOutside([](const glm::vec4& c) { return c.y < -c.w; })) return true;
		if (allOutside([](const glm::vec4& c) { return c.y > c.w; })) return true;
		// Reverse depth: in front of the near plane means z > w. (No far plane.)
		if (allOutside([](const glm::vec4& c) { return c.z > c.w; })) return true;
		return false;
	}

	// Box-filters one mip level from the one above (RGBA8, averaged as stored).
	std::vector<std::uint8_t> downsample(std::span<const std::uint8_t> source, std::uint32_t width, std::uint32_t height)
	{
		const auto w{ std::max(width / 2, 1u) }, h{ std::max(height / 2, 1u) };
		std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4);
		for (std::uint32_t y{}; y < h; ++y)
			for (std::uint32_t x{}; x < w; ++x)
				for (std::uint32_t c{}; c < 4; ++c)
				{
					std::uint32_t sum{};
					for (std::uint32_t dy{}; dy < 2; ++dy)
						for (std::uint32_t dx{}; dx < 2; ++dx)
						{
							const auto sx{ std::min(x * 2 + dx, width - 1) }, sy{ std::min(y * 2 + dy, height - 1) };
							sum += source[(static_cast<std::size_t>(sy) * width + sx) * 4 + c];
						}
					out[(static_cast<std::size_t>(y) * w + x) * 4 + c] = static_cast<std::uint8_t>((sum + 2) / 4);
				}
		return out;
	}
}

namespace ax
{
	bool VoxelRenderer::init(SceneRenderer& scene)
	{
		m_scene = &scene;
		m_device = scene.device();
		m_queue = scene.queue();

		std::array<wgpu::BindGroupLayoutEntry, 4> entries{};
		entries[0].binding = 0;
		entries[0].visibility = wgpu::ShaderStage::Vertex;
		entries[0].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
		entries[1].binding = 1;
		entries[1].visibility = wgpu::ShaderStage::Vertex;
		entries[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
		entries[2].binding = 2;
		entries[2].visibility = wgpu::ShaderStage::Fragment;
		entries[2].texture.sampleType = wgpu::TextureSampleType::Float;
		entries[2].texture.viewDimension = wgpu::TextureViewDimension::e2DArray;
		entries[3].binding = 3;
		entries[3].visibility = wgpu::ShaderStage::Fragment;
		entries[3].sampler.type = wgpu::SamplerBindingType::Filtering;
		wgpu::BindGroupLayoutDescriptor layoutDesc{};
		layoutDesc.label = "Voxels";
		layoutDesc.entryCount = entries.size();
		layoutDesc.entries = entries.data();
		m_layout = m_device.CreateBindGroupLayout(&layoutDesc);

		const std::array<wgpu::BindGroupLayout, 2> layouts{ scene.frame_layout(), m_layout };
		wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{};
		pipelineLayoutDesc.bindGroupLayoutCount = layouts.size();
		pipelineLayoutDesc.bindGroupLayouts = layouts.data();
		const auto pipelineLayout{ m_device.CreatePipelineLayout(&pipelineLayoutDesc) };

		std::string source{ SceneRenderer::common_shader_source() };
		source.append(reinterpret_cast<const char*>(s_voxel_shader), sizeof(s_voxel_shader));
		wgpu::ShaderSourceWGSL wgsl{};
		wgsl.code = { source.data(), source.size() };
		wgpu::ShaderModuleDescriptor shaderDesc{};
		shaderDesc.nextInChain = &wgsl;
		shaderDesc.label = "Voxels";
		const auto shader{ m_device.CreateShaderModule(&shaderDesc) };

		for (const bool translucent : { false, true })
		{
			wgpu::BlendState blend{};
			blend.color = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::SrcAlpha,
				.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha };
			blend.alpha = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::One,
				.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha };
			wgpu::ColorTargetState target{};
			target.format = SceneRenderer::hdr_format;
			target.blend = translucent ? &blend : nullptr;
			wgpu::FragmentState fragment{};
			fragment.module = shader;
			fragment.entryPoint = translucent ? "fs_voxel_translucent" : "fs_voxel_opaque";
			fragment.targetCount = 1;
			fragment.targets = &target;
			wgpu::DepthStencilState depth{};
			depth.format = SceneRenderer::depth_format;
			depth.depthWriteEnabled = translucent ? wgpu::OptionalBool::False : wgpu::OptionalBool::True;
			depth.depthCompare = wgpu::CompareFunction::Greater;
			wgpu::RenderPipelineDescriptor desc{};
			desc.label = translucent ? "VoxelsTranslucent" : "VoxelsOpaque";
			desc.layout = pipelineLayout;
			desc.vertex.module = shader;
			desc.vertex.entryPoint = "vs_voxel";
			desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
			desc.primitive.frontFace = wgpu::FrontFace::CCW;
			// Translucent faces show from both sides (water seen from below).
			desc.primitive.cullMode = translucent ? wgpu::CullMode::None : wgpu::CullMode::Back;
			desc.depthStencil = &depth;
			desc.multisample.count = 1;
			desc.fragment = &fragment;
			(translucent ? m_translucentPipeline : m_opaquePipeline) = m_device.CreateRenderPipeline(&desc);
		}

		// Shadows: the same quads, depth only, through each cascade's matrix (a uniform at a dynamic offset per cascade).
		{
			wgpu::BindGroupLayoutEntry entry{};
			entry.binding = 0;
			entry.visibility = wgpu::ShaderStage::Vertex;
			entry.buffer.type = wgpu::BufferBindingType::Uniform;
			entry.buffer.hasDynamicOffset = true;
			entry.buffer.minBindingSize = sizeof(glm::mat4);
			wgpu::BindGroupLayoutDescriptor cascadeLayoutDesc{};
			cascadeLayoutDesc.label = "VoxelCascade";
			cascadeLayoutDesc.entryCount = 1;
			cascadeLayoutDesc.entries = &entry;
			m_cascadeLayout = m_device.CreateBindGroupLayout(&cascadeLayoutDesc);

			const std::array<wgpu::BindGroupLayout, 3> shadowLayouts{ scene.shadow_frame_layout(), m_layout, m_cascadeLayout };
			wgpu::PipelineLayoutDescriptor shadowLayoutDesc{};
			shadowLayoutDesc.bindGroupLayoutCount = shadowLayouts.size();
			shadowLayoutDesc.bindGroupLayouts = shadowLayouts.data();
			wgpu::FragmentState fragment{};
			fragment.module = shader;
			fragment.entryPoint = "fs_voxel_shadow";
			fragment.targetCount = 0;
			wgpu::DepthStencilState depth{};
			depth.format = SceneRenderer::shadow_format;
			depth.depthWriteEnabled = wgpu::OptionalBool::True;
			depth.depthCompare = wgpu::CompareFunction::Less;
			depth.depthBias = 2;
			depth.depthBiasSlopeScale = 1.5f;
			wgpu::RenderPipelineDescriptor desc{};
			desc.label = "VoxelsShadow";
			desc.layout = m_device.CreatePipelineLayout(&shadowLayoutDesc);
			desc.vertex.module = shader;
			desc.vertex.entryPoint = "vs_voxel_shadow";
			desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
			desc.primitive.cullMode = wgpu::CullMode::None;
			desc.depthStencil = &depth;
			desc.multisample.count = 1;
			desc.fragment = &fragment;
			m_shadowPipeline = m_device.CreateRenderPipeline(&desc);
		}

		wgpu::SamplerDescriptor samplerDesc{};
		samplerDesc.label = "Voxels";
		samplerDesc.addressModeU = wgpu::AddressMode::Repeat;
		samplerDesc.addressModeV = wgpu::AddressMode::Repeat;
		samplerDesc.magFilter = wgpu::FilterMode::Nearest;
		samplerDesc.minFilter = wgpu::FilterMode::Linear;
		samplerDesc.mipmapFilter = wgpu::MipmapFilterMode::Linear;
		m_sampler = m_device.CreateSampler(&samplerDesc);

		// A plain white layer until textures are set.
		const std::array<std::uint8_t, 4> white{ 255, 255, 255, 255 };
		set_textures(1, 1, 1, white);
		grow_pool(s_initial_pool_quads);
		return m_opaquePipeline != nullptr && m_translucentPipeline != nullptr;
	}

	void VoxelRenderer::shutdown()
	{
		if (m_scene) m_scene->remove_layer(this);
		*this = {};
	}

	bool VoxelRenderer::set_textures(std::uint32_t width, std::uint32_t height, std::uint32_t layers, std::span<const std::uint8_t> rgba)
	{
		const auto layerBytes{ static_cast<std::size_t>(width) * height * 4 };
		if (width == 0 || height == 0 || layers == 0 || rgba.size() < layerBytes * layers)
		{
			spdlog::error("VoxelRenderer::set_textures: {} bytes is not {} layers of {}x{}", rgba.size(), layers, width, height);
			return false;
		}
		std::uint32_t mips{ 1 };
		while ((std::max(width, height) >> mips) > 0) ++mips;

		wgpu::TextureDescriptor desc{};
		desc.label = "VoxelTextures";
		desc.size = { width, height, layers };
		desc.format = wgpu::TextureFormat::RGBA8UnormSrgb;
		desc.mipLevelCount = mips;
		desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
		m_textures = gpu::create_texture(m_device, desc, "Voxels");
		for (std::uint32_t layer{}; layer < layers; ++layer)
		{
			std::vector<std::uint8_t> level(rgba.begin() + static_cast<std::ptrdiff_t>(layerBytes * layer),
				rgba.begin() + static_cast<std::ptrdiff_t>(layerBytes * (layer + 1)));
			auto w{ width }, h{ height };
			for (std::uint32_t mip{}; mip < mips; ++mip)
			{
				wgpu::TexelCopyTextureInfo destination{};
				destination.texture = m_textures;
				destination.mipLevel = mip;
				destination.origin = { 0, 0, layer };
				wgpu::TexelCopyBufferLayout layout{};
				layout.bytesPerRow = w * 4;
				layout.rowsPerImage = h;
				const wgpu::Extent3D extent{ w, h, 1 };
				m_queue.WriteTexture(&destination, level.data(), level.size(), &layout, &extent);
				if (mip + 1 < mips)
				{
					level = downsample(level, w, h);
					w = std::max(w / 2, 1u);
					h = std::max(h / 2, 1u);
				}
			}
		}
		wgpu::TextureViewDescriptor viewDesc{};
		viewDesc.dimension = wgpu::TextureViewDimension::e2DArray;
		m_textureView = m_textures.CreateView(&viewDesc);
		rebuild_groups();
		return true;
	}

	bool VoxelRenderer::grow_pool(std::uint64_t minimumQuads)
	{
		auto capacity{ std::max(m_poolCapacity * 2, s_initial_pool_quads) };
		while (capacity < minimumQuads) capacity *= 2;
		wgpu::Limits limits{};
		m_device.GetLimits(&limits);
		const auto maxQuads{ std::min(limits.maxBufferSize, limits.maxStorageBufferBindingSize) / s_quad_bytes };
		capacity = std::min(capacity, maxQuads);
		if (capacity <= m_poolCapacity || capacity < minimumQuads)
		{
			spdlog::error("VoxelRenderer: the quad pool cannot grow past {} quads", m_poolCapacity);
			return false;
		}
		wgpu::BufferDescriptor desc{};
		desc.label = "VoxelQuads";
		desc.size = capacity * s_quad_bytes;
		desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc;
		auto pool{ gpu::create_buffer(m_device, desc, "Voxels") };
		if (m_pool != nullptr && m_poolCapacity > 0)
		{
			auto encoder{ m_device.CreateCommandEncoder() };
			encoder.CopyBufferToBuffer(m_pool, 0, pool, 0, m_poolCapacity * s_quad_bytes);
			const auto commands{ encoder.Finish() };
			m_queue.Submit(1, &commands);
		}
		// The new space joins the free list (merged with a free tail).
		free_range(m_poolCapacity, capacity - m_poolCapacity);
		m_pool = std::move(pool);
		m_poolCapacity = capacity;
		rebuild_groups();
		return true;
	}

	bool VoxelRenderer::allocate(std::uint64_t quads, std::uint64_t& offset)
	{
		for (auto it{ m_free.begin() }; it != m_free.end(); ++it)
			if (it->second >= quads)
			{
				offset = it->first;
				const auto remaining{ it->second - quads };
				m_free.erase(it);
				if (remaining > 0) m_free.emplace(offset + quads, remaining);
				m_poolUsed += quads;
				return true;
			}
		if (!grow_pool(m_poolCapacity + quads)) return false;
		return allocate(quads, offset);
	}

	void VoxelRenderer::free_range(std::uint64_t offset, std::uint64_t quads)
	{
		if (quads == 0) return;
		auto [it, inserted]{ m_free.emplace(offset, quads) };
		if (it != m_free.begin())
		{
			auto previous{ std::prev(it) };
			if (previous->first + previous->second == it->first)
			{
				previous->second += it->second;
				m_free.erase(it);
				it = previous;
			}
		}
		auto next{ std::next(it) };
		if (next != m_free.end() && it->first + it->second == next->first)
		{
			it->second += next->second;
			m_free.erase(next);
		}
	}

	VoxelMeshId VoxelRenderer::upload(const voxel::VoxelMesh& mesh)
	{
		ZoneScopedN("VoxelRenderer::upload");
		if (mesh.empty()) return invalid_voxel_mesh;
		const auto quads{ static_cast<std::uint64_t>(mesh.opaque.size() + mesh.translucent.size()) };
		std::uint64_t offset{};
		if (!allocate(quads, offset)) return invalid_voxel_mesh;
		if (!mesh.opaque.empty())
			m_queue.WriteBuffer(m_pool, offset * s_quad_bytes, mesh.opaque.data(), mesh.opaque.size() * s_quad_bytes);
		if (!mesh.translucent.empty())
			m_queue.WriteBuffer(m_pool, (offset + mesh.opaque.size()) * s_quad_bytes, mesh.translucent.data(),
				mesh.translucent.size() * s_quad_bytes);
		const auto id{ m_nextId++ };
		m_meshes.emplace(id, Mesh{ .offset = offset, .opaque = static_cast<std::uint32_t>(mesh.opaque.size()),
			.translucent = static_cast<std::uint32_t>(mesh.translucent.size()) });
		return id;
	}

	void VoxelRenderer::release(VoxelMeshId id)
	{
		const auto found{ m_meshes.find(id) };
		if (found == m_meshes.end()) return;
		const auto quads{ static_cast<std::uint64_t>(found->second.opaque) + found->second.translucent };
		free_range(found->second.offset, quads);
		m_poolUsed -= quads;
		m_meshes.erase(found);
	}

	void VoxelRenderer::draw(VoxelMeshId id, const glm::dmat4& localToWorld, const glm::vec3& boundsMin, const glm::vec3& boundsMax)
	{
		if (id == invalid_voxel_mesh) return;
		m_draws.push_back({ id, localToWorld, boundsMin, boundsMax });
	}

	VoxelRenderer::View& VoxelRenderer::view(std::uint32_t index)
	{
		auto& v{ m_views[index] };
		if (v.cascadeBuffer == nullptr)
		{
			wgpu::BufferDescriptor bufferDesc{};
			bufferDesc.label = "VoxelCascade";
			bufferDesc.size = s_cascade_stride * SceneRenderer::shadow_cascades;
			bufferDesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
			v.cascadeBuffer = gpu::create_buffer(m_device, bufferDesc, "Voxels");
			wgpu::BindGroupEntry groupEntry{};
			groupEntry.binding = 0;
			groupEntry.buffer = v.cascadeBuffer;
			groupEntry.size = sizeof(glm::mat4);
			wgpu::BindGroupDescriptor groupDesc{};
			groupDesc.layout = m_cascadeLayout;
			groupDesc.entryCount = 1;
			groupDesc.entries = &groupEntry;
			v.cascadeGroup = m_device.CreateBindGroup(&groupDesc);
			rebuild_group(v);
		}
		return v;
	}

	void VoxelRenderer::end_frame()
	{
		m_draws.clear();
	}

	void VoxelRenderer::forget_view(std::uint32_t index)
	{
		m_views.erase(index);
	}

	void VoxelRenderer::rebuild_groups()
	{
		for (auto& [index, v] : m_views) rebuild_group(v);
	}

	void VoxelRenderer::rebuild_group(View& v)
	{
		if (m_pool == nullptr || m_textureView == nullptr) return;
		if (v.sections == nullptr)
		{
			v.sectionCapacity = 1024;
			wgpu::BufferDescriptor desc{};
			desc.label = "VoxelSections";
			desc.size = v.sectionCapacity * sizeof(SectionGpu);
			desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
			v.sections = gpu::create_buffer(m_device, desc, "Voxels");
		}
		std::array<wgpu::BindGroupEntry, 4> entries{};
		entries[0].binding = 0;
		entries[0].buffer = m_pool;
		entries[0].size = m_poolCapacity * s_quad_bytes;
		entries[1].binding = 1;
		entries[1].buffer = v.sections;
		entries[1].size = v.sectionCapacity * sizeof(SectionGpu);
		entries[2].binding = 2;
		entries[2].textureView = m_textureView;
		entries[3].binding = 3;
		entries[3].sampler = m_sampler;
		wgpu::BindGroupDescriptor desc{};
		desc.layout = m_layout;
		desc.entryCount = entries.size();
		desc.entries = entries.data();
		v.group = m_device.CreateBindGroup(&desc);
	}

	void VoxelRenderer::prepare(wgpu::CommandEncoder&, const SceneFrame& frame)
	{
		ZoneScopedN("VoxelRenderer::prepare");
		auto& v{ view(frame.view) };
		v.visible.clear();
		v.casters.clear();
		std::vector<SectionGpu> sections{};
		sections.reserve(m_draws.size());
		const auto cameraTranslation{ glm::translate(glm::dmat4{ 1.0 }, -frame.camera.position) };
		std::uint32_t culled{};
		std::uint64_t quads{};
		for (const auto& draw : m_draws)
		{
			const auto found{ m_meshes.find(draw.mesh) };
			if (found == m_meshes.end()) continue;
			const glm::mat4 model{ cameraTranslation * draw.localToWorld };
			const auto section{ static_cast<std::uint32_t>(sections.size()) };
			sections.push_back({ .model = model, .quadOffset = static_cast<std::uint32_t>(found->second.offset), .pad = {} });
			if (found->second.opaque > 0)
				v.casters.push_back({ .section = section, .opaque = found->second.opaque, .model = model, .boundsMin = draw.boundsMin,
					.boundsMax = draw.boundsMax });
			if (outside_view(frame.viewProjection * model, draw.boundsMin, draw.boundsMax))
			{
				++culled;
				continue;
			}
			const glm::vec3 centre{ model * glm::vec4{ (draw.boundsMin + draw.boundsMax) * 0.5f, 1.0f } };
			v.visible.push_back({ .section = section, .opaque = found->second.opaque,
				.translucent = found->second.translucent, .distance = glm::dot(centre, centre) });
			quads += found->second.opaque + found->second.translucent;
		}
		// The statistics are the main view's.
		if (frame.view == 0)
			m_stats = { .meshes = static_cast<std::uint32_t>(m_meshes.size()), .submitted = static_cast<std::uint32_t>(m_draws.size()),
				.drawn = static_cast<std::uint32_t>(v.visible.size()), .culled = culled, .quadsDrawn = quads, .poolQuads = m_poolUsed,
				.poolCapacity = m_poolCapacity };
		if (sections.empty()) return;
		if (sections.size() > v.sectionCapacity)
		{
			while (v.sectionCapacity < sections.size()) v.sectionCapacity *= 2;
			wgpu::BufferDescriptor desc{};
			desc.label = "VoxelSections";
			desc.size = v.sectionCapacity * sizeof(SectionGpu);
			desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
			v.sections = gpu::create_buffer(m_device, desc, "Voxels");
			rebuild_group(v);
		}
		if (v.sections == nullptr) return;
		m_queue.WriteBuffer(v.sections, 0, sections.data(), sections.size() * sizeof(SectionGpu));
	}

	void VoxelRenderer::draw_shadow(wgpu::RenderPassEncoder& pass, const SceneFrame& frame, const ShadowCascade& cascade)
	{
		auto& v{ view(frame.view) };
		if (v.casters.empty() || v.group == nullptr) return;
		const auto offset{ static_cast<std::uint32_t>(cascade.index * s_cascade_stride) };
		m_queue.WriteBuffer(v.cascadeBuffer, offset, &cascade.viewProjection, sizeof(glm::mat4));
		pass.SetPipeline(m_shadowPipeline);
		pass.SetBindGroup(0, frame.shadowFrameGroup);
		pass.SetBindGroup(1, v.group);
		pass.SetBindGroup(2, v.cascadeGroup, 1, &offset);
		for (const auto& caster : v.casters)
		{
			// Orthographic: inside the cascade's box on every side (its depth runs from the sun to past the view).
			if (outside_view(cascade.viewProjection * caster.model, caster.boundsMin, caster.boundsMax)) continue;
			pass.Draw(caster.opaque * 6, 1, 0, caster.section);
		}
	}

	void VoxelRenderer::draw_opaque(wgpu::RenderPassEncoder& pass, const SceneFrame& frame)
	{
		auto& v{ view(frame.view) };
		if (v.visible.empty() || v.group == nullptr) return;
		// Front to back, so early depth rejects hidden faces.
		std::sort(v.visible.begin(), v.visible.end(), [](const Visible& a, const Visible& b) { return a.distance < b.distance; });
		pass.SetPipeline(m_opaquePipeline);
		pass.SetBindGroup(0, frame.frameGroup);
		pass.SetBindGroup(1, v.group);
		for (const auto& visible : v.visible)
			if (visible.opaque > 0)
				pass.Draw(visible.opaque * 6, 1, 0, visible.section);
	}

	void VoxelRenderer::draw_translucent(wgpu::RenderPassEncoder& pass, const SceneFrame& frame)
	{
		auto& v{ view(frame.view) };
		if (v.visible.empty() || v.group == nullptr) return;
		pass.SetPipeline(m_translucentPipeline);
		pass.SetBindGroup(0, frame.frameGroup);
		pass.SetBindGroup(1, v.group);
		// Back to front.
		for (auto it{ v.visible.rbegin() }; it != v.visible.rend(); ++it)
			if (it->translucent > 0)
				pass.Draw(it->translucent * 6, 1, it->opaque * 6, it->section);
	}
}
