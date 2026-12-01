#pragma once

#include "glm/glm.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace ax
{
	// Meshes are drawn top down with the world's 2D view: x right and y down in world pixels as sprites and shapes are,
	// and z the height towards the viewer (in world pixels, see MeshShading::heightScale for how it orders by depth).

	// RGBA8 with red in the low byte, as MeshVertex stores colours.
	constexpr std::uint32_t pack_mesh_colour(const glm::vec4& colour) noexcept
	{
		const auto channel{ [](float value)
		{
			const float clamped{ value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value };
			return static_cast<std::uint32_t>(clamped * 255.0f + 0.5f);
		} };
		return channel(colour.r) | channel(colour.g) << 8 | channel(colour.b) << 16 | channel(colour.a) << 24;
	}

	struct MeshVertex
	{
		glm::vec3 position{ 0.0f };
		// The front's normal. Where a triangle's normal, once transformed, points away from the viewer its back is seen:
		// the back colour, lit along the reversed normal. Nothing is culled.
		glm::vec3 normal{ 0.0f, 0.0f, 1.0f };
		std::uint32_t frontColour{ 0xFFFFFFFFu };
		std::uint32_t backColour{ 0xFFFFFFFFu };
		// The part (bits 0-15) whose transform moves the vertex (MeshDraw::parts), its corner of its triangle (bits 16-17)
		// and which of the triangle's edges are outlined (bits 18-20: edge k runs from corner k to corner k + 1). Corners
		// are only meaningful when no vertex is shared between triangles, as MeshData::add_polygon builds them.
		std::uint32_t packed{ 0 };

		static constexpr std::uint32_t part_mask{ 0xFFFFu };
		static constexpr std::uint32_t corner_shift{ 16 };
		static constexpr std::uint32_t edge_shift{ 18 };
		static constexpr std::uint32_t max_parts{ 0x10000u };

		static constexpr std::uint32_t pack(std::uint32_t part, std::uint32_t corner, std::uint32_t edges) noexcept
		{
			return (part & part_mask) | (corner & 3u) << corner_shift | (edges & 7u) << edge_shift;
		}
	};

	// Triangles to put on the GPU with MeshRenderer::create_mesh.
	struct MeshData
	{
		std::vector<MeshVertex> vertices;
		std::vector<std::uint32_t> indices;

		// Adds a flat convex polygon as a fan of triangles from its first point, each with vertices of its own, so its
		// outline (if wanted) follows the polygon's edges and not the triangles'. Its front faces along
		// (points[1] - points[0]) x (points[2] - points[0]) (Newell's method over every point): with z towards the viewer
		// and y down, points running clockwise on the screen face the viewer. Fewer than three points add nothing.
		void add_polygon(std::span<const glm::vec3> points, std::uint32_t part, std::uint32_t frontColour,
			std::uint32_t backColour, bool outlined = true);

		bool empty() const noexcept { return indices.empty(); }
	};

	// A rotation by `radians` about the line through a and b (the right-handed way round a -> b), as a hinge turns.
	glm::mat4 mesh_hinge(const glm::vec3& a, const glm::vec3& b, float radians);

	// A mesh's vertices and indices on the GPU (MeshRenderer::create_mesh).
	class Mesh;

	struct MeshDraw
	{
		std::shared_ptr<const Mesh> mesh;
		// Mesh to world.
		glm::mat4 transform{ 1.0f };
		// Each part's own transform, applied before `transform`. Empty: every part is untransformed. A vertex whose part
		// is past the end takes the last one. Read during MeshRenderer::draw, not kept.
		std::span<const glm::mat4> parts{};
		// Orders the mesh against sprites and shapes as their z does; each point's height adds to it, scaled by
		// MeshShading::heightScale.
		float z{ 0.0f };
		// Multiplies both colours.
		glm::vec4 tint{ 1.0f };
		// Outlined edges are blended towards rgb by a, over outlineWidth screen pixels inside the edge.
		glm::vec4 outline{ 0.0f, 0.0f, 0.0f, 0.35f };
		float outlineWidth{ 1.0f };
		// The roughness the surface pass writes (MeshRenderer::draw_surfaces).
		float roughness{ 0.8f };
	};
}
