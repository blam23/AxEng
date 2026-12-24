#pragma once

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace ax::microvoxel
{
	// 0 is empty space; what the other values look like is the application's choice (Renderer::set_material).
	using MaterialId = std::uint8_t;

	struct RemovedVoxel
	{
		glm::ivec3 position{};
		MaterialId material{};
	};

	// A bounded volume of small voxels, stored as 8x8x8 bricks: empty bricks and bricks of one material cost nothing but
	// their grid entry. Integer only, and the result depends only on the edits and their order, so lockstep simulations
	// can own one. Changed bricks are listed for whoever mirrors the volume (the renderer).
	class BrickVolume
	{
	public:
		static constexpr int brick_size{ 8 };
		static constexpr int brick_voxels{ brick_size * brick_size * brick_size };
		static constexpr int macro_bricks{ 4 };	// bricks along a macro cell's side
		// A grid entry is 0 (empty), uniform_flag | material, or 1 + the brick's slot.
		static constexpr std::uint32_t uniform_flag{ 0x80000000u };

		struct Brick
		{
			std::array<std::uint32_t, brick_voxels / 32> occupancy{};
			std::array<MaterialId, brick_voxels> materials{};
		};

		// `bricks` is the size in bricks; each axis is rounded up to a whole macro cell.
		explicit BrickVolume(glm::ivec3 bricks);

		glm::ivec3 size() const noexcept { return m_bricks * brick_size; }
		glm::ivec3 size_in_bricks() const noexcept { return m_bricks; }
		glm::ivec3 size_in_macros() const noexcept { return m_bricks / macro_bricks; }
		bool contains(glm::ivec3 voxel) const noexcept;

		// Outside the volume reads as empty; writes there are ignored.
		MaterialId get(glm::ivec3 voxel) const noexcept;
		void set(glm::ivec3 voxel, MaterialId material);
		// Fills [low, high). Whole bricks are set at once.
		void fill(glm::ivec3 low, glm::ivec3 high, MaterialId material);
		// Removes the voxels in a ball that `power` can break: all of a material whose hardness is at most
		// power * (1 - (distance / radius)^2). The centre and radius are in 256ths of a voxel. Hardness 255 never breaks.
		// Appends what went to `removed` when given; returns how many.
		std::size_t carve(glm::ivec3 centre256, int radius256, int power, std::span<const std::uint8_t, 256> hardness,
			std::vector<RemovedVoxel>* removed = nullptr);

		// A hash of which material is where, whatever edits led to it.
		std::uint64_t content_hash() const noexcept;

		std::span<const std::uint32_t> grid() const noexcept { return m_grid; }
		// Bricks held in each macro cell (0: rays may skip it).
		std::span<const std::uint32_t> macros() const noexcept { return m_macros; }
		std::span<const Brick> bricks() const noexcept { return m_pool; }
		std::size_t live_bricks() const noexcept { return m_pool.size() - m_free.size(); }

		int brick_index(glm::ivec3 brick) const noexcept { return brick.x + m_bricks.x * (brick.z + m_bricks.z * brick.y); }
		int macro_index(glm::ivec3 macro) const noexcept
		{
			return macro.x + m_bricks.x / macro_bricks * (macro.z + m_bricks.z / macro_bricks * macro.y);
		}
		static int voxel_index(glm::ivec3 local) noexcept { return local.x + brick_size * (local.z + brick_size * local.y); }

		// Grid indices of the bricks changed since the last clear, each once, in the order first changed.
		std::span<const std::uint32_t> dirty() const noexcept { return m_dirty; }
		void clear_dirty();

	private:
		Brick& writable(int index);
		// Drops a brick's storage when it is empty or of one material.
		void simplify(int index);
		void set_entry(int index, std::uint32_t value);
		void mark(int index);

		glm::ivec3 m_bricks{};
		std::vector<std::uint32_t> m_grid{};
		std::vector<std::uint32_t> m_macros{};
		std::vector<Brick> m_pool{};
		std::vector<std::uint32_t> m_free{};
		std::vector<std::uint32_t> m_dirty{};
		std::vector<bool> m_isDirty{};
	};
}