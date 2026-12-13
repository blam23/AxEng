#include "axeng/core/voxel/voxel_chunk.h"

#include "axeng/core/fixed/random.h"

#include <algorithm>
#include <cstring>

namespace
{
	// Index widths divide 64, so no index straddles two words.
	int bits_for(std::size_t paletteSize) noexcept
	{
		if (paletteSize <= 1) return 0;
		if (paletteSize <= 2) return 1;
		if (paletteSize <= 4) return 2;
		if (paletteSize <= 16) return 4;
		if (paletteSize <= 256) return 8;
		return 16;
	}

	std::size_t words_for(int bits) noexcept
	{
		return bits == 0 ? 0 : static_cast<std::size_t>(ax::voxel::chunk_volume * bits / 64);
	}

	// The hash of a chunk filled with one block, built once per block on demand would be costly; it is a plain sum.
	std::uint64_t filled_hash(ax::voxel::BlockId block) noexcept
	{
		std::uint64_t sum{};
		for (int index{}; index < ax::voxel::chunk_volume; ++index)
			sum += ax::voxel::VoxelChunk::voxel_hash(index, block);
		return sum;
	}

	void put_u16(std::vector<std::uint8_t>& out, std::uint16_t value)
	{
		out.push_back(static_cast<std::uint8_t>(value));
		out.push_back(static_cast<std::uint8_t>(value >> 8));
	}
}

namespace ax::voxel
{
	std::uint64_t VoxelChunk::voxel_hash(int index, BlockId block) noexcept
	{
		return ax::fixed::mix64((static_cast<std::uint64_t>(index) << 16) | block);
	}

	VoxelChunk::VoxelChunk() : VoxelChunk(empty_block) {}

	VoxelChunk::VoxelChunk(BlockId block)
	{
		fill(block);
	}

	void VoxelChunk::fill(BlockId block)
	{
		m_palette.assign(1, block);
		m_words.clear();
		m_bits = 0;
		m_solidCount = block == empty_block ? 0 : chunk_volume;
		// The empty chunk's hash is common enough to keep.
		static const std::uint64_t s_empty_hash{ filled_hash(empty_block) };
		m_hash = block == empty_block ? s_empty_hash : filled_hash(block);
	}

	std::uint32_t VoxelChunk::raw_index(int index) const noexcept
	{
		if (m_bits == 0) return 0;
		const auto bit{ static_cast<std::size_t>(index) * static_cast<std::size_t>(m_bits) };
		const auto mask{ (std::uint64_t{ 1 } << m_bits) - 1 };
		return static_cast<std::uint32_t>((m_words[bit >> 6] >> (bit & 63)) & mask);
	}

	void VoxelChunk::set_raw_index(int index, std::uint32_t slot) noexcept
	{
		const auto bit{ static_cast<std::size_t>(index) * static_cast<std::size_t>(m_bits) };
		const auto mask{ (std::uint64_t{ 1 } << m_bits) - 1 };
		auto& word{ m_words[bit >> 6] };
		word = (word & ~(mask << (bit & 63))) | (static_cast<std::uint64_t>(slot) << (bit & 63));
	}

	BlockId VoxelChunk::get_index(int index) const noexcept
	{
		return m_palette[raw_index(index)];
	}

	void VoxelChunk::repack(int bits)
	{
		if (bits == m_bits) return;
		std::vector<std::uint32_t> slots(chunk_volume);
		for (int index{}; index < chunk_volume; ++index)
			slots[static_cast<std::size_t>(index)] = raw_index(index);
		m_bits = bits;
		m_words.assign(words_for(bits), 0);
		if (bits > 0)
			for (int index{}; index < chunk_volume; ++index)
				set_raw_index(index, slots[static_cast<std::size_t>(index)]);
	}

	std::uint32_t VoxelChunk::palette_slot(BlockId block)
	{
		for (std::size_t slot{}; slot < m_palette.size(); ++slot)
			if (m_palette[slot] == block)
				return static_cast<std::uint32_t>(slot);
		m_palette.push_back(block);
		repack(bits_for(m_palette.size()));
		return static_cast<std::uint32_t>(m_palette.size() - 1);
	}

	BlockId VoxelChunk::set_index(int index, BlockId block)
	{
		const auto previous{ get_index(index) };
		if (previous == block) return previous;
		const auto slot{ palette_slot(block) };
		set_raw_index(index, slot);
		m_hash += voxel_hash(index, block) - voxel_hash(index, previous);
		m_solidCount += (block != empty_block ? 1 : 0) - (previous != empty_block ? 1 : 0);
		return previous;
	}

	void VoxelChunk::compact()
	{
		std::vector<std::uint32_t> counts(m_palette.size(), 0);
		for (int index{}; index < chunk_volume; ++index)
			++counts[raw_index(index)];
		std::vector<std::uint32_t> remap(m_palette.size(), 0);
		std::vector<BlockId> palette{};
		for (std::size_t slot{}; slot < m_palette.size(); ++slot)
			if (counts[slot] > 0)
			{
				remap[slot] = static_cast<std::uint32_t>(palette.size());
				palette.push_back(m_palette[slot]);
			}
		if (palette.size() == m_palette.size()) return;
		std::vector<std::uint32_t> slots(chunk_volume);
		for (int index{}; index < chunk_volume; ++index)
			slots[static_cast<std::size_t>(index)] = remap[raw_index(index)];
		m_palette = std::move(palette);
		m_bits = bits_for(m_palette.size());
		m_words.assign(words_for(m_bits), 0);
		if (m_bits > 0)
			for (int index{}; index < chunk_volume; ++index)
				set_raw_index(index, slots[static_cast<std::size_t>(index)]);
	}

	void VoxelChunk::copy_to(std::span<BlockId, chunk_volume> out) const
	{
		if (m_bits == 0)
		{
			std::fill(out.begin(), out.end(), m_palette[0]);
			return;
		}
		for (int index{}; index < chunk_volume; ++index)
			out[static_cast<std::size_t>(index)] = m_palette[raw_index(index)];
	}

	void VoxelChunk::copy_from(std::span<const BlockId, chunk_volume> blocks)
	{
		// Palette in first-appearance order, so the same blocks always give the same layout.
		std::vector<BlockId> palette{};
		std::vector<std::uint32_t> slots(chunk_volume);
		std::uint64_t hash{};
		std::int32_t solid{};
		for (int index{}; index < chunk_volume; ++index)
		{
			const auto block{ blocks[static_cast<std::size_t>(index)] };
			auto found{ std::find(palette.begin(), palette.end(), block) };
			if (found == palette.end())
			{
				palette.push_back(block);
				found = palette.end() - 1;
			}
			slots[static_cast<std::size_t>(index)] = static_cast<std::uint32_t>(found - palette.begin());
			hash += voxel_hash(index, block);
			solid += block != empty_block ? 1 : 0;
		}
		m_palette = std::move(palette);
		m_bits = bits_for(m_palette.size());
		m_words.assign(words_for(m_bits), 0);
		if (m_bits > 0)
			for (int index{}; index < chunk_volume; ++index)
				set_raw_index(index, slots[static_cast<std::size_t>(index)]);
		m_hash = hash;
		m_solidCount = solid;
	}

	void VoxelChunk::write(std::vector<std::uint8_t>& out) const
	{
		put_u16(out, static_cast<std::uint16_t>(m_palette.size()));
		for (const auto block : m_palette) put_u16(out, block);
		out.push_back(static_cast<std::uint8_t>(m_bits));
		const auto start{ out.size() };
		out.resize(start + m_words.size() * sizeof(std::uint64_t));
		// Little-endian words.
		for (std::size_t word{}; word < m_words.size(); ++word)
			for (int byte{}; byte < 8; ++byte)
				out[start + word * 8 + static_cast<std::size_t>(byte)] = static_cast<std::uint8_t>(m_words[word] >> (byte * 8));
	}

	bool VoxelChunk::read(std::span<const std::uint8_t> data, std::size_t& offset)
	{
		const auto fail{ [this]() { fill(empty_block); return false; } };
		const auto take_u16{ [&](std::uint16_t& value)
		{
			if (offset + 2 > data.size()) return false;
			value = static_cast<std::uint16_t>(data[offset] | (data[offset + 1] << 8));
			offset += 2;
			return true;
		} };
		std::uint16_t paletteSize{};
		if (!take_u16(paletteSize) || paletteSize == 0) return fail();
		std::vector<BlockId> palette(paletteSize);
		for (auto& block : palette)
			if (!take_u16(block)) return fail();
		if (offset + 1 > data.size()) return fail();
		const int bits{ data[offset++] };
		// A wider index than needed is allowed (a palette not yet compacted), as long as it is a width chunks use.
		const bool validWidth{ bits == 0 || bits == 1 || bits == 2 || bits == 4 || bits == 8 || bits == 16 };
		if (!validWidth || bits < bits_for(palette.size())) return fail();
		const auto wordCount{ words_for(bits) };
		if (offset + wordCount * 8 > data.size()) return fail();
		std::vector<std::uint64_t> words(wordCount);
		for (std::size_t word{}; word < wordCount; ++word)
		{
			std::uint64_t value{};
			for (int byte{}; byte < 8; ++byte)
				value |= static_cast<std::uint64_t>(data[offset + word * 8 + static_cast<std::size_t>(byte)]) << (byte * 8);
			words[word] = value;
		}
		offset += wordCount * 8;
		m_palette = std::move(palette);
		m_words = std::move(words);
		m_bits = bits;
		// Every index must name a palette entry; the hash and count are rebuilt from the contents.
		m_hash = 0;
		m_solidCount = 0;
		for (int index{}; index < chunk_volume; ++index)
		{
			const auto slot{ raw_index(index) };
			if (slot >= m_palette.size()) return fail();
			const auto block{ m_palette[slot] };
			m_hash += voxel_hash(index, block);
			m_solidCount += block != empty_block ? 1 : 0;
		}
		return true;
	}

	bool VoxelChunk::operator==(const VoxelChunk& other) const
	{
		if (m_hash != other.m_hash || m_solidCount != other.m_solidCount) return false;
		for (int index{}; index < chunk_volume; ++index)
			if (get_index(index) != other.get_index(index)) return false;
		return true;
	}
}
