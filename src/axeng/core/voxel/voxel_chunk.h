#pragma once

// A cube of voxels (32 on a side) holding 16-bit block ids, palette compressed: each voxel stores an index into the
// chunk's palette with as few bits as the palette needs (0, 1, 2, 4, 8 or 16). Id 0 is empty (air).
//
// Everything here is integer and deterministic, so simulations can own chunks directly: the same calls in the same
// order give the same bits, and content_hash() (kept up to date on every change, independent of the palette layout)
// lets lockstep peers compare chunks cheaply. See docs/voxels.md.

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace ax::voxel
{
	using BlockId = std::uint16_t;
	constexpr BlockId empty_block{ 0 };
	constexpr int chunk_bits{ 5 };
	constexpr int chunk_size{ 1 << chunk_bits };
	constexpr int chunk_volume{ chunk_size * chunk_size * chunk_size };

	// A voxel's index in a chunk: x fastest, then z, then y.
	constexpr int voxel_index(int x, int y, int z) noexcept { return (y * chunk_size + z) * chunk_size + x; }

	struct ChunkCoord
	{
		std::int32_t x{}, y{}, z{};
		constexpr auto operator<=>(const ChunkCoord&) const noexcept = default;
	};

	class VoxelChunk
	{
	public:
		VoxelChunk();
		explicit VoxelChunk(BlockId fill);

		BlockId get(int x, int y, int z) const noexcept { return get_index(voxel_index(x, y, z)); }
		BlockId get_index(int index) const noexcept;
		// Returns the previous block.
		BlockId set(int x, int y, int z, BlockId block) { return set_index(voxel_index(x, y, z), block); }
		BlockId set_index(int index, BlockId block);
		void fill(BlockId block);

		// True when every voxel holds the same block (a one-entry palette after compact()).
		bool uniform() const noexcept { return m_bits == 0; }
		bool empty() const noexcept { return m_bits == 0 && m_palette[0] == empty_block; }
		// The blocks the chunk may hold: every block it holds is here (entries no voxel uses remain until compact()).
		std::span<const BlockId> palette() const noexcept { return m_palette; }
		// The number of voxels that are not empty.
		std::int32_t solid_count() const noexcept { return m_solidCount; }

		// A hash of the contents (which block is where), the same however the palette is laid out. Updated per change.
		std::uint64_t content_hash() const noexcept { return m_hash; }

		// Drops palette entries no voxel uses and shrinks the index width. Deterministic: entries keep their order.
		void compact();

		// Every voxel's block, in voxel_index order.
		void copy_to(std::span<BlockId, chunk_volume> out) const;
		void copy_from(std::span<const BlockId, chunk_volume> blocks);

		// A compact, deterministic serialisation (palette then packed indices), and its inverse. read() returns false
		// for malformed data and leaves the chunk empty.
		void write(std::vector<std::uint8_t>& out) const;
		bool read(std::span<const std::uint8_t> data, std::size_t& offset);

		bool operator==(const VoxelChunk& other) const;

		// One voxel's contribution to content_hash().
		static std::uint64_t voxel_hash(int index, BlockId block) noexcept;

	private:
		std::uint32_t palette_slot(BlockId block);
		void repack(int bits);
		std::uint32_t raw_index(int index) const noexcept;
		void set_raw_index(int index, std::uint32_t slot) noexcept;

		std::vector<BlockId> m_palette{};
		std::vector<std::uint64_t> m_words{};
		int m_bits{};
		std::int32_t m_solidCount{};
		std::uint64_t m_hash{};
	};
}
