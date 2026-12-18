#include "axeng/core/voxel/voxel_downsample.h"

#include <algorithm>
#include <array>
#include <memory>
#include <utility>

namespace ax::voxel
{
	std::vector<BlockId> downsample(const VoxelChunk& chunk, int factor, std::span<const std::uint8_t> counts, int threshold)
	{
		factor = std::clamp(factor, 1, chunk_size);
		const int side{ chunk_size / factor };
		const auto counted{ [&](BlockId id) { return id < counts.size() && counts[id] != 0; } };
		std::vector<BlockId> out(static_cast<std::size_t>(side * side * side), empty_block);
		// One block throughout: every cube is it, or empty.
		if (chunk.uniform())
		{
			const auto only{ chunk.palette()[0] };
			if (counted(only) && factor * factor * factor >= threshold) std::fill(out.begin(), out.end(), only);
			return out;
		}
		auto blocks{ std::make_unique<std::array<BlockId, chunk_volume>>() };
		chunk.copy_to(*blocks);
		// The blocks counted in the cube so far, by id (cubes hold few kinds of block, so a short list will do).
		std::vector<std::pair<BlockId, int>> tally{};
		for (int cy{}; cy < side; ++cy)
			for (int cz{}; cz < side; ++cz)
				for (int cx{}; cx < side; ++cx)
				{
					tally.clear();
					int total{};
					for (int y{ cy * factor }; y < (cy + 1) * factor; ++y)
						for (int z{ cz * factor }; z < (cz + 1) * factor; ++z)
							for (int x{ cx * factor }; x < (cx + 1) * factor; ++x)
							{
								const auto id{ (*blocks)[static_cast<std::size_t>(voxel_index(x, y, z))] };
								if (!counted(id)) continue;
								++total;
								const int weight{ counts[id] };
								const auto found{ std::find_if(tally.begin(), tally.end(), [id](const auto& entry) { return entry.first == id; }) };
								if (found != tally.end()) found->second += weight;
								else tally.emplace_back(id, weight);
							}
					if (total == 0 || total < threshold) continue;
					std::pair<BlockId, int> best{ tally.front() };
					for (const auto& entry : tally)
						if (entry.second > best.second || (entry.second == best.second && entry.first < best.first)) best = entry;
					out[static_cast<std::size_t>(coarse_index(cx, cy, cz, side))] = best.first;
				}
		return out;
	}
}
