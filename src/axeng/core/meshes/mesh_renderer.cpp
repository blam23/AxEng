#include "axeng/core/meshes/mesh_renderer.h"

#include "axeng/core/lighting/light_renderer.h"
#include "axeng/debug/gpu_memory.h"

#include "glm/gtc/matrix_transform.hpp"
#include "spdlog/spdlog.h"
#include <tracy/Tracy.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

namespace
{
	// #embed paths are resolved relative to this file. The data is not null terminated.
	constexpr unsigned char s_mesh_shader[] = {
#embed "meshes.wgsl"
	};

	// A MeshDraw as meshes.wgsl reads it (struct Instance).
	struct InstanceGpu
	{
		glm::vec4 tint;
		glm::vec4 outline;
		glm::vec4 params; // z, outline width, roughness
		std::array<std::uint32_t, 4> parts; // first part, part count
	};
	static_assert(sizeof(InstanceGpu) == 64);

	constexpr std::uint64_t s_initial_arena_size{ 64 * 1024 };
	constexpr std::uint64_t s_view_size{ 12 * sizeof(float) };

	struct State
	{
		wgpu::Device device;
		wgpu::Queue queue;
		ax::MeshRendererConfig config;
		wgpu::ShaderModule shader;
		wgpu::PipelineLayout pipelineLayout;
		wgpu::BindGroupLayout instanceLayout;
		wgpu::RenderPipeline colourPipeline;
		// Built on first use: most frames have no surface pass.
		wgpu::RenderPipeline surfacePipeline;
		struct PipelineSet
		{
			ax::MeshRendererConfig config;
			wgpu::RenderPipeline colour;
		};
		std::vector<PipelineSet> pipelineSets;

		ax::gpu::TrackedBuffer viewBuffer;
		wgpu::BindGroup viewBindGroup;

		// Each frame's instances and part transforms, written at increasing offsets until begin_frame.
		ax::gpu::TrackedBuffer arena;
		std::uint64_t arenaCapacity{ 0 };
		std::uint64_t arenaOffset{ 0 };
		std::uint64_t storageAlignment{ 256 };
		std::uint64_t maxBufferSize{ 256ull * 1024 * 1024 };

		ax::MeshView view{};
		bool hasView{ false };

		std::vector<InstanceGpu> instances;
		std::vector<glm::mat4> parts;
		ax::MeshDrawStats stats{};
	};

	std::unique_ptr<State> s_state{};
	ax::MeshShading s_shading{};

	wgpu::RenderPipeline create_pipeline(State& state, bool surfaces)
	{
		wgpu::VertexAttribute attributes[5]{};
		attributes[0] = { .format = wgpu::VertexFormat::Float32x3, .offset = offsetof(ax::MeshVertex, position), .shaderLocation = 0 };
		attributes[1] = { .format = wgpu::VertexFormat::Float32x3, .offset = offsetof(ax::MeshVertex, normal), .shaderLocation = 1 };
		attributes[2] = { .format = wgpu::VertexFormat::Unorm8x4, .offset = offsetof(ax::MeshVertex, frontColour), .shaderLocation = 2 };
		attributes[3] = { .format = wgpu::VertexFormat::Unorm8x4, .offset = offsetof(ax::MeshVertex, backColour), .shaderLocation = 3 };
		attributes[4] = { .format = wgpu::VertexFormat::Uint32, .offset = offsetof(ax::MeshVertex, packed), .shaderLocation = 4 };

		wgpu::VertexBufferLayout vertexLayout{};
		vertexLayout.stepMode = wgpu::VertexStepMode::Vertex;
		vertexLayout.arrayStride = sizeof(ax::MeshVertex);
		vertexLayout.attributeCount = 5;
		vertexLayout.attributes = attributes;

		std::array<wgpu::ColorTargetState, 2> targets{};
		if (surfaces)
		{
			targets[0].format = ax::LightRenderer::surface_format;
			targets[1].format = ax::LightRenderer::surface_format;
		}
		else
			targets[0].format = state.config.colourFormat;

		wgpu::FragmentState fragment{};
		fragment.module = state.shader;
		fragment.entryPoint = surfaces ? "fs_surface" : "fs_main";
		fragment.targetCount = surfaces ? 2 : 1;
		fragment.targets = targets.data();

		// Reverse depth like sprites and shapes; GreaterEqual lets later draws win ties.
		wgpu::DepthStencilState depth{};
		depth.format = surfaces ? ax::LightRenderer::surface_depth_format : state.config.depthFormat;
		depth.depthWriteEnabled = wgpu::OptionalBool::True;
		depth.depthCompare = wgpu::CompareFunction::GreaterEqual;

		wgpu::RenderPipelineDescriptor desc{};
		desc.label = surfaces ? "MeshSurfaces" : "Mesh";
		desc.layout = state.pipelineLayout;
		desc.vertex.module = state.shader;
		desc.vertex.entryPoint = "vs_main";
		desc.vertex.bufferCount = 1;
		desc.vertex.buffers = &vertexLayout;
		desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
		desc.primitive.cullMode = wgpu::CullMode::None;
		desc.depthStencil = surfaces || state.config.depthFormat != wgpu::TextureFormat::Undefined ? &depth : nullptr;
		desc.multisample.count = surfaces ? 1 : state.config.sampleCount;
		desc.multisample.mask = ~0u;
		desc.fragment = &fragment;
		return state.device.CreateRenderPipeline(&desc);
	}

	std::uint64_t align(std::uint64_t value, std::uint64_t alignment)
	{
		return (value + alignment - 1) / alignment * alignment;
	}

	// Space for `size` bytes this frame at a storage-aligned offset, growing the arena (a new buffer: draws already
	// recorded keep the old one) when it is full. Returns false when it cannot fit.
	bool allocate(State& state, std::uint64_t size, std::uint64_t& offset)
	{
		auto at{ align(state.arenaOffset, state.storageAlignment) };
		if (at + size > state.arenaCapacity)
		{
			auto capacity{ std::max(state.arenaCapacity * 2, s_initial_arena_size) };
			while (capacity < size)
				capacity *= 2;
			capacity = std::min(capacity, state.maxBufferSize);
			if (size > capacity)
				return false;
			wgpu::BufferDescriptor desc{};
			desc.label = "MeshArena";
			desc.size = capacity;
			desc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Storage;
			state.arena = ax::gpu::create_buffer(state.device, desc, "Meshes");
			state.arenaCapacity = capacity;
			at = 0;
		}
		offset = at;
		state.arenaOffset = at + size;
		return true;
	}

}

class ax::Mesh
{
public:
	ax::gpu::TrackedBuffer vertices;
	ax::gpu::TrackedBuffer indices;
	std::uint64_t vertexBytes{};
	std::uint32_t indexCount{};
};

namespace
{
	void draw_with(wgpu::RenderPassEncoder& pass, std::span<const ax::MeshDraw> draws, const wgpu::RenderPipeline& pipeline)
	{
		if (!s_state || !s_state->hasView)
			return;
		auto& state{ *s_state };
		state.stats = {};
		state.instances.clear();
		state.parts.clear();
		for (const auto& draw : draws)
		{
			if (draw.mesh == nullptr || draw.mesh->indexCount == 0)
				continue;
			const auto first{ static_cast<std::uint32_t>(state.parts.size()) };
			if (draw.parts.empty())
				state.parts.push_back(draw.transform);
			else
				for (const auto& part : draw.parts.first(std::min<std::size_t>(draw.parts.size(), ax::MeshVertex::max_parts)))
					state.parts.push_back(draw.transform * part);
			state.instances.push_back({
				.tint = draw.tint,
				.outline = draw.outline,
				.params = { draw.z, draw.outlineWidth, draw.roughness, 0.0f },
				.parts = { first, static_cast<std::uint32_t>(state.parts.size()) - first, 0, 0 },
			});
		}
		if (state.instances.empty())
			return;

		const auto instanceBytes{ state.instances.size() * sizeof(InstanceGpu) };
		const auto partBytes{ state.parts.size() * sizeof(glm::mat4) };
		std::uint64_t instanceOffset{};
		std::uint64_t partOffset{};
		// Both in one buffer: allocating the second may grow the arena, so reserve them together.
		if (!allocate(state, align(instanceBytes, state.storageAlignment) + partBytes, instanceOffset))
		{
			spdlog::error("MeshRenderer: {} meshes with {} parts do not fit in a buffer, skipping", state.instances.size(),
				state.parts.size());
			return;
		}
		partOffset = instanceOffset + align(instanceBytes, state.storageAlignment);
		state.queue.WriteBuffer(state.arena, instanceOffset, state.instances.data(), instanceBytes);
		state.queue.WriteBuffer(state.arena, partOffset, state.parts.data(), partBytes);

		wgpu::BindGroupEntry entries[2]{};
		entries[0].binding = 0;
		entries[0].buffer = state.arena;
		entries[0].offset = instanceOffset;
		entries[0].size = instanceBytes;
		entries[1].binding = 1;
		entries[1].buffer = state.arena;
		entries[1].offset = partOffset;
		entries[1].size = partBytes;
		wgpu::BindGroupDescriptor groupDesc{};
		groupDesc.label = "MeshInstances";
		groupDesc.layout = state.instanceLayout;
		groupDesc.entryCount = 2;
		groupDesc.entries = entries;
		const auto group{ state.device.CreateBindGroup(&groupDesc) };

		pass.SetPipeline(pipeline);
		pass.SetBindGroup(0, state.viewBindGroup);
		pass.SetBindGroup(1, group);

		// Consecutive draws of one mesh go in one instanced call.
		std::uint32_t instance{};
		const ax::Mesh* bound{};
		for (std::size_t i{}; i < draws.size();)
		{
			const auto* mesh{ draws[i].mesh.get() };
			if (mesh == nullptr || mesh->indexCount == 0)
			{
				++i;
				continue;
			}
			std::uint32_t count{ 1 };
			for (++i; i < draws.size() && draws[i].mesh.get() == mesh; ++i)
				++count;
			if (mesh != bound)
			{
				pass.SetVertexBuffer(0, mesh->vertices, 0, mesh->vertexBytes);
				pass.SetIndexBuffer(mesh->indices, wgpu::IndexFormat::Uint32, 0, mesh->indexCount * sizeof(std::uint32_t));
				bound = mesh;
			}
			pass.DrawIndexed(mesh->indexCount, count, 0, 0, instance);
			instance += count;
			state.stats.drawCalls++;
			state.stats.meshes += count;
			state.stats.triangles += count * (mesh->indexCount / 3);
		}
	}
}

void ax::MeshData::add_polygon(std::span<const glm::vec3> points, std::uint32_t part, std::uint32_t frontColour,
	std::uint32_t backColour, bool outlined)
{
	if (points.size() < 3)
		return;
	glm::vec3 normal{ 0.0f };
	for (std::size_t i{}; i < points.size(); ++i)
	{
		const auto& a{ points[i] };
		const auto& b{ points[(i + 1) % points.size()] };
		// Newell's method: along (b - a) x (c - a) for a flat polygon, whatever its shape.
		normal.x += (a.y - b.y) * (a.z + b.z);
		normal.y += (a.z - b.z) * (a.x + b.x);
		normal.z += (a.x - b.x) * (a.y + b.y);
	}
	const auto length{ glm::length(normal) };
	normal = length > 0.0f ? normal / length : glm::vec3{ 0.0f, 0.0f, 1.0f };

	const auto last{ points.size() - 1 };
	for (std::size_t i{ 1 }; i < last; ++i)
	{
		// Triangle (0, i, i + 1): edge 1 (i to i + 1) is always the polygon's; edge 0 only on the first triangle and
		// edge 2 only on the last.
		std::uint32_t edges{ 0b010 };
		if (i == 1) edges |= 0b001;
		if (i + 1 == last) edges |= 0b100;
		if (!outlined) edges = 0;
		const std::array<std::size_t, 3> corners{ 0, i, i + 1 };
		const auto base{ static_cast<std::uint32_t>(vertices.size()) };
		for (std::uint32_t corner{}; corner < 3; ++corner)
		{
			vertices.push_back({
				.position = points[corners[corner]],
				.normal = normal,
				.frontColour = frontColour,
				.backColour = backColour,
				.packed = MeshVertex::pack(part, corner, edges),
			});
			indices.push_back(base + corner);
		}
	}
}

glm::mat4 ax::mesh_hinge(const glm::vec3& a, const glm::vec3& b, float radians)
{
	const auto axis{ b - a };
	if (glm::length(axis) <= 0.0f)
		return glm::mat4{ 1.0f };
	auto m{ glm::translate(glm::mat4{ 1.0f }, a) };
	m = glm::rotate(m, radians, glm::normalize(axis));
	return glm::translate(m, -a);
}

bool ax::MeshRenderer::init(const wgpu::Device& device, const MeshRendererConfig& config)
{
	if (device == nullptr || config.colourFormat == wgpu::TextureFormat::Undefined)
	{
		spdlog::error("MeshRenderer: init requires a device and a colour format");
		return false;
	}

	if (s_state && s_state->device.Get() == device.Get())
	{
		auto& state{ *s_state };
		if (state.config == config)
			return true;
		if (const auto found{ std::ranges::find(state.pipelineSets, config, &State::PipelineSet::config) };
			found != state.pipelineSets.end())
		{
			state.config = config;
			state.colourPipeline = found->colour;
			return true;
		}
		ZoneScopedN("MeshRenderer::init pipelines");
		state.config = config;
		state.colourPipeline = create_pipeline(state, false);
		state.pipelineSets.push_back({ config, state.colourPipeline });
		return true;
	}

	ZoneScopedN("MeshRenderer::init");
	auto state{ std::make_unique<State>() };
	state->device = device;
	state->queue = device.GetQueue();
	state->config = config;

	wgpu::Limits limits{};
	if (device.GetLimits(&limits) == wgpu::Status::Success)
	{
		if (limits.minStorageBufferOffsetAlignment != wgpu::kLimitU32Undefined && limits.minStorageBufferOffsetAlignment > 0)
			state->storageAlignment = limits.minStorageBufferOffsetAlignment;
		if (limits.maxBufferSize != wgpu::kLimitU64Undefined)
			state->maxBufferSize = std::min(state->maxBufferSize, limits.maxBufferSize);
		if (limits.maxStorageBufferBindingSize != wgpu::kLimitU64Undefined)
			state->maxBufferSize = std::min(state->maxBufferSize, limits.maxStorageBufferBindingSize);
	}

	wgpu::ShaderSourceWGSL source{};
	source.code = { reinterpret_cast<const char*>(s_mesh_shader), sizeof(s_mesh_shader) };
	wgpu::ShaderModuleDescriptor shaderDesc{};
	shaderDesc.nextInChain = &source;
	shaderDesc.label = "MeshShader";
	state->shader = device.CreateShaderModule(&shaderDesc);

	wgpu::BindGroupLayoutEntry viewEntry{};
	viewEntry.binding = 0;
	viewEntry.visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
	viewEntry.buffer.type = wgpu::BufferBindingType::Uniform;
	viewEntry.buffer.minBindingSize = s_view_size;
	wgpu::BindGroupLayoutDescriptor viewLayoutDesc{};
	viewLayoutDesc.entryCount = 1;
	viewLayoutDesc.entries = &viewEntry;
	const auto viewLayout{ device.CreateBindGroupLayout(&viewLayoutDesc) };

	wgpu::BindGroupLayoutEntry instanceEntries[2]{};
	for (std::uint32_t i{}; i < 2; ++i)
	{
		instanceEntries[i].binding = i;
		instanceEntries[i].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
		instanceEntries[i].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
	}
	// The part transforms are only read by the vertex stage.
	instanceEntries[1].visibility = wgpu::ShaderStage::Vertex;
	wgpu::BindGroupLayoutDescriptor instanceLayoutDesc{};
	instanceLayoutDesc.entryCount = 2;
	instanceLayoutDesc.entries = instanceEntries;
	state->instanceLayout = device.CreateBindGroupLayout(&instanceLayoutDesc);

	const wgpu::BindGroupLayout groupLayouts[2]{ viewLayout, state->instanceLayout };
	wgpu::PipelineLayoutDescriptor layoutDesc{};
	layoutDesc.bindGroupLayoutCount = 2;
	layoutDesc.bindGroupLayouts = groupLayouts;
	state->pipelineLayout = device.CreatePipelineLayout(&layoutDesc);

	wgpu::BufferDescriptor viewDesc{};
	viewDesc.label = "MeshView";
	viewDesc.size = s_view_size;
	viewDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Uniform;
	state->viewBuffer = ax::gpu::create_buffer(device, viewDesc, "Meshes");

	wgpu::BindGroupEntry viewBinding{};
	viewBinding.binding = 0;
	viewBinding.buffer = state->viewBuffer;
	viewBinding.size = s_view_size;
	wgpu::BindGroupDescriptor viewGroupDesc{};
	viewGroupDesc.layout = viewLayout;
	viewGroupDesc.entryCount = 1;
	viewGroupDesc.entries = &viewBinding;
	state->viewBindGroup = device.CreateBindGroup(&viewGroupDesc);

	state->colourPipeline = create_pipeline(*state, false);
	state->pipelineSets.push_back({ config, state->colourPipeline });

	// Keep the current view so re-initialising mid-frame keeps working.
	if (s_state)
	{
		state->view = s_state->view;
		state->hasView = s_state->hasView;
	}
	s_state = std::move(state);
	if (s_state->hasView)
		begin_frame(s_state->view);
	return true;
}

void ax::MeshRenderer::shutdown()
{
	s_state.reset();
}

bool ax::MeshRenderer::is_initialised()
{
	return s_state != nullptr;
}

void ax::MeshRenderer::begin_frame(const MeshView& view)
{
	if (!s_state)
		return;
	s_state->view = view;
	s_state->hasView = true;
	s_state->arenaOffset = 0;

	const auto length{ glm::length(s_shading.light) };
	const auto light{ length > 0.0f ? s_shading.light / length : glm::vec3{ 0.0f, 0.0f, 1.0f } };
	const float data[12]{
		view.viewport.x, view.viewport.y, s_shading.heightScale, 0.0f,
		view.cameraPosition.x, view.cameraPosition.y, view.zoom, 0.0f,
		light.x, light.y, light.z, std::clamp(s_shading.strength, 0.0f, 1.0f),
	};
	s_state->queue.WriteBuffer(s_state->viewBuffer, 0, data, sizeof(data));
}

void ax::MeshRenderer::set_shading(const MeshShading& shading)
{
	s_shading = shading;
}

const ax::MeshShading& ax::MeshRenderer::shading()
{
	return s_shading;
}

std::shared_ptr<const ax::Mesh> ax::MeshRenderer::create_mesh(const MeshData& data)
{
	if (!s_state || data.indices.empty() || data.vertices.empty())
		return nullptr;
	const auto vertexCount{ data.vertices.size() };
	if (std::ranges::any_of(data.indices, [vertexCount](std::uint32_t index) { return index >= vertexCount; }))
	{
		spdlog::error("MeshRenderer: a mesh has an index past its {} vertices", vertexCount);
		return nullptr;
	}
	auto& state{ *s_state };
	auto mesh{ std::make_shared<Mesh>() };
	mesh->vertexBytes = vertexCount * sizeof(MeshVertex);
	mesh->indexCount = static_cast<std::uint32_t>(data.indices.size() / 3 * 3);
	if (mesh->indexCount == 0)
		return nullptr;

	wgpu::BufferDescriptor vertexDesc{};
	vertexDesc.label = "MeshVertices";
	vertexDesc.size = align(mesh->vertexBytes, 4);
	vertexDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Vertex;
	mesh->vertices = ax::gpu::create_buffer(state.device, vertexDesc, "Meshes");
	state.queue.WriteBuffer(mesh->vertices, 0, data.vertices.data(), mesh->vertexBytes);

	wgpu::BufferDescriptor indexDesc{};
	indexDesc.label = "MeshIndices";
	indexDesc.size = mesh->indexCount * sizeof(std::uint32_t);
	indexDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Index;
	mesh->indices = ax::gpu::create_buffer(state.device, indexDesc, "Meshes");
	state.queue.WriteBuffer(mesh->indices, 0, data.indices.data(), indexDesc.size);
	return mesh;
}

void ax::MeshRenderer::draw(wgpu::RenderPassEncoder& pass, std::span<const MeshDraw> draws)
{
	ZoneScoped;
	if (!s_state)
		return;
	draw_with(pass, draws, s_state->colourPipeline);
}

void ax::MeshRenderer::draw_surfaces(wgpu::RenderPassEncoder& pass, std::span<const MeshDraw> draws)
{
	ZoneScoped;
	if (!s_state)
		return;
	if (!s_state->surfacePipeline)
		s_state->surfacePipeline = create_pipeline(*s_state, true);
	draw_with(pass, draws, s_state->surfacePipeline);
}

ax::MeshDrawStats ax::MeshRenderer::last_draw_stats()
{
	return s_state ? s_state->stats : MeshDrawStats{};
}
