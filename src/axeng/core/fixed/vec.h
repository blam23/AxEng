#pragma once

// Deterministic fixed-point vectors, rotations and transforms. Positions are Fixed (Q47.16); rotation quantities
// (quaternion and matrix components, unit directions) are Q30 integers, as the sines in trig.h.

#include "axeng/core/fixed/fixed.h"
#include "axeng/core/fixed/trig.h"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cstdint>

namespace ax::fixed
{
	// value (Q16 or any) * unit (Q30), back in value's format; floors.
	constexpr std::int64_t mul_unit(std::int64_t value, std::int64_t unit) noexcept
	{
		return static_cast<std::int64_t>((i128{ value } * unit) >> unit_bits);
	}

	struct FVec3
	{
		Fixed x{}, y{}, z{};

		static constexpr FVec3 from_int(std::int64_t x, std::int64_t y, std::int64_t z) noexcept
		{
			return { Fixed::from_int(x), Fixed::from_int(y), Fixed::from_int(z) };
		}
		static constexpr FVec3 from_raw(std::int64_t x, std::int64_t y, std::int64_t z) noexcept
		{
			return { Fixed::from_raw(x), Fixed::from_raw(y), Fixed::from_raw(z) };
		}

		constexpr FVec3 operator-() const noexcept { return { -x, -y, -z }; }
		constexpr FVec3 operator+(const FVec3& o) const noexcept { return { x + o.x, y + o.y, z + o.z }; }
		constexpr FVec3 operator-(const FVec3& o) const noexcept { return { x - o.x, y - o.y, z - o.z }; }
		constexpr FVec3 operator*(Fixed s) const noexcept { return { x * s, y * s, z * s }; }
		constexpr FVec3 operator/(Fixed s) const noexcept { return { x / s, y / s, z / s }; }
		constexpr FVec3 operator*(std::int64_t s) const noexcept { return { x * s, y * s, z * s }; }
		constexpr FVec3 operator/(std::int64_t s) const noexcept { return { x / s, y / s, z / s }; }
		constexpr FVec3 operator>>(int s) const noexcept { return { x >> s, y >> s, z >> s }; }
		constexpr FVec3& operator+=(const FVec3& o) noexcept { return *this = *this + o; }
		constexpr FVec3& operator-=(const FVec3& o) noexcept { return *this = *this - o; }
		constexpr FVec3& operator*=(Fixed s) noexcept { return *this = *this * s; }
		constexpr bool operator==(const FVec3&) const noexcept = default;

		constexpr Fixed& operator[](int axis) noexcept { return axis == 0 ? x : (axis == 1 ? y : z); }
		constexpr Fixed operator[](int axis) const noexcept { return axis == 0 ? x : (axis == 1 ? y : z); }

		// Presentation only.
		glm::vec3 to_float() const noexcept { return { x.to_float(), y.to_float(), z.to_float() }; }
		glm::dvec3 to_double() const noexcept { return { x.to_double(), y.to_double(), z.to_double() }; }
	};

	constexpr FVec3 operator*(Fixed s, const FVec3& v) noexcept { return v * s; }

	// The dot product in Q16. Intermediate products are 128-bit, so large positions don't overflow before the shift.
	constexpr Fixed dot(const FVec3& a, const FVec3& b) noexcept
	{
		const auto sum{ i128{ a.x.raw } * b.x.raw + i128{ a.y.raw } * b.y.raw + i128{ a.z.raw } * b.z.raw };
		return Fixed::from_raw(static_cast<std::int64_t>(sum >> Fixed::frac_bits));
	}
	constexpr FVec3 cross(const FVec3& a, const FVec3& b) noexcept
	{
		return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
	}
	constexpr Fixed length_squared(const FVec3& v) noexcept { return dot(v, v); }
	constexpr Fixed length(const FVec3& v) noexcept
	{
		const auto sum{ static_cast<u128>(i128{ v.x.raw } * v.x.raw + i128{ v.y.raw } * v.y.raw + i128{ v.z.raw } * v.z.raw) };
		return Fixed::from_raw(static_cast<std::int64_t>(isqrt(sum)));
	}
	// The vector scaled to length one (zero stays zero).
	constexpr FVec3 normalise(const FVec3& v) noexcept
	{
		const auto len{ length(v) };
		if (len.raw == 0) return {};
		return v / len;
	}
	constexpr FVec3 min(const FVec3& a, const FVec3& b) noexcept { return { min(a.x, b.x), min(a.y, b.y), min(a.z, b.z) }; }
	constexpr FVec3 max(const FVec3& a, const FVec3& b) noexcept { return { max(a.x, b.x), max(a.y, b.y), max(a.z, b.z) }; }
	constexpr FVec3 lerp(const FVec3& a, const FVec3& b, Fixed t) noexcept { return a + (b - a) * t; }

	// A rotation matrix with Q30 entries, row-major: m[row][column].
	struct FMat3
	{
		std::int64_t m[3][3]{ { unit_one, 0, 0 }, { 0, unit_one, 0 }, { 0, 0, unit_one } };

		static constexpr FMat3 identity() noexcept { return {}; }

		// Rounds to nearest, so mapping into a frame and back again (as carrying a body on a moving one does every step)
		// does not drift one way.
		constexpr FVec3 operator*(const FVec3& v) const noexcept
		{
			FVec3 out{};
			for (int row{}; row < 3; ++row)
			{
				const auto sum{ i128{ m[row][0] } * v.x.raw + i128{ m[row][1] } * v.y.raw + i128{ m[row][2] } * v.z.raw };
				out[row] = Fixed::from_raw(static_cast<std::int64_t>((sum + (i128{ 1 } << (unit_bits - 1))) >> unit_bits));
			}
			return out;
		}
		constexpr FMat3 operator*(const FMat3& o) const noexcept
		{
			FMat3 out{};
			for (int row{}; row < 3; ++row)
				for (int column{}; column < 3; ++column)
				{
					const auto sum{ i128{ m[row][0] } * o.m[0][column] + i128{ m[row][1] } * o.m[1][column]
						+ i128{ m[row][2] } * o.m[2][column] };
					out.m[row][column] = static_cast<std::int64_t>(sum >> unit_bits);
				}
			return out;
		}
		// The inverse of a rotation.
		constexpr FMat3 transposed() const noexcept
		{
			FMat3 out{};
			for (int row{}; row < 3; ++row)
				for (int column{}; column < 3; ++column)
					out.m[row][column] = m[column][row];
			return out;
		}
		constexpr bool operator==(const FMat3&) const noexcept = default;

		// Presentation only: a column-major float matrix for rendering.
		glm::mat3 to_float() const noexcept
		{
			glm::mat3 out{};
			for (int row{}; row < 3; ++row)
				for (int column{}; column < 3; ++column)
					out[column][row] = static_cast<float>(static_cast<double>(m[row][column]) / static_cast<double>(unit_one));
			return out;
		}
	};

	// A unit quaternion with Q30 components: w + xi + yj + zk. Renormalise after composing many rotations.
	struct FQuat
	{
		std::int64_t w{ unit_one }, x{}, y{}, z{};

		static constexpr FQuat identity() noexcept { return {}; }

		// A rotation by `angle` about a unit axis whose components are Q30.
		static constexpr FQuat axis_angle(std::int64_t axisX, std::int64_t axisY, std::int64_t axisZ, Angle angle) noexcept
		{
			const auto half{ angle >> 1 };
			const auto s{ static_cast<std::int64_t>(sin(half)) };
			return { cos(half), mul_unit(axisX, s), mul_unit(axisY, s), mul_unit(axisZ, s) };
		}
		static constexpr FQuat about_x(Angle angle) noexcept { return axis_angle(unit_one, 0, 0, angle); }
		static constexpr FQuat about_y(Angle angle) noexcept { return axis_angle(0, unit_one, 0, angle); }
		static constexpr FQuat about_z(Angle angle) noexcept { return axis_angle(0, 0, unit_one, angle); }

		// This rotation applied after `o` (Hamilton product this * o).
		constexpr FQuat operator*(const FQuat& o) const noexcept
		{
			const auto product{ [](i128 sum) { return static_cast<std::int64_t>(sum >> unit_bits); } };
			return {
				product(i128{ w } * o.w - i128{ x } * o.x - i128{ y } * o.y - i128{ z } * o.z),
				product(i128{ w } * o.x + i128{ x } * o.w + i128{ y } * o.z - i128{ z } * o.y),
				product(i128{ w } * o.y - i128{ x } * o.z + i128{ y } * o.w + i128{ z } * o.x),
				product(i128{ w } * o.z + i128{ x } * o.y - i128{ y } * o.x + i128{ z } * o.w),
			};
		}
		constexpr FQuat conjugate() const noexcept { return { w, -x, -y, -z }; }
		constexpr bool operator==(const FQuat&) const noexcept = default;

		// Back to unit length, removing the drift that repeated products accumulate. A canonical sign (w >= 0) keeps
		// equal rotations bit-identical.
		constexpr FQuat normalised() const noexcept
		{
			const auto sum{ static_cast<u128>(i128{ w } * w + i128{ x } * x + i128{ y } * y + i128{ z } * z) };
			const auto len{ static_cast<std::int64_t>(isqrt(sum)) };	// Q30
			if (len == 0) return identity();
			const auto scale{ [len](std::int64_t c) { return (c << unit_bits) / len; } };
			FQuat out{ scale(w), scale(x), scale(y), scale(z) };
			if (out.w < 0) out = { -out.w, -out.x, -out.y, -out.z };
			return out;
		}

		constexpr FMat3 to_matrix() const noexcept
		{
			const auto m2{ [](std::int64_t a, std::int64_t b) { return static_cast<std::int64_t>((i128{ a } * b) >> (unit_bits - 1)); } };
			FMat3 out{};
			out.m[0][0] = unit_one - m2(y, y) - m2(z, z);
			out.m[0][1] = m2(x, y) - m2(w, z);
			out.m[0][2] = m2(x, z) + m2(w, y);
			out.m[1][0] = m2(x, y) + m2(w, z);
			out.m[1][1] = unit_one - m2(x, x) - m2(z, z);
			out.m[1][2] = m2(y, z) - m2(w, x);
			out.m[2][0] = m2(x, z) - m2(w, y);
			out.m[2][1] = m2(y, z) + m2(w, x);
			out.m[2][2] = unit_one - m2(x, x) - m2(y, y);
			return out;
		}
		constexpr FVec3 rotate(const FVec3& v) const noexcept { return to_matrix() * v; }

		// Presentation only.
		glm::quat to_float() const noexcept
		{
			const auto f{ [](std::int64_t c) { return static_cast<float>(static_cast<double>(c) / static_cast<double>(unit_one)); } };
			return glm::quat{ f(w), f(x), f(y), f(z) };
		}
	};

	// A rigid transform: rotate, then translate. Maps local coordinates into the parent's.
	struct FTransform
	{
		FVec3 position{};
		FQuat rotation{};

		constexpr FVec3 apply(const FVec3& local) const noexcept { return rotation.rotate(local) + position; }
		constexpr FVec3 apply_inverse(const FVec3& parent) const noexcept { return rotation.to_matrix().transposed() * (parent - position); }
		constexpr FVec3 rotate(const FVec3& direction) const noexcept { return rotation.rotate(direction); }
		constexpr FVec3 rotate_inverse(const FVec3& direction) const noexcept { return rotation.to_matrix().transposed() * direction; }
		constexpr bool operator==(const FTransform&) const noexcept = default;
	};
}
