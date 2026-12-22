#pragma once

// Ground seen from afar as a smooth surface (docs/3d.md): square tiles of heights with a colour for what is seen from above
// and one for what is seen from the side, drawn in one instanced call with normals and colours blended between vertices.
// For terrain whose own voxels are too small to see, where coarser voxels would show as cubes. Presentation only.

#include "axeng/core/render3d/scene_renderer.h"
#include "axeng/debug/gpu_memory.h"

#include <glm/glm.hpp>
#include <webgpu/webgpu_cpp.h>

#include <cstdint>
#include <map>
#include <vector>

namespace ax
{
	// 0 is none.
	using HeightfieldId = std::uint32_t;

	class HeightfieldRenderer final : public SceneLayer
	{
	public:
		// Cells and vertices along a tile's side. Neighbouring tiles share the vertices along their edge.
		static constexpr int cells{ 64 }, side{ cells + 1 };

		struct Vertex
		{
			float height{};	// above the tile's origin, in blocks (0 to under 512)
			glm::vec3 normal{ 0.0f, 1.0f, 0.0f };	// pointing up
			glm::vec3 top{ 0.5f }, side{ 0.5f };	// linear colours, of what faces up and of what faces sideways
		};
		struct Tile
		{
			// side * side of them, row by row along x.
			std::vector<glm::uvec2> vertices{};
			float low{}, high{};	// the least and greatest height
		};
		static glm::uvec2 pack(const Vertex&) noexcept;

		// As VoxelRenderer::DrawFade: a tile dithers away towards the edge of `out`, and in towards the edge of `in`.
		struct Fade
		{
			glm::dvec4 out{ 0.0 }, in{ 0.0 };
			float outBand{}, inBand{};
		};

		bool init(SceneRenderer&);
		void shutdown();
		// Returns 0 (none) for a tile without all its vertices, or before init.
		HeightfieldId upload(const Tile&);
		void release(HeightfieldId);
		// Draws a tile this frame: `origin` is its corner of least x and z, at height 0; `spacing` the blocks between vertices.
		void draw(HeightfieldId, const glm::dvec3& origin, float spacing, const Fade&);
		void draw(HeightfieldId id, const glm::dvec3& origin, float spacing) { draw(id, origin, spacing, Fade{}); }

		void prepare(wgpu::CommandEncoder&, const SceneFrame&) override;
		void draw_opaque(wgpu::RenderPassEncoder&, const SceneFrame&) override;
		void end_frame() override;
		void forget_view(std::uint32_t view) override;

	private:
		struct Draw
		{
			std::uint32_t slot;
			glm::dvec3 origin;
			float spacing;
			Fade fade;
		};
		struct Bounds
		{
			bool used{};
			float low{}, high{};
		};
		struct View
		{
			gpu::TrackedBuffer tiles{};
			std::uint64_t capacity{};
			std::uint32_t count{};
			wgpu::BindGroup group{};
		};
		bool grow(std::uint32_t slots);

		wgpu::Device m_device{};
		wgpu::Queue m_queue{};
		wgpu::BindGroupLayout m_layout{};
		wgpu::RenderPipeline m_pipeline{};
		gpu::TrackedBuffer m_indices{}, m_vertices{};
		std::uint32_t m_capacity{};	// tiles there is room for
		std::vector<Bounds> m_slots{};
		std::vector<std::uint32_t> m_free{};
		std::vector<Draw> m_draws{};
		std::map<std::uint32_t, View> m_views{};
	};
}
