#include <gtest/gtest.h>

#include "axeng/core/microvoxel/brick_volume.h"

#include <bit>
#include <map>
#include <random>
#include <tuple>

using ax::microvoxel::BrickVolume;
using ax::microvoxel::MaterialId;

namespace
{
	std::array<std::uint8_t, 256> flat_hardness(std::uint8_t value)
	{
		std::array<std::uint8_t, 256> hardness{};
		hardness.fill(value);
		return hardness;
	}

	// The occupancy bits, macro counts and simplified entries must all agree with what get() says.
	void expect_consistent(const BrickVolume& volume)
	{
		std::vector<std::uint32_t> macros(volume.macros().size());
		const auto size{ volume.size_in_bricks() };
		std::size_t stored{};
		for (int y{}; y < size.y; ++y) for (int z{}; z < size.z; ++z) for (int x{}; x < size.x; ++x)
		{
			const auto entry{ volume.grid()[volume.brick_index({ x, y, z })] };
			if (entry == 0) continue;
			++macros[volume.macro_index(glm::ivec3{ x, y, z } / BrickVolume::macro_bricks)];
			if (entry & BrickVolume::uniform_flag) continue;
			++stored;
			const auto& brick{ volume.bricks()[entry - 1] };
			bool mixed{};
			for (int i{}; i < BrickVolume::brick_voxels; ++i)
			{
				ASSERT_EQ((brick.occupancy[i >> 5] >> (i & 31) & 1u) != 0, brick.materials[i] != 0);
				mixed |= brick.materials[i] != brick.materials[0];
			}
			EXPECT_TRUE(mixed) << "a brick of one material kept its storage";
		}
		EXPECT_TRUE(std::ranges::equal(macros, volume.macros()));
		EXPECT_EQ(stored, volume.live_bricks());
	}
}

TEST(BrickVolume, RoundsUpToWholeMacroCells)
{
	const BrickVolume volume{ { 5, 1, 8 } };
	EXPECT_EQ(volume.size_in_bricks(), glm::ivec3(8, 4, 8));
	EXPECT_EQ(volume.size(), glm::ivec3(64, 32, 64));
}

TEST(BrickVolume, OutsideIsEmptyAndIgnoresWrites)
{
	BrickVolume volume{ { 4, 4, 4 } };
	volume.set({ -1, 0, 0 }, 3);
	volume.set({ 32, 0, 0 }, 3);
	EXPECT_EQ(volume.get({ -1, 0, 0 }), 0);
	EXPECT_EQ(volume.get({ 32, 0, 0 }), 0);
	EXPECT_TRUE(volume.dirty().empty());
}

TEST(BrickVolume, RandomEditsMatchAPlainMap)
{
	BrickVolume volume{ { 4, 4, 4 } };
	std::map<std::tuple<int, int, int>, MaterialId> expected;
	std::mt19937 random{ 7 };
	const auto below{ [&random](int n) { return static_cast<int>(random() % static_cast<unsigned>(n)); } };
	for (int i{}; i < 400; ++i)
	{
		const auto material{ static_cast<MaterialId>(below(4)) };
		glm::ivec3 low{};
		low.x = below(36) - 2;
		low.y = below(36) - 2;
		low.z = below(36) - 2;
		glm::ivec3 high{ low + 1 };
		if (i % 4 == 0) high = low + 1 + below(20);
		if (high == low + 1) volume.set(low, material);
		else volume.fill(low, high, material);
		for (int y{ low.y }; y < high.y; ++y) for (int z{ low.z }; z < high.z; ++z) for (int x{ low.x }; x < high.x; ++x)
			if (volume.contains({ x, y, z })) expected[{ x, y, z }] = material;
	}
	for (const auto& [at, material] : expected)
		ASSERT_EQ(volume.get({ std::get<0>(at), std::get<1>(at), std::get<2>(at) }), material);
	expect_consistent(volume);
}

TEST(BrickVolume, WholeBricksCostNoStorage)
{
	BrickVolume volume{ { 4, 4, 4 } };
	volume.fill({ 0, 0, 0 }, { 32, 16, 32 }, 5);
	EXPECT_EQ(volume.live_bricks(), 0u);
	volume.set({ 3, 3, 3 }, 0);
	EXPECT_EQ(volume.live_bricks(), 1u);
	EXPECT_EQ(volume.get({ 3, 3, 3 }), 0);
	EXPECT_EQ(volume.get({ 4, 3, 3 }), 5);
	volume.set({ 3, 3, 3 }, 5);
	EXPECT_EQ(volume.live_bricks(), 0u);
	expect_consistent(volume);
}

TEST(BrickVolume, HashIsOfTheContentNotItsHistory)
{
	BrickVolume a{ { 4, 4, 4 } }, b{ { 4, 4, 4 } };
	a.fill({ 2, 2, 2 }, { 20, 9, 20 }, 2);
	a.set({ 30, 30, 30 }, 1);
	b.set({ 30, 30, 30 }, 1);
	b.fill({ 0, 0, 0 }, { 25, 25, 25 }, 7);
	b.fill({ 0, 0, 0 }, { 25, 25, 25 }, 0);
	b.fill({ 2, 2, 2 }, { 20, 9, 20 }, 2);
	EXPECT_EQ(a.content_hash(), b.content_hash());
	b.set({ 2, 2, 2 }, 3);
	EXPECT_NE(a.content_hash(), b.content_hash());
}

TEST(BrickVolume, CarveRemovesABallAndReportsIt)
{
	BrickVolume volume{ { 4, 4, 4 } };
	volume.fill({ 0, 0, 0 }, { 32, 32, 32 }, 1);
	std::vector<ax::microvoxel::RemovedVoxel> removed;
	const auto count{ volume.carve(glm::ivec3{ 16 * 256 }, 5 * 256, 100, flat_hardness(0), &removed) };
	EXPECT_EQ(count, removed.size());
	EXPECT_NEAR(static_cast<double>(count), 4.0 / 3.0 * 3.14159 * 125.0, 30.0);
	for (const auto& voxel : removed) EXPECT_EQ(volume.get(voxel.position), 0);
	EXPECT_EQ(volume.get({ 16, 22, 16 }), 1);
	expect_consistent(volume);
}

TEST(BrickVolume, HarderMaterialsBreakLess)
{
	const auto carved{ [](std::uint8_t hardness)
	{
		BrickVolume volume{ { 4, 4, 4 } };
		volume.fill({ 0, 0, 0 }, { 32, 32, 32 }, 1);
		return volume.carve(glm::ivec3{ 16 * 256 }, 8 * 256, 100, flat_hardness(hardness));
	} };
	EXPECT_GT(carved(10), carved(50));
	EXPECT_GT(carved(50), 0u);
	EXPECT_EQ(carved(101), 0u);
	EXPECT_EQ(carved(255), 0u);
}

TEST(BrickVolume, ListsEachChangedBrickOnce)
{
	BrickVolume volume{ { 4, 4, 4 } };
	volume.set({ 1, 1, 1 }, 1);
	volume.set({ 2, 1, 1 }, 1);
	volume.set({ 9, 1, 1 }, 1);
	EXPECT_EQ(volume.dirty().size(), 2u);
	volume.clear_dirty();
	volume.set({ 1, 1, 1 }, 1); // no change
	EXPECT_TRUE(volume.dirty().empty());
	volume.set({ 1, 1, 1 }, 0);
	EXPECT_EQ(volume.dirty().size(), 1u);
}