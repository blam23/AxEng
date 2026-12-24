#pragma once

// Builds a chunk's visible faces as greedily merged quads with per-corner ambient occlusion baked in. Each quad packs
// into 8 bytes (VoxelQuad), which the voxel renderer reads from a storage buffer (vertex pulling), so a chunk's mesh
// is small and quick to upload. See docs/voxels.md.

#include "axeng/core/voxel/voxel_chunk.h"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace ax::voxel
{
	// Faces: +X, -X, +Y, -Y, +Z, -Z.
	enum class Face : std::uint8_t { PosX, NegX, PosY, NegY, PosZ, NegZ, CrossA, CrossB };
	constexpr int face_count{ 6 };

	// What a block's geometry is: a cube, or two crossed vertical planes through the voxel's diagonals (thin crossed sprites).
	// A cross is drawn whatever its neighbours are (never culled against them, never merged) and hides nothing.
	enum class VoxelShape : std::uint8_t { Cube, Cross };
	// How a block's vertices move in the wind (see SceneEnvironment::wind): not at all, the top of the block moving
	// while its base stays anchored, or every vertex moving a little.
	enum class VoxelSway : std::uint8_t { None, Tip, Canopy };

	// How a block looks to the mesher, indexed by block id.
	struct BlockAppearance
	{
		// Texture array layer for each face (Face order).
		std::array<std::uint16_t, face_count> layers{};
		// Drawn at all (empty and invisible blocks are not).
		bool visible{ false };
		// Hides the faces of neighbours against it and casts ambient occlusion.
		bool opaque{ false };
		// Not opaque but drawn (glass, water, leaves): faces go to the translucent list, and faces between two blocks of
		// the same non-zero group are dropped (no faces inside a body of water).
		std::uint16_t translucentGroup{ 0 };
		// Not opaque, but drawn with the opaque faces (depth written, back faces culled) with its texture's clear texels cut
		// away (leaves, grates): no blending, so it sorts correctly however it is seen.
		bool cutout{ false };
		VoxelShape shape{ VoxelShape::Cube };
		VoxelSway sway{ VoxelSway::None };
		// A partly filled cube (a shallow liquid): 0 is a whole cube; 1..15 puts its top at topHeight / 16 of the voxel. The
		// top is whole again when the voxel above is of the same non-zero translucent group (liquid falling into liquid).
		std::uint8_t topHeight{ 0 };
		// A liquid: its top is smoothed. Each top corner sits at the average top of the voxels of its translucent group
		// round that corner (at the same height; whole if any of them has the same liquid above), so neighbouring liquid
		// voxels share their edges and the surface slopes evenly between levels. No faces between voxels of one liquid.
		bool liquid{ false };
	};

	// Bits (little end first), in two 32-bit words:
	//   lo: x 6, y 6, z 6 (the quad's minimum voxel), width - 1: 5, height - 1: 5, face 3, lowered 1
	//   hi: ambient occlusion 8 (2 bits a corner, 0 darkest .. 3 open; corners (0,0) (1,0) (1,1) (0,1) in the face's
	//       (u, v) axes), texture layer 16, sway 2 (VoxelSway), flipped 1 (a cross plane's back side), cutout 1, spare 4.
	// A lowered quad (a liquid's face with corners below the voxel's top) is always one voxel and never sways, so its
	// width, height, sway and spare bits hold instead its corner insets: 4 bits a corner (fifteenths of the voxel that
	// corner is lowered, so 15 brings it right down; in the ambient occlusion's corner order), 16 bits in all: the low 10
	// in lo's width and height bits, the next 4 in hi's spare bits, the top 2 in hi's sway bits.
	// A face of axis d spans u = (d + 1) % 3 and v = (d + 2) % 3. Faces 6 and 7 (CrossA, CrossB) are a voxel's two
	// diagonal planes, one voxel wide and high: A from (0, 0) to (1, 1) in x and z, B from (1, 0) to (0, 1).
	struct VoxelQuad
	{
		std::uint32_t lo{}, hi{};

		static VoxelQuad pack(int x, int y, int z, int width, int height, Face face, std::uint8_t ambient, std::uint16_t layer,
			VoxelSway sway = VoxelSway::None, bool flipped = false, bool cutout = false) noexcept
		{
			return {
				static_cast<std::uint32_t>(x) | static_cast<std::uint32_t>(y) << 6 | static_cast<std::uint32_t>(z) << 12
					| static_cast<std::uint32_t>(width - 1) << 18 | static_cast<std::uint32_t>(height - 1) << 23
					| static_cast<std::uint32_t>(face) << 28,
				static_cast<std::uint32_t>(ambient) | static_cast<std::uint32_t>(layer) << 8
					| static_cast<std::uint32_t>(sway) << 24 | (flipped ? 1u << 26 : 0u) | (cutout ? 1u << 27 : 0u),
			};
		}
		// A one-voxel face with its corners lowered by `insets` (4 bits a corner, corner 0 lowest; not all zero).
		static VoxelQuad pack_lowered(int x, int y, int z, Face face, std::uint8_t ambient, std::uint16_t layer, std::uint16_t insets) noexcept
		{
			auto quad{ pack(x, y, z, 1, 1, face, ambient, layer) };
			quad.lo |= (static_cast<std::uint32_t>(insets) & 0x3FF) << 18 | 1u << 31;
			quad.hi |= (static_cast<std::uint32_t>(insets) >> 10 & 15) << 28 | (static_cast<std::uint32_t>(insets) >> 14 & 3) << 24;
			return quad;
		}
		bool lowered() const noexcept { return (lo >> 31) != 0; }
		int x() const noexcept { return static_cast<int>(lo & 63); }
		int y() const noexcept { return static_cast<int>((lo >> 6) & 63); }
		int z() const noexcept { return static_cast<int>((lo >> 12) & 63); }
		int width() const noexcept { return lowered() ? 1 : static_cast<int>((lo >> 18) & 31) + 1; }
		int height() const noexcept { return lowered() ? 1 : static_cast<int>((lo >> 23) & 31) + 1; }
		Face face() const noexcept { return static_cast<Face>((lo >> 28) & 7); }
		std::uint8_t ambient() const noexcept { return static_cast<std::uint8_t>(hi & 255); }
		std::uint16_t layer() const noexcept { return static_cast<std::uint16_t>((hi >> 8) & 0xFFFF); }
		VoxelSway sway() const noexcept { return lowered() ? VoxelSway::None : static_cast<VoxelSway>((hi >> 24) & 3); }
		bool flipped() const noexcept { return ((hi >> 26) & 1) != 0; }
		bool cutout() const noexcept { return ((hi >> 27) & 1) != 0; }
		// Sixteenths a corner (0..3, ambient occlusion order) is lowered by: 0 unless lowered().
		int inset(int corner) const noexcept
		{
			if (!lowered()) return 0;
			const auto insets{ (lo >> 18 & 0x3FF) | (hi >> 28 & 15) << 10 | (hi >> 24 & 3) << 14 };
			return static_cast<int>(insets >> (corner * 4) & 15);
		}
		bool operator==(const VoxelQuad&) const noexcept = default;
	};
	static_assert(sizeof(VoxelQuad) == 8);

	// Light at a voxel, for meshing with light: block light (red, green, blue) and sky light, 4 bits each (0..15), red
	// lowest. The application computes it (a flood fill, say); the mesher only averages it round each face corner.
	using VoxelLight = std::uint16_t;
	constexpr VoxelLight voxel_light(int red, int green, int blue, int sky) noexcept
	{
		return static_cast<VoxelLight>((red & 15) | (green & 15) << 4 | (blue & 15) << 8 | (sky & 15) << 12);
	}
	// No block light, open sky: what meshes without light are drawn with.
	constexpr VoxelLight open_sky_light{ voxel_light(0, 0, 0, 15) };

	// A quad's light at its four corners (corner order as VoxelQuad's ambient occlusion): corners 0 and 1 in lo (low half
	// first), 2 and 3 in hi.
	struct VoxelQuadLight
	{
		std::uint32_t lo{}, hi{};
		VoxelLight corner(int index) const noexcept
		{
			const auto word{ index < 2 ? lo : hi };
			return static_cast<VoxelLight>(index % 2 == 0 ? word & 0xFFFF : word >> 16);
		}
		bool operator==(const VoxelQuadLight&) const noexcept = default;
	};
	static_assert(sizeof(VoxelQuadLight) == 8);

	// The chunk's blocks with a one-voxel border from its neighbours: (chunk_size + 2)^3, x fastest, then z, then y,
	// with (0, 0, 0) at the chunk's (-1, -1, -1).
	constexpr int padded_size{ chunk_size + 2 };
	constexpr int padded_volume{ padded_size * padded_size * padded_size };
	constexpr int padded_index(int x, int y, int z) noexcept { return ((y + 1) * padded_size + (z + 1)) * padded_size + (x + 1); }
	using PaddedBlocks = std::array<BlockId, padded_volume>;
	// Light for the same voxels (padded_index).
	using PaddedLight = std::array<VoxelLight, padded_volume>;

	// Fills `out` from a chunk and its 26 neighbours, indexed (dx + 1) + (dz + 1) * 3 + (dy + 1) * 9 for offsets in
	// [-1, 1] (13 is the chunk itself). A missing neighbour (null) reads as `missing`.
	void gather_padded(std::span<const VoxelChunk* const, 27> chunks, PaddedBlocks& out, BlockId missing = empty_block);

	// Which of the padded voxels are opaque, a bit each (padded_index, lowest bit first), and in the last word where the
	// chunk is (the low 10 bits of each coordinate, x lowest), so the wear runs on from chunk to chunk. Uploaded with a mesh (VoxelRenderer::upload), it
	// gives the mesh relief of its own, however it is turned.
	using VoxelOccupancy = std::array<std::uint32_t, (padded_volume + 31) / 32 + 1>;
	static_assert(std::tuple_size_v<VoxelOccupancy> % 2 == 0);
	void pack_occupancy(const PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, ChunkCoord coord, VoxelOccupancy& out);

	struct VoxelMesh
	{
		std::vector<VoxelQuad> opaque{};
		std::vector<VoxelQuad> translucent{};
		// Each quad's light, when meshed with light (the same length as the quads); empty otherwise.
		std::vector<VoxelQuadLight> opaqueLight{};
		std::vector<VoxelQuadLight> translucentLight{};
		void clear() { opaque.clear(); translucent.clear(); opaqueLight.clear(); translucentLight.clear(); }
		bool empty() const noexcept { return opaque.empty() && translucent.empty(); }
		bool lit() const noexcept { return !opaqueLight.empty() || !translucentLight.empty(); }
	};

	// Meshes the chunk in `blocks`. Blocks beyond `appearance` are treated as invisible. With `light`, each face corner
	// gets the average light of the voxels round it in the layer the face looks into (smooth lighting), and faces only
	// merge where their light matches. Deterministic: the same input always gives the same quads in the same order.
	void mesh_chunk(const PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, VoxelMesh& out,
		const PaddedLight* light = nullptr);

	// A light-emitting voxel in chunk-local coordinates (may lie in a neighbouring chunk, within `margin` of
	// [0, chunk_size)).
	struct LightSource
	{
		std::int16_t x{}, y{}, z{};
		// Emitted light levels (0..15 per channel), on the same scale as VoxelLight.
		std::uint8_t red{}, green{}, blue{};
	};

	// Mesh-time traced block light: each face traces rays towards the nearest lights, giving accurate facing falloff
	// and voxel shadows, while keeping `ambient` of the flood-filled `PaddedLight` (of its brightness, which AxEng's
	// shaders take as the level squared) for bounced light in shadowed and away-facing areas. Sky light is untouched.
	struct TracedLight
	{
		// Light-emitting voxels within `margin` of the chunk (chunk-local coordinates).
		std::span<const LightSource> sources{};
		// Occluder grid of (chunk_size + 2 * margin)^3 bytes, x fastest, then z, then y, with (0, 0, 0) at
		// (-margin, -margin, -margin): non-zero blocks direct light.
		std::span<const std::uint8_t> occluders{};
		// Voxel border around the chunk in `occluders` (bounds the reach of traced lights).
		int margin{ 0 };
		// Share of the flood-filled block light's brightness kept as bounced light (0..1).
		float ambient{ 0.12f };
		// Maximum number of nearest lights traced per sample point (clamped to 1..16).
		int maxLights{ 8 };
	};
	// As above, with flood-filled `light` (for sky light and bounced light) and direct block light traced to `traced`.
	void mesh_chunk(const PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, VoxelMesh& out,
		const PaddedLight& light, const TracedLight& traced);
}
