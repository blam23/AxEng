# Fixed-point maths

`src/axeng/core/fixed/` holds header-only, deterministic maths for simulations that must give identical bits on every
machine (lockstep multiplayer, replays, saves that continue exactly). It uses no floating point at run time. The only
exceptions are the `to_float` / `to_double` conversions, which are for presentation and must never feed back into the
simulation.

| Header | Contents |
|---|---|
| `fixed.h` | `Fixed` (Q47.16 in an `int64_t`), `isqrt` (64- and 128-bit), `floor_div` / `floor_mod`, `sqrt`, `lerp` |
| `trig.h` | `Angle` (a `uint32_t` turn: 2^32 is a full circle), Q30 `sin` / `cos` (table with interpolation), CORDIC `atan2`, `degrees`, `turns` |
| `vec.h` | `FVec3` (Fixed), `FMat3` and `FQuat` (Q30 components), `FTransform` (rotate, then translate) |
| `random.h` | `Pcg32` (saveable state), `mix64` (SplitMix64), `hash_combine`, `hash3`, `fnv` |

## Rules

- **Multiplication floors; division truncates towards zero.** `Fixed / Fixed` and `from_ratio` need |denominator| < 2^47.
  They avoid 128-bit division, because not every toolchain links its runtime helper.
- **Use 128-bit intermediates.** Products go through `__int128`, so large positions can be multiplied safely before
  the shift.
- **Renormalise quaternions.** Call `normalised()` after composing them, because repeated products drift.
  `normalised()` also canonicalises the sign (w >= 0), so equal rotations are bit-identical.
- **Build tables at compile time.** The trig tables come from integer series evaluated with `consteval`, so the
  compiler or platform cannot change them.
- **Qualify calls.** Call these through `ax::fixed::` (or a namespace alias) wherever `<cmath>` is visible: an
  unqualified `sin(angle)` with an integer argument can pick `std::sin`'s integer overload.

## Tests

`src/tests/core/test_fixed.cpp` checks:
- accuracy against double maths
- the reference PCG32 sequence
- golden hashes of the tables and of a long run of mixed operations

A golden mismatch means the results changed. Treat it as deliberate or a bug, never as noise: saves and other peers
would no longer agree.
