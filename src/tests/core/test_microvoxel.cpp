#include <gtest/gtest.h>

#include "axeng/core/microvoxel/brick_volume.h"

#include <algorithm>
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

TEST(BrickVolume, CarveMatchesReferenceAcrossUniformAndMixedBricks)
{
	BrickVolume volume{ { 8, 8, 8 } };
	volume.fill({ 0, 0, 0 }, { 64, 16, 64 }, 3); // unbreakable floor
	volume.fill({ 0, 16, 0 }, { 64, 56, 64 }, 1); // uniform breakable
	for (int z{ 12 }; z < 52; z += 5) for (int x{ 12 }; x < 52; x += 5) volume.set({ x, 24, z }, 2);
	auto hardness{ flat_hardness(25) };
	hardness[2] = 75;
	hardness[3] = 255;

	std::vector<MaterialId> before(64 * 64 * 64);
	for (int y{}; y < 64; ++y) for (int z{}; z < 64; ++z) for (int x{}; x < 64; ++x)
		before[static_cast<std::size_t>(x + 64 * (z + 64 * y))] = volume.get({ x, y, z });

	const glm::ivec3 centre{ 31 * 256 + 90, 26 * 256 + 40, 33 * 256 + 170 };
	constexpr int radius{ 18 * 256 }, power{ 110 };
	std::vector<ax::microvoxel::RemovedVoxel> removed;
	const auto count{ volume.carve(centre, radius, power, hardness, &removed) };
	ASSERT_EQ(count, removed.size());
	expect_consistent(volume);

	const auto r2{ static_cast<std::int64_t>(radius) * radius };
	std::size_t expectedCount{};
	for (int y{}; y < 64; ++y) for (int z{}; z < 64; ++z) for (int x{}; x < 64; ++x)
	{
		const auto was{ before[static_cast<std::size_t>(x + 64 * (z + 64 * y))] };
		const std::int64_t dx{ x * 256 + 128 - centre.x }, dy{ y * 256 + 128 - centre.y }, dz{ z * 256 + 128 - centre.z };
		const auto d2{ dx * dx + dy * dy + dz * dz };
		const bool broken{ was != 0 && hardness[was] != 255 && d2 <= r2 && power * (r2 - d2) >= hardness[was] * r2 };
		ASSERT_EQ(volume.get({ x, y, z }), broken ? 0 : was);
		expectedCount += broken;
	}
	EXPECT_EQ(count, expectedCount);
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
TEST(BrickVolume, EachFollowerHasItsOwnListOfChanges)
{
	BrickVolume volume{ { 4, 4, 4 } };
	volume.set({ 1, 1, 1 }, 1);
	volume.clear_dirty(0);
	EXPECT_TRUE(volume.dirty(0).empty());
	EXPECT_EQ(volume.dirty(1).size(), 1u);
	volume.set({ 2, 1, 1 }, 1);
	EXPECT_EQ(volume.dirty(0).size(), 1u);
	EXPECT_EQ(volume.dirty(1).size(), 1u);
}

TEST(BrickVolume, WholeBricksReadBackAsWritten)
{
	BrickVolume volume{ { 4, 4, 4 } };
	std::array<MaterialId, BrickVolume::brick_voxels> written{}, read{};
	for (std::size_t i{}; i < written.size(); ++i) written[i] = static_cast<MaterialId>(i % 5);
	const auto index{ volume.brick_index({ 1, 2, 3 }) };
	EXPECT_EQ(volume.brick_at(index), glm::ivec3(1, 2, 3));
	volume.write_brick(index, written);
	volume.read_brick(index, read);
	EXPECT_EQ(read, written);
	EXPECT_EQ(volume.get({ 8 + 1, 16, 24 }), 1);
	const auto hash{ volume.brick_hash(index) };
	volume.clear_dirty();
	volume.write_brick(index, written);
	EXPECT_TRUE(volume.dirty().empty()) << "the same content is no change";
	volume.set({ 8, 16, 24 }, 9);
	EXPECT_NE(volume.brick_hash(index), hash);
	written.fill(6);
	volume.write_brick(index, written);
	EXPECT_EQ(volume.live_bricks(), 0u);
	written.fill(0);
	volume.write_brick(index, written);
	EXPECT_EQ(volume.brick_hash(index), 0u);
	expect_consistent(volume);
}

TEST(BrickVolume, ManyBricksAtOnceAreAsOneAfterAnother)
{
	std::mt19937 random{ 11 };
	BrickVolume one{ { 8, 8, 8 } }, many{ { 8, 8, 8 } };
	for (int turn{}; turn < 6; ++turn)
	{
		std::vector<int> indices{};
		std::vector<std::array<MaterialId, BrickVolume::brick_voxels>> materials{};
		for (int i{}; i < 512; ++i)
		{
			if (random() % 3 == 0) continue;
			// Some empty, some of one material, some mixed, and some as they were.
			auto& brick{ materials.emplace_back() };
			indices.push_back(i);
			const auto kind{ random() % 4 };
			if (kind == 3) one.read_brick(i, brick);
			else for (auto& voxel : brick) voxel = static_cast<MaterialId>(kind == 0 ? 0 : kind == 1 ? 7 : random() % 4);
		}
		one.clear_dirty();
		many.clear_dirty();
		for (std::size_t i{}; i < indices.size(); ++i) one.write_brick(indices[i], materials[i]);
		many.write_bricks(indices, materials, [](std::size_t count, const auto& body) { for (std::size_t from{}; from < count; from += 50) body(from, std::min(from + 50, count)); });
		EXPECT_EQ(one.content_hash(), many.content_hash());
		EXPECT_EQ(one.live_bricks(), many.live_bricks());
		EXPECT_TRUE(std::ranges::equal(one.dirty(), many.dirty())) << "in the same order";
		expect_consistent(many);
	}
}

TEST(BrickVolume, WrittenBricksKnowWhereTheyAreSolid)
{
	BrickVolume volume{ { 4, 4, 4 } };
	std::mt19937 random{ 7 };
	std::array<MaterialId, BrickVolume::brick_voxels> written{};
	// Over nothing, over one material and over each other, with every material there is.
	volume.fill({ 0, 0, 0 }, { 32, 8, 32 }, 255);
	for (int i{}; i < 400; ++i)
	{
		for (auto& one : written) one = random() % 3 == 0 ? static_cast<MaterialId>(0) : static_cast<MaterialId>(random() % 256);
		volume.write_brick(static_cast<int>(random() % volume.grid().size()), written);
	}
	expect_consistent(volume);
}

TEST(BrickVolume, SurvivesBeingWrittenAndRead)
{
	BrickVolume volume{ { 8, 4, 4 } };
	std::mt19937 random{ 3 };
	volume.fill({ 0, 0, 0 }, { 64, 9, 32 }, 4);
	for (int i{}; i < 3000; ++i)
	{
		const auto x{ random() % 64 };
		const auto y{ random() % 32 };
		const auto z{ random() % 32 };
		volume.set({ x, y, z }, static_cast<MaterialId>(random() % 6));
	}
	std::vector<std::uint8_t> bytes, again;
	volume.write(bytes);
	BrickVolume copy{ { 4, 4, 4 } };
	ASSERT_TRUE(copy.read(bytes));
	EXPECT_EQ(copy.size(), volume.size());
	EXPECT_EQ(copy.content_hash(), volume.content_hash());
	expect_consistent(copy);
	copy.write(again);
	EXPECT_EQ(again, bytes);

	const auto before{ copy.content_hash() };
	for (const std::size_t length : { std::size_t{ 0 }, std::size_t{ 11 }, bytes.size() / 2, bytes.size() - 1 })
		EXPECT_FALSE(copy.read(std::span{ bytes }.first(length)));
	auto longer{ bytes };
	longer.push_back(0);
	EXPECT_FALSE(copy.read(longer));
	EXPECT_EQ(copy.content_hash(), before) << "refused data changes nothing";
}