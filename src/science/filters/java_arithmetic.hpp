#pragma once

// Pixel packing as the OSP filters write it. Java Math and Java language arithmetic (narrowing, rounding,
// wrapping, sin/cos) come from the shared science/java_math.hpp; only these helpers, which depend on the
// filters' pixel layout, are private to motrack_filters.

#include "science/filters/filter_image.hpp"

#include <cstdint>

namespace motrack::science::filters::detail
{

/// Java's `(r << 16) | (g << 8) | b` on ints (any values, two's-complement bits), made opaque.
inline std::uint32_t packBits(std::int32_t red, std::int32_t green, std::int32_t blue) noexcept
{
    const auto r = static_cast<std::uint32_t>(red);
    const auto g = static_cast<std::uint32_t>(green);
    const auto b = static_cast<std::uint32_t>(blue);
    return OPAQUE_ALPHA | (r << 16U) | (g << 8U) | b;
}

/// Java's `(v << 16) | (v << 8) | v` for a grey value, made opaque.
inline std::uint32_t packGray(std::int32_t value) noexcept
{
    return packBits(value, value, value);
}

} // namespace motrack::science::filters::detail
