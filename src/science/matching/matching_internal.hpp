#pragma once

#include "science/matching/template_matcher.hpp"

#include <cstdint>

namespace motrack::science::matching_detail
{

// Java and Java2D primitives behind TemplateMatcher, ported operation by operation from OpenJDK 17
// (java.awt.geom, sun.awt.geom.Curve, libawt's AlphaMath.c/AlphaMacros.h) and OSP d56207b0. They are
// exposed here for focused tests; the library is compiled with -ffp-contract=off so that every
// expression rounds as Java's does. Math.sin/cos/tan and Math.round come from science/java_math.hpp.

/// `Shape.contains(x, y)` for AutoTracker's mask after `createTransformedShape` translates it by
/// (-bounds.x, -bounds.y): a Path2D.Double of four cubics (ellipse) or four lines (rectangle).
[[nodiscard]] bool maskContains(const MatchMask& mask, PixelPoint boundsOrigin, double x, double y) noexcept;

/// libawt's `mul8table[a][b]` and `div8table[b][a]` (MUL8(a, b) and DIV8(a, b)).
[[nodiscard]] int mul8(int a, int b) noexcept;
[[nodiscard]] int div8(int a, int b) noexcept;

/// `(jint) (extraAlpha * 255.0 + 0.5)` for `AlphaComposite.getInstance(SRC_OVER, 1.0f * alpha / 255)`.
[[nodiscard]] int compositeExtraAlpha(int alpha) noexcept;

/// The IntArgb-to-IntArgb SrcOver MaskBlit of one pixel without a coverage mask (extraA from
/// compositeExtraAlpha). Both pixels are non-premultiplied.
[[nodiscard]] ArgbPixel srcOver(ArgbPixel source, ArgbPixel destination, int extraAlpha) noexcept;

/// Coefficients {c0, c1, c2} of `KnownPolynomial.fitData({-1, 0, 1}, values)` for degree 2
/// (PolynomialLeastSquareFit's normal equations solved by OSP's LUPDecomposition).
struct Parabola
{
    double c0 = 0.0;
    double c1 = 0.0;
    double c2 = 0.0;
};
[[nodiscard]] Parabola fitParabola(double previous, double center, double next) noexcept;

/// Math.round(value) (science/java_math.hpp: ties toward +infinity, NaN to 0) saturated to the int range.
/// Java's `(int)` of the long would wrap instead; the two agree for |value| < 2^31, which covers every
/// pixel coordinate.
[[nodiscard]] int javaRoundToInt(double value) noexcept;

/// Java's `Double.compare` ordering (-0.0 before +0.0, NaN after everything), as TreeMap<Double> uses.
[[nodiscard]] bool javaDoubleLess(double first, double second) noexcept;

} // namespace motrack::science::matching_detail
