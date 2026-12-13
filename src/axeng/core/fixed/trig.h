#pragma once

// Deterministic integer trigonometry. Angles are unsigned 32-bit fractions of a turn (2^32 is a full circle, so they
// wrap for free); sines, cosines and other unit values are Q30 (1 << 30 is 1.0). The tables are built at compile time
// from integer series, so every platform and compiler gets identical bits.

#include "axeng/core/fixed/fixed.h"

#include <array>
#include <cstdint>

namespace ax::fixed
{
	using Angle = std::uint32_t;
	constexpr Angle angle_quarter{ 1u << 30 };
	constexpr Angle angle_half{ 1u << 31 };
	constexpr int unit_bits{ 30 };
	constexpr std::int64_t unit_one{ std::int64_t{ 1 } << unit_bits };

	// An angle from whole degrees (exact for multiples of 45; otherwise rounded to the nearest step).
	constexpr Angle degrees(std::int64_t value) noexcept
	{
		const auto turns{ floor_mod(value, 360) };
		return static_cast<Angle>(((static_cast<std::uint64_t>(turns) << 32) + 180) / 360);
	}
	// A fraction of a turn: numerator / denominator.
	constexpr Angle turns(std::int64_t numerator, std::int64_t denominator) noexcept
	{
		return static_cast<Angle>(static_cast<std::uint64_t>(floor_div(numerator * (std::int64_t{ 1 } << 32), denominator)));
	}
	// Presentation only.
	constexpr float to_radians(Angle angle) noexcept
	{
		return static_cast<float>(static_cast<double>(angle) * (6.283185307179586 / 4294967296.0));
	}
	constexpr float signed_to_radians(Angle angle) noexcept
	{
		return static_cast<float>(static_cast<double>(static_cast<std::int32_t>(angle)) * (6.283185307179586 / 4294967296.0));
	}

	namespace detail
	{
		// pi / 2 in Q62.
		constexpr std::int64_t half_pi_q62{ 7244019458077122842ll };
		constexpr int q62{ 62 };
		constexpr std::int64_t mul_q62(std::int64_t a, std::int64_t b) { return static_cast<std::int64_t>((i128{ a } * b) >> q62); }

		constexpr int sin_steps{ 1024 };	// table entries per quarter turn

		// sin(x) for x in [0, pi/2], Q61 in and out (x squared reaches 2.47, beyond Q62's range), by its Taylor series.
		consteval std::int64_t sin_q61(std::int64_t x)
		{
			const auto mul_q61{ [](std::int64_t a, std::int64_t b) { return static_cast<std::int64_t>((i128{ a } * b) >> 61); } };
			const auto square{ mul_q61(x, x) };
			std::int64_t term{ x }, sum{ x };
			for (std::int64_t k{ 1 }; term != 0; ++k)
			{
				term = -mul_q61(term, square) / ((2 * k) * (2 * k + 1));
				sum += term;
			}
			return sum;
		}

		consteval std::array<std::int32_t, sin_steps + 1> make_sin_table()
		{
			std::array<std::int32_t, sin_steps + 1> table{};
			for (int index{}; index <= sin_steps; ++index)
			{
				const auto x{ static_cast<std::int64_t>((i128{ half_pi_q62 } * index) / (sin_steps * 2)) };
				const auto value{ sin_q61(x) };
				// Q61 to Q30, rounded.
				table[static_cast<std::size_t>(index)] = static_cast<std::int32_t>((value + (std::int64_t{ 1 } << 30)) >> 31);
			}
			return table;
		}
		inline constexpr auto sin_table{ make_sin_table() };

		// atan(2^-i) as angles, for CORDIC.
		consteval std::array<Angle, 32> make_atan_table()
		{
			std::array<Angle, 32> table{};
			for (int i{}; i < 32; ++i)
			{
				std::int64_t radians{};
				if (i == 0)
					radians = half_pi_q62 / 2;
				else
				{
					const std::int64_t x{ std::int64_t{ 1 } << (q62 - i) };
					const auto square{ mul_q62(x, x) };
					std::int64_t power{ x };
					for (std::int64_t k{}; power != 0; ++k)
					{
						radians += (k % 2 == 0 ? power : -power) / (2 * k + 1);
						power = mul_q62(power, square);
					}
				}
				// radians / (pi/2) quarter turns, rounded.
				table[static_cast<std::size_t>(i)] = static_cast<Angle>(((i128{ radians } << 30) + half_pi_q62 / 2) / half_pi_q62);
			}
			return table;
		}
		inline constexpr auto atan_table{ make_atan_table() };

		// sin for an angle within a quarter turn, [0, angle_quarter], interpolated between table steps.
		constexpr std::int32_t quarter_sin(std::uint32_t within) noexcept
		{
			constexpr int step_bits{ 20 };	// 2^30 / 1024
			const auto index{ within >> step_bits };
			if (index >= sin_steps) return sin_table[sin_steps];
			const auto fraction{ static_cast<std::int64_t>(within & ((1u << step_bits) - 1)) };
			const auto a{ sin_table[index] }, b{ sin_table[index + 1] };
			return static_cast<std::int32_t>(a + (((b - a) * fraction) >> step_bits));
		}
	}

	// Q30 sine and cosine.
	constexpr std::int32_t sin(Angle angle) noexcept
	{
		const auto quadrant{ angle >> 30 };
		const auto within{ angle & (angle_quarter - 1) };
		switch (quadrant)
		{
		case 0: return detail::quarter_sin(within);
		case 1: return detail::quarter_sin(angle_quarter - within);
		case 2: return -detail::quarter_sin(within);
		default: return -detail::quarter_sin(angle_quarter - within);
		}
	}
	constexpr std::int32_t cos(Angle angle) noexcept { return sin(angle + angle_quarter); }

	// The angle of the vector (x, y) from +x towards +y; 0 for (0, 0). CORDIC, accurate to a few angle units.
	constexpr Angle atan2(std::int64_t y, std::int64_t x) noexcept
	{
		if (x == 0 && y == 0) return 0;
		// Exact on the axes (CORDIC leaves a residual of a few units there).
		if (y == 0) return x > 0 ? 0 : angle_half;
		if (x == 0) return y > 0 ? angle_quarter : angle_quarter * 3;
		Angle angle{};
		if (x < 0)
		{
			x = -x;
			y = -y;
			angle = angle_half;
		}
		// Scale into [2^58, 2^60) so every iteration has bits to work with and the gain (about 1.65) cannot overflow.
		const auto magnitude{ static_cast<std::uint64_t>(x) | static_cast<std::uint64_t>(y < 0 ? -y : y) };
		int top{ 63 };
		while (top > 0 && (magnitude >> top) == 0) --top;
		if (top < 59) { x <<= (59 - top); y <<= (59 - top); }
		else if (top > 59) { x >>= (top - 59); y >>= (top - 59); }
		for (int i{}; i < 32; ++i)
		{
			const auto shiftedX{ x >> i }, shiftedY{ y >> i };
			if (y > 0)
			{
				x += shiftedY;
				y -= shiftedX;
				angle += detail::atan_table[static_cast<std::size_t>(i)];
			}
			else
			{
				x -= shiftedY;
				y += shiftedX;
				angle -= detail::atan_table[static_cast<std::size_t>(i)];
			}
		}
		return angle;
	}
}
