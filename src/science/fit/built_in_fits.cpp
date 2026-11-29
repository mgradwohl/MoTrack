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

/// Corrected's guess for A*exp(B*x)+C. Tracker's takes the offset from three points and keeps it below all the data, so
/// it misses every curve whose offset is above them, such as A*(1-exp(-x)) (osp#71), and it takes the margin from the
/// range of x, so it is far off for small y (osp#70). Three noisy points can also bend the wrong way (#426).
///
/// For a fixed rate, A and C are a linear least-squares problem, so only the rate has to be searched. This tries rates
/// of both signs and the rate through Tracker's three points, which is exact for evenly spaced data without noise,
/// keeps the one that leaves the smallest deviation from all the data and refines it. The other rates are multiples of
/// 1 / (range of x), so the guess does not depend on the units of x or y, and nothing decides on which
/// side of the data the offset is. A fixed parameter keeps its value, and only the others are solved for or searched.
/// False when no rate gives a finite guess, as for constant y, or when `poll` stops it.
bool correctedExponentialGuess(const SortedData& data,
                               std::span<const std::optional<double>> fixed,
                               std::vector<double>& params,
                               const std::function<bool(std::size_t)>& poll)
{
    constexpr double SLOWEST = 1e-3;
    constexpr double FASTEST = 100.0;
    constexpr double RATIO = 1.35;
    constexpr int REFINEMENTS = 40;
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
    double best = 0;
    bool stopped = false;
    // Every pass goes through the data in blocks, so that long data can be cancelled during a pass too.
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
    // The deviation with the best A and C for a rate of size / rangeX; keeps the smallest one's parameters.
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
        double scale = 0; // Of the basis plus 1, in units of rangeY.
        double level = 0; // The offset above the smallest y, in units of rangeY.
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
        }
        const bool bothFree = !fixedMagnitude && !fixedOffset;
        double deviation = 0;
        forEachPoint(
            [&](std::size_t i)
            {
                // About the means when both are free, which keeps the digits of a slow rate.
                const double difference =
                    bothFree ? (y[i] - meanY) - (scale * (basis[i] - meanBasis)) : y[i] - ((scale * (basis[i] + 1)) + level);
                deviation += difference * difference;
            });
        if (stopped)
        {
            return std::numeric_limits<double>::infinity();
        }
        const double magnitude = fixedMagnitude ? *fixedMagnitude : scale * rangeY * std::exp(-rate * reference);
        double offset = fixedOffset ? *fixedOffset : data.minimum + (rangeY * level);
        if (!std::isfinite(rate) || !std::isfinite(magnitude) || !std::isfinite(offset) || !std::isfinite(deviation))
        {
            return std::numeric_limits<double>::infinity();
        }
        if (deviation < smallest)
        {
            // At a very slow rate A and C are huge and nearly cancel, so each point of the curve with the rounded
            // parameters is off by up to about EPSILON * |A|. That can make the curve much worse than the exact one, and
            // by luck also better than the best curve there is, at a rate that has nothing to do with the data. So a
            // rate counts as the worse of the two: its exact curve keeps luck from winning, and the rounded one keeps
            // out parameters that cannot be used.
            // Rounding A moves the whole curve up or down. The best offset for the stored A and B takes that back, as
            // far as C can be stored. Only for a small B * x, as in the check against the line: there this sum keeps its
            // digits, and elsewhere A is not much larger than the values of the curve.
            constexpr double SMALL_EXPONENT = 0.5;
            if (!fixedOffset && std::abs(rate) * std::max(std::abs(sx.front()), std::abs(sx.back())) <= SMALL_EXPONENT)
            {
                double mean = 0; // Of the data less the changing part of the curve, above the smallest y.
                forEachPoint([&](std::size_t i) { mean += ((data.y[i] - data.minimum) - (magnitude * std::expm1(rate * sx[i]))) / count; });
                const double best = (mean + data.minimum) - magnitude;
                offset = std::isfinite(best) ? best : offset;
            }
            double rounded = 0;
            forEachPoint(
                [&](std::size_t i)
                {
                    const double difference = (data.y[i] - ((magnitude * std::exp(rate * sx[i])) + offset)) / rangeY;
                    rounded += difference * difference;
                });
            // The deviation is below the smallest one already. A rounded one that is NaN, where the curve is undefined,
            // is not, and std::max would leave it out.
            if (!stopped && rounded < smallest)
            {
                smallest = std::max(deviation, rounded);
                best = size;
                params = {magnitude, rate, offset};
            }
        }
        return deviation;
    };
    if (fixedRate)
    {
        static_cast<void>(deviationAt(*fixedRate * rangeX));
        return !stopped && std::isfinite(smallest);
    }
    double size = SLOWEST;
    while (size <= FASTEST && !stopped)
    {
        static_cast<void>(deviationAt(-size));
        static_cast<void>(deviationAt(size));
        size *= RATIO;
    }
    const auto [mid, tail, offset] = threePoints(data);
    const double threePointRate = std::log((data.y[tail] - offset) / (data.y[0] - offset)) / (sx[tail] - sx[0]);
    if (std::isfinite(threePointRate) && threePointRate != 0)
    {
        static_cast<void>(deviationAt(threePointRate * rangeX));
    }
    if (!std::isfinite(smallest))
    {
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
    if (std::abs(best) <= SLOWEST)
    {
        refine(0, SLOWEST * RATIO);
        refine(0, -SLOWEST * RATIO);
    }
    else
    {
        refine(best / RATIO, best * RATIO);
    }
    return !stopped;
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

std::optional<std::vector<double>> initialGuess(BuiltInFit kind,
                                                std::span<const double> x,
                                                std::span<const double> y,
                                                std::span<const double> fallback,
                                                FitDialect dialect,
                                                std::span<const std::optional<double>> fixed,
                                                const std::function<bool(std::size_t)>& poll)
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
        else if (!correctedExponentialGuess(data, fixed, params, poll))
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
