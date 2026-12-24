#include "axeng/core/render3d/voxel_renderer.h"

#include <glm/gtc/matrix_transform.hpp>
#include <spdlog/spdlog.h>
#include <tracy/Tracy.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstring>

namespace
{
	constexpr unsigned char s_voxel_shader[] = {
#embed "voxel_render.wgsl"
	};
	constexpr unsigned char s_section_shader[] = {
#embed "voxel_section.wgsl"
	};
	constexpr unsigned char s_cull_shader[] = {
#embed "voxel_cull.wgsl"
	};
	constexpr unsigned char s_occlusion_shader[] = {
#embed "voxel_occlusion.wgsl"
	};

	std::string_view text(const unsigned char* data, std::size_t size)
	{
		return { reinterpret_cast<const char*>(data), size };
	}

	// struct Material in voxel_render.wgsl.
	struct MaterialGpu
	{
		glm::vec4 surface;
		glm::vec4 clear;
		glm::vec4 absorption;
		glm::vec4 scatter;
		glm::vec4 relief;	// relief, bevel (texels), noise (0..1), grain (0..1)
		glm::vec4 reliefExtra;	// texture strength (0..1), top layer (-1 self), side layer (-1 self), distance (blocks)
	};
	static_assert(sizeof(MaterialGpu) == 96);

	// struct Cull in voxel_cull.wgsl.
	struct CullGpu
	{
		std::uint32_t count;
		std::uint32_t stride;
		float reliefReach;
		std::uint32_t occlusion;
	};
	// struct DrawArgs in voxel_cull.wgsl (a DrawIndirect's arguments).
	struct DrawArgsGpu
	{
		std::uint32_t vertexCount;
		std::uint32_t instanceCount;
		std::uint32_t firstVertex;
		std::uint32_t firstInstance;
	};
	// The culling's lists (see voxel_cull.wgsl): for depth, solid opaque, cutout opaque, 3 solid shadow cascades, 2 cutout
	// ones, and (8) solid opaque out of relief's reach; for shading, the others.
	constexpr std::uint32_t s_scaled_list{ 7 }, s_plain_list{ 8 }, s_far_cutout_list{ 9 }, s_solid_shading_list{ 10 },
		s_cutout_shading_list{ 11 }, s_lists{ 12 };
	// The first level of the farthest depths (a power of two each way; each next is half as large, down to one texel).
	constexpr std::uint32_t s_farthest_width{ 1024 }, s_farthest_height{ 512 }, s_farthest_levels{ 11 };
	constexpr std::uint32_t s_batch_quads{ 64 };

	constexpr std::uint64_t s_initial_pool_quads{ 1u << 18 };	// 2 MiB
	constexpr std::uint64_t s_cascade_stride{ 256 };	// uniform dynamic offsets are 256-byte aligned
	constexpr std::uint64_t s_quad_bytes{ sizeof(ax::voxel::VoxelQuad) };
	constexpr std::uint64_t s_counter_bytes{ 16 };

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

	// Uploads layers of RGBA8 images with their mipmaps into a new texture array.
	ax::gpu::TrackedTexture upload_layers(const wgpu::Device& device, const wgpu::Queue& queue, const char* label, wgpu::TextureFormat format,
		std::uint32_t width, std::uint32_t height, std::uint32_t layers, std::span<const std::uint8_t> rgba)
	{
		const auto layerBytes{ static_cast<std::size_t>(width) * height * 4 };
		std::uint32_t mips{ 1 };
		while ((std::max(width, height) >> mips) > 0) ++mips;
		wgpu::TextureDescriptor desc{};
		desc.label = label;
		desc.size = { width, height, layers };
		desc.format = format;
		desc.mipLevelCount = mips;
		desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
		auto texture{ ax::gpu::create_texture(device, desc, "Voxels") };
		for (std::uint32_t layer{}; layer < layers; ++layer)
		{
			std::vector<std::uint8_t> level(rgba.begin() + static_cast<std::ptrdiff_t>(layerBytes * layer),
				rgba.begin() + static_cast<std::ptrdiff_t>(layerBytes * (layer + 1)));
			auto w{ width }, h{ height };
			for (std::uint32_t mip{}; mip < mips; ++mip)
			{
				wgpu::TexelCopyTextureInfo destination{};
				destination.texture = texture;
				destination.mipLevel = mip;
				destination.origin = { 0, 0, layer };
				wgpu::TexelCopyBufferLayout layout{};
				layout.bytesPerRow = w * 4;
				layout.rowsPerImage = h;
				const wgpu::Extent3D extent{ w, h, 1 };
				queue.WriteTexture(&destination, level.data(), level.size(), &layout, &extent);
				if (mip + 1 < mips)
				{
					level = downsample(level, w, h);
					w = std::max(w / 2, 1u);
					h = std::max(h / 2, 1u);
				}
			}
		}
		return texture;
	}

	MaterialGpu to_gpu(const ax::VoxelMaterial& m, std::size_t layerCount = 0)
	{
		const auto valid_layer{ [&](std::int32_t layer) -> float
		{
			return layer >= 0 && static_cast<std::size_t>(layer) < layerCount ? static_cast<float>(layer) : -1.0f;
		} };
		return { .surface = { m.metalness, m.specular, m.normalStrength, m.emissive },
			.clear = { m.ior, m.refraction, m.waves, std::max(m.waveScale, 0.01f) },
			.absorption = { m.absorption, m.foam },
			.scatter = { m.scatter, 0.0f },
			.relief = { std::max(m.relief, 0.0f), std::max(m.bevel, 0.0f), std::clamp(m.reliefNoise, 0.0f, 1.0f),
				std::clamp(m.reliefGrain, 0.0f, 1.0f) },
			.reliefExtra = { std::clamp(m.reliefTexture, 0.0f, 1.0f), valid_layer(m.reliefTopLayer),
				valid_layer(m.reliefSideLayer), std::max(m.reliefDistance, 0.0f) } };
	}

	wgpu::BindGroupLayoutEntry storage_entry(std::uint32_t binding, wgpu::ShaderStage visibility, bool writable = false)
	{
		wgpu::BindGroupLayoutEntry entry{};
		entry.binding = binding;
		entry.visibility = visibility;
		entry.buffer.type = writable ? wgpu::BufferBindingType::Storage : wgpu::BufferBindingType::ReadOnlyStorage;
		return entry;
	}
}

namespace ax
{
	bool VoxelRenderer::init(SceneRenderer& scene)
	{
		m_scene = &scene;
		m_device = scene.device();
		m_queue = scene.queue();

		constexpr auto vertex{ wgpu::ShaderStage::Vertex }, fragment{ wgpu::ShaderStage::Fragment };
		std::array<wgpu::BindGroupLayoutEntry, 9> entries{};
		// (Solid faces work out from their quad, per pixel, what is drawn there.)
		entries[0] = storage_entry(0, vertex | fragment);
		entries[8] = storage_entry(8, vertex | fragment);
		entries[1] = storage_entry(1, vertex | fragment);
		entries[2] = storage_entry(2, vertex | fragment);
		for (const std::uint32_t binding : { 3u, 4u })
		{
			entries[binding].binding = binding;
			entries[binding].visibility = fragment;
			entries[binding].texture.sampleType = wgpu::TextureSampleType::Float;
			entries[binding].texture.viewDimension = wgpu::TextureViewDimension::e2DArray;
		}
		for (const std::uint32_t binding : { 5u, 6u })
		{
			entries[binding].binding = binding;
			entries[binding].visibility = fragment;
			entries[binding].sampler.type = wgpu::SamplerBindingType::Filtering;
		}
		entries[7] = storage_entry(7, fragment);
		wgpu::BindGroupLayoutDescriptor layoutDesc{};
		layoutDesc.label = "Voxels";
		layoutDesc.entryCount = entries.size();
		layoutDesc.entries = entries.data();
		m_layout = m_device.CreateBindGroupLayout(&layoutDesc);

		std::string source{ SceneRenderer::common_shader_source() };
		source.append(SceneRenderer::scene_inputs_shader_source());
		source.append(text(s_section_shader, sizeof(s_section_shader)));
		source.append(text(s_voxel_shader, sizeof(s_voxel_shader)));
		wgpu::ShaderSourceWGSL wgsl{};
		wgsl.code = { source.data(), source.size() };
		wgpu::ShaderModuleDescriptor shaderDesc{};
		shaderDesc.nextInChain = &wgsl;
		shaderDesc.label = "Voxels";
		const auto shader{ m_device.CreateShaderModule(&shaderDesc) };

		{
			const std::array<wgpu::BindGroupLayout, 2> layouts{ scene.frame_layout(), m_layout };
			wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{};
			pipelineLayoutDesc.bindGroupLayoutCount = layouts.size();
			pipelineLayoutDesc.bindGroupLayouts = layouts.data();
			const auto targets{ SceneRenderer::opaque_targets() };
			wgpu::FragmentState fragmentState{};
			fragmentState.module = shader;
			fragmentState.entryPoint = "fs_voxel_opaque";
			fragmentState.targetCount = targets.size();
			fragmentState.targets = targets.data();
			wgpu::DepthStencilState depth{};
			depth.format = SceneRenderer::depth_format;
			depth.depthWriteEnabled = wgpu::OptionalBool::True;
			depth.depthCompare = wgpu::CompareFunction::Greater;
			wgpu::RenderPipelineDescriptor desc{};
			desc.layout = m_device.CreatePipelineLayout(&pipelineLayoutDesc);
			desc.vertex.module = shader;
			desc.vertex.entryPoint = "vs_voxel_id_batched";
			desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
			desc.primitive.frontFace = wgpu::FrontFace::CCW;
			desc.primitive.cullMode = wgpu::CullMode::Back;
			desc.depthStencil = &depth;
			desc.multisample.count = 1;
			desc.fragment = &fragmentState;
			// A depth-only pre-pass (draw_depth) discards beveled silhouettes and leaves' gaps, so the shading pass runs with
			// Equal-Z and no discard, preserving full hardware early-Z rejection on occluded terrain behind it.
			{
				wgpu::DepthStencilState equalDepth{ depth };
				equalDepth.depthWriteEnabled = wgpu::OptionalBool::False;
				equalDepth.depthCompare = wgpu::CompareFunction::Equal;
				desc.depthStencil = &equalDepth;
				desc.label = "VoxelsOpaqueReliefBatched";
				m_opaqueReliefBatchedPipeline = m_device.CreateRenderPipeline(&desc);
				wgpu::FragmentState depthFragment{ fragmentState };
				depthFragment.entryPoint = "fs_voxel_relief_depth";
				depthFragment.targetCount = 0;
				depthFragment.targets = nullptr;
				desc.depthStencil = &depth;
				desc.fragment = &depthFragment;
				desc.label = "VoxelsReliefDepthBatched";
				m_reliefDepthBatchedPipeline = m_device.CreateRenderPipeline(&desc);
				// (Out of relief's reach nothing is cut away: no fragment shader.)
				desc.fragment = nullptr;
				desc.label = "VoxelsDepthBatched";
				desc.vertex.entryPoint = "vs_voxel_depth_batched";
				m_depthBatchedPipeline = m_device.CreateRenderPipeline(&desc);
				desc.vertex.entryPoint = "vs_voxel_batched";
				desc.fragment = &depthFragment;
				depthFragment.entryPoint = "fs_voxel_cutout_depth";
				desc.label = "VoxelsCutoutDepthBatched";
				m_cutoutDepthBatchedPipeline = m_device.CreateRenderPipeline(&desc);
				desc.fragment = &fragmentState;
				desc.depthStencil = &equalDepth;
				fragmentState.entryPoint = "fs_voxel_cutout_equal";
				desc.label = "VoxelsCutoutBatched";
				m_cutoutBatchedPipeline = m_device.CreateRenderPipeline(&desc);
				desc.depthStencil = &depth;
			}
			fragmentState.entryPoint = "fs_voxel_scaled";
			desc.label = "VoxelsScaledBatched";
			desc.vertex.entryPoint = "vs_voxel_id_batched";
			m_scaledBatchedPipeline = m_device.CreateRenderPipeline(&desc);
			fragmentState.entryPoint = "fs_voxel_cutout";
			desc.label = "VoxelsCutout";
			desc.vertex.entryPoint = "vs_voxel";
			m_cutoutPipeline = m_device.CreateRenderPipeline(&desc);
			desc.label = "VoxelsFarCutoutBatched";
			desc.vertex.entryPoint = "vs_voxel_sway_id_batched";
			fragmentState.entryPoint = "fs_voxel_far_cutout";
			m_farCutoutBatchedPipeline = m_device.CreateRenderPipeline(&desc);
		}
		{
			const std::array<wgpu::BindGroupLayout, 3> layouts{ scene.frame_layout(), m_layout, scene.scene_inputs_layout() };
			wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{};
			pipelineLayoutDesc.bindGroupLayoutCount = layouts.size();
			pipelineLayoutDesc.bindGroupLayouts = layouts.data();
			// The shader writes what to add, and in alpha the share of what is already there to keep.
			wgpu::BlendState blend{};
			blend.color = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::One, .dstFactor = wgpu::BlendFactor::SrcAlpha };
			blend.alpha = { .operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero, .dstFactor = wgpu::BlendFactor::One };
			wgpu::ColorTargetState target{};
			target.format = SceneRenderer::hdr_format;
			target.blend = &blend;
			wgpu::FragmentState fragmentState{};
			fragmentState.module = shader;
			fragmentState.entryPoint = "fs_voxel_translucent";
			fragmentState.targetCount = 1;
			fragmentState.targets = &target;
			wgpu::DepthStencilState depth{};
			depth.format = SceneRenderer::depth_format;
			depth.depthWriteEnabled = wgpu::OptionalBool::False;
			depth.depthCompare = wgpu::CompareFunction::Greater;
			wgpu::RenderPipelineDescriptor desc{};
			desc.label = "VoxelsTranslucent";
			desc.layout = m_device.CreatePipelineLayout(&pipelineLayoutDesc);
			desc.vertex.module = shader;
			desc.vertex.entryPoint = "vs_voxel";
			desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
			desc.primitive.frontFace = wgpu::FrontFace::CCW;
			// Translucent faces show from both sides (water seen from below).
			desc.primitive.cullMode = wgpu::CullMode::None;
			desc.depthStencil = &depth;
			desc.multisample.count = 1;
			desc.fragment = &fragmentState;
			m_translucentPipeline = m_device.CreateRenderPipeline(&desc);
		}

		// Shadows: the same quads, depth only, through each cascade's matrix (a uniform at a dynamic offset per cascade).
		{
			wgpu::BindGroupLayoutEntry entry{};
			entry.binding = 3;
			entry.visibility = vertex;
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
			wgpu::FragmentState fragmentState{};
			fragmentState.module = shader;
			fragmentState.entryPoint = "fs_voxel_shadow";
			fragmentState.targetCount = 0;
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
			desc.fragment = &fragmentState;
			m_shadowPipeline = m_device.CreateRenderPipeline(&desc);
			fragmentState.entryPoint = "fs_voxel_shadow_cutout";
			desc.label = "VoxelsShadowBatched";
			desc.vertex.entryPoint = "vs_voxel_shadow_batched";
			m_shadowBatchedPipeline = m_device.CreateRenderPipeline(&desc);
			// Solid shadow casters have no alpha cutouts: omitting the fragment stage and extra interpolators unlocks double-speed Z-only rasterisation.
			desc.label = "VoxelsShadowSolidBatched";
			desc.vertex.entryPoint = "vs_voxel_shadow_solid_batched";
			desc.fragment = nullptr;
			m_shadowSolidBatchedPipeline = m_device.CreateRenderPipeline(&desc);

			// Panes' colour in the shadow tint maps (no depth: the light through them multiplies, the nearest depth is kept).
			const auto tintBlend{ SceneRenderer::shadow_tint_blend() };
			wgpu::ColorTargetState tintTarget{};
			tintTarget.format = SceneRenderer::shadow_tint_format;
			tintTarget.blend = &tintBlend;
			fragmentState.entryPoint = "fs_voxel_tint";
			fragmentState.targetCount = 1;
			fragmentState.targets = &tintTarget;
			desc.label = "VoxelsShadowTint";
			desc.vertex.entryPoint = "vs_voxel_tint";
			desc.depthStencil = nullptr;
			desc.fragment = &fragmentState;
			m_tintPipeline = m_device.CreateRenderPipeline(&desc);
		}

		// GPU culling (compute and indirect draws: core WebGPU).
		{
			constexpr auto compute{ wgpu::ShaderStage::Compute };
			std::array<wgpu::BindGroupLayoutEntry, 5> cullEntries{};
			cullEntries[0] = storage_entry(0, compute);
			cullEntries[1].binding = 1;
			cullEntries[1].visibility = compute;
			cullEntries[1].buffer.type = wgpu::BufferBindingType::Uniform;
			for (std::uint32_t binding{ 2 }; binding < 5; ++binding) cullEntries[binding] = storage_entry(binding, compute, true);
			wgpu::BindGroupLayoutDescriptor cullLayoutDesc{};
			cullLayoutDesc.label = "VoxelCull";
			cullLayoutDesc.entryCount = cullEntries.size();
			cullLayoutDesc.entries = cullEntries.data();
			m_cullLayout = m_device.CreateBindGroupLayout(&cullLayoutDesc);
			const std::array<wgpu::BindGroupLayout, 2> layouts{ scene.shadow_frame_layout(), m_cullLayout };
			wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{};
			pipelineLayoutDesc.bindGroupLayoutCount = layouts.size();
			pipelineLayoutDesc.bindGroupLayouts = layouts.data();
			std::string cullSource{ SceneRenderer::common_shader_source() };
			cullSource.append(text(s_section_shader, sizeof(s_section_shader)));
			cullSource.append(text(s_cull_shader, sizeof(s_cull_shader)));
			wgpu::ShaderSourceWGSL cullWgsl{};
			cullWgsl.code = { cullSource.data(), cullSource.size() };
			wgpu::ShaderModuleDescriptor cullShaderDesc{};
			cullShaderDesc.nextInChain = &cullWgsl;
			cullShaderDesc.label = "VoxelCull";
			wgpu::ComputePipelineDescriptor desc{};
			desc.label = "VoxelCull";
			desc.layout = m_device.CreatePipelineLayout(&pipelineLayoutDesc);
			desc.compute.module = m_device.CreateShaderModule(&cullShaderDesc);
			desc.compute.entryPoint = "cs_cull";
			m_cullPipeline = m_device.CreateComputePipeline(&desc);

			// The second culling, by the depth pre-pass, and what makes the farthest depths it reads.
			const auto create_layout{ [this](const char* label, std::span<const wgpu::BindGroupLayoutEntry> entries)
			{
				wgpu::BindGroupLayoutDescriptor layoutDesc{};
				layoutDesc.label = label;
				layoutDesc.entryCount = entries.size();
				layoutDesc.entries = entries.data();
				return m_device.CreateBindGroupLayout(&layoutDesc);
			} };
			std::array<wgpu::BindGroupLayoutEntry, 3> farthestEntries{};
			for (std::uint32_t binding{}; binding < 3; ++binding)
			{
				farthestEntries[binding].binding = binding;
				farthestEntries[binding].visibility = compute;
			}
			farthestEntries[0].texture.sampleType = wgpu::TextureSampleType::Depth;
			farthestEntries[1].storageTexture.access = wgpu::StorageTextureAccess::WriteOnly;
			farthestEntries[1].storageTexture.format = wgpu::TextureFormat::R32Float;
			farthestEntries[2].texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;
			m_farthestBaseLayout = create_layout("VoxelFarthestBase", std::span{ farthestEntries }.first(2));
			m_farthestHalfLayout = create_layout("VoxelFarthestHalf", std::span{ farthestEntries }.last(2));
			wgpu::BindGroupLayoutEntry occlusionEntry{ farthestEntries[2] };
			occlusionEntry.binding = 0;
			m_occlusionLayout = create_layout("VoxelOcclusion", std::span{ &occlusionEntry, 1 });

			const std::array<wgpu::BindGroupLayout, 3> visibleLayouts{ scene.shadow_frame_layout(), m_cullLayout, m_occlusionLayout };
			pipelineLayoutDesc.bindGroupLayoutCount = visibleLayouts.size();
			pipelineLayoutDesc.bindGroupLayouts = visibleLayouts.data();
			desc.label = "VoxelCullVisible";
			desc.layout = m_device.CreatePipelineLayout(&pipelineLayoutDesc);
			desc.compute.entryPoint = "cs_cull_visible";
			m_cullVisiblePipeline = m_device.CreateComputePipeline(&desc);

			wgpu::ShaderSourceWGSL occlusionWgsl{};
			const auto occlusionSource{ text(s_occlusion_shader, sizeof(s_occlusion_shader)) };
			occlusionWgsl.code = { occlusionSource.data(), occlusionSource.size() };
			wgpu::ShaderModuleDescriptor occlusionShaderDesc{};
			occlusionShaderDesc.nextInChain = &occlusionWgsl;
			occlusionShaderDesc.label = "VoxelOcclusion";
			desc.compute.module = m_device.CreateShaderModule(&occlusionShaderDesc);
			pipelineLayoutDesc.bindGroupLayoutCount = 1;
			pipelineLayoutDesc.bindGroupLayouts = &m_farthestBaseLayout;
			desc.label = "VoxelFarthestBase";
			desc.layout = m_device.CreatePipelineLayout(&pipelineLayoutDesc);
			desc.compute.entryPoint = "cs_farthest_base";
			m_farthestBasePipeline = m_device.CreateComputePipeline(&desc);
			pipelineLayoutDesc.bindGroupLayouts = &m_farthestHalfLayout;
			desc.label = "VoxelFarthestHalf";
			desc.layout = m_device.CreatePipelineLayout(&pipelineLayoutDesc);
			desc.compute.entryPoint = "cs_farthest_half";
			m_farthestHalfPipeline = m_device.CreateComputePipeline(&desc);

			wgpu::BufferDescriptor counterDesc{};
			counterDesc.label = "VoxelCullCounters";
			counterDesc.size = s_counter_bytes;
			counterDesc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopySrc | wgpu::BufferUsage::CopyDst;
			m_counters = gpu::create_buffer(m_device, counterDesc, "Voxels");
			for (auto& readback : m_readbacks)
			{
				wgpu::BufferDescriptor readDesc{};
				readDesc.label = "VoxelCullReadback";
				readDesc.size = s_counter_bytes;
				readDesc.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst;
				readback.buffer = gpu::create_buffer(m_device, readDesc, "Voxels");
			}
			m_gpuCullingAvailable = m_cullPipeline != nullptr && m_cullVisiblePipeline != nullptr && m_farthestBasePipeline != nullptr
				&& m_farthestHalfPipeline != nullptr
				&& m_reliefDepthBatchedPipeline != nullptr && m_depthBatchedPipeline != nullptr && m_opaqueReliefBatchedPipeline != nullptr
				&& m_scaledBatchedPipeline != nullptr && m_cutoutBatchedPipeline != nullptr
				&& m_cutoutDepthBatchedPipeline != nullptr && m_farCutoutBatchedPipeline != nullptr
				&& m_shadowSolidBatchedPipeline != nullptr && m_shadowBatchedPipeline != nullptr;
		}

		wgpu::SamplerDescriptor samplerDesc{};
		samplerDesc.label = "Voxels";
		samplerDesc.addressModeU = wgpu::AddressMode::Repeat;
		samplerDesc.addressModeV = wgpu::AddressMode::Repeat;
		samplerDesc.magFilter = wgpu::FilterMode::Nearest;
		samplerDesc.minFilter = wgpu::FilterMode::Linear;
		samplerDesc.mipmapFilter = wgpu::MipmapFilterMode::Linear;
		m_sampler = m_device.CreateSampler(&samplerDesc);
		samplerDesc.label = "VoxelsSmooth";
		samplerDesc.magFilter = wgpu::FilterMode::Linear;
		samplerDesc.maxAnisotropy = 1;
		m_linearSampler = m_device.CreateSampler(&samplerDesc);

		// A plain white layer and default materials until they are set.
		const std::array<std::uint8_t, 4> white{ 255, 255, 255, 255 };
		set_textures(1, 1, 1, white);
		set_materials({});
		grow_pool(s_initial_pool_quads);
		return m_cutoutPipeline != nullptr && m_translucentPipeline != nullptr && m_shadowPipeline != nullptr;
	}

	void VoxelRenderer::shutdown()
	{
		if (m_scene) m_scene->remove_layer(this);
		for (auto& readback : m_readbacks)
			if (*readback.state == 3) readback.buffer.Unmap();
		*this = {};
	}

	bool VoxelRenderer::set_textures(std::uint32_t width, std::uint32_t height, std::uint32_t layers, std::span<const std::uint8_t> rgba,
		std::span<const std::uint8_t> material)
	{
		const auto layerBytes{ static_cast<std::size_t>(width) * height * 4 };
		if (width == 0 || height == 0 || layers == 0 || rgba.size() < layerBytes * layers)
		{
			spdlog::error("VoxelRenderer::set_textures: {} bytes is not {} layers of {}x{}", rgba.size(), layers, width, height);
			return false;
		}
		if (!material.empty() && material.size() < layerBytes * layers)
		{
			spdlog::error("VoxelRenderer::set_textures: {} material bytes is not {} layers of {}x{}", material.size(), layers, width, height);
			return false;
		}
		m_textures = upload_layers(m_device, m_queue, "VoxelTextures", wgpu::TextureFormat::RGBA8UnormSrgb, width, height, layers, rgba);
		// Without material images: flat, fairly rough, not glowing.
		std::vector<std::uint8_t> flat{};
		if (material.empty())
		{
			flat.resize(layerBytes * layers);
			for (std::size_t texel{}; texel < flat.size() / 4; ++texel)
			{
				flat[texel * 4] = 128;
				flat[texel * 4 + 1] = 128;
				flat[texel * 4 + 2] = 217;
				flat[texel * 4 + 3] = 0;
			}
			material = flat;
		}
		m_materialTextures = upload_layers(m_device, m_queue, "VoxelMaterialTextures", wgpu::TextureFormat::RGBA8Unorm, width, height, layers, material);
		wgpu::TextureViewDescriptor viewDesc{};
		viewDesc.dimension = wgpu::TextureViewDimension::e2DArray;
		m_textureView = m_textures.CreateView(&viewDesc);
		m_materialView = m_materialTextures.CreateView(&viewDesc);
		rebuild_groups();
		return true;
	}

	void VoxelRenderer::set_materials(std::span<const VoxelMaterial> materials)
	{
		std::vector<MaterialGpu> data{};
		for (const auto& material : materials) data.push_back(to_gpu(material, materials.size()));
		m_paneLayers.assign(materials.size(), false);
		m_hasRelief = false;
		float reach{};
		for (std::size_t layer{}; layer < materials.size(); ++layer)
		{
			m_paneLayers[layer] = materials[layer].absorption == glm::vec3{ 0.0f };
			if (materials[layer].relief > 0.0f || materials[layer].bevel > 0.0f) m_hasRelief = true;
			reach = std::max(reach, materials[layer].reliefDistance);
		}
		// relief_far in voxel_render.wgsl, and a little over. (A layer may take another's relief, at its own distance.)
		m_reliefReach = m_hasRelief ? reach * 1.8f + 1.0f : 0.0f;
		// Layers past the end (and an empty list) read the default.
		for (int spare{}; spare < 64; ++spare) data.push_back(to_gpu(VoxelMaterial{}));
		wgpu::BufferDescriptor desc{};
		desc.label = "VoxelMaterials";
		desc.size = data.size() * sizeof(MaterialGpu);
		desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
		m_materials = gpu::create_buffer(m_device, desc, "Voxels");
		m_queue.WriteBuffer(m_materials, 0, data.data(), desc.size);
		rebuild_groups();
	}

	bool VoxelRenderer::grow_pool(std::uint64_t minimumQuads)
	{
		// (Not initialised: there is nowhere to upload to.)
		if (m_device == nullptr) return false;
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
		desc.label = "VoxelQuadLight";
		auto lightPool{ gpu::create_buffer(m_device, desc, "Voxels") };
		if (m_pool != nullptr && m_poolCapacity > 0)
		{
			auto encoder{ m_device.CreateCommandEncoder() };
			encoder.CopyBufferToBuffer(m_pool, 0, pool, 0, m_poolCapacity * s_quad_bytes);
			encoder.CopyBufferToBuffer(m_lightPool, 0, lightPool, 0, m_poolCapacity * s_quad_bytes);
			const auto commands{ encoder.Finish() };
			m_queue.Submit(1, &commands);
		}
		// The new space joins the free list (merged with a free tail).
		free_range(m_poolCapacity, capacity - m_poolCapacity);
		m_pool = std::move(pool);
		m_lightPool = std::move(lightPool);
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

	VoxelMeshId VoxelRenderer::upload(const voxel::VoxelMesh& mesh, bool glowFromIndirect, const voxel::VoxelOccupancy* occupancy)
	{
		ZoneScopedN("VoxelRenderer::upload");
		if (mesh.empty()) return invalid_voxel_mesh;
		const auto quads{ static_cast<std::uint64_t>(mesh.opaque.size() + mesh.translucent.size()) };
		constexpr auto occupancyQuads{ static_cast<std::uint32_t>(sizeof(voxel::VoxelOccupancy) / s_quad_bytes) };
		static_assert(sizeof(voxel::VoxelOccupancy) % s_quad_bytes == 0);
		const auto extra{ occupancy != nullptr && !mesh.opaque.empty() ? occupancyQuads : 0u };
		std::uint64_t offset{};
		if (!allocate(quads + extra, offset)) return invalid_voxel_mesh;
		const auto write{ [&](const wgpu::Buffer& buffer, std::uint64_t at, const void* data, std::size_t count)
		{
			if (count > 0) m_queue.WriteBuffer(buffer, at * s_quad_bytes, data, count * s_quad_bytes);
		} };
		const bool lit{ mesh.opaqueLight.size() == mesh.opaque.size() && mesh.translucentLight.size() == mesh.translucent.size() && mesh.lit() };
		// The opaque quads go up grouped by face (the six solid faces, then cutout/crossed quads in group 6), so culling
		// can skip back faces and draw solid terrain with hardware early-Z before alpha-tested cutouts.
		const auto group{ [](const voxel::VoxelQuad& quad)
		{
			return quad.cutout() || quad.face() >= voxel::Face::CrossA ? 6u : static_cast<std::uint32_t>(quad.face());
		} };
		std::array<std::uint32_t, 8> faceStart{};
		for (const auto& quad : mesh.opaque) ++faceStart[group(quad) + 1];
		for (std::size_t index{ 1 }; index < faceStart.size(); ++index) faceStart[index] += faceStart[index - 1];
		std::vector<voxel::VoxelQuad> grouped(mesh.opaque.size());
		std::vector<voxel::VoxelQuadLight> groupedLight(lit ? mesh.opaque.size() : 0);
		{
			auto next{ faceStart };
			for (std::size_t index{}; index < mesh.opaque.size(); ++index)
			{
				const auto at{ next[group(mesh.opaque[index])]++ };
				grouped[at] = mesh.opaque[index];
				if (lit) groupedLight[at] = mesh.opaqueLight[index];
			}
		}
		write(m_pool, offset, grouped.data(), grouped.size());
		write(m_pool, offset + mesh.opaque.size(), mesh.translucent.data(), mesh.translucent.size());
		if (extra > 0) write(m_pool, offset + quads, occupancy->data(), extra);
		if (lit)
		{
			write(m_lightPool, offset, groupedLight.data(), groupedLight.size());
			write(m_lightPool, offset + mesh.opaque.size(), mesh.translucentLight.data(), mesh.translucentLight.size());
		}
		std::uint32_t slot{};
		if (!m_freeSlots.empty())
		{
			slot = m_freeSlots.back();
			m_freeSlots.pop_back();
		}
		else
		{
			slot = static_cast<std::uint32_t>(m_meshes.size());
			m_meshes.emplace_back();
		}
		const std::uint32_t gen{ (m_nextGeneration++ % 4095u) + 1u };
		const auto id{ static_cast<VoxelMeshId>((gen << 20) | (slot & 0xFFFFFu)) };
		m_meshes[slot] = Mesh{ .id = id, .offset = offset, .opaque = static_cast<std::uint32_t>(mesh.opaque.size()),
			.translucent = static_cast<std::uint32_t>(mesh.translucent.size()), .lit = lit, .glowFromIndirect = glowFromIndirect,
			.occupancy = extra, .faceStart = faceStart };
		// Which texture layers its translucent faces use (to tell panes, which tint the light, from bodies of water).
		auto& translucentLayers{ m_meshes[slot].translucentLayers };
		translucentLayers.clear();
		for (const auto& quad : mesh.translucent) translucentLayers.push_back(quad.layer());
		std::sort(translucentLayers.begin(), translucentLayers.end());
		translucentLayers.erase(std::unique(translucentLayers.begin(), translucentLayers.end()), translucentLayers.end());
		++m_meshCount;
		return id;
	}

	VoxelRenderer::Mesh* VoxelRenderer::mesh_of(VoxelMeshId id) noexcept
	{
		if (id == invalid_voxel_mesh) return nullptr;
		const auto slot{ static_cast<std::uint32_t>(id) & 0xFFFFFu };
		if (slot >= m_meshes.size()) return nullptr;
		auto& mesh{ m_meshes[slot] };
		return mesh.id == id ? &mesh : nullptr;
	}

	const VoxelRenderer::Mesh* VoxelRenderer::mesh_of(VoxelMeshId id) const noexcept
	{
		if (id == invalid_voxel_mesh) return nullptr;
		const auto slot{ static_cast<std::uint32_t>(id) & 0xFFFFFu };
		if (slot >= m_meshes.size()) return nullptr;
		const auto& mesh{ m_meshes[slot] };
		return mesh.id == id ? &mesh : nullptr;
	}

	void VoxelRenderer::release(VoxelMeshId id)
	{
		auto* mesh{ mesh_of(id) };
		if (mesh == nullptr) return;
		const auto quads{ static_cast<std::uint64_t>(mesh->opaque) + mesh->translucent + mesh->occupancy };
		free_range(mesh->offset, quads);
		m_poolUsed -= quads;
		mesh->id = invalid_voxel_mesh;
		m_freeSlots.push_back(static_cast<std::uint32_t>(id) & 0xFFFFFu);
		--m_meshCount;
	}

	void VoxelRenderer::draw(VoxelMeshId id, const glm::dmat4& localToWorld, const glm::vec3& boundsMin, const glm::vec3& boundsMax,
		std::uint64_t motionKey, bool sway)
	{
		draw(id, localToWorld, boundsMin, boundsMax, motionKey, sway, DrawFade{});
	}

	void VoxelRenderer::draw(VoxelMeshId id, const glm::dmat4& localToWorld, const glm::vec3& boundsMin, const glm::vec3& boundsMax,
		std::uint64_t motionKey, bool sway, const DrawFade& fade)
	{
		if (id == invalid_voxel_mesh) return;
		// The most the wind moves a vertex (voxel_render.wgsl sway_offset) is under this many blocks.
		constexpr float max_sway{ 1.25f };
		const glm::vec3 pad{ sway ? max_sway : 0.0f };
		m_draws.push_back({ id, localToWorld, boundsMin - pad, boundsMax + pad, motionKey, sway, fade });
	}

	void VoxelRenderer::draw_moving(VoxelMeshId id, const glm::dmat4& localToWorld, const glm::vec3& boundsMin, const glm::vec3& boundsMax,
		std::uint64_t motionKey)
	{
		if (id == invalid_voxel_mesh) return;
		m_draws.push_back({ id, localToWorld, boundsMin, boundsMax, motionKey, false, DrawFade{}, true });
	}

	void VoxelRenderer::draw_fine(VoxelMeshId id, const glm::dmat4& localToWorld, int textureShift, const glm::vec3& boundsMin,
		const glm::vec3& boundsMax)
	{
		if (id == invalid_voxel_mesh) return;
		m_draws.push_back({ id, localToWorld, boundsMin, boundsMax, 0, false, DrawFade{}, false,
			static_cast<std::uint8_t>(std::clamp(textureShift, 0, 15)) });
	}

	ShadowChanges VoxelRenderer::shadow_changes(const SceneFrame& frame) const
	{
		const auto found{ m_views.find(frame.view) };
		return { .moving = found != m_views.end() && !found->second.movers.empty(), .stillChanged = m_stillDigest != m_lastStillDigest,
			.tinted = found != m_views.end() && !found->second.panes.empty() };
	}

	bool VoxelRenderer::moving_casters_near(const SceneFrame& frame, const glm::vec3& centre, float radius) const
	{
		const auto found{ m_views.find(frame.view) };
		if (found == m_views.end()) return false;
		for (const auto& mover : found->second.movers)
		{
			const glm::vec3 offset{ glm::vec3{ mover.sphere } - centre };
			const float reach{ mover.sphere.w + radius };
			if (glm::dot(offset, offset) < reach * reach) return true;
		}
		return false;
	}

	bool VoxelRenderer::still_changed_near(const SceneFrame& frame, const glm::vec3& centre, float radius) const
	{
		const glm::dvec3 world{ frame.camera.position + glm::dvec3{ centre } };
		for (const auto& change : m_stillChanges)
		{
			const auto offset{ glm::dvec3{ change } - world };
			const double reach{ change.w + static_cast<double>(radius) };
			if (glm::dot(offset, offset) < reach * reach) return true;
		}
		return false;
	}

	bool VoxelRenderer::still_changed_in(const SceneFrame& frame, const glm::mat4& viewProjection) const
	{
		// Each change's sphere against the clip volume ([-1, 1] across, [0, 1] deep). The sphere's reach along each clip
		// axis is its radius times that row's length, exact for the orthographic cascades; anything else is assumed hit.
		if (viewProjection[0][3] != 0.0f || viewProjection[1][3] != 0.0f || viewProjection[2][3] != 0.0f || viewProjection[3][3] != 1.0f)
			return !m_stillChanges.empty();
		const glm::vec3 rows[3]{
			{ viewProjection[0][0], viewProjection[1][0], viewProjection[2][0] },
			{ viewProjection[0][1], viewProjection[1][1], viewProjection[2][1] },
			{ viewProjection[0][2], viewProjection[1][2], viewProjection[2][2] } };
		const glm::vec3 scale{ glm::length(rows[0]), glm::length(rows[1]), glm::length(rows[2]) };
		for (const auto& change : m_stillChanges)
		{
			const glm::vec3 relative{ glm::dvec3{ change } - frame.camera.position };
			const auto clip{ viewProjection * glm::vec4{ relative, 1.0f } };
			const auto reach{ scale * static_cast<float>(change.w) };
			if (clip.x - reach.x <= 1.0f && clip.x + reach.x >= -1.0f && clip.y - reach.y <= 1.0f && clip.y + reach.y >= -1.0f
				&& clip.z - reach.z <= 1.0f && clip.z + reach.z >= 0.0f)
				return true;
		}
		return false;
	}

	bool VoxelRenderer::pane_mesh(const Mesh& mesh) const noexcept
	{
		for (const auto layer : mesh.translucentLayers)
			if (layer >= m_paneLayers.size() || m_paneLayers[layer]) return true;
		return false;
	}

	void VoxelRenderer::draw_shadow_tint(wgpu::RenderPassEncoder& pass, const SceneFrame& frame, const ShadowCascade& cascade)
	{
		auto& v{ view(frame.view) };
		if (v.panes.empty() || v.group == nullptr || m_tintPipeline == nullptr) return;
		const auto offset{ static_cast<std::uint32_t>(cascade.slot * s_cascade_stride) };
		m_queue.WriteBuffer(v.cascadeBuffer, offset, &cascade.viewProjection, sizeof(glm::mat4));
		pass.SetPipeline(m_tintPipeline);
		pass.SetBindGroup(0, frame.shadowFrameGroup);
		pass.SetBindGroup(1, v.group);
		pass.SetBindGroup(2, v.cascadeGroup, 1, &offset);
		for (const auto& pane : v.panes)
		{
			if (outside_view(cascade.viewProjection * pane.caster.model, pane.caster.boundsMin, pane.caster.boundsMax)) continue;
			pass.Draw(pane.caster.opaque * 6, 1, pane.firstVertex, pane.caster.section);
		}
	}

	VoxelRenderer::View& VoxelRenderer::view(std::uint32_t index)
	{
		auto& v{ m_views[index] };
		if (v.cascadeBuffer == nullptr)
		{
			wgpu::BufferDescriptor bufferDesc{};
			bufferDesc.label = "VoxelCascade";
			bufferDesc.size = s_cascade_stride * SceneRenderer::max_shadow_slots;
			bufferDesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
			v.cascadeBuffer = gpu::create_buffer(m_device, bufferDesc, "Voxels");
			wgpu::BindGroupEntry groupEntry{};
			groupEntry.binding = 3;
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
		// Where each motion key (or unkeyed mesh) was drawn, for next frame's motion vectors.
		std::size_t keyedCount{};
		for (const auto& draw : m_draws)
			if (draw.motionKey != 0) ++keyedCount;
		if (keyedCount > 0)
		{
			std::size_t capacity{ 64 };
			while (capacity < keyedCount * 2) capacity *= 2;
			if (m_previous.size() < capacity || m_previous.size() > capacity * 4)
			{
				m_previous.assign(capacity, PreviousEntry{});
				m_previousStamp = 0;
			}
		}
		++m_previousStamp;
		const auto mask{ m_previous.empty() ? 0u : m_previous.size() - 1 };
		for (const auto& draw : m_draws)
		{
			if (draw.motionKey == 0)
			{
				if (auto* mesh{ mesh_of(draw.mesh) }; mesh != nullptr)
				{
					if (mesh->previousStamp != m_previousStamp)
					{
						mesh->previousStamp = m_previousStamp;
						mesh->previousSingle = true;
						mesh->previousWorld = draw.localToWorld;
					}
					else
						mesh->previousSingle = false;
				}
				continue;
			}
			const auto key{ draw.motionKey };
			auto at{ static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> 32) & mask };
			while (m_previous[at].stamp == m_previousStamp && m_previous[at].key != key) at = (at + 1) & mask;
			auto& entry{ m_previous[at] };
			if (entry.stamp != m_previousStamp)
			{
				entry.key = key;
				entry.stamp = m_previousStamp;
				entry.single = true;
				entry.world = draw.localToWorld;
			}
		}
		m_draws.clear();
	}

	const VoxelRenderer::PreviousEntry* VoxelRenderer::previous_of(std::uint64_t key) const noexcept
	{
		if (m_previous.empty()) return nullptr;
		const auto mask{ m_previous.size() - 1 };
		auto at{ static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> 32) & mask };
		while (m_previous[at].stamp == m_previousStamp)
		{
			if (m_previous[at].key == key) return &m_previous[at];
			at = (at + 1) & mask;
		}
		return nullptr;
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
		if (m_pool == nullptr || m_textureView == nullptr || m_materialView == nullptr || m_materials == nullptr) return;
		if (v.sections == nullptr)
		{
			v.sectionCapacity = 1024;
			wgpu::BufferDescriptor desc{};
			desc.label = "VoxelSections";
			desc.size = v.sectionCapacity * sizeof(SectionGpu);
			desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
			v.sections = gpu::create_buffer(m_device, desc, "Voxels");
		}
		if (v.batches == nullptr) ensure_batches(v, 1);
		std::array<wgpu::BindGroupEntry, 9> entries{};
		entries[8].binding = 8;
		entries[8].buffer = v.batches;
		entries[8].size = v.batchCapacity * s_lists * sizeof(glm::uvec4);
		entries[0].binding = 0;
		entries[0].buffer = m_pool;
		entries[0].size = m_poolCapacity * s_quad_bytes;
		entries[1].binding = 1;
		entries[1].buffer = m_lightPool;
		entries[1].size = m_poolCapacity * s_quad_bytes;
		entries[2].binding = 2;
		entries[2].buffer = v.sections;
		entries[2].size = v.sectionCapacity * sizeof(SectionGpu);
		entries[3].binding = 3;
		entries[3].textureView = m_textureView;
		entries[4].binding = 4;
		entries[4].textureView = m_materialView;
		entries[5].binding = 5;
		entries[5].sampler = m_sampler;
		entries[6].binding = 6;
		entries[6].sampler = m_linearSampler;
		entries[7].binding = 7;
		entries[7].buffer = m_materials;
		entries[7].size = m_materials.GetSize();
		wgpu::BindGroupDescriptor desc{};
		desc.layout = m_layout;
		desc.entryCount = entries.size();
		desc.entries = entries.data();
		v.group = m_device.CreateBindGroup(&desc);
		v.cullGroup = {};
	}

	void VoxelRenderer::ensure_batches(View& v, std::uint64_t batches)
	{
		if (v.batches != nullptr && v.batchCapacity >= batches) return;
		v.batchCapacity = std::max<std::uint64_t>(v.batchCapacity, 1024);
		while (v.batchCapacity < batches) v.batchCapacity *= 2;
		wgpu::BufferDescriptor desc{};
		desc.label = "VoxelBatches";
		desc.size = v.batchCapacity * s_lists * sizeof(glm::uvec4);
		desc.usage = wgpu::BufferUsage::Storage;
		v.batches = gpu::create_buffer(m_device, desc, "Voxels");
		v.cullGroup = {};
		// The draw group reads the lists: rebuilt with the new buffer (unless this is its own first call).
		if (v.group != nullptr) rebuild_group(v);
	}

	void VoxelRenderer::collect_readbacks()
	{
		for (auto& readback : m_readbacks)
		{
			auto& state{ *readback.state };
			if (state == 1)
			{
				// Copied on an earlier frame, since submitted: ask for it.
				state = 2;
				wgpu::Buffer buffer{ readback.buffer };
				buffer.MapAsync(wgpu::MapMode::Read, 0, s_counter_bytes, wgpu::CallbackMode::AllowSpontaneous,
					[shared = readback.state](wgpu::MapAsyncStatus status, wgpu::StringView)
					{
						*shared = status == wgpu::MapAsyncStatus::Success ? 3 : 0;
					});
			}
			else if (state == 3)
			{
				std::array<std::uint32_t, 4> counts{};
				std::memcpy(counts.data(), readback.buffer.GetConstMappedRange(0, s_counter_bytes), s_counter_bytes);
				readback.buffer.Unmap();
				state = 0;
				m_stats.drawn = counts[0];
				m_stats.culled = counts[1];
				m_stats.quadsDrawn = counts[2];
				m_stats.quadsHidden = counts[3];
			}
		}
	}

	void VoxelRenderer::timed(double microseconds, std::uint32_t viewIndex)
	{
		if (viewIndex == 0) m_stats.cpuMicroseconds += microseconds;
	}

	void VoxelRenderer::prepare(wgpu::CommandEncoder& encoder, const SceneFrame& frame)
	{
		ZoneScopedN("VoxelRenderer::prepare");
		const auto start{ std::chrono::steady_clock::now() };
		auto& v{ view(frame.view) };
		v.visible.clear();
		v.casters.clear();
		v.movers.clear();
		v.panes.clear();
		v.pointLights.fill(glm::vec4{ 0.0f, 0.0f, 0.0f, -1.0f });
		v.sectionCount = 0;
		v.gpu = m_gpuCullingAvailable && m_gpuCullingWanted;
		if (frame.view == 0)
		{
			m_stats.cpuMicroseconds = 0.0;
			m_stats.gpuCulling = v.gpu;
			collect_readbacks();
			// What holds still, digested (its meshes and where they are), to tell when its kept shadows are out of date.
			// Each draw's hash is summed, so the order they come in does not matter.
			m_lastStillDigest = m_stillDigest;
			std::uint64_t digest{};
			m_still.clear();
			for (const auto& draw : m_draws)
			{
				if (draw.moving) continue;
				std::uint64_t hash{ 0xCBF29CE484222325ull };
				const auto mix{ [&hash](std::uint64_t value) { hash = (hash ^ value) * 0x100000001B3ull; } };
				mix(draw.mesh);
				for (int column{}; column < 4; ++column)
					for (int row{}; row < 3; ++row)
						mix(std::bit_cast<std::uint64_t>(draw.localToWorld[column][row]));
				hash ^= hash >> 31;
				digest += hash * 0x9E3779B97F4A7C15ull;
				const glm::dvec3 half{ glm::dvec3{ draw.boundsMax - draw.boundsMin } * 0.5 };
				const double scale{ std::max({ glm::length(glm::dvec3{ draw.localToWorld[0] }), glm::length(glm::dvec3{ draw.localToWorld[1] }),
					glm::length(glm::dvec3{ draw.localToWorld[2] }) }) };
				m_still.push_back({ hash, { glm::dvec3{ draw.localToWorld * glm::dvec4{ glm::dvec3{ draw.boundsMin } + half, 1.0 } },
					glm::length(half) * scale } });
			}
			m_stillDigest = digest;
			// Where still draws came or went: what is in one frame's sorted list and not the other's.
			m_stillChanges.clear();
			if (m_stillDigest != m_lastStillDigest)
			{
				std::sort(m_still.begin(), m_still.end(), [](const StillDraw& a, const StillDraw& b) { return a.hash < b.hash; });
				std::size_t a{}, b{};
				while (a < m_still.size() || b < m_stillBefore.size())
				{
					if (b == m_stillBefore.size() || (a < m_still.size() && m_still[a].hash < m_stillBefore[b].hash))
						m_stillChanges.push_back(m_still[a++].sphere);
					else if (a == m_still.size() || m_stillBefore[b].hash < m_still[a].hash)
						m_stillChanges.push_back(m_stillBefore[b++].sphere);
					else
					{
						++a;
						++b;
					}
				}
				std::swap(m_still, m_stillBefore);
			}
		}

		// Every draw becomes a section, nearest first (so opaque draws go front to back, and translucent ones, taken in
		// reverse, back to front). Since all transforms are affine, making them camera-relative only subtracts the camera
		// position from column 3 (no 4x4 double matrix multiply needed).
		const auto translation_only{ [](const glm::dmat4& world)
		{
			return world[0] == glm::dvec4{ 1.0, 0.0, 0.0, 0.0 } && world[1] == glm::dvec4{ 0.0, 1.0, 0.0, 0.0 }
				&& world[2] == glm::dvec4{ 0.0, 0.0, 1.0, 0.0 };
		} };
		const auto relative_to{ [](const glm::dmat4& world, const glm::dvec3& camera) -> glm::mat4
		{
			glm::mat4 out{ world };
			out[3] = glm::vec4{ glm::vec3{ glm::dvec3{ world[3] } - camera }, 1.0f };
			return out;
		} };
		{
			ZoneScopedN("VoxelRenderer::order");
			m_order.clear();
			m_order.reserve(m_draws.size());
			for (std::uint32_t index{}; index < static_cast<std::uint32_t>(m_draws.size()); ++index)
			{
				const auto& draw{ m_draws[index] };
				if (draw.mesh == invalid_voxel_mesh) continue;
				const auto slot{ static_cast<std::uint32_t>(draw.mesh) & 0xFFFFFu };
				if (slot >= m_meshes.size() || m_meshes[slot].id != draw.mesh) continue;
				const glm::dvec3 middle{ glm::dvec3{ (draw.boundsMin + draw.boundsMax) * 0.5f } };
				const auto centre{ (translation_only(draw.localToWorld) ? middle + glm::dvec3{ draw.localToWorld[3] }
					: glm::dvec3{ draw.localToWorld * glm::dvec4{ middle, 1.0 } }) - frame.camera.position };
				m_order.push_back({ static_cast<float>(glm::dot(centre, centre)), index, slot });
			}
			// O(N) 2-pass 10-bit radix sort on the top 20 bits of non-negative IEEE-754 float distance (preserves draw
			// order for ties and matches distance ordering to <0.05% precision).
			const auto count{ m_order.size() };
			if (count > 1)
			{
				m_orderScratch.resize(count);
				constexpr std::size_t radix{ 1024 };
				std::array<std::uint32_t, radix> counts{};
				for (const auto& e : m_order)
					++counts[(std::bit_cast<std::uint32_t>(e.distance) >> 11) & (radix - 1)];
				std::uint32_t sum{};
				for (auto& c : counts) { const auto v{ c }; c = sum; sum += v; }
				for (const auto& e : m_order)
					m_orderScratch[counts[(std::bit_cast<std::uint32_t>(e.distance) >> 11) & (radix - 1)]++] = e;

				counts.fill(0);
				for (const auto& e : m_orderScratch)
					++counts[(std::bit_cast<std::uint32_t>(e.distance) >> 21) & (radix - 1)];
				sum = 0;
				for (auto& c : counts) { const auto v{ c }; c = sum; sum += v; }
				for (const auto& e : m_orderScratch)
					m_order[counts[(std::bit_cast<std::uint32_t>(e.distance) >> 21) & (radix - 1)]++] = e;
			}
		}

		{
			ZoneScopedN("VoxelRenderer::sections");
			m_sections.resize(m_order.size());
			std::uint32_t culled{};
			std::uint64_t quads{};
			for (std::uint32_t section{}; section < static_cast<std::uint32_t>(m_order.size()); ++section)
			{
				const auto& entry{ m_order[section] };
				const auto& draw{ m_draws[entry.draw] };
				const auto& mesh{ m_meshes[entry.slot] };
				const glm::mat4 model{ relative_to(draw.localToWorld, frame.camera.position) };
				// Last frame's transform: this key's, if it was drawn (once) last frame, else this frame's.
				const glm::dmat4* previousWorld{ &draw.localToWorld };
				if (draw.motionKey == 0)
				{
					if (mesh.previousStamp == m_previousStamp && mesh.previousSingle)
						previousWorld = &mesh.previousWorld;
				}
				else if (const auto* found{ previous_of(draw.motionKey) }; found != nullptr && found->single)
					previousWorld = &found->world;
				glm::mat4 previousModel{ model };
				if (previousWorld == &draw.localToWorld)
					previousModel[3] = glm::vec4{ glm::vec3{ glm::dvec3{ draw.localToWorld[3] } - frame.previousCameraPosition }, 1.0f };
				else
					previousModel = relative_to(*previousWorld, frame.previousCameraPosition);
				auto& dst{ m_sections[section] };
				dst.model = model;
				dst.previousModel = previousModel;
				dst.boundsMin = { draw.boundsMin, 0.0f };
				dst.boundsMax = { draw.boundsMax, 0.0f };
				dst.quadOffset = static_cast<std::uint32_t>(mesh.offset);
				dst.opaque = mesh.opaque;
				dst.translucent = mesh.translucent;
				dst.flags = (mesh.lit ? 1u : 0u) | (draw.sway ? 0u : 2u) | (draw.moving ? 4u : 0u) | (mesh.glowFromIndirect ? 8u : 0u)
					| static_cast<std::uint32_t>(draw.textureShift) << 8;
				if (mesh.occupancy > 0 && draw.textureShift == 0)
				{
					const auto unit{ [&](int axis) { return std::abs(glm::length(glm::vec3{ model[axis] }) - 1.0f) < 1e-3f; } };
					if (unit(0) && unit(1) && unit(2)) dst.flags |= 16u;
				}
				std::memcpy(dst.faceStart, mesh.faceStart.data(), sizeof(dst.faceStart));
				{
					// The fade rectangles, camera-relative: x and z are the only ones that matter.
					const auto relativeRect{ [&](const glm::dvec4& rect, float band) -> glm::vec4
					{
						if (band <= 0.0f || rect.y <= rect.x || rect.w <= rect.z) return glm::vec4{ 0.0f };
						return { static_cast<float>(rect.x - frame.camera.position.x), static_cast<float>(rect.y - frame.camera.position.x),
							static_cast<float>(rect.z - frame.camera.position.z), static_cast<float>(rect.w - frame.camera.position.z) };
					} };
					dst.fadeOut = relativeRect(draw.fade.out, draw.fade.outBand);
					dst.fadeIn = relativeRect(draw.fade.in, draw.fade.inBand);
					// The bands ride in the bounds' unused w, zero when off.
					dst.boundsMin.w = dst.fadeOut.y > dst.fadeOut.x ? draw.fade.outBand : 0.0f;
					dst.boundsMax.w = dst.fadeIn.y > dst.fadeIn.x ? draw.fade.inBand : 0.0f;
				}
				// The GPU path culls the opaque quads; translucent ones are culled here either way (they are drawn a section at
				// a time, back to front). Moving casters are drawn into the shadows here either way too.
				// A sphere round it (camera-relative), for point lights' shadows.
				const glm::vec3 halfSize{ (draw.boundsMax - draw.boundsMin) * 0.5f };
				const float scale{ std::max({ glm::length(glm::vec3{ model[0] }), glm::length(glm::vec3{ model[1] }), glm::length(glm::vec3{ model[2] }) }) };
				const glm::vec4 sphere{ glm::vec3{ model * glm::vec4{ draw.boundsMin + halfSize, 1.0f } }, glm::length(halfSize) * scale };
				const Caster caster{ .section = section, .opaque = mesh.opaque, .model = model, .boundsMin = draw.boundsMin, .boundsMax = draw.boundsMax,
					.sphere = sphere };
				if (mesh.opaque > 0 && draw.moving)
					v.movers.push_back(caster);
				// Still casters: for the sun on the CPU path, and for point lights either way.
				if (mesh.opaque > 0 && !draw.moving)
					v.casters.push_back(caster);
				if (mesh.translucent > 0 && pane_mesh(mesh))
					v.panes.push_back({ .caster = { .section = section, .opaque = mesh.translucent, .model = model, .boundsMin = draw.boundsMin,
						.boundsMax = draw.boundsMax, .sphere = sphere }, .firstVertex = mesh.opaque * 6 });
				if (v.gpu)
				{
					if (mesh.translucent > 0 && !outside_view(frame.viewProjection * model, draw.boundsMin, draw.boundsMax))
						v.visible.push_back({ .section = section, .opaque = mesh.opaque, .translucent = mesh.translucent });
					continue;
				}
				if (outside_view(frame.viewProjection * model, draw.boundsMin, draw.boundsMax))
				{
					++culled;
					continue;
				}
				v.visible.push_back({ .section = section, .opaque = mesh.opaque, .translucent = mesh.translucent });
				quads += mesh.opaque + mesh.translucent;
			}
			v.sectionCount = static_cast<std::uint32_t>(m_sections.size());
			// The statistics are the main view's (the GPU's counts come back later).
			if (frame.view == 0)
			{
				m_stats.meshes = m_meshCount;
				m_stats.submitted = static_cast<std::uint32_t>(m_draws.size());
				m_stats.poolQuads = m_poolUsed;
				m_stats.poolCapacity = m_poolCapacity;
				if (!v.gpu)
				{
					m_stats.drawn = static_cast<std::uint32_t>(v.visible.size());
					m_stats.culled = culled;
					m_stats.quadsDrawn = quads;
				}
			}
		}
		if (m_sections.empty())
		{
			timed(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count(), frame.view);
			return;
		}
		if (m_sections.size() > v.sectionCapacity)
		{
			while (v.sectionCapacity < m_sections.size()) v.sectionCapacity *= 2;
			wgpu::BufferDescriptor desc{};
			desc.label = "VoxelSections";
			desc.size = v.sectionCapacity * sizeof(SectionGpu);
			desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
			v.sections = gpu::create_buffer(m_device, desc, "Voxels");
			rebuild_group(v);
		}
		if (v.sections == nullptr) return;
		m_queue.WriteBuffer(v.sections, 0, m_sections.data(), m_sections.size() * sizeof(SectionGpu));

		if (v.gpu)
		{
			std::uint64_t batches{};
			// A section's quads come in up to four runs (the face groups that are seen), each ending in a partial batch.
			for (const auto& section : m_sections)
				if (section.opaque > 0) batches += (section.opaque + s_batch_quads - 1) / s_batch_quads + 3;
			ensure_batches(v, std::max<std::uint64_t>(batches, 1));
			if (v.cullParams == nullptr)
			{
				wgpu::BufferDescriptor desc{};
				desc.label = "VoxelCullParams";
				desc.size = sizeof(CullGpu);
				desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
				v.cullParams = gpu::create_buffer(m_device, desc, "Voxels");
				desc.label = "VoxelDraws";
				desc.size = sizeof(DrawArgsGpu) * s_lists;
				desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::Indirect | wgpu::BufferUsage::CopyDst;
				v.draws = gpu::create_buffer(m_device, desc, "Voxels");
				v.cullGroup = {};
			}
			if (v.cullGroup == nullptr)
			{
				std::array<wgpu::BindGroupEntry, 5> entries{};
				const std::array<std::pair<const wgpu::Buffer*, std::uint64_t>, 5> buffers{ {
					{ &v.sections, v.sectionCapacity * sizeof(SectionGpu) }, { &v.cullParams, sizeof(CullGpu) },
					{ &v.draws, sizeof(DrawArgsGpu) * s_lists }, { &v.batches, v.batchCapacity * s_lists * sizeof(glm::uvec4) },
					{ &m_counters, s_counter_bytes } } };
				for (std::uint32_t index{}; index < entries.size(); ++index)
				{
					entries[index].binding = index;
					entries[index].buffer = *buffers[index].first;
					entries[index].size = buffers[index].second;
				}
				wgpu::BindGroupDescriptor desc{};
				desc.layout = m_cullLayout;
				desc.entryCount = entries.size();
				desc.entries = entries.data();
				v.cullGroup = m_device.CreateBindGroup(&desc);
			}
			// Each list's draw starts empty, its first vertex at its list (the vertex shader reads batch vertex / 384).
			std::array<DrawArgsGpu, s_lists> draws{};
			for (std::uint32_t list{}; list < s_lists; ++list)
				draws[list] = { .vertexCount = 0, .instanceCount = 1,
					.firstVertex = static_cast<std::uint32_t>(list * v.batchCapacity * s_batch_quads * 6), .firstInstance = 0 };
			m_queue.WriteBuffer(v.draws, 0, draws.data(), sizeof(draws));
			const CullGpu params{ .count = v.sectionCount, .stride = static_cast<std::uint32_t>(v.batchCapacity),
				.reliefReach = m_reliefReach, .occlusion = m_occlusionCulling ? 1u : 0u };
			m_queue.WriteBuffer(v.cullParams, 0, &params, sizeof(params));
			if (frame.view == 0) encoder.ClearBuffer(m_counters);
			wgpu::ComputePassDescriptor passDesc{};
			passDesc.label = "VoxelCull";
			passDesc.timestampWrites = frame.timing("GPU ms: 3D voxel cull");
			auto pass{ encoder.BeginComputePass(&passDesc) };
			pass.SetPipeline(m_cullPipeline);
			pass.SetBindGroup(0, frame.shadowFrameGroup);
			pass.SetBindGroup(1, v.cullGroup);
			pass.DispatchWorkgroups((v.sectionCount + 63) / 64);
			pass.End();
		}
		timed(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count(), frame.view);
	}

	bool VoxelRenderer::has_depth(const SceneFrame& frame) const
	{
		const auto found{ m_views.find(frame.view) };
		return found != m_views.end() && found->second.gpu && found->second.sectionCount > 0 && found->second.group != nullptr
			&& found->second.cullGroup != nullptr;
	}

	void VoxelRenderer::draw_depth(wgpu::RenderPassEncoder& pass, const SceneFrame& frame)
	{
		if (!has_depth(frame)) return;
		const auto start{ std::chrono::steady_clock::now() };
		auto& v{ view(frame.view) };
		// All but the coarse distance and far cutouts, what may cut pixels away with as little shader as decides that. Front to
		// back (the sections' order).
		pass.SetBindGroup(0, frame.frameGroup);
		pass.SetBindGroup(1, v.group);
		pass.SetPipeline(m_hasRelief ? m_reliefDepthBatchedPipeline : m_depthBatchedPipeline);
		pass.DrawIndirect(v.draws, 0);
		pass.SetPipeline(m_depthBatchedPipeline);
		pass.DrawIndirect(v.draws, s_plain_list * sizeof(DrawArgsGpu));
		pass.SetPipeline(m_cutoutDepthBatchedPipeline);
		pass.DrawIndirect(v.draws, sizeof(DrawArgsGpu));
		timed(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count(), frame.view);
	}

	bool VoxelRenderer::prepare_farthest(View& v, const wgpu::TextureView& depth)
	{
		if (v.occlusionGroup != nullptr && v.depth.Get() == depth.Get()) return true;
		// (Kept, so the comparison cannot take a new view at the same address for the old one.)
		v.depth = depth;
		if (v.farthest == nullptr)
		{
			wgpu::TextureDescriptor desc{};
			desc.label = "VoxelFarthestDepth";
			desc.size = { s_farthest_width, s_farthest_height, 1 };
			desc.format = wgpu::TextureFormat::R32Float;
			desc.mipLevelCount = s_farthest_levels;
			desc.usage = wgpu::TextureUsage::StorageBinding | wgpu::TextureUsage::TextureBinding;
			v.farthest = gpu::create_texture(m_device, desc, "Voxels");
			if (v.farthest == nullptr) return false;
		}
		const auto create_group{ [this](const wgpu::BindGroupLayout& layout, std::span<const wgpu::BindGroupEntry> entries)
		{
			wgpu::BindGroupDescriptor desc{};
			desc.label = "VoxelOcclusion";
			desc.layout = layout;
			desc.entryCount = entries.size();
			desc.entries = entries.data();
			return m_device.CreateBindGroup(&desc);
		} };
		v.farthestGroups.clear();
		wgpu::TextureView above{};
		for (std::uint32_t level{}; level < s_farthest_levels; ++level)
		{
			wgpu::TextureViewDescriptor viewDesc{};
			viewDesc.baseMipLevel = level;
			viewDesc.mipLevelCount = 1;
			const auto written{ v.farthest.CreateView(&viewDesc) };
			std::array<wgpu::BindGroupEntry, 2> entries{};
			entries[0].binding = level == 0 ? 0 : 2;
			entries[0].textureView = level == 0 ? depth : above;
			entries[1].binding = 1;
			entries[1].textureView = written;
			v.farthestGroups.push_back(create_group(level == 0 ? m_farthestBaseLayout : m_farthestHalfLayout, entries));
			above = written;
		}
		wgpu::BindGroupEntry entry{};
		entry.binding = 0;
		entry.textureView = v.farthest.CreateView();
		v.occlusionGroup = create_group(m_occlusionLayout, std::span{ &entry, 1 });
		return v.occlusionGroup != nullptr;
	}

	void VoxelRenderer::after_depth(wgpu::CommandEncoder& encoder, const SceneFrame& frame, const wgpu::TextureView& depth)
	{
		if (!has_depth(frame)) return;
		const auto start{ std::chrono::steady_clock::now() };
		auto& v{ view(frame.view) };
		if (!prepare_farthest(v, depth)) return;
		wgpu::ComputePassDescriptor passDesc{};
		passDesc.label = "VoxelOcclusion";
		passDesc.timestampWrites = frame.timing("GPU ms: 3D voxel occlusion");
		auto pass{ encoder.BeginComputePass(&passDesc) };
		if (m_occlusionCulling)
			for (std::uint32_t level{}; level < s_farthest_levels; ++level)
			{
				if (level < 2) pass.SetPipeline(level == 0 ? m_farthestBasePipeline : m_farthestHalfPipeline);
				pass.SetBindGroup(0, v.farthestGroups[level]);
				pass.DispatchWorkgroups((std::max(s_farthest_width >> level, 1u) + 7) / 8, (std::max(s_farthest_height >> level, 1u) + 7) / 8);
			}
		pass.SetPipeline(m_cullVisiblePipeline);
		pass.SetBindGroup(0, frame.shadowFrameGroup);
		pass.SetBindGroup(1, v.cullGroup);
		pass.SetBindGroup(2, v.occlusionGroup);
		pass.DispatchWorkgroups((v.sectionCount + 63) / 64);
		pass.End();
		// The main view's counts, read back once the frame is submitted.
		if (frame.view == 0)
			for (auto& readback : m_readbacks)
				if (*readback.state == 0)
				{
					encoder.CopyBufferToBuffer(m_counters, 0, readback.buffer, 0, s_counter_bytes);
					*readback.state = 1;
					break;
				}
		timed(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count(), frame.view);
	}

	void VoxelRenderer::draw_shadow(wgpu::RenderPassEncoder& pass, const SceneFrame& frame, const ShadowCascade& cascade)
	{
		const auto start{ std::chrono::steady_clock::now() };
		auto& v{ view(frame.view) };
		if (v.sectionCount == 0 || v.group == nullptr) return;
		const auto offset{ static_cast<std::uint32_t>(cascade.slot * s_cascade_stride) };
		m_queue.WriteBuffer(v.cascadeBuffer, offset, &cascade.viewProjection, sizeof(glm::mat4));
		pass.SetPipeline(m_shadowPipeline);
		pass.SetBindGroup(0, frame.shadowFrameGroup);
		pass.SetBindGroup(1, v.group);
		pass.SetBindGroup(2, v.cascadeGroup, 1, &offset);
		const bool point{ cascade.source == ShadowSource::Point };
		const auto near_light{ [&](const Caster& caster)
		{
			const glm::vec3 offset{ glm::vec3{ caster.sphere } - glm::vec3{ cascade.light } };
			const float reach{ caster.sphere.w + cascade.light.w };
			return glm::dot(offset, offset) < reach * reach;
		} };
		const auto draw_caster{ [&](const Caster& caster)
		{
			// Inside the map's frustum (the sun's box on every side, its depth running from the sun to past the view; a point
			// light's face, which has no far plane here: its reach was tested first).
			if (outside_view(cascade.viewProjection * caster.model, caster.boundsMin, caster.boundsMax)) return;
			pass.Draw(caster.opaque * 6, 1, 0, caster.section);
		} };
		const auto draw_casters{ [&](const std::vector<Caster>& casters)
		{
			for (const auto& caster : casters)
				if (!point || near_light(caster)) draw_caster(caster);
		} };
		if (point && cascade.casters != ShadowCasters::Moving && cascade.index < v.pointCasters.size())
		{
			// The light's still casters, found once a frame (the first of its faces drawn).
			auto& list{ v.pointCasters[cascade.index] };
			if (v.pointLights[cascade.index] != cascade.light)
			{
				v.pointLights[cascade.index] = cascade.light;
				list.clear();
				for (std::uint32_t index{}; index < static_cast<std::uint32_t>(v.casters.size()); ++index)
					if (near_light(v.casters[index])) list.push_back(index);
			}
			pass.SetPipeline(m_shadowPipeline);
			for (const auto index : list) draw_caster(v.casters[index]);
		}
		else if (cascade.casters != ShadowCasters::Moving)
		{
			if (v.gpu)
			{
				pass.SetPipeline(m_shadowSolidBatchedPipeline);
				pass.DrawIndirect(v.draws, (2 + cascade.index) * sizeof(DrawArgsGpu));
				if (cascade.index < 2)
				{
					pass.SetPipeline(m_shadowBatchedPipeline);
					pass.DrawIndirect(v.draws, (5 + cascade.index) * sizeof(DrawArgsGpu));
				}
			}
			else
				draw_casters(v.casters);
		}
		if (cascade.casters != ShadowCasters::Still && !v.movers.empty())
		{
			pass.SetPipeline(m_shadowPipeline);
			draw_casters(v.movers);
		}
		timed(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count(), frame.view);
	}

	void VoxelRenderer::draw_opaque(wgpu::RenderPassEncoder& pass, const SceneFrame& frame)
	{
		const auto start{ std::chrono::steady_clock::now() };
		auto& v{ view(frame.view) };
		if (v.sectionCount == 0 || v.group == nullptr) return;
		pass.SetBindGroup(0, frame.frameGroup);
		pass.SetBindGroup(1, v.group);
		// Front to back (the sections' order), so early depth rejects hidden faces; solid terrain first (no discard,
		// full hardware early-Z), then alpha-tested cutouts.
		if (v.gpu)
		{
			// After the depth pre-pass (draw_depth), without what it hides: each pixel is shaded once, and the coarse distance
			// and far cutouts (not in it) only where they show.
			pass.SetPipeline(m_opaqueReliefBatchedPipeline);
			pass.DrawIndirect(v.draws, s_solid_shading_list * sizeof(DrawArgsGpu));
			pass.SetPipeline(m_scaledBatchedPipeline);
			pass.DrawIndirect(v.draws, s_scaled_list * sizeof(DrawArgsGpu));
			pass.SetPipeline(m_cutoutBatchedPipeline);
			pass.DrawIndirect(v.draws, s_cutout_shading_list * sizeof(DrawArgsGpu));
			pass.SetPipeline(m_farCutoutBatchedPipeline);
			pass.DrawIndirect(v.draws, s_far_cutout_list * sizeof(DrawArgsGpu));
		}
		else
		{
			pass.SetPipeline(m_cutoutPipeline);
			for (const auto& visible : v.visible)
				if (visible.opaque > 0)
					pass.Draw(visible.opaque * 6, 1, 0, visible.section);
		}
		timed(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count(), frame.view);
	}

	void VoxelRenderer::draw_translucent(wgpu::RenderPassEncoder& pass, const SceneFrame& frame)
	{
		const auto start{ std::chrono::steady_clock::now() };
		auto& v{ view(frame.view) };
		if (v.sectionCount == 0 || v.group == nullptr) return;
		pass.SetPipeline(m_translucentPipeline);
		pass.SetBindGroup(0, frame.frameGroup);
		pass.SetBindGroup(1, v.group);
		pass.SetBindGroup(2, frame.sceneInputsGroup);
		// Back to front.
		for (auto it{ v.visible.rbegin() }; it != v.visible.rend(); ++it)
			if (it->translucent > 0)
				pass.Draw(it->translucent * 6, 1, it->opaque * 6, it->section);
		timed(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count(), frame.view);
	}
}
