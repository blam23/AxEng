#include "axeng/core/voxel/voxel_mesher.h"

#include <tracy/Tracy.hpp>

#include <algorithm>
#include <cmath>

namespace
{
	using ax::voxel::BlockAppearance;
	using ax::voxel::BlockId;
	using ax::voxel::chunk_size;
	using ax::voxel::VoxelShape;
	using ax::voxel::VoxelSway;

	const BlockAppearance s_invisible{};

	struct Lookup
	{
		const ax::voxel::PaddedBlocks& blocks;
		std::span<const BlockAppearance> appearance;

		// Outside the padding (one voxel round the chunk) reads as nothing.
		const BlockAppearance& at(int x, int y, int z) const noexcept
		{
			if (x < -1 || y < -1 || z < -1 || x > chunk_size || y > chunk_size || z > chunk_size) return s_invisible;
			const auto block{ blocks[static_cast<std::size_t>(ax::voxel::padded_index(x, y, z))] };
			return block < appearance.size() ? appearance[block] : s_invisible;
		}
		BlockId id(int x, int y, int z) const noexcept { return blocks[static_cast<std::size_t>(ax::voxel::padded_index(x, y, z))]; }
		bool opaque(int x, int y, int z) const noexcept { return at(x, y, z).opaque; }
		// The height of a voxel's top in sixteenths (16 for a whole cube): a partly filled one is whole under the same
		// liquid. Reads the voxel above, so y must be below the padding's top row.
		int top(int x, int y, int z) const noexcept
		{
			const auto& self{ at(x, y, z) };
			if (self.topHeight == 0 || self.topHeight >= 16) return 16;
			return self.translucentGroup != 0 && at(x, y + 1, z).translucentGroup == self.translucentGroup ? 16 : self.topHeight;
		}
		// The height (sixteenths) of a voxel's top at one of its top corners (cx, cz each 0 or 1). A liquid's is the
		// average top of the voxels of its liquid round that corner; whole if any of them has the same liquid above;
		// else nothing (down to the lower surface) if any is empty with the same liquid just below it, where the liquid
		// runs off an edge onto more of itself. Anything else's is its own top. Reads one voxel out, up and down.
		int corner(int x, int y, int z, int cx, int cz) const noexcept
		{
			const auto& self{ at(x, y, z) };
			if (!self.liquid || self.translucentGroup == 0) return top(x, y, z);
			const auto same{ [&](int px, int py, int pz)
			{
				const auto& other{ at(px, py, pz) };
				return other.liquid && other.translucentGroup == self.translucentGroup;
			} };
			int sum{}, count{};
			bool covered{}, runsOff{};
			for (int dz{ cz - 1 }; dz <= cz; ++dz)
				for (int dx{ cx - 1 }; dx <= cx; ++dx)
				{
					if (same(x + dx, y, z + dz))
					{
						covered = covered || at(x + dx, y + 1, z + dz).translucentGroup == self.translucentGroup;
						sum += top(x + dx, y, z + dz);
						++count;
					}
					else if (!at(x + dx, y, z + dz).visible && same(x + dx, y - 1, z + dz))
						runsOff = true;
				}
			if (covered) return 16;
			if (runsOff) return 0;
			return (sum * 2 + count) / (count * 2);
		}
		// Whether a liquid voxel's top comes right down at every corner (a thin film running off on all sides), so it
		// draws nothing and the liquid below must show its own top.
		bool flattened(int x, int y, int z) const noexcept
		{
			if (!at(x, y, z).liquid) return false;
			for (int cz{}; cz <= 1; ++cz)
				for (int cx{}; cx <= 1; ++cx)
					if (corner(x, y, z, cx, cz) != 0) return false;
			return true;
		}
	};

	// Ambient occlusion for one corner: 3 is open, 0 is fully enclosed (both sides solid).
	int corner_ao(bool side1, bool side2, bool corner) noexcept
	{
		if (side1 && side2) return 0;
		return 3 - (static_cast<int>(side1) + static_cast<int>(side2) + static_cast<int>(corner));
	}

	// A corner's light: the average, channel by channel, of the open voxels touching it in the face's layer (the voxel
	// in front of the face always counts; the corner voxel only when a side next to it is open, as light cannot squeeze
	// through two solid edges).
	ax::voxel::VoxelLight corner_light(const ax::voxel::VoxelLight* light, int front, int side1, int side2, int corner, bool open1,
		bool open2, bool openCorner) noexcept
	{
		std::array<int, 4> sum{};
		int count{};
		const auto add{ [&](int index)
		{
			const auto value{ light[static_cast<std::size_t>(index)] };
			for (std::size_t channel{}; channel < 4; ++channel) sum[channel] += (value >> (channel * 4)) & 15;
			++count;
		} };
		add(front);
		if (open1) add(side1);
		if (open2) add(side2);
		if (openCorner && (open1 || open2)) add(corner);
		const auto average{ [&](std::size_t channel) { return (sum[channel] * 2 + count) / (count * 2); } };
		return ax::voxel::voxel_light(average(0), average(1), average(2), average(3));
	}

	// Light to mesh with: a one-voxel border (PaddedLight), or two (WidePaddedLight, which directional light needs).
	struct LightView
	{
		const ax::voxel::VoxelLight* data{};
		bool wide{};
		int index(int x, int y, int z) const noexcept { return wide ? ax::voxel::wide_padded_index(x, y, z) : ax::voxel::padded_index(x, y, z); }
		// Block light's brightest channel.
		int bright(int x, int y, int z) const noexcept
		{
			const auto value{ data[static_cast<std::size_t>(index(x, y, z))] };
			return std::max({ value & 15, (value >> 4) & 15, (value >> 8) & 15 });
		}
	};

	// How much of its block light a face keeps (of its levels, 0..1), judged at one voxel in the layer it looks into
	// (along `normal`: axis d, sign). The light's levels rise towards where it comes from, so their slope there, against
	// the face's normal, says how much the face looks at it: along the normal, from this voxel to the next one out;
	// across the face (axes u and v), between the voxels to either side. Only the light is read, so every face judges
	// alike, wherever it is in the chunk: light falls by at most a level a block through open space, so a voxel with
	// none next to one with 2 or more is solid, and says nothing.
	float facing_share(const LightView& light, int x, int y, int z, int d, int sign, int u, int v, float away) noexcept
	{
		const int here{ light.bright(x, y, z) };
		if (here == 0) return 1.0f;
		const auto at{ [&](int axis, int step)
		{
			int q[3]{ x, y, z };
			q[axis] += step;
			const int value{ light.bright(q[0], q[1], q[2]) };
			return value == 0 && here >= 2 ? -1 : value;
		} };
		const int next{ at(d, sign) };
		// Solid two out: which way the light runs along the normal is unknown.
		if (next < 0) return 1.0f;
		const auto across{ [&](int axis)
		{
			const int below{ at(axis, -1) }, above{ at(axis, 1) };
			if (below >= 0 && above >= 0) return static_cast<float>(above - below) * 0.5f;
			if (above >= 0) return static_cast<float>(above - here);
			if (below >= 0) return static_cast<float>(here - below);
			return 0.0f;
		} };
		const auto along{ static_cast<float>(next - here) };
		const auto total{ std::abs(along) + std::abs(across(u)) + std::abs(across(v)) };
		// 1 facing the light, 0 facing away, a half side on (or where the light is flat).
		const auto towards{ total > 0.0f ? 0.5f + 0.5f * along / total : 0.5f };
		// Brightness is the level squared.
		return std::sqrt(away + (1.0f - away) * towards);
	}

	// A light's block light channels scaled (rounded to nearest; sky light kept).
	ax::voxel::VoxelLight scaled_block(ax::voxel::VoxelLight value, float share) noexcept
	{
		const auto scale{ [&](int channel) { return static_cast<int>(static_cast<float>((value >> (channel * 4)) & 15) * share + 0.5f); } };
		return ax::voxel::voxel_light(scale(0), scale(1), scale(2), value >> 12);
	}

	void mesh(const ax::voxel::PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, ax::voxel::VoxelMesh& out,
		LightView lightView, const ax::voxel::DirectionalLight* directional);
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

	void mesh_chunk(const PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, VoxelMesh& out, const PaddedLight* light)
	{
		mesh(blocks, appearance, out, { light ? light->data() : nullptr, false }, nullptr);
	}

	void mesh_chunk(const PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, VoxelMesh& out,
		const WidePaddedLight& light, DirectionalLight directional)
	{
		mesh(blocks, appearance, out, { light.data(), true }, &directional);
	}
}

namespace
{
	using ax::voxel::Face;
	using ax::voxel::face_count;
	using ax::voxel::VoxelQuad;

	void mesh(const ax::voxel::PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, ax::voxel::VoxelMesh& out,
		LightView lightView, const ax::voxel::DirectionalLight* directional)
	{
		ZoneScopedN("Voxel::mesh_chunk");
		out.clear();
		const auto* light{ lightView.data };
		const Lookup lookup{ blocks, appearance };

		// One slice of faces at a time: a key per cell (0 = no face), merged greedily into rectangles. With light, a
		// cell's four corner lights must match too.
		std::array<std::uint64_t, chunk_size * chunk_size> keys{};
		std::array<std::uint64_t, chunk_size * chunk_size> lights{};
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
						if (!self.visible || self.shape == VoxelShape::Cross) continue;
						int n[3]{ p[0], p[1], p[2] };
						n[d] += sign;
						const auto& neighbour{ lookup.at(n[0], n[1], n[2]) };
						// How far each corner of the face is lowered (fifteenths of the voxel, 4 bits a corner in ambient
						// occlusion order): only corners on the voxel's top, by the top's height there. A face whose top
						// corners all come right down has no area, and is left out.
						std::uint64_t insets{};
						if (self.liquid || self.topHeight != 0)
						{
							int topCorners{}, flat{};
							for (int k{}; k < 4; ++k)
							{
								int corner[3]{};
								corner[d] = sign > 0 ? 1 : 0;
								corner[u] = k == 1 || k == 2 ? 1 : 0;
								corner[v] = k >= 2 ? 1 : 0;
								if (corner[1] == 0) continue;
								const auto height{ lookup.corner(p[0], p[1], p[2], corner[0], corner[2]) };
								++topCorners;
								flat += height == 0 ? 1 : 0;
								insets |= static_cast<std::uint64_t>(((16 - height) * 15 + 8) / 16) << (k * 4);
							}
							if (topCorners > 0 && flat == topCorners) continue;
						}
						// A lowered top shows even under an opaque block.
						if (neighbour.opaque && !(face == Face::PosY && insets != 0)) continue;
						// No faces inside one liquid (neighbours share their corner heights, so its surface has no gaps) or
						// between translucent blocks of one group.
						// The one exception: a liquid's top under a film of itself that comes right down everywhere.
						if (!self.opaque && self.translucentGroup != 0 && neighbour.translucentGroup == self.translucentGroup
							&& !(face == Face::PosY && self.liquid && lookup.flattened(n[0], n[1], n[2])))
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
						const auto sway{ static_cast<std::uint64_t>(self.sway) };
						const auto cutout{ static_cast<std::uint64_t>(self.cutout ? 1 : 0) };
						key = 1 | ambient << 1 | layer << 9 | translucent << 25 | sway << 26 | cutout << 28 | insets << 29;
						any = true;
						if (light)
						{
							const auto at{ [&](int du, int dv)
							{
								int q[3]{ n[0], n[1], n[2] };
								q[u] += du;
								q[v] += dv;
								return lightView.index(q[0], q[1], q[2]);
							} };
							// With direction, each corner keeps the average share of the voxels its light is averaged from, so
							// neighbouring faces meet smoothly.
							const auto away{ directional ? std::clamp(directional->away, 0.0f, 1.0f) : 1.0f };
							const auto shareAt{ [&](int du, int dv)
							{
								int q[3]{ n[0], n[1], n[2] };
								q[u] += du;
								q[v] += dv;
								return facing_share(lightView, q[0], q[1], q[2], d, sign, u, v, away);
							} };
							const auto lightAt{ [&](int du, int dv, bool sideU, bool sideV)
							{
								const auto value{ corner_light(light, at(0, 0), at(du, 0), at(0, dv), at(du, dv), !sideU, !sideV, !solid(du, dv)) };
								if (away >= 1.0f) return static_cast<std::uint64_t>(value);
								float share{ shareAt(0, 0) };
								int count{ 1 };
								if (!sideU) { share += shareAt(du, 0); ++count; }
								if (!sideV) { share += shareAt(0, dv); ++count; }
								if (!solid(du, dv) && (!sideU || !sideV)) { share += shareAt(du, dv); ++count; }
								share /= static_cast<float>(count);
								return static_cast<std::uint64_t>(share < 1.0f ? scaled_block(value, share) : value);
							} };
							lights[static_cast<std::size_t>(b * chunk_size + a)] = lightAt(-1, -1, su0, sv0) | lightAt(1, -1, su1, sv0) << 16
								| lightAt(1, 1, su1, sv1) << 32 | lightAt(-1, 1, su0, sv1) << 48;
						}
					}
				if (!any) continue;

				for (int b{}; b < chunk_size; ++b)
					for (int a{}; a < chunk_size;)
					{
						const auto key{ keys[static_cast<std::size_t>(b * chunk_size + a)] };
						const auto lightKey{ lights[static_cast<std::size_t>(b * chunk_size + a)] };
						if (key == 0)
						{
							++a;
							continue;
						}
						const auto same{ [&](int index)
						{
							return keys[static_cast<std::size_t>(index)] == key && lights[static_cast<std::size_t>(index)] == lightKey;
						} };
						// Swaying faces stay single voxels: merged, a face would tilt as one rigid sheet and tear from its
						// neighbours, where unmerged faces share vertices that move together. Lowered faces stay single too:
						// their corners are lowered one by one.
						const auto insets{ static_cast<std::uint16_t>((key >> 29) & 0xFFFF) };
						const bool swaying{ ((key >> 26) & 3) != 0 || insets != 0 };
						int width{ 1 };
						while (!swaying && a + width < chunk_size && same(b * chunk_size + a + width))
							++width;
						int height{ 1 };
						for (; !swaying && b + height < chunk_size; ++height)
						{
							bool rowMatches{ true };
							for (int k{}; k < width && rowMatches; ++k)
								rowMatches = same((b + height) * chunk_size + a + k);
							if (!rowMatches) break;
						}
						for (int h{}; h < height; ++h)
							for (int k{}; k < width; ++k)
								keys[static_cast<std::size_t>((b + h) * chunk_size + a + k)] = 0;
						int p[3]{};
						p[d] = slice;
						p[u] = a;
						p[v] = b;
						const auto ambient{ static_cast<std::uint8_t>((key >> 1) & 255) };
						const auto layer{ static_cast<std::uint16_t>((key >> 9) & 0xFFFF) };
						const auto quad{ insets != 0 ? VoxelQuad::pack_lowered(p[0], p[1], p[2], face, ambient, layer, insets)
							: VoxelQuad::pack(p[0], p[1], p[2], width, height, face, ambient, layer, static_cast<VoxelSway>((key >> 26) & 3), false,
								((key >> 28) & 1) != 0) };
						const bool isTranslucent{ ((key >> 25) & 1) != 0 };
						(isTranslucent ? out.translucent : out.opaque).push_back(quad);
						if (light)
							(isTranslucent ? out.translucentLight : out.opaqueLight).push_back({ static_cast<std::uint32_t>(lightKey),
								static_cast<std::uint32_t>(lightKey >> 32) });
						a += width;
					}
			}
		}

		// Crossed planes, a voxel at a time: each plane drawn from both sides, never culled, merged or occluded. Every
		// corner takes the voxel's own light (nothing of it is lit from a side).
		for (int y{}; y < chunk_size; ++y)
			for (int z{}; z < chunk_size; ++z)
				for (int x{}; x < chunk_size; ++x)
				{
					const auto& self{ lookup.at(x, y, z) };
					if (!self.visible || self.shape != VoxelShape::Cross) continue;
					const auto layer{ self.layers[0] };
					const bool translucent{ !self.opaque && !self.cutout };
					std::uint64_t lightKey{};
					if (light)
					{
						const auto value{ static_cast<std::uint64_t>(light[static_cast<std::size_t>(lightView.index(x, y, z))]) };
						lightKey = value | value << 16 | value << 32 | value << 48;
					}
					for (int plane{}; plane < 2; ++plane)
						for (int side{}; side < 2; ++side)
						{
							const auto quad{ VoxelQuad::pack(x, y, z, 1, 1, plane == 0 ? Face::CrossA : Face::CrossB, 255, layer, self.sway,
								side == 1, self.cutout) };
							(translucent ? out.translucent : out.opaque).push_back(quad);
							if (light)
								(translucent ? out.translucentLight : out.opaqueLight).push_back({ static_cast<std::uint32_t>(lightKey),
									static_cast<std::uint32_t>(lightKey >> 32) });
						}
				}
	}
}
