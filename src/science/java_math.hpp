#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>

namespace motrack::science::java
{

// Java `Math` operations and Java language arithmetic whose results differ from <cmath> or plain C++, or
// have no direct C++ equivalent. Every kernel that ports OSP/Tracker numerics uses these (the
// `motrack_java_math` library), so their results follow Java's documented semantics on every platform.
// Functions that <cmath> already matches exactly (abs, ceil, floor, sqrt) are used directly from <cmath>,
// as are the transcendental functions other than sin, cos and tan, which Java only specifies to within
// 1 ulp.

// ---- java.lang.Math ----

/// Math.pow: like std::pow, except that a NaN exponent, or an infinite exponent with |base| == 1, is NaN.
[[nodiscard]] double pow(double base, double exponent) noexcept;

/// Math.round(double): the closest long with ties toward positive infinity, NaN to 0, and values outside
/// the long range saturated. Exact at 0.49999999999999994, where floor(x + 0.5) is not.
[[nodiscard]] std::int64_t roundToLong(double value) noexcept;

/// `(double) Math.round(value)`: roundToLong converted back to double, so NaN and signed zeros become +0
/// and values outside the long range become +/-2^63.
[[nodiscard]] double roundToDouble(double value) noexcept;

/// Math.rint: nearest integer, ties to even, keeping the sign of zero (current rounding mode: nearest).
[[nodiscard]] double rint(double value) noexcept;

/// Math.signum: -1, +1, or the argument itself for signed zeros and NaN.
[[nodiscard]] double signum(double value) noexcept;

/// Math.min: NaN if either argument is NaN, and -0 is smaller than +0.
[[nodiscard]] double min(double first, double second) noexcept;

/// Math.max: NaN if either argument is NaN, and +0 is larger than -0.
[[nodiscard]] double max(double first, double second) noexcept;

/// Math.IEEEremainder: first - second * n with n the integer nearest first / second, ties to even.
[[nodiscard]] double ieeeRemainder(double dividend, double divisor) noexcept;

/// Math.sin, Math.cos and Math.tan, identical on every platform: evaluated in double-double arithmetic
/// (three-part pi/2 reduction, 14-term series) and rounded once, for 0 < |radians| <= 2^20. Zeros, larger
/// and non-finite arguments use <cmath>. Java only bounds these to 1 ulp. The results were verified
/// correctly rounded on sweeps (the K6 and K7 oracle domains, and 139,578 arguments against a 90-digit
/// evaluation in review); that is not a proof for every argument. HotSpot x86-64, the oracles' JVM, is
/// correctly rounded for all but about 0.1-0.3% of angles (recorded in tests/science/match-reference.json),
/// whereas fdlibm (StrictMath) differs for about 3% and platform libms vary (the Windows UCRT is one ulp
/// off at 9 of the filter oracle's 107 contrasts).
[[nodiscard]] double sin(double radians) noexcept;
[[nodiscard]] double cos(double radians) noexcept;
[[nodiscard]] double tan(double radians) noexcept;

/// {sin(radians), cos(radians)} from one evaluation; each equals java::sin and java::cos bit for bit.
[[nodiscard]] std::pair<double, double> sinCos(double radians) noexcept;

// ---- Java language arithmetic ----

/// Java's (int) narrowing of a double: truncation toward zero, NaN -> 0, saturating at the int range.
[[nodiscard]] inline std::int32_t toInt(double value) noexcept
{
    if (std::isnan(value))
    {
        return 0;
    }
    if (value >= 2147483647.0)
    {
        return std::numeric_limits<std::int32_t>::max();
    }
    if (value <= -2147483648.0)
    {
        return std::numeric_limits<std::int32_t>::min();
    }
    return static_cast<std::int32_t>(value);
}

/// Java's (int) narrowing of a float.
[[nodiscard]] inline std::int32_t toInt(float value) noexcept
{
    return toInt(static_cast<double>(value));
}

/// Java's (long) narrowing of a double: truncation toward zero, NaN -> 0, saturating at the long range.
[[nodiscard]] inline std::int64_t toLong(double value) noexcept
{
    if (std::isnan(value))
    {
        return 0;
    }
    if (value >= 9223372036854775808.0) // 2^63, the double nearest Long.MAX_VALUE
    {
        return std::numeric_limits<std::int64_t>::max();
    }
    if (value <= -9223372036854775808.0)
    {
        return std::numeric_limits<std::int64_t>::min();
    }
    return static_cast<std::int64_t>(value);
}

/// Java's (int) narrowing of a long keeps its low 32 bits.
[[nodiscard]] inline std::int32_t lowBits(std::int64_t value) noexcept
{
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(static_cast<std::uint64_t>(value)));
}

/// Wrapping 32-bit addition, as Java's int `+` (never undefined behaviour here).
[[nodiscard]] inline std::int32_t addWrapping(std::int32_t a, std::int32_t b) noexcept
{
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(a) + static_cast<std::uint32_t>(b));
}

/// Wrapping 32-bit multiplication, as Java's int `*`.
[[nodiscard]] inline std::int32_t multiplyWrapping(std::int32_t a, std::int32_t b) noexcept
{
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(a) * static_cast<std::uint32_t>(b));
}

} // namespace motrack::science::java
