#include "science/java_math.hpp"

#include <cmath>
#include <cstdint>
#include <limits>

namespace motrack::science::java
{
double pow(double base, double exponent) noexcept
{
    if (std::isnan(exponent) || (std::fabs(base) == 1.0 && std::isinf(exponent)))
    {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return std::pow(base, exponent);
}

std::int64_t roundToLong(double value) noexcept
{
    if (std::isnan(value))
    {
        return 0;
    }
    // value - floor is exact; floor + 1 is exact below 2^53 and value is already integral above it.
    const double floor = std::floor(value);
    return toLong(value - floor >= 0.5 ? floor + 1.0 : floor);
}

double roundToDouble(double value) noexcept
{
    return static_cast<double>(roundToLong(value));
}

double rint(double value) noexcept
{
    return std::nearbyint(value);
}

double signum(double value) noexcept
{
    return value == 0.0 || std::isnan(value) ? value : std::copysign(1.0, value);
}

double min(double first, double second) noexcept
{
    if (std::isnan(first))
    {
        return first;
    }
    if (first == 0.0 && second == 0.0 && std::signbit(second))
    {
        return second;
    }
    return first <= second ? first : second;
}

double max(double first, double second) noexcept
{
    if (std::isnan(first))
    {
        return first;
    }
    if (first == 0.0 && second == 0.0 && std::signbit(first))
    {
        return second;
    }
    return first >= second ? first : second;
}

double ieeeRemainder(double dividend, double divisor) noexcept
{
    return std::remainder(dividend, divisor);
}

} // namespace motrack::science::java
