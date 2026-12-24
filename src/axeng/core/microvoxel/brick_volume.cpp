#include "brick_volume.h"

#include <algorithm>

ax::microvoxel::BrickVolume::BrickVolume(glm::ivec3 bricks)
	: m_bricks{ (glm::max(bricks, glm::ivec3{ 1 }) + macro_bricks - 1) / macro_bricks * macro_bricks }
{
	const auto count{ static_cast<std::size_t>(m_bricks.x) * m_bricks.y * m_bricks.z };
	m_grid.resize(count);
	m_isDirty.resize(count);
	m_macros.resize(count / (macro_bricks * macro_bricks * macro_bricks));
}

bool ax::microvoxel::BrickVolume::contains(glm::ivec3 voxel) const noexcept
{
	const auto limit{ size() };
	return voxel.x >= 0 && voxel.y >= 0 && voxel.z >= 0 && voxel.x < limit.x && voxel.y < limit.y && voxel.z < limit.z;
}

ax::microvoxel::MaterialId ax::microvoxel::BrickVolume::get(glm::ivec3 voxel) const noexcept
{
	if (!contains(voxel)) return 0;
	const auto entry{ m_grid[brick_index(voxel / brick_size)] };
	if (entry == 0) return 0;
	if (entry & uniform_flag) return static_cast<MaterialId>(entry & 255u);
	return m_pool[entry - 1].materials[voxel_index(voxel % brick_size)];
}

void ax::microvoxel::BrickVolume::mark(int index)
{
	if (m_isDirty[index]) return;
	m_isDirty[index] = true;
	m_dirty.push_back(static_cast<std::uint32_t>(index));
}

void ax::microvoxel::BrickVolume::clear_dirty()
{
	for (const auto index : m_dirty) m_isDirty[index] = false;
	m_dirty.clear();
}

void ax::microvoxel::BrickVolume::set_entry(int index, std::uint32_t value)
{
	const auto old{ m_grid[index] };
	if (old == value) return;
	if ((old == 0) != (value == 0))
	{
		const glm::ivec3 brick{ index % m_bricks.x, index / m_bricks.x / m_bricks.z, index / m_bricks.x % m_bricks.z };
		auto& macro{ m_macros[macro_index(brick / macro_bricks)] };
		if (value == 0) --macro;
		else ++macro;
	}
	if (old != 0 && !(old & uniform_flag)) m_free.push_back(old - 1);
	m_grid[index] = value;
	mark(index);
}

ax::microvoxel::BrickVolume::Brick& ax::microvoxel::BrickVolume::writable(int index)
{
	const auto entry{ m_grid[index] };
	if (entry != 0 && !(entry & uniform_flag))
	{
		mark(index);
		return m_pool[entry - 1];
	}
	std::uint32_t slot{};
	if (m_free.empty())
	{
		slot = static_cast<std::uint32_t>(m_pool.size());
		m_pool.emplace_back();
	}
	else
	{
		slot = m_free.back();
		m_free.pop_back();
	}
	auto& brick{ m_pool[slot] };
	brick.occupancy.fill(entry == 0 ? 0u : ~0u);
	brick.materials.fill(static_cast<MaterialId>(entry & 255u));
	set_entry(index, slot + 1);
	return brick;
}

void ax::microvoxel::BrickVolume::simplify(int index)
{
	const auto entry{ m_grid[index] };
	if (entry == 0 || (entry & uniform_flag)) return;
	const auto& materials{ m_pool[entry - 1].materials };
	const auto first{ materials[0] };
	if (!std::ranges::all_of(materials, [first](MaterialId m) { return m == first; })) return;
	set_entry(index, first == 0 ? 0u : uniform_flag | first);
}

namespace
{
	void write_voxel(ax::microvoxel::BrickVolume::Brick& brick, int voxel, ax::microvoxel::MaterialId material)
	{
		brick.materials[voxel] = material;
		const auto bit{ 1u << (voxel & 31) };
		if (material == 0) brick.occupancy[voxel >> 5] &= ~bit;
		else brick.occupancy[voxel >> 5] |= bit;
	}
}

void ax::microvoxel::BrickVolume::set(glm::ivec3 voxel, MaterialId material)
{
	if (get(voxel) == material || !contains(voxel)) return;
	const auto index{ brick_index(voxel / brick_size) };
	write_voxel(writable(index), voxel_index(voxel % brick_size), material);
	simplify(index);
}

void ax::microvoxel::BrickVolume::fill(glm::ivec3 low, glm::ivec3 high, MaterialId material)
{
	low = glm::max(low, glm::ivec3{ 0 });
	high = glm::min(high, size());
	if (low.x >= high.x || low.y >= high.y || low.z >= high.z) return;
	const auto first{ low / brick_size }, last{ (high - 1) / brick_size };
	for (int by{ first.y }; by <= last.y; ++by) for (int bz{ first.z }; bz <= last.z; ++bz) for (int bx{ first.x }; bx <= last.x; ++bx)
	{
		const auto index{ brick_index({ bx, by, bz }) };
		const auto origin{ glm::ivec3{ bx, by, bz } * brick_size };
		const auto from{ glm::max(low - origin, glm::ivec3{ 0 }) }, to{ glm::min(high - origin, glm::ivec3{ brick_size }) };
		if (from == glm::ivec3{ 0 } && to == glm::ivec3{ brick_size })
		{
			set_entry(index, material == 0 ? 0u : uniform_flag | material);
			continue;
		}
		auto& brick{ writable(index) };
		for (int y{ from.y }; y < to.y; ++y) for (int z{ from.z }; z < to.z; ++z) for (int x{ from.x }; x < to.x; ++x)
			write_voxel(brick, voxel_index({ x, y, z }), material);
		simplify(index);
	}
}

std::size_t ax::microvoxel::BrickVolume::carve(glm::ivec3 centre256, int radius256, int power,
	std::span<const std::uint8_t, 256> hardness, std::vector<RemovedVoxel>* removed)
{
	if (radius256 <= 0 || power <= 0) return 0;
	const auto limit{ size() };
	const auto low{ glm::clamp((centre256 - radius256) >> 8, glm::ivec3{ 0 }, limit) };
	const auto high{ glm::clamp(((centre256 + radius256) >> 8) + 1, glm::ivec3{ 0 }, limit) };
	if (low.x >= high.x || low.y >= high.y || low.z >= high.z) return 0;
	const auto r2{ static_cast<std::int64_t>(radius256) * radius256 };
	std::size_t count{};
	const auto first{ low / brick_size }, last{ (high - 1) / brick_size };
	for (int by{ first.y }; by <= last.y; ++by) for (int bz{ first.z }; bz <= last.z; ++bz) for (int bx{ first.x }; bx <= last.x; ++bx)
	{
		const auto index{ brick_index({ bx, by, bz }) };
		if (m_grid[index] == 0) continue;
		const auto origin{ glm::ivec3{ bx, by, bz } * brick_size };
		const auto from{ glm::max(low, origin) }, to{ glm::min(high, origin + brick_size) };
		Brick* brick{};
		for (int y{ from.y }; y < to.y; ++y) for (int z{ from.z }; z < to.z; ++z) for (int x{ from.x }; x < to.x; ++x)
		{
			const std::int64_t dx{ x * 256 + 128 - centre256.x }, dy{ y * 256 + 128 - centre256.y }, dz{ z * 256 + 128 - centre256.z };
			const auto d2{ dx * dx + dy * dy + dz * dz };
			if (d2 > r2) continue;
			const auto material{ get({ x, y, z }) };
			if (material == 0 || hardness[material] == 255 || power * (r2 - d2) < hardness[material] * r2) continue;
			if (!brick) brick = &writable(index);
			write_voxel(*brick, voxel_index(glm::ivec3{ x, y, z } - origin), 0);
			if (removed) removed->push_back({ { x, y, z }, material });
			++count;
		}
		if (brick) simplify(index);
	}
	return count;
}

std::uint64_t ax::microvoxel::BrickVolume::content_hash() const noexcept
{
	std::uint64_t hash{ 14695981039346656037ull };
	const auto add{ [&hash](std::uint64_t v) { hash = (hash ^ v) * 1099511628211ull; } };
	for (std::size_t i{}; i < m_grid.size(); ++i)
	{
		const auto entry{ m_grid[i] };
		if (entry == 0) continue;
		add(i);
		if (entry & uniform_flag) add(entry);
		else for (const auto material : m_pool[entry - 1].materials) add(material);
	}
	return hash;
}