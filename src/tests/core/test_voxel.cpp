#include <gtest/gtest.h>

#include "axeng/core/fixed/random.h"
#include "axeng/core/voxel/voxel_chunk.h"
#include "axeng/core/voxel/voxel_downsample.h"
#include "axeng/core/voxel/voxel_mesher.h"

#include <algorithm>
#include <memory>

using namespace ax::voxel;

namespace
{
	// Block 1 opaque stone, 2 opaque dirt, 3 water (translucent group 1), 4 glass (group 2).
	std::vector<BlockAppearance> appearances()
	{
		std::vector<BlockAppearance> out(5);
		out[1] = { .layers = { 1, 1, 1, 1, 1, 1 }, .visible = true, .opaque = true };
		out[2] = { .layers = { 2, 2, 3, 2, 2, 2 }, .visible = true, .opaque = true };
		out[3] = { .layers = { 4, 4, 4, 4, 4, 4 }, .visible = true, .opaque = false, .translucentGroup = 1 };
		out[4] = { .layers = { 5, 5, 5, 5, 5, 5 }, .visible = true, .opaque = false, .translucentGroup = 2 };
		return out;
	}

	VoxelMesh mesh_alone(const VoxelChunk& chunk)
	{
		std::array<const VoxelChunk*, 27> chunks{};
		chunks[13] = &chunk;
		auto padded{ std::make_unique<PaddedBlocks>() };
		gather_padded(chunks, *padded);
		const auto look{ appearances() };
		VoxelMesh mesh{};
		mesh_chunk(*padded, look, mesh);
		return mesh;
	}
}

TEST(VoxelChunk, SetGetAndPaletteGrowth)
{
	VoxelChunk chunk{};
	EXPECT_TRUE(chunk.empty());
	ax::fixed::Pcg32 rng{ 7 };
	std::vector<BlockId> expected(chunk_volume, empty_block);
	for (int i{}; i < 20'000; ++i)
	{
		const auto index{ static_cast<int>(rng.below(chunk_volume)) };
		const auto block{ static_cast<BlockId>(rng.below(300)) };
		const auto previous{ chunk.set_index(index, block) };
		EXPECT_EQ(previous, expected[static_cast<std::size_t>(index)]);
		expected[static_cast<std::size_t>(index)] = block;
	}
	std::int32_t solid{};
	for (int index{}; index < chunk_volume; ++index)
	{
		EXPECT_EQ(chunk.get_index(index), expected[static_cast<std::size_t>(index)]);
		solid += expected[static_cast<std::size_t>(index)] != empty_block ? 1 : 0;
	}
	EXPECT_EQ(chunk.solid_count(), solid);
}

TEST(VoxelChunk, HashDependsOnlyOnContents)
{
	VoxelChunk a{}, b{};
	a.set(1, 2, 3, 5);
	a.set(4, 5, 6, 9);
	a.set(1, 2, 3, 7);
	b.set(4, 5, 6, 9);
	b.set(1, 2, 3, 7);
	EXPECT_EQ(a.content_hash(), b.content_hash());
	EXPECT_EQ(a, b);
	a.compact();
	EXPECT_EQ(a.content_hash(), b.content_hash());
	b.set(1, 2, 3, empty_block);
	EXPECT_NE(a.content_hash(), b.content_hash());
	// Filling and clearing come back to the empty chunk's hash.
	VoxelChunk c{ 3 };
	c.fill(empty_block);
	EXPECT_EQ(c.content_hash(), VoxelChunk{}.content_hash());
	VoxelChunk d{};
	for (int index{}; index < chunk_volume; ++index) d.set_index(index, 3);
	EXPECT_EQ(d.content_hash(), VoxelChunk{ 3 }.content_hash());
}

TEST(VoxelChunk, CompactShrinksToUniform)
{
	VoxelChunk chunk{};
	chunk.set(0, 0, 0, 4);
	chunk.set(0, 0, 0, empty_block);
	EXPECT_FALSE(chunk.uniform());
	chunk.compact();
	EXPECT_TRUE(chunk.uniform());
	EXPECT_TRUE(chunk.empty());
}

TEST(VoxelChunk, SerialisationRoundTrips)
{
	ax::fixed::Pcg32 rng{ 11 };
	for (int blocks : { 1, 2, 3, 17, 300 })
	{
		VoxelChunk chunk{};
		for (int i{}; i < 5000; ++i)
		{
			const auto index{ static_cast<int>(rng.below(chunk_volume)) };
			chunk.set_index(index, static_cast<BlockId>(rng.below(static_cast<std::uint32_t>(blocks))));
		}
		std::vector<std::uint8_t> bytes{};
		chunk.write(bytes);
		VoxelChunk back{};
		std::size_t offset{};
		ASSERT_TRUE(back.read(bytes, offset));
		EXPECT_EQ(offset, bytes.size());
		EXPECT_EQ(back, chunk);
		// Writing again gives the same bytes.
		std::vector<std::uint8_t> again{};
		back.write(again);
		EXPECT_EQ(again, bytes);
	}
}

TEST(VoxelChunk, MalformedDataIsRefused)
{
	VoxelChunk chunk{};
	chunk.set(3, 3, 3, 2);
	std::vector<std::uint8_t> bytes{};
	chunk.write(bytes);
	for (std::size_t cut{}; cut < bytes.size(); cut += 97)
	{
		VoxelChunk back{ 5 };
		std::size_t offset{};
		EXPECT_FALSE(back.read(std::span{ bytes }.first(cut), offset));
		EXPECT_TRUE(back.empty());
	}
	// An index past the palette.
	VoxelChunk two{};
	two.set(0, 0, 0, 1);
	two.set(1, 0, 0, 2);
	std::vector<std::uint8_t> three{};
	two.write(three);
	three[three.size() - 1] = 0xFF;
	VoxelChunk back{};
	std::size_t offset{};
	EXPECT_FALSE(back.read(three, offset));
}

TEST(VoxelMesher, SingleBlockHasSixOpenFaces)
{
	VoxelChunk chunk{};
	chunk.set(4, 5, 6, 1);
	const auto mesh{ mesh_alone(chunk) };
	ASSERT_EQ(mesh.opaque.size(), 6u);
	EXPECT_TRUE(mesh.translucent.empty());
	for (const auto& quad : mesh.opaque)
	{
		EXPECT_EQ(quad.x(), 4);
		EXPECT_EQ(quad.y(), 5);
		EXPECT_EQ(quad.z(), 6);
		EXPECT_EQ(quad.width(), 1);
		EXPECT_EQ(quad.height(), 1);
		EXPECT_EQ(quad.ambient(), 0xFF);
		EXPECT_EQ(quad.layer(), 1);
	}
}

TEST(VoxelMesher, FullChunkMergesToSixQuads)
{
	const auto mesh{ mesh_alone(VoxelChunk{ 1 }) };
	ASSERT_EQ(mesh.opaque.size(), 6u);
	for (const auto& quad : mesh.opaque)
	{
		EXPECT_EQ(quad.width(), chunk_size);
		EXPECT_EQ(quad.height(), chunk_size);
	}
}

TEST(VoxelMesher, NeighboursHideFacesAndCastOcclusion)
{
	// A 3x3 floor with one block standing on its centre.
	VoxelChunk chunk{};
	for (int x{}; x < 3; ++x)
		for (int z{}; z < 3; ++z)
			chunk.set(x, 0, z, 1);
	chunk.set(1, 1, 1, 2);
	const auto mesh{ mesh_alone(chunk) };
	int topFaces{}, darkened{};
	for (const auto& quad : mesh.opaque)
	{
		if (quad.face() != Face::PosY || quad.y() != 0) continue;
		topFaces += quad.width() * quad.height();
		if (quad.ambient() != 0xFF) ++darkened;
	}
	// The centre's top is covered; the eight others are all next to the standing block.
	EXPECT_EQ(topFaces, 8);
	EXPECT_GT(darkened, 0);
	// The standing block uses its top layer upwards.
	bool sawTop{ false };
	for (const auto& quad : mesh.opaque)
		if (quad.face() == Face::PosY && quad.y() == 1)
		{
			EXPECT_EQ(quad.layer(), 3);
			sawTop = true;
		}
	EXPECT_TRUE(sawTop);
}

TEST(VoxelMesher, TranslucentGroupsHideInnerFaces)
{
	VoxelChunk chunk{};
	chunk.set(0, 0, 0, 3);
	chunk.set(1, 0, 0, 3);
	chunk.set(2, 0, 0, 4);
	const auto mesh{ mesh_alone(chunk) };
	EXPECT_TRUE(mesh.opaque.empty());
	int waterGlass{}, waterWater{};
	for (const auto& quad : mesh.translucent)
	{
		if (quad.face() == Face::PosX && quad.x() == 1) ++waterGlass;
		if (quad.face() == Face::PosX && quad.x() == 0) ++waterWater;
	}
	EXPECT_EQ(waterGlass, 1);
	EXPECT_EQ(waterWater, 0);
}

TEST(VoxelMesher, LiquidSurfacesSlopeEvenlyBetweenLevels)
{
	// One liquid (group 1) at three levels: block 3 full, 5 half, 6 a quarter.
	auto look{ appearances() };
	look.resize(7);
	look[3].liquid = true;
	look[5] = look[3];
	look[5].topHeight = 8;
	look[6] = look[3];
	look[6].topHeight = 4;
	VoxelChunk chunk{};
	chunk.set(0, 0, 0, 3);	// full, half, quarter in a row along x
	chunk.set(1, 0, 0, 5);
	chunk.set(2, 0, 0, 6);
	chunk.set(4, 0, 4, 5);	// half on its own under stone: its top still shows
	chunk.set(4, 1, 4, 1);
	chunk.set(6, 0, 6, 5);	// half under more of the liquid: whole, nothing lowered
	chunk.set(6, 1, 6, 3);
	std::array<const VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<PaddedBlocks>() };
	gather_padded(chunks, *padded);
	VoxelMesh mesh{};
	mesh_chunk(*padded, look, mesh);
	const auto find{ [&mesh](int x, int y, int z, Face face) -> const VoxelQuad*
	{
		for (const auto& quad : mesh.translucent)
			if (quad.x() == x && quad.y() == y && quad.z() == z && quad.face() == face) return &quad;
		return nullptr;
	} };
	// Every lowered face is a single voxel.
	for (const auto& quad : mesh.translucent)
		if (quad.lowered())
		{
			EXPECT_EQ(quad.width(), 1);
			EXPECT_EQ(quad.height(), 1);
			EXPECT_EQ(quad.sway(), VoxelSway::None);
		}
	// No faces between the levels: the surface is continuous.
	EXPECT_EQ(find(0, 0, 0, Face::PosX), nullptr);
	EXPECT_EQ(find(1, 0, 0, Face::NegX), nullptr);
	EXPECT_EQ(find(1, 0, 0, Face::PosX), nullptr);
	// The half block's top: corners (in z, x order for a top face) at its edge with the full block average 16 and 8, at
	// its edge with the quarter block 8 and 4: 4 and 10 sixteenths down, stored in fifteenths: 4 and 9.
	const auto* half{ find(1, 0, 0, Face::PosY) };
	ASSERT_NE(half, nullptr);
	EXPECT_TRUE(half->lowered());
	EXPECT_EQ(half->inset(0), 4);
	EXPECT_EQ(half->inset(1), 4);
	EXPECT_EQ(half->inset(2), 9);
	EXPECT_EQ(half->inset(3), 9);
	// The full block slopes down to meet it, and its far edge stays whole.
	const auto* full{ find(0, 0, 0, Face::PosY) };
	ASSERT_NE(full, nullptr);
	EXPECT_EQ(full->inset(0), 0);
	EXPECT_EQ(full->inset(2), 4);
	// A side (towards -z, corners in x, y order) is lowered only along its top edge, matching the top.
	const auto* side{ find(1, 0, 0, Face::NegZ) };
	ASSERT_NE(side, nullptr);
	EXPECT_EQ(side->inset(0), 0);
	EXPECT_EQ(side->inset(1), 0);
	EXPECT_EQ(side->inset(2), 9);
	EXPECT_EQ(side->inset(3), 4);
	// Under stone the lowered top shows; under more liquid the block is whole and its top hidden.
	const auto* covered{ find(4, 0, 4, Face::PosY) };
	ASSERT_NE(covered, nullptr);
	EXPECT_EQ(covered->inset(0), 8);
	EXPECT_EQ(find(6, 0, 6, Face::PosY), nullptr);
	const auto* whole{ find(6, 0, 6, Face::PosX) };
	ASSERT_NE(whole, nullptr);
	EXPECT_FALSE(whole->lowered());
}

TEST(VoxelMesher, LiquidRunningOffAnEdgeMeetsTheLowerSurface)
{
	// A quarter-full sheet of liquid (block 6) on stone at y 1, beside an empty cell over a full block of it (block 3).
	auto look{ appearances() };
	look.resize(7);
	look[3].liquid = true;
	look[6] = look[3];
	look[6].topHeight = 4;
	VoxelChunk chunk{};
	chunk.set(1, 0, 1, 1);
	chunk.set(1, 1, 1, 6);
	chunk.set(2, 0, 1, 3);
	std::array<const VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<PaddedBlocks>() };
	gather_padded(chunks, *padded);
	VoxelMesh mesh{};
	mesh_chunk(*padded, look, mesh);
	const VoxelQuad* top{};
	for (const auto& quad : mesh.translucent)
	{
		// The sheet's side over the drop comes right down to nothing, so it is left out.
		EXPECT_FALSE(quad.x() == 1 && quad.y() == 1 && quad.z() == 1 && quad.face() == Face::PosX);
		if (quad.x() == 1 && quad.y() == 1 && quad.z() == 1 && quad.face() == Face::PosY) top = &quad;
	}
	// Its top slopes from its own level (a quarter: 12 sixteenths down, 11 fifteenths) right down at the drop. A top
	// face's corners run (z, x): corners 2 and 3 are at x + 1.
	ASSERT_NE(top, nullptr);
	EXPECT_EQ(top->inset(0), 11);
	EXPECT_EQ(top->inset(1), 11);
	EXPECT_EQ(top->inset(2), 15);
	EXPECT_EQ(top->inset(3), 15);
}

TEST(VoxelMesher, LiquidUnderAFlattenedFilmStillShowsItsTop)
{
	// A row of full liquid (block 3) with a quarter-full film (block 6) on its middle, empty on either side of the film:
	// the film comes right down at every corner and draws nothing, so the liquid under it must draw its own top.
	auto look{ appearances() };
	look.resize(7);
	look[3].liquid = true;
	look[6] = look[3];
	look[6].topHeight = 4;
	VoxelChunk chunk{};
	for (int x{ 1 }; x <= 3; ++x)
		for (int z{ 1 }; z <= 3; ++z) chunk.set(x, 0, z, 3);
	chunk.set(2, 1, 2, 6);
	std::array<const VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<PaddedBlocks>() };
	gather_padded(chunks, *padded);
	VoxelMesh mesh{};
	mesh_chunk(*padded, look, mesh);
	int filmFaces{}, tops{};
	for (const auto& quad : mesh.translucent)
	{
		if (quad.y() == 1) ++filmFaces;
		// A top face spans z (its width) and x (its height) from its minimum voxel.
		if (quad.face() == Face::PosY && quad.y() == 0 && quad.z() <= 2 && 2 < quad.z() + quad.width() && quad.x() <= 2
			&& 2 < quad.x() + quad.height())
			++tops;
	}
	EXPECT_EQ(filmFaces, 0);
	EXPECT_EQ(tops, 1);
}

TEST(VoxelQuad, LoweredCornersRoundTrip)
{
	const auto quad{ VoxelQuad::pack_lowered(31, 2, 17, Face::PosY, 0x9C, 4321, 0xF3A1) };
	EXPECT_TRUE(quad.lowered());
	EXPECT_EQ(quad.x(), 31);
	EXPECT_EQ(quad.y(), 2);
	EXPECT_EQ(quad.z(), 17);
	EXPECT_EQ(quad.face(), Face::PosY);
	EXPECT_EQ(quad.ambient(), 0x9C);
	EXPECT_EQ(quad.layer(), 4321);
	EXPECT_EQ(quad.width(), 1);
	EXPECT_EQ(quad.height(), 1);
	EXPECT_EQ(quad.inset(0), 0x1);
	EXPECT_EQ(quad.inset(1), 0xA);
	EXPECT_EQ(quad.inset(2), 0x3);
	EXPECT_EQ(quad.inset(3), 0xF);
	EXPECT_FALSE(VoxelQuad::pack(1, 2, 3, 4, 5, Face::NegX, 0, 1, VoxelSway::Tip).lowered());
}

TEST(VoxelMesher, CutoutFacesGoWithTheOpaqueOnes)
{
	auto look{ appearances() };
	look[4].cutout = true;	// glass as a cut-out (like leaves)
	VoxelChunk chunk{};
	chunk.set(0, 0, 0, 4);
	chunk.set(1, 0, 0, 4);
	chunk.set(2, 0, 0, 1);
	std::array<const VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<PaddedBlocks>() };
	gather_padded(chunks, *padded);
	VoxelMesh mesh{};
	mesh_chunk(*padded, look, mesh);
	EXPECT_TRUE(mesh.translucent.empty());
	// No face between the two cut-out blocks, but the stone still shows its face towards them.
	int between{}, stoneTowards{};
	for (const auto& quad : mesh.opaque)
	{
		if (quad.face() == Face::PosX && quad.x() == 0) ++between;
		if (quad.face() == Face::NegX && quad.x() == 2) ++stoneTowards;
	}
	EXPECT_EQ(between, 0);
	EXPECT_EQ(stoneTowards, 1);
}

TEST(VoxelMesher, CrossBlocksEmitFourUnmergedQuads)
{
	auto look{ appearances() };
	look.resize(6);
	look[5] = { .layers = { 7, 7, 7, 7, 7, 7 }, .visible = true, .cutout = true, .shape = VoxelShape::Cross, .sway = VoxelSway::Tip };
	VoxelChunk chunk{};
	chunk.set(3, 0, 3, 5);
	chunk.set(4, 0, 3, 5);
	chunk.set(3, 0, 4, 1);	// stone beside them hides nothing of them
	std::array<const VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<PaddedBlocks>() };
	gather_padded(chunks, *padded);
	VoxelMesh mesh{};
	mesh_chunk(*padded, look, mesh);
	EXPECT_TRUE(mesh.translucent.empty());
	int planesA{}, planesB{}, flippedCount{}, crossCount{};
	for (const auto& quad : mesh.opaque)
	{
		if (quad.face() != Face::CrossA && quad.face() != Face::CrossB) continue;
		++crossCount;
		(quad.face() == Face::CrossA ? planesA : planesB) += 1;
		flippedCount += quad.flipped() ? 1 : 0;
		EXPECT_EQ(quad.width(), 1);
		EXPECT_EQ(quad.height(), 1);
		EXPECT_EQ(quad.layer(), 7);
		EXPECT_EQ(quad.sway(), VoxelSway::Tip);
	}
	EXPECT_EQ(crossCount, 8);
	EXPECT_EQ(planesA, 4);
	EXPECT_EQ(planesB, 4);
	EXPECT_EQ(flippedCount, 4);
	// The stone still shows its face towards the cross block: it is not an occluder.
	int stoneTowards{};
	for (const auto& quad : mesh.opaque)
		if (quad.face() == Face::NegZ && quad.x() == 3 && quad.z() == 4) ++stoneTowards;
	EXPECT_EQ(stoneTowards, 1);
}

TEST(VoxelMesher, SwayingFacesNeverMerge)
{
	auto look{ appearances() };
	look[1].sway = VoxelSway::Canopy;
	VoxelChunk chunk{};
	for (int x{}; x < 4; ++x)
		for (int z{}; z < 4; ++z) chunk.set(x, 0, z, 1);
	std::array<const VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<PaddedBlocks>() };
	gather_padded(chunks, *padded);
	VoxelMesh mesh{};
	mesh_chunk(*padded, look, mesh);
	for (const auto& quad : mesh.opaque)
	{
		EXPECT_EQ(quad.width(), 1);
		EXPECT_EQ(quad.height(), 1);
		EXPECT_EQ(quad.sway(), VoxelSway::Canopy);
	}
	// The same blocks without sway merge into one top face.
	look[1].sway = VoxelSway::None;
	mesh_chunk(*padded, look, mesh);
	EXPECT_LT(mesh.opaque.size(), 8u);
}

TEST(VoxelQuad, SwayAndFlipBitsRoundTrip)
{
	for (const auto sway : { VoxelSway::None, VoxelSway::Tip, VoxelSway::Canopy })
		for (const bool flipped : { false, true })
		{
			const auto quad{ VoxelQuad::pack(5, 6, 7, 1, 1, Face::CrossB, 0xAB, 0xBEEF, sway, flipped) };
			EXPECT_EQ(quad.sway(), sway);
			EXPECT_EQ(quad.flipped(), flipped);
			EXPECT_EQ(quad.layer(), 0xBEEF);
			EXPECT_EQ(quad.ambient(), 0xAB);
			EXPECT_EQ(quad.face(), Face::CrossB);
			EXPECT_EQ(quad.x(), 5);
			EXPECT_EQ(quad.z(), 7);
		}
}

TEST(VoxelMesher, NeighbourChunksHideBorderFaces)
{
	VoxelChunk chunk{ 1 }, east{ 1 };
	std::array<const VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	chunks[14] = &east;	// +X
	auto padded{ std::make_unique<PaddedBlocks>() };
	gather_padded(chunks, *padded);
	const auto look{ appearances() };
	VoxelMesh mesh{};
	mesh_chunk(*padded, look, mesh);
	EXPECT_EQ(mesh.opaque.size(), 5u);
	for (const auto& quad : mesh.opaque)
		EXPECT_NE(quad.face(), Face::PosX);
}

TEST(VoxelMesher, Deterministic)
{
	VoxelChunk chunk{};
	ax::fixed::Pcg32 rng{ 3 };
	for (int i{}; i < 8000; ++i)
		chunk.set_index(static_cast<int>(rng.below(chunk_volume)), static_cast<BlockId>(rng.below(5)));
	const auto a{ mesh_alone(chunk) }, b{ mesh_alone(chunk) };
	EXPECT_EQ(a.opaque, b.opaque);
	EXPECT_EQ(a.translucent, b.translucent);
	std::uint64_t hash{ ax::fixed::fnv_basis };
	hash = ax::fixed::fnv(hash, a.opaque.data(), a.opaque.size() * sizeof(VoxelQuad));
	hash = ax::fixed::fnv(hash, a.translucent.data(), a.translucent.size() * sizeof(VoxelQuad));
	EXPECT_NE(hash, ax::fixed::fnv_basis);
}

TEST(VoxelMesher, LightIsAveragedRoundEachCorner)
{
	VoxelChunk chunk{};
	chunk.set(4, 5, 6, 1);
	std::array<const VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<PaddedBlocks>() };
	gather_padded(chunks, *padded);
	const auto look{ appearances() };
	// Open sky everywhere, and a red light in the voxel just above the block.
	auto light{ std::make_unique<PaddedLight>() };
	light->fill(open_sky_light);
	(*light)[static_cast<std::size_t>(padded_index(4, 6, 6))] = voxel_light(15, 0, 0, 15);
	VoxelMesh mesh{};
	mesh_chunk(*padded, look, mesh, light.get());
	ASSERT_EQ(mesh.opaque.size(), 6u);
	ASSERT_EQ(mesh.opaqueLight.size(), 6u);
	EXPECT_TRUE(mesh.lit());
	for (std::size_t index{}; index < mesh.opaque.size(); ++index)
	{
		const auto& quad{ mesh.opaque[index] };
		const auto& quadLight{ mesh.opaqueLight[index] };
		for (int corner{}; corner < 4; ++corner)
		{
			const auto value{ quadLight.corner(corner) };
			// Sky everywhere; the top face's corners each average the lit voxel with three dark ones (15 / 4, rounded).
			EXPECT_EQ(value >> 12, 15);
			EXPECT_EQ(value & 15, quad.face() == Face::PosY ? 4 : 0);
		}
	}

	// Without light there is none in the mesh.
	VoxelMesh unlit{};
	mesh_chunk(*padded, look, unlit);
	EXPECT_FALSE(unlit.lit());
	EXPECT_EQ(unlit.opaque, mesh.opaque);
}

TEST(VoxelMesher, FacesOnlyMergeWhereTheirLightMatches)
{
	const VoxelChunk chunk{ 1 };
	std::array<const VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<PaddedBlocks>() };
	gather_padded(chunks, *padded);
	const auto look{ appearances() };
	auto light{ std::make_unique<PaddedLight>() };
	light->fill(open_sky_light);
	VoxelMesh even{};
	mesh_chunk(*padded, look, even, light.get());
	// Uniform light merges as before: one quad a side.
	EXPECT_EQ(even.opaque.size(), 6u);
	// A light above the middle of the top splits the top face round it.
	(*light)[static_cast<std::size_t>(padded_index(16, chunk_size, 16))] = voxel_light(0, 0, 12, 15);
	VoxelMesh split{};
	mesh_chunk(*padded, look, split, light.get());
	EXPECT_GT(split.opaque.size(), 6u);
	EXPECT_EQ(split.opaque.size(), split.opaqueLight.size());
}

TEST(VoxelMesher, TracedLightDimsFarSidesAndCastsShadows)
{
	// A stone floor at y = 9, a red light at (10, 10, 10), and a 3-tall pillar at (13, 10..12, 10).
	VoxelChunk chunk{};
	for (int z{ 6 }; z <= 18; ++z)
		for (int x{ 6 }; x <= 18; ++x) chunk.set(x, 9, z, 1);
	for (int y{ 10 }; y <= 12; ++y) chunk.set(13, y, 10, 1);
	std::array<const VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<PaddedBlocks>() };
	gather_padded(chunks, *padded);
	const auto look{ appearances() };

	constexpr int margin{ 15 };
	constexpr int side{ chunk_size + 2 * margin };
	std::vector<std::uint8_t> occluders(static_cast<std::size_t>(side * side * side), 0);
	const auto occIndex{ [&](int x, int y, int z)
	{
		return static_cast<std::size_t>(((y + margin) * side + (z + margin)) * side + (x + margin));
	} };
	for (int y{}; y < chunk_size; ++y)
		for (int z{}; z < chunk_size; ++z)
			for (int x{}; x < chunk_size; ++x)
				if (chunk.get(x, y, z) != empty_block) occluders[occIndex(x, y, z)] = 1;

	// Flood-filled ambient field (simplified Manhattan falloff) with full sky light.
	auto flood{ std::make_unique<PaddedLight>() };
	for (int y{ -1 }; y <= chunk_size; ++y)
		for (int z{ -1 }; z <= chunk_size; ++z)
			for (int x{ -1 }; x <= chunk_size; ++x)
			{
				const int level{ std::max(14 - (std::abs(x - 10) + std::abs(y - 10) + std::abs(z - 10)), 0) };
				(*flood)[static_cast<std::size_t>(padded_index(x, y, z))] = voxel_light(level, 0, 0, 15);
			}

	const std::array<LightSource, 1> sources{ LightSource{ .x = 10, .y = 10, .z = 10, .red = 14, .green = 0, .blue = 0 } };
	const TracedLight traced{ .sources = sources, .occluders = occluders, .margin = margin, .ambient = 0.12f };
	VoxelMesh plain{}, lit{}, emptySources{};
	mesh_chunk(*padded, look, plain, flood.get());
	mesh_chunk(*padded, look, lit, *flood, traced);
	mesh_chunk(*padded, look, emptySources, *flood, TracedLight{ .occluders = occluders, .margin = margin, .ambient = 0.12f });
	// With no sources, traced meshing falls back to the flood-filled light unchanged.
	EXPECT_EQ(emptySources.opaque, plain.opaque);
	EXPECT_EQ(emptySources.opaqueLight, plain.opaqueLight);

	// Helper: average red level of the quad covering (x, y, z) on `face`.
	const auto redAt{ [&](const VoxelMesh& mesh, int x, int y, int z, Face face)
	{
		for (std::size_t i{}; i < mesh.opaque.size(); ++i)
		{
			const auto& q{ mesh.opaque[i] };
			if (q.face() != face) continue;
			const int d{ static_cast<int>(face) / 2 };
			const int u{ (d + 1) % 3 }, v{ (d + 2) % 3 };
			const int p[3]{ x, y, z };
			const int qp[3]{ q.x(), q.y(), q.z() };
			if (p[d] != qp[d]) continue;
			if (p[u] < qp[u] || p[u] >= qp[u] + q.width()) continue;
			if (p[v] < qp[v] || p[v] >= qp[v] + q.height()) continue;
			int sum{};
			for (int k{}; k < 4; ++k) sum += mesh.opaqueLight[i].corner(k) & 15;
			return sum / 4;
		}
		return -1;
	} };

	// Pillar's -X face looks at the light (bright); its +X far side and +Z side face away (only ambient bounce).
	const int pillarFront{ redAt(lit, 13, 10, 10, Face::NegX) };
	const int pillarBack{ redAt(lit, 13, 10, 10, Face::PosX) };
	const int pillarSide{ redAt(lit, 13, 10, 10, Face::PosZ) };
	EXPECT_GE(pillarFront, 10);
	EXPECT_GT(pillarBack, 0);
	EXPECT_LE(pillarBack, 4);
	EXPECT_LE(pillarSide, 4);

	// Floor behind the pillar at (15, 9, 10) is in shadow, dimmer than the open floor at (10, 9, 15) at the same
	// distance from the light (its corners touch the lit air beside the 1-wide pillar, so the penumbra stays soft).
	const int floorShadowed{ redAt(lit, 15, 9, 10, Face::PosY) };
	const int floorOpen{ redAt(lit, 10, 9, 15, Face::PosY) };
	EXPECT_GE(floorOpen, floorShadowed + 2);

	// Sky light is untouched.
	for (const auto& quadLight : lit.opaqueLight) EXPECT_EQ(quadLight.corner(0) >> 12, 15);
}

TEST(VoxelMesher, TracedLightKeepsOppositeColouredLightsSeparate)
{
	// A single block at (10, 10, 10) with a red light on -X and a blue light on +X.
	VoxelChunk chunk{};
	chunk.set(10, 10, 10, 1);
	std::array<const VoxelChunk*, 27> chunks{};
	chunks[13] = &chunk;
	auto padded{ std::make_unique<PaddedBlocks>() };
	gather_padded(chunks, *padded);
	const auto look{ appearances() };

	constexpr int margin{ 15 };
	constexpr int side{ chunk_size + 2 * margin };
	std::vector<std::uint8_t> occluders(static_cast<std::size_t>(side * side * side), 0);
	occluders[static_cast<std::size_t>(((10 + margin) * side + (10 + margin)) * side + (10 + margin))] = 1;
	auto flood{ std::make_unique<PaddedLight>() };
	flood->fill(voxel_light(10, 0, 10, 15));

	const std::array<LightSource, 2> sources{
		LightSource{ .x = 7, .y = 10, .z = 10, .red = 14, .green = 0, .blue = 0 },
		LightSource{ .x = 13, .y = 10, .z = 10, .red = 0, .green = 0, .blue = 14 },
	};
	VoxelMesh lit{};
	mesh_chunk(*padded, look, lit, *flood, { .sources = sources, .occluders = occluders, .margin = margin, .ambient = 0.0f });
	const auto channel{ [&](Face face, int shift)
	{
		for (std::size_t i{}; i < lit.opaque.size(); ++i)
			if (lit.opaque[i].face() == face) return (lit.opaqueLight[i].corner(0) >> shift) & 15;
		return -1;
	} };
	// -X face sees only red; +X face sees only blue.
	EXPECT_GE(channel(Face::NegX, 0), 10);
	EXPECT_EQ(channel(Face::NegX, 8), 0);
	EXPECT_GE(channel(Face::PosX, 8), 10);
	EXPECT_EQ(channel(Face::PosX, 0), 0);
}

namespace
{
	// Blocks 1 and 2 count, 3 does not.
	constexpr std::array<std::uint8_t, 4> s_counted{ 0, 1, 1, 0 };
}

TEST(VoxelDownsample, CubesTakeTheirCommonestCountedBlock)
{
	VoxelChunk chunk{};
	// The first 4x4x4 cube: 40 of stone (1), 20 of dirt (2), 4 of an uncounted block (3).
	int n{};
	for (int y{}; y < 4; ++y)
		for (int z{}; z < 4; ++z)
			for (int x{}; x < 4; ++x, ++n) chunk.set(x, y, z, n < 40 ? 1 : (n < 60 ? 2 : 3));
	// The next cube along x: only 3 of dirt, under the threshold.
	chunk.set(4, 0, 0, 2);
	chunk.set(5, 0, 0, 2);
	chunk.set(6, 0, 0, 2);
	const auto coarse{ downsample(chunk, 4, s_counted, 8) };
	ASSERT_EQ(coarse.size(), 8u * 8u * 8u);
	EXPECT_EQ(coarse[static_cast<std::size_t>(coarse_index(0, 0, 0, 8))], 1);
	EXPECT_EQ(coarse[static_cast<std::size_t>(coarse_index(1, 0, 0, 8))], empty_block);
	EXPECT_EQ(std::count(coarse.begin(), coarse.end(), empty_block), 8 * 8 * 8 - 1);
	// The same chunk always gives the same result, at every factor.
	for (const int factor : { 2, 4, 8, 16, 32 }) EXPECT_EQ(downsample(chunk, factor, s_counted, 1), downsample(chunk, factor, s_counted, 1));
}

TEST(VoxelDownsample, WeightsLetSmallBlocksWin)
{
	VoxelChunk chunk{};
	// A 4x4x4 cube of stone (1) with two voxels of a light (2) in it: plain, stone wins; with the light weighing 40, it does.
	for (int y{}; y < 4; ++y)
		for (int z{}; z < 4; ++z)
			for (int x{}; x < 4; ++x) chunk.set(x, y, z, 1);
	chunk.set(1, 3, 1, 2);
	chunk.set(2, 3, 1, 2);
	EXPECT_EQ(downsample(chunk, 4, s_counted, 8)[0], 1);
	constexpr std::array<std::uint8_t, 4> weighted{ 0, 1, 40, 0 };
	EXPECT_EQ(downsample(chunk, 4, weighted, 8)[0], 2);
}

TEST(VoxelDownsample, UniformChunksAndThinColumns)
{
	const VoxelChunk full{ 2 };
	const auto whole{ downsample(full, 32, s_counted, 100) };
	ASSERT_EQ(whole.size(), 1u);
	EXPECT_EQ(whole[0], 2);
	EXPECT_EQ(downsample(VoxelChunk{ 3 }, 8, s_counted, 1)[0], empty_block);
	// A mast one voxel thick survives a factor of 2 with a threshold of 2, but not a factor of 8 with a layer's worth.
	VoxelChunk mast{};
	for (int y{}; y < chunk_size; ++y) mast.set(5, y, 5, 1);
	const auto fine{ downsample(mast, 2, s_counted, 2) };
	for (int y{}; y < chunk_size / 2; ++y) EXPECT_EQ(fine[static_cast<std::size_t>(coarse_index(2, y, 2, 16))], 1);
	const auto coarse{ downsample(mast, 8, s_counted, 8 * 8) };
	EXPECT_EQ(std::count(coarse.begin(), coarse.end(), empty_block), 4 * 4 * 4);
}
