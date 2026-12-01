#pragma once

#include "axeng/core/meshes/mesh.h"

#include <webgpu/webgpu_cpp.h>

#include <memory>
#include <span>

namespace ax
{
	struct MeshRendererConfig
	{
		wgpu::TextureFormat colourFormat{ wgpu::TextureFormat::Undefined };
		wgpu::TextureFormat depthFormat{ wgpu::TextureFormat::Depth24Plus };
		std::uint32_t sampleCount{ 4 };

		bool operator==(const MeshRendererConfig&) const = default;
	};

	struct MeshView
	{
		glm::vec2 viewport{ 0.0f };
		glm::vec2 cameraPosition{ 0.0f };
		float zoom{ 1.0f };
	};

	struct MeshShading
	{
		// Towards the light (z towards the viewer). A face turned to the viewer is drawn in its own colour; tilting it
		// towards the light brightens it and away darkens it, by Lambert's law against a face turned to the viewer.
		glm::vec3 light{ -0.45f, -0.6f, 0.66f };
		// 0 draws every face in its own colour, 1 full shading. Use 0 with LightingSettings::surfaces, which shades by
		// the normals draw_surfaces writes.
		float strength{ 1.0f };
		// How far a world pixel of height moves a point's z (MeshDraw::z): keep heights times this small against the
		// gaps between the z of things meant to stand apart.
		float heightScale{ 1.0f / 1024.0f };

		bool operator==(const MeshShading&) const = default;
	};

	struct MeshDrawStats
	{
		std::uint32_t drawCalls{ 0 };
		std::uint32_t meshes{ 0 };
		std::uint32_t triangles{ 0 };
	};

	// Draws triangle meshes, made of rigid parts that each draw can move (folding layers on hinges, say), into the
	// world pass with reverse-Z depth (higher z closer), so they interleave with sprites and shapes by z. Opaque only.
	// Window thread only.
	class MeshRenderer
	{
	public:
		// Creates the pipelines. Calling again with the same device and config is a no-op.
		static bool init(const wgpu::Device& device, const MeshRendererConfig& config);
		static void shutdown();
		static bool is_initialised();

		// Sets the view for this frame and recycles the upload buffer. Must only be called once the command buffer
		// holding the previous frame's mesh draws has been submitted.
		static void begin_frame(const MeshView& view);
		// Applies from the next begin_frame.
		static void set_shading(const MeshShading& shading);
		static const MeshShading& shading();

		// Puts the mesh on the GPU. Null when it is empty, has an index past its vertices, or the renderer is not
		// initialised.
		static std::shared_ptr<const Mesh> create_mesh(const MeshData& data);

		static void draw(wgpu::RenderPassEncoder& pass, std::span<const MeshDraw> draws);
		// Draws the meshes' normals and roughness into the surface lighting pass (LightRenderer::SurfaceDraw, and
		// Window::get_surface_draw_event_handler), so the lighting shades them as it shades sprites with surfaces.
		static void draw_surfaces(wgpu::RenderPassEncoder& pass, std::span<const MeshDraw> draws);

		// Statistics for the most recent draw() or draw_surfaces() call.
		static MeshDrawStats last_draw_stats();
	};
}
