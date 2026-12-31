#pragma once

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <functional>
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
	// can own one. Changed bricks are listed for whoever follows the volume (a renderer, a simulation's own bookkeeping).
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

		// A brick's materials, whole.
		void read_brick(int index, std::span<MaterialId, brick_voxels> out) const noexcept;
		// Replaces a brick; nothing happens when it is the same already.
		void write_brick(int index, std::span<const MaterialId, brick_voxels> materials);
		// Many at once, each index only once: the same as one after another, but most of the work is handed to `run(count, body)`, which calls
		// body(begin, end) over all of [0, count) in pieces, on as many threads as it likes.
		using Work = std::function<void(std::size_t, const std::function<void(std::size_t, std::size_t)>&)>;
		void write_bricks(std::span<const int> indices, std::span<const std::array<MaterialId, brick_voxels>> materials, const Work& run);
		// A brick's place in bricks, from its grid index.
		glm::ivec3 brick_at(int index) const noexcept { return { index % m_bricks.x, index / m_bricks.x / m_bricks.z, index / m_bricks.x % m_bricks.z }; }
		// A hash of one brick's place and content, 0 when it is empty.
		std::uint64_t brick_hash(int index) const noexcept;

		// The whole volume as bytes, little-endian, the same for the same content. `read` replaces this volume, and refuses
		// truncated or inconsistent data, leaving it as it was.
		void write(std::vector<std::uint8_t>& out) const;
		bool read(std::span<const std::uint8_t> bytes);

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

		// Grid indices of the bricks changed since this follower's last clear, each once, in the order first changed. The
		// renderer is follower 0.
		static constexpr std::size_t followers{ 2 };
		std::span<const std::uint32_t> dirty(std::size_t follower = 0) const noexcept { return m_dirty[follower]; }
		void clear_dirty(std::size_t follower = 0);

	private:
		Brick& writable(int index);
		// Storage for a brick that has none, with whatever was last in it.
		Brick& stored(int index);
		// Drops a brick's storage when it is empty or of one material.
		void simplify(int index);
		void set_entry(int index, std::uint32_t value);
		void mark(int index);

		glm::ivec3 m_bricks{};
		std::vector<std::uint32_t> m_grid{};
		std::vector<std::uint32_t> m_macros{};
		std::vector<Brick> m_pool{};
		std::vector<std::uint32_t> m_free{};
		std::array<std::vector<std::uint32_t>, followers> m_dirty{};
		std::vector<std::uint8_t> m_isDirty{};	// a bit for each follower
	};
}