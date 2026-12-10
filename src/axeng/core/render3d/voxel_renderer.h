#pragma once

// Draws voxel meshes (ax::voxel::VoxelMesh) as a SceneRenderer layer. Meshes live in one pooled GPU buffer of packed
// quads; each frame the caller submits the meshes to draw with a local-to-world transform (double precision), so the
// same mesh can be drawn anywhere, including on moving, rotating bodies. Faces are textured from a texture array
// (one layer per block face texture) and lit by the scene's sun, sky and fog. See docs/3d.md.

#include "axeng/core/render3d/scene_renderer.h"
#include "axeng/core/voxel/voxel_mesher.h"

#include <glm/glm.hpp>

#include <cstdint>
#include <map>
#include <span>
#include <vector>

namespace ax
{
	using VoxelMeshId = std::uint32_t;
	constexpr VoxelMeshId invalid_voxel_mesh{ 0 };

	struct VoxelRendererStats
	{
		std::uint32_t meshes{}, submitted{}, drawn{}, culled{};
		std::uint64_t quadsDrawn{}, poolQuads{}, poolCapacity{};
	};

	class VoxelRenderer final : public SceneLayer
	{
	public:
		bool init(SceneRenderer&);
		void shutdown();

		// Uploads a mesh (both its opaque and translucent quads). Returns invalid_voxel_mesh for an empty mesh.
		VoxelMeshId upload(const voxel::VoxelMesh&);
		void release(VoxelMeshId);

		// Draws a mesh this frame. `localToWorld` maps the mesh's voxel coordinates (0..32 for a chunk) into the world;
		// meshes outside the view are culled using their local bounds (a chunk by default).
		void draw(VoxelMeshId, const glm::dmat4& localToWorld, const glm::vec3& boundsMin = glm::vec3{ 0.0f },
			const glm::vec3& boundsMax = glm::vec3{ static_cast<float>(voxel::chunk_size) });

		// Block textures: `layers` images of width x height RGBA8 (sRGB) pixels, packed one after another. Mipmaps are
		// built here. Layer indices are the ones BlockAppearance::layers name.
		bool set_textures(std::uint32_t width, std::uint32_t height, std::uint32_t layers, std::span<const std::uint8_t> rgba);

		const VoxelRendererStats& stats() const noexcept { return m_stats; }

		void prepare(wgpu::CommandEncoder&, const SceneFrame&) override;
		void draw_shadow(wgpu::RenderPassEncoder&, const SceneFrame&, const ShadowCascade&) override;
		void draw_opaque(wgpu::RenderPassEncoder&, const SceneFrame&) override;
		void draw_translucent(wgpu::RenderPassEncoder&, const SceneFrame&) override;
		void end_frame() override;
		void forget_view(std::uint32_t view) override;

	private:
		struct Mesh
		{
			std::uint64_t offset{};	// in quads
			std::uint32_t opaque{}, translucent{};
		};
		struct Draw
		{
			VoxelMeshId mesh;
			glm::dmat4 localToWorld;
			glm::vec3 boundsMin, boundsMax;
		};
		struct Visible
		{
			std::uint32_t section;
			std::uint32_t opaque, translucent;
			float distance;
		};
		// Every draw this frame (seen or not: things out of view still cast shadows into it).
		struct Caster
		{
			std::uint32_t section;
			std::uint32_t opaque;
			glm::mat4 model;
			glm::vec3 boundsMin, boundsMax;
		};

		// What one view (SceneFrame::view) draws with: the frame's sections as it sees them, and its cascades.
		struct View
		{
			gpu::TrackedBuffer sections{};
			std::uint64_t sectionCapacity{};
			wgpu::BindGroup group{};
			gpu::TrackedBuffer cascadeBuffer{};
			wgpu::BindGroup cascadeGroup{};
			std::vector<Visible> visible{};
			std::vector<Caster> casters{};
		};
		View& view(std::uint32_t);
		void rebuild_group(View&);

		bool allocate(std::uint64_t quads, std::uint64_t& offset);
		void free_range(std::uint64_t offset, std::uint64_t quads);
		bool grow_pool(std::uint64_t minimumQuads);
		void rebuild_groups();

		SceneRenderer* m_scene{};
		wgpu::Device m_device{};
		wgpu::Queue m_queue{};
		wgpu::BindGroupLayout m_layout{};
		wgpu::RenderPipeline m_opaquePipeline{}, m_translucentPipeline{}, m_shadowPipeline{};
		wgpu::BindGroupLayout m_cascadeLayout{};
		wgpu::Sampler m_sampler{};
		gpu::TrackedTexture m_textures{};
		wgpu::TextureView m_textureView{};

		gpu::TrackedBuffer m_pool{};
		std::uint64_t m_poolCapacity{};	// quads
		std::uint64_t m_poolUsed{};
		std::map<std::uint64_t, std::uint64_t> m_free{};	// offset -> length, in quads
		std::map<std::uint32_t, View> m_views{};

		std::map<VoxelMeshId, Mesh> m_meshes{};
		VoxelMeshId m_nextId{ 1 };
		// This frame's draws, for every view; cleared at the end of the frame.
		std::vector<Draw> m_draws{};
		VoxelRendererStats m_stats{};
	};
}
