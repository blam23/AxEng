#pragma once

// Draws voxel meshes (ax::voxel::VoxelMesh) as a SceneRenderer layer. Meshes live in one pooled GPU buffer of packed
// quads (and a parallel one of their corners' light); each frame the caller submits the meshes to draw with a
// local-to-world transform (double precision), so the same mesh can be drawn anywhere, including on moving, rotating
// bodies. Faces are textured from texture arrays (colour, and a material texture of normals, roughness and emission,
// one layer per block face texture) with per-layer materials, lit by the scene's sun, sky, voxel light, point lights
// and fog; translucent ones refract and reflect the scene behind them. Draws are culled on the GPU (indirect draws)
// where the device can, else on the CPU. See docs/3d.md.

#include "axeng/core/render3d/scene_renderer.h"
#include "axeng/core/voxel/voxel_mesher.h"

#include <glm/glm.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace ax
{
	using VoxelMeshId = std::uint32_t;
	constexpr VoxelMeshId invalid_voxel_mesh{ 0 };

	struct VoxelRendererStats
	{
		// Meshes uploaded; draws submitted this frame; drawn and culled in the main view (from the GPU, a few frames
		// late, when it culls).
		std::uint32_t meshes{}, submitted{}, drawn{}, culled{};
		std::uint64_t quadsDrawn{}, poolQuads{}, poolCapacity{};
		// Of those drawn, the opaque quads of sections found hidden behind others and left unshaded (GPU culling).
		std::uint64_t quadsHidden{};
		// The main view's CPU time preparing and encoding its draws (shadows included), in microseconds.
		double cpuMicroseconds{};
		bool gpuCulling{};
	};

	// How one texture layer's surface responds to light. The material texture (VoxelRenderer::set_textures) adds detail
	// per texel: a tangent-space normal, roughness and an emission mask.
	struct VoxelMaterial
	{
		float metalness{ 0.0f };
		// Reflectance at normal incidence of non-metals (about 0.04 for most).
		float specular{ 0.04f };
		// Scales the normal map's tilt (0 flat).
		float normalStrength{ 1.0f };
		// Radiance the emission mask adds, times the colour (glowing blocks; bloom picks it up).
		float emissive{ 0.0f };

		// Translucent faces only. Index of refraction (sets the Fresnel reflectance).
		float ior{ 1.5f };
		// How far the scene behind is displaced by the surface's normal, in blocks at the surface.
		float refraction{ 0.3f };
		// Light absorbed per block travelled through the body behind the surface (water); zero for a thin pane, which
		// is tinted by its colour instead. The texture's alpha is the pane's cover (its frame), 0 for clear.
		glm::vec3 absorption{ 0.0f };
		// Light scattered back out of the body (its own colour, as it deepens), lit by the sky and sun.
		glm::vec3 scatter{ 0.0f };
		// Foam where the body is shallow (0 none).
		float foam{ 0.0f };

		// Animated normals: the material texture's normals scrolled across the world at two scales (waves on water).
		// 0 for none, else their strength.
		float waves{ 0.0f };
		// Blocks per repeat of the larger scale.
		float waveScale{ 12.0f };

		// Relief, close by on opaque faces of unrotated unit-scale meshes while the scene's indirect light volume is on (it
		// says which blocks are empty), and of any rigidly drawn mesh uploaded with its own occupancy: each texel sinks into the face by procedural world-space wear (`reliefNoise`
		// amplitude, `reliefGrain` frequency/density from 0 broad/smooth to 1 fine/noisy) and darker texture texels
		// (`reliefTexture`), up to `relief` texels, while texels within `bevel` of an open edge are worn down towards it.
		// Setting `reliefNoise` to 0 produces a uniform, texture-driven surface with no random noise. For multi-material
		// blocks whose top (+Y) and side faces use different relief profiles, `reliefTopLayer` and `reliefSideLayer`
		// (-1 for self) reference the paired texture layer so both faces carve the same 3D volume seamlessly. 0 for flat.
		float relief{ 0.0f };
		float bevel{ 0.0f };
		float reliefNoise{ 1.0f };
		float reliefGrain{ 0.25f };
		float reliefTexture{ 1.0f };
		std::int32_t reliefTopLayer{ -1 };
		std::int32_t reliefSideLayer{ -1 };
		// How far (blocks) the relief is marched; over the next 80% further it hands off, texel by texel, to a cheap
		// approximation of its average look, which fades out by 125 blocks.
		float reliefDistance{ 20.0f };
	};

	class VoxelRenderer final : public SceneLayer
	{
	public:
		bool init(SceneRenderer&);
		void shutdown();

		// Uploads a mesh (its opaque and translucent quads, and their light if it has any; without, it is drawn in open
		// sky light). Returns invalid_voxel_mesh for an empty mesh. `glowFromIndirect`: the mesh's voxels are the ones the
		// indirect light volume gathers from (IndirectLight), so inside the volume, with radiance cascades on, the
		// cascades' light from glowing blocks stands in for the block light baked into it (crossfading smoothly with
		// distance from the camera). Further out, its baked block light lights it as before, so glowing blocks light their
		// surroundings at any distance. `occupancy` (voxel::pack_occupancy, from what was meshed; copied): the mesh has
		// relief (VoxelMaterial::relief) worn in its own space wherever it is drawn rigidly at unit scale, turned any way
		// and with or without the indirect light volume. For bodies apart from the world's voxels. About 5 KB a mesh.
		VoxelMeshId upload(const voxel::VoxelMesh&, bool glowFromIndirect = false, const voxel::VoxelOccupancy* occupancy = nullptr);
		void release(VoxelMeshId);

		// Draws a mesh this frame. `localToWorld` maps the mesh's voxel coordinates (0..32 for a chunk) into the world;
		// meshes outside the view are culled using their local bounds (a chunk by default). Motion vectors (for temporal
		// anti-aliasing) come from where the same `motionKey` was drawn last frame; with key 0, from where the same mesh
		// was, if it was drawn just once. Give moving things that share a mesh keys of their own. With `sway` false the
		// mesh's swaying vertices stay still (meshes drawn scaled, or rigid); with it true the culling bounds are padded by
		// the most the wind can move a vertex (SceneEnvironment::wind).

		// A draw can dither (a 4x4 Bayer pattern) across a band at the edge of a rectangle on the ground, {min x, max x, min z,
		// max z} in world blocks. `out`: it fades away over `outBand` blocks inside that rectangle's edge, to nothing at the
		// edge. `in`: it fades in over `inBand` blocks inside, to fully shown at the edge and beyond, nothing deeper than the
		// band. Giving a finer mesh `out` and a coarser one the same rectangle as `in` (and band) crossfades between them,
		// the two patterns complementing each other. A zero rectangle or band is off. Only scaled meshes use it.
		struct DrawFade
		{
			glm::dvec4 out{ 0.0 }, in{ 0.0 };
			float outBand{}, inBand{};
		};

		void draw(VoxelMeshId, const glm::dmat4& localToWorld, const glm::vec3& boundsMin = glm::vec3{ 0.0f },
			const glm::vec3& boundsMax = glm::vec3{ static_cast<float>(voxel::chunk_size) }, std::uint64_t motionKey = 0,
			bool sway = true);
		void draw(VoxelMeshId, const glm::dmat4& localToWorld, const glm::vec3& boundsMin, const glm::vec3& boundsMax,
			std::uint64_t motionKey, bool sway, const DrawFade& fade);
		// A mesh that moves (or is about to): drawn like draw() without sway, but its shadow is drawn every frame over the
		// kept shadow maps of what holds still (ShadowCasters), so it does not lag or leave a trail.
		void draw_moving(VoxelMeshId, const glm::dmat4& localToWorld, const glm::vec3& boundsMin = glm::vec3{ 0.0f },
			const glm::vec3& boundsMax = glm::vec3{ static_cast<float>(voxel::chunk_size) }, std::uint64_t motionKey = 0);
		// A mesh of voxels finer than the textures' (fine detail, drawn scaled down): each texture spans 2^textureShift of its
		// voxels along each axis (0..15), so with 16-texel textures and a shift of 4 every voxel is one texel. Drawn like
		// draw() without sway. Put the mesh's origin on a multiple of the span for its textures to line up with the world's.
		void draw_fine(VoxelMeshId, const glm::dmat4& localToWorld, int textureShift, const glm::vec3& boundsMin, const glm::vec3& boundsMax);

		// Block textures: `layers` images of width x height RGBA8 (sRGB) pixels, packed one after another, and optionally
		// as many material images (linear RGBA8: red and green the tangent-space normal's x and y, 128 flat; blue the
		// roughness; alpha the emission mask). Without them surfaces are flat, rough and dark. Mipmaps are built here.
		// Layer indices are the ones BlockAppearance::layers name. A normal's x runs along the image's columns, its y
		// down its rows.
		bool set_textures(std::uint32_t width, std::uint32_t height, std::uint32_t layers, std::span<const std::uint8_t> rgba,
			std::span<const std::uint8_t> material = {});
		// The colour images as set (a 2D array with mipmaps, the last a texel each: a layer's average), for other layers to
		// draw with. Replaced by set_textures.
		const wgpu::TextureView& texture_view() const noexcept { return m_textureView; }
		// One material per texture layer (layers past the end get the default).
		void set_materials(std::span<const VoxelMaterial>);

		// Cull on the GPU: a compute pass appends the visible sections' quads to each pass's list, drawn with one
		// indirect draw (core WebGPU only); translucent sections, few and drawn back to front, are still culled on the
		// CPU. Off, everything is culled on the CPU and drawn a section at a time.
		void set_gpu_culling(bool on) noexcept { m_gpuCullingWanted = on; }
		bool gpu_culling_available() const noexcept { return m_gpuCullingAvailable; }
		// With GPU culling: sections entirely behind what the depth pre-pass drew (caves, the far side of hills) are not
		// shaded either.
		void set_occlusion_culling(bool on) noexcept { m_occlusionCulling = on; }

		const VoxelRendererStats& stats() const noexcept { return m_stats; }

		void prepare(wgpu::CommandEncoder&, const SceneFrame&) override;
		void draw_shadow(wgpu::RenderPassEncoder&, const SceneFrame&, const ShadowCascade&) override;
		ShadowChanges shadow_changes(const SceneFrame&) const override;
		void draw_shadow_tint(wgpu::RenderPassEncoder&, const SceneFrame&, const ShadowCascade&) override;
		bool moving_casters_near(const SceneFrame&, const glm::vec3& centre, float radius) const override;
		bool still_changed_near(const SceneFrame&, const glm::vec3& centre, float radius) const override;
		bool still_changed_in(const SceneFrame&, const glm::mat4& viewProjection) const override;
		bool has_depth(const SceneFrame&) const override;
		void draw_depth(wgpu::RenderPassEncoder&, const SceneFrame&) override;
		void after_depth(wgpu::CommandEncoder&, const SceneFrame&, const wgpu::TextureView& depth) override;
		void draw_opaque(wgpu::RenderPassEncoder&, const SceneFrame&) override;
		void draw_translucent(wgpu::RenderPassEncoder&, const SceneFrame&) override;
		void end_frame() override;
		void forget_view(std::uint32_t view) override;

	private:
		struct Mesh
		{
			VoxelMeshId id{ invalid_voxel_mesh };
			std::uint64_t offset{};	// in quads
			std::uint32_t opaque{}, translucent{};
			bool lit{};
			bool glowFromIndirect{};
			// Its own occupancy follows its quads in the pool, taking this many quads' room (0: it has none).
			std::uint32_t occupancy{};
			// Where each group of opaque quads starts (the faces in order, then the crossed plants; [7] is the count).
			std::array<std::uint32_t, 8> faceStart{};
			// The texture layers of its translucent faces (sorted, once each).
			std::vector<std::uint16_t> translucentLayers{};
			// Last frame's transform for draws without an explicit motion key.
			std::uint32_t previousStamp{};
			bool previousSingle{ true };
			glm::dmat4 previousWorld{};
		};
		struct Ordered
		{
			float distance;
			std::uint32_t draw;
			std::uint32_t slot;
		};
		// struct Section in voxel_section.wgsl.
		struct SectionGpu
		{
			glm::mat4 model;
			glm::mat4 previousModel;
			glm::vec4 boundsMin;
			glm::vec4 boundsMax;
			std::uint32_t quadOffset;
			std::uint32_t opaque;
			std::uint32_t translucent;
			std::uint32_t flags;
			std::uint32_t faceStart[8];
			glm::vec4 fadeOut;	// camera-relative rectangles {min x, max x, min z, max z}; their bands are in boundsMin.w and boundsMax.w
			glm::vec4 fadeIn;
		};
		static_assert(sizeof(SectionGpu) == 240);
		struct Draw
		{
			VoxelMeshId mesh;
			glm::dmat4 localToWorld;
			glm::vec3 boundsMin, boundsMax;
			std::uint64_t motionKey;
			bool sway;
			DrawFade fade;
			bool moving{ false };
			std::uint8_t textureShift{ 0 };
		};
		// A section drawn on the CPU path: its index (the instance) and quad counts.
		struct Visible
		{
			std::uint32_t section;
			std::uint32_t opaque, translucent;
		};
		struct Caster
		{
			std::uint32_t section;
			std::uint32_t opaque;
			glm::mat4 model;
			glm::vec3 boundsMin, boundsMax;
			// Camera-relative centre and radius of a sphere round it.
			glm::vec4 sphere{ 0.0f };
		};
		// Read back from the GPU's culling counters, a few frames late.
		struct Readback
		{
			gpu::TrackedBuffer buffer{};
			// 0 free, 1 recorded, 2 mapping, 3 ready. Shared with the map callback, which may run on another thread, or
			// after the renderer is gone.
			std::shared_ptr<std::atomic<int>> state{ std::make_shared<std::atomic<int>>(0) };
		};

		// What one view (SceneFrame::view) draws with: the frame's sections as it sees them, and its cascades.
		struct View
		{
			gpu::TrackedBuffer sections{};
			std::uint64_t sectionCapacity{};
			std::uint32_t sectionCount{};
			wgpu::BindGroup group{};
			gpu::TrackedBuffer cascadeBuffer{};
			wgpu::BindGroup cascadeGroup{};
			// The CPU path's lists (casters: what holds still), and the moving sections' shadow casters (either path).
			std::vector<Visible> visible{};
			std::vector<Caster> casters{}, movers{};
			// Sections with panes (translucent faces without absorption: coloured glass), whose colour tints the sun's light.
			// Their `opaque` is the translucent quad count, and `section`'s first vertex is after its opaque quads.
			struct Pane
			{
				Caster caster;
				std::uint32_t firstVertex;
			};
			std::vector<Pane> panes{};
			// Each shadowed point light's still casters within its reach (indices into casters), found once a frame: for the
			// light (camera-relative centre, radius) in `pointLights`.
			std::array<std::vector<std::uint32_t>, SceneRenderer::max_shadowed_point_lights> pointCasters{};
			std::array<glm::vec4, SceneRenderer::max_shadowed_point_lights> pointLights{};
			// The GPU path: what the culling writes (each pass's draw and list of batches) and its parameters.
			bool gpu{};
			gpu::TrackedBuffer cullParams{}, draws{}, batches{};
			wgpu::BindGroup cullGroup{};
			// Batches each list has room for.
			std::uint64_t batchCapacity{};
			// The farthest depth under each part of the screen (voxel_occlusion.wgsl): the depth it is made from, a group for
			// each level written, and the one the culling reads all of them with.
			wgpu::TextureView depth{};
			gpu::TrackedTexture farthest{};
			std::vector<wgpu::BindGroup> farthestGroups{};
			wgpu::BindGroup occlusionGroup{};
		};
		bool prepare_farthest(View&, const wgpu::TextureView& depth);
		View& view(std::uint32_t);
		void rebuild_group(View&);
		void ensure_batches(View&, std::uint64_t batches);
		void collect_readbacks();
		void timed(double microseconds, std::uint32_t view);

		bool allocate(std::uint64_t quads, std::uint64_t& offset);
		void free_range(std::uint64_t offset, std::uint64_t quads);
		bool grow_pool(std::uint64_t minimumQuads);
		void rebuild_groups();

		SceneRenderer* m_scene{};
		wgpu::Device m_device{};
		wgpu::Queue m_queue{};
		wgpu::BindGroupLayout m_layout{};
		wgpu::RenderPipeline m_cutoutPipeline{}, m_translucentPipeline{}, m_shadowPipeline{};
		// The GPU-culled draws' (vertices from the batch lists).
		wgpu::RenderPipeline m_reliefDepthBatchedPipeline{}, m_depthBatchedPipeline{}, m_opaqueReliefBatchedPipeline{},
			m_cutoutDepthBatchedPipeline{}, m_farCutoutBatchedPipeline{},
			m_scaledBatchedPipeline{}, m_cutoutBatchedPipeline{}, m_shadowSolidBatchedPipeline{}, m_shadowBatchedPipeline{};
		wgpu::BindGroupLayout m_cascadeLayout{};
		wgpu::Sampler m_sampler{}, m_linearSampler{};
		gpu::TrackedTexture m_textures{}, m_materialTextures{};
		wgpu::TextureView m_textureView{}, m_materialView{};
		gpu::TrackedBuffer m_materials{};
		// Per texture layer: a pane (no absorption), whose colour tints light through it. Layers past the end are panes.
		std::vector<bool> m_paneLayers{};
		bool m_hasRelief{ false };
		// How far (blocks) any material's relief is marched: solid sections beyond it are drawn from a list of their own.
		float m_reliefReach{};
		bool pane_mesh(const Mesh&) const noexcept;
		wgpu::RenderPipeline m_tintPipeline{};

		// GPU culling.
		bool m_gpuCullingAvailable{}, m_gpuCullingWanted{ true }, m_occlusionCulling{ true };
		wgpu::BindGroupLayout m_cullLayout{}, m_occlusionLayout{}, m_farthestBaseLayout{}, m_farthestHalfLayout{};
		wgpu::ComputePipeline m_cullPipeline{}, m_cullVisiblePipeline{}, m_farthestBasePipeline{}, m_farthestHalfPipeline{};
		gpu::TrackedBuffer m_counters{};
		std::array<Readback, 3> m_readbacks{};

		gpu::TrackedBuffer m_pool{}, m_lightPool{};
		std::uint64_t m_poolCapacity{};	// quads
		std::uint64_t m_poolUsed{};
		std::map<std::uint64_t, std::uint64_t> m_free{};	// offset -> length, in quads
		std::map<std::uint32_t, View> m_views{};

		// Flat slot table indexed by (id & 0xFFFFFFFF) - 1, validated against the upper 32-bit generation.
		std::vector<Mesh> m_meshes{};
		std::vector<std::uint32_t> m_freeSlots{};
		std::uint32_t m_meshCount{};
		std::uint32_t m_nextGeneration{ 1 };
		Mesh* mesh_of(VoxelMeshId id) noexcept;
		const Mesh* mesh_of(VoxelMeshId id) const noexcept;
		// This frame's draws, for every view; cleared at the end of the frame.
		std::vector<Draw> m_draws{};
		// Reusable per-frame scratch buffers for prepare().
		std::vector<Ordered> m_order{}, m_orderScratch{};
		std::vector<SectionGpu> m_sections{};
		// Last frame's transforms by explicit motion key (draws without a key store theirs directly on Mesh).
		struct PreviousEntry
		{
			std::uint64_t key{};
			std::uint32_t stamp{};
			bool single{ true };	// drawn once (a key drawn more than once has no single transform)
			glm::dmat4 world{};
		};
		std::vector<PreviousEntry> m_previous{};
		std::uint32_t m_previousStamp{};
		const PreviousEntry* previous_of(std::uint64_t key) const noexcept;
		// A digest of the still draws (meshes and transforms), to tell when the kept shadow maps need redrawing. Each still
		// draw's hash and world-space sphere (sorted by hash when it changed); where the draws that came or went were.
		std::uint64_t m_stillDigest{}, m_lastStillDigest{};
		struct StillDraw
		{
			std::uint64_t hash;
			glm::dvec4 sphere;
		};
		std::vector<StillDraw> m_still{}, m_stillBefore{};
		std::vector<glm::dvec4> m_stillChanges{};
		VoxelRendererStats m_stats{};
	};
}
