#pragma once

// Indirect light from a volume of voxels round the camera (owned by SceneRenderer; see docs/3d.md). The caller says
// what each block id is like (IndirectMaterial: solid with a colour, see-through with a tint, or empty) and gives the
// voxel chunks (a ChunkSource, asked for chunks as they come into the volume or are invalidated). Each frame a compute
// pass updates an eighth of the volume's open voxels: each traces a few rays through the voxels, and what a ray finds is
// the sky, or a surface lit by the sun (traced to it through the voxels) and by the light already gathered in front of
// it (so light bounces again and again over frames). Rays through see-through voxels take their tint (coloured glass).
// Each voxel keeps the average light reaching it and the direction most of it comes from; surfaces read it from the open
// voxels in front of them (so light does not leak through a wall), falling back to the plain ambient light outside the
// volume or where it has not gathered yet.
//
// With `cascades` on (the default) the light is gathered by radiance cascades instead (indirect_cascades.wgsl): every
// open voxel, every frame, with no noise, and with light given off by glowing blocks (IndirectMaterial::emission), so
// lamps and other glowing blocks light their surroundings with soft shadows from everything in the volume.

#include "axeng/core/voxel/voxel_chunk.h"
#include "axeng/debug/gpu_memory.h"

#include <glm/glm.hpp>
#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace ax
{
	enum class IndirectKind : std::uint8_t
	{
		Empty = 0,	// light passes untouched
		Solid = 1,	// light stops; surfaces scatter it in their colour
		Tint = 2,	// light passes, multiplied by the colour (glass, water, leaves)
	};

	// What a block id is like to indirect light. Colours are linear.
	struct IndirectMaterial
	{
		glm::vec3 colour{ 0.5f };
		IndirectKind kind{ IndirectKind::Empty };
		// Light the block gives off (with cascades only): a solid block's faces' radiance, or what a see-through block adds
		// to a ray crossing it (glowing plants).
		glm::vec3 emission{ 0.0f };
		// For a tinted voxel, how solid it looks in a traced reflection (near 0 clear glass, which still tints .. 1 as good
		// as solid, as leaves). Exactly 0 leaves it out of them: something thin (a plant), which would look a voxel wide.
		float cover{ 0.5f };
	};

	class IndirectLight
	{
	public:
		// The volume, in voxels (whole chunks; keep in step with indirect_size in scene_common.wgsl).
		static constexpr glm::ivec3 size{ 128, 128, 128 };
		static constexpr glm::ivec3 chunks{ size / voxel::chunk_size };
		static constexpr std::uint32_t voxel_count{ static_cast<std::uint32_t>(size.x * size.y * size.z) };
		// Chunks brought into the volume each frame, at most. (Those that come into its reach as the camera moves are empty
		// until their turn.)
		static constexpr std::uint32_t uploads_per_frame{ 6 };

		using ChunkSource = std::function<std::shared_ptr<const voxel::VoxelChunk>(voxel::ChunkCoord)>;

		bool init(const wgpu::Device&, const wgpu::Queue&, const wgpu::BindGroupLayout& shadowFrameLayout, std::string_view commonShader);
		void shutdown();

		// Off, surfaces get the plain ambient light and nothing is traced.
		bool enabled{ false };
		// Keep the volume's voxels up to date even while the light is off (for traced reflections).
		bool keepVoxels{ false };
		// Radiance cascades (on) or a few random rays from an eighth of the voxels a frame (off).
		bool cascades{ true };
		// Rays traced from each updated voxel, each frame (without cascades).
		std::uint32_t rays{ 4 };
		// Radiance cascades (keep in step with rc_cascades in indirect_cascades.wgsl): each reaches twice as far, the last to
		// 63 voxels, beyond which rays see the sky.
		static constexpr std::uint32_t cascade_count{ 6 };

		// `ready` (optional) says whether the source can give a chunk at once. One that it cannot is left empty and asked about
		// again each frame, so the answer "no" should also set about getting it: for sources that would otherwise have to
		// make it there and then.
		using ChunkReady = std::function<bool(voxel::ChunkCoord)>;
		void set_source(ChunkSource, ChunkReady ready = nullptr);
		// Indexed by block id (ids past the end are empty).
		void set_materials(std::span<const IndirectMaterial>);
		// A chunk changed: brought into the volume again.
		void invalidate(voxel::ChunkCoord);
		// Forgets every chunk and all gathered light (a new world).
		void clear();

		// For the scene renderer: before the frame, follow the camera and bring in chunks; in the frame, update the light.
		void update(const glm::dvec3& camera);
		void encode(wgpu::CommandEncoder&, const wgpu::BindGroup& shadowFrameGroup, const wgpu::PassTimestampWrites* timestamps = nullptr);
		// The volume's least corner in world voxels.
		glm::ivec3 origin() const noexcept { return m_origin; }
		bool active() const noexcept { return enabled && m_device != nullptr && m_source != nullptr; }
		// Whether the volume holds the voxels round the camera.
		bool voxels_kept() const noexcept { return (enabled || keepVoxels) && m_device != nullptr && m_source != nullptr; }
		const wgpu::Buffer& state() const noexcept { return m_state; }
		const wgpu::TextureView& voxels_view() const noexcept { return m_voxelsView; }
		std::uint64_t state_bytes() const noexcept { return std::uint64_t{ voxel_count } * 16; }

	private:
		void upload(const voxel::ChunkCoord&);
		// Empties the chunk's place in the volume.
		void blank(const voxel::ChunkCoord&);
		bool init_cascades(const wgpu::BindGroupLayout& shadowFrameLayout, std::string_view commonShader);
		void encode_cascades(wgpu::ComputePassEncoder&);

		wgpu::Device m_device{};
		wgpu::Queue m_queue{};
		gpu::TrackedBuffer m_state{}, m_params{};
		gpu::TrackedTexture m_voxels{};
		wgpu::TextureView m_voxelsView{};
		wgpu::BindGroupLayout m_layout{};
		wgpu::BindGroup m_group{};
		wgpu::ComputePipeline m_pipeline{};
		// Radiance cascades: each voxel's emission (rgb9e5), whether the sun reaches each open voxel, the cascades' light,
		// and a slot of parameters per dispatch (dynamic offsets).
		gpu::TrackedTexture m_emission{};
		wgpu::TextureView m_emissionView{};
		gpu::TrackedBuffer m_sunCache{}, m_cascadeLight{}, m_cascadeParams{}, m_probeVisibility{};
		wgpu::BindGroupLayout m_cascadeLayout{};
		wgpu::BindGroup m_cascadeGroup{};
		wgpu::ComputePipeline m_sunPipeline{}, m_visibilityPipeline{}, m_cascadePipeline{}, m_gatherPipeline{};
		ChunkSource m_source{};
		ChunkReady m_ready{};
		std::vector<IndirectMaterial> m_materials{};
		std::vector<std::uint32_t> m_materialColours{}, m_materialEmission{};
		// Which chunk each slot of the volume holds, and whether it is up to date.
		struct Slot
		{
			voxel::ChunkCoord coord{};
			bool loaded{ false };
			// Whether the volume has this chunk in the slot at all, if perhaps not as it is now.
			bool held{ false };
		};
		std::array<Slot, static_cast<std::size_t>(chunks.x * chunks.y * chunks.z)> m_slots{};
		glm::ivec3 m_origin{};
		std::uint32_t m_frame{};
		bool m_cleared{ false };
		std::vector<std::uint8_t> m_scratch{}, m_ordered{}, m_emissionScratch{}, m_emissionOrdered{};
		// Where the cascades last gathered (the volume's origin), and whether they have.
		glm::ivec3 m_cascadeOrigin{};
		bool m_cascadesValid{ false };
	};
}
