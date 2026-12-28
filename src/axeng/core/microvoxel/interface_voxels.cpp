#include "interface_voxels.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <string_view>

namespace
{
	constexpr unsigned char s_shader[] = {
#embed "interface_voxels.wgsl"
	};
	constexpr std::string_view s_category{ "Microvoxel" };

	// The structs of interface_voxels.wgsl.
	struct ViewGpu
	{
		glm::vec4 size, lamp, lampColour, key;
	};
	struct PieceGpu
	{
		glm::vec4 rect, clip, core, rim, fill, extra, a, b, turn, look;
	};
	static_assert(sizeof(PieceGpu) == 160);

	bool is_srgb(wgpu::TextureFormat format) { return format == wgpu::TextureFormat::BGRA8UnormSrgb || format == wgpu::TextureFormat::RGBA8UnormSrgb; }

	ax::gpu::TrackedBuffer create_buffer(const wgpu::Device& device, std::string_view label, std::uint64_t bytes, wgpu::BufferUsage usage)
	{
		wgpu::BufferDescriptor descriptor{};
		descriptor.label = label;
		descriptor.size = bytes;
		descriptor.usage = usage | wgpu::BufferUsage::CopyDst;
		return ax::gpu::create_buffer(device, descriptor, s_category);
	}
}

bool ax::microvoxel::InterfaceVoxels::init(const wgpu::Device& device, const wgpu::Queue& queue)
{
	m_device = device;
	m_queue = queue;
	m_viewBuffer = create_buffer(device, "Interface voxels view", sizeof(ViewGpu), wgpu::BufferUsage::Uniform);
	m_pieceBuffer = create_buffer(device, "Interface voxels pieces", max_pieces * sizeof(PieceGpu), wgpu::BufferUsage::Storage);
	m_wordBuffer = create_buffer(device, "Interface voxels", (model_words + field_words * 4) * 4, wgpu::BufferUsage::Storage);

	std::array<wgpu::BindGroupLayoutEntry, 3> entries{};
	for (std::uint32_t i{}; i < entries.size(); ++i)
	{
		entries[i].binding = i;
		entries[i].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
		entries[i].buffer.type = i == 0 ? wgpu::BufferBindingType::Uniform : wgpu::BufferBindingType::ReadOnlyStorage;
	}
	wgpu::BindGroupLayoutDescriptor layout{};
	layout.label = "Interface voxels";
	layout.entryCount = entries.size();
	layout.entries = entries.data();
	m_layout = device.CreateBindGroupLayout(&layout);
	std::array<wgpu::BindGroupEntry, 3> bound{};
	for (std::uint32_t i{}; i < bound.size(); ++i) bound[i].binding = i;
	bound[0].buffer = m_viewBuffer;
	bound[1].buffer = m_pieceBuffer;
	bound[2].buffer = m_wordBuffer;
	wgpu::BindGroupDescriptor group{};
	group.label = "Interface voxels";
	group.layout = m_layout;
	group.entryCount = bound.size();
	group.entries = bound.data();
	m_group = device.CreateBindGroup(&group);

	wgpu::ShaderSourceWGSL source{};
	source.code = { reinterpret_cast<const char*>(s_shader), sizeof s_shader };
	wgpu::ShaderModuleDescriptor shader{};
	shader.nextInChain = &source;
	shader.label = "Interface voxels";
	m_shader = device.CreateShaderModule(&shader);
	m_pipelines.clear();
	m_modelEnd = 0;
	return m_shader && m_group;
}

glm::vec4 ax::microvoxel::InterfaceVoxels::add_model(glm::ivec3 size, std::span<const std::uint32_t> voxels)
{
	const bool fits{ glm::all(glm::greaterThan(size, glm::ivec3{ 0 })) && glm::all(glm::lessThanEqual(size, glm::ivec3{ 64 })) };
	const auto count{ fits ? static_cast<std::size_t>(size.x) * static_cast<std::size_t>(size.y) * static_cast<std::size_t>(size.z) : std::size_t{} };
	// The first gap it fits, or the end.
	const auto gap{ std::ranges::find_if(m_gaps, [count](const Gap& one) { return one.words >= count; }) };
	if (!fits || voxels.size() != count || (gap == m_gaps.end() && m_modelEnd + count > model_words))
	{
		spdlog::error("An interface model of {}x{}x{} could not be added", size.x, size.y, size.z);
		return {};
	}
	auto place{ m_modelEnd };
	if (gap != m_gaps.end())
	{
		place = gap->offset;
		gap->offset += count;
		gap->words -= count;
		if (gap->words == 0) m_gaps.erase(gap);
	}
	else m_modelEnd += count;
	m_queue.WriteBuffer(m_wordBuffer, place * 4, voxels.data(), voxels.size_bytes());
	return { static_cast<float>(place), glm::vec3{ size } };
}

glm::vec4 ax::microvoxel::InterfaceVoxels::set_field(std::uint32_t slot, glm::ivec2 size, std::span<const std::uint32_t> cells)
{
	const auto count{ static_cast<std::size_t>(std::max(size.x, 0)) * static_cast<std::size_t>(std::max(size.y, 0)) };
	if (slot >= 4 || count == 0 || count > field_words || cells.size() != count) return {};
	const auto place{ model_words + slot * field_words };
	m_queue.WriteBuffer(m_wordBuffer, place * 4, cells.data(), cells.size_bytes());
	return { static_cast<float>(place), glm::vec2{ size }, 0.0f };
}

void ax::microvoxel::InterfaceVoxels::remove_model(glm::vec4 model)
{
	const Gap freed{ static_cast<std::size_t>(model.x), static_cast<std::size_t>(model.y) * static_cast<std::size_t>(model.z) * static_cast<std::size_t>(model.w) };
	if (freed.words == 0 || freed.offset + freed.words > m_modelEnd) return;
	auto at{ std::ranges::lower_bound(m_gaps, freed.offset, {}, &Gap::offset) };
	// Already given back, wholly or in part.
	if ((at != m_gaps.end() && at->offset < freed.offset + freed.words) || (at != m_gaps.begin() && (at - 1)->offset + (at - 1)->words > freed.offset)) return;
	at = m_gaps.insert(at, freed);
	if (const auto next{ at + 1 }; next != m_gaps.end() && at->offset + at->words == next->offset)
	{
		at->words += next->words;
		m_gaps.erase(next);
	}
	if (at != m_gaps.begin() && (at - 1)->offset + (at - 1)->words == at->offset)
	{
		(at - 1)->words += at->words;
		at = m_gaps.erase(at) - 1;
	}
	if (at->offset + at->words == m_modelEnd)
	{
		m_modelEnd = at->offset;
		m_gaps.erase(at);
	}
}

void ax::microvoxel::InterfaceVoxels::clear_models()
{
	m_modelEnd = 0;
	m_gaps.clear();
}

std::size_t ax::microvoxel::InterfaceVoxels::free_words() const noexcept
{
	auto out{ model_words - m_modelEnd };
	for (const auto& gap : m_gaps) out += gap.words;
	return out;
}

void ax::microvoxel::InterfaceVoxels::begin(const Look& look)
{
	m_look = look;
	m_pieces.clear();
	m_uploaded = false;
}

void ax::microvoxel::InterfaceVoxels::add(const Piece& piece)
{
	if (m_pieces.size() < max_pieces) m_pieces.push_back(piece);
}

const ax::microvoxel::InterfaceVoxels::Pipelines& ax::microvoxel::InterfaceVoxels::pipelines(const Target& target)
{
	for (const auto& one : m_pipelines) if (one.target.format == target.format && one.target.sampleCount == target.sampleCount) return one;
	wgpu::PipelineLayoutDescriptor layout{};
	layout.bindGroupLayoutCount = 1;
	layout.bindGroupLayouts = &m_layout;
	const auto pipelineLayout{ m_device.CreatePipelineLayout(&layout) };
	const auto make{ [&](const char* entry, bool writesDepth, bool adds)
	{
		wgpu::BlendState blend{};
		blend.color.srcFactor = wgpu::BlendFactor::SrcAlpha;
		blend.color.dstFactor = adds ? wgpu::BlendFactor::One : wgpu::BlendFactor::OneMinusSrcAlpha;
		blend.alpha.srcFactor = adds ? wgpu::BlendFactor::Zero : wgpu::BlendFactor::One;
		blend.alpha.dstFactor = adds ? wgpu::BlendFactor::One : wgpu::BlendFactor::OneMinusSrcAlpha;
		wgpu::ColorTargetState colour{};
		colour.format = target.format;
		colour.blend = &blend;
		wgpu::FragmentState fragment{};
		fragment.module = m_shader;
		fragment.entryPoint = entry;
		fragment.targetCount = 1;
		fragment.targets = &colour;
		wgpu::DepthStencilState depth{};
		depth.format = wgpu::TextureFormat::Depth24Plus;
		depth.depthWriteEnabled = writesDepth ? wgpu::OptionalBool::True : wgpu::OptionalBool::False;
		depth.depthCompare = wgpu::CompareFunction::GreaterEqual;
		wgpu::RenderPipelineDescriptor descriptor{};
		descriptor.label = "Interface voxels";
		descriptor.layout = pipelineLayout;
		descriptor.vertex.module = m_shader;
		descriptor.vertex.entryPoint = "vs_piece";
		descriptor.depthStencil = &depth;
		descriptor.multisample.count = target.sampleCount;
		descriptor.fragment = &fragment;
		return m_device.CreateRenderPipeline(&descriptor);
	} };
	m_pipelines.push_back({ target, make("fs_piece", true, false), make("fs_haze", false, false), make("fs_haze", false, true) });
	return m_pipelines.back();
}

void ax::microvoxel::InterfaceVoxels::upload(bool encode)
{
	m_uploaded = true;
	// In order of z, so that each stretch of it is a run; those at the same z stay as they came.
	std::ranges::stable_sort(m_pieces, {}, &Piece::z);
	const ViewGpu view{ .size = { m_look.viewport, m_look.seconds, encode ? 1.0f : 0.0f }, .lamp = { m_look.lamp, std::max(m_look.lampReach, 1.0f), m_look.lampStrength },
		.lampColour = { m_look.lampColour, 0.0f }, .key = { glm::normalize(m_look.towardsLight), m_look.lift } };
	m_queue.WriteBuffer(m_viewBuffer, 0, &view, sizeof view);
	if (m_pieces.empty()) return;
	std::vector<PieceGpu> pieces(m_pieces.size());
	for (std::size_t i{}; i < pieces.size(); ++i)
	{
		const auto& one{ m_pieces[i] };
		pieces[i] = { one.rect, one.clip, one.core, one.rim, one.fill, one.extra, one.a, one.b, one.turn, { one.z, std::max(one.cell, 0.5f), static_cast<float>(one.kind), one.seed } };
	}
	m_queue.WriteBuffer(m_pieceBuffer, 0, pieces.data(), pieces.size() * sizeof(PieceGpu));
}

void ax::microvoxel::InterfaceVoxels::draw(wgpu::RenderPassEncoder& pass, const Target& target, float low, float high)
{
	if (m_pieces.empty()) return;
	if (!m_uploaded) upload(!is_srgb(target.format));
	const auto first{ static_cast<std::uint32_t>(std::ranges::lower_bound(m_pieces, low, {}, &Piece::z) - m_pieces.begin()) };
	const auto last{ static_cast<std::uint32_t>(std::ranges::lower_bound(m_pieces, high, {}, &Piece::z) - m_pieces.begin()) };
	if (first >= last) return;
	const auto& with{ pipelines(target) };
	const auto group_of{ [this](std::uint32_t i) { return m_pieces[i].kind == Kind::Shadow ? 1 : m_pieces[i].kind == Kind::Glow ? 2 : 0; } };
	pass.SetBindGroup(0, m_group);
	for (auto from{ first }; from < last;)
	{
		const int group{ group_of(from) };
		auto to{ from + 1 };
		while (to < last && group_of(to) == group) ++to;
		pass.SetPipeline(group == 0 ? with.solid : group == 1 ? with.shadow : with.glow);
		pass.Draw(6, to - from, 0, from);
		from = to;
	}
}
