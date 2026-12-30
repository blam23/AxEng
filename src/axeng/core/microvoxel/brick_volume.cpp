#include "brick_volume.h"

#include <algorithm>
#include <cstring>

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
	for (std::size_t follower{}; follower < followers; ++follower)
	{
		if (m_isDirty[index] >> follower & 1u) continue;
		m_isDirty[index] |= static_cast<std::uint8_t>(1u << follower);
		m_dirty[follower].push_back(static_cast<std::uint32_t>(index));
	}
}

void ax::microvoxel::BrickVolume::clear_dirty(std::size_t follower)
{
	for (const auto index : m_dirty[follower]) m_isDirty[index] &= static_cast<std::uint8_t>(~(1u << follower));
	m_dirty[follower].clear();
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
	auto& brick{ stored(index) };
	brick.occupancy.fill(entry == 0 ? 0u : ~0u);
	brick.materials.fill(static_cast<MaterialId>(entry & 255u));
	return brick;
}

ax::microvoxel::BrickVolume::Brick& ax::microvoxel::BrickVolume::stored(int index)
{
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
	set_entry(index, slot + 1);
	return m_pool[slot];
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
	const auto abs64{ [](std::int64_t v) noexcept { return v < 0 ? -v : v; } };
	std::size_t count{};
	const auto first{ low / brick_size }, last{ (high - 1) / brick_size };
	for (int by{ first.y }; by <= last.y; ++by) for (int bz{ first.z }; bz <= last.z; ++bz) for (int bx{ first.x }; bx <= last.x; ++bx)
	{
		const auto index{ brick_index({ bx, by, bz }) };
		const auto entry{ m_grid[index] };
		if (entry == 0) continue;
		const bool uniform{ (entry & uniform_flag) != 0u };
		const auto uniformMaterial{ static_cast<MaterialId>(entry & 255u) };
		if (uniform && (hardness[uniformMaterial] == 255 || hardness[uniformMaterial] > power)) continue;

		const auto origin{ glm::ivec3{ bx, by, bz } * brick_size };
		const auto from{ glm::max(low, origin) }, to{ glm::min(high, origin + brick_size) };
		std::int64_t nearest{};
		for (int axis{}; axis < 3; ++axis)
		{
			const auto lo{ static_cast<std::int64_t>(from[axis]) * 256 + 128 };
			const auto hi{ static_cast<std::int64_t>(to[axis] - 1) * 256 + 128 };
			const auto c{ static_cast<std::int64_t>(centre256[axis]) };
			const auto d{ c < lo ? lo - c : (c > hi ? c - hi : 0) };
			nearest += d * d;
		}
		if (nearest > r2 || (uniform && power * (r2 - nearest) < hardness[uniformMaterial] * r2)) continue;

		if (uniform && from == origin && to == origin + brick_size)
		{
			std::int64_t furthest{};
			for (int axis{}; axis < 3; ++axis)
			{
				const auto d0{ abs64(static_cast<std::int64_t>(from[axis]) * 256 + 128 - centre256[axis]) };
				const auto d1{ abs64(static_cast<std::int64_t>(to[axis] - 1) * 256 + 128 - centre256[axis]) };
				const auto d{ std::max(d0, d1) };
				furthest += d * d;
			}
			if (furthest <= r2 && power * (r2 - furthest) >= hardness[uniformMaterial] * r2)
			{
				set_entry(index, 0u);
				if (removed)
				{
					removed->reserve(removed->size() + brick_voxels);
					for (int y{ from.y }; y < to.y; ++y) for (int z{ from.z }; z < to.z; ++z) for (int x{ from.x }; x < to.x; ++x)
						removed->push_back({ { x, y, z }, uniformMaterial });
				}
				count += brick_voxels;
				continue;
			}
		}

		Brick* brick{};
		for (int y{ from.y }; y < to.y; ++y)
		{
			const std::int64_t dy{ y * 256 + 128 - centre256.y };
			const auto dy2{ dy * dy };
			if (dy2 > r2) continue;
			for (int z{ from.z }; z < to.z; ++z)
			{
				const std::int64_t dz{ z * 256 + 128 - centre256.z };
				const auto dyz2{ dy2 + dz * dz };
				if (dyz2 > r2) continue;
				const int base{ (z - origin.z) * brick_size + (y - origin.y) * (brick_size * brick_size) - origin.x };
				for (int x{ from.x }; x < to.x; ++x)
				{
					const std::int64_t dx{ x * 256 + 128 - centre256.x };
					const auto d2{ dyz2 + dx * dx };
					if (d2 > r2) continue;
					const int local{ base + x };
					const auto material{ uniform ? uniformMaterial : (brick ? brick->materials[local] : m_pool[entry - 1].materials[local]) };
					if (material == 0 || hardness[material] == 255 || power * (r2 - d2) < hardness[material] * r2) continue;
					if (!brick) brick = &writable(index);
					write_voxel(*brick, local, 0);
					if (removed) removed->push_back({ { x, y, z }, material });
					++count;
				}
			}
		}
		if (brick) simplify(index);
	}
	return count;
}

void ax::microvoxel::BrickVolume::read_brick(int index, std::span<MaterialId, brick_voxels> out) const noexcept
{
	const auto entry{ m_grid[index] };
	if (entry == 0 || (entry & uniform_flag)) std::ranges::fill(out, static_cast<MaterialId>(entry & 255u));
	else std::ranges::copy(m_pool[entry - 1].materials, out.begin());
}

namespace
{
	void fill_brick(ax::microvoxel::BrickVolume::Brick& brick, std::span<const ax::microvoxel::MaterialId, ax::microvoxel::BrickVolume::brick_voxels> materials)
	{
		std::ranges::copy(materials, brick.materials.begin());
		// Eight voxels at a time: the top bit of each byte that is not 0, and then those bits side by side.
		for (std::size_t word{}; word < brick.occupancy.size(); ++word)
		{
			std::uint32_t bits{};
			for (std::size_t part{}; part < 4; ++part)
			{
				std::uint64_t row{};
				for (std::size_t byte{}; byte < 8; ++byte) row |= static_cast<std::uint64_t>(materials[word * 32 + part * 8 + byte]) << (byte * 8);
				const auto solid{ (((row & 0x7F7F7F7F7F7F7F7Full) + 0x7F7F7F7F7F7F7F7Full) | row) >> 7 & 0x0101010101010101ull };
				bits |= static_cast<std::uint32_t>(solid * 0x0102040810204080ull >> 56) << (part * 8);
			}
			brick.occupancy[word] = bits;
		}
	}
}

void ax::microvoxel::BrickVolume::write_brick(int index, std::span<const MaterialId, brick_voxels> materials)
{
	const auto entry{ m_grid[index] };
	const auto first{ materials[0] };
	if (std::ranges::all_of(materials, [first](MaterialId m) { return m == first; }))
	{
		set_entry(index, first == 0 ? 0u : uniform_flag | first);
		return;
	}
	const bool held{ entry != 0 && !(entry & uniform_flag) };
	if (held && std::ranges::equal(m_pool[entry - 1].materials, materials)) return;
	auto& brick{ held ? writable(index) : stored(index) };
	fill_brick(brick, materials);
}

void ax::microvoxel::BrickVolume::write_bricks(std::span<const int> indices, std::span<const std::array<MaterialId, brick_voxels>> materials, const Work& run)
{
	// What each becomes: left as it is, all of one material, or a slot of its own.
	constexpr std::uint32_t same{ 0xffffffffu }, mixed{ 0xfffffffeu };
	std::vector<std::uint32_t> become(indices.size());
	run(indices.size(), [&](std::size_t begin, std::size_t end)
	{
		for (auto i{ begin }; i < end; ++i)
		{
			const auto& now{ materials[i] };
			const auto entry{ m_grid[static_cast<std::size_t>(indices[i])] };
			const std::uint32_t first{ now[0] };
			if (std::memcmp(now.data(), now.data() + 1, brick_voxels - 1) == 0) become[i] = first;
			else become[i] = entry != 0 && !(entry & uniform_flag) && std::memcmp(m_pool[entry - 1].materials.data(), now.data(), brick_voxels) == 0 ? same : mixed;
		}
	});
	// The bookkeeping is one thread's, in order.
	for (std::size_t i{}; i < indices.size(); ++i)
	{
		if (become[i] == same) continue;
		const auto index{ indices[i] };
		const auto entry{ m_grid[static_cast<std::size_t>(index)] };
		if (become[i] != mixed) { set_entry(index, become[i] == 0 ? 0u : uniform_flag | become[i]); become[i] = same; continue; }
		auto& brick{ entry != 0 && !(entry & uniform_flag) ? writable(index) : stored(index) };
		become[i] = static_cast<std::uint32_t>(&brick - m_pool.data());
	}
	run(indices.size(), [&](std::size_t begin, std::size_t end)
	{
		for (auto i{ begin }; i < end; ++i) if (become[i] != same) fill_brick(m_pool[become[i]], materials[i]);
	});
}

std::uint64_t ax::microvoxel::BrickVolume::brick_hash(int index) const noexcept
{
	const auto entry{ m_grid[index] };
	if (entry == 0) return 0;
	std::uint64_t hash{ 14695981039346656037ull ^ static_cast<std::uint64_t>(index) };
	const auto add{ [&hash](std::uint64_t v) { hash = (hash ^ v) * 0x9E3779B97F4A7C15ull; hash ^= hash >> 32; } };
	add(entry & uniform_flag ? entry : 1u);
	if (entry & uniform_flag) return hash;
	const auto& materials{ m_pool[entry - 1].materials };
	for (std::size_t at{}; at < materials.size(); at += 8)
	{
		std::uint64_t word{};
		for (std::size_t byte{}; byte < 8; ++byte) word |= static_cast<std::uint64_t>(materials[at + byte]) << (byte * 8);
		add(word);
	}
	return hash;
}

namespace
{
	void put(std::vector<std::uint8_t>& out, std::uint32_t value)
	{
		for (int byte{}; byte < 4; ++byte) out.push_back(static_cast<std::uint8_t>(value >> (byte * 8)));
	}
	bool take(std::span<const std::uint8_t>& bytes, std::uint32_t& value)
	{
		if (bytes.size() < 4) return false;
		value = static_cast<std::uint32_t>(bytes[0]) | static_cast<std::uint32_t>(bytes[1]) << 8 | static_cast<std::uint32_t>(bytes[2]) << 16 | static_cast<std::uint32_t>(bytes[3]) << 24;
		bytes = bytes.subspan(4);
		return true;
	}
}

// The size in bricks, then runs over the grid: a value (0 empty, uniform_flag | material, or 1 for stored bricks) and how
// many bricks have it, followed for stored ones by their materials.
void ax::microvoxel::BrickVolume::write(std::vector<std::uint8_t>& out) const
{
	for (const int side : { m_bricks.x, m_bricks.y, m_bricks.z }) put(out, static_cast<std::uint32_t>(side));
	const auto kind{ [this](std::size_t i) { return m_grid[i] == 0 || (m_grid[i] & uniform_flag) ? m_grid[i] : 1u; } };
	for (std::size_t first{}; first < m_grid.size();)
	{
		const auto value{ kind(first) };
		auto last{ first + 1 };
		while (last < m_grid.size() && kind(last) == value) ++last;
		put(out, value);
		put(out, static_cast<std::uint32_t>(last - first));
		if (value == 1u)
			for (auto i{ first }; i < last; ++i) out.insert(out.end(), m_pool[m_grid[i] - 1].materials.begin(), m_pool[m_grid[i] - 1].materials.end());
		first = last;
	}
}

bool ax::microvoxel::BrickVolume::read(std::span<const std::uint8_t> bytes)
{
	std::array<std::uint32_t, 3> side{};
	for (auto& one : side) if (!take(bytes, one) || one == 0 || one > 4096 || one % macro_bricks != 0) return false;
	if (static_cast<std::uint64_t>(side[0]) * side[1] * side[2] > 1u << 28) return false;
	BrickVolume fresh{ { static_cast<int>(side[0]), static_cast<int>(side[1]), static_cast<int>(side[2]) } };
	for (std::size_t at{}; at < fresh.m_grid.size();)
	{
		std::uint32_t value{}, count{};
		if (!take(bytes, value) || !take(bytes, count) || count == 0 || count > fresh.m_grid.size() - at) return false;
		if (value == 1u)
		{
			if (bytes.size() / brick_voxels < count) return false;
			for (std::uint32_t i{}; i < count; ++i) fresh.write_brick(static_cast<int>(at + i), bytes.subspan(static_cast<std::size_t>(i) * brick_voxels).first<brick_voxels>());
			bytes = bytes.subspan(static_cast<std::size_t>(count) * brick_voxels);
		}
		else if (value != 0)
		{
			if ((value & ~255u) != uniform_flag || (value & 255u) == 0) return false;
			for (std::uint32_t i{}; i < count; ++i) fresh.set_entry(static_cast<int>(at + i), value);
		}
		at += count;
	}
	if (!bytes.empty()) return false;
	*this = std::move(fresh);
	return true;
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