#include "science/expression.hpp"
#include "science/fit/curve_fit.hpp"
#include "science/fit/fit_internal.hpp"
#include "science/java_math.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <numbers>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Built-in fit definitions and DatasetCurveFitter.getScratchParams (OSP d56207b). Each model repeats
// the operation order in which SuryonoParser evaluates the fit's expression; `x^2` is Math.pow(x, 2.0),
// which HotSpot computes as x*x.

namespace motrack::science
{
namespace
{

constexpr std::size_t MAX_POLYNOMIAL_DEGREE = 5;
constexpr std::array<std::string_view, MAX_POLYNOMIAL_DEGREE + 1> POLYNOMIAL_NAMES = {"A", "B", "C", "D", "E", "F"};

/// `x^exponent` (exponent >= 1) as the parser evaluates it inside a polynomial expression.
double power(double x, std::size_t exponent)
{
    switch (exponent)
    {
    case 1:
        return x;
    case 2:
        return x * x;
    default:
        return java::pow(x, static_cast<double>(exponent));
    }
}

/// `A*x^n+B*x^(n-1)+...+Z` summed left to right, as the parser evaluates a polynomial test function.
double polynomialExpression(double x, std::span<const double> p)
{
    const std::size_t degree = p.size() - 1;
    double value = p[0] * power(x, degree);
    for (std::size_t i = 1; i < p.size(); ++i)
    {
        const std::size_t exponent = degree - i;
        value = value + (exponent == 0 ? p[i] : p[i] * power(x, exponent));
    }
    return value;
}

std::string polynomialExpressionText(std::size_t degree)
{
    std::string text;
    for (std::size_t i = 0; i <= degree; ++i)
    {
        text += POLYNOMIAL_NAMES[i];
        const std::size_t exponent = degree - i;
        if (exponent > 0)
        {
            text += "*x";
            if (exponent > 1)
            {
                text += '^';
                text += std::to_string(exponent);
            }
            text += '+';
        }
    }
    return text;
}

FitFunction polynomial(std::size_t degree, std::optional<BuiltInFit> kind)
{
    FitFunction f;
    f.name = "Poly" + std::to_string(degree);
    f.description = "Polynomial, degree " + std::to_string(degree);
    f.expression = polynomialExpressionText(degree);
    for (std::size_t i = 0; i <= degree; ++i)
    {
        // KnownPolynomial describes only a line's parameters.
        std::string description = degree == 1 ? (i == 0 ? "Slope" : "Intercept") : "";
        f.parameters.push_back({.name = std::string(POLYNOMIAL_NAMES[i]), .value = 0.0, .description = std::move(description)});
    }
    f.model = polynomialExpression;
    f.builtIn = kind;
    f.polynomialDegree = static_cast<int>(degree);
    return f;
}

FitParameter parameter(std::string_view name, double value, std::string_view description)
{
    return FitParameter{.name = std::string(name), .value = value, .description = std::string(description)};
}

FitFunction userFunction(std::string name,
                         std::string description,
                         std::string expression,
                         std::vector<FitParameter> parameters,
                         FitModel model,
                         BuiltInFit kind)
{
    return FitFunction{.name = std::move(name),
                       .description = std::move(description),
                       .expression = std::move(expression),
                       .parameters = std::move(parameters),
                       .model = std::move(model),
                       .builtIn = kind,
                       .polynomialDegree = 0};
}

constexpr double PI = std::numbers::pi;

/// Double.compare order, which TreeMap<Double, Double> keys follow: -0.0 before 0.0, NaN last.
struct JavaDoubleLess
{
    static std::int64_t key(double value) noexcept
    {
        return std::isnan(value) ? std::bit_cast<std::int64_t>(std::numeric_limits<double>::quiet_NaN())
                                 : std::bit_cast<std::int64_t>(value);
    }

    bool operator()(double a, double b) const noexcept
    {
        if (a < b)
        {
            return true;
        }
        if (a > b)
        {
            return false;
        }
        return key(a) < key(b);
    }
};

struct SortedData
{
    std::vector<double> x;
    std::vector<double> y;
    double minimum = std::numeric_limits<double>::max();
    double maximum = -std::numeric_limits<double>::max();
};

/// Tracker sorts through a TreeMap keyed by x, which keeps only the last y of a repeated x yet still
/// reads arrays sized for every point, so their tail stays 0.0 (MoTrack #242). Corrected
/// sorts every point stably.
SortedData sortData(std::span<const double> x, std::span<const double> y, FitDialect dialect)
{
    SortedData data;
    const std::size_t count = x.size();
    data.x.assign(count, 0.0);
    data.y.assign(count, 0.0);
    if (dialect == FitDialect::Tracker)
    {
        std::map<double, double, JavaDoubleLess> sorted;
        for (std::size_t i = 0; i < count; ++i)
        {
            sorted.insert_or_assign(x[i], y[i]);
        }
        std::size_t index = 0;
        for (const auto& [key, value] : sorted)
        {
            data.x[index] = key;
            data.y[index] = value;
            data.maximum = java::max(value, data.maximum);
            data.minimum = java::min(value, data.minimum);
            ++index;
        }
        return data;
    }
    std::vector<std::size_t> order(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        order[i] = i;
    }
    std::ranges::stable_sort(order, [&x](std::size_t a, std::size_t b) { return x[a] < x[b]; });
    for (std::size_t i = 0; i < count; ++i)
    {
        data.x[i] = x[order[i]];
        data.y[i] = y[order[i]];
        data.maximum = java::max(data.y[i], data.maximum);
        data.minimum = java::min(data.y[i], data.minimum);
    }
    return data;
}

/// Phase, frequency, amplitude and offset of Sinusoid and DampedSine from the zero crossings.
void sineGuess(const SortedData& data, std::vector<double>& params)
{
    const std::size_t count = data.x.size();
    params[3] = (data.minimum + data.maximum) / 2;
    params[0] = (data.maximum - data.minimum) / 2;
    int crossings = 0;
    constexpr double UNSET = std::numeric_limits<double>::max();
    double firstCrossing = UNSET;
    double lastCrossing = UNSET;
    double previousX = UNSET;
    double previousY = UNSET;
    bool positiveSlope = true;
    for (std::size_t i = 0; i < count; ++i)
    {
        const double shifted = data.y[i] - params[3];
        if (i == 0)
        {
            previousX = data.x[i];
            previousY = shifted;
        }
        const bool crossed = previousY > 0 ? shifted <= 0 : shifted > 0;
        if (crossed)
        {
            ++crossings;
            lastCrossing = data.x[i] - ((shifted / (shifted - previousY)) * (data.x[i] - previousX));
            if (crossings == 1)
            {
                firstCrossing = lastCrossing;
                positiveSlope = shifted > 0;
            }
        }
        previousX = data.x[i];
        previousY = shifted;
    }
    const bool success = firstCrossing != UNSET;
    const double xMinimum = data.x.front();
    const double xMaximum = data.x.back();
    if (crossings > 1)
    {
        params[1] = (PI * static_cast<double>(crossings - 1)) / (lastCrossing - firstCrossing);
    }
    else
    {
        params[1] = (PI * static_cast<double>(std::max(1, crossings))) / (xMaximum - xMinimum);
    }
    const double phaseToFirstCrossing = success ? params[1] * firstCrossing : 0;
    params[2] = positiveSlope ? -phaseToFirstCrossing : PI - phaseToFirstCrossing;
}

/// A crossing of the offset counts only once the data move from beyond one threshold to beyond the other.
constexpr double HYSTERESIS = 0.3;

/// Tracker's offset and amplitude, with frequency and phase from crossings counted with hysteresis at +-0.3 of
/// the half range around the offset; returns the number of crossings. Tracker counts every sign change, so
/// noise on dense data adds crossings near each true one and the frequency guess is several times too high
/// (MoTrack #310). A crossing lies at the mean of the first and last sign change between the thresholds; a
/// crossing before the data first pass a threshold is not counted. The threshold is a fraction of the
/// range-based amplitude, not a noise estimate.
int hysteresisCrossings(const SortedData& data, std::vector<double>& params)
{
    const std::size_t count = data.x.size();
    params[3] = (data.minimum + data.maximum) / 2;
    params[0] = (data.maximum - data.minimum) / 2;
    const double threshold = HYSTERESIS * params[0];
    int side = 0;
    std::optional<double> firstChange;
    double lastChange = 0;
    int crossings = 0;
    double firstCrossing = 0;
    double lastCrossing = 0;
    bool positiveSlope = true;
    for (std::size_t i = 0; i < count; ++i)
    {
        const double shifted = data.y[i] - params[3];
        if (i > 0)
        {
            const double previous = data.y[i - 1] - params[3];
            if ((previous > 0) != (shifted > 0))
            {
                lastChange = data.x[i] - ((shifted / (shifted - previous)) * (data.x[i] - data.x[i - 1]));
                firstChange = firstChange.value_or(lastChange);
            }
        }
        const int beyond = shifted > threshold ? 1 : shifted < -threshold ? -1 : 0;
        if (beyond == 0)
        {
            continue;
        }
        if (side != 0 && beyond != side && firstChange)
        {
            const double crossing = (*firstChange / 2) + (lastChange / 2);
            ++crossings;
            if (crossings == 1)
            {
                firstCrossing = crossing;
                positiveSlope = beyond > 0;
            }
            lastCrossing = crossing;
        }
        side = beyond;
        firstChange.reset();
    }
    if (crossings > 1)
    {
        params[1] = (PI * static_cast<double>(crossings - 1)) / (lastCrossing - firstCrossing);
        const double phaseToFirstCrossing = params[1] * firstCrossing;
        params[2] = positiveSlope ? -phaseToFirstCrossing : PI - phaseToFirstCrossing;
    }
    return crossings;
}

/// Three points equally spaced in x, or as nearly as the data allow.
struct ThreePoints
{
    std::size_t mid;
    std::size_t tail;
    double offset; ///< Of the exponential through them; not finite when they lie on a line.
};

ThreePoints threePoints(const SortedData& data)
{
    const auto& sx = data.x;
    const auto& sy = data.y;
    const std::size_t last = sx.size() - 1;
    const double range = sx[last] - sx[0];
    std::size_t mid = last / 2;
    while (sx[mid] - sx[0] < range / 2 && mid < last)
    {
        ++mid;
    }
    while (sx[mid] - sx[0] > range / 2 && mid > 0)
    {
        --mid;
    }
    std::size_t tail = std::min(last, 2 * mid);
    while (sx[tail] - sx[0] < 2 * (sx[mid] - sx[0]) && tail < last)
    {
        ++tail;
    }
    while (sx[tail] - sx[0] > 2 * (sx[mid] - sx[0]) && tail > 0)
    {
        --tail;
    }
    return {.mid = mid, .tail = tail, .offset = ((sy[mid] * sy[mid]) - (sy[0] * sy[tail])) / (((2 * sy[mid]) - sy[0]) - sy[tail])};
}

/// Offset from three points equally spaced in x, then rate and magnitude through the end points.
void exponentialGuess(const SortedData& data, std::vector<double>& params)
{
    const auto& sx = data.x;
    const auto& sy = data.y;
    const double range = sx.back() - sx[0];
    const auto [mid, tail, estimate] = threePoints(data);
    // The offset stays below the data so that the logarithm below is defined.
    params[2] = java::min(data.minimum - (0.001 * range), estimate);
    const double offset = params[2];
    params[1] = std::log((sy[tail] - offset) / (sy[0] - offset)) / (sx[tail] - sx[0]);
    params[0] = (sy[mid] - offset) / std::exp(params[1] * sx[mid]);
}

/// The differences (y - meanY) - scale * (basis - meanBasis) of a least-squares fit, as they are added up.
struct Differences
{
    double squares = 0;
    double sum = 0;
    double products = 0; // With basis - meanBasis.

    void add(double difference, double fromMeanBasis)
    {
        squares += difference * difference;
        sum += difference;
        products += difference * fromMeanBasis;
    }

    /// The sum of squares, less the part that comes from the rounding of the two means and of the scale. Exact ones
    /// would make `sum` and `products` 0. Their rounding grows with the number of points and depends on their order.
    /// Without this, 30,000 shuffled points of an exact curve had scores up to 128 * EPSILON apart for equally good
    /// rates.
    [[nodiscard]] double corrected(double count, double basisSquares) const
    {
        const double result = squares - (sum * sum / count) - (products * products / basisSquares);
        return result < 0 ? 0 : result; // Not std::max: NaN stays NaN.
    }
};

/// Corrected's guess for A*exp(B*x)+C. Tracker's takes the offset from three points and keeps it below all the data, so
/// it misses every curve whose offset is above them, such as A*(1-exp(-x)) (osp#71), and it takes the margin from the
/// range of x, so it is far off for small y (osp#70). Three noisy points can also bend the wrong way (#426).
///
/// For a fixed rate, A and C are a linear least-squares problem, so only the rate has to be searched. This tries rates
/// of both signs and the rate through Tracker's three points, which is exact for evenly spaced data without noise,
/// and refines the one that leaves the smallest deviation from all the data. Of the rates that are then as good as the
/// best one, it keeps the one whose A, B and C are best as they are stored. The other rates are multiples of
/// 1 / (range of x), so the guess does not depend on the units of x or y, and nothing decides on which
/// side of the data the offset is. A fixed parameter keeps its value, and only the others are solved for or searched.
/// False when no rate gives a finite guess, as for constant y, or when `poll` stops it.
bool correctedExponentialGuess(const SortedData& data,
                               std::span<const std::optional<double>> fixed,
                               std::vector<double>& params,
                               const std::function<bool(std::size_t)>& poll,
                               double* lowestRms)
{
    constexpr double SLOWEST = 1e-3;
    constexpr double RATIO = 1.35;
    constexpr int REFINEMENTS = 60; // Each one shrinks the range by 0.62, so to 3e-13: noise-free data needs that.
    constexpr std::size_t BLOCK = 4096;
    const auto& sx = data.x;
    const auto given = [&fixed](std::size_t i)
    {
        return i < fixed.size() ? fixed[i] : std::nullopt;
    };
    const std::optional<double> fixedMagnitude = given(0);
    const std::optional<double> fixedRate = given(1);
    const std::optional<double> fixedOffset = given(2);
    if (fixedMagnitude && *fixedMagnitude == 0 && !fixedRate)
    {
        return false; // Every rate fits equally well, so the starting one stays.
    }
    const double rangeX = sx.back() - sx.front();
    const double rangeY = data.maximum - data.minimum;
    if (!(rangeX > 0) || !std::isfinite(rangeX) || !(rangeY > 0) || !std::isfinite(rangeY))
    {
        return false;
    }
    const auto count = static_cast<double>(sx.size());
    std::vector<double> y(sx.size());
    std::ranges::transform(data.y, y.begin(), [&](double value) { return (value - data.minimum) / rangeY; });
    const double meanY = std::accumulate(y.begin(), y.end(), 0.0) / count;
    std::vector<double> basis(sx.size());
    double smallest = std::numeric_limits<double>::infinity();
    double smallestOfAll = smallest; // Also of the rates whose A or C cannot be stored.
    double best = 0;
    bool stopped = false;
    struct Candidate
    {
        double deviation = 0;
        double magnitude = 0;
        double rate = 0;
        double offset = 0;
    };
    std::vector<Candidate> candidates;
    // Every pass goes through the data in blocks, so that long data can be cancelled during a pass too. After a stop, no
    // pass visits any more points, and `fitCurve` does not use the guess. So the other checks of `stopped` only save the
    // rest of the search or leave out values that mean nothing, and no test needs them.
    const auto forEachPoint = [&](const auto& visit)
    {
        for (std::size_t begin = 0; begin < y.size() && !stopped; begin += BLOCK)
        {
            const std::size_t end = std::min(y.size(), begin + BLOCK);
            for (std::size_t i = begin; i < end; ++i)
            {
                visit(i);
            }
            stopped = poll && poll(end - begin);
        }
    };
    // The deviation with the best A and C for a rate of size / rangeX, before they are rounded.
    const auto deviationAt = [&](double size)
    {
        // exp - 1; the 1 goes into the offset. Subtracting 1 from exp would leave a relative error of about
        // EPSILON / |size|. Storing A and C causes one as large, so the exact deviation below would be as noisy as the
        // rounded one and could not keep a lucky rate from winning, even one on the wrong side of 0. Measured from the
        // end where the exponential is largest, so that it cannot overflow.
        const double reference = size > 0 ? sx.back() : sx.front();
        double meanBasis = 0;
        forEachPoint(
            [&](std::size_t i)
            {
                basis[i] = std::expm1(size * ((sx[i] - reference) / rangeX));
                meanBasis += basis[i];
            });
        meanBasis /= count;
        const double rate = fixedRate.value_or(size / rangeX);
        double scale = 0;        // Of the basis plus 1, in units of rangeY.
        double level = 0;        // The offset above the smallest y, in units of rangeY.
        double basisSquares = 0; // About the mean, when both are free.
        if (fixedMagnitude)
        {
            scale = *fixedMagnitude * std::exp(rate * reference) / rangeY;
            level = fixedOffset ? (*fixedOffset - data.minimum) / rangeY : meanY - (scale * (meanBasis + 1));
        }
        else if (fixedOffset)
        {
            level = (*fixedOffset - data.minimum) / rangeY;
            double squares = 0;
            double products = 0;
            forEachPoint(
                [&](std::size_t i)
                {
                    squares += (basis[i] + 1) * (basis[i] + 1);
                    products += (basis[i] + 1) * (y[i] - level);
                });
            scale = products / squares;
        }
        else
        {
            double squares = 0;
            double products = 0;
            forEachPoint(
                [&](std::size_t i)
                {
                    squares += (basis[i] - meanBasis) * (basis[i] - meanBasis);
                    products += (basis[i] - meanBasis) * (y[i] - meanY);
                });
            scale = products / squares;
            level = meanY - (scale * (meanBasis + 1));
            basisSquares = squares;
        }
        const bool bothFree = !fixedMagnitude && !fixedOffset;
        // About the means when both are free, which keeps the digits of a slow rate. With a fixed one, the curve is
        // (level + scale) + scale * basis. A huge scale and level nearly cancel there, and only their sum is rounded, as
        // in `exponentialRmsAtRate`. The checks after the fit compare the two, so both have to be calculated alike.
        const double start = fixedMagnitude && !fixedOffset ? meanY - (scale * meanBasis) : level + scale;
        Differences differences;
        double sum = 0;
        forEachPoint(
            [&](std::size_t i)
            {
                const double fromMean = basis[i] - meanBasis;
                const double difference = bothFree ? (y[i] - meanY) - (scale * fromMean) : (y[i] - start) - (scale * basis[i]);
                sum += difference;
                differences.add(difference, fromMean);
            });
        const double deviation = bothFree                         ? differences.corrected(count, basisSquares)
                                 : fixedMagnitude && !fixedOffset ? fit_detail::squaresAboutMean(differences.squares, sum, count)
                                                                  : differences.squares;
        if (stopped)
        {
            return std::numeric_limits<double>::infinity();
        }
        if (std::isfinite(deviation))
        {
            smallestOfAll = std::min(smallestOfAll, deviation);
        }
        const double magnitude = fixedMagnitude ? *fixedMagnitude : scale * rangeY * std::exp(-rate * reference);
        const double offset = fixedOffset ? *fixedOffset : data.minimum + (rangeY * level);
        if (!std::isfinite(rate) || !std::isfinite(magnitude) || !std::isfinite(offset) || !std::isfinite(deviation))
        {
            return std::numeric_limits<double>::infinity();
        }
        candidates.push_back({.deviation = deviation, .magnitude = magnitude, .rate = rate, .offset = offset});
        if (deviation < smallest)
        {
            // The curve with the stored parameters only has to be defined here. How close it is depends on how they were
            // rounded, which must not choose the rate: at a very slow rate A and C are huge and nearly cancel, and by
            // luck a rounded curve can be better than the best curve there is, at a rate that has nothing to do with the
            // data.
            double rounded = 0;
            forEachPoint(
                [&](std::size_t i)
                {
                    const double difference = (data.y[i] - ((magnitude * std::exp(rate * sx[i])) + offset)) / rangeY;
                    rounded += difference * difference;
                });
            if (!stopped && std::isfinite(rounded))
            {
                smallest = deviation;
                best = size;
            }
        }
        return deviation;
    };
    // Takes the parameters that are best as they are stored, from the rates that are as good as the best one. Rounding
    // may only decide between those. Where it makes the plain curve worse than a line, the check after the fit would
    // refuse a good rate, although a rate next to it may have better rounded parameters.
    const auto chooseStored = [&]
    {
        // Two rates are equally good when their sums of squares differ by at most this, so their rms by 5e-7. The check
        // after the fit allows 1e-6, and must never refuse a rate because it was chosen here: the rest is for the
        // search and the minimizers. If that check gets tighter, this must too.
        constexpr double TIED = 1e-6;
        // Where the form with expm1 keeps its digits, as in the check against the line.
        constexpr double SMALL_EXPONENT = 0.5;
        // Rounding y and the last addition of the curve's value change each point by up to EPSILON * the largest |y|, so
        // rates that are all within that fit equally well. It only matters for data with less noise than that, whose
        // smallest deviation can be so close to 0 that TIED is far below its rounding. It is not added to the limit: with
        // a large offset in y, it would be much more than TIED.
        const double roundingOfY =
            std::numeric_limits<double>::epsilon() * std::max(std::abs(data.minimum), std::abs(data.maximum)) / rangeY;
        const double limit = std::max(smallest * (1 + TIED), count * roundingOfY * roundingOfY);
        double lowest = std::numeric_limits<double>::infinity();
        for (const Candidate& candidate : candidates)
        {
            if (stopped || !(candidate.deviation <= limit))
            {
                continue;
            }
            const auto [deviation, magnitude, rate, unrefined] = candidate;
            double offset = unrefined;
            const bool slow = std::abs(rate) * std::max(std::abs(sx.front()), std::abs(sx.back())) <= SMALL_EXPONENT;
            if (slow && !fixedOffset)
            {
                // Rounding A moved the whole curve up or down. The best offset for the stored A and B takes that back,
                // as far as C can be stored. Elsewhere A is not much larger than the values of the curve.
                double mean = 0; // Of the data less the changing part of the curve, above the smallest y.
                forEachPoint([&](std::size_t i) { mean += ((data.y[i] - data.minimum) - (magnitude * std::expm1(rate * sx[i]))) / count; });
                const double refitted = (mean + data.minimum) - magnitude;
                // Only values near the largest double can make it infinite. No data is known that needs this, so no test
                // does. Without it, this rate would be left out.
                offset = std::isfinite(refitted) ? refitted : offset;
            }
            // The larger of the two forms that the check after the fit uses.
            const double first = (magnitude + offset) + (magnitude * std::expm1(rate * sx.front()));
            const double firstMagnitude = magnitude * std::exp(rate * sx.front());
            double plain = 0;
            double accurate = 0;
            forEachPoint(
                [&](std::size_t i)
                {
                    const double fromPlain = (data.y[i] - ((magnitude * std::exp(rate * sx[i])) + offset)) / rangeY;
                    plain += fromPlain * fromPlain;
                    if (slow)
                    {
                        const double change = firstMagnitude * std::expm1(rate * (sx[i] - sx.front()));
                        const double fromAccurate = ((data.y[i] - first) - change) / rangeY;
                        accurate += fromAccurate * fromAccurate;
                    }
                });
            // Not std::max first: it would leave out a NaN.
            if (!stopped && plain < lowest && accurate < lowest)
            {
                lowest = std::max(plain, accurate);
                params = {magnitude, rate, offset};
            }
        }
        return !stopped && std::isfinite(lowest);
    };
    if (fixedRate)
    {
        static_cast<void>(deviationAt(*fixedRate * rangeX));
        return chooseStored();
    }
    const auto [fastestGrowth, fastestDecay] = fit_detail::fastestExponentialRates(sx);
    // Not finite: for points that are extremely close together, the fastest rate can overflow.
    // With A fixed, the curve on almost straight data only changes by |A| * size, so a large A needs slower rates.
    // At least the smallest normal double: for |A| / range of y above about 1e322, the quotient underflows to 0, and the
    // steps below would never grow (#512 review). Slower rates cannot change such a curve by less than the data anyway.
    const double slowest = fixedMagnitude
                               ? std::max(std::min(SLOWEST, 0.01 * rangeY / std::abs(*fixedMagnitude)), std::numeric_limits<double>::min())
                               : SLOWEST;
    double size = slowest;
    while (size <= std::max(fastestGrowth, fastestDecay) * rangeX && std::isfinite(size) && !stopped)
    {
        if (size <= fastestDecay * rangeX)
        {
            static_cast<void>(deviationAt(-size));
        }
        if (size <= fastestGrowth * rangeX)
        {
            static_cast<void>(deviationAt(size));
        }
        size *= RATIO;
    }
    if (fixedMagnitude)
    {
        // Away from x = 0, a fixed A leaves a valley in the rate that is only about 1 / |x| wide, which the steps above can
        // jump over. So the rates at which the exponential has about the size of the data at one end are tried as well:
        // from e^-14 to e^14 times the range of y, in steps of 0.35 / |x|.
        for (const double end : {sx.front(), sx.back()})
        {
            for (int step = -40; step <= 40 && end != 0 && !stopped; ++step)
            {
                const double rate = (std::log(rangeY / std::abs(*fixedMagnitude)) + (0.35 * step)) / end;
                if (std::isfinite(rate) && rate != 0)
                {
                    static_cast<void>(deviationAt(rate * rangeX));
                }
            }
        }
    }
    const auto [mid, tail, offset] = threePoints(data);
    const double threePointRate = std::log((data.y[tail] - offset) / (data.y[0] - offset)) / (sx[tail] - sx[0]);
    if (std::isfinite(threePointRate) && threePointRate != 0)
    {
        static_cast<void>(deviationAt(threePointRate * rangeX));
    }
    const auto reportLowest = [&]
    {
        if (lowestRms != nullptr)
        {
            *lowestRms = std::sqrt(smallestOfAll / count);
        }
    };
    if (!std::isfinite(smallest))
    {
        reportLowest();
        return false;
    }
    // Golden-section search between two rates. The minimizers' steps are absolute, so from a start that is only near
    // the minimum they can stop early at unusual scales.
    const auto refine = [&](double low, double high)
    {
        const double golden = (std::sqrt(5.0) - 1) / 2;
        double left = high - (golden * (high - low));
        double right = low + (golden * (high - low));
        double leftDeviation = deviationAt(left);
        double rightDeviation = deviationAt(right);
        for (int i = 0; i < REFINEMENTS && !stopped; ++i)
        {
            if (leftDeviation < rightDeviation)
            {
                high = right;
                right = left;
                rightDeviation = leftDeviation;
                left = high - (golden * (high - low));
                leftDeviation = deviationAt(left);
            }
            else
            {
                low = left;
                left = right;
                leftDeviation = rightDeviation;
                right = low + (golden * (high - low));
                rightDeviation = deviationAt(right);
            }
        }
    };
    // Below the slowest rate tried, the deviation is a smooth function of the rate down to 0, so the search goes all the
    // way there and the slowest rate decides nothing. It goes there from both sides: on almost straight data the side
    // of the best rate so far can come from the noise in three points, and the curves on the wrong side are no better
    // than the line.
    if (fixedMagnitude)
    {
        // There can be several minima, and the one that the steps see best need not be the lowest. So each of the lowest
        // ones is refined between the rates next to it.
        std::vector<std::pair<double, double>> tried; // Size and deviation.
        tried.reserve(candidates.size());
        for (const Candidate& candidate : candidates)
        {
            tried.emplace_back(candidate.rate * rangeX, candidate.deviation);
        }
        std::ranges::sort(tried);
        std::vector<std::size_t> minima;
        for (std::size_t i = 0; i < tried.size(); ++i)
        {
            const bool left = i == 0 || tried[i].second <= tried[i - 1].second;
            const bool right = i + 1 == tried.size() || tried[i].second <= tried[i + 1].second;
            if (left && right)
            {
                minima.push_back(i);
            }
        }
        std::ranges::sort(minima, {}, [&tried](std::size_t i) { return tried[i].second; });
        constexpr std::size_t MINIMA = 5;
        for (std::size_t k = 0; k < std::min(MINIMA, minima.size()) && !stopped; ++k)
        {
            const std::size_t i = minima[k];
            refine(i == 0 ? tried[i].first * (tried[i].first < 0 ? RATIO : 1 / RATIO) : tried[i - 1].first,
                   i + 1 == tried.size() ? tried[i].first * (tried[i].first > 0 ? RATIO : 1 / RATIO) : tried[i + 1].first);
        }
    }
    else if (std::abs(best) <= SLOWEST)
    {
        refine(0, SLOWEST * RATIO);
        refine(0, -SLOWEST * RATIO);
    }
    else
    {
        refine(best / RATIO, best * RATIO);
    }
    reportLowest();
    return chooseStored();
}

/// Jean Jacquelin's integral-equation regression for a Gaussian (Regressions et equations integrales, p. 7).
bool gaussianGuess(const SortedData& data, std::vector<double>& params)
{
    const auto& sx = data.x;
    const auto& sy = data.y;
    const std::size_t count = sx.size();
    std::vector<double> s(count, 0.0);
    std::vector<double> t(count, 0.0);
    double sumSSq = 0;
    double sumTSq = 0;
    double sumST = 0;
    double sumSy = 0;
    double sumTy = 0;
    double sumY = sy[0];
    for (std::size_t i = 1; i < count; ++i)
    {
        s[i] = s[i - 1] + ((0.5 * (sy[i] + sy[i - 1])) * (sx[i] - sx[i - 1]));
        t[i] = t[i - 1] + ((0.5 * ((sx[i] * sy[i]) + (sx[i - 1] * sy[i - 1]))) * (sx[i] - sx[i - 1]));
        sumSSq += s[i] * s[i];
        sumST += s[i] * t[i];
        sumTSq += t[i] * t[i];
        sumSy += s[i] * (sy[i] - sy[0]);
        sumTy += t[i] * (sy[i] - sy[0]);
        sumY += sy[i];
    }
    const std::array matrix = {sumSSq, sumST, sumST, sumTSq};
    fit_detail::LupDecomposition system(matrix, 2);
    if (!system.inverse())
    {
        return false;
    }
    const std::array constants = {sumSy, sumTy};
    const std::vector<double> results = system.solve(constants);
    const double a = -results[0] / results[1];
    const double b = -2 / results[1];
    double sumExp = 0;
    for (std::size_t i = 1; i < count; ++i)
    {
        sumExp += std::exp(-((sx[i] - a) * (sx[i] - a)) / b);
    }
    params[0] = sumY / sumExp;
    params[1] = a;
    params[2] = std::sqrt(b / 2);
    return true;
}

/// Log and Power fit a line to logarithms. Tracker reuses its Line fit, whose previous coefficients remain
/// when that fit fails; a fresh Data Tool's are zero.
bool logarithmicLineFit(std::span<const double> x, std::span<const double> y, FitDialect dialect, double& slope, double& intercept)
{
    std::vector<double> coefficients = {0.0, 0.0};
    const bool solved = fit_detail::solvePolynomialNormalEquations(x, y, coefficients);
    if (!solved && dialect == FitDialect::Corrected)
    {
        return false;
    }
    intercept = coefficients[0];
    slope = coefficients[1];
    return true;
}

} // namespace

FitFunction builtInFit(BuiltInFit kind)
{
    switch (kind)
    {
    case BuiltInFit::Line:
        return polynomial(1, kind);
    case BuiltInFit::Parabola:
        return polynomial(2, kind);
    case BuiltInFit::Cubic:
        return polynomial(3, kind);
    case BuiltInFit::Gaussian:
        return userFunction(
            "Gaussian",
            "Gaussian function",
            "A*exp(-(x-B)^2/(2*C^2))",
            {parameter("A", 1.0, "Peak height"), parameter("B", 0.0, "Peak position"), parameter("C", 1.0, "Standard deviation")},
            [](double x, std::span<const double> p)
            {
                // OSP evaluates this expression with SuryonoParser, which divides by 1.0e-128 instead of 0. With a
                // zero width (or one whose square underflows) the value is therefore A at x = B, which is also the
                // limit along x = B, and 0 elsewhere, in both dialects; a native 0/0 would be NaN (#374).
                const double d = x - p[1];
                const double divisor = 2 * (p[2] * p[2]);
                return p[0] * std::exp(-(d * d) / (divisor == 0 ? ZERO_DIVISOR_REPLACEMENT : divisor));
            },
            kind);
    case BuiltInFit::Exponential:
        return userFunction(
            "Exponential",
            "Exponential decay or growth with vertical offset",
            "A*exp(B*x)+C",
            {parameter("A", 1.0, "Magnitude"), parameter("B", -1.0, "Decay or growth rate"), parameter("C", 0.0, "Vertical Offset")},
            [](double x, std::span<const double> p) { return (p[0] * std::exp(p[1] * x)) + p[2]; },
            kind);
    case BuiltInFit::Sinusoid:
        return userFunction(
            "Sinusoid",
            "Sine function with constant amplitude",
            "A*sin(B*x+C)+D",
            {parameter("A", 1.0, "Amplitude"),
             parameter("B", 1.0, "Angular frequency"),
             parameter("C", 0.0, "Initial phase"),
             parameter("D", 0.0, "Vertical Offset")},
            [](double x, std::span<const double> p) { return (p[0] * std::sin((p[1] * x) + p[2])) + p[3]; },
            kind);
    case BuiltInFit::DampedSine:
        // OSP describes the amplitude A as "Intercept".
        return userFunction(
            "DampedSine",
            "Damped sine function with offset",
            "A*exp(E*x)*sin(B*x+C)+D",
            {parameter("A", 1.0, "Intercept"),
             parameter("B", 1.0, "Angular frequency"),
             parameter("C", 0.0, "Initial phase"),
             parameter("D", 0.0, "Vertical Offset"),
             parameter("E", 0.0, "Decay or growth rate")},
            [](double x, std::span<const double> p) { return ((p[0] * std::exp(p[4] * x)) * std::sin((p[1] * x) + p[2])) + p[3]; },
            kind);
    case BuiltInFit::Power:
        return userFunction(
            "Power",
            "Power function with offsets",
            "A*x^B",
            {parameter("A", 1.0, "Coefficient"), parameter("B", 1.0, "Power")},
            [](double x, std::span<const double> p) { return p[0] * java::pow(x, p[1]); },
            kind);
    case BuiltInFit::Log:
        return userFunction(
            "Log",
            "Natural log function with offsets",
            "A*ln(x)+B",
            {parameter("A", 1.0, "Scale Factor"), parameter("B", 0.0, "Vertical Offset")},
            [](double x, std::span<const double> p) { return (p[0] * std::log(x)) + p[1]; },
            kind);
    }
    return {};
}

std::string_view builtInFitDisplayName(BuiltInFit kind) noexcept
{
    switch (kind)
    {
    case BuiltInFit::Line:
        return "Line";
    case BuiltInFit::Parabola:
        return "Parabola";
    case BuiltInFit::Cubic:
        return "Cubic";
    case BuiltInFit::Gaussian:
        return "Gaussian";
    case BuiltInFit::Exponential:
        return "Exponential";
    case BuiltInFit::Sinusoid:
        return "Sine";
    case BuiltInFit::DampedSine:
        return "Damped Sine";
    case BuiltInFit::Power:
        return "Power";
    case BuiltInFit::Log:
        return "Log";
    }
    return {};
}

std::optional<FitFunction> polynomialFit(int degree)
{
    if (degree < 1 || std::cmp_greater(degree, MAX_POLYNOMIAL_DEGREE))
    {
        return std::nullopt;
    }
    constexpr std::array KINDS = {BuiltInFit::Line, BuiltInFit::Parabola, BuiltInFit::Cubic};
    const auto size = static_cast<std::size_t>(degree);
    return polynomial(size, size <= KINDS.size() ? std::optional(KINDS[size - 1]) : std::nullopt);
}

namespace fit_detail
{

std::vector<double> builtInDefaults(BuiltInFit kind)
{
    std::vector<double> values;
    for (const auto& parameter : builtInFit(kind).parameters)
    {
        values.push_back(parameter.value);
    }
    return values;
}

double studentTail(double t, std::size_t freedom)
{
    // The sums for whole degrees of freedom (Abramowitz and Stegun, 26.7.3 and 26.7.4). The terms shrink by cos^2 of
    // the angle, so for many degrees of freedom, only the first ones matter.
    const double angle = std::atan(t / std::sqrt(static_cast<double>(freedom)));
    const double cosine = std::cos(angle);
    const bool odd = freedom % 2 == 1;
    double term = odd ? cosine : 1;
    double sum = freedom == 1 ? 0 : term;
    for (std::size_t k = odd ? 3 : 2; k + 1 < freedom && term > std::numeric_limits<double>::epsilon() * sum; k += 2)
    {
        term *= cosine * cosine * static_cast<double>(k - 1) / static_cast<double>(k);
        sum += term;
    }
    const double inside = odd ? 2 / std::numbers::pi * (angle + (std::sin(angle) * sum)) : std::sin(angle) * sum;
    return (1 - inside) / 2;
}

FastestRates fastestExponentialRates(std::span<const double> x)
{
    // e^-37 is less than EPSILON / 2, so at such a rate, the exponential is 0 compared with 1 at every point but those at
    // the end where it is largest. Faster rates leave the same deviation in doubles.
    constexpr double NOTHING_LEFT = 37;
    const auto [low, high] = std::ranges::minmax(x);
    double nextLow = high;
    double nextHigh = low;
    for (const double value : x)
    {
        if (value > low)
        {
            nextLow = std::min(nextLow, value);
        }
        if (value < high)
        {
            nextHigh = std::max(nextHigh, value);
        }
    }
    return {.growth = NOTHING_LEFT / (high - nextHigh), .decay = NOTHING_LEFT / (nextLow - low)};
}

double exponentialRmsAtRate(std::span<const double> x,
                            std::span<const double> y,
                            double rate,
                            const std::function<bool(std::size_t)>& poll,
                            const FixedLevels& fixed)
{
    const auto [lowX, highX] = std::ranges::minmax(x);
    const auto [lowY, highY] = std::ranges::minmax(y);
    const double rangeX = highX - lowX;
    const double rangeY = highY - lowY;
    const double size = rate * rangeX;
    const double reference = size > 0 ? highX : lowX; // As in the guess, so that the exponential cannot overflow.
    const auto count = static_cast<double>(x.size());
    constexpr std::size_t BLOCK = 4096;
    bool stopped = false;
    const auto forEachPoint = [&](const auto& visit)
    {
        for (std::size_t begin = 0; begin < x.size() && !stopped; begin += BLOCK)
        {
            const std::size_t end = std::min(x.size(), begin + BLOCK);
            for (std::size_t i = begin; i < end; ++i)
            {
                visit(std::expm1(size * ((x[i] - reference) / rangeX)), (y[i] - lowY) / rangeY);
            }
            stopped = poll && poll(end - begin);
        }
    };
    if (fixed.magnitude || fixed.offset)
    {
        // The basis is e^z - 1, so with scale and level, the curve is (level + scale) + scale * basis.
        double sumBasis = 0;
        double sumY = 0;
        double squares = 0;
        double products = 0;
        const double level = fixed.offset ? (*fixed.offset - lowY) / rangeY : 0;
        forEachPoint(
            [&](double basis, double value)
            {
                sumBasis += basis;
                sumY += value;
                squares += (basis + 1) * (basis + 1);
                products += (basis + 1) * (value - level);
            });
        const double scale = fixed.magnitude ? *fixed.magnitude * std::exp(rate * reference) / rangeY : products / squares;
        const double start = fixed.offset ? level + scale : (sumY - (scale * sumBasis)) / count;
        double sum = 0;
        double sumSquares = 0;
        forEachPoint(
            [&](double basis, double value)
            {
                const double difference = (value - start) - (scale * basis);
                sum += difference;
                sumSquares += difference * difference;
            });
        // With C free, the rounding of its mean is taken out, as below.
        return std::sqrt((fixed.offset ? sumSquares : squaresAboutMean(sumSquares, sum, count)) / count);
    }
    double meanBasis = 0;
    double meanY = 0;
    forEachPoint(
        [&](double basis, double value)
        {
            meanBasis += basis;
            meanY += value;
        });
    meanBasis /= count;
    meanY /= count;
    double squares = 0;
    double products = 0;
    forEachPoint(
        [&](double basis, double value)
        {
            squares += (basis - meanBasis) * (basis - meanBasis);
            products += (basis - meanBasis) * (value - meanY);
        });
    const double scale = products / squares;
    Differences differences;
    forEachPoint(
        [&](double basis, double value)
        {
            const double fromMean = basis - meanBasis;
            differences.add((value - meanY) - (scale * fromMean), fromMean);
        });
    return std::sqrt(differences.corrected(count, squares) / count);
}

std::optional<std::pair<double, double>>
exponentialLevelsAtRate(std::span<const double> x, std::span<const double> y, double rate, const FixedLevels& fixed)
{
    if (fixed.magnitude && fixed.offset)
    {
        return std::pair{*fixed.magnitude, *fixed.offset};
    }
    const auto [lowX, highX] = std::ranges::minmax(x);
    const auto [lowY, highY] = std::ranges::minmax(y);
    const double rangeX = highX - lowX;
    const double rangeY = highY - lowY;
    const double size = rate * rangeX;
    // The same basis, measured from the same end, as in `exponentialRmsAtRate`.
    const double reference = size > 0 ? highX : lowX;
    const auto count = static_cast<double>(x.size());
    const auto basis = [&](std::size_t i)
    {
        return std::expm1(size * ((x[i] - reference) / rangeX));
    };
    const auto value = [&](std::size_t i)
    {
        return (y[i] - lowY) / rangeY;
    };
    double scale = 0;
    double start = 0;
    if (fixed.magnitude || fixed.offset)
    {
        double sumBasis = 0;
        double sumY = 0;
        double squares = 0;
        double products = 0;
        const double level = fixed.offset ? (*fixed.offset - lowY) / rangeY : 0;
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            const double b = basis(i);
            sumBasis += b;
            sumY += value(i);
            squares += (b + 1) * (b + 1);
            products += (b + 1) * (value(i) - level);
        }
        scale = fixed.magnitude ? *fixed.magnitude * std::exp(rate * reference) / rangeY : products / squares;
        start = fixed.offset ? level + scale : (sumY - (scale * sumBasis)) / count;
    }
    else
    {
        double meanBasis = 0;
        double meanY = 0;
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            meanBasis += basis(i);
            meanY += value(i);
        }
        meanBasis /= count;
        meanY /= count;
        double squares = 0;
        double products = 0;
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            squares += (basis(i) - meanBasis) * (basis(i) - meanBasis);
            products += (basis(i) - meanBasis) * (value(i) - meanY);
        }
        scale = products / squares;
        start = meanY - (scale * meanBasis);
    }
    // The curve is (start - scale) + scale * e^(rate * (x - reference)) in units of the range of y. A at x = 0 is computed
    // with logarithms: e^(-rate * reference) alone can overflow where A cannot.
    const double magnitude = fixed.magnitude ? *fixed.magnitude
                             : scale == 0    ? 0.0
                                             : std::copysign(std::exp(std::log(std::abs(scale) * rangeY) - (rate * reference)), scale);
    const double offset = fixed.offset ? *fixed.offset : lowY + (rangeY * (start - scale));
    if (!std::isfinite(magnitude) || !std::isfinite(offset) || (magnitude == 0 && scale != 0))
    {
        return std::nullopt;
    }
    return std::pair{magnitude, offset};
}

ExponentialExcess exponentialExcess(
    std::span<const double> x, std::span<const double> y, double rate, const FixedLevels& fixed, std::span<const double> stored)
{
    constexpr double EPSILON = std::numeric_limits<double>::epsilon();
    const auto [lowX, highX] = std::ranges::minmax(x);
    const auto [lowY, highY] = std::ranges::minmax(y);
    const double rangeX = highX - lowX;
    const double rangeY = highY - lowY;
    const double size = rate * rangeX;
    // The best curve as in `exponentialRmsAtRate`: start + scale * basis in units of the range of y above the smallest y.
    const double reference = size > 0 ? highX : lowX;
    const auto count = static_cast<double>(x.size());
    std::vector<double> basis(x.size());
    std::vector<double> value(x.size());
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        basis[i] = std::expm1(size * ((x[i] - reference) / rangeX));
        value[i] = (y[i] - lowY) / rangeY;
    }
    double scale = 0;
    double start = 0;
    if (fixed.magnitude || fixed.offset)
    {
        double sumBasis = 0;
        double sumY = 0;
        double squares = 0;
        double products = 0;
        const double level = fixed.offset ? (*fixed.offset - lowY) / rangeY : 0;
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            sumBasis += basis[i];
            sumY += value[i];
            squares += (basis[i] + 1) * (basis[i] + 1);
            products += (basis[i] + 1) * (value[i] - level);
        }
        scale = fixed.magnitude ? *fixed.magnitude * std::exp(rate * reference) / rangeY : products / squares;
        start = fixed.offset ? level + scale : (sumY - (scale * sumBasis)) / count;
    }
    else
    {
        double meanBasis = 0;
        double meanY = 0;
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            meanBasis += basis[i] / count;
            meanY += value[i] / count;
        }
        double squares = 0;
        double products = 0;
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            squares += (basis[i] - meanBasis) * (basis[i] - meanBasis);
            products += (basis[i] - meanBasis) * (value[i] - meanY);
        }
        scale = products / squares;
        start = meanY - (scale * meanBasis);
    }
    // The stored curve in the same units. C and the smallest y are subtracted first: for a large offset in y, both are
    // large, and their difference is exact where they are within a factor of 2.
    const double magnitude = stored[0];
    const double storedRate = stored[1];
    const double level = stored[2] - lowY;
    ExponentialExcess result{.excess = 0, .least = 0, .rounding = 0};
    // For slow rates, A and C can be much larger than y and cancel, as for a huge fixed A with B near 0. The stored curve
    // is then (A + C) + A * expm1(B * x), with A + C taken without rounding (two-sum), so that it keeps its digits.
    constexpr double SMALL_EXPONENT = 0.5; // As in the guess.
    const double together = magnitude + stored[2];
    const double part = together - magnitude;
    const double lost = (magnitude - (together - part)) + (stored[2] - part);
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        const double exponent = storedRate * x[i];
        const bool slow = std::abs(exponent) <= SMALL_EXPONENT;
        const double change = slow ? magnitude * std::expm1(exponent) : magnitude * std::exp(exponent);
        const double base = slow ? (together - lowY) + lost : level;
        const double atPoint = (change + base) / rangeY;
        const double best = start + (scale * basis[i]);
        const double fromBest = value[i] - best;
        const double difference = atPoint - best;
        // (d - e)^2 - e^2 with d the difference of the two curves and e the deviation of the best one: no large sums
        // are subtracted.
        result.excess += difference * (difference - (2 * fromBest));
        result.least += fromBest * fromBest;
        // A few EPSILON of each term of both curves, and of e^(B * x) also of B * x.
        result.rounding = std::max(result.rounding,
                                   EPSILON * (((std::abs(change) * (2 + std::abs(exponent))) + std::abs(base)) / rangeY + std::abs(best) +
                                              std::abs(scale * basis[i]) + std::abs(value[i])));
    }
    return result;
}

namespace
{

/// The lowest `exponentialRmsAtRate` that a golden-section search finds between rate * exp(from) and rate * exp(to), and
/// where.
RateAndRms lowestBetween(std::span<const double> x,
                         std::span<const double> y,
                         double rate,
                         double from,
                         double to,
                         const std::function<bool(std::size_t)>& poll,
                         const FixedLevels& fixed)
{
    constexpr int ROUNDS = 60; // Shrinks the interval by 0.618^60, about 3e-13 of it.
    const double golden = (std::sqrt(5.0) - 1) / 2;
    double low = std::min(from, to);
    double high = std::max(from, to);
    const auto rms = [&](double offset)
    {
        return exponentialRmsAtRate(x, y, rate * std::exp(offset), poll, fixed);
    };
    double left = high - (golden * (high - low));
    double right = low + (golden * (high - low));
    double atLeft = rms(left);
    double atRight = rms(right);
    RateAndRms lowest{.rate = rate * std::exp(atLeft < atRight ? left : right), .rms = std::min(atLeft, atRight)};
    const auto keep = [&](double offset, double rms)
    {
        if (rms < lowest.rms)
        {
            lowest = {.rate = rate * std::exp(offset), .rms = rms};
        }
    };
    for (int round = 0; round < ROUNDS; ++round)
    {
        // Not `<`: with a NaN on the left, the interval moves to the right.
        if (atLeft < atRight)
        {
            high = right;
            right = left;
            atRight = atLeft;
            left = high - (golden * (high - low));
            atLeft = rms(left);
            keep(left, atLeft);
        }
        else
        {
            low = left;
            left = right;
            atLeft = atRight;
            right = low + (golden * (high - low));
            atRight = rms(right);
            keep(right, atRight);
        }
    }
    return lowest;
}

} // namespace

namespace
{

RateAndRms searchNear(std::span<const double> x,
                      std::span<const double> y,
                      double rate,
                      double own,
                      const std::function<bool(std::size_t)>& poll,
                      const FixedLevels& fixed,
                      bool searchValleys)
{
    // Relative to the rate. At 7.8e-7, it is a little smaller than the tolerance of the minimizers, 1e-6. At large
    // offsets in y they can stop further away, and for data with little noise, even 4e-5 of the rate can be many of its
    // uncertainties. A step of 2e-7 would also refuse rates that are as close as the minimizers can get to them for
    // ordinary data. The search can stop before its larger steps, at the first rise.
    constexpr double FIRST_STEP = 1e-4 / 128;
    constexpr int STEPS = 24; // Each one doubles, so the last one is 6.6, a factor of 700.
    constexpr double RISE = 1e-9;
    const auto [fastestGrowth, fastestDecay] = fastestExponentialRates(x);
    bool stopped = false;
    const auto remember = [&](std::size_t evaluations)
    {
        stopped = poll && poll(evaluations);
        return stopped;
    };
    RateAndRms lowest{.rate = rate, .rms = own};
    for (const double direction : {1.0, -1.0})
    {
        // From `own` again. Compared with the lowest one so far, the second direction would stop at once wherever the
        // first one found anything lower, and miss a much better rate on its side.
        double previous = own;
        // The logarithms of the factors of the last two rates that did not rise; the first one is the rate itself.
        double before = 0;
        double accepted = 0;
        for (int i = 0; i < STEPS && !stopped; ++i)
        {
            // The steps double, so one can pass the fastest rate. That rate is then the last one tried: it can have the
            // lowest rms. A rate that is already faster can still be compared with slower ones.
            const double fastest = rate > 0 ? fastestGrowth : fastestDecay;
            const double offset = direction * std::ldexp(FIRST_STEP, i);
            const double further = rate * std::exp(offset);
            const bool last = direction > 0 && !(std::abs(further) < fastest);
            const double next = last ? std::copysign(fastest, rate) : further;
            const double rms = exponentialRmsAtRate(x, y, next, remember, fixed);
            if (!(rms <= previous * (1 + RISE)))
            {
                // A doubled step can pass a narrow valley that the rms falls into before it rises, as with A fixed and
                // x far from 0, where it only changes once A * exp(rate * x) reaches the data (#426 item 2). Search the
                // last interval before the rise, which does not go over a rise where the rms has one minimum there. At
                // the first step, that is the interval from the rate itself: for precise data with A fixed and x far
                // from 0, a minimum can be 1e-9 of the rate away, and a tenth of an uncertainty much closer.
                if (searchValleys)
                {
                    if (const RateAndRms between = lowestBetween(x, y, rate, before, offset, remember, fixed); between.rms < lowest.rms)
                    {
                        lowest = between;
                    }
                }
                break;
            }
            previous = rms;
            if (rms < lowest.rms)
            {
                lowest = {.rate = next, .rms = rms};
            }
            before = accepted;
            accepted = offset;
            if (last)
            {
                break;
            }
        }
    }
    return lowest;
}

} // namespace

double lowestExponentialRmsNear(std::span<const double> x,
                                std::span<const double> y,
                                double rate,
                                double own,
                                const std::function<bool(std::size_t)>& poll,
                                const FixedLevels& fixed)
{
    return searchNear(x, y, rate, own, poll, fixed, false).rms;
}

RateAndRms nearestExponentialMinimum(std::span<const double> x,
                                     std::span<const double> y,
                                     double rate,
                                     double own,
                                     const std::function<bool(std::size_t)>& poll,
                                     const FixedLevels& fixed)
{
    return searchNear(x, y, rate, own, poll, fixed, true);
}

bool exponentialRmsOnlyFallsToTheFastestRate(std::span<const double> x,
                                             std::span<const double> y,
                                             double rate,
                                             double own,
                                             const std::function<bool(std::size_t)>& poll,
                                             const FixedLevels& fixed)
{
    // The first steps grow from the smallest one of the search for nearby rates, so that a minimum at the rate itself
    // shows its rise. The allowances are for a flat rms: RISE as in that search, and 8 * EPSILON for the rounding of two
    // scores, which differs between rates also where nothing else does. No test is known to need either: without both, none
    // of 800 starts on flat and steep parts was Fitted. No test catches the two step sizes either. In 15,000 random
    // restarts (#426), a first step of 1e-2 changed nothing, and a largest step of 2 one result.
    constexpr double FIRST_STEP = 1e-4 / 128;
    constexpr double LARGEST_STEP = 0.1;
    constexpr double RISE = 1e-9;
    constexpr double ROUNDING = 8 * std::numeric_limits<double>::epsilon();
    const auto [fastestGrowth, fastestDecay] = fastestExponentialRates(x);
    const double fastest = rate > 0 ? fastestGrowth : fastestDecay;
    bool stopped = false;
    const auto remember = [&](std::size_t evaluations)
    {
        stopped = poll && poll(evaluations);
        return stopped;
    };
    double lowest = own;
    double step = FIRST_STEP;
    // From the smallest normal double at least: from 0 or a subnormal rate, the steps would not grow (#512 review).
    double current = std::max(std::abs(rate), std::numeric_limits<double>::min());
    while (current < fastest && std::isfinite(current) && !stopped)
    {
        const double next = std::min(current * std::exp(step), fastest);
        if (!(next > current))
        {
            // No step that rounding leaves out shows that the rms only falls.
            return false;
        }
        current = next;
        step = std::min(2 * step, LARGEST_STEP);
        const double rms = exponentialRmsAtRate(x, y, std::copysign(current, rate), remember, fixed);
        // Compared with the lowest one so far, so that many small rises cannot add up to a large one. Not `>`: a NaN is
        // no rise that shows a minimum.
        if (rms > (lowest * (1 + RISE)) + ROUNDING)
        {
            return false;
        }
        lowest = std::min(lowest, rms);
    }
    return true;
}

std::optional<std::vector<double>> initialGuess(BuiltInFit kind,
                                                std::span<const double> x,
                                                std::span<const double> y,
                                                std::span<const double> fallback,
                                                FitDialect dialect,
                                                std::span<const std::optional<double>> fixed,
                                                const std::function<bool(std::size_t)>& poll,
                                                double* lowestRms)
{
    if (kind == BuiltInFit::Line || kind == BuiltInFit::Parabola || kind == BuiltInFit::Cubic)
    {
        return std::nullopt;
    }
    std::vector<double> params(fallback.begin(), fallback.end());
    if (params.empty() || x.size() < params.size())
    {
        return std::nullopt;
    }
    const SortedData data = sortData(x, y, dialect);
    switch (kind)
    {
    case BuiltInFit::Sinusoid:
    case BuiltInFit::DampedSine:
        sineGuess(data, params);
        break;
    case BuiltInFit::Exponential:
        if (dialect == FitDialect::Tracker)
        {
            exponentialGuess(data, params);
        }
        else if (!correctedExponentialGuess(data, fixed, params, poll, lowestRms))
        {
            return std::nullopt;
        }
        break;
    case BuiltInFit::Gaussian:
        if (!gaussianGuess(data, params))
        {
            return std::nullopt;
        }
        break;
    case BuiltInFit::Log:
    {
        if (data.x.front() <= 0)
        {
            return std::nullopt;
        }
        std::vector<double> logX(data.x.size());
        std::ranges::transform(data.x, logX.begin(), [](double value) { return std::log(value); });
        if (!logarithmicLineFit(logX, data.y, dialect, params[0], params[1]))
        {
            return std::nullopt;
        }
        break;
    }
    case BuiltInFit::Power:
    {
        if (data.x.front() <= 0 || data.minimum <= 0)
        {
            return std::nullopt;
        }
        std::vector<double> logX(data.x.size());
        std::vector<double> logY(data.y.size());
        std::ranges::transform(data.x, logX.begin(), [](double value) { return std::log(value); });
        std::ranges::transform(data.y, logY.begin(), [](double value) { return std::log(value); });
        double slope = 0;
        double intercept = 0;
        if (!logarithmicLineFit(logX, logY, dialect, slope, intercept))
        {
            return std::nullopt;
        }
        params[0] = std::exp(intercept);
        params[1] = slope;
        break;
    }
    default:
        return std::nullopt;
    }
    // Tracker starts from NaN values and then skips the fit; Corrected keeps the current values instead.
    if (dialect == FitDialect::Corrected && !std::ranges::all_of(params, [](double value) { return std::isfinite(value); }))
    {
        return std::nullopt;
    }
    return params;
}

std::optional<std::vector<double>>
hysteresisSineGuess(BuiltInFit kind, std::span<const double> x, std::span<const double> y, std::span<const double> fallback)
{
    std::vector<double> params(fallback.begin(), fallback.end());
    if ((kind != BuiltInFit::Sinusoid && kind != BuiltInFit::DampedSine) || params.empty() || x.size() < params.size())
    {
        return std::nullopt;
    }
    const SortedData data = sortData(x, y, FitDialect::Corrected);
    if (hysteresisCrossings(data, params) < 2 || !std::ranges::all_of(params, [](double value) { return std::isfinite(value); }))
    {
        return std::nullopt;
    }
    return params;
}

} // namespace fit_detail
} // namespace motrack::science
