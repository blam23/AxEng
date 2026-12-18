#pragma once

// Coarse levels of a voxel chunk, for drawing it from far away (distant levels of detail built from real voxels rather
// than from a heightfield). See docs/voxels.md.

#include "axeng/core/voxel/voxel_chunk.h"

#include <cstdint>
#include <span>
#include <vector>

namespace ax::voxel
{
	// A cube's index in a downsampled chunk `side` cubes a side: x fastest, then z, then y (as voxel_index).
	constexpr int coarse_index(int x, int y, int z, int side) noexcept { return (y * side + z) * side + x; }

	// A chunk summed up in cubes of `factor` voxels a side (a power of two from 2 to chunk_size): (chunk_size / factor)^3
	// blocks in coarse_index order. `counts[block]` is how much each voxel of a block weighs (0, or past the end of
	// `counts`: it does not count). Once at least `threshold` of a cube's voxels count, the cube holds the block of the
	// greatest total weight in it (the lowest id winning a tie); otherwise it is empty. Weighting lets a few voxels of
	// something small but important (a light) win their cube. Pure and deterministic.
	std::vector<BlockId> downsample(const VoxelChunk& chunk, int factor, std::span<const std::uint8_t> counts, int threshold);
}
