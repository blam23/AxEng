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

	constexpr int s_max_traced_lights{ 16 };

	// Exact 3D voxel DDA from `o` (inside open voxel `q`) to the centre of light voxel `l`. Stops when it reaches `l`
	// (unoccluded) or hits any other non-zero cell in `occluders` (occluded).
	bool has_line_of_sight(std::span<const std::uint8_t> occluders, int side, int margin, int qx, int qy, int qz,
		float ox, float oy, float oz, int lx, int ly, int lz) noexcept
	{
		int vx{ qx }, vy{ qy }, vz{ qz };
		if (vx == lx && vy == ly && vz == lz) return true;
		const float dx{ static_cast<float>(lx) + 0.5f - ox };
		const float dy{ static_cast<float>(ly) + 0.5f - oy };
		const float dz{ static_cast<float>(lz) + 0.5f - oz };
		const int sx{ dx > 0.0f ? 1 : (dx < 0.0f ? -1 : 0) };
		const int sy{ dy > 0.0f ? 1 : (dy < 0.0f ? -1 : 0) };
		const int sz{ dz > 0.0f ? 1 : (dz < 0.0f ? -1 : 0) };
		const float tDeltaX{ sx != 0 ? std::abs(1.0f / dx) : 1e30f };
		const float tDeltaY{ sy != 0 ? std::abs(1.0f / dy) : 1e30f };
		const float tDeltaZ{ sz != 0 ? std::abs(1.0f / dz) : 1e30f };
		float tMaxX{ sx != 0 ? ((sx > 0 ? static_cast<float>(vx + 1) : static_cast<float>(vx)) - ox) / dx : 1e30f };
		float tMaxY{ sy != 0 ? ((sy > 0 ? static_cast<float>(vy + 1) : static_cast<float>(vy)) - oy) / dy : 1e30f };
		float tMaxZ{ sz != 0 ? ((sz > 0 ? static_cast<float>(vz + 1) : static_cast<float>(vz)) - oz) / dz : 1e30f };
		const int maxSteps{ std::abs(lx - qx) + std::abs(ly - qy) + std::abs(lz - qz) + 2 };
		for (int step{}; step < maxSteps; ++step)
		{
			if (tMaxX < tMaxY)
			{
				if (tMaxX < tMaxZ) { vx += sx; tMaxX += tDeltaX; }
				else { vz += sz; tMaxZ += tDeltaZ; }
			}
			else
			{
				if (tMaxY < tMaxZ) { vy += sy; tMaxY += tDeltaY; }
				else { vz += sz; tMaxZ += tDeltaZ; }
			}
			if (vx == lx && vy == ly && vz == lz) return true;
			const int rx{ vx + margin }, ry{ vy + margin }, rz{ vz + margin };
			if (rx < 0 || ry < 0 || rz < 0 || rx >= side || ry >= side || rz >= side) return false;
			if (occluders[static_cast<std::size_t>((ry * side + rz) * side + rx)] != 0) return false;
		}
		return false;
	}

	// Linear RGB block light at open voxel `q` for a face with normal `(d, sign)`: direct light traced to the strongest
	// `maxLights` nearby sources plus `ambient` of the flood-filled block light at `q`.
	std::array<float, 3> trace_voxel_light(std::span<const ax::voxel::LightSource> sliceLights,
		std::span<const std::uint8_t> occluders, int side, int margin, float reach, float ambient, int maxLights,
		const ax::voxel::VoxelLight* floodLight, int qx, int qy, int qz, int d, int sign) noexcept
	{
		float o[3]{ static_cast<float>(qx) + 0.5f, static_cast<float>(qy) + 0.5f, static_cast<float>(qz) + 0.5f };
		o[d] = static_cast<float>(d == 0 ? qx : (d == 1 ? qy : qz)) + (sign > 0 ? 0.02f : 0.98f);

		struct Candidate
		{
			const ax::voxel::LightSource* source{};
			float score{};
			float distSq{};
			float dist{};
			float dotNL{};
			float maxDist{};
		};
		std::array<Candidate, s_max_traced_lights> best{};
		int count{};
		const auto better{ [](const Candidate& a, const Candidate& b)
		{
			if (a.score != b.score) return a.score > b.score;
			if (a.distSq != b.distSq) return a.distSq < b.distSq;
			if (a.source->y != b.source->y) return a.source->y < b.source->y;
			if (a.source->z != b.source->z) return a.source->z < b.source->z;
			return a.source->x < b.source->x;
		} };

		for (const auto& src : sliceLights)
		{
			const float dx{ static_cast<float>(src.x) + 0.5f - o[0] };
			const float dy{ static_cast<float>(src.y) + 0.5f - o[1] };
			const float dz{ static_cast<float>(src.z) + 0.5f - o[2] };
			const float dotNL{ (d == 0 ? dx : (d == 1 ? dy : dz)) * static_cast<float>(sign) };
			if (dotNL <= 0.0f) continue;
			const int peak{ std::max({ src.red, src.green, src.blue }) };
			if (peak <= 0) continue;
			const float maxDist{ std::min(reach, static_cast<float>(peak)) };
			const float distSq{ dx * dx + dy * dy + dz * dz };
			if (distSq >= maxDist * maxDist) continue;
			const float dist{ std::sqrt(distSq) };
			const float falloff{ 1.0f - dist / maxDist };
			const float cosTheta{ dotNL / dist };
			const float score{ static_cast<float>(peak) * falloff * falloff * std::sqrt(cosTheta) };
			const Candidate cand{ &src, score, distSq, dist, dotNL, maxDist };
			if (count < maxLights)
			{
				best[static_cast<std::size_t>(count++)] = cand;
				for (int i{ count - 1 }; i > 0 && better(best[static_cast<std::size_t>(i)], best[static_cast<std::size_t>(i - 1)]); --i)
					std::swap(best[static_cast<std::size_t>(i)], best[static_cast<std::size_t>(i - 1)]);
			}
			else if (better(cand, best[static_cast<std::size_t>(maxLights - 1)]))
			{
				best[static_cast<std::size_t>(maxLights - 1)] = cand;
				for (int i{ maxLights - 1 }; i > 0 && better(best[static_cast<std::size_t>(i)], best[static_cast<std::size_t>(i - 1)]); --i)
					std::swap(best[static_cast<std::size_t>(i)], best[static_cast<std::size_t>(i - 1)]);
			}
		}

		std::array<float, 3> direct{};
		for (int i{}; i < count; ++i)
		{
			const auto& cand{ best[static_cast<std::size_t>(i)] };
			const auto& src{ *cand.source };
			if (!has_line_of_sight(occluders, side, margin, qx, qy, qz, o[0], o[1], o[2], src.x, src.y, src.z)) continue;
			const float falloff{ 1.0f - cand.dist / cand.maxDist };
			const float cosTheta{ cand.dotNL / cand.dist };
			const float weight{ falloff * falloff * std::sqrt(cosTheta) };
			direct[0] += static_cast<float>(src.red * src.red) * (1.0f / 225.0f) * weight;
			direct[1] += static_cast<float>(src.green * src.green) * (1.0f / 225.0f) * weight;
			direct[2] += static_cast<float>(src.blue * src.blue) * (1.0f / 225.0f) * weight;
		}

		const auto flood{ floodLight[static_cast<std::size_t>(ax::voxel::padded_index(qx, qy, qz))] };
		const auto floodLin{ [&](int channel)
		{
			const int level{ (flood >> (channel * 4)) & 15 };
			return static_cast<float>(level * level) * (1.0f / 225.0f);
		} };
		return {
			std::min(direct[0] + ambient * floodLin(0), 1.0f),
			std::min(direct[1] + ambient * floodLin(1), 1.0f),
			std::min(direct[2] + ambient * floodLin(2), 1.0f),
		};
	}

	void mesh(const ax::voxel::PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, ax::voxel::VoxelMesh& out,
		const ax::voxel::VoxelLight* light, const ax::voxel::TracedLight* traced);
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

	void pack_occupancy(const PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, ChunkCoord coord, VoxelOccupancy& out)
	{
		out.fill(0u);
		for (std::size_t index{}; index < blocks.size(); ++index)
			if (const auto block{ blocks[index] }; block < appearance.size() && appearance[block].opaque)
				out[index / 32] |= 1u << (index % 32);
		out.back() = (static_cast<std::uint32_t>(coord.x) & 1023u) | (static_cast<std::uint32_t>(coord.y) & 1023u) << 10
			| (static_cast<std::uint32_t>(coord.z) & 1023u) << 20;
	}

	void mesh_chunk(const PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, VoxelMesh& out, const PaddedLight* light)
	{
		mesh(blocks, appearance, out, light ? light->data() : nullptr, nullptr);
	}

	void mesh_chunk(const PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, VoxelMesh& out,
		const PaddedLight& light, const TracedLight& traced)
	{
		mesh(blocks, appearance, out, light.data(), &traced);
	}
}

namespace
{
	using ax::voxel::Face;
	using ax::voxel::face_count;
	using ax::voxel::VoxelQuad;

	void mesh(const ax::voxel::PaddedBlocks& blocks, std::span<const BlockAppearance> appearance, ax::voxel::VoxelMesh& out,
		const ax::voxel::VoxelLight* light, const ax::voxel::TracedLight* traced)
	{
		ZoneScopedN("Voxel::mesh_chunk");
		out.clear();
		const Lookup lookup{ blocks, appearance };
		const int traceMargin{ traced ? traced->margin : 0 };
		const int traceSide{ chunk_size + 2 * traceMargin };
		const bool useTraced{ light != nullptr && traced != nullptr && !traced->sources.empty() && traceMargin > 0
			&& traced->occluders.size() == static_cast<std::size_t>(traceSide) * static_cast<std::size_t>(traceSide)
				* static_cast<std::size_t>(traceSide) };
		const float traceReach{ std::max(0.0f, static_cast<float>(traceMargin) - 0.5f) };
		const float traceAmbient{ traced ? std::clamp(traced->ambient, 0.0f, 1.0f) : 1.0f };
		const int traceMaxLights{ traced ? std::clamp(traced->maxLights, 1, s_max_traced_lights) : 1 };

		// Per-slice cache for traced light: each open voxel in front of the slice is traced at most once and shared
		// across the four corners of neighbouring faces.
		std::vector<ax::voxel::LightSource> sliceLights{};
		std::array<std::array<float, 3>, ax::voxel::padded_size * ax::voxel::padded_size> sliceRgb{};
		std::array<std::uint8_t, ax::voxel::padded_size * ax::voxel::padded_size> sliceDone{};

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
				bool sliceReady{ false };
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
								return ax::voxel::padded_index(q[0], q[1], q[2]);
							} };
							if (useTraced)
							{
								if (!sliceReady)
								{
									sliceReady = true;
									sliceDone.fill(0);
									sliceLights.clear();
									const float plane{ static_cast<float>(n[d]) + (sign > 0 ? 0.02f : 0.98f) };
									for (const auto& src : traced->sources)
									{
										const float coord{ static_cast<float>(d == 0 ? src.x : (d == 1 ? src.y : src.z)) + 0.5f };
										const float along{ (coord - plane) * static_cast<float>(sign) };
										if (along > 0.0f && along < traceReach) sliceLights.push_back(src);
									}
								}
								const auto rgbAt{ [&](int du, int dv) -> const std::array<float, 3>&
								{
									const int qu{ n[u] + du }, qv{ n[v] + dv };
									const auto cacheIdx{ static_cast<std::size_t>((qv + 1) * ax::voxel::padded_size + (qu + 1)) };
									if (!sliceDone[cacheIdx])
									{
										sliceDone[cacheIdx] = 1;
										int q[3]{ n[0], n[1], n[2] };
										q[u] = qu;
										q[v] = qv;
										sliceRgb[cacheIdx] = trace_voxel_light(sliceLights, traced->occluders, traceSide, traceMargin,
											traceReach, traceAmbient, traceMaxLights, light, q[0], q[1], q[2], d, sign);
									}
									return sliceRgb[cacheIdx];
								} };
								const auto lightAt{ [&](int du, int dv, bool sideU, bool sideV)
								{
									const bool open1{ !sideU }, open2{ !sideV }, openCorner{ !solid(du, dv) };
									const auto base{ corner_light(light, at(0, 0), at(du, 0), at(0, dv), at(du, dv), open1, open2, openCorner) };
									std::array<float, 3> sum{ rgbAt(0, 0) };
									int count{ 1 };
									const auto add{ [&](int ou, int ov)
									{
										const auto& c{ rgbAt(ou, ov) };
										sum[0] += c[0];
										sum[1] += c[1];
										sum[2] += c[2];
										++count;
									} };
									if (open1) add(du, 0);
									if (open2) add(0, dv);
									if (openCorner && (open1 || open2)) add(du, dv);
									const float inv{ 1.0f / static_cast<float>(count) };
									const auto toLevel{ [&](int channel)
									{
										return std::clamp(static_cast<int>(std::sqrt(sum[static_cast<std::size_t>(channel)] * inv) * 15.0f + 0.5f), 0, 15);
									} };
									return static_cast<std::uint64_t>(ax::voxel::voxel_light(toLevel(0), toLevel(1), toLevel(2), base >> 12));
								} };
								lights[static_cast<std::size_t>(b * chunk_size + a)] = lightAt(-1, -1, su0, sv0) | lightAt(1, -1, su1, sv0) << 16
									| lightAt(1, 1, su1, sv1) << 32 | lightAt(-1, 1, su0, sv1) << 48;
							}
							else
							{
								const auto lightAt{ [&](int du, int dv, bool sideU, bool sideV)
								{
									return static_cast<std::uint64_t>(corner_light(light, at(0, 0), at(du, 0), at(0, dv), at(du, dv),
										!sideU, !sideV, !solid(du, dv)));
								} };
								lights[static_cast<std::size_t>(b * chunk_size + a)] = lightAt(-1, -1, su0, sv0) | lightAt(1, -1, su1, sv0) << 16
									| lightAt(1, 1, su1, sv1) << 32 | lightAt(-1, 1, su0, sv1) << 48;
							}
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
						const auto value{ static_cast<std::uint64_t>(light[static_cast<std::size_t>(ax::voxel::padded_index(x, y, z))]) };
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
