#pragma once

// Deterministic fixed-point scalars for simulations that must compute identical bits on every machine (lockstep
// multiplayer, replays). Nothing here uses floating point except the explicit to_float/to_double conversions, which
// are for presentation only. See docs/fixed.md.

#include <bit>
#include <compare>
#include <cstdint>
#include <limits>

namespace ax::fixed
{
	using i128 = __int128;
	using u128 = unsigned __int128;

	// Floor of the square root, bit by bit (no division, no floating point).
	constexpr std::uint64_t isqrt(std::uint64_t value) noexcept
	{
		if (value == 0) return 0;
		// From the highest power of four that fits.
		std::uint64_t result{}, bit{ 1ull << ((63 - std::countl_zero(value)) & ~1) };
		while (bit != 0)
		{
			if (value >= result + bit)
			{
				value -= result + bit;
				result = (result >> 1) + bit;
			}
			else
				result >>= 1;
			bit >>= 2;
		}
		return result;
	}

	constexpr std::uint64_t isqrt(u128 value) noexcept
	{
		// Most fit in half as many bits, where each step costs far less.
		if (value >> 64 == 0) return isqrt(static_cast<std::uint64_t>(value));
		u128 result{}, bit{ u128{ 1 } << 126 };
		while (bit > value) bit >>= 2;
		while (bit != 0)
		{
			if (value >= result + bit)
			{
				value -= result + bit;
				result = (result >> 1) + bit;
			}
			else
				result >>= 1;
			bit >>= 2;
		}
		return static_cast<std::uint64_t>(result);
	}

	// Floor division (rounds towards negative infinity), unlike C++'s truncating `/`.
	constexpr std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept
	{
		const auto q{ a / b };
		return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
	}
	constexpr std::int64_t floor_mod(std::int64_t a, std::int64_t b) noexcept { return a - floor_div(a, b) * b; }

	// A signed Q47.16 number in 64 bits: 1/65536 resolution, range about +/-1.4e14. Multiplication floors; division
	// truncates towards zero. Overflow is the caller's responsibility, as with integers.
	struct Fixed
	{
		static constexpr int frac_bits{ 16 };
		static constexpr std::int64_t one_raw{ std::int64_t{ 1 } << frac_bits };

		std::int64_t raw{};

		static constexpr Fixed from_raw(std::int64_t value) noexcept { return Fixed{ value }; }
		static constexpr Fixed from_int(std::int64_t value) noexcept { return Fixed{ value * one_raw }; }
		// numerator / denominator, truncated towards zero. |denominator| must be below 2^47. (128-bit division would
		// need compiler runtime helpers that not every toolchain links, so it is done as whole part plus fraction.)
		static constexpr Fixed from_ratio(std::int64_t numerator, std::int64_t denominator) noexcept
		{
			const auto whole{ numerator / denominator };
			const auto remainder{ numerator % denominator };
			return Fixed{ whole * one_raw + (remainder * one_raw) / denominator };
		}
		static constexpr Fixed zero() noexcept { return {}; }
		static constexpr Fixed one() noexcept { return Fixed{ one_raw }; }
		static constexpr Fixed epsilon() noexcept { return Fixed{ 1 }; }
		static constexpr Fixed max() noexcept { return Fixed{ std::numeric_limits<std::int64_t>::max() }; }
		static constexpr Fixed min() noexcept { return Fixed{ std::numeric_limits<std::int64_t>::min() }; }

		// The largest integer not above this value.
		constexpr std::int64_t floor_int() const noexcept { return raw >> frac_bits; }
		constexpr std::int64_t ceil_int() const noexcept { return (raw + one_raw - 1) >> frac_bits; }
		constexpr std::int64_t round_int() const noexcept { return (raw + one_raw / 2) >> frac_bits; }
		constexpr Fixed frac() const noexcept { return Fixed{ raw & (one_raw - 1) }; }

		// Presentation only: never feed the result back into simulation state.
		constexpr float to_float() const noexcept { return static_cast<float>(raw) / static_cast<float>(one_raw); }
		constexpr double to_double() const noexcept { return static_cast<double>(raw) / static_cast<double>(one_raw); }

		constexpr Fixed operator-() const noexcept { return Fixed{ -raw }; }
		constexpr Fixed operator+(Fixed other) const noexcept { return Fixed{ raw + other.raw }; }
		constexpr Fixed operator-(Fixed other) const noexcept { return Fixed{ raw - other.raw }; }
		constexpr Fixed operator*(Fixed other) const noexcept
		{
			return Fixed{ static_cast<std::int64_t>((i128{ raw } * other.raw) >> frac_bits) };
		}
		// |other| must be below 2^47 (see from_ratio).
		constexpr Fixed operator/(Fixed other) const noexcept { return from_ratio(raw, other.raw); }
		constexpr Fixed operator*(std::int64_t scale) const noexcept { return Fixed{ raw * scale }; }
		constexpr Fixed operator/(std::int64_t divisor) const noexcept { return Fixed{ raw / divisor }; }
		constexpr Fixed operator>>(int shift) const noexcept { return Fixed{ raw >> shift }; }
		constexpr Fixed operator<<(int shift) const noexcept { return Fixed{ raw << shift }; }
		constexpr Fixed& operator+=(Fixed other) noexcept { raw += other.raw; return *this; }
		constexpr Fixed& operator-=(Fixed other) noexcept { raw -= other.raw; return *this; }
		constexpr Fixed& operator*=(Fixed other) noexcept { return *this = *this * other; }
		constexpr Fixed& operator/=(Fixed other) noexcept { return *this = *this / other; }

		constexpr auto operator<=>(const Fixed&) const noexcept = default;
		constexpr bool operator==(const Fixed&) const noexcept = default;
	};

	constexpr Fixed operator*(std::int64_t scale, Fixed value) noexcept { return value * scale; }
	constexpr Fixed abs(Fixed value) noexcept { return value.raw < 0 ? -value : value; }
	constexpr Fixed min(Fixed a, Fixed b) noexcept { return a < b ? a : b; }
	constexpr Fixed max(Fixed a, Fixed b) noexcept { return a < b ? b : a; }
	constexpr Fixed clamp(Fixed value, Fixed lo, Fixed hi) noexcept { return value < lo ? lo : (hi < value ? hi : value); }
	constexpr Fixed floor(Fixed value) noexcept { return Fixed::from_raw(value.raw & ~(Fixed::one_raw - 1)); }
	// Square root of a non-negative value (zero for negatives), floored.
	constexpr Fixed sqrt(Fixed value) noexcept
	{
		if (value.raw <= 0) return {};
		return Fixed::from_raw(static_cast<std::int64_t>(isqrt(static_cast<u128>(value.raw) << Fixed::frac_bits)));
	}
	// a + (b - a) * t
	constexpr Fixed lerp(Fixed a, Fixed b, Fixed t) noexcept { return a + (b - a) * t; }

	namespace literals
	{
		constexpr Fixed operator""_fx(unsigned long long value) noexcept { return Fixed::from_int(static_cast<std::int64_t>(value)); }
	}
}
