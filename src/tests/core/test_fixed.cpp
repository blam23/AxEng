#include <gtest/gtest.h>

#include "axeng/core/fixed/fixed.h"
#include "axeng/core/fixed/random.h"
#include "axeng/core/fixed/trig.h"
#include "axeng/core/fixed/vec.h"

#include <cmath>
#include <numbers>

// Functions are called through fx:: so <cmath>'s integer overloads of sin, atan2 and friends can't be picked instead.
namespace fx = ax::fixed;
using fx::Angle, fx::Fixed, fx::FQuat, fx::FTransform, fx::FVec3, fx::Pcg32, fx::angle_half, fx::angle_quarter, fx::degrees,
	fx::turns, fx::unit_one, fx::floor_div, fx::floor_mod, fx::isqrt, fx::fnv, fx::fnv_basis, fx::mix64, fx::normalise;
namespace detail = fx::detail;

namespace
{
	double unit(std::int64_t q30) { return static_cast<double>(q30) / static_cast<double>(unit_one); }
	double radians(Angle angle) { return static_cast<double>(angle) / 4294967296.0 * 2.0 * std::numbers::pi; }
	std::int64_t angle_distance(Angle a, Angle b) { const auto d{ static_cast<std::int32_t>(a - b) }; return d < 0 ? -std::int64_t{ d } : d; }
}

TEST(Fixed, Arithmetic)
{
	const auto a{ Fixed::from_int(3) }, b{ Fixed::from_ratio(1, 2) };
	EXPECT_EQ((a + b).raw, 3 * 65536 + 32768);
	EXPECT_EQ((a - b).raw, 2 * 65536 + 32768);
	EXPECT_EQ((a * b).raw, 98304);
	EXPECT_EQ((a / b).raw, 6 * 65536);
	EXPECT_EQ(Fixed::from_ratio(-7, 2).floor_int(), -4);
	EXPECT_EQ(Fixed::from_ratio(-7, 2).ceil_int(), -3);
	EXPECT_EQ(Fixed::from_ratio(7, 2).round_int(), 4);
	EXPECT_EQ(floor_div(-7, 2), -4);
	EXPECT_EQ(floor_mod(-7, 2), 1);
	EXPECT_EQ((Fixed::from_int(-1) / Fixed::from_int(3)).raw, -21845);
	// Large positions multiply through 128 bits.
	const auto far{ Fixed::from_int(1'000'000'000) };
	EXPECT_EQ((far * Fixed::from_ratio(1, 4)).floor_int(), 250'000'000);
}

TEST(Fixed, SquareRoot)
{
	EXPECT_EQ(isqrt(std::uint64_t{ 0 }), 0u);
	EXPECT_EQ(isqrt(std::uint64_t{ 99 }), 9u);
	EXPECT_EQ(isqrt(std::uint64_t{ 100 }), 10u);
	EXPECT_EQ(isqrt(~std::uint64_t{}), 4294967295u);
	// The floor of it on either side of every square, in both widths and across where one gives way to the other.
	for (int shift{}; shift < 62; ++shift) for (const std::uint64_t extra : { 0ull, 1ull, 12345ull })
	{
		const auto root{ (std::uint64_t{ 1 } << shift) + extra };
		const auto square{ fx::u128{ root } * root };
		EXPECT_EQ(isqrt(square), root);
		EXPECT_EQ(isqrt(square - 1), root - 1);
		EXPECT_EQ(isqrt(square + 2 * fx::u128{ root }), root);
		if (square >> 64 == 0) EXPECT_EQ(isqrt(static_cast<std::uint64_t>(square)), root);
	}
	for (std::int64_t value{ 1 }; value < 1'000'000'000; value = value * 3 + 7)
	{
		const auto root{ fx::sqrt(Fixed::from_raw(value)) };
		EXPECT_NEAR(root.to_double(), std::sqrt(Fixed::from_raw(value).to_double()), 2.0 / 65536.0) << value;
	}
}

TEST(Fixed, SineAndCosineMatchTheReal)
{
	double worst{};
	for (std::uint64_t step{}; step < 100'000; ++step)
	{
		const auto angle{ static_cast<Angle>(step * 42'949ull + step * step) };
		worst = std::max(worst, std::abs(unit(fx::sin(angle)) - std::sin(radians(angle))));
		worst = std::max(worst, std::abs(unit(fx::cos(angle)) - std::cos(radians(angle))));
	}
	EXPECT_LT(worst, 5e-7);
	EXPECT_EQ(fx::sin(0), 0);
	EXPECT_EQ(fx::sin(angle_quarter), unit_one);
	EXPECT_EQ(fx::sin(angle_half), 0);
	EXPECT_EQ(fx::cos(0), unit_one);
	EXPECT_EQ(degrees(90), angle_quarter);
	EXPECT_EQ(degrees(-90), angle_quarter * 3);
}

TEST(Fixed, Atan2InvertsSineAndCosine)
{
	std::int64_t worst{};
	for (std::uint64_t step{}; step < 50'000; ++step)
	{
		const auto angle{ static_cast<Angle>(step * 85'899ull) };
		const auto back{ fx::atan2(fx::sin(angle), fx::cos(angle)) };
		worst = std::max(worst, angle_distance(back, angle));
	}
	// A unit of angle is 1/2^32 of a turn; the Q30 inputs limit this to a few hundred units (about 1e-7 rad).
	EXPECT_LT(worst, 2048);
	EXPECT_EQ(fx::atan2(0, 0), 0u);
	// Exact on the axes.
	EXPECT_EQ(fx::atan2(0, 12345), 0u);
	EXPECT_EQ(fx::atan2(0, -7), angle_half);
	EXPECT_EQ(fx::atan2(3, 0), angle_quarter);
	EXPECT_EQ(fx::atan2(-3, 0), angle_quarter * 3);
	EXPECT_LT(angle_distance(fx::atan2(5, 0), angle_quarter), 4);
	EXPECT_LT(angle_distance(fx::atan2(0, -5), angle_half), 4);
	EXPECT_LT(angle_distance(fx::atan2(-1'000'000'000'000, 0), angle_quarter * 3), 4);
}

TEST(Fixed, QuaternionRotations)
{
	const auto quarterZ{ FQuat::about_z(degrees(90)) };
	const auto turned{ quarterZ.rotate(FVec3::from_int(1, 0, 0)) };
	EXPECT_NEAR(turned.x.to_double(), 0.0, 1e-4);
	EXPECT_NEAR(turned.y.to_double(), 1.0, 1e-4);
	EXPECT_NEAR(turned.z.to_double(), 0.0, 1e-4);

	// Four quarter turns about an oblique axis come back to the start.
	const auto axis{ normalise(FVec3::from_int(1, 2, 3)) };
	const auto oblique{ FQuat::axis_angle(axis.x.raw << 14, axis.y.raw << 14, axis.z.raw << 14, degrees(90)) };
	auto composed{ FQuat::identity() };
	for (int i{}; i < 4; ++i) composed = (oblique * composed).normalised();
	const auto back{ composed.rotate(FVec3::from_int(7, -3, 11)) };
	EXPECT_NEAR(back.x.to_double(), 7.0, 1e-3);
	EXPECT_NEAR(back.y.to_double(), -3.0, 1e-3);
	EXPECT_NEAR(back.z.to_double(), 11.0, 1e-3);

	// Thousands of small rotations stay a rotation when renormalised.
	auto spun{ FQuat::identity() };
	const auto step{ FQuat::about_y(degrees(1)) * FQuat::about_x(turns(1, 1000)) };
	for (int i{}; i < 10'000; ++i) spun = (step * spun).normalised();
	EXPECT_NEAR(unit(spun.w) * unit(spun.w) + unit(spun.x) * unit(spun.x) + unit(spun.y) * unit(spun.y) + unit(spun.z) * unit(spun.z),
		1.0, 1e-6);

	// A transform and its inverse undo each other (to within rounding).
	const FTransform transform{ .position = FVec3::from_int(100, -20, 5), .rotation = oblique };
	const auto local{ FVec3::from_raw(123'456, -98'765, 4'321) };
	const auto roundTrip{ transform.apply_inverse(transform.apply(local)) };
	EXPECT_LE(fx::abs(roundTrip.x - local.x).raw, 4);
	EXPECT_LE(fx::abs(roundTrip.y - local.y).raw, 4);
	EXPECT_LE(fx::abs(roundTrip.z - local.z).raw, 4);

	// It agrees with the floating point rotation the renderer uses.
	const auto expected{ oblique.to_float() * glm::vec3{ 7.0f, -3.0f, 11.0f } };
	const auto actual{ oblique.rotate(FVec3::from_int(7, -3, 11)).to_float() };
	EXPECT_NEAR(actual.x, expected.x, 1e-3f);
	EXPECT_NEAR(actual.y, expected.y, 1e-3f);
	EXPECT_NEAR(actual.z, expected.z, 1e-3f);
}

TEST(Fixed, RandomMatchesTheReferencePcg32)
{
	// pcg32-demo: seed 42, sequence 54.
	Pcg32 rng{ 42, 54 };
	EXPECT_EQ(rng.next(), 0xa15c02b7u);
	EXPECT_EQ(rng.next(), 0x7b47f409u);
	EXPECT_EQ(rng.next(), 0xba1d3330u);
	auto restored{ Pcg32::from_state(rng.state(), rng.increment()) };
	EXPECT_EQ(restored.next(), rng.next());
	for (int i{}; i < 1000; ++i)
	{
		const auto value{ rng.range(-3, 3) };
		EXPECT_GE(value, -3);
		EXPECT_LE(value, 3);
	}
}

// Golden values: any change to the tables or arithmetic (a compiler, platform or code change) shows up here, and must
// be deliberate, because simulations that use them would no longer match saves and other peers.
TEST(Fixed, GoldenValues)
{
	const auto tableHash{ fnv(fnv_basis, detail::sin_table.data(), sizeof(detail::sin_table)) };
	const auto atanHash{ fnv(fnv_basis, detail::atan_table.data(), sizeof(detail::atan_table)) };
	std::uint64_t mixed{ fnv_basis };
	auto spun{ FQuat::identity() };
	for (int i{}; i < 1000; ++i)
	{
		spun = (FQuat::about_y(turns(i, 977)) * FQuat::about_x(degrees(i)) * spun).normalised();
		const auto point{ spun.rotate(FVec3::from_raw(i * 7919, -i * 104'729, 65'536)) };
		const auto angle{ fx::atan2(point.y.raw, point.x.raw) };
		const std::int64_t values[]{ spun.w, spun.x, spun.y, spun.z, point.x.raw, point.y.raw, point.z.raw, angle,
			fx::sqrt(fx::abs(point.z)).raw, static_cast<std::int64_t>(mix64(static_cast<std::uint64_t>(i))) };
		mixed = fnv(mixed, values, sizeof(values));
	}
	EXPECT_EQ(tableHash, 0x60a5f48f63756d6aull) << std::hex << tableHash;
	EXPECT_EQ(atanHash, 0x5fd037b806e81a4bull) << std::hex << atanHash;
	// Changed deliberately when FMat3 * FVec3 started rounding to nearest (to stop carried bodies drifting).
	EXPECT_EQ(mixed, 0xfd68c785fee01557ull) << std::hex << mixed;
}
