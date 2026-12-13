#pragma once

// Deterministic random numbers and hashing for simulations: identical sequences on every platform, with state that is
// plain integers so it can be saved and digested.

#include <cstddef>
#include <cstdint>

namespace ax::fixed
{
	// SplitMix64: a good 64-bit mix, for seeding and stateless hashing of coordinates.
	constexpr std::uint64_t mix64(std::uint64_t value) noexcept
	{
		value += 0x9E3779B97F4A7C15ull;
		value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
		value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
		return value ^ (value >> 31);
	}
	// Order-dependent combination of hashes.
	constexpr std::uint64_t hash_combine(std::uint64_t seed, std::uint64_t value) noexcept
	{
		return mix64(seed ^ (value + 0x9E3779B97F4A7C15ull + (seed << 6) + (seed >> 2)));
	}
	constexpr std::uint64_t hash3(std::uint64_t seed, std::int64_t x, std::int64_t y, std::int64_t z) noexcept
	{
		return hash_combine(hash_combine(hash_combine(seed, static_cast<std::uint64_t>(x)), static_cast<std::uint64_t>(y)),
			static_cast<std::uint64_t>(z));
	}

	// FNV-1a over bytes.
	constexpr std::uint64_t fnv_basis{ 14695981039346656037ull };
	constexpr std::uint64_t fnv(std::uint64_t hash, const void* data, std::size_t bytes) noexcept
	{
		const auto* p{ static_cast<const unsigned char*>(data) };
		for (std::size_t index{}; index < bytes; ++index) hash = (hash ^ p[index]) * 1099511628211ull;
		return hash;
	}

	// PCG32 (XSH RR): one stream per purpose, so adding a draw in one place never shifts another.
	class Pcg32
	{
	public:
		constexpr Pcg32() noexcept = default;
		constexpr explicit Pcg32(std::uint64_t seed, std::uint64_t stream = 1) noexcept
		{
			m_state = 0;
			m_increment = (stream << 1u) | 1u;
			next();
			m_state += seed;
			next();
		}
		// Restores a saved generator.
		static constexpr Pcg32 from_state(std::uint64_t state, std::uint64_t increment) noexcept
		{
			Pcg32 out{};
			out.m_state = state;
			out.m_increment = increment | 1u;
			return out;
		}

		constexpr std::uint32_t next() noexcept
		{
			const std::uint64_t old{ m_state };
			m_state = old * 6364136223846793005ull + m_increment;
			const auto shifted{ static_cast<std::uint32_t>(((old >> 18u) ^ old) >> 27u) };
			const auto rotation{ static_cast<std::uint32_t>(old >> 59u) };
			return (shifted >> rotation) | (shifted << ((~rotation + 1u) & 31u));
		}
		// Uniform in [0, bound) without modulo bias.
		constexpr std::uint32_t below(std::uint32_t bound) noexcept
		{
			if (bound <= 1) return 0;
			const std::uint32_t threshold{ (~bound + 1u) % bound };
			for (;;)
			{
				const auto value{ next() };
				if (value >= threshold) return value % bound;
			}
		}
		// Uniform in [lo, hi].
		constexpr std::int32_t range(std::int32_t lo, std::int32_t hi) noexcept
		{
			if (hi <= lo) return lo;
			return lo + static_cast<std::int32_t>(below(static_cast<std::uint32_t>(hi - lo) + 1u));
		}

		constexpr std::uint64_t state() const noexcept { return m_state; }
		constexpr std::uint64_t increment() const noexcept { return m_increment; }
		constexpr bool operator==(const Pcg32&) const noexcept = default;

	private:
		std::uint64_t m_state{ 0x853c49e6748fea9bull };
		std::uint64_t m_increment{ 0xda3e39cb94b95bdbull };
	};
}
