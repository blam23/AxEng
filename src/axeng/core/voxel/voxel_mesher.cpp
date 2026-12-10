#include "axeng/core/voxel/voxel_mesher.h"

#include <tracy/Tracy.hpp>

#include <algorithm>

namespace
{
	using ax::voxel::BlockAppearance;
	using ax::voxel::BlockId;
	using ax::voxel::chunk_size;

	const BlockAppearance s_invisible{};

	struct Lookup
	{
		const ax::voxel::PaddedBlocks& blocks;
		std::span<const BlockAppearance> appearance;

		const BlockAppearance& at(int x, int y, int z) const noexcept
		{
			const auto block{ blocks[static_cast<std::size_t>(ax::voxel::padded_index(x, y, z))] };
			return block < appearance.size() ? appearance[block] : s_invisible;
		}
		BlockId id(int x, int y, int z) const noexcept { return blocks[static_cast<std::size_t>(ax::voxel::padded_index(x, y, z))]; }
		bool opaque(int x, int y, int z) const noexcept { return at(x, y, z).opaque; }
	};

	// Ambient occlusion for one corner: 3 is open, 0 is fully enclosed (both sides solid).
	int corner_ao(bool side1, bool side2, bool corner) noexcept
	{
		if (side1 && side2) return 0;
		return 3 - (static_cast<int>(side1) + static_cast<int>(side2) + static_cast<int>(corner));
	}
}

namespace ax::voxel
{
	void gather_padded(std::span<const VoxelChunk* const, 27> chunks, PaddedBlocks& out, BlockId missing)
	{
		ZoneScopedN("Voxel::gather_padded");
		// Each coordinate in [-1, chunk_size] picks a neighbour along its axis (0, 1, 2) and a coordinate within it.
		for (int y{ -1 }; y <= chunk_size; ++y)
		{
			const int ny{ y < 0 ? 0 : (y >= chunk_size ? 2 : 1) };
			const int ly{ y < 0 ? chunk_size - 1 : (y >= chunk_size ? 0 : y) };
			for (int z{ -1 }; z <= chunk_size; ++z)
			{
				const int nz{ z < 0 ? 0 : (z >= chunk_size ? 2 : 1) };
				const int lz{ z < 0 ? chunk_size - 1 : (z >= chunk_size ? 0 : z) };
				for (int x{ -1 }; x <= chunk_size; ++x)
				{
					const int nx{ x < 0 ? 0 : (x >= chunk_size ? 2 : 1) };
					const int lx{ x < 0 ? chunk_size - 1 : (x >= chunk_size ? 0 : x) };
					const auto* chunk{ chunks[static_cast<std::size_t>(nx + nz * 3 + ny * 9)] };
					out[static_cast<std::size_t>(padded_index(x, y, z))] = chunk ? chunk->get(lx, ly, lz) : missing;
				}
			}
		}
	}

	void mesh_chunk(const PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, VoxelMesh& out)
	{
		ZoneScopedN("Voxel::mesh_chunk");
		out.clear();
		const Lookup lookup{ blocks, appearance };

		// One slice of faces at a time: a key per cell (0 = no face), merged greedily into rectangles.
		std::array<std::uint64_t, chunk_size * chunk_size> keys{};
		for (int faceIndex{}; faceIndex < face_count; ++faceIndex)
		{
			const auto face{ static_cast<Face>(faceIndex) };
			const int d{ faceIndex / 2 };
			const int sign{ faceIndex % 2 == 0 ? 1 : -1 };
			const int u{ (d + 1) % 3 }, v{ (d + 2) % 3 };
			for (int slice{}; slice < chunk_size; ++slice)
			{
				bool any{ false };
				for (int b{}; b < chunk_size; ++b)
					for (int a{}; a < chunk_size; ++a)
					{
						int p[3]{};
						p[d] = slice;
						p[u] = a;
						p[v] = b;
						auto& key{ keys[static_cast<std::size_t>(b * chunk_size + a)] };
						key = 0;
						const auto& self{ lookup.at(p[0], p[1], p[2]) };
						if (!self.visible) continue;
						int n[3]{ p[0], p[1], p[2] };
						n[d] += sign;
						const auto& neighbour{ lookup.at(n[0], n[1], n[2]) };
						if (neighbour.opaque) continue;
						if (!self.opaque && self.translucentGroup != 0 && neighbour.translucentGroup == self.translucentGroup)
							continue;
						// Ambient occlusion from the voxels around the corner in the layer the face looks into.
						const auto solid{ [&](int du, int dv)
						{
							int q[3]{ n[0], n[1], n[2] };
							q[u] += du;
							q[v] += dv;
							return lookup.opaque(q[0], q[1], q[2]);
						} };
						const bool su0{ solid(-1, 0) }, su1{ solid(1, 0) }, sv0{ solid(0, -1) }, sv1{ solid(0, 1) };
						const int ao00{ corner_ao(su0, sv0, solid(-1, -1)) };
						const int ao10{ corner_ao(su1, sv0, solid(1, -1)) };
						const int ao11{ corner_ao(su1, sv1, solid(1, 1)) };
						const int ao01{ corner_ao(su0, sv1, solid(-1, 1)) };
						const auto ambient{ static_cast<std::uint64_t>(ao00 | ao10 << 2 | ao11 << 4 | ao01 << 6) };
						const auto layer{ static_cast<std::uint64_t>(self.layers[static_cast<std::size_t>(faceIndex)]) };
						const auto translucent{ static_cast<std::uint64_t>(self.opaque || self.cutout ? 0 : 1) };
						key = 1 | ambient << 1 | layer << 9 | translucent << 25;
						any = true;
					}
				if (!any) continue;

				for (int b{}; b < chunk_size; ++b)
					for (int a{}; a < chunk_size;)
					{
						const auto key{ keys[static_cast<std::size_t>(b * chunk_size + a)] };
						if (key == 0)
						{
							++a;
							continue;
						}
						int width{ 1 };
						while (a + width < chunk_size && keys[static_cast<std::size_t>(b * chunk_size + a + width)] == key)
							++width;
						int height{ 1 };
						for (; b + height < chunk_size; ++height)
						{
							bool rowMatches{ true };
							for (int k{}; k < width && rowMatches; ++k)
								rowMatches = keys[static_cast<std::size_t>((b + height) * chunk_size + a + k)] == key;
							if (!rowMatches) break;
						}
						for (int h{}; h < height; ++h)
							for (int k{}; k < width; ++k)
								keys[static_cast<std::size_t>((b + h) * chunk_size + a + k)] = 0;
						int p[3]{};
						p[d] = slice;
						p[u] = a;
						p[v] = b;
						const auto quad{ VoxelQuad::pack(p[0], p[1], p[2], width, height, face,
							static_cast<std::uint8_t>((key >> 1) & 255), static_cast<std::uint16_t>((key >> 9) & 0xFFFF)) };
						((key >> 25) & 1 ? out.translucent : out.opaque).push_back(quad);
						a += width;
					}
			}
		}
	}
}
