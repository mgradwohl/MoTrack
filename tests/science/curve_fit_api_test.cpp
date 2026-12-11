#include "science/analysis/data_analysis.hpp"
#include "science/expression.hpp"
#include "science/fit/curve_fit.hpp"
#include "science/fit/fit_internal.hpp"
#include "science/fit/minimizers.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <numbers>
#include <numeric>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

// Public-API behavior of the curve-fit kernel that the Java oracle (curve_fit_test.cpp) does not
// pin down: argument validation, statuses, cancellation and independent closed-form results.

namespace
{

using motrack::science::ALL_BUILT_IN_FITS;
using motrack::science::BuiltInFit;
using motrack::science::builtInFit;
using motrack::science::fitCurve;
using motrack::science::FitDialect;
using motrack::science::FitFunction;
using motrack::science::FitMethod;
using motrack::science::FitOptions;
using motrack::science::FitResult;
using motrack::science::FitStart;
using motrack::science::FitStatus;
using motrack::science::UncertaintyStatus;

constexpr double NOT_A_NUMBER = std::numeric_limits<double>::quiet_NaN();
constexpr double INFINITE = std::numeric_limits<double>::infinity();
constexpr std::array DIALECTS = {FitDialect::Tracker, FitDialect::Corrected};

std::vector<double> grid(double start, double step, std::size_t count)
{
    std::vector<double> x(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        x[i] = start + (static_cast<double>(i) * step);
    }
    return x;
}

std::vector<double> evaluate(const FitFunction& f, std::span<const double> parameters, std::span<const double> x)
{
    std::vector<double> y;
    for (const double xi : x)
    {
        y.push_back(f.model(xi, parameters));
    }
    return y;
}

/// A deterministic zero-mean wiggle in place of random noise.
std::vector<double> wiggle(std::vector<double> y, double size)
{
    for (std::size_t i = 0; i < y.size(); ++i)
    {
        y[i] += size * std::sin((1.7 * static_cast<double>(i)) + 0.3);
    }
    return y;
}

motrack::science::FitParameter parameter(const std::string& name, double value)
{
    return {.name = name, .value = value, .description = {}};
}

FitFunction withValues(FitFunction f, std::span<const double> values)
{
    for (std::size_t i = 0; i < values.size(); ++i)
    {
        f.parameters[i].value = values[i];
    }
    return f;
}

FitOptions options(FitDialect dialect, FitStart start = FitStart::FromScratch)
{
    FitOptions result;
    result.dialect = dialect;
    result.start = start;
    return result;
}

void expectNear(std::span<const double> expected, std::span<const double> actual, double relative)
{
    ASSERT_EQ(expected.size(), actual.size());
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        EXPECT_NEAR(expected[i], actual[i], relative * std::max(1.0, std::abs(expected[i]))) << "parameter " << i;
    }
}

TEST(CurveFit, BuiltInListsAndNames)
{
    std::vector<BuiltInFit> menu(motrack::science::TRACKER_FIT_MENU_ORDER.begin(), motrack::science::TRACKER_FIT_MENU_ORDER.end());
    std::vector<BuiltInFit> all(ALL_BUILT_IN_FITS.begin(), ALL_BUILT_IN_FITS.end());
    std::ranges::sort(menu);
    std::ranges::sort(all);
    EXPECT_EQ(menu, all);
    EXPECT_EQ(motrack::science::builtInFitDisplayName(BuiltInFit::Sinusoid), "Sine");
    EXPECT_EQ(motrack::science::builtInFitDisplayName(BuiltInFit::DampedSine), "Damped Sine");
    for (const BuiltInFit kind : ALL_BUILT_IN_FITS)
    {
        const FitFunction f = builtInFit(kind);
        EXPECT_FALSE(motrack::science::builtInFitDisplayName(kind).empty());
        EXPECT_EQ(f.builtIn, kind);
        EXPECT_TRUE(static_cast<bool>(f.model));
    }
}

TEST(CurveFit, PolynomialsOfHigherDegree)
{
    EXPECT_FALSE(motrack::science::polynomialFit(0));
    EXPECT_FALSE(motrack::science::polynomialFit(6));
    const auto quartic = motrack::science::polynomialFit(4);
    const auto quintic = motrack::science::polynomialFit(5);
    if (!quartic || !quintic)
    {
        ADD_FAILURE() << "degree 4 and 5 polynomials are supported";
        return;
    }
    EXPECT_EQ(quartic->name, "Poly4");
    EXPECT_EQ(quartic->expression, "A*x^4+B*x^3+C*x^2+D*x+E");
    EXPECT_FALSE(quartic->builtIn);
    EXPECT_EQ(quintic->parameters.back().name, "F");
    const std::vector<double> truth = {0.25, -0.5, 1.5, 2.0, -3.0, 0.75};
    const auto x = grid(-1.0, 0.125, 21);
    const auto y = evaluate(*quintic, truth, x);
    for (const FitDialect dialect : DIALECTS)
    {
        const FitResult result = fitCurve(*quintic, x, y, options(dialect));
        EXPECT_EQ(result.status, FitStatus::Fitted);
        EXPECT_EQ(result.method, FitMethod::ClosedForm);
        expectNear(truth, result.parameters, 1e-9);
    }
}

TEST(CurveFit, RejectsInconsistentRequests)
{
    const FitFunction line = builtInFit(BuiltInFit::Line);
    const std::vector<double> x = {0, 1, 2};
    const std::vector<double> y = {1, 3, 5};
    EXPECT_EQ(fitCurve(line, x, std::span<const double>(y).first(2)).status, FitStatus::InvalidRequest);
    FitOptions badFixed;
    badFixed.fixed = {true};
    EXPECT_EQ(fitCurve(line, x, y, badFixed).status, FitStatus::InvalidRequest);
    FitOptions badFallback;
    badFallback.scratchFallback = {1.0};
    EXPECT_EQ(fitCurve(line, x, y, badFallback).status, FitStatus::InvalidRequest);
    FitFunction noModel = builtInFit(BuiltInFit::Gaussian);
    noModel.model = nullptr;
    EXPECT_EQ(fitCurve(noModel, x, y).status, FitStatus::InvalidRequest);
    FitFunction wrongDegree = line;
    wrongDegree.polynomialDegree = 2;
    const FitResult invalid = fitCurve(wrongDegree, x, y);
    EXPECT_EQ(invalid.status, FitStatus::InvalidRequest);
    EXPECT_EQ(invalid.parameters, (std::vector<double>{0.0, 0.0}));
    EXPECT_TRUE(std::isnan(invalid.rmsDeviation));
}

TEST(CurveFit, LineMatchesClosedFormStandardErrors)
{
    // Independent ordinary least squares: slope, intercept, their standard errors and covariance.
    const auto x = grid(0.5, 0.25, 15);
    std::vector<double> y(x.size());
    std::ranges::transform(x, y.begin(), [](double xi) { return (1.75 * xi) - 0.4; });
    y = wiggle(y, 0.05);
    const auto n = static_cast<double>(x.size());
    double meanX = 0;
    double meanY = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        meanX += x[i] / n;
        meanY += y[i] / n;
    }
    double sxx = 0;
    double sxy = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        sxx += (x[i] - meanX) * (x[i] - meanX);
        sxy += (x[i] - meanX) * (y[i] - meanY);
    }
    const double slope = sxy / sxx;
    const double intercept = meanY - (slope * meanX);
    double ssr = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        const double r = y[i] - ((slope * x[i]) + intercept);
        ssr += r * r;
    }
    const double s2 = ssr / (n - 2);
    const double slopeError = std::sqrt(s2 / sxx);
    const double interceptError = std::sqrt(s2 * ((1 / n) + (meanX * meanX / sxx)));
    for (const FitDialect dialect : DIALECTS)
    {
        SCOPED_TRACE(static_cast<int>(dialect));
        const FitResult result = fitCurve(builtInFit(BuiltInFit::Line), x, y, options(dialect));
        ASSERT_EQ(result.status, FitStatus::Fitted);
        expectNear(std::vector<double>{slope, intercept}, result.parameters, 1e-12);
        ASSERT_EQ(result.uncertainties.size(), 2U);
        EXPECT_NEAR(result.uncertainties[0], slopeError, 1e-6 * slopeError);
        EXPECT_NEAR(result.uncertainties[1], interceptError, 1e-6 * interceptError);
        EXPECT_EQ(result.uncertaintyStatus, (std::vector{UncertaintyStatus::Estimated, UncertaintyStatus::Estimated}));
        EXPECT_NEAR(result.rmsDeviation, std::sqrt(ssr / n), 1e-12);
        ASSERT_EQ(result.uncertaintyBand.size(), 4U);
        EXPECT_NEAR(result.uncertaintyBand[0][0], slope - slopeError, 1e-6 * slopeError);
        if (dialect == FitDialect::Corrected)
        {
            // Holding the slope one sigma low, least squares raises the intercept by x-bar sigma.
            EXPECT_NEAR(result.uncertaintyBand[0][1], intercept + (meanX * slopeError), 1e-6 * interceptError);
        }
        else
        {
            // Tracker keeps the best-fit intercept (its inner `continue` discards the refit).
            EXPECT_EQ(result.uncertaintyBand[0][1], result.parameters[1]);
        }
        const double r = sxy / std::sqrt(sxx * (sxy * sxy / sxx + ssr));
        EXPECT_NEAR(result.correlation, r * r, 1e-12);
    }
}

TEST(CurveFit, ExactSyntheticDataRecoversParameters)
{
    struct Case
    {
        BuiltInFit kind;
        std::vector<double> truth;
        std::vector<double> x;
        FitStart start;
    };
    const std::vector<Case> cases = {
        {.kind = BuiltInFit::Gaussian, .truth = {2.0, 0.7, 0.3}, .x = grid(0, 0.08, 21), .start = FitStart::FromScratch},
        {.kind = BuiltInFit::Exponential, .truth = {1.5, -2.0, 0.25}, .x = grid(0, 0.1, 21), .start = FitStart::FromScratch},
        {.kind = BuiltInFit::Sinusoid, .truth = {0.8, 3.0, 0.4, -0.2}, .x = grid(0, 0.1, 40), .start = FitStart::FromScratch},
        {.kind = BuiltInFit::DampedSine, .truth = {1.5, 5.0, 0.2, 0.05, -0.5}, .x = grid(0, 0.05, 60), .start = FitStart::FromCurrent},
        {.kind = BuiltInFit::Power, .truth = {2.5, 0.75}, .x = grid(0.5, 0.25, 15), .start = FitStart::FromScratch},
        {.kind = BuiltInFit::Log, .truth = {1.2, -0.3}, .x = grid(0.5, 0.25, 15), .start = FitStart::FromScratch},
        {.kind = BuiltInFit::Cubic, .truth = {0.3, -0.6, 0.1, 1.0}, .x = grid(-2, 0.2, 21), .start = FitStart::FromScratch},
    };
    for (const Case& c : cases)
    {
        const FitFunction f = builtInFit(c.kind);
        const auto y = evaluate(f, c.truth, c.x);
        std::vector<double> start = c.truth;
        for (double& value : start)
        {
            value *= 1.03;
        }
        for (const FitDialect dialect : DIALECTS)
        {
            SCOPED_TRACE(f.name + (dialect == FitDialect::Tracker ? " tracker" : " corrected"));
            const FitResult result =
                fitCurve(c.start == FitStart::FromCurrent ? withValues(f, start) : f, c.x, y, options(dialect, c.start));
            EXPECT_TRUE(result.status == FitStatus::Fitted || result.status == FitStatus::NotImproved);
            expectNear(c.truth, result.parameters, 1e-6);
            EXPECT_LT(result.rmsDeviation, 1e-6);
            EXPECT_FALSE(result.nonRealValues);
        }
    }
}

TEST(CurveFit, StatusesWithoutAFit)
{
    const auto x = grid(0, 0.5, 10);
    const auto y = wiggle(grid(1, 0.5, 10), 0.1);
    for (const FitDialect dialect : DIALECTS)
    {
        SCOPED_TRACE(static_cast<int>(dialect));
        FitOptions manual = options(dialect, FitStart::FromCurrent);
        manual.autofit = false;
        const FitFunction gaussian = withValues(builtInFit(BuiltInFit::Gaussian), std::vector<double>{2, 1, 0.5});
        const FitResult evaluated = fitCurve(gaussian, std::span<const double>(x).first(2), std::span<const double>(y).first(2), manual);
        EXPECT_EQ(evaluated.status, FitStatus::Manual);
        EXPECT_EQ(evaluated.parameters, (std::vector<double>{2, 1, 0.5}));
        // Without autofit the deviation is reported even with more parameters than points.
        EXPECT_TRUE(std::isfinite(evaluated.rmsDeviation));
        EXPECT_TRUE(evaluated.uncertainties.empty());

        FitOptions allFixed = options(dialect, FitStart::FromCurrent);
        allFixed.fixed = {true, true, true};
        EXPECT_EQ(fitCurve(gaussian, x, y, allFixed).status, FitStatus::NothingToFit);
        FitFunction constant;
        constant.name = "Twice";
        constant.expression = "2*x";
        constant.model = [](double xi, std::span<const double>)
        {
            return 2 * xi;
        };
        const FitResult none = fitCurve(constant, x, y, options(dialect));
        EXPECT_EQ(none.status, FitStatus::NothingToFit);
        EXPECT_TRUE(std::isfinite(none.rmsDeviation));

        const FitResult few = fitCurve(
            builtInFit(BuiltInFit::Cubic), std::span<const double>(x).first(3), std::span<const double>(y).first(3), options(dialect));
        EXPECT_EQ(few.status, FitStatus::TooFewPoints);
        EXPECT_TRUE(std::isnan(few.rmsDeviation));
        const FitResult fewUser = fitCurve(
            gaussian, std::span<const double>(x).first(2), std::span<const double>(y).first(2), options(dialect, FitStart::FromCurrent));
        EXPECT_EQ(fewUser.status, FitStatus::TooFewPoints);
        EXPECT_EQ(fewUser.method, FitMethod::None);

        FitFunction root;
        root.name = "Root";
        root.expression = "A*sqrt(x-B)";
        root.parameters = {parameter("A", 1.0), parameter("B", 2.0)};
        root.model = [](double xi, std::span<const double> p)
        {
            return p[0] * std::sqrt(xi - p[1]);
        };
        const FitResult undefined = fitCurve(root, x, y, options(dialect, FitStart::FromCurrent));
        EXPECT_EQ(undefined.status, FitStatus::UndefinedAtStart);
        EXPECT_TRUE(undefined.nonRealValues);
        EXPECT_TRUE(std::isnan(undefined.rmsDeviation));
    }
}

TEST(CurveFit, DegenerateAndInvalidData)
{
    const std::vector<double> sameX(5, 0.7);
    const auto y = grid(1, 0.25, 5);
    const FitResult corrected = fitCurve(builtInFit(BuiltInFit::Parabola), sameX, y, options(FitDialect::Corrected));
    EXPECT_EQ(corrected.status, FitStatus::DegenerateData);
    EXPECT_EQ(corrected.parameters, (std::vector<double>{0, 0, 0}));
    EXPECT_TRUE(corrected.uncertainties.empty());
    const FitResult tracker = fitCurve(builtInFit(BuiltInFit::Line),
                                       std::span<const double>(sameX).first(4),
                                       std::span<const double>(y).first(4),
                                       options(FitDialect::Tracker));
    EXPECT_EQ(tracker.status, FitStatus::DegenerateData);
    EXPECT_TRUE(std::isnan(tracker.parameters[0]));

    // Non-finite rows: Tracker repeats the last rows (Dataset.append), Corrected drops them.
    const std::vector<double> x = {0, 1, NOT_A_NUMBER, 3, 4, 5};
    const std::vector<double> yy = {1, 3, 5, INFINITE, 9, 11};
    EXPECT_EQ(fitCurve(builtInFit(BuiltInFit::Line), x, yy, options(FitDialect::Tracker)).points, 6U);
    const FitResult finite = fitCurve(builtInFit(BuiltInFit::Line), x, yy, options(FitDialect::Corrected));
    EXPECT_EQ(finite.points, 4U);
    expectNear(std::vector<double>{2, 1}, finite.parameters, 1e-12);

    const FitResult empty = fitCurve(builtInFit(BuiltInFit::Line), std::span<const double>{}, std::span<const double>{});
    EXPECT_EQ(empty.points, 0U);
    EXPECT_TRUE(std::isnan(empty.rmsDeviation));
    EXPECT_TRUE(std::isnan(empty.correlation));
}

TEST(CurveFit, ConstantDataDiscardsUncertainties)
{
    // A Gaussian cannot reproduce constant data exactly, so its uncertainties exist before
    // doLinearRegression discards them; Tracker keeps drawing the band, Corrected drops it.
    const auto x = grid(0, 0.1, 12);
    const std::vector<double> y(12, 1.5);
    const FitFunction gaussian = withValues(builtInFit(BuiltInFit::Gaussian), std::vector<double>{1.4, 0.55, 2.0});
    const FitResult tracker = fitCurve(gaussian, x, y, options(FitDialect::Tracker, FitStart::FromCurrent));
    const FitResult corrected = fitCurve(gaussian, x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_TRUE(tracker.uncertainties.empty());
    EXPECT_TRUE(corrected.uncertainties.empty());
    EXPECT_TRUE(std::isnan(tracker.correlation));
    EXPECT_FALSE(tracker.uncertaintyBand.empty());
    EXPECT_TRUE(corrected.uncertaintyBand.empty());
}

TEST(CurveFit, CorrelationAndDiscardedUncertaintiesAreDecidedSeparately)
{
    // A Corrected fit takes R-squared and its test for constant data from the corrected correlation. It also discards
    // uncertainties where only Tracker's test finds the data constant (#426). A Tracker fit keeps Tracker's decisions.
    struct Case
    {
        const char* name;
        std::vector<double> y;
        bool correctedHasCorrelation;
        bool correctedHasUncertainties;
    };
    const auto x = grid(0, 1.0 / 30.0, 12);
    const std::vector<double> shape{2, 1, 4, 3, 7, 5, 8, 6, 9, 12, 10, 11};
    const auto sized = [&shape](double size)
    {
        std::vector<double> y;
        y.reserve(shape.size());
        std::ranges::transform(shape, std::back_inserter(y), [size](double value) { return value * size; });
        return y;
    };
    std::vector<double> lastBit(12, 1.5);
    lastBit[5] = std::nextafter(1.5, 2.0);
    const std::array cases{
        Case{.name = "ordinary", .y = sized(1.0), .correctedHasCorrelation = true, .correctedHasUncertainties = true},
        // Tracker's rounded mean misses that this is constant.
        Case{.name = "constant 0.1",
             .y = std::vector<double>(12, 0.1),
             .correctedHasCorrelation = false,
             .correctedHasUncertainties = false},
        // Squares underflow, so Tracker calls this constant although it varies.
        Case{.name = "1e-170", .y = sized(1e-170), .correctedHasCorrelation = true, .correctedHasUncertainties = false},
        // One value differs in its last bit, so this varies.
        Case{.name = "last bit", .y = lastBit, .correctedHasCorrelation = true, .correctedHasUncertainties = true},
    };
    bool trackerMissedConstant = false;
    bool trackerCalledVaryingDataConstant = false;
    for (const auto& item : cases)
    {
        SCOPED_TRACE(item.name);
        const auto exact = motrack::science::correctedLinearCorrelation(x, item.y);
        const auto kernel = motrack::science::linearCorrelation(x, item.y);
        const FitResult tracker = fitCurve(builtInFit(BuiltInFit::Line), x, item.y, options(FitDialect::Tracker, FitStart::FromScratch));
        const FitResult corrected =
            fitCurve(builtInFit(BuiltInFit::Line), x, item.y, options(FitDialect::Corrected, FitStart::FromScratch));

        // Bit for bit, NaN included.
        EXPECT_EQ(std::bit_cast<std::uint64_t>(tracker.correlation), std::bit_cast<std::uint64_t>(kernel.rSquared));
        EXPECT_EQ(tracker.uncertainties.empty(), kernel.constant);
        EXPECT_EQ(std::bit_cast<std::uint64_t>(corrected.correlation), std::bit_cast<std::uint64_t>(exact.rSquared));
        EXPECT_EQ(std::isfinite(corrected.correlation), item.correctedHasCorrelation);
        EXPECT_EQ(!corrected.uncertainties.empty(), item.correctedHasUncertainties);
        EXPECT_EQ(corrected.uncertainties.empty(), exact.constant || kernel.constant);
        trackerMissedConstant |= exact.constant && !kernel.constant;
        trackerCalledVaryingDataConstant |= kernel.constant && !exact.constant;
    }
    EXPECT_TRUE(trackerMissedConstant) << "No case shows constant data that Tracker's test misses";
    EXPECT_TRUE(trackerCalledVaryingDataConstant) << "No case shows varying data that Tracker's test calls constant";
}

TEST(CurveFit, ScratchFallbackSuppliesTheDampedSineRate)
{
    const FitFunction damped = builtInFit(BuiltInFit::DampedSine);
    const auto x = grid(0, 0.05, 60);
    const auto y = evaluate(damped, std::vector<double>{1.5, 5.0, 0.2, 0.05, -0.5}, x);
    for (const FitDialect dialect : DIALECTS)
    {
        FitOptions guess = options(dialect);
        guess.autofit = false;
        EXPECT_EQ(fitCurve(damped, x, y, guess).parameters[4], 0.0);
        guess.scratchFallback = {1, 1, 0, 0, -0.4};
        const FitResult result = fitCurve(damped, x, y, guess);
        EXPECT_EQ(result.parameters[4], -0.4);
        EXPECT_NE(result.parameters[0], 1.0);
    }
}

TEST(CurveFit, FixedParametersKeepTheirValues)
{
    const auto x = grid(0, 0.2, 16);
    const FitFunction exponential = builtInFit(BuiltInFit::Exponential);
    const auto y = wiggle(evaluate(exponential, std::vector<double>{2.0, -1.2, 0.4}, x), 0.01);
    for (const FitDialect dialect : DIALECTS)
    {
        FitOptions fixedOffset = options(dialect, FitStart::FromCurrent);
        fixedOffset.fixed = {false, false, true};
        const FitResult result = fitCurve(withValues(exponential, std::vector<double>{1.8, -1.0, 0.4}), x, y, fixedOffset);
        EXPECT_EQ(result.status, FitStatus::Fitted);
        EXPECT_EQ(result.parameters[2], 0.4);
        ASSERT_EQ(result.uncertainties.size(), 3U);
        EXPECT_TRUE(std::isnan(result.uncertainties[2]));
        EXPECT_EQ(result.uncertaintyStatus[2], UncertaintyStatus::Fixed);
        EXPECT_EQ(result.uncertaintyBand.size(), 4U);
        for (const auto& set : result.uncertaintyBand)
        {
            EXPECT_EQ(set[2], 0.4);
        }
    }
}

TEST(CurveFit, EveryFitWithoutAValidPointHasTooFewPoints)
{
    // No points, and two rows that are both dropped. One of these fits once read the first of no points, which crashed in
    // both dialects. These results are the same as before the exponential fit was changed (#426). A user's function goes
    // through the same steps after its fit.
    constexpr double NONE = std::numeric_limits<double>::quiet_NaN();
    FitFunction user;
    user.expression = "A*exp(B*x)+C";
    user.parameters = {parameter("A", 1), parameter("B", -1), parameter("C", 0)};
    user.model = [](double x, std::span<const double> p)
    {
        return (p[0] * std::exp(p[1] * x)) + p[2];
    };
    for (const FitDialect dialect : DIALECTS)
    {
        for (const FitStart start : {FitStart::FromScratch, FitStart::FromCurrent})
        {
            for (const bool dropped : {false, true})
            {
                for (const bool fixedFirst : {false, true})
                {
                    SCOPED_TRACE(testing::Message() << "user " << static_cast<int>(dialect) << ' ' << static_cast<int>(start) << ' '
                                                    << dropped << ' ' << fixedFirst);
                    FitOptions settings = options(dialect, start);
                    settings.fixed = {fixedFirst, false, false};
                    const std::vector<double> x = dropped ? std::vector<double>{NONE, 1} : std::vector<double>{};
                    const std::vector<double> y = dropped ? std::vector<double>{1, NONE} : std::vector<double>{};
                    const FitResult result = fitCurve(user, x, y, settings);
                    EXPECT_EQ(result.status, FitStatus::TooFewPoints);
                    EXPECT_TRUE(std::isnan(result.rmsDeviation));
                    EXPECT_TRUE(result.uncertainties.empty());
                    EXPECT_TRUE(result.uncertaintyBand.empty());
                }
            }
        }
    }
    for (const BuiltInFit kind : {BuiltInFit::Line,
                                  BuiltInFit::Parabola,
                                  BuiltInFit::Cubic,
                                  BuiltInFit::Gaussian,
                                  BuiltInFit::Exponential,
                                  BuiltInFit::Sinusoid,
                                  BuiltInFit::DampedSine,
                                  BuiltInFit::Power,
                                  BuiltInFit::Log})
    {
        for (const FitDialect dialect : DIALECTS)
        {
            for (const FitStart start : {FitStart::FromScratch, FitStart::FromCurrent})
            {
                for (const bool dropped : {false, true})
                {
                    for (const bool fixedFirst : {false, true})
                    {
                        SCOPED_TRACE(testing::Message() << static_cast<int>(kind) << ' ' << static_cast<int>(dialect) << ' '
                                                        << static_cast<int>(start) << ' ' << dropped << ' ' << fixedFirst);
                        const FitFunction f = builtInFit(kind);
                        FitOptions settings = options(dialect, start);
                        settings.fixed.assign(f.parameters.size(), false);
                        settings.fixed.front() = fixedFirst;
                        const std::vector<double> x = dropped ? std::vector<double>{NONE, 1} : std::vector<double>{};
                        const std::vector<double> y = dropped ? std::vector<double>{1, NONE} : std::vector<double>{};
                        const FitResult result = fitCurve(f, x, y, settings);
                        EXPECT_EQ(result.status, FitStatus::TooFewPoints);
                        EXPECT_TRUE(std::isnan(result.rmsDeviation));
                        EXPECT_TRUE(result.uncertainties.empty());
                        EXPECT_TRUE(result.uncertaintyBand.empty());
                    }
                }
            }
        }
    }
}

TEST(CurveFit, CancellationStopsBeforeOrDuringTheFit)
{
    const auto x = grid(0, 0.1, 30);
    const FitFunction sine = builtInFit(BuiltInFit::Sinusoid);
    const auto y = wiggle(evaluate(sine, std::vector<double>{1, 3, 0.5, 0}, x), 0.02);
    FitOptions immediately;
    immediately.cancelled = []
    {
        return true;
    };
    const FitResult stopped = fitCurve(sine, x, y, immediately);
    EXPECT_EQ(stopped.status, FitStatus::Cancelled);
    EXPECT_EQ(stopped.parameters, (std::vector<double>{1, 1, 0, 0}));
    for (const int polls : {1, 2, 5})
    {
        int calls = 0;
        FitOptions later;
        later.cancelled = [&calls, polls]
        {
            return ++calls > polls;
        };
        EXPECT_EQ(fitCurve(sine, x, y, later).status, FitStatus::Cancelled) << polls;
    }
    FitOptions never;
    never.cancelled = []
    {
        return false;
    };
    EXPECT_EQ(fitCurve(sine, x, y, never).status, FitStatus::Fitted);
}

TEST(CurveFit, CancellationIsPolledDuringAMinimization)
{
    // A large damped-sine fit: once the callback returns true, the fit ends within a few thousand model
    // evaluations rather than after the minimizer or the uncertainty refits finish.
    const auto x = grid(0, 0.001, 5000);
    const FitFunction damped = builtInFit(BuiltInFit::DampedSine);
    const auto y = wiggle(evaluate(damped, std::vector<double>{2, 6, 0.3, 0.1, -0.8}, x), 0.05);
    for (const FitDialect dialect : DIALECTS)
    {
        for (const std::size_t limit : {std::size_t{20'000}, std::size_t{200'000}, std::size_t{2'000'000}})
        {
            std::size_t evaluations = 0;
            FitFunction counted = damped;
            counted.model = [&evaluations, model = damped.model](double xi, std::span<const double> p)
            {
                ++evaluations;
                return model(xi, p);
            };
            FitOptions stop = options(dialect);
            stop.cancelled = [&evaluations, limit]
            {
                return evaluations > limit;
            };
            const FitResult result = fitCurve(counted, x, y, stop);
            EXPECT_EQ(result.status, FitStatus::Cancelled) << limit;
            EXPECT_LE(evaluations, limit + 4096 + (3 * x.size())) << limit;
        }
    }
}

/// Whether the fitted model is defined at every x.
bool definedEverywhere(const FitFunction& f, const FitResult& result, std::span<const double> x)
{
    return std::ranges::none_of(x, [&](double xi) { return std::isnan(f.model(xi, result.parameters)); });
}

TEST(CurveFit, NonRealValuesAreReported)
{
    // Power with negative x is undefined for a fractional exponent. OSP minimizes with those values as 0
    // and reports the fit; Corrected rejects every exponent that leaves the model undefined on the data.
    const auto x = grid(-1, 0.25, 12);
    const auto y = wiggle(grid(-1.7, 0.4, 12), 0.05);
    const FitFunction power = builtInFit(BuiltInFit::Power);
    const FitResult tracker = fitCurve(power, x, y, options(FitDialect::Tracker));
    EXPECT_EQ(tracker.status, FitStatus::Fitted);
    EXPECT_TRUE(tracker.nonRealValues);
    EXPECT_TRUE(std::isnan(tracker.rmsDeviation));
    const FitResult corrected = fitCurve(power, x, y, options(FitDialect::Corrected));
    EXPECT_TRUE(corrected.status == FitStatus::NotImproved || corrected.status == FitStatus::UndefinedAtStart);
    EXPECT_EQ(corrected.nonRealValues, !definedEverywhere(power, corrected, x));
    // A start that is defined everywhere stays defined.
    const FitResult integer =
        fitCurve(withValues(power, std::vector<double>{1, 2}), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_TRUE(definedEverywhere(power, integer, x));
    EXPECT_FALSE(integer.nonRealValues);
    EXPECT_FALSE(std::isnan(integer.rmsDeviation));
}

TEST(CurveFit, TrackerKeepsTrackersRowCapacity)
{
    // Tracker's data sets keep the last 32 * 16384 rows; Corrected keeps every row.
    constexpr std::size_t CAPACITY = std::size_t{32} * 16384;
    const auto x = grid(0, 1, CAPACITY + 10);
    std::vector<double> y;
    y.reserve(x.size());
    for (const double xi : x)
    {
        y.push_back(xi < 10 ? 50.0 : (2 * xi) + 1);
    }
    const FitFunction line = withValues(builtInFit(BuiltInFit::Line), std::vector<double>{2, 1});
    FitOptions manual = options(FitDialect::Tracker, FitStart::FromCurrent);
    manual.autofit = false;
    const FitResult tracker = fitCurve(line, x, y, manual);
    EXPECT_EQ(tracker.status, FitStatus::Manual);
    EXPECT_EQ(tracker.points, CAPACITY);
    EXPECT_EQ(tracker.rmsDeviation, 0.0);
    manual.dialect = FitDialect::Corrected;
    const FitResult corrected = fitCurve(line, x, y, manual);
    EXPECT_EQ(corrected.points, CAPACITY + 10);
    EXPECT_GT(corrected.rmsDeviation, 0.0);
    // Fitted, Corrected's line is the least-squares line through every row, the first ten included. With
    // x = 0 ... n - 1 and y = 2x + 1 + d, slope = 2 + sum (x - mean x) d / Sxx with Sxx = n (n^2 - 1) / 12,
    // and intercept = 1 + mean d - (slope - 2) mean x (exactly 1.9999999912693367 and 1.003051655188007).
    const auto n = static_cast<double>(x.size());
    const double meanX = (n - 1) / 2;
    double moment = 0;
    double offsets = 0;
    for (std::size_t i = 0; i < 10; ++i)
    {
        const double d = y[i] - ((2 * x[i]) + 1);
        moment += (x[i] - meanX) * d;
        offsets += d;
    }
    const double tilt = moment / (n * ((n * n) - 1) / 12);
    const FitResult fitted = fitCurve(line, x, y, options(FitDialect::Corrected));
    EXPECT_EQ(fitted.status, FitStatus::Fitted);
    ASSERT_EQ(fitted.parameters.size(), 2U);
    EXPECT_NEAR(fitted.parameters[0], 2 + tilt, 1e-13);
    // The intercept cancels terms of size slope * mean x (5e5) when it leaves the scaled coordinates.
    EXPECT_NEAR(fitted.parameters[1], 1 + (offsets / n) - (tilt * meanX), 1e-8);
    EXPECT_LT(fitted.parameters[0], 2 - 1e-9);
    EXPECT_GT(fitted.parameters[1], 1.003);
}

TEST(CurveFit, CorrectedNeverFitsIntoUndefinedValues)
{
    // A*sqrt(x-B) from (1, 0): every B above 1 leaves the first points undefined.
    FitFunction root;
    root.expression = "A*sqrt(x-B)";
    root.parameters = {parameter("A", 1), parameter("B", 0)};
    root.model = [](double x, std::span<const double> p)
    {
        return p[0] * std::sqrt(x - p[1]);
    };
    const auto x = grid(1, 0.5, 20);
    const auto y = wiggle(grid(0.1, 0.2, 20), 0.02);
    const FitResult tracker = fitCurve(root, x, y, options(FitDialect::Tracker, FitStart::FromCurrent));
    EXPECT_EQ(tracker.status, FitStatus::Fitted);
    EXPECT_FALSE(definedEverywhere(root, tracker, x));
    EXPECT_TRUE(std::isnan(tracker.rmsDeviation));
    const FitResult corrected = fitCurve(root, x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(corrected.status, FitStatus::Fitted);
    EXPECT_TRUE(definedEverywhere(root, corrected, x));
    EXPECT_FALSE(corrected.nonRealValues);
    EXPECT_LT(corrected.parameters[1], 1.0);
    double sum = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        const double deviation = y[i] - root.model(x[i], corrected.parameters);
        sum += deviation * deviation;
    }
    EXPECT_DOUBLE_EQ(corrected.rmsDeviation, std::sqrt(sum / static_cast<double>(x.size())));
}

TEST(CurveFit, CorrectedTreatsInfiniteValuesAsUndefined)
{
    // From (1, 100, 0), exp(100 x) overflows to +inf for x > 7.1, so the start is undefined at the last six
    // points. OSP passes the infinity through: Tracker minimizes from an infinite deviation, cannot leave it,
    // and reports a fit with an infinite rms and no warning. Corrected treats +inf like NaN (#311).
    const auto x = grid(0, 0.5, 21);
    FitFunction exponential = builtInFit(BuiltInFit::Exponential);
    const auto y = wiggle(evaluate(exponential, std::vector<double>{1.5, -0.3, 0.2}, x), 0.01);
    exponential = withValues(exponential, std::vector<double>{1, 100, 0});
    ASSERT_TRUE(std::isinf(exponential.model(x.back(), std::vector<double>{1, 100, 0})));
    const FitResult tracker = fitCurve(exponential, x, y, options(FitDialect::Tracker, FitStart::FromCurrent));
    EXPECT_EQ(tracker.status, FitStatus::Fitted);
    EXPECT_TRUE(std::isinf(tracker.rmsDeviation));
    EXPECT_FALSE(tracker.nonRealValues);
    const FitResult corrected = fitCurve(exponential, x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(corrected.status, FitStatus::UndefinedAtStart);
    EXPECT_EQ(corrected.method, FitMethod::None);
    EXPECT_TRUE(corrected.nonRealValues);
    EXPECT_TRUE(std::isnan(corrected.rmsDeviation));
    EXPECT_EQ(corrected.parameters, (std::vector<double>{1, 100, 0}));
    EXPECT_TRUE(corrected.uncertainties.empty());
    // A start defined everywhere fits the same data.
    const FitResult fitted =
        fitCurve(withValues(exponential, std::vector<double>{1, -1, 0}), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(fitted.status, FitStatus::Fitted);
    EXPECT_FALSE(fitted.nonRealValues);
    EXPECT_TRUE(std::isfinite(fitted.rmsDeviation));
    expectNear(std::vector<double>{1.5, -0.3, 0.2}, fitted.parameters, 0.05);
}

TEST(CurveFit, CorrectedTreatsAPowerPoleAsUndefined)
{
    // A*x^B from (1, -1) on data that include x = 0: Math.pow(0, -1) = +inf at the first point.
    const auto x = grid(0, 0.25, 12);
    const FitFunction power = withValues(builtInFit(BuiltInFit::Power), std::vector<double>{1, -1});
    const auto y = wiggle(grid(0.5, 0.2, 12), 0.02);
    ASSERT_TRUE(std::isinf(power.model(0.0, std::vector<double>{1, -1})));
    const FitResult tracker = fitCurve(power, x, y, options(FitDialect::Tracker, FitStart::FromCurrent));
    EXPECT_NE(tracker.status, FitStatus::UndefinedAtStart);
    EXPECT_TRUE(std::isinf(tracker.rmsDeviation));
    EXPECT_FALSE(tracker.nonRealValues);
    const FitResult corrected = fitCurve(power, x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(corrected.status, FitStatus::UndefinedAtStart);
    EXPECT_EQ(corrected.method, FitMethod::None);
    EXPECT_TRUE(corrected.nonRealValues);
    EXPECT_TRUE(std::isnan(corrected.rmsDeviation));
    EXPECT_EQ(corrected.parameters, (std::vector<double>{1, -1}));
    EXPECT_TRUE(corrected.uncertainties.empty());
}

/// Gauss-Newton least squares for A*exp(B*x)+C, solving the 3x3 normal equations by Cramer's rule.
std::vector<double> exponentialLeastSquares(std::span<const double> x, std::span<const double> y, std::vector<double> p)
{
    for (int iteration = 0; iteration < 100; ++iteration)
    {
        std::array<std::array<double, 4>, 3> normal{};
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            const double e = std::exp(p[1] * x[i]);
            const std::array<double, 3> gradient = {e, p[0] * x[i] * e, 1.0};
            const double residual = y[i] - ((p[0] * e) + p[2]);
            for (std::size_t r = 0; r < 3; ++r)
            {
                for (std::size_t c = 0; c < 3; ++c)
                {
                    normal[r][c] += gradient[r] * gradient[c];
                }
                normal[r][3] += gradient[r] * residual;
            }
        }
        const auto determinant = [&normal](std::size_t replaced)
        {
            std::array<std::array<double, 3>, 3> m{};
            for (std::size_t r = 0; r < 3; ++r)
            {
                for (std::size_t c = 0; c < 3; ++c)
                {
                    m[r][c] = normal[r][c == replaced ? 3 : c];
                }
            }
            return (m[0][0] * ((m[1][1] * m[2][2]) - (m[1][2] * m[2][1]))) - (m[0][1] * ((m[1][0] * m[2][2]) - (m[1][2] * m[2][0]))) +
                   (m[0][2] * ((m[1][0] * m[2][1]) - (m[1][1] * m[2][0])));
        };
        const double full = determinant(3);
        for (std::size_t k = 0; k < 3; ++k)
        {
            p[k] += determinant(k) / full;
        }
    }
    return p;
}

TEST(CurveFit, CorrectedKeepsEachMinimizersBestVector)
{
    // Exponential decay with N(0, 0.15) noise (mt19937_64 seeds 1004 and 1008, MSVC's normal_distribution),
    // fitted from scratch. Tracker keeps the last vector Newton evaluated: for seed 1004 a rejected one with
    // twice the deviation of Newton's best, for seed 1008 it restores the start although Newton improved it.
    const std::vector<std::pair<int, std::vector<double>>> datasets = {
        {1004,
         {1.9946816534969869,  1.6306392391790667,  1.1207456988462838,  0.98078120911700117, 0.94618514437685608, 0.73758554128610043,
          0.78467773244802841, 0.56986691816074264, 0.69963565729981103, 0.58437649497472333, 0.25548329339118536, 0.43175015851163023,
          0.51059671799503292, 0.73526458205464951, 0.38419026203740936, 0.37086295563893912, 0.24353157075608994, 0.54896028791349594,
          0.14204507279035641, 0.24177921201921659, 0.37305856464576354}},
        {1008,
         {1.8893983046132545,  1.4226391487150523,  1.2073537394716365,  1.1800108560899472,  1.0071897776340688,  0.84025666532458931,
          0.88296205929575355, 0.44779481277851529, 0.68907246467601968, 0.6530300745917923,  0.54645470920045569, 0.33375085806001714,
          0.20717174698185953, 0.41329035671084996, 0.57461282860075114, 0.10440996783372428, 0.56231074825176286, 0.54149173161255471,
          0.15905831282811889, 0.33711862978386287, 0.11559963826003875}},
    };
    const FitFunction exponential = builtInFit(BuiltInFit::Exponential);
    const auto x = grid(0, 0.1, 21);
    for (const auto& [seed, y] : datasets)
    {
        SCOPED_TRACE(seed);
        const std::vector<double> minimum = exponentialLeastSquares(x, y, {1.5, -2.0, 0.25});
        const FitResult result = fitCurve(exponential, x, y, options(FitDialect::Corrected));
        EXPECT_EQ(result.status, FitStatus::Fitted);
        // The minimizers stop at Tracker's tolerances, close to the exact minimum.
        expectNear(minimum, result.parameters, 1e-5);
        ASSERT_EQ(result.uncertaintyStatus.size(), 3U);
        EXPECT_TRUE(std::ranges::all_of(result.uncertaintyStatus, [](UncertaintyStatus s) { return s == UncertaintyStatus::Estimated; }));
        // The reported deviation is that of the reported parameters.
        double sum = 0;
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            const double deviation = y[i] - exponential.model(x[i], result.parameters);
            sum += deviation * deviation;
        }
        EXPECT_DOUBLE_EQ(result.rmsDeviation, std::sqrt(sum / 21));
        double minimumSum = 0;
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            const double deviation = y[i] - exponential.model(x[i], minimum);
            minimumSum += deviation * deviation;
        }
        EXPECT_NEAR(sum, minimumSum, 1e-9 * minimumSum);
        const FitResult tracker = fitCurve(exponential, x, y, options(FitDialect::Tracker));
        EXPECT_GT(tracker.rmsDeviation, result.rmsDeviation * 1.1);
    }
}

TEST(CurveFit, DegenerateDirectionsAreUndetermined)
{
    const auto x = grid(1, 1, 10);
    std::vector<double> y;
    y.reserve(x.size());
    for (const double xi : x)
    {
        y.push_back(2 * xi);
    }
    y = wiggle(y, 0.1);
    double sxy = 0;
    double sxx = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        sxy += x[i] * y[i];
        sxx += x[i] * x[i];
    }
    const double slope = sxy / sxx;
    // B has no effect: Newton's Hessian is singular, Levenberg-Marquardt fits A, and B stays undetermined.
    FitFunction unused;
    unused.expression = "A*x+0*B";
    unused.parameters = {parameter("A", 1), parameter("B", 1)};
    unused.model = [](double xi, std::span<const double> p)
    {
        return (p[0] * xi) + (0 * p[1]);
    };
    const FitResult tracker = fitCurve(unused, x, y, options(FitDialect::Tracker, FitStart::FromCurrent));
    EXPECT_EQ(tracker.status, FitStatus::Fitted);
    EXPECT_EQ(tracker.parameters[0], 1.0);
    const FitResult fitted = fitCurve(unused, x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(fitted.status, FitStatus::Fitted);
    EXPECT_NEAR(fitted.parameters[0], slope, 1e-9);
    ASSERT_EQ(fitted.uncertaintyStatus.size(), 2U);
    EXPECT_EQ(fitted.uncertaintyStatus[0], UncertaintyStatus::Estimated);
    EXPECT_EQ(fitted.uncertaintyStatus[1], UncertaintyStatus::Undetermined);
    double residuals = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        residuals += (y[i] - (slope * x[i])) * (y[i] - (slope * x[i]));
    }
    // The calibration counts B among the free parameters: sigma_y^2 = SSR / (N - 2).
    EXPECT_NEAR(fitted.uncertainties[0], std::sqrt(residuals / 8 / sxx), 1e-3 * fitted.uncertainties[0]);
    // Only A*B is determined: neither factor has an uncertainty.
    FitFunction product;
    product.expression = "A*B*x";
    product.parameters = {parameter("A", 1), parameter("B", 1)};
    product.model = [](double xi, std::span<const double> p)
    {
        return p[0] * p[1] * xi;
    };
    const FitResult factors = fitCurve(product, x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(factors.status, FitStatus::Fitted);
    EXPECT_NEAR(factors.parameters[0] * factors.parameters[1], slope, 1e-6);
    EXPECT_EQ(factors.uncertaintyStatus,
              (std::vector<UncertaintyStatus>{UncertaintyStatus::Undetermined, UncertaintyStatus::Undetermined}));
    EXPECT_TRUE(factors.uncertaintyBand.empty());
}

TEST(CurveFit, CorrectedReportsAnUnconvergedImprovement)
{
    // A Rosenbrock valley 10^6 times narrower than long, as two residuals: the finite-difference minimizers
    // lower the deviation but cannot follow the valley to its minimum at (1, 1).
    FitFunction valley;
    valley.expression = "valley";
    valley.parameters = {parameter("a", -1.2), parameter("b", 1.0)};
    valley.model = [](double x, std::span<const double> p)
    {
        return x == 0 ? 1e6 * (p[1] - (p[0] * p[0])) : p[0];
    };
    const std::vector<double> x = {0, 1, 0, 1};
    const std::vector<double> y = {0, 1, 0, 1};
    const FitResult tracker = fitCurve(valley, x, y, options(FitDialect::Tracker, FitStart::FromCurrent));
    EXPECT_EQ(tracker.status, FitStatus::NotImproved);
    const FitResult result = fitCurve(valley, x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(result.status, FitStatus::NotConverged);
    EXPECT_EQ(result.method, FitMethod::LevenbergMarquardt);
    EXPECT_LT(result.rmsDeviation, tracker.rmsDeviation);
    EXPECT_GT(std::abs(result.parameters[0] - 1), 0.1);
    EXPECT_EQ(result.uncertainties, (std::vector<double>{0, 0}));
    EXPECT_EQ(result.uncertaintyStatus, (std::vector<UncertaintyStatus>{UncertaintyStatus::Undetermined, UncertaintyStatus::Undetermined}));
    EXPECT_TRUE(result.uncertaintyBand.empty());
}

TEST(CurveFit, CorrectedRunsLevenbergMarquardtFromNewtonsBestVector)
{
    // From (0.5, 0, 1) Newton improves this Lorentzian without converging, so Corrected restarts
    // Levenberg-Marquardt from Newton's best vector until it reaches its tolerance. The same calls,
    // made here directly (this file rounds like the kernel), give the same parameters bit for bit.
    const auto x = grid(-1, 0.125, 25);
    const std::vector<double> y = {
        0.073834932435113562, 0.097634224398582589, 0.083520924240653646, 0.097707775081886133, 0.15304091926405597,
        0.18467131683080823,  0.20394454633902812,  0.28522120115729394,  0.41944015002789953,  0.57245210274895919,
        0.82706333490795148,  1.2829975441932591,   1.8192230544900421,   1.9782557828892955,   1.5828258599478016,
        1.0991691532725893,   0.73398480063310179,  0.47632726273449993,  0.3413526922959863,   0.27915648457650644,
        0.20509364665688071,  0.13797264210921989,  0.1274513914546983,   0.12474903249116806,  0.082676884656120248};
    FitFunction lorentz;
    lorentz.expression = "A/(1+((x-B)/C)^2)";
    lorentz.parameters = {parameter("A", 0.5), parameter("B", 0), parameter("C", 1)};
    lorentz.model = [](double xi, std::span<const double> p)
    {
        const double u = (xi - p[1]) / p[2];
        return p[0] / (1 + (u * u));
    };
    const auto objective = [&](std::span<const double> p)
    {
        double sum = 0;
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            const double deviation = y[i] - lorentz.model(x[i], p);
            sum += deviation * deviation;
        }
        return sum;
    };
    using motrack::science::TRACKER_FIT_ITERATIONS;
    using motrack::science::TRACKER_FIT_TOLERANCE;
    const std::vector<double> start = {0.5, 0, 1};
    std::vector<double> p = start;
    const auto newton = motrack::science::hessianMinimize(objective, p, TRACKER_FIT_ITERATIONS, TRACKER_FIT_TOLERANCE);
    ASSERT_FALSE(newton.reachedTolerance && newton.keptLastIterate);
    ASSERT_NE(p, start);
    double deviation = objective(p);
    bool converged = false;
    for (int run = 0; run < 100 && !converged; ++run)
    {
        const double before = deviation;
        converged =
            motrack::science::levenbergMarquardtMinimize(objective, p, TRACKER_FIT_ITERATIONS, TRACKER_FIT_TOLERANCE).reachedTolerance;
        deviation = objective(p);
        if (!(deviation < before))
        {
            break;
        }
    }
    ASSERT_TRUE(converged);
    const FitResult result = fitCurve(lorentz, x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(result.status, FitStatus::Fitted);
    EXPECT_EQ(result.method, FitMethod::LevenbergMarquardt);
    EXPECT_EQ(result.parameters, p);
    expectNear(std::vector<double>{2, 0.6, 0.3}, result.parameters, 0.01);
}

TEST(CurveFit, CorrectedKeepsAnUnimprovableStartWithoutUncertainties)
{
    // Every move of the exponent leaves Power undefined at negative x, so nothing lowers the deviation.
    const auto x = grid(-1, 0.25, 12);
    const auto y = wiggle(grid(-1.7, 0.4, 12), 0.05);
    FitFunction power = builtInFit(BuiltInFit::Power);
    const FitResult result =
        fitCurve(withValues(power, std::vector<double>{1, 2}), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    ASSERT_EQ(result.status, FitStatus::NotImproved);
    EXPECT_EQ(result.parameters, (std::vector<double>{1, 2}));
    EXPECT_EQ(result.uncertainties, (std::vector<double>{0, 0}));
    EXPECT_EQ(result.uncertaintyStatus, (std::vector<UncertaintyStatus>{UncertaintyStatus::Undetermined, UncertaintyStatus::Undetermined}));
    EXPECT_TRUE(result.uncertaintyBand.empty());
}

/// A draw in (0, 1] from mt19937_64, whose output (unlike the <random> distributions') is the same with every
/// standard library.
double unitDraw(std::mt19937_64& generator)
{
    return static_cast<double>((generator() >> 11U) + 1) * 0x1.0p-53;
}

/// Gaussian noise of standard deviation `sigma`, by Box-Muller.
std::vector<double> gaussianNoise(std::vector<double> y, double sigma, std::uint64_t seed)
{
    std::mt19937_64 generator(seed);
    for (double& value : y)
    {
        const double radius = std::sqrt(-2 * std::log(unitDraw(generator)));
        value += sigma * radius * std::cos(2 * std::numbers::pi * unitDraw(generator));
    }
    return y;
}

/// Uniform noise in (-size, size].
std::vector<double> uniformNoise(std::vector<double> y, double size, std::uint64_t seed)
{
    std::mt19937_64 generator(seed);
    for (double& value : y)
    {
        value += size * ((2 * unitDraw(generator)) - 1);
    }
    return y;
}

/// Sinusoid or DampedSine parameters with a positive amplitude and the phase in [-pi, pi).
std::vector<double> canonicalSine(std::vector<double> p)
{
    if (p[0] < 0)
    {
        p[0] = -p[0];
        p[2] += std::numbers::pi;
    }
    p[2] -= 2 * std::numbers::pi * std::floor((p[2] + std::numbers::pi) / (2 * std::numbers::pi));
    return p;
}

TEST(CurveFit, CorrectedSineGuessIgnoresNoiseCrossings)
{
    // Tracker's from-scratch guess counts every zero crossing about the mid-range, so noise on dense data adds
    // crossings, the frequency guess is several times too high, and the fit ends at a local minimum (#310).
    // Corrected also counts crossings with hysteresis and starts from the guess with the lower deviation.
    // Expected values are the generating parameters on x = 0 ... 10, within a few least-squares standard errors.
    struct Case
    {
        BuiltInFit kind;
        std::vector<double> truth;
        std::size_t points;
        bool uniform;
        double size;
        std::uint64_t seed;
        bool tracker;
    };
    const std::vector<Case> noisy = {
        // 500 points with Gaussian noise at an amplitude signal-to-noise ratio of 10. Tracker ends at A = 0.061,
        // B = 5.75 with rms 0.58, reported as Fitted with estimated uncertainties.
        {.kind = BuiltInFit::Sinusoid,
         .truth = {0.8, 3, 0.4, -0.2},
         .points = 500,
         .uniform = false,
         .size = 0.08,
         .seed = 310,
         .tracker = true},
        // #310's dense example: 10 000 points with uniform noise of +-0.01. Tracker's fit ends at A = 0.0087,
        // B = 7.95 with rms 0.573 (not rerun here: it takes most of this test's time).
        {.kind = BuiltInFit::Sinusoid,
         .truth = {0.8, 3, 0.4, -0.2},
         .points = 10000,
         .uniform = true,
         .size = 0.01,
         .seed = 311,
         .tracker = false},
        // A damped sine with the same noise as the first case. Tracker ends at A = 0.39, B = 8.88 with rms 0.49.
        {.kind = BuiltInFit::DampedSine,
         .truth = {0.8, 3, 0.4, -0.2, -0.05},
         .points = 500,
         .uniform = false,
         .size = 0.08,
         .seed = 312,
         .tracker = true},
    };
    for (const Case& c : noisy)
    {
        SCOPED_TRACE(c.points);
        const FitFunction f = builtInFit(c.kind);
        const auto x = grid(0, 10.0 / static_cast<double>(c.points - 1), c.points);
        const auto exact = evaluate(f, c.truth, x);
        const auto y = c.uniform ? uniformNoise(exact, c.size, c.seed) : gaussianNoise(exact, c.size, c.seed);
        const double sigma = c.uniform ? c.size / std::numbers::sqrt3 : c.size;
        if (c.tracker)
        {
            const FitResult tracker = fitCurve(f, x, y, options(FitDialect::Tracker));
            EXPECT_EQ(tracker.status, FitStatus::Fitted);
            EXPECT_GT(std::abs(tracker.parameters[1] - c.truth[1]), 1.0);
            EXPECT_GT(tracker.rmsDeviation, 3 * sigma);
        }
        const FitResult corrected = fitCurve(f, x, y, options(FitDialect::Corrected));
        EXPECT_EQ(corrected.status, FitStatus::Fitted);
        const std::vector<double> fitted = canonicalSine(corrected.parameters);
        // Standard errors at 500 points: about 0.005 (A, D), 0.0015 (B) and 0.01 (C).
        EXPECT_NEAR(fitted[0], c.truth[0], 0.03);
        EXPECT_NEAR(fitted[1], c.truth[1], 0.01);
        EXPECT_NEAR(fitted[2], c.truth[2], 0.05);
        EXPECT_NEAR(fitted[3], c.truth[3], 0.03);
        if (c.kind == BuiltInFit::DampedSine)
        {
            EXPECT_NEAR(fitted[4], c.truth[4], 0.01);
        }
        EXPECT_NEAR(corrected.rmsDeviation, sigma, 0.1 * sigma);
        EXPECT_EQ(corrected.uncertaintyStatus, std::vector<UncertaintyStatus>(c.truth.size(), UncertaintyStatus::Estimated));
    }
}

TEST(CurveFit, CorrectedSineGuessKeepsTrackersCrossingsOnCleanData)
{
    // On clean data Tracker's crossing count is right, and it is the only usable one when swings stay inside the
    // hysteresis band: below about three samples per period, or once a damped envelope falls by about 63 % per
    // period. Corrected then starts from Tracker's guess and, like Tracker, recovers the generating parameters.
    struct Case
    {
        BuiltInFit kind;
        std::vector<double> truth;
        std::size_t points;
    };
    const std::vector<Case> clean = {
        {.kind = BuiltInFit::Sinusoid, .truth = {0.8, 3, 0.4, -0.2}, .points = 500},
        // 2.6 samples per period: hysteresis finds 17 of the 20 crossings, and a fit from its guess ends at
        // A = 0.18, B = 5.43 with rms 0.687.
        {.kind = BuiltInFit::Sinusoid, .truth = {1, 6.3, 0.3, 0}, .points = 26},
        // The envelope falls by 63 % per period, so hysteresis finds one crossing; a fit from its range-based
        // frequency ends at B = 0 with rms 0.231.
        {.kind = BuiltInFit::DampedSine, .truth = {1.4, 3.8, -1.5, -0.9, -0.6}, .points = 200},
    };
    for (const Case& c : clean)
    {
        SCOPED_TRACE(c.points);
        const FitFunction f = builtInFit(c.kind);
        const auto x = grid(0, 10.0 / static_cast<double>(c.points - 1), c.points);
        const auto y = evaluate(f, c.truth, x);
        for (const FitDialect dialect : DIALECTS)
        {
            SCOPED_TRACE(static_cast<int>(dialect));
            const FitResult result = fitCurve(f, x, y, options(dialect));
            EXPECT_EQ(result.status, FitStatus::Fitted);
            EXPECT_LT(result.rmsDeviation, 1e-6);
            expectNear(c.truth, canonicalSine(result.parameters), 1e-5);
        }
    }
}

/// The root-mean-square deviation of A*exp(B*x)+C, calculated without the fitter.
double exponentialRms(std::span<const double> x, std::span<const double> y, std::span<const double> p)
{
    double sum = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        const double difference = y[i] - ((p[0] * std::exp(p[1] * x[i])) + p[2]);
        sum += difference * difference;
    }
    return std::sqrt(sum / static_cast<double>(x.size()));
}

double lineRms(std::span<const double> x, std::span<const double> y)
{
    const auto count = static_cast<double>(x.size());
    double meanX = 0;
    double meanY = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        meanX += x[i] / count;
        meanY += y[i] / count;
    }
    double squares = 0;
    double products = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        squares += (x[i] - meanX) * (x[i] - meanX);
        products += (x[i] - meanX) * (y[i] - meanY);
    }
    double sum = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        const double difference = (y[i] - meanY) - (products / squares * (x[i] - meanX));
        sum += difference * difference;
    }
    return std::sqrt(sum / count);
}

/// How much of the deviations from the best line is a bend: their correlation with the part of x squared that is not
/// itself on a line. As B approaches 0, only a bend lets an exponential become better than the line.
double bend(std::span<const double> x, std::span<const double> y)
{
    const auto product = [](std::span<const double> a, std::span<const double> b)
    {
        return std::inner_product(a.begin(), a.end(), b.begin(), 0.0);
    };
    const auto centered = [](std::span<const double> values)
    {
        const double mean = std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(values.size());
        std::vector<double> result(values.size());
        std::ranges::transform(values, result.begin(), [mean](double value) { return value - mean; });
        return result;
    };
    const auto centeredX = centered(x);
    const auto fromLine = [&](std::span<const double> values)
    {
        auto result = centered(values);
        const double slope = product(centeredX, result) / product(centeredX, centeredX);
        std::ranges::transform(
            result, centeredX, result.begin(), [slope](double value, double fromMean) { return value - (slope * fromMean); });
        return result;
    };
    std::vector<double> squared(x.size());
    std::ranges::transform(x, squared.begin(), [](double value) { return value * value; });
    const auto a = fromLine(y);
    const auto b = fromLine(squared);
    return product(a, b) / std::sqrt(product(a, a) * product(b, b));
}

FitFunction exponentialWith(const std::vector<double>& values)
{
    FitFunction f = builtInFit(BuiltInFit::Exponential);
    for (std::size_t i = 0; i < values.size(); ++i)
    {
        f.parameters[i].value = values[i];
    }
    return f;
}

/// The least rms that A*exp(B*x)+C reaches with some parameters fixed: every rate on a fine grid, refined, with the
/// free ones of A and C from their normal equations.
/// The slowest rate on the grid is 0.005. The refinement can go below it, but that was not needed for data like the
/// tests': in 60 cases, starting from slower rates on both sides of 0 too found nothing better.
double
bestRmsWithFixed(std::span<const double> x, std::span<const double> y, const std::vector<double>& values, const std::vector<bool>& fixed)
{
    const auto at = [&](double rate)
    {
        double ee = 0;
        double e = 0;
        double sumY = 0;
        double ey = 0;
        const auto n = static_cast<double>(x.size());
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            const double value = std::exp(rate * x[i]);
            ee += value * value;
            e += value;
            sumY += y[i];
            ey += value * y[i];
        }
        double a = values[0];
        double c = values[2];
        if (fixed[0] && !fixed[2])
        {
            c = (sumY - (a * e)) / n;
        }
        else if (!fixed[0] && fixed[2])
        {
            a = (ey - (c * e)) / ee;
        }
        else if (!fixed[0] && !fixed[2])
        {
            a = ((n * ey) - (e * sumY)) / ((n * ee) - (e * e));
            c = (sumY - (a * e)) / n;
        }
        return exponentialRms(x, y, std::array{a, rate, c});
    };
    if (fixed[1])
    {
        return at(values[1]);
    }
    double best = INFINITE;
    double where = 0;
    for (int step = -2500; step <= 2500; ++step)
    {
        const double rate = (step + 0.5) * 0.01;
        if (const double rms = at(rate); rms < best)
        {
            best = rms;
            where = rate;
        }
    }
    double width = 0.01;
    while (width > 1e-11)
    {
        for (const double rate : {where - width, where + width})
        {
            if (const double rms = at(rate); rms < best)
            {
                best = rms;
                where = rate;
            }
        }
        width *= 0.7;
    }
    return best;
}

TEST(CurveFit, CorrectedExponentialFindsKnownCurvesInAnyUnits)
{
    // Tracker's guess keeps the offset below the data (osp#71) and takes its margin from the range of x (osp#70), so
    // it misses every curve whose offset is above the data and every curve of small values (MoTrack #426).
    const FitFunction f = builtInFit(BuiltInFit::Exponential);
    const std::vector<std::vector<double>> curves = {
        {2, -1.5, 0.5}, {-9.8, -1, 9.8}, {-50, -4, 50}, {-1, -0.5, 1}, {0.5, 1.2, -1}, {-0.5, 0.8, 3}, {2, -1.5, -1000}, {-2, 0.3, 1000}};
    for (const auto& curve : curves)
    {
        for (const double unitX : {1e-3, 1.0, 1e3})
        {
            for (const double unitY : {1e-12, 1e-6, 1e-3, 1.0, 1e3})
            {
                SCOPED_TRACE(testing::Message()
                             << curve[0] << ' ' << curve[1] << ' ' << curve[2] << ", x * " << unitX << ", y * " << unitY);
                const std::vector<double> truth{curve[0] * unitY, curve[1] / unitX, curve[2] * unitY};
                const auto x = grid(0, 0.1 * unitX, 31);
                const FitResult result = fitCurve(f, x, evaluate(f, truth, x));
                EXPECT_EQ(result.status, FitStatus::Fitted);
                for (std::size_t i = 0; i < truth.size(); ++i)
                {
                    // Rounding in y, which an offset dominates, limits how well the other two can be found.
                    const double scale = std::max(1.0, std::abs(curve[2] / curve[0]));
                    EXPECT_NEAR(result.parameters[i] / truth[i], 1, 1e-9 * scale) << i;
                }
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialFindsAlmostStraightCurves)
{
    // Slower than the slowest rate the guess tries, and where three noisy points bend the wrong way.
    const FitFunction f = builtInFit(BuiltInFit::Exponential);
    const auto x = grid(0, 0.1, 31);
    for (const double size : {0.5, 0.1, 0.01, 0.003, 0.001, 3e-4})
    {
        for (const double sign : {1.0, -1.0})
        {
            SCOPED_TRACE(sign * size);
            const std::vector<double> truth{2, sign * size / 3, 1};
            const FitResult result = fitCurve(f, x, evaluate(f, truth, x));
            EXPECT_EQ(result.status, FitStatus::Fitted);
            EXPECT_NEAR(result.parameters[1] / truth[1], 1, 1e-4);
        }
    }
    const std::vector<double> truth{0.9, -0.5, 0.05};
    const auto noisy = wiggle(evaluate(f, truth, x), 0.05);
    const FitResult result = fitCurve(f, x, noisy);
    EXPECT_EQ(result.status, FitStatus::Fitted);
    EXPECT_LE(result.rmsDeviation, bestRmsWithFixed(x, noisy, truth, {false, false, false}) * (1 + 1e-6));
}

TEST(CurveFit, CorrectedExponentialGuessFitsTheFixedValues)
{
    // A guess that ignores the fixed values starts the free ones far from where they belong, and several of these fits
    // then end at a wrong curve that is reported as Fitted. The fixed values are right, too small or large, and of the
    // wrong sign.
    const FitFunction f = builtInFit(BuiltInFit::Exponential);
    const auto x = grid(0, 0.1, 31);
    const std::vector<std::vector<double>> curves = {{2, -1.5, 0.5}, {-9.8, -1, 9.8}, {0.5, 1.2, -1}, {-0.5, 0.8, 3}};
    for (const auto& truth : curves)
    {
        const auto y = wiggle(evaluate(f, truth, x), 0.02);
        for (unsigned mask = 1; mask < 7; ++mask)
        {
            const std::vector<bool> fixed{(mask & 1U) != 0, (mask & 2U) != 0, (mask & 4U) != 0};
            for (const double factor : {1.0, 0.5, 2.0, 10.0, -1.0})
            {
                SCOPED_TRACE(testing::Message() << truth[0] << ' ' << truth[1] << ' ' << truth[2] << ", fixed " << mask << " * " << factor);
                std::vector<double> start{1, -1, 0};
                for (std::size_t i = 0; i < 3; ++i)
                {
                    start[i] = fixed[i] ? truth[i] * factor : start[i];
                }
                FitOptions settings;
                settings.fixed = fixed;
                const FitResult result = fitCurve(exponentialWith(start), x, y, settings);
                // In these two, A and C are so wrong that there is no best rate: with 50 digits, the rms falls towards
                // the limit of infinitely fast decay and is never below it. Every other fit must be Fitted.
                const bool noBestRate = truth[0] == 2 && mask == 5 && (factor == 10.0 || factor == -1.0);
                if (noBestRate)
                {
                    EXPECT_TRUE(result.status == FitStatus::NotConverged || result.status == FitStatus::NotImproved);
                }
                else
                {
                    EXPECT_EQ(result.status, FitStatus::Fitted);
                }
                EXPECT_LE(exponentialRms(x, y, result.parameters), (bestRmsWithFixed(x, y, start, fixed) * (1 + 1e-6)) + 1e-9);
                for (std::size_t i = 0; i < 3; ++i)
                {
                    EXPECT_TRUE(!fixed[i] || result.parameters[i] == start[i]) << i;
                }
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialLeavesWhatTheDataCannotDetermine)
{
    const FitFunction f = builtInFit(BuiltInFit::Exponential);
    const auto x = grid(0, 0.1, 31);
    const auto y = wiggle(evaluate(f, std::vector<double>{2, -1.5, 0.5}, x), 0.02);
    double mean = 0;
    for (const double value : y)
    {
        mean += value / static_cast<double>(y.size());
    }
    double spread = 0;
    for (const double value : y)
    {
        spread += (value - mean) * (value - mean) / static_cast<double>(y.size());
    }
    // With B = 0 only A + C can be found: it is the mean, and neither A nor C has an uncertainty.
    FitOptions settings;
    settings.fixed = {false, true, false};
    const FitResult level = fitCurve(exponentialWith({1, 0, 0}), x, y, settings);
    EXPECT_NEAR(level.parameters[0] + level.parameters[2], mean, 1e-9);
    EXPECT_NEAR(level.rmsDeviation, std::sqrt(spread), 1e-9);
    ASSERT_EQ(level.uncertaintyStatus.size(), 3u);
    EXPECT_EQ(level.uncertaintyStatus[0], UncertaintyStatus::Undetermined);
    EXPECT_EQ(level.uncertaintyStatus[2], UncertaintyStatus::Undetermined);
    // With A = 0 every B fits equally well, so it keeps its starting value.
    for (const double start : {-1.0, 0.7})
    {
        settings.fixed = {true, false, false};
        const FitResult constant = fitCurve(exponentialWith({0, start, 0}), x, y, settings);
        EXPECT_EQ(constant.parameters[1], start);
        EXPECT_NEAR(constant.parameters[2], mean, 1e-9);
        ASSERT_EQ(constant.uncertaintyStatus.size(), 3u);
        EXPECT_EQ(constant.uncertaintyStatus[1], UncertaintyStatus::Undetermined);
    }
    // Where the fixed rate overflows there is no guess, and the starting values stay.
    settings.fixed = {false, true, false};
    const FitResult overflow = fitCurve(exponentialWith({1, 1000, 0}), x, y, settings);
    EXPECT_EQ(overflow.status, FitStatus::UndefinedAtStart);
    EXPECT_EQ(overflow.parameters, (std::vector<double>{1, 1000, 0}));
}

TEST(CurveFit, CorrectedExponentialHasNoBestFitToAStraightLine)
{
    const auto x = grid(0, 0.1, 31);
    const std::vector<double> start{5, -0.5, 7};
    const auto lineThrough = [](const std::vector<double>& u, double slope, double intercept)
    {
        std::vector<double> y;
        y.reserve(u.size());
        for (const double value : u)
        {
            y.push_back(intercept + (slope * value));
        }
        return y;
    };
    for (const double slope : {1.0, -1.0, 0.3})
    {
        for (const double intercept : {0.0, 1.0, 1e3})
        {
            for (const double unit : {1e-3, 1.0, 1e9})
            {
                const auto u = grid(unit == 1e9 ? 1e9 : 0, 0.1 * (unit == 1e9 ? 1 : unit), 31);
                for (const FitStart from : {FitStart::FromScratch, FitStart::FromCurrent})
                {
                    FitOptions settings;
                    settings.start = from;
                    const FitResult result = fitCurve(exponentialWith(start), u, lineThrough(u, slope, intercept), settings);
                    EXPECT_EQ(result.status, FitStatus::DegenerateData) << slope << ' ' << intercept << ' ' << unit;
                    EXPECT_EQ(result.parameters, start);
                    EXPECT_EQ(result.method, FitMethod::None);
                    EXPECT_TRUE(result.uncertainties.empty());
                    EXPECT_NEAR(result.correlation, 1, 1e-6);
                }
            }
        }
    }
    // The limit is 8 epsilon * (|y| + |slope * x|), here 8 epsilon * (4 + 3), for a point between the ends.
    const auto line = lineThrough(x, 1, 1);
    for (const auto& [steps, degenerate] : std::vector<std::pair<double, bool>>{{7, true}, {-7, true}, {9, false}, {-9, false}})
    {
        auto y = line;
        y[15] += steps * std::numeric_limits<double>::epsilon() * 7;
        EXPECT_EQ(fitCurve(exponentialWith(start), x, y).status == FitStatus::DegenerateData, degenerate) << steps;
    }
    // Where several points share the smallest or largest x, their order does not matter.
    const std::vector<double> repeatedX{0, 0, 1, 2, 2};
    for (const auto& y : {std::vector<double>{1, 1, 2, 3, 3}, std::vector<double>{1, 1.5, 2, 3, 3}, std::vector<double>{1, 1, 2, 3, 3.5}})
    {
        const std::vector<double> reversedX(repeatedX.rbegin(), repeatedX.rend());
        const std::vector<double> reversedY(y.rbegin(), y.rend());
        const bool straight = y[0] == y[1] && y[3] == y[4];
        EXPECT_EQ(fitCurve(exponentialWith(start), repeatedX, y).status == FitStatus::DegenerateData, straight);
        EXPECT_EQ(fitCurve(exponentialWith(start), reversedX, reversedY).status == FitStatus::DegenerateData, straight);
    }
    // Only with everything free and Autofit on; Tracker reports such a fit as Fitted.
    FitOptions settings;
    settings.autofit = false;
    EXPECT_EQ(fitCurve(exponentialWith(start), x, line, settings).status, FitStatus::Manual);
    settings = {};
    settings.fixed = {true, true, true};
    EXPECT_EQ(fitCurve(exponentialWith(start), x, line, settings).status, FitStatus::NothingToFit);
    settings.fixed = {false, true, false};
    EXPECT_EQ(fitCurve(exponentialWith(start), x, line, settings).status, FitStatus::Fitted);
    EXPECT_EQ(fitCurve(exponentialWith(start), x, line, options(FitDialect::Tracker)).status, FitStatus::Fitted);
    // Constant y is another case: A = 0 fits it exactly.
    EXPECT_NE(fitCurve(exponentialWith(start), x, std::vector<double>(x.size(), 1.25)).status, FitStatus::DegenerateData);
}

TEST(CurveFit, CorrectedExponentialLineLimitFollowsTheSizeOfTheData)
{
    // Every y is offset + slope * i exactly, also after one point between the ends is moved, apart from the rounding of
    // that point. It is moved by just under and just over the limit, 8 EPSILON * (the largest |y| + |slope * x|).
    constexpr double EPSILON = std::numeric_limits<double>::epsilon();
    const std::vector<double> start{5, -0.5, 7};
    struct Line
    {
        double offset;
        double slope;
        double firstX;
    };
    for (const Line& line : {Line{.offset = 0, .slope = 1, .firstX = 0},
                             Line{.offset = 1e6, .slope = 1, .firstX = 0},
                             Line{.offset = 1e9, .slope = -2, .firstX = 0},
                             Line{.offset = -1e9, .slope = 0.25, .firstX = 0},
                             Line{.offset = 1e6, .slope = 0x1p-20, .firstX = 0}, // A range of y of 2.9e-5.
                             Line{.offset = 0, .slope = 0x1p-1000, .firstX = 0},
                             Line{.offset = 0, .slope = 0x1p900, .firstX = 0},
                             Line{.offset = 0, .slope = 1, .firstX = 1e6}})
    {
        const auto x = grid(line.firstX, 1, 31);
        std::vector<double> exact;
        double largestY = 0;
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            exact.push_back(line.offset + (line.slope * static_cast<double>(i)));
            largestY = std::max(largestY, std::abs(exact.back()));
        }
        const double unit = EPSILON * (largestY + (std::abs(line.slope) * x.back()));
        for (const auto& [steps, degenerate] :
             std::vector<std::pair<double, bool>>{{0, true}, {7, true}, {-7, true}, {9, false}, {-9, false}})
        {
            for (const std::size_t point : {1U, 15U, 29U})
            {
                SCOPED_TRACE(testing::Message() << line.offset << " + " << line.slope << " * i, x from " << line.firstX << ", point "
                                                << point << " moved by " << steps);
                auto y = exact;
                y[point] += steps * unit;
                // Rounding moved the point by less than half a step, so it is still on the same side of the limit.
                ASSERT_NEAR((y[point] - exact[point]) / unit, steps, 0.5);
                const FitResult result = fitCurve(exponentialWith(start), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
                EXPECT_EQ(result.status == FitStatus::DegenerateData, degenerate);
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialDoesNotTakeExtremeCurvesForLines)
{
    // Where the slope, the limit or a distance overflows, an infinite limit or an ignored NaN would accept any curve.
    const std::vector<double> bent{0, 0.1, 0.4, 0.5, 1};
    const double largest = std::numeric_limits<double>::max();
    const double smallest = std::numeric_limits<double>::denorm_min();
    for (const auto& [unitX, unitY, shift] : std::vector<std::array<double, 3>>{{1, largest, 0},
                                                                                {1, largest, -0.5},
                                                                                {1e-300, 1e300, 0},
                                                                                {smallest * 1024, 1, 0},
                                                                                {1, smallest * 1024, 0},
                                                                                {largest, 1, -0.5},
                                                                                {largest, largest, -0.5}})
    {
        SCOPED_TRACE(testing::Message() << unitX << ' ' << unitY << ' ' << shift);
        std::vector<double> x;
        std::vector<double> y;
        for (std::size_t i = 0; i < bent.size(); ++i)
        {
            x.push_back(((0.25 * static_cast<double>(i)) + shift) * unitX);
            y.push_back((bent[i] + shift) * unitY);
        }
        EXPECT_NE(fitCurve(exponentialWith({1, -1, 0}), x, y).status, FitStatus::DegenerateData);
    }
}

TEST(CurveFit, CorrectedExponentialIsNeverFittedWorseThanTheLine)
{
    // As B approaches 0 an exponential comes as close to the best line as one likes. Where doubles cannot hold the A
    // and C of the best one, as for a line that was recorded with many decimals, the result must not be Fitted.
    const FitFunction f = builtInFit(BuiltInFit::Exponential);
    constexpr std::uint32_t SEED = 6;
    std::mt19937 random(SEED); // NOLINT(bugprone-random-generator-seed): the same lines on every run
    std::size_t fitted = 0;
    std::size_t refused = 0;
    for (const double unit : {1e-2, 1e-3, 1e-4, 1e-6, 1e-8, 1e-10, 1e-12})
    {
        for (int set = 0; set < 40; ++set)
        {
            // Enough digits that every unit below rounds them off.
            const double slope = ((static_cast<double>(random()) / 4294967296.0) - 0.5) * 6;
            const double intercept = ((static_cast<double>(random()) / 4294967296.0) - 0.5) * 10;
            const auto x = grid(0, 0.1, 5 + (random() % 60));
            std::vector<double> y;
            y.reserve(x.size());
            for (const double value : x)
            {
                y.push_back(std::round((intercept + (slope * value)) / unit) * unit);
            }
            const FitResult result = fitCurve(f, x, y);
            if (result.status == FitStatus::Fitted)
            {
                ++fitted;
                EXPECT_LE(exponentialRms(x, y, result.parameters), (lineRms(x, y) * (1 + 1e-9)) + 1e-14) << unit << ' ' << set;
            }
            else if (result.status == FitStatus::NotConverged || result.status == FitStatus::NotImproved)
            {
                ++refused;
                // Where doubles hold the best A and C closely enough, the guess must find them. Some of these lines have
                // no best exponential, because their rounding has no bend: B = 0 is then the closest, and no exponential
                // is better than the line. A search with 50 digits finds none on either side.
                if (unit > 1e-5)
                {
                    EXPECT_LT(std::abs(bend(x, y)), 1e-9) << unit << ' ' << set;
                }
                for (const auto status : result.uncertaintyStatus)
                {
                    EXPECT_EQ(status, UncertaintyStatus::Undetermined);
                }
            }
        }
    }
    EXPECT_GT(fitted, 80u);
    EXPECT_GT(refused, 40u);
}

TEST(CurveFit, CorrectedExponentialFindsSlowRatesDespiteRounding)
{
    // Lines recorded to 4 or 5 decimals, whose best curves have A and C near 1e7. Rounding A and C then changes the
    // curve enough that a rate on the wrong side of 0 can look best as stored, and so can one found with exp - 1. The
    // expected values come from a search of both sides with 50 digits.
    struct Case
    {
        double digits;
        int line;
        std::size_t count;
        std::vector<double> expected;
    };
    const std::vector<Case> cases = {{.digits = 1e5, .line = 74, .count = 31, .expected = {8273704.171, 5.527689050e-08, -8273702.865}},
                                     {.digits = 1e4, .line = 167, .count = 40, .expected = {-15103119.09, -6.833815377e-08, 15103120.78}},
                                     {.digits = 1e4, .line = 123, .count = 31, .expected = {4571705.517, 1.662794893e-07, -4571704.008}}};
    const FitFunction f = builtInFit(BuiltInFit::Exponential);
    for (const Case& c : cases)
    {
        SCOPED_TRACE(c.line);
        const auto x = grid(0, 0.1, c.count);
        std::vector<double> y;
        y.reserve(x.size());
        for (const double value : x)
        {
            y.push_back(std::round((1 + (c.line * 0.0041421356237) + (c.line * 0.0061803398875 * value)) * c.digits) / c.digits);
        }
        const FitResult result = fitCurve(f, x, y);
        EXPECT_EQ(result.status, FitStatus::Fitted);
        for (std::size_t i = 0; i < c.expected.size(); ++i)
        {
            // The deviation is flat around the best rate, so the search for it ends about 0.1 % away. A wrong rate is
            // off by more than 100 %.
            EXPECT_NEAR(result.parameters[i] / c.expected[i], 1, 0.01) << i;
        }
    }
}

TEST(CurveFit, CorrectedExponentialFitsConstantDataExactly)
{
    // A = 0 and C = y fit exactly whatever B is. The minimizers do not get there by themselves: from the default start
    // they end up to 1.1 away from eight values of 1e6 (MoTrack #426).
    const double subnormal = std::numeric_limits<double>::denorm_min() * 3;
    for (const double constant : {0.0, -0.0, 0.1, 1.25, -3.0, 1e6, 1e-6, 1e300, -1e300, subnormal})
    {
        for (const auto& x : {grid(0, 0.5, 8), grid(0, 0.1, 31), std::vector<double>{2, 0, 1, 1, 0.5, 2}})
        {
            for (const double rate : {-1.0, 0.7})
            {
                SCOPED_TRACE(testing::Message() << constant << ", " << x.size() << " points, B = " << rate);
                const std::vector<double> y(x.size(), constant);
                const FitResult result = fitCurve(exponentialWith({5, rate, 7}), x, y);
                EXPECT_EQ(result.status, FitStatus::Fitted);
                EXPECT_EQ(result.parameters, (std::vector<double>{0, rate, constant}));
                EXPECT_EQ(result.rmsDeviation, 0);
            }
        }
    }
    // 0 and -0 are equal.
    const FitResult zeros = fitCurve(exponentialWith({5, -1, 7}), grid(0, 1, 4), std::vector<double>{0.0, -0.0, 0.0, -0.0});
    EXPECT_EQ(zeros.status, FitStatus::Fitted);
    EXPECT_EQ(zeros.rmsDeviation, 0);
    // One value that differs by its last bit is not constant.
    std::vector<double> almost(8, 0.1);
    almost[3] = std::nextafter(0.1, 1.0);
    EXPECT_NE(fitCurve(exponentialWith({5, -1, 7}), grid(0, 0.5, 8), almost).parameters[0], 0);
    // From the user's values there is no guess, so the fit may stop short, but it is not Fitted unless it is as good as
    // the level line apart from rounding.
    for (const double constant : {0.0, 0.1, 1.25, -3.0, 1e6, 1e-6})
    {
        for (const std::size_t count : {std::size_t{8}, std::size_t{31}})
        {
            const auto x = grid(0, 0.1, count);
            const std::vector<double> y(count, constant);
            const FitResult result = fitCurve(exponentialWith({1, -1, 0}), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
            if (result.status == FitStatus::Fitted)
            {
                EXPECT_LE(exponentialRms(x, y, result.parameters), 4 * std::numeric_limits<double>::epsilon() * std::abs(constant))
                    << constant;
            }
        }
    }
    // Where e^(Bx) overflows, 0 * infinity would be NaN, so B becomes 0. Where it underflows, B stays.
    struct Overflow
    {
        std::vector<double> x;
        double rate;
        double expected;
    };
    for (const auto& c : std::vector<Overflow>{{.x = grid(-1000, 1, 11), .rate = -1, .expected = 0},
                                               {.x = {0, 1, -1000, 2, 3}, .rate = -1, .expected = 0},
                                               {.x = {1, 1, 1, 1}, .rate = 1000, .expected = 0},
                                               {.x = grid(0, 0.1, 31), .rate = 1000, .expected = 0},
                                               {.x = grid(-1000, 1, 11), .rate = 0, .expected = 0},
                                               {.x = grid(1000, 1, 11), .rate = -1, .expected = -1}})
    {
        SCOPED_TRACE(testing::Message() << c.x.front() << ", B = " << c.rate);
        const FitResult result = fitCurve(exponentialWith({5, c.rate, 7}), c.x, std::vector<double>(c.x.size(), 2.0));
        EXPECT_EQ(result.status, FitStatus::Fitted);
        EXPECT_EQ(result.parameters, (std::vector<double>{0, c.expected, 2}));
        EXPECT_EQ(result.rmsDeviation, 0);
    }
}

TEST(CurveFit, CorrectedExponentialThatIsNotImprovedKeepsItsStart)
{
    // Lines recorded with so many decimals that doubles cannot hold the A and C of their best exponential. From
    // scratch, the start is the guess.
    const FitFunction f = builtInFit(BuiltInFit::Exponential);
    const auto defaults = motrack::science::fit_detail::builtInDefaults(BuiltInFit::Exponential);
    std::size_t kept = 0;
    for (int line = 1; line <= 60; ++line)
    {
        const auto x = grid(0, 0.1, 31);
        std::vector<double> y;
        y.reserve(x.size());
        for (const double value : x)
        {
            y.push_back(std::round((1 + (line * 0.0041421356237) + (line * 0.0061803398875 * value)) * 1e9) / 1e9);
        }
        const FitResult result = fitCurve(f, x, y);
        if (result.status != FitStatus::NotImproved)
        {
            continue;
        }
        ++kept;
        const auto guess = motrack::science::fit_detail::initialGuess(BuiltInFit::Exponential, x, y, defaults, FitDialect::Corrected);
        ASSERT_TRUE(guess.has_value());
        for (std::size_t i = 0; i < guess->size(); ++i)
        {
            EXPECT_EQ(std::bit_cast<std::uint64_t>(result.parameters[i]), std::bit_cast<std::uint64_t>((*guess)[i])) << line << ' ' << i;
        }
        EXPECT_NEAR(result.rmsDeviation, exponentialRms(x, y, *guess), result.rmsDeviation * 1e-12);
    }
    EXPECT_GT(kept, 20u);
}

TEST(CurveFit, CorrectedExponentialSearchesBothSidesOfZero)
{
    // Almost straight data whose three points bend the other way than all the data. On the side they choose, no curve
    // is better than the line apart from rounding, so neither the check against the line nor a search near the result
    // finds the mistake. The expected values come from a search of each side with 50 digits.
    struct Case
    {
        std::vector<double> y;
        std::vector<double> expected; ///< A, B and C.
        double ratio;                 ///< The rms over the line's.
        double tolerance;             ///< Relative, for A, B and C.
    };
    // The best curve's sum of squares is 3.8 % below the line's, and it grows with the square of the relative change in
    // B. From the rounding of A and of exp, that lets the stored rate move by about 0.4 % with 10 points and 3.6 % with
    // 8, where A is larger and the rms smaller. A and C move with 1 / B. The limits are three times that.
    const std::vector<Case> cases = {{.y = {0.9463, 1.7180, 2.4897, 3.2614, 4.0330, 4.8047, 5.5764, 6.3481, 7.1198, 7.8914},
                                      .expected = {-3.9302719601556e5, -1.9634438176863e-6, 3.9302814232647e5},
                                      .ratio = 0.98087779151547,
                                      .tolerance = 0.012},
                                     {.y = {-0.40594, -1.11793, -1.82992, -2.54190, -3.25389, -3.96588, -4.67787, -5.38985},
                                      .expected = {2.1290925326398e6, -3.3440923932180e-7, -2.1290929385806e6},
                                      .ratio = 0.98058068225036,
                                      .tolerance = 0.11}};
    for (const Case& c : cases)
    {
        SCOPED_TRACE(c.y.size());
        const auto x = grid(0, 1, c.y.size());
        const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, c.y);
        EXPECT_EQ(result.status, FitStatus::Fitted);
        for (std::size_t i = 0; i < c.expected.size(); ++i)
        {
            EXPECT_NEAR(result.parameters[i] / c.expected[i], 1, c.tolerance) << i;
        }
        // At this rate the slope of the curve is the line's, so A * B is, and A + C is the curve at x = 0.
        const double slope = (c.y.back() - c.y.front()) / x.back();
        EXPECT_NEAR(result.parameters[0] * result.parameters[1] / slope, 1, 1e-4);
        EXPECT_NEAR(result.parameters[0] + result.parameters[2], c.y.front(), 1e-4);
        EXPECT_NEAR(exponentialRms(x, c.y, result.parameters) / lineRms(x, c.y), c.ratio, 1e-4);
    }
}

TEST(CurveFit, CorrectedExponentialIsNotFittedByLuckyRounding)
{
    // Lines recorded to 5 or 7 decimals. Storing A and C can make the curve worse than the line while rounding in
    // A * exp(B * x) + C makes it look better, and the other way round. (A + C) + A * expm1(B * x) shows what A, B and C
    // mean: with 50 digits it agrees with the exact curve. The plain form is what is drawn. A Fitted result must be no
    // worse than the line in both. Which lines are affected depends on exp, so this checks many of them.
    for (const double digits : {1e5, 1e7})
    {
        std::size_t fitted = 0;
        for (const std::size_t count : {20U, 40U})
        {
            for (int line = 101; line <= 200; ++line)
            {
                const auto x = grid(0, 0.1, count);
                std::vector<double> y;
                y.reserve(x.size());
                for (const double value : x)
                {
                    y.push_back(std::round((1 + (line * 0.0041421356237) + (line * 0.0061803398875 * value)) * digits) / digits);
                }
                const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
                if (result.status != FitStatus::Fitted)
                {
                    continue;
                }
                ++fitted;
                const double atZero = result.parameters[0] + result.parameters[2];
                double sum = 0;
                for (std::size_t i = 0; i < x.size(); ++i)
                {
                    const double difference = y[i] - (atZero + (result.parameters[0] * std::expm1(result.parameters[1] * x[i])));
                    sum += difference * difference;
                }
                const double rms = std::sqrt(sum / static_cast<double>(x.size()));
                const double limit = (lineRms(x, y) * (1 + 1e-8)) + 1e-14;
                EXPECT_LE(rms, limit) << digits << ' ' << line << ' ' << count;
                EXPECT_LE(exponentialRms(x, y, result.parameters), limit) << digits << ' ' << line << ' ' << count;
            }
        }
        // Refusing them all would be wrong too.
        EXPECT_GT(fitted, 20u) << digits;
    }
}

TEST(CurveFit, CorrectedExponentialIsComparedWithTheLineFarFromZero)
{
    // Recorded lines with a large offset in x or y. The check against the line must allow for the ranges of x and y and
    // not for their sizes, must measure x from the first point, and must subtract that point's value from y before it
    // adds the change. Otherwise some of these curves are Fitted although, with 50 digits, they are worse than the line:
    // by more than 1e-4 with 5 decimals, and by 2e-8 with 3 decimals. This calculates the curve in the same way, which
    // agrees with 50 digits to well within the limit.
    struct Case
    {
        double x; ///< The offsets.
        double y;
        double digits;
        std::size_t count;
    };
    for (const Case& c : {Case{.x = 1e6, .y = 0, .digits = 1e3, .count = 20},
                          Case{.x = 1e6, .y = 0, .digits = 1e5, .count = 12},
                          Case{.x = 0, .y = 1e6, .digits = 1e3, .count = 20},
                          Case{.x = 0, .y = 1e6, .digits = 1e5, .count = 12}})
    {
        SCOPED_TRACE(testing::Message() << c.x << ' ' << c.y << ' ' << c.digits);
        std::size_t fitted = 0;
        for (int line = 101; line <= 160; ++line)
        {
            std::vector<double> x;
            std::vector<double> y;
            for (const double value : grid(0, 0.1, c.count))
            {
                x.push_back(c.x + value);
                y.push_back(c.y + (std::round((1 + (line * 0.0041421356237) + (line * 0.0061803398875 * value)) * c.digits) / c.digits));
            }
            const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
            if (result.status != FitStatus::Fitted)
            {
                continue;
            }
            ++fitted;
            const double magnitude = result.parameters[0];
            const double rate = result.parameters[1];
            // Where B * x is not small, the expm1 form loses its digits, and the plain form does not.
            if (std::abs(rate) * x.back() > 0.5)
            {
                EXPECT_LE(exponentialRms(x, y, result.parameters), lineRms(x, y) * (1 + 5e-5)) << line;
                continue;
            }
            const double first = (magnitude + result.parameters[2]) + (magnitude * std::expm1(rate * x.front()));
            double sum = 0;
            for (std::size_t i = 0; i < x.size(); ++i)
            {
                const double change = magnitude * std::exp(rate * x.front()) * std::expm1(rate * (x[i] - x.front()));
                const double difference = (y[i] - first) - change;
                sum += difference * difference;
            }
            EXPECT_LE(std::sqrt(sum / static_cast<double>(x.size())), lineRms(x, y) * (1 + 1e-9)) << line;
        }
        EXPECT_GT(fitted, 10u); // Refusing them all would be wrong too.
    }
}

TEST(CurveFit, CorrectedExponentialOffsetFitsTheStoredValues)
{
    // Rounding A moves the whole curve up or down, and C must take that back as far as it can be stored. So the mean
    // of the deviations is at most half of the distance to the next C, apart from rounding. The best C of the A before
    // rounding leaves up to twice that, which makes the curve worse where it hardly beats the line. It is the same for
    // the guess with B fixed, here at the rate that the fit found. The fit that follows can leave a little more: it
    // looks for the smallest deviation of the plain form, whose rounding differs from point to point.
    std::size_t fitted = 0;
    for (const std::size_t count : {12U, 40U})
    {
        for (int line = 101; line <= 200; ++line)
        {
            const auto x = grid(0, 0.1, count);
            std::vector<double> y;
            y.reserve(x.size());
            for (const double value : x)
            {
                y.push_back(std::round((1 + (line * 0.0041421356237) + (line * 0.0061803398875 * value)) * 1e6) / 1e6);
            }
            const auto check = [&](const std::vector<double>& parameters, const char* what)
            {
                SCOPED_TRACE(testing::Message() << what << ", line " << line << ", " << count << " points");
                const double atZero = parameters[0] + parameters[2];
                double mean = 0;
                for (std::size_t i = 0; i < x.size(); ++i)
                {
                    mean += ((y[i] - atZero) - (parameters[0] * std::expm1(parameters[1] * x[i]))) / static_cast<double>(x.size());
                }
                const double offset = std::abs(parameters[2]);
                const double spacing = std::nextafter(offset, INFINITE) - offset;
                EXPECT_LE(std::abs(mean), (0.5 * spacing) + 1e-13);
            };
            const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
            if (result.status != FitStatus::Fitted)
            {
                continue;
            }
            ++fitted;
            check(result.parameters, "the fit with nothing fixed");

            const double rate = result.parameters[1];
            const std::vector<std::optional<double>> fixedRate{std::nullopt, rate, std::nullopt};
            const auto guess = motrack::science::fit_detail::initialGuess(
                BuiltInFit::Exponential, x, y, std::vector<double>{1, rate, 0}, FitDialect::Corrected, fixedRate);
            ASSERT_TRUE(guess);
            EXPECT_EQ(guess->at(1), rate);
            check(*guess, "the guess with B fixed");
        }
    }
    EXPECT_GT(fitted, 100u);
}

/// That no uncertainty is shown for any parameter, and no band.
void expectNoUncertainties(const FitResult& result)
{
    EXPECT_TRUE(std::ranges::none_of(result.uncertaintyStatus, [](UncertaintyStatus s) { return s == UncertaintyStatus::Estimated; }));
    EXPECT_TRUE(result.uncertaintyBand.empty());
}

TEST(CurveFit, CorrectedExponentialWithoutABestRateIsNotFitted)
{
    // For each of these, the limit of infinitely fast growth or decay fits at least as well as every finite rate (searches
    // with 50 and 60 digits that do not use this code). So the data do not determine B, and a rate where a search happens
    // to end must not look like a precise result.
    struct Case
    {
        std::vector<double> y;
        double step = 1;
        std::optional<double> fixedC;
        bool exactLimit = false; // The limit leaves no deviation.
    };
    const std::vector<Case> cases = {
        {.y = {1, 1.1, 1, 0.9, 5}},
        {.y = {1, 1.1, 1, 0.9, 5}, .fixedC = 1},
        {.y = {2, 2, 2, 2, 2, 10}, .exactLimit = true},
        {.y = {2, 2, 2, 2, 2, 10}, .fixedC = 2, .exactLimit = true},
        {.y = {10, 2, 2, 2, 2, 2}, .exactLimit = true},
        {.y = {2, 1, 0, 1, 2}},
        {.y = {1, 2, 2, 1}},
        {.y = {1, 1, 1, 1, 1.1}, .step = 0.04, .exactLimit = true},
    };
    for (std::size_t i = 0; i < cases.size(); ++i)
    {
        const Case& data = cases[i];
        for (const bool mirrored : {false, true})
        {
            for (const double unitX : {0.01, 1.0, 100.0})
            {
                for (const double unitY : {1e-3, 1.0, 1e3})
                {
                    SCOPED_TRACE(testing::Message()
                                 << "case " << i << (mirrored ? " mirrored" : "") << ", units " << unitX << ' ' << unitY);
                    const auto x = grid(0, data.step * unitX, data.y.size());
                    std::vector<double> y = data.y;
                    if (mirrored)
                    {
                        std::ranges::reverse(y);
                    }
                    for (double& value : y)
                    {
                        value *= unitY;
                    }
                    FitFunction f = builtInFit(BuiltInFit::Exponential);
                    FitOptions settings;
                    settings.start = FitStart::FromScratch;
                    if (data.fixedC)
                    {
                        f.parameters[2].value = *data.fixedC * unitY;
                        settings.fixed = {false, false, true};
                    }
                    const FitResult result = fitCurve(f, x, y, settings);
                    EXPECT_NE(result.status, FitStatus::Fitted) << "B = " << result.parameters[1];
                    if (data.exactLimit)
                    {
                        EXPECT_EQ(result.status, FitStatus::DegenerateData);
                    }
                    expectNoUncertainties(result);
                }
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialComparesWithTheLimitForFixedValuesAndSharedEnds)
{
    struct Case
    {
        std::vector<double> x;
        std::vector<double> y;
        std::vector<double> values; ///< Of A, B and C. Those that are fixed keep theirs.
        std::vector<bool> fixed;
        FitStatus status = FitStatus::NotConverged; ///< Or NotImproved, which is as right.
        double rate = 0;                            ///< Where it is Fitted.
    };
    const auto curve = [](std::span<const double> x, double a, double b)
    {
        std::vector<double> y;
        for (const double value : x)
        {
            y.push_back((a * std::exp(b * value)) + 1);
        }
        return y;
    };
    const std::vector<double> below{-5, -4, -3, -2, -1, 0};
    const std::vector<double> above{0, 1, 2, 3, 4, 5};
    const std::vector<Case> cases = {
        // A fixed at the jump: the limit fits exactly, with C free and fixed.
        {.x = below, .y = {2, 2, 2, 2, 2, 10}, .values = {8, 1, 0}, .fixed = {true, false, false}, .status = FitStatus::DegenerateData},
        {.x = below, .y = {2, 2, 2, 2, 2, 10}, .values = {8, 1, 2}, .fixed = {true, false, true}, .status = FitStatus::DegenerateData},
        {.x = above, .y = {10, 2, 2, 2, 2, 2}, .values = {8, -1, 0}, .fixed = {true, false, false}, .status = FitStatus::DegenerateData},
        {.x = above, .y = {10, 2, 2, 2, 2, 2}, .values = {8, -1, 2}, .fixed = {true, false, true}, .status = FitStatus::DegenerateData},
        // Two points at the end, 1 away from their mean of 10, and all the others at 2. Every curve leaves at least the
        // 1 + 1 of the two points. The limit leaves no more than that, but a finite rate also moves the others off 2.
        {.x = {0, 1, 2, 3, 3}, .y = {2, 2, 2, 9, 11}, .values = {1, 1, 0}, .fixed = {false, false, false}},
        {.x = {0, 1, 2, 3, 3}, .y = {2, 2, 2, 9, 11}, .values = {1, 1, 2}, .fixed = {false, false, true}},
        {.x = {-3, -2, -1, 0, 0}, .y = {2, 2, 2, 9, 11}, .values = {8, 1, 0}, .fixed = {true, false, false}},
        {.x = {-3, -2, -1, 0, 0}, .y = {2, 2, 2, 9, 11}, .values = {8, 1, 2}, .fixed = {true, false, true}},
        {.x = {0, 0, 1, 2, 3}, .y = {9, 11, 2, 2, 2}, .values = {1, -1, 0}, .fixed = {false, false, false}},
        {.x = {0, 0, 1, 2, 3}, .y = {9, 11, 2, 2, 2}, .values = {8, -1, 2}, .fixed = {true, false, true}},
        // Exact curves. Their best rate is known, and no limit is as good, whichever side of 0 the points are on.
        {.x = above,
         .y = curve(above, 2, 0.5),
         .values = {2, 1, 0},
         .fixed = {true, false, false},
         .status = FitStatus::Fitted,
         .rate = 0.5},
        {.x = above,
         .y = curve(above, 2, -0.5),
         .values = {2, 1, 0},
         .fixed = {true, false, false},
         .status = FitStatus::Fitted,
         .rate = -0.5},
        {.x = below,
         .y = curve(below, 2, 0.5),
         .values = {2, 1, 1},
         .fixed = {true, false, true},
         .status = FitStatus::Fitted,
         .rate = 0.5},
        {.x = below,
         .y = curve(below, 2, -0.5),
         .values = {1, 1, 1},
         .fixed = {false, false, true},
         .status = FitStatus::Fitted,
         .rate = -0.5},
    };
    for (std::size_t i = 0; i < cases.size(); ++i)
    {
        SCOPED_TRACE(i);
        const Case& data = cases[i];
        FitOptions settings;
        settings.start = FitStart::FromScratch;
        settings.fixed = data.fixed;
        const FitResult result = fitCurve(exponentialWith(data.values), data.x, data.y, settings);
        if (data.status == FitStatus::NotConverged)
        {
            EXPECT_TRUE(result.status == FitStatus::NotConverged || result.status == FitStatus::NotImproved)
                << static_cast<int>(result.status);
            expectNoUncertainties(result);
        }
        else
        {
            EXPECT_EQ(result.status, data.status);
        }
        if (data.status == FitStatus::DegenerateData)
        {
            EXPECT_EQ(result.parameters, data.values);
            expectNoUncertainties(result);
        }
        if (data.status == FitStatus::Fitted)
        {
            EXPECT_NEAR(result.parameters[1], data.rate, 1e-5);
        }
    }
}

TEST(CurveFit, CorrectedExponentialSearchEndsForExtremelySmallGaps)
{
    // 37 / gap overflows for the smallest gap there is. The search must still end. The two points at (almost) 0 have the
    // same y, so they do not change the best rate.
    const std::vector<double> x{0, 5e-324, 0.5, 1, 1.5, 2, 2.5, 3};
    std::vector<double> y;
    y.reserve(x.size());
    for (const double value : x)
    {
        y.push_back((2 * std::exp(-value)) + 0.5);
    }
    const FitResult decay = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
    EXPECT_EQ(decay.status, FitStatus::Fitted);
    EXPECT_NEAR(decay.parameters[1], -1, 1e-5);
    // The same gap at the other end.
    std::vector<double> mirrored = x;
    for (double& value : mirrored)
    {
        value = -value;
    }
    const FitResult growth = fitCurve(builtInFit(BuiltInFit::Exponential), mirrored, y);
    EXPECT_EQ(growth.status, FitStatus::Fitted);
    EXPECT_NEAR(growth.parameters[1], 1, 1e-5);
}

TEST(CurveFit, CorrectedExponentialFastestRatesFollowTheGaps)
{
    using motrack::science::fit_detail::exponentialRmsAtRate;
    using motrack::science::fit_detail::fastestExponentialRates;
    using motrack::science::fit_detail::lowestExponentialRmsNear;
    // Uneven and unsorted, with points that share the first and the last x: the last gap is 3 and the first one is 0.5.
    const std::vector<double> x{5, 0.5, 0, 2, 5, 0, 1};
    const auto [growth, decay] = fastestExponentialRates(x);
    // At these rates, e^(-rate * gap) is less than EPSILON / 2, so it is lost next to 1. At a rate that is 2 % slower, it
    // is not, so the search does not end much later than it has to.
    constexpr double HALF = std::numeric_limits<double>::epsilon() / 2;
    for (const double exponent : {growth * 3, decay * 0.5})
    {
        EXPECT_LT(std::exp(-exponent), HALF);
        EXPECT_GT(std::exp(-0.98 * exponent), HALF);
    }

    // A fit at a rate of 300, where only one end has small gaps. With the other end's gap of 1, the search would end
    // at about 37, or 50 with its refinement. The guess is checked too: the minimizers can still reach 300 from 44, so
    // the fit alone does not show which gap was used. The exponential is 1 at x = 0, so A is 2.
    const std::vector<double> close{0, 0.005, 0.01, 0.02, 0.05, 1, 2, 3, 4, 5};
    for (const double sign : {1.0, -1.0})
    {
        SCOPED_TRACE(sign);
        std::vector<double> time;
        std::vector<double> y;
        for (const double value : close)
        {
            time.push_back(-sign * value);
            y.push_back((2 * std::exp(-300 * value)) + 1);
        }
        const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), time, y);
        EXPECT_EQ(result.status, FitStatus::Fitted);
        EXPECT_NEAR(result.parameters[1] / (sign * 300), 1, 1e-6);
        const auto guess = motrack::science::fit_detail::initialGuess(
            BuiltInFit::Exponential, time, y, std::vector<double>{1, -1, 0}, FitDialect::Corrected);
        ASSERT_TRUE(guess.has_value());
        EXPECT_NEAR((*guess)[1] / (sign * 300), 1, 1e-6);
    }

    // From a rate that is already faster than the fastest one, slower rates must still be compared. At 50, the curve is
    // a jump. The data are exact at 1, but the steps double, so the search only tries about 1.89 before it goes past 1 and
    // the rms rises. With 50 digits, the rms is 0.12003 at 50 and 0.07351 at that rate.
    const auto even = grid(0, 1, 7);
    std::vector<double> y;
    y.reserve(even.size());
    for (const double value : even)
    {
        y.push_back(std::exp(value - 6));
    }
    EXPECT_LT(fastestExponentialRates(even).growth, 50);
    const double own = exponentialRmsAtRate(even, y, 50, {});
    EXPECT_NEAR(own, 0.12003, 1e-5);
    EXPECT_NEAR(lowestExponentialRmsNear(even, y, 50, own, {}), 0.07351, 1e-5);
}

TEST(CurveFit, CorrectedExponentialWithAFixedAHasNoLimitOnBothSidesOfZero)
{
    // With A = 8 and x on both sides of 0, infinitely fast growth or decay is infinite on one side. So the jump at
    // x = 0 is no limit, and these data are not degenerate, although 8 + 2 is the value there and 2 is all others.
    const std::vector<double> x{-2, -1, 0, 1, 2};
    const std::vector<double> y{2, 2, 10, 2, 2};
    for (const bool fixedC : {false, true})
    {
        SCOPED_TRACE(fixedC);
        FitOptions settings;
        settings.start = FitStart::FromScratch;
        settings.fixed = {true, false, fixedC};
        EXPECT_NE(fitCurve(exponentialWith({8, 1, 2}), x, y, settings).status, FitStatus::DegenerateData);
    }
}

TEST(CurveFit, StudentTailMatchesExactValues)
{
    using motrack::science::fit_detail::studentTail;
    for (const double t : {0.0, 0.3, 1.0, 1.7, 5.0, 30.0})
    {
        SCOPED_TRACE(t);
        EXPECT_NEAR(studentTail(t, 1), 0.5 - (std::atan(t) / std::numbers::pi), 1e-14);
        EXPECT_NEAR(studentTail(t, 2), 0.5 - (t / (2 * std::sqrt(2 + (t * t)))), 1e-14);
    }
    // From an integral of the density with 30 digits, and the normal distribution, which is the limit.
    EXPECT_NEAR(studentTail(1.5, 5), 0.096951840121, 1e-11);
    EXPECT_NEAR(studentTail(std::sqrt(7.015369), 5), 0.02275, 1e-8);
    EXPECT_NEAR(studentTail(2, 10'000'000), 0.0227501319, 1e-7);
    // The limits of F for one-sided chances of 2.275 % and 1 %, calculated without this code and rounded.
    for (const auto& [limit, freedom, chance] : {std::tuple(20.5, 2U, 0.02275),
                                                 std::tuple(5.9, 7U, 0.02275),
                                                 std::tuple(4.38, 28U, 0.02275),
                                                 std::tuple(4.09, 118U, 0.02275),
                                                 std::tuple(8.99, 7U, 0.01),
                                                 std::tuple(5.56, 118U, 0.01)})
    {
        EXPECT_NEAR(studentTail(std::sqrt(limit), freedom) / chance, 1, 0.005) << limit;
    }
}

TEST(CurveFit, CorrectedExponentialShowsNoUncertaintyOfBWithoutAnUpperLimitForIt)
{
    // Both have a best finite rate and are Fitted. But infinitely fast decay fits the first one almost as well: with 50
    // digits, F is 6.776, and 12.054 for the second one. With 5 degrees of freedom, a jump gives 7.015 or more in 2.275 %
    // of the data sets. Below it, B has no upper limit. The level does not depend on B much, so C keeps its uncertainty.
    for (const auto& [second, rate, determined] : {std::tuple(2.3, -3.1944632, false), std::tuple(2.4, -2.9206160, true)})
    {
        for (const bool growth : {false, true})
        {
            SCOPED_TRACE(testing::Message() << second << (growth ? " growth" : " decay"));
            std::vector<double> x;
            x.reserve(8);
            for (int i = 0; i < 8; ++i)
            {
                x.push_back(growth ? -i : i);
            }
            const std::vector<double> y{10, second, 2.1, 1.9, 2, 1.8, 2.1, 2};
            const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
            EXPECT_EQ(result.status, FitStatus::Fitted);
            EXPECT_NEAR(result.parameters[1], growth ? -rate : rate, 1e-5);
            ASSERT_EQ(result.uncertaintyStatus.size(), 3u);
            const auto expected = determined ? UncertaintyStatus::Estimated : UncertaintyStatus::Undetermined;
            EXPECT_EQ(result.uncertaintyStatus[0], expected);
            EXPECT_EQ(result.uncertaintyStatus[1], expected);
            EXPECT_EQ(result.uncertaintyStatus[2], UncertaintyStatus::Estimated);
            EXPECT_EQ(result.uncertaintyBand.empty(), !determined);
        }
    }
}

TEST(CurveFit, CorrectedExponentialWithAFixedAAlsoShowsNoUncertaintyOfBWithoutAnUpperLimit)
{
    // The data of the test above, with A fixed at 8, so 6 degrees of freedom. The limit is a jump at x = 0, with the
    // other points at the best C. F is 3.700 for the first and 8.121 for the second (separate golden search); a jump gives
    // 6.333 or more in 2.275 % of the data sets. The rule also applies where something is fixed (#426, a rule that no test
    // caught).
    for (const auto& [second, rate, determined] : {std::tuple(2.2, -3.584805, false), std::tuple(2.3, -3.201910, true)})
    {
        for (const bool growth : {false, true})
        {
            SCOPED_TRACE(testing::Message() << second << (growth ? " growth" : " decay"));
            std::vector<double> x;
            x.reserve(8);
            for (int i = 0; i < 8; ++i)
            {
                x.push_back(growth ? -i : i);
            }
            const std::vector<double> y{10, second, 2.1, 1.9, 2, 1.8, 2.1, 2};
            FitOptions settings = options(FitDialect::Corrected, FitStart::FromCurrent);
            settings.fixed = {true, false, false};
            const FitResult result = fitCurve(exponentialWith({8, growth ? 2.0 : -2.0, 2}), x, y, settings);
            EXPECT_EQ(result.status, FitStatus::Fitted);
            EXPECT_NEAR(result.parameters[1], growth ? -rate : rate, 1e-5);
            ASSERT_EQ(result.uncertaintyStatus.size(), 3u);
            EXPECT_EQ(result.uncertaintyStatus[1], determined ? UncertaintyStatus::Estimated : UncertaintyStatus::Undetermined);
            EXPECT_EQ(result.uncertaintyStatus[2], UncertaintyStatus::Estimated);
            EXPECT_EQ(result.uncertaintyBand.empty(), !determined);
        }
    }
}

TEST(CurveFit, CorrectedExponentialFindsVeryFastRates)
{
    // B and its uncertainty from 60 digits (the uncertainty from the linearized covariance), without this code. The search
    // once ended at about 121 / (range of x) and gave 12.1 with a tiny uncertainty for both. Measured from the
    // end where the exponential is 1, A is 1 and its uncertainty must be shown. From the other end A is about
    // e^(-150) or e^(-300), where no uncertainty is right too, but not a wrong one.
    struct Case
    {
        double rate;
        double best;
        double sigma;
    };
    for (const auto& [rate, best, sigma] :
         {Case{.rate = 15, .best = 15.05256, .sigma = 0.1614}, Case{.rate = 30, .best = 29.88582, .sigma = 0.4144}})
    {
        for (const bool decay : {false, true})
        {
            for (const auto& [unitX, unitY] : {std::pair(0.1, 1e-3), std::pair(1.0, 1.0), std::pair(10.0, 1e3)})
            {
                {
                    SCOPED_TRACE(testing::Message() << rate << (decay ? " decay" : " growth") << ", units " << unitX << ' ' << unitY);
                    std::vector<double> x;
                    std::vector<double> y;
                    for (int i = 0; i <= 400; ++i)
                    {
                        const double time = i / 40.0;
                        x.push_back((decay ? 10 - time : time) * unitX);
                        y.push_back((std::exp(rate * (time - 10)) + (0.01 * std::sin(1.7 * i * i))) * unitY);
                    }
                    const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
                    EXPECT_EQ(result.status, FitStatus::Fitted);
                    EXPECT_NEAR(result.parameters[1] * unitX / (decay ? -best : best), 1, 1e-5);
                    ASSERT_EQ(result.uncertaintyStatus.size(), 3u);
                    if (decay || result.uncertaintyStatus[1] == UncertaintyStatus::Estimated)
                    {
                        EXPECT_NEAR(result.uncertainties[1] * unitX / sigma, 1, 0.02);
                    }
                }
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialShowsNoWrongUncertaintyWhereAIsTiny)
{
    // A clip that starts at 20 s. B and its uncertainty do not depend on where x = 0 is, and 60 digits give 2.0160553
    // and 0.012260. With A near 1.6e-19, the refits for the uncertainty once failed and gave 7.8e-5.
    for (const double start : {0.0, 20.0})
    {
        SCOPED_TRACE(start);
        std::vector<double> x;
        std::vector<double> y;
        for (int i = 0; i <= 60; ++i)
        {
            x.push_back(start + (i / 30.0));
            y.push_back((3 * std::exp(2 * (x.back() - start - 2))) + 1 + (0.02 * std::sin(1.7 * i * i)));
        }
        const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
        EXPECT_EQ(result.status, FitStatus::Fitted);
        EXPECT_NEAR(result.parameters[1], 2.0160553, 1e-6);
        ASSERT_EQ(result.uncertaintyStatus.size(), 3u);
        if (start == 0 || result.uncertaintyStatus[1] == UncertaintyStatus::Estimated)
        {
            EXPECT_NEAR(result.uncertainties[1] / 0.012260, 1, 0.02);
        }
        else
        {
            expectNoUncertainties(result);
        }
    }
}

TEST(CurveFit, CorrectedExponentialUncertaintiesMatchTheProfile)
{
    // The values and uncertainties come from another method, with 50 digits and without this code: the second difference
    // of the profile of the sum of squares. One parameter is moved by 1e-4 of its uncertainty in both directions, and the
    // least sum of squares over the others is calculated each time. The uncertainty is 0 where the parameter is fixed.
    struct Case
    {
        const char* name;
        int count;
        double start;
        double step;
        double a; ///< At the end where the exponential is largest.
        double b;
        double c;
        double noise;
        double unit;
        std::vector<bool> fixed;
        std::array<double, 3> values;
        std::array<double, 3> sigmas;
    };
    const std::vector<Case> cases = {
        {.name = "decay",
         .count = 31,
         .start = 0,
         .step = 0.1,
         .a = 2,
         .b = -1.5,
         .c = 0.5,
         .noise = 0.02,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {2.00884992, -1.517469438, 0.5045028150},
         .sigmas = {0.0106445804, 0.0190703098, 0.00577236952}},
        {.name = "growth, x from 20",
         .count = 61,
         .start = 20,
         .step = 1.0 / 30,
         .a = 3,
         .b = 2,
         .c = 1,
         .noise = 0.02,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {1.63910800e-19, 2.016055315, 1.005040667},
         .sigmas = {4.41306548e-20, 0.0122596272, 0.00448510030}},
        {.name = "decay, x from 20",
         .count = 61,
         .start = 20,
         .step = 1.0 / 30,
         .a = 3,
         .b = -2,
         .c = 1,
         .noise = 0.02,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {7.58885918e+17, -2.003455966, 0.9984056464},
         .sigmas = {1.85970373e+17, 0.0122286978, 0.00453812399}},
        {.name = "growth, x from -20",
         .count = 41,
         .start = -20,
         .step = 0.05,
         .a = 1,
         .b = 1,
         .c = 1,
         .noise = 0.01,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {56625481.8, 0.9919833236, 0.9992632702},
         .sigmas = {19340153.9, 0.0192637409, 0.00829243570}},
        {.name = "decay, x from -20",
         .count = 41,
         .start = -20,
         .step = 0.05,
         .a = 1,
         .b = -1,
         .c = 1,
         .noise = 0.01,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {2.13981152e-9, -0.9984067313, 0.9970802405},
         .sigmas = {8.39665599e-10, 0.0193604860, 0.00831529414}},
        {.name = "x on both sides of 0",
         .count = 41,
         .start = -1,
         .step = 0.05,
         .a = 1,
         .b = 1.5,
         .c = -1,
         .noise = 0.02,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {0.224306054, 1.484010105, -0.9993662952},
         .sigmas = {0.00958424126, 0.0399578618, 0.00843791042}},
        {.name = "almost straight",
         .count = 31,
         .start = 0,
         .step = 0.1,
         .a = 300,
         .b = 0.01,
         .c = -300,
         .noise = 0.002,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {283.751482, 0.01025612841, -292.6170564},
         .sigmas = {7.40488753, 0.000263573113, 7.40545282}},
        {.name = "very slow",
         .count = 31,
         .start = 0,
         .step = 0.1,
         .a = 30000,
         .b = -0.0001,
         .c = -30000,
         .noise = 1e-05,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {29624.5459, -0.0001012675714, -29624.54593},
         .sigmas = {379.745588, 0.00000129830701, 379.745591}},
        {.name = "five points",
         .count = 5,
         .start = 0,
         .step = 0.5,
         .a = 2,
         .b = -1,
         .c = 0.5,
         .noise = 0.05,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {1.99575905, -0.9623915468, 0.5099849587},
         .sigmas = {0.0556786525, 0.0619527431, 0.0577213755}},
        {.name = "much noise",
         .count = 31,
         .start = 0,
         .step = 0.1,
         .a = 1,
         .b = -1,
         .c = 1,
         .noise = 0.2,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {1.05290775, -1.332023374, 1.074227551},
         .sigmas = {0.103018706, 0.325898574, 0.0655068392}},
        {.name = "small units of y",
         .count = 31,
         .start = 0,
         .step = 0.1,
         .a = 2,
         .b = -1.5,
         .c = 0.5,
         .noise = 0.02,
         .unit = 1e-09,
         .fixed = {false, false, false},
         .values = {2.00884992e-9, -1.517469438, 5.045028150e-10},
         .sigmas = {1.06445804e-11, 0.0190703098, 5.77236952e-12}},
        {.name = "large units of y",
         .count = 31,
         .start = 0,
         .step = 0.1,
         .a = 2,
         .b = 1.5,
         .c = 0.5,
         .noise = 0.02,
         .unit = 1000000000.0,
         .fixed = {false, false, false},
         .values = {22190931.6, 1.500799232, 501522785.6},
         .sigmas = {1265561.91, 0.0193424515, 5954340.62}},
        {.name = "small units of x",
         .count = 31,
         .start = 0,
         .step = 0.0001,
         .a = 2,
         .b = -1500,
         .c = 0.5,
         .noise = 0.02,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {2.00884992, -1517.469438, 0.5045028150},
         .sigmas = {0.0106445804, 19.0703098, 0.00577236952}},
        {.name = "B fixed, x from 20",
         .count = 41,
         .start = 20,
         .step = 0.05,
         .a = 2,
         .b = 1.5,
         .c = 0.5,
         .noise = 0.02,
         .unit = 1,
         .fixed = {false, true, false},
         .values = {9.26471078e-15, 1.5, 0.5036488580},
         .sigmas = {3.98542953e-17, 0, 0.00357580816}},
        {.name = "B fixed, slow",
         .count = 31,
         .start = 0,
         .step = 0.1,
         .a = 30,
         .b = 0.1,
         .c = -30,
         .noise = 0.02,
         .unit = 1,
         .fixed = {false, true, false},
         .values = {22.2235542, 0.1000000000, -29.99699417},
         .sigmas = {0.0266682646, 0, 0.0312321736}},
        {.name = "C fixed, x from 20",
         .count = 41,
         .start = 20,
         .step = 0.05,
         .a = 2,
         .b = 1.5,
         .c = 0.5,
         .noise = 0.02,
         .unit = 1,
         .fixed = {false, false, true},
         .values = {1.13874913e-14, 1.490646322, 0.5},
         .sigmas = {2.10069520e-15, 0.00850271583, 0}},
        {.name = "C fixed at 0",
         .count = 31,
         .start = 0,
         .step = 0.1,
         .a = 2,
         .b = -1,
         .c = 0,
         .noise = 0.05,
         .unit = 1,
         .fixed = {false, false, true},
         .values = {2.02007699, -1.007349403, 0},
         .sigmas = {0.0224793767, 0.0171822878, 0}},
        {.name = "C fixed, slow",
         .count = 31,
         .start = 0,
         .step = 0.1,
         .a = 2,
         .b = 0.02,
         .c = 0.5,
         .noise = 0.01,
         .unit = 1,
         .fixed = {false, false, true},
         .values = {1.88458955, 0.01994258869, 0.5},
         .sigmas = {0.00267610593, 0.000800633718, 0}},
        {.name = "B fixed, x from 40",
         .count = 41,
         .start = 40,
         .step = 0.05,
         .a = 2,
         .b = 1,
         .c = 0.5,
         .noise = 0.05,
         .unit = 1,
         .fixed = {false, true, false},
         .values = {1.13303495e-18, 1, 0.5127392689},
         .sigmas = {1.31646132e-20, 0, 0.0114953564}},
        {.name = "2,000 points",
         .count = 2000,
         .start = 0,
         .step = 0.0015,
         .a = 2,
         .b = -1.5,
         .c = 0.5,
         .noise = 0.02,
         .unit = 1,
         .fixed = {false, false, false},
         .values = {1.99902721, -1.501607815, 0.5010523500},
         .sigmas = {0.00134005649, 0.00233436425, 0.000685605758}},
    };
    for (const Case& data : cases)
    {
        SCOPED_TRACE(data.name);
        std::vector<double> x;
        std::vector<double> y;
        x.reserve(static_cast<std::size_t>(data.count));
        y.reserve(static_cast<std::size_t>(data.count));
        for (int i = 0; i < data.count; ++i)
        {
            x.push_back(data.start + (i * data.step));
        }
        const double reference = data.b > 0 ? x.back() : x.front();
        for (int i = 0; i < data.count; ++i)
        {
            const double value = (data.a * std::exp(data.b * (x[static_cast<std::size_t>(i)] - reference))) + data.c;
            y.push_back(data.unit * (value + (data.noise * std::sin(1.7 * i * i))));
        }
        FitOptions settings;
        settings.fixed = data.fixed;
        const FitResult result = fitCurve(exponentialWith({1, data.b, data.c * data.unit}), x, y, settings);
        EXPECT_EQ(result.status, FitStatus::Fitted);
        ASSERT_EQ(result.uncertaintyStatus.size(), 3u);
        for (std::size_t i = 0; i < 3; ++i)
        {
            SCOPED_TRACE(i);
            if (data.fixed[i])
            {
                EXPECT_EQ(result.uncertaintyStatus[i], UncertaintyStatus::Fixed);
                continue;
            }
            EXPECT_NEAR(result.parameters[i], data.values[i], 1e-3 * data.sigmas[i]);
            EXPECT_EQ(result.uncertaintyStatus[i], UncertaintyStatus::Estimated);
            EXPECT_NEAR(result.uncertainties[i] / data.sigmas[i], 1, 1e-4);
        }
    }
}

TEST(CurveFit, CorrectedExponentialShowsNoUncertaintiesOfRounding)
{
    // The limit for the rms is 8 * EPSILON of the range of y plus EPSILON * the largest |y|. Noise well below it cannot be
    // told from rounding, and noise well above it is real and must keep its uncertainties, also if it is very small.
    const auto x = grid(0, 0.1, 31);
    for (const double offset : {0.5, 1000.5})
    {
        const auto exact = evaluate(builtInFit(BuiltInFit::Exponential), std::vector<double>{2, -1.5, offset}, x);
        const auto [low, high] = std::ranges::minmax(exact);
        const double limit = std::numeric_limits<double>::epsilon() * ((8 * (high - low)) + high);
        for (const auto& [fixed, name] : {std::pair(std::vector<bool>{false, false, false}, "nothing"),
                                          std::pair(std::vector<bool>{false, true, false}, "B"),
                                          std::pair(std::vector<bool>{false, false, true}, "C"),
                                          std::pair(std::vector<bool>{true, false, false}, "A")})
        {
            for (const double noise : {0.0, 0.1, 30.0, 1e4})
            {
                SCOPED_TRACE(testing::Message() << "offset " << offset << ", fixed " << name << ", noise " << noise << " * limit");
                FitOptions settings;
                settings.fixed = fixed;
                const FitResult result = fitCurve(exponentialWith({2, -1.5, offset}), x, wiggle(exact, noise * limit), settings);
                if (noise < 1)
                {
                    EXPECT_EQ(result.status, FitStatus::Fitted);
                    expectNoUncertainties(result);
                }
                else if (result.status == FitStatus::Fitted)
                {
                    for (std::size_t i = 0; i < 3; ++i)
                    {
                        EXPECT_EQ(result.uncertaintyStatus.at(i), fixed[i] ? UncertaintyStatus::Fixed : UncertaintyStatus::Estimated) << i;
                    }
                }
                else
                {
                    ADD_FAILURE() << "status " << static_cast<int>(result.status);
                }
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialBandsAreRefittedWell)
{
    // With x from 20, the minimizers cannot move A well, and several of the refits for the band end far from their minimum.
    // Then there must be no band. The curves with B moved can be checked exactly: their sum of squares may be at most 2 %
    // of the variance above the least one at that B. The last digits are for the rounding of the stored curve.
    std::size_t shown = 0;
    std::size_t hidden = 0;
    for (const double start : {0.0, 20.0, -20.0})
    {
        for (const double rate : {-2.0, -1.0, 1.0, 2.0})
        {
            for (const double noise : {0.005, 0.02, 0.05})
            {
                SCOPED_TRACE(testing::Message() << start << ' ' << rate << ' ' << noise);
                const auto x = grid(start, 0.05, 41);
                const double reference = rate > 0 ? x.back() : x.front();
                std::vector<double> y;
                y.reserve(x.size());
                for (const double value : x)
                {
                    y.push_back((2 * std::exp(rate * (value - reference))) + 1);
                }
                y = wiggle(y, noise);
                const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
                ASSERT_EQ(result.status, FitStatus::Fitted);
                EXPECT_EQ(result.uncertaintyStatus.at(1), UncertaintyStatus::Estimated);
                if (result.uncertaintyBand.empty())
                {
                    ++hidden;
                    EXPECT_NE(start, 0);
                    continue;
                }
                ++shown;
                ASSERT_EQ(result.uncertaintyBand.size(), 6u);
                const auto [low, high] = std::ranges::minmax(y);
                const auto least = [&, range = high - low](double value)
                {
                    const double rms = range * motrack::science::fit_detail::exponentialRmsAtRate(x, y, value, {});
                    return rms * rms * static_cast<double>(x.size());
                };
                const double variance = least(result.parameters[1]) / static_cast<double>(x.size() - 3);
                for (const std::size_t curve : {std::size_t{2}, std::size_t{3}})
                {
                    const auto& values = result.uncertaintyBand[curve];
                    const double rms = exponentialRms(x, y, values);
                    EXPECT_LE((rms * rms * static_cast<double>(x.size())) - least(values[1]), 0.0201 * variance) << curve;
                }
            }
        }
    }
    EXPECT_GE(shown, 12u);
    EXPECT_GE(hidden, 1u);

    // In these, only a curve with C moved is wrong. A separate search puts the worst one 2.7 %, 2.4 % and 4.5 % of the
    // variance above the least sum of squares at its C, so there is no band, but the uncertainties are still right.
    for (const auto& [start, rate, noise] : {std::tuple(20.0, -1.0, 0.005), std::tuple(15.0, -1.5, 0.01), std::tuple(10.0, -2.0, 0.02)})
    {
        SCOPED_TRACE(start);
        const auto x = grid(start, 0.05, 41);
        std::vector<double> y;
        y.reserve(x.size());
        for (const double value : x)
        {
            y.push_back((2 * std::exp(rate * (value - start))) + 1);
        }
        const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, wiggle(y, noise));
        EXPECT_EQ(result.status, FitStatus::Fitted);
        EXPECT_TRUE(std::ranges::all_of(result.uncertaintyStatus, [](UncertaintyStatus s) { return s == UncertaintyStatus::Estimated; }));
        EXPECT_TRUE(result.uncertaintyBand.empty());
    }
}

TEST(CurveFit, CorrectedExponentialFromAUserStartOnAPlateauIsNotFitted)
{
    // From a user's start, a minimum stays, but these have none between the start and the limit of a jump. With 50
    // digits, the rms of the first one falls from 0.06324555581 at 20 to 0.06324555320 at 40, and then stays the same.
    struct Case
    {
        std::vector<double> y;
        std::vector<double> start;
    };
    for (const auto& [y, start] : {Case{.y = {1, 1.1, 1, 0.9, 5}, .start = {4e-35, 20, 1}},
                                   Case{.y = {1, 1.1, 1, 0.9, 5}, .start = {4e-52, 30, 1}},
                                   Case{.y = {5, 0.9, 1, 1.1, 1}, .start = {4, -20, 1}},
                                   Case{.y = {5, 0.9, 1, 1.1, 1}, .start = {4, -30, 1}}})
    {
        SCOPED_TRACE(start[1]);
        const auto x = grid(0, 1, y.size());
        const FitResult result = fitCurve(exponentialWith(start), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
        EXPECT_TRUE(result.status == FitStatus::NotConverged || result.status == FitStatus::NotImproved)
            << static_cast<int>(result.status) << " B = " << result.parameters[1];
        expectNoUncertainties(result);
    }
}

TEST(CurveFit, CorrectedExponentialUncertaintiesAreRightAtVeryFastRates)
{
    // Decays of e^(-gap) from one point to the next, with noise of 1 % of the second point. With 60 digits, without
    // this code, the uncertainty of B is about 0.0082 at each of them. The second derivatives nearly cancelled for
    // rates from about 19 on, and B's uncertainty was up to 10,000 times too small. At the fastest rates, the noise is as
    // small as the rounding, so the fit can show none. From 1 to 22, it must be Fitted and show them all. Each value that is
    // shown must be right. From 30 on, none are shown; at 33 the fit is not Fitted, and at 35 and 37, where e^(-gap) is
    // below EPSILON / 2, the data are a jump at one end. These only check that no wrong value is shown (#426, S3). The
    // growth is the mirrored data.
    struct Case
    {
        double gap;
        double rate;
        std::array<double, 3> sigmas;
    };
    const std::vector<Case> cases = {
        {.gap = 1, .rate = -0.9992157636, .sigmas = {0.0033088213, 0.0081290173, 0.0014297167}},
        {.gap = 5, .rate = -4.990670889, .sigmas = {0.000055824846, 0.0082142237, 0.000019770964}},
        {.gap = 10, .rate = -9.990588242, .sigmas = {3.7538494e-7, 0.0081909920, 1.3272014e-7}},
        {.gap = 15, .rate = -14.99058770, .sigmas = {2.5292899e-9, 0.0081908345, 8.9423910e-10}},
        {.gap = 18, .rate = -17.99058770, .sigmas = {1.2592592e-10, 0.0081908335, 4.4521536e-11}},
        {.gap = 20, .rate = -19.99058770, .sigmas = {1.7042220e-11, 0.0081908334, 6.0253346e-12}},
        {.gap = 22, .rate = -21.99058770, .sigmas = {2.3064137e-12, 0.0081908334, 8.1544037e-13}},
        {.gap = 24, .rate = -23.99058770, .sigmas = {3.1213915e-13, 0.0081908334, 1.1035785e-13}},
        {.gap = 27, .rate = -26.99058770, .sigmas = {1.5540493e-14, 0.0081908334, 5.4943940e-15}},
        {.gap = 30, .rate = -29.99058770, .sigmas = {7.7371559e-16, 0.0081908334, 2.7354977e-16}},
        {.gap = 33, .rate = -32.99058770, .sigmas = {3.8521031e-17, 0.0081908334, 1.3619241e-17}},
        {.gap = 35, .rate = -34.99058770, .sigmas = {5.2132546e-18, 0.0081908334, 1.8431638e-18}},
        {.gap = 37, .rate = -36.99058770, .sigmas = {7.0553729e-19, 0.0081908334, 2.4944510e-19}},
    };
    for (const auto& [gap, rate, sigmas] : cases)
    {
        for (const bool growth : {false, true})
        {
            SCOPED_TRACE(testing::Message() << gap << (growth ? " growth" : " decay"));
            std::vector<double> x;
            std::vector<double> y;
            x.reserve(9);
            y.reserve(9);
            for (int i = 0; i < 9; ++i)
            {
                x.push_back(growth ? -i : i);
                y.push_back(std::exp(-gap * i) + (0.01 * std::exp(-gap) * std::sin((1.7 * i) + 0.3)));
            }
            const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
            EXPECT_TRUE(gap > 22 || result.status == FitStatus::Fitted) << static_cast<int>(result.status);
            for (std::size_t i = 0; i < result.uncertaintyStatus.size(); ++i)
            {
                const bool shown = result.uncertaintyStatus[i] == UncertaintyStatus::Estimated;
                EXPECT_TRUE(gap > 22 || shown) << i;
                if (shown)
                {
                    EXPECT_NEAR(result.uncertainties[i] / sigmas[i], 1, 1e-3) << i;
                }
            }
            if (gap <= 22)
            {
                EXPECT_NEAR(result.parameters[1] / (growth ? -rate : rate), 1, 1e-5);
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialUncertaintiesAtSlowRatesKeepTheirSmallTerms)
{
    // Slow decays with much noise, where B times the range of x is below 1. The expected values come from 60 digits, with
    // the full second derivatives at the exact minimum. Without the deviations in the second derivative by B, the
    // uncertainties were up to 10 % off; without the uncertainty of the mean in C's, it was 8e-4 off (#426, two terms
    // that no test caught).
    struct Case
    {
        std::vector<double> y;
        double rate;
        std::array<double, 3> sigmas;
    };
    const std::vector<Case> cases = {
        {.y = {0.966334, 0.883762, 0.725949, 0.607803, 0.594723},
         .rate = -0.207643749242,
         .sigmas = {0.481840083, 0.2082851946, 0.4961922637}},
        {.y = {1.18188, 0.728936, 0.547433, 0.136337, 0.0271924},
         .rate = -0.224599176875,
         .sigmas = {0.928175121, 0.1661765874, 0.9611914017}},
    };
    for (const auto& [y, rate, sigmas] : cases)
    {
        SCOPED_TRACE(rate);
        const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), grid(0, 1, y.size()), y);
        ASSERT_EQ(result.status, FitStatus::Fitted);
        EXPECT_NEAR(result.parameters[1] / rate, 1, 1e-6);
        for (std::size_t i = 0; i < 3; ++i)
        {
            ASSERT_EQ(result.uncertaintyStatus[i], UncertaintyStatus::Estimated) << i;
            EXPECT_NEAR(result.uncertainties[i] / sigmas[i], 1, 1e-6) << i;
        }
    }
}

TEST(CurveFit, CorrectedExponentialWithAFixedValueIsFittedOnlyAtItsMinimum)
{
    // The returned values must be at a minimum, and not only their rate. The best values come from 50 digits, without
    // this code. Each fit was once Fitted elsewhere: with B fixed, A and C were wrong, and the uncertainties were those of
    // the right curve, so they were up to 74 times too small. With A fixed, the search from scratch jumped over a
    // narrow valley. A user's start may end elsewhere, but is then not Fitted.
    struct Case
    {
        const char* name;
        double start;
        double step;
        std::vector<double> y;
        std::vector<double> values;
        std::vector<bool> fixed;
        FitStart from;
        std::array<double, 3> best; ///< NaN if it cannot be stored, so the fit cannot be Fitted.
        bool mustBeFitted = false;
    };
    constexpr double NONE = std::numeric_limits<double>::quiet_NaN();
    const std::vector<double> decay{6.02, 4.18, 2.85, 2.11, 1.69, 1.40, 1.27, 1.14, 1.11, 1.04, 1.03};
    const std::vector<bool> b{false, true, false};
    const std::vector<bool> a{true, false, false};
    const std::vector<Case> cases = {
        {.name = "B, x from 15, user",
         .start = 15,
         .step = 0.5,
         .y = decay,
         .values = {1, -1, 0},
         .fixed = b,
         .from = FitStart::FromCurrent,
         .best = {1.65785e7, -1, 1.00034}},
        {.name = "B, x from 15",
         .start = 15,
         .step = 0.5,
         .y = decay,
         .values = {1, -1, 0},
         .fixed = b,
         .from = FitStart::FromScratch,
         .best = {1.65785e7, -1, 1.00034},
         .mustBeFitted = true},
        {.name = "B, x from 20, user",
         .start = 20,
         .step = 0.5,
         .y = decay,
         .values = {1, -1, 0},
         .fixed = b,
         .from = FitStart::FromCurrent,
         .best = {2.46047e9, -1, 1.00034}},
        {.name = "B, x from 1000: A is 1e435",
         .start = 1000,
         .step = 0.5,
         .y = decay,
         .values = {1, -1, 0},
         .fixed = b,
         .from = FitStart::FromScratch,
         .best = {NONE, -1, 1.00034}},
        {.name = "a wrong B, user",
         .start = 0,
         .step = 0.5,
         .y = {5.976, 4.010, 2.853, 2.070, 1.674, 1.365, 1.271, 1.155, 1.119, 1.045, 1.042},
         .values = {1, 5, 0},
         .fixed = b,
         .from = FitStart::FromCurrent,
         .best = {-1.8529518e-11, 5, 2.2757754}},
        {.name = "A, a narrow valley",
         .start = 5,
         .step = 0.1,
         .y = {11.673, 11.527, 11.387, 11.268, 11.158, 11.053, 10.966, 10.868, 10.795, 10.721, 10.656},
         .values = {175, -1, 0},
         .fixed = a,
         .from = FitStart::FromScratch,
         .best = {175, -0.929185, 9.99552},
         .mustBeFitted = true},
        {.name = "A, almost straight",
         .start = -1.5,
         .step = 0.1,
         .y = {1.01, 1.09, 1.21, 1.30, 1.39, 1.51, 1.60, 1.69, 1.82, 1.90, 1.99},
         .values = {2000, -1, 0},
         .fixed = a,
         .from = FitStart::FromScratch,
         .best = {2000, 0.00049843, -1997.5},
         .mustBeFitted = true},
        {.name = "C, user",
         .start = 20,
         .step = 0.1,
         .y = {5.9002, 5.7768, 5.6605, 5.5502, 5.4459, 5.3469, 5.2535, 5.1650, 5.0812, 5.0019, 4.9269,
               4.8559, 4.7887, 4.7252, 4.6649, 4.6076, 4.5541, 4.5029, 4.4546, 4.4089, 4.3656},
         .values = {68855.26297247749, -0.605, 3.6},
         .fixed = {false, false, true},
         .from = FitStart::FromCurrent,
         .best = {137866, -0.550055, 3.6}},
    };
    for (const Case& data : cases)
    {
        SCOPED_TRACE(data.name);
        const auto x = grid(data.start, data.step, data.y.size());
        FitOptions settings;
        settings.start = data.from;
        settings.fixed = data.fixed;
        const FitResult result = fitCurve(exponentialWith(data.values), x, data.y, settings);
        EXPECT_TRUE(!data.mustBeFitted || result.status == FitStatus::Fitted) << static_cast<int>(result.status);
        if (result.status == FitStatus::Fitted)
        {
            for (std::size_t i = 0; i < 3; ++i)
            {
                // Not `>`: a NaN means that this fit cannot be Fitted.
                EXPECT_TRUE(std::abs((result.parameters[i] / data.best[i]) - 1) <= 1e-4)
                    << i << ": " << result.parameters[i] << " instead of " << data.best[i];
            }
        }
        else
        {
            expectNoUncertainties(result);
        }
    }
}

TEST(CurveFit, CorrectedExponentialMustBeBetterThanTheLine)
{
    // Simple lines recorded to 1 or 2 decimals, as a student might have them. Where their rounding has no bend, the
    // exponential comes closer to the line as B approaches 0, and a search of both sides with 50 digits finds no better
    // one. Such a curve is as good as the line apart from rounding, but its A and B mean nothing, so it must not be
    // Fitted. Where there is a bend, the best exponential is better than the line and must be found.
    std::size_t straight = 0;
    std::size_t bent = 0;
    for (const double step : {0.1, 0.04})
    {
        for (const double digits : {10.0, 100.0})
        {
            for (int line = 1; line <= 12; ++line)
            {
                for (std::size_t count = 5; count <= 40; count += 5)
                {
                    SCOPED_TRACE(testing::Message() << step << ' ' << digits << ' ' << line << ' ' << count);
                    const auto x = grid(0, step, count);
                    std::vector<double> y;
                    y.reserve(x.size());
                    for (const double value : x)
                    {
                        y.push_back(std::round((1 + (0.1 * line * value)) * digits) / digits);
                    }
                    const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
                    if (result.status == FitStatus::DegenerateData || std::ranges::minmax(y).min == std::ranges::minmax(y).max)
                    {
                        continue; // Exactly a line.
                    }
                    if (std::abs(bend(x, y)) < 1e-9)
                    {
                        ++straight;
                        EXPECT_NE(result.status, FitStatus::Fitted);
                    }
                    else if (step == 0.04 && digits == 10 && line == 4 && count == 5)
                    {
                        // 1, 1, 1, 1, 1.1: a bend, but no best rate. The faster the exponential, the better it fits, and
                        // only infinitely fast growth fits exactly. Of all these cases, a search with 80 digits finds
                        // a best rate for every other one with a bend above the limit below.
                        EXPECT_NE(result.status, FitStatus::Fitted);
                        EXPECT_TRUE(result.uncertaintyBand.empty());
                    }
                    else if (std::abs(bend(x, y)) > 1e-2)
                    {
                        ++bent;
                        EXPECT_EQ(result.status, FitStatus::Fitted);
                        EXPECT_LT(exponentialRms(x, y, result.parameters), lineRms(x, y));
                    }
                }
            }
        }
    }
    EXPECT_GT(straight, 5u);
    EXPECT_GT(bent, 50u);
}

TEST(CurveFit, CorrectedExponentialSecondMinimumMustBeBetterThanTheLine)
{
    // Each has a minimum on both sides of B = 0. The fit starts at the worse one, as a user can choose to. It is a real
    // minimum, but the line rule is for every start, so it is Fitted only where it is better than the line. Each is at
    // least 2 % from the line, so rounding does not decide any of them. The values have many digits, and x is uneven.
    struct Case
    {
        std::vector<double> x;
        std::vector<double> y;
        double a;
        double rate;
        double c;
        double gain; ///< The rms against the line's.
    };
    const std::vector<Case> cases{
        {.x = {0.0069651269819587464, 1.2741131573682651, 2.115834458824247, 3.0694711756892503, 4.1791365598561239, 5.1314606296131391},
         .y = {1.1302417982369661, 3.4595586359500885, 7.7254152088426054, 9.5461300294846296, 0.8812502515502274, 5.1387362135574222},
         .a = -0.001203537221785653,
         .rate = 1.0866944027887295,
         .c = 4.7273229172720965,
         .gain = 0.02108},
        {.x = {0.071187034039758137,
               1.0980608260026201,
               2.2458696343936024,
               3.2480505615239963,
               4.1818882515653968,
               5.0042136559961365,
               6.2395707470364865,
               7.1777739959303286},
         .y = {3.3991923718713224,
               2.3336345516145229,
               8.1585885840468109,
               8.9638662012293935,
               7.0661837328225374,
               4.7285304055549204,
               0.0043790810741484165,
               1.0554182738997042},
         .a = -1.7500134158191667,
         .rate = -1.4653609656335502,
         .c = 4.7152387862617067,
         .gain = 0.04862},
        {.x = {0.089813913451507688,
               1.0932269740616902,
               2.2397382326191293,
               3.2360555180115624,
               4.1147734525846316,
               5.1664206655463207,
               6.1365983718540518,
               7.2379037974402305},
         .y = {2.2637125919573009,
               2.6579787558875978,
               6.7448143311776221,
               8.9066387224011123,
               3.5986196622252464,
               7.212332112248987,
               2.0037351758219302,
               3.7226156238466501},
         .a = -0.0021278567604046694,
         .rate = 0.92451867640052698,
         .c = 4.9824205241088659,
         .gain = -0.02471},
        {.x = {0.18847801994998006,
               1.0721807301044464,
               2.1239051000913607,
               3.0925785228610039,
               4.2507002757163717,
               5.0028208696516234,
               6.0828707417473193,
               7.2073645396390926},
         .y = {6.0865401476621628,
               8.9557684259489179,
               2.6303178048692644,
               0.6486997939646244,
               5.5490510305389762,
               6.934012237470597,
               6.034157183021307,
               6.8646924314089119},
         .a = 2.0481708437812762,
         .rate = -1.1158080203772593,
         .c = 5.1424236730239574,
         .gain = -0.02034}};
    std::size_t refused = 0;
    for (const auto& [x, y, a, rate, c, gain] : cases)
    {
        SCOPED_TRACE(rate);
        FitFunction function = builtInFit(BuiltInFit::Exponential);
        function.parameters[0].value = a;
        function.parameters[1].value = rate;
        function.parameters[2].value = c;
        FitOptions options;
        options.start = FitStart::FromCurrent;
        const FitResult result = fitCurve(function, x, y, options);
        // It stays at its minimum. A smaller and a larger rate near it are both worse, with the best A and C for each.
        EXPECT_NEAR(result.parameters[1], rate, 1e-6 * std::abs(rate));
        const auto rmsAt = [&x, &y](double value)
        {
            return motrack::science::fit_detail::exponentialRmsAtRate(x, y, value, {});
        };
        EXPECT_LT(rmsAt(rate), rmsAt(rate * 0.99));
        EXPECT_LT(rmsAt(rate), rmsAt(rate * 1.01));
        EXPECT_NEAR(exponentialRms(x, y, result.parameters) / lineRms(x, y) - 1, gain, 1e-4);
        if (gain < 0)
        {
            EXPECT_EQ(result.status, FitStatus::Fitted);
        }
        else
        {
            ++refused;
            EXPECT_TRUE(result.status == FitStatus::NotConverged || result.status == FitStatus::NotImproved);
        }
    }
    EXPECT_EQ(refused, 2u);
}

TEST(CurveFit, CorrectedExponentialMayHaveALargeOffsetInY)
{
    // The curve must be better than the line by more than the rounding of the check. That depends on the range of y: an
    // allowance for y itself would be about 3e-3 of the rms here, and would refuse every curve whose advantage over the
    // line is smaller. The advantage is at least about half of the bend's square, so it is clear from 0.04.
    std::size_t bent = 0;
    for (int line = 101; line <= 300; ++line)
    {
        const auto x = grid(0, 0.1, 20);
        std::vector<double> y;
        std::vector<double> withoutOffset;
        for (const double value : x)
        {
            withoutOffset.push_back(std::round((1 + (line * 0.0041421356237) + (line * 0.0061803398875 * value)) * 1e3) / 1e3);
            y.push_back(1e9 + withoutOffset.back());
        }
        // An exact line has no bend, only rounding.
        if (lineRms(x, withoutOffset) > 1e-5 && std::abs(bend(x, withoutOffset)) > 0.04)
        {
            ++bent;
            EXPECT_EQ(fitCurve(builtInFit(BuiltInFit::Exponential), x, y).status, FitStatus::Fitted) << line;
        }
    }
    EXPECT_GT(bent, 100u);
}

TEST(CurveFit, CorrectedExponentialThatCannotBeStoredIsNotFitted)
{
    // At x near 1000, A is e^(1000 |B|) times the size of the curve, which a double holds only up to a |B| of about 0.71.
    // The best curves here have a larger |B|, so the fit can end at the largest A there is. That is better than the line,
    // but no minimum: a faster rate, whose A cannot be stored, is better. Fitting again from that result must not make it
    // Fitted either, with the same data or after one point has changed.
    const FitFunction f = builtInFit(BuiltInFit::Exponential);
    for (const bool even : {true, false})
    {
        for (const double rate : {-0.8, -1.0, -1.2, -1.6, -2.0})
        {
            for (const double amplitude : {0.5, -0.5, 2.0, 5.0})
            {
                for (const std::size_t count : {11U, 16U})
                {
                    for (const double noise : {0.0, 0.02})
                    {
                        SCOPED_TRACE(testing::Message()
                                     << (even ? "even " : "uneven ") << rate << ' ' << amplitude << ' ' << count << ' ' << noise);
                        auto time = grid(0, 1 / static_cast<double>(count - 1), count);
                        std::ranges::transform(time, time.begin(), [even](double part) { return 3 * (even ? part : part * part); });
                        const auto y = wiggle(evaluate(f, std::vector<double>{amplitude, rate, 0.5}, time), noise);
                        std::vector<double> x;
                        x.reserve(time.size());
                        std::ranges::transform(time, std::back_inserter(x), [](double value) { return 1000 + value; });
                        const FitResult scratch = fitCurve(f, x, y);
                        EXPECT_NE(scratch.status, FitStatus::Fitted);
                        const auto current = options(FitDialect::Corrected, FitStart::FromCurrent);
                        const FitFunction result = exponentialWith(scratch.parameters);
                        EXPECT_NE(fitCurve(result, x, y, current).status, FitStatus::Fitted);
                        for (const double change : {0.01, -0.01})
                        {
                            for (const std::size_t point : {std::size_t{0}, count / 2, count - 1})
                            {
                                auto changed = y;
                                changed[point] += change * std::abs(amplitude);
                                EXPECT_NE(fitCurve(result, x, changed, current).status, FitStatus::Fitted) << point << ' ' << change;
                            }
                        }

                        // With time measured from the first point, A can be stored and the same curve is found.
                        const FitResult found = fitCurve(f, time, y);
                        EXPECT_EQ(found.status, FitStatus::Fitted);
                        EXPECT_NEAR(found.parameters[1], rate, 0.15);
                    }
                }
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialSearchesBothSidesOfARate)
{
    // A rate where the rms has a maximum: it falls on both sides. The second direction must start from the rms at the
    // rate, and not from the lower one that the first direction found. This cannot be seen in a fit, because the
    // minimizers do not stay at a maximum, so the search itself is tested.
    const auto x = grid(0, 1, 7);
    const std::vector<double> y{9, 1, 0, 1, 4, 3, 7};
    constexpr double RATE = -0.061561774394013564;
    const auto never = [](std::size_t)
    {
        return false;
    };
    const double own = motrack::science::fit_detail::exponentialRmsAtRate(x, y, RATE, never);
    EXPECT_NEAR(own, 0.34558, 1e-4);
    EXPECT_NEAR(motrack::science::fit_detail::lowestExponentialRmsNear(x, y, RATE, own, never), 0.24246, 1e-4);

    // There, the first direction (faster rates) has the lowest rms. Here the second one has, so it must be searched, and
    // from the rms at the rate: near the rate, its values are above what the first one found. With 50 digits, the rms is
    // 0.34993 at the rate, 0.34118 the lowest of the faster rates that are tried, and 0.30780 of the slower ones.
    const std::vector<double> slower{3, 7, 7, 3, 3, 5, 1};
    constexpr double SLOWER_RATE = -1.1500496167400589;
    const double ownSlower = motrack::science::fit_detail::exponentialRmsAtRate(x, slower, SLOWER_RATE, never);
    EXPECT_NEAR(ownSlower, 0.34993, 1e-5);
    EXPECT_NEAR(motrack::science::fit_detail::lowestExponentialRmsNear(x, slower, SLOWER_RATE, ownSlower, never), 0.30780, 1e-5);

    // Cancelling stops it, and it does not go on to the other direction.
    std::size_t polls = 0;
    const auto atOnce = [&polls](std::size_t)
    {
        ++polls;
        return true;
    };
    static_cast<void>(motrack::science::fit_detail::lowestExponentialRmsNear(x, y, RATE, own, atOnce));
    EXPECT_EQ(polls, 1u);
}

TEST(CurveFit, CorrectedExponentialChoosesStoredValuesByBothForms)
{
    // Almost straight lines, where rates that are equally good before rounding differ in how well A and C can be stored.
    // Chosen by the plain form alone, the rate is one whose curve only looks better because of its rounding. The check
    // after the fit refuses that curve, although a storable one is better than the line. The rates come from a search
    // of both sides with 50 digits.
    struct Case
    {
        double decimals; ///< 10 to the number of decimals of y.
        int line;
        double rate;
    };
    for (const auto& [decimals, line, rate] : {Case{.decimals = 1e3, .line = 14, .rate = 4.074443666e-6},
                                               Case{.decimals = 1e4, .line = 90, .rate = 6.340250725e-8},
                                               Case{.decimals = 1e5, .line = 9, .rate = 6.340250711e-8}})
    {
        SCOPED_TRACE(testing::Message() << decimals << ", line " << line);
        const auto x = grid(0, 0.1, 40);
        std::vector<double> y;
        y.reserve(x.size());
        for (const double value : x)
        {
            y.push_back(std::round((1 + (line * 0.0041421356237) + (line * 0.0061803398875 * value)) * decimals) / decimals);
        }
        const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
        EXPECT_EQ(result.status, FitStatus::Fitted);
        EXPECT_NEAR(result.parameters[1] / rate, 1, 0.01);
    }
}

TEST(CurveFit, CorrectedExponentialGuessIsDefinedFarBelowZero)
{
    // Far below x = 0, e^(Bx) overflows for the best rate. A is then too small for a double, or 0, and the stored curve
    // is not defined or far from the data. The guess must then be the best one whose stored curve is defined.
    const FitFunction f = builtInFit(BuiltInFit::Exponential);
    const auto defaults = motrack::science::fit_detail::builtInDefaults(BuiltInFit::Exponential);
    const auto time = grid(0, 0.2, 16);
    const auto guessed = [&](double start, double* lowest)
    {
        std::vector<double> x;
        std::ranges::transform(time, std::back_inserter(x), [start](double value) { return start + value; });
        const auto y = wiggle(evaluate(f, std::vector<double>{2, -3, 0.5}, time), 0.02);
        const auto guess =
            motrack::science::fit_detail::initialGuess(BuiltInFit::Exponential, x, y, defaults, FitDialect::Corrected, {}, {}, lowest);
        if (guess)
        {
            EXPECT_TRUE(std::isfinite(exponentialRms(x, y, *guess)));
            EXPECT_NE(fitCurve(f, x, y).status, FitStatus::UndefinedAtStart);
        }
        return guess.has_value();
    };
    for (const double start : {-700.0, -1000.0, -2000.0, -1e6})
    {
        SCOPED_TRACE(start);
        double lowest = std::numeric_limits<double>::infinity();
        EXPECT_TRUE(guessed(start, &lowest));
        EXPECT_LT(lowest, 0.02);
    }
    // Even further away, no rate that is tried has a stored curve that is defined, so there is no guess. The lowest rms
    // of them all is still reported. It is the best curve's, which is close to the noise.
    double lowest = std::numeric_limits<double>::infinity();
    EXPECT_FALSE(guessed(-1e9, &lowest));
    EXPECT_GT(lowest, 0);
    EXPECT_LT(lowest, 0.02);
}

TEST(CurveFit, CorrectedExponentialKeepsAMinimumBesideASmallRise)
{
    // Minima that are better than the line. Towards faster rates, the rms rises by only 0.02 % to 0.12 % and then falls
    // below the minimum, down to a curve that goes through the first point and is level after it. The user's minimum
    // must stay, so the search for nearby rates must not cross the rise. A, B and C were calculated with 50 digits.
    struct Case
    {
        std::vector<double> y;
        std::vector<double> minimum;
    };
    for (const auto& [y, minimum] :
         {Case{.y = {8, 1, 6, 5, 2, 1, 2, 2}, .minimum = {4.9933249121389309, -0.51304683629810777, 1.845423931361394}},
          Case{.y = {9, 1, 6, 4, 2, 0, 1}, .minimum = {7.0062325212786414, -0.46506195383186605, 0.69823895384831414}},
          Case{.y = {0, 9, 2, 4, 8, 7, 9, 7}, .minimum = {-6.2148323949877406, -0.45879266064409707, 7.8075122943580535}}})
    {
        SCOPED_TRACE(minimum[1]);
        const auto x = grid(0, 1, y.size());
        const FitResult result = fitCurve(exponentialWith(minimum), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
        EXPECT_EQ(result.status, FitStatus::Fitted);
        for (std::size_t i = 0; i < minimum.size(); ++i)
        {
            EXPECT_NEAR(result.parameters[i] / minimum[i], 1, 1e-4) << i;
        }
        // From scratch, the best curve is the one at the fast rates.
        EXPECT_LT(fitCurve(builtInFit(BuiltInFit::Exponential), x, y).rmsDeviation, result.rmsDeviation * 0.95);
    }
}

TEST(CurveFit, CorrectedExponentialFromAUserStartIsCloseForLargeOffsets)
{
    // With a large offset in y and little noise, the minimizers stop before they reach the minimum, close to it but many
    // uncertainties of B away. The fit then moves to the nearest minimum (#426 item 2), so every result is Fitted and
    // within an uncertainty of the best B. Without the move, more than 45 of them were refused, which is also right: a
    // result away from the minimum must not be Fitted, whose uncertainties would hide that. The best B is the one of a fit
    // from scratch to the same data without the offset, which is subtracted after rounding.
    std::size_t refused = 0;
    std::size_t fitted = 0;
    for (const double offset : {0.0, 1e4, 1e5, 1e6})
    {
        for (const double rate : {-3.0, -1.5, -0.5, 0.5, 1.2})
        {
            for (const double amplitude : {2.0, -2.0, 0.3})
            {
                for (const std::size_t count : {12U, 31U, 60U})
                {
                    SCOPED_TRACE(testing::Message() << offset << ' ' << rate << ' ' << amplitude << ' ' << count);
                    const auto x = grid(0, 3.0 / static_cast<double>(count - 1), count);
                    auto y = wiggle(evaluate(builtInFit(BuiltInFit::Exponential), std::vector<double>{amplitude, rate, 0.5}, x), 1e-4);
                    std::ranges::transform(y, y.begin(), [offset](double value) { return offset + value; });
                    std::vector<double> without;
                    std::ranges::transform(y, std::back_inserter(without), [offset](double value) { return value - offset; });
                    const FitResult best = fitCurve(builtInFit(BuiltInFit::Exponential), x, without);
                    ASSERT_EQ(best.status, FitStatus::Fitted);
                    const FitResult result = fitCurve(exponentialWith({amplitude * 1.05, rate * 0.95, offset + 0.525}),
                                                      x,
                                                      y,
                                                      options(FitDialect::Corrected, FitStart::FromCurrent));
                    if (result.status != FitStatus::Fitted)
                    {
                        EXPECT_GE(offset, 1e5);
                        ++refused;
                        continue;
                    }
                    ++fitted;
                    EXPECT_LT(std::abs(result.parameters[1] - best.parameters[1]), best.uncertainties.at(1));
                }
            }
        }
    }
    EXPECT_EQ(refused, 0u);
    EXPECT_EQ(fitted, 180u);
}

TEST(CurveFit, CorrectedExponentialSearchStartsCloseToTheRate)
{
    // Exact data, and a rate that is 3e-6 to 0.3 % off. A search whose first step is much larger than that passes the
    // best rate and finds nothing lower. With steps that double, one of them ends at most a third of the way off.
    const FitFunction f = builtInFit(BuiltInFit::Exponential);
    const auto never = [](std::size_t)
    {
        return false;
    };
    const auto x = grid(0, 0.1, 31);
    for (const double rate : {-1.5, 0.8})
    {
        const auto y = evaluate(f, std::vector<double>{2, rate, 0.5}, x);
        for (const double factor : {0.997, 1.003, 1 - 3e-5, 1 + 3e-5, 1 - 3e-6, 1 + 3e-6})
        {
            SCOPED_TRACE(testing::Message() << rate << " * " << factor);
            const double off = rate * factor;
            const double own = motrack::science::fit_detail::exponentialRmsAtRate(x, y, off, never);
            EXPECT_GT(own, 1e-8);
            EXPECT_LT(motrack::science::fit_detail::lowestExponentialRmsNear(x, y, off, own, never), own / 2);
        }
    }
}

TEST(CurveFit, CorrectedExponentialScoresLongDataInAnyOrder)
{
    // Exact curves, whose scores must be no more than the rounding of y. The rounding of the two means and of the scale
    // grows with the number of points and depends on their order. Without the corrections for them, these scores were
    // up to 41 EPSILON, and up to 16 with only the one for the means. The check after the fit allows a difference of 8 EPSILON, so it
    // refused good rates.
    constexpr std::size_t COUNT = 30'000;
    constexpr double EPSILON = std::numeric_limits<double>::epsilon();
    const auto never = [](std::size_t)
    {
        return false;
    };
    for (const double rate : {-9.0, -3.0, -1.0, 1.0, 3.0, 9.0})
    {
        const std::array<std::vector<std::size_t>, 3> orders = [&]
        {
            std::array<std::vector<std::size_t>, 3> result;
            for (std::size_t i = 0; i < COUNT; ++i)
            {
                result[0].push_back(i);
                result[1].push_back(COUNT - 1 - i);
                result[2].push_back((i * 7919) % COUNT); // 7919 is prime and no factor of COUNT, so each comes once.
            }
            return result;
        }();
        for (std::size_t order = 0; order < orders.size(); ++order)
        {
            SCOPED_TRACE(testing::Message() << "rate " << rate << ", order " << order);
            std::vector<double> x;
            std::vector<double> y;
            x.reserve(COUNT);
            y.reserve(COUNT);
            for (const std::size_t i : orders.at(order))
            {
                x.push_back(static_cast<double>(i) / static_cast<double>(COUNT - 1));
                y.push_back((2 * std::exp(rate * x.back())) + 0.5);
            }
            EXPECT_LT(motrack::science::fit_detail::exponentialRmsAtRate(x, y, rate, never), EPSILON);
            if (order == 0)
            {
                // The guess sorts the points, so one order is enough. It only tries rates near the exact one.
                double lowest = std::numeric_limits<double>::infinity();
                const std::vector<double> fallback{1, -1, 0};
                ASSERT_TRUE(motrack::science::fit_detail::initialGuess(
                    BuiltInFit::Exponential, x, y, fallback, FitDialect::Corrected, {}, {}, &lowest));
                EXPECT_LT(lowest, 3 * EPSILON);
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialScoresExactCurvesAtAnyRate)
{
    // Exact curves at very slow and very fast rates, near 0 and far from it. The check after the fit allows a difference
    // of 8 EPSILON for the rounding of the scores. With 30,000 points too, the largest score here was 0.24 EPSILON.
    const auto never = [](std::size_t)
    {
        return false;
    };
    for (const std::size_t count : {31U, 30'000U})
    {
        for (const double size : {1e-3, 1e-2, 0.1, 1.0, 9.0, 30.0, 100.0, 300.0, 700.0})
        {
            for (const double sign : {1.0, -1.0})
            {
                for (const double start : {0.0, 1000.0, -1e6})
                {
                    SCOPED_TRACE(testing::Message() << count << " points, rate " << sign * size << ", x from " << start);
                    const auto x = grid(start, 1 / static_cast<double>(count - 1), count);
                    const double rate = sign * size / (x.back() - x.front());
                    // From the end where the exponential is 1, so that it cannot overflow. expm1 keeps the digits of
                    // slow rates.
                    const double reference = sign > 0 ? x.back() : x.front();
                    std::vector<double> y;
                    y.reserve(count);
                    std::ranges::transform(x, std::back_inserter(y), [&](double value) { return std::expm1(rate * (value - reference)); });
                    EXPECT_LT(motrack::science::fit_detail::exponentialRmsAtRate(x, y, rate, never),
                              std::numeric_limits<double>::epsilon());
                }
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialWithOneOrTwoDifferentX)
{
    // The best curve goes through the mean of y at each x, and almost every rate gives one. So the data does not
    // determine B, also when two means are equal and A is 0. The order of the points does not matter.
    struct Data
    {
        std::vector<double> x;
        std::vector<double> y;
        bool determined = false;
    };
    const std::vector<double> given{1.5, -0.25, 3};
    for (const auto& [x, y, determined] : {Data{.x = {0, 0, 0, 0}, .y = {1, 2, 3, 5}},
                                           Data{.x = {2, 2, 2, 2}, .y = {1, 2, 3, 5}},
                                           Data{.x = {0, 0, 1, 1}, .y = {1, 2, 4, 5}},
                                           Data{.x = {1, 0, 1, 0}, .y = {5, 1, 4, 2}},
                                           Data{.x = {-7, 1e9, 1e9}, .y = {1, 4, 5}},
                                           Data{.x = {0, 0, 1, 1}, .y = {1, 2, 1, 2}},
                                           // Constant y has an exact answer, and a third x can determine a rate.
                                           Data{.x = {2, 2, 2, 2}, .y = {3, 3, 3, 3}, .determined = true},
                                           Data{.x = {0, 0, 1, 1}, .y = {2, 2, 2, 2}, .determined = true},
                                           Data{.x = {0, 0, 1, 1, 2, 2}, .y = {5, 5.1, 3, 3.1, 2, 2.1}, .determined = true}})
    {
        for (const FitStart start : {FitStart::FromScratch, FitStart::FromCurrent})
        {
            SCOPED_TRACE(testing::Message() << x.size() << " points from " << x.front() << ", y from " << y.front());
            const FitResult result = fitCurve(exponentialWith(given), x, y, options(FitDialect::Corrected, start));
            EXPECT_EQ(result.status == FitStatus::DegenerateData, !determined);
            if (determined && start == FitStart::FromScratch)
            {
                EXPECT_EQ(result.status, FitStatus::Fitted); // From the user's values, constant y can be NotConverged.
            }
            if (!determined)
            {
                EXPECT_EQ(result.parameters, given);
                EXPECT_TRUE(result.uncertainties.empty());
            }
        }
    }
    // A fixed value can make the others unique, so the rule is only for fits with nothing fixed. Nor does Tracker have it.
    const std::vector<double> x{0, 0, 1, 1};
    const std::vector<double> y{1, 2, 4, 5};
    auto fixedRate = options(FitDialect::Corrected, FitStart::FromScratch);
    fixedRate.fixed = {false, true, false};
    EXPECT_NE(fitCurve(exponentialWith(given), x, y, fixedRate).status, FitStatus::DegenerateData);
    EXPECT_NE(fitCurve(exponentialWith(given), x, y, options(FitDialect::Tracker, FitStart::FromScratch)).status,
              FitStatus::DegenerateData);
}

/// How far the best rate of A * exp(B * x) + C can move when each y moves by up to EPSILON * the largest |y|, as rounding
/// can move it. This is to first order, and uses nothing of the fit: a change of B moves the curve along
/// A * x * exp(B * x), and only the part of that which A and C cannot make counts.
double rateUncertaintyFromRounding(std::span<const double> truth, std::span<const double> x, std::span<const double> y)
{
    const auto count = static_cast<double>(x.size());
    std::vector<double> basis;
    std::vector<double> derivative;
    for (const double value : x)
    {
        basis.push_back(std::expm1(truth[1] * value));
        derivative.push_back(truth[0] * value * std::exp(truth[1] * value));
    }
    const auto center = [count](std::vector<double>& values)
    {
        const double mean = std::accumulate(values.begin(), values.end(), 0.0) / count;
        std::ranges::transform(values, values.begin(), [mean](double value) { return value - mean; });
    };
    center(basis);
    center(derivative);
    const double along = std::inner_product(basis.begin(), basis.end(), derivative.begin(), 0.0) /
                         std::inner_product(basis.begin(), basis.end(), basis.begin(), 0.0);
    double rest = 0;
    for (std::size_t i = 0; i < basis.size(); ++i)
    {
        rest += std::pow(derivative[i] - (along * basis[i]), 2);
    }
    const double largest = std::max(std::abs(std::ranges::min(y)), std::abs(std::ranges::max(y)));
    return std::numeric_limits<double>::epsilon() * largest * std::sqrt(count / rest);
}

TEST(CurveFit, CorrectedExponentialKeepsExactCurves)
{
    // Where the smallest deviation is within the rounding of y, every rate within that rounding is compared as it is
    // stored, and many curves without noise are then found exactly. If only rates within 1e-6 of a deviation that is
    // itself rounding were compared, about half as many would be. How many depends on exp, so the limit has room.
    const FitFunction f = builtInFit(BuiltInFit::Exponential);
    std::size_t exact = 0;
    std::size_t total = 0;
    for (const double amplitude : {2.0, -2.0, 1e-3, 1e6})
    {
        for (const double rate : {-3.0, -1.5, -0.3, -0.01, 0.01, 0.3, 1.2})
        {
            for (const double offset : {0.0, 0.5, -100.0})
            {
                for (const std::size_t count : {4U, 8U, 31U})
                {
                    SCOPED_TRACE(testing::Message() << amplitude << ' ' << rate << ' ' << offset << ' ' << count);
                    const auto x = grid(0, 0.1, count);
                    const std::vector<double> truth{amplitude, rate, offset};
                    const auto y = evaluate(f, truth, x);
                    ASSERT_LT(std::ranges::min(y), std::ranges::max(y));
                    const FitResult result = fitCurve(f, x, y);
                    EXPECT_EQ(result.status, FitStatus::Fitted);
                    // 1e-12 is for the resolution of the search for the rate, about 2e-13 of it. It matters for two fast
                    // curves. The other errors here are at most 0.7 of what rounding can do.
                    EXPECT_NEAR(result.parameters[1], rate, (2 * rateUncertaintyFromRounding(truth, x, y)) + (1e-12 * std::abs(rate)));
                    ++total;
                    exact += result.rmsDeviation == 0 ? 1U : 0U;

                    // From the values that made the data, nothing is better than a deviation of 0.
                    const FitResult kept = fitCurve(exponentialWith(truth), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
                    EXPECT_EQ(kept.status, FitStatus::Fitted);
                    EXPECT_EQ(kept.rmsDeviation, 0);
                    EXPECT_EQ(kept.parameters, truth);
                }
            }
        }
    }
    EXPECT_EQ(total, 252u);
    EXPECT_GT(exact, 88u);
}

TEST(CurveFit, CorrectedExponentialFitsWithinTheRoundingOfY)
{
    // Noise-free curves whose change is small beside y. Rounding y alone changes a point by far more than 8 EPSILON of
    // the change in y, so the rates within that are equally good, and the best of them must be Fitted.
    for (const auto& truth : std::vector<std::vector<double>>{
             {2, 0.01, 0.5}, {2, 0.01, -100}, {1e-3, -1.5, -100}, {1e-3, 0.3, -100}, {1e-3, -0.01, 0.5}, {1e-3, 0.01, -100}})
    {
        for (const std::size_t count : {4U, 8U, 31U})
        {
            SCOPED_TRACE(testing::Message() << truth[0] << ' ' << truth[1] << ' ' << truth[2] << ' ' << count);
            const FitFunction f = builtInFit(BuiltInFit::Exponential);
            const auto x = grid(0, 0.1, count);
            const auto y = evaluate(f, truth, x);
            const FitResult result = fitCurve(f, x, y);
            EXPECT_EQ(result.status, FitStatus::Fitted);
            EXPECT_LE(result.rmsDeviation, std::numeric_limits<double>::epsilon() * (std::abs(truth[0]) + std::abs(truth[2])) * 1.1);
            EXPECT_NEAR(result.parameters[1], truth[1], (2 * rateUncertaintyFromRounding(truth, x, y)) + (1e-12 * std::abs(truth[1])));
        }
    }
}

TEST(CurveFit, CorrectedExponentialWithoutADeviationIsFitted)
{
    // The line fits constant data exactly too, so the curve cannot be better, only as good.
    const auto x = grid(0, 0.1, 12);
    for (const double level : {0.0, 0.1, -9.8, 1e6})
    {
        SCOPED_TRACE(level);
        const std::vector<double> y(x.size(), level);
        const FitResult scratch = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
        EXPECT_EQ(scratch.status, FitStatus::Fitted);
        EXPECT_EQ(scratch.rmsDeviation, 0);
        const FitResult current = fitCurve(exponentialWith({0, -1, level}), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
        EXPECT_EQ(current.status, FitStatus::Fitted);
        EXPECT_EQ(current.parameters, (std::vector<double>{0, -1, level}));
    }
}

TEST(CurveFit, CorrectedExponentialKeepsAnExactStartForConstantData)
{
    // From these starts, the minimizers move to another A that changes nothing in the plain curve. It must not decide
    // anything: the start has no deviation, so it is the result.
    for (const auto& [count, level] :
         std::vector<std::pair<std::size_t, double>>{{6, 0.00011550447121135391}, {5, -0.00011692029297932766}, {4, 0.0019519031517349808}})
    {
        const std::vector<double> start{0, -1, level};
        const FitResult result = fitCurve(exponentialWith(start),
                                          grid(0, 0.1, count),
                                          std::vector<double>(count, level),
                                          options(FitDialect::Corrected, FitStart::FromCurrent));
        EXPECT_EQ(result.status, FitStatus::Fitted) << level;
        EXPECT_EQ(result.parameters, start);
        EXPECT_EQ(result.rmsDeviation, 0);
    }
    // An A this small changes nothing in the plain curve either, so this start is exact too. The other form, which is
    // compared with the line while |B| * x is at most 0.5, still has a deviation, and must not be asked.
    const std::vector<double> small{1e-40, -1, 2};
    const FitResult smallA = fitCurve(
        exponentialWith(small), grid(0, 0.1, 4), std::vector<double>(4, 2.0), options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(smallA.status, FitStatus::Fitted);
    EXPECT_EQ(smallA.parameters, small);
    // A level plain curve can also be the luck of rounding. For each of these, exp(B * x) is exactly 1 in doubles, but
    // the real curve differs from y by 0.3, 3e-5, 0.3 and 5e-10. The last one changes by only 1.5e-15 over the data,
    // but x starts at 1e6, and it is already that far from y there.
    struct Lucky
    {
        std::vector<double> start;
        double level;
        double firstX;
    };
    for (const auto& [start, level, firstX] : {Lucky{.start = {1e16, 1e-17, 2 - 1e16}, .level = 2, .firstX = 0},
                                               Lucky{.start = {1e12, 1e-17, 2 - 1e12}, .level = 2, .firstX = 0},
                                               Lucky{.start = {1e16, 1e-17, -1e16}, .level = 0, .firstX = 0},
                                               Lucky{.start = {1e16, 5e-32, 2 - 1e16}, .level = 2, .firstX = 1e6}})
    {
        SCOPED_TRACE(testing::Message() << start[0] << ' ' << start[1] << ", y " << level << ", x from " << firstX);
        const auto x = grid(firstX, 0.1, 31);
        const std::vector<double> y(x.size(), level);
        ASSERT_EQ(exponentialRms(x, y, start), 0);
        const FitResult result = fitCurve(exponentialWith(start), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
        EXPECT_FALSE(result.status == FitStatus::Fitted && result.parameters == start);
    }
    // These are really level: with B = 0, also for a huge A, where A * exp(B * x) is below the rounding of C, and where
    // it is almost 0 at every x. In the last one, A is 14 times C, and the other form loses too many digits of C.
    for (const auto& [start, level, firstX] : {Lucky{.start = {1e16, 0, 2 - 1e16}, .level = 2, .firstX = 0},
                                               Lucky{.start = {1, 0, 1}, .level = 2, .firstX = 0},
                                               Lucky{.start = {1e-17, -0.1, 2}, .level = 2, .firstX = 0},
                                               Lucky{.start = {1e-30, -5, 2}, .level = 2, .firstX = 0},
                                               Lucky{.start = {0, 1e-17, 2}, .level = 2, .firstX = 0},
                                               Lucky{.start = {1e20, -1, 2}, .level = 2, .firstX = 1000},
                                               Lucky{.start = {-0.007676993252288635, -0.8623963729117878, -0.0005528449774887724},
                                                     .level = -0.0005528449774887724,
                                                     .firstX = 1000}})
    {
        SCOPED_TRACE(testing::Message() << start[0] << ' ' << start[1]);
        const FitResult result = fitCurve(exponentialWith(start),
                                          grid(firstX, 0.1, 31),
                                          std::vector<double>(31, level),
                                          options(FitDialect::Corrected, FitStart::FromCurrent));
        EXPECT_EQ(result.status, FitStatus::Fitted);
        EXPECT_EQ(result.parameters, start);
    }
    // Other data can have no deviation by the luck of its rounding too. Here, A and C nearly cancel, and the data are the
    // rounded values of that curve. Without rounding, the curve is no better than the line, so it is not Fitted.
    const std::vector<double> lucky{1e11, 1e-9, -1e11};
    const auto x = grid(0, 0.1, 31);
    const auto rounded = evaluate(builtInFit(BuiltInFit::Exponential), lucky, x);
    ASSERT_EQ(exponentialRms(x, rounded, lucky), 0);
    EXPECT_NE(fitCurve(exponentialWith(lucky), x, rounded, options(FitDialect::Corrected, FitStart::FromCurrent)).status,
              FitStatus::Fitted);
    // Too few points stay too few.
    EXPECT_EQ(fitCurve(exponentialWith({0, -1, 2}),
                       grid(0, 0.1, 2),
                       std::vector<double>(2, 2.0),
                       options(FitDialect::Corrected, FitStart::FromCurrent))
                  .status,
              FitStatus::TooFewPoints);
    // Squares of deviations this small are 0, but the start does not fit exactly.
    const std::vector<double> tiny{0, -1, 2e-170};
    const FitResult notExact = fitCurve(
        exponentialWith(tiny), grid(0, 0.1, 8), std::vector<double>(8, 1e-170), options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_FALSE(notExact.status == FitStatus::Fitted && notExact.parameters == tiny);
    // Nor does a start whose deviations are too large for a double.
    const std::vector<double> far{0, -1, -1.5e308};
    const FitResult notFinite = fitCurve(
        exponentialWith(far), grid(0, 0.1, 8), std::vector<double>(8, 1.5e308), options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_FALSE(notFinite.status == FitStatus::Fitted && notFinite.parameters == far);
}

TEST(CurveFit, CorrectedExponentialWithAAndCFixedFindsANarrowValley)
{
    // set271 from motrackWindows' random check (#426 item 2): A and C fixed, both wrong on purpose, x far from 0, from
    // scratch. The rms only changes where A * exp(B * x) reaches the data, so the valley is narrow: 220.55 at B = -0.501,
    // 566 at -0.5 and 395.585 below about -0.55. The minimizers stop before their tolerance in it, and the move to the
    // nearest minimum reaches it. B and the rms of the minimum were calculated with 60 digits. The same shape at x from 15
    // has a wider valley.
    struct Case
    {
        double from;
        double magnitude;
        double rate;
        double rms;
    };
    const std::vector<double> y{
        -1815.3854585912081, -2281.495187112732, -2564.2048475698452, -2735.6782944277875, -2839.679938194236, -2902.7602344115103};
    for (const auto& [from, magnitude, rate, rms] :
         {Case{.from = 1000, .magnitude = 2.3278019210086264e+220, .rate = -0.50095048505290252, .rms = 219.97689366160314},
          Case{.from = 15, .magnitude = 1175619.9296522841, .rate = -0.50315192668559965, .rms = 219.68577545996347}})
    {
        SCOPED_TRACE(from);
        FitFunction function = exponentialWith({magnitude, 0, -2644.6156575860336});
        FitOptions settings = options(FitDialect::Corrected);
        settings.fixed = {true, false, true};
        const FitResult result = fitCurve(function, grid(from, 1, y.size()), y, settings);
        EXPECT_EQ(result.status, FitStatus::Fitted);
        EXPECT_NEAR(result.parameters[1], rate, 1e-9);
        EXPECT_LE(result.rmsDeviation, rms * (1 + 1e-12));
        EXPECT_EQ(result.parameters[0], magnitude);
        EXPECT_EQ(result.parameters[2], -2644.6156575860336);
        ASSERT_GT(result.uncertainties.size(), 1u);
        EXPECT_GT(result.uncertainties[1], 0);
    }
}

TEST(CurveFit, CorrectedExponentialWithAHugeFixedAIsNotFittedWhereCCannotBeStoredCloseEnough)
{
    // A = -1e12 fixed and B near 0 (#426 item 3): the data rise by 3.5, so C is about 1e12, where doubles are 1.2e-4
    // apart. No stored C is then within 1e-6 of the range of y of the best curve, so no result is at the minimum, as
    // where A cannot be stored. The data are A e^(B x) + C with B = -9.73e-13, rounded, and 1e-3 of noise. The check
    // evaluates the stored curve as (A + C) + A expm1(B x): with A e^(B x) + C, rounding at 1e12 would hide the miss.
    // `main` returned B = -5.75 and C = -1.7e8 as Fitted.
    const std::vector<double> x{0.0,
                                0.5081398219323836,
                                1.0162796438647672,
                                1.5244194657971506,
                                2.0325592877295344,
                                2.540699109661918,
                                3.048838931594301,
                                3.556978753526685};
    const std::vector<double> y{-0.6491151166356743,
                                -0.15473750511767567,
                                0.3396459539678541,
                                0.8337339641439991,
                                1.327966713369982,
                                1.8222921043852855,
                                2.316885817273303,
                                2.8114094185145837};
    FitOptions settings = options(FitDialect::Corrected);
    settings.fixed = {true, false, false};
    const FitResult result = fitCurve(exponentialWith({-1e12, 0, 0}), x, y, settings);
    EXPECT_NE(result.status, FitStatus::Fitted);
    EXPECT_EQ(result.parameters[0], -1e12);
}

TEST(CurveFit, CorrectedExponentialCallsOnlyAJumpWithinRoundingExact)
{
    // A jump at one end above a level of 1000. Where the level is exact apart from rounding (2 units in the last place),
    // no rate is the best one, so the data are degenerate. Where it varies by 1e-10, 450 times the limit of 4 EPSILON of
    // the largest y but far below 40,000 EPSILON, it is not a jump within rounding, and a fit is tried (#426, a limit
    // that no test caught).
    const double ulp = std::nextafter(1000.0, 2000.0) - 1000.0;
    for (const double jitter : {2 * ulp, 1e-10})
    {
        for (const bool growth : {true, false})
        {
            for (const FitStart start : {FitStart::FromScratch, FitStart::FromCurrent})
            {
                SCOPED_TRACE(testing::Message() << jitter << (growth ? " growth " : " decay ") << static_cast<int>(start));
                std::vector<double> y;
                y.reserve(9);
                for (int i = 0; i < 9; ++i)
                {
                    y.push_back((growth ? i == 8 : i == 0) ? 1001.0 : 1000.0 + (jitter * std::sin((1.7 * i) + 0.3)));
                }
                const FitResult result = fitCurve(
                    exponentialWith({1, growth ? 1.0 : -1.0, 1000}), grid(0, 1, y.size()), y, options(FitDialect::Corrected, start));
                EXPECT_EQ(result.status == FitStatus::DegenerateData, jitter < 1e-12) << static_cast<int>(result.status);
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialRefitOfAFittedResultStaysFitted)
{
    // A start that is already at the minimum cannot be improved, but it is a fit like any other (#426, maintainer
    // decision of 2026-12-11). Refitting a Fitted result from its own values must not turn it into NotImproved. In units
    // of 1e6 for x, the minimizers' steps in B cannot improve even on the guess from scratch, which was NotImproved
    // before. Scaling x leaves A and C as they are and divides B by the unit, so the fit in units of 1 checks that it is
    // consistent; its accuracy rests on the 50- and 60-digit references of the other tests.
    for (const double start : {0.0, 20.0, 100.0})
    {
        for (const double perUnit : {-1.5, 0.8})
        {
            SCOPED_TRACE(testing::Message() << start << ' ' << perUnit);
            const auto x = grid(start, 0.1, 25);
            const double reference = perUnit > 0 ? x.back() : x.front();
            std::vector<double> y;
            y.reserve(x.size());
            for (const double value : x)
            {
                y.push_back((3 * std::exp(perUnit * (value - reference))) - 2);
            }
            y = wiggle(y, 0.01);
            const FitResult plain = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
            ASSERT_EQ(plain.status, FitStatus::Fitted);
            constexpr double UNIT = 1e6;
            std::vector<double> scaledX = x;
            for (double& value : scaledX)
            {
                value *= UNIT;
            }
            const std::vector<double> expected{plain.parameters[0], plain.parameters[1] / UNIT, plain.parameters[2]};
            const FitResult scratch = fitCurve(builtInFit(BuiltInFit::Exponential), scaledX, y);
            const FitResult again =
                fitCurve(exponentialWith(scratch.parameters), scaledX, y, options(FitDialect::Corrected, FitStart::FromCurrent));
            const FitResult refit =
                fitCurve(exponentialWith(plain.parameters), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
            for (const FitResult* result : {&scratch, &again})
            {
                EXPECT_EQ(result->status, FitStatus::Fitted);
                ASSERT_EQ(result->parameters.size(), expected.size());
                for (std::size_t i = 0; i < expected.size(); ++i)
                {
                    EXPECT_NEAR(result->parameters[i] / expected[i], 1, 1e-4) << i;
                }
            }
            EXPECT_EQ(refit.status, FitStatus::Fitted);
            for (std::size_t i = 0; i < expected.size(); ++i)
            {
                EXPECT_NEAR(refit.parameters[i] / plain.parameters[i], 1, 1e-6) << i;
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialFitsTinyGapsOfXAsTheirUnitsOfOne)
{
    // Gaps of x down to 1e-16 (#426 item 8, `leadsToFastLimit` with gaps of 1e-12 and less): scaling x leaves A and C as
    // they are and multiplies B by the inverse, from scratch and from a user's start with nothing fixed, which is where
    // the check of a rms that only falls to the fastest rate runs.
    for (const double perUnit : {-1.5, 0.8})
    {
        const auto plainX = grid(0, 0.1, 25);
        std::vector<double> y;
        y.reserve(plainX.size());
        for (const double value : plainX)
        {
            y.push_back((3 * std::exp(perUnit * value)) - 2);
        }
        y = wiggle(y, 0.01);
        const FitResult plain = fitCurve(builtInFit(BuiltInFit::Exponential), plainX, y);
        ASSERT_EQ(plain.status, FitStatus::Fitted);
        for (const double unit : {1e-9, 1e-12, 1e-15})
        {
            std::vector<double> x = plainX;
            for (double& value : x)
            {
                value *= unit;
            }
            const FitResult scratch = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
            const FitResult user =
                fitCurve(exponentialWith({2.5, perUnit * 1.2 / unit, -1.5}), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
            for (const FitResult* result : {&scratch, &user})
            {
                SCOPED_TRACE(testing::Message() << perUnit << ' ' << unit << (result == &user ? " user" : " scratch"));
                EXPECT_EQ(result->status, FitStatus::Fitted);
                ASSERT_EQ(result->parameters.size(), 3U);
                EXPECT_NEAR(result->parameters[0] / plain.parameters[0], 1, 1e-6);
                EXPECT_NEAR(result->parameters[1] * unit / plain.parameters[1], 1, 1e-6);
                EXPECT_NEAR(result->parameters[2] / plain.parameters[2], 1, 1e-6);
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialReturnsWithAHugeFixedAOnTinyData)
{
    // The slowest rate the guess tries with A fixed is 0.01 of the range of y over |A|. For |A| / range of y above about
    // 1e322 it underflowed to 0, and the search never ended without a cancellation (#512 review). No rate can make such a
    // curve fit these data, so there is no Fitted result, but the fit must return.
    struct Case
    {
        double magnitude;
        std::vector<double> y;
    };
    const std::vector<Case> cases{{.magnitude = 1e300, .y = {0, 1e-25, 3e-25, 2e-25}},
                                  {.magnitude = -1e300, .y = {0, 1e-25, 3e-25, 2e-25}},
                                  {.magnitude = 1e100, .y = {0, 1e-300, 3e-300}}};
    for (const Case& c : cases)
    {
        SCOPED_TRACE(testing::Message() << c.magnitude << ' ' << c.y.size());
        for (const FitStart start : {FitStart::FromScratch, FitStart::FromCurrent})
        {
            FitOptions settings = options(FitDialect::Corrected, start);
            settings.fixed = {true, false, false};
            const FitResult result = fitCurve(exponentialWith({c.magnitude, -1, 0}), grid(0, 1, c.y.size()), c.y, settings);
            EXPECT_NE(result.status, FitStatus::Fitted);
            ASSERT_EQ(result.parameters.size(), 3U);
            EXPECT_EQ(result.parameters[0], c.magnitude);
        }
    }
}

TEST(CurveFit, CorrectedExponentialWithAFixedLevelFitsAtAnySizeOfY)
{
    // With A or C fixed, the checks used the stored curve's sum of squares, which overflows for y near 1e160 and loses its
    // precision far below 1: right fits were refused (#512 review). Scaling y scales A and C and leaves B, so the fit at
    // a scale of 1 checks the others.
    const auto x = grid(0, 0.1, 25);
    std::vector<double> plainY;
    plainY.reserve(x.size());
    for (const double value : x)
    {
        plainY.push_back((3 * std::exp(-1.5 * value)) - 2);
    }
    plainY = wiggle(plainY, 0.01);
    for (const std::size_t which : {0U, 2U})
    {
        FitOptions settings = options(FitDialect::Corrected, FitStart::FromScratch);
        settings.fixed = {which == 0, false, which == 2};
        const FitResult plain = fitCurve(exponentialWith({3, -1.2, -2}), x, plainY, settings);
        ASSERT_EQ(plain.status, FitStatus::Fitted);
        for (const double scale : {1e-180, 1e-160, 1e160, 1e170, 1e180})
        {
            SCOPED_TRACE(testing::Message() << "fixed " << which << ", scale " << scale);
            std::vector<double> y = plainY;
            for (double& value : y)
            {
                value *= scale;
            }
            const FitResult result = fitCurve(exponentialWith({3 * scale, -1.2, -2 * scale}), x, y, settings);
            EXPECT_EQ(result.status, FitStatus::Fitted);
            ASSERT_EQ(result.parameters.size(), 3U);
            EXPECT_NEAR(result.parameters[0] / scale / plain.parameters[0], 1, 1e-6);
            EXPECT_NEAR(result.parameters[1] / plain.parameters[1], 1, 1e-6);
            EXPECT_NEAR(result.parameters[2] / scale / plain.parameters[2], 1, 1e-6);
        }
    }
}

TEST(CurveFit, CorrectedExponentialFromALevelStartReachesItsMinimum)
{
    // Before #427, the minimizers moved from this level start only to another A with the same deviation, which is worse
    // than the line, so the result was NotImproved. The refinement in normalized units (#406) now reaches the best curve:
    // B = -12.25 with an rms of 1.731306, against 1.870673 for the line and 1.7710 for the fastest decay (60 digits).
    // The rms of the two minima of these data; the first is not sqrt(3).
    constexpr double BEST_RMS = 1.731306; // NOLINT(modernize-use-std-numbers)
    constexpr double GROWTH_RMS = 1.829032;
    const std::vector<double> start{0, -1, 4};
    const std::vector<double> y{6, 6, 2, 2, 5, 1, 3, 7, 2, 4, 5, 5};
    const auto x = grid(0, 0.1, y.size());
    const FitResult result = fitCurve(exponentialWith(start), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(result.status, FitStatus::Fitted);
    EXPECT_NEAR(result.parameters[1], -12.25, 0.05);
    EXPECT_NEAR(result.rmsDeviation, BEST_RMS, 1e-6);
    // Every level start that ends Fitted ends at one of the two minima: that one, or a growth at B = 7.75 with an rms of
    // 1.829032, also better than the line (60 digits). NotImproved, which none of these reaches on glibc, would return
    // exactly the start (CorrectedExponentialThatIsNotImprovedKeepsItsStart).
    std::size_t fitted = 0;
    std::size_t best = 0;
    for (const double rate : {-1.0, -0.1, 0.1, 1.0, 5.0})
    {
        for (const double level : {0.0, 4.0, 10.0})
        {
            SCOPED_TRACE(std::to_string(rate) + " " + std::to_string(level));
            const std::vector<double> levelStart{0, rate, level};
            const FitResult fit = fitCurve(exponentialWith(levelStart), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
            if (fit.status == FitStatus::Fitted)
            {
                ++fitted;
                best += std::abs(fit.rmsDeviation - BEST_RMS) <= 1e-6 ? 1 : 0;
                EXPECT_TRUE(std::abs(fit.rmsDeviation - BEST_RMS) <= 1e-6 || std::abs(fit.rmsDeviation - GROWTH_RMS) <= 1e-6)
                    << fit.rmsDeviation;
            }
            else if (fit.status == FitStatus::NotImproved)
            {
                EXPECT_EQ(fit.parameters, levelStart);
            }
        }
    }
    EXPECT_GE(fitted, 10U);
    // Which of the two a start reaches depends on the last bits of exp: 7 of 14 reach the best one with glibc, 4 on
    // Windows.
    EXPECT_GE(best, 1U);
    // For these data, the rms falls without a rise from the rate of the start to a minimum that is better than the line
    // (2.8978 against 2.9154), so the fit moves there (#426 item 2).
    const std::vector<double> better{4, 8, 2, 1, 2, 8, 1, 7, 5, 1, 1, 8};
    const FitResult moved =
        fitCurve(exponentialWith(start), grid(0, 0.1, better.size()), better, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(moved.status, FitStatus::Fitted);
    EXPECT_NEAR(moved.parameters[1], -7.8836, 1e-3);
    EXPECT_LT(moved.rmsDeviation, 2.898);
}

TEST(CurveFit, CorrectedExponentialFitsCurvesFarFromZero)
{
    // Far from x = 0, A can be huge while A * exp(B * x) is ordinary. The expm1 form then loses its digits, so the check
    // against the line must not use it there. Near B * x = -33 its error is about 0.03, more than the deviations of a
    // line from the two curves with a rate of 0.1, so it would refuse them. Near -100 it is 0 at every point.
    struct Case
    {
        double rate;
        double shift;
    };
    for (const Case& c : {Case{.rate = 0.1, .shift = -330},
                          Case{.rate = -0.1, .shift = 330},
                          Case{.rate = 1.2, .shift = -100},
                          Case{.rate = -0.3, .shift = 300}})
    {
        SCOPED_TRACE(c.shift);
        const auto x = grid(c.shift, 0.1, 31);
        std::vector<double> y;
        y.reserve(x.size());
        for (const double value : x)
        {
            y.push_back((2 * std::exp(c.rate * (value - c.shift))) + 0.5);
        }
        const FitResult result = fitCurve(builtInFit(BuiltInFit::Exponential), x, wiggle(y, 0.001));
        EXPECT_EQ(result.status, FitStatus::Fitted);
        EXPECT_NEAR(result.parameters[1], c.rate, 0.01);
    }
}

TEST(CurveFit, CorrectedExponentialFindsSlowRatesWithAFixedValue)
{
    // The data of CorrectedExponentialSearchesBothSidesOfZero, with A or C fixed at the best curve's value. The best of
    // the other two is then that curve's as well. A or C decides a slow rate almost alone, so unlike there the rate is
    // sharp: it must be right to 1e-5. Searching one side ends 6e-4 and 3e-3 away.
    struct Case
    {
        std::vector<double> y;
        std::vector<double> expected; ///< A, B and C, from a search with 80 digits.
    };
    const std::vector<Case> cases = {{.y = {0.9463, 1.7180, 2.4897, 3.2614, 4.0330, 4.8047, 5.5764, 6.3481, 7.1198, 7.8914},
                                      .expected = {-3.9302719601556e5, -1.9634438176863e-6, 3.9302814232647e5}},
                                     {.y = {-0.40594, -1.11793, -1.82992, -2.54190, -3.25389, -3.96588, -4.67787, -5.38985},
                                      .expected = {2.1290925326398e6, -3.3440923932180e-7, -2.1290929385806e6}}};
    for (const Case& c : cases)
    {
        for (const std::size_t which : {0U, 2U})
        {
            SCOPED_TRACE(testing::Message() << c.y.size() << " points, fixed " << which);
            const auto x = grid(0, 1, c.y.size());
            std::vector<double> start{1, -1, 0};
            start[which] = c.expected[which];
            FitOptions settings;
            settings.fixed = {which == 0, false, which == 2};
            const FitResult result = fitCurve(exponentialWith(start), x, c.y, settings);
            EXPECT_EQ(result.status, FitStatus::Fitted);
            for (std::size_t i = 0; i < c.expected.size(); ++i)
            {
                EXPECT_NEAR(result.parameters[i] / c.expected[i], 1, 1e-5) << i;
            }
        }
    }
}

TEST(CurveFit, CorrectedExponentialIsComparedWithTheLineAtAnySize)
{
    // From a start where B makes the curve a level line, the minimizers stay near there. Where the squares of the
    // deviations vanish or overflow, such a curve must not pass for one as good as the sloping line. None of these
    // fits gets better than the line, so none may be Fitted.
    for (const bool ofX : {false, true})
    {
        for (const double unit : {1e-300, 1e-170, 1e-150, 1e-100, 1e-6, 1.0, 1e6, 1e100, 1e150, 1e160, 1e300})
        {
            SCOPED_TRACE(testing::Message() << (ofX ? "x " : "y ") << unit);
            const double unitX = ofX ? unit : 1;
            const double unitY = ofX ? 1 : unit;
            std::vector<double> x;
            std::vector<double> y;
            double mean = 0;
            for (const double value : grid(1, 1, 12))
            {
                x.push_back(unitX * value);
                y.push_back(unitY * (3 + (0.5 * value) + (0.1 * std::sin(1.7 * value))));
                mean += y.back() / 12;
            }
            const std::vector<double> level{unitY, -1000 / unitX, mean};
            const FitResult current = fitCurve(exponentialWith(level), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
            EXPECT_TRUE(current.status == FitStatus::NotImproved || current.status == FitStatus::NotConverged);

            // From scratch the curve is the same at every size, and better than the line. For large x the minimizers'
            // absolute steps in B cannot improve on the guess, but the guess is already the best curve, so it is Fitted
            // like any other result at the minimum (#426, maintainer decision of 2026-12-11).
            const FitResult scratch = fitCurve(builtInFit(BuiltInFit::Exponential), x, y);
            EXPECT_EQ(scratch.status, FitStatus::Fitted);
            // Compared in units of the data, so that this check cannot vanish or overflow either.
            std::vector<double> scaledX;
            std::vector<double> scaledY;
            for (std::size_t i = 0; i < x.size(); ++i)
            {
                scaledX.push_back(x[i] / unitX);
                scaledY.push_back(y[i] / unitY);
            }
            const std::vector<double> parameters{
                scratch.parameters[0] / unitY, scratch.parameters[1] * unitX, scratch.parameters[2] / unitY};
            EXPECT_LT(exponentialRms(scaledX, scaledY, parameters), lineRms(scaledX, scaledY));
        }
    }
}

TEST(CurveFit, CorrectedExponentialLineWithAnUndefinedStart)
{
    // The data decides before the start is looked at: a straight line has no best exponential whatever the start.
    const auto x = grid(0, 0.1, 31);
    std::vector<double> y;
    y.reserve(x.size());
    for (const double value : x)
    {
        y.push_back(1 + (2 * value));
    }
    const std::vector<double> start{0, 1e6, 0}; // 0 * infinity
    const FitResult line = fitCurve(exponentialWith(start), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(line.status, FitStatus::DegenerateData);
    EXPECT_EQ(line.parameters, start);
    y[7] += 0.1;
    const FitResult bent = fitCurve(exponentialWith(start), x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_EQ(bent.status, FitStatus::UndefinedAtStart);
}

TEST(CurveFit, CancellationStopsTheExponentialGuess)
{
    // The guess never evaluates the model, so a fit that was cancelled during the guess has not evaluated it either.
    // The callback says so only once, as a button that is released would.
    const FitFunction exponential = builtInFit(BuiltInFit::Exponential);
    const auto x = grid(0, 1e-4, 30'000);
    const auto y = wiggle(evaluate(exponential, std::vector<double>{2, -1.5, 0.5}, x), 0.02);
    for (const std::size_t stopAt : {2U, 3U, 9U, 100U})
    {
        std::size_t calls = 0;
        std::size_t evaluations = 0;
        FitFunction counting = exponential;
        counting.model = [&evaluations, model = exponential.model](double value, std::span<const double> parameters)
        {
            ++evaluations;
            return model(value, parameters);
        };
        FitOptions settings;
        settings.cancelled = [&calls, stopAt]
        {
            return ++calls == stopAt;
        };
        const FitResult result = fitCurve(counting, x, y, settings);
        EXPECT_EQ(result.status, FitStatus::Cancelled) << stopAt;
        EXPECT_EQ(calls, stopAt);
        EXPECT_EQ(evaluations, 0u) << stopAt;
    }
}

TEST(CurveFit, CancellationStopsTheExponentialGuessWithinOneBlock)
{
    // `fitCurve` never asks again after a stop, so only the guess itself shows whether it goes on. Here `poll` returns true
    // once. A guess that went on would call it again. A pass over the 30,000 points has eight blocks, and one evaluation
    // of a rate has several passes, so these stops are in different blocks and passes, also in later rates.
    const auto x = grid(0, 1e-4, 30'000);
    const auto y = wiggle(evaluate(builtInFit(BuiltInFit::Exponential), std::vector<double>{2, -1.5, 0.5}, x), 0.02);
    const std::vector<double> fallback{1, -1, 0};
    for (const std::size_t stopAt : {1U, 3U, 8U, 9U, 20U, 30U, 100U, 1000U, 3000U})
    {
        std::size_t calls = 0;
        static_cast<void>(motrack::science::fit_detail::initialGuess(BuiltInFit::Exponential,
                                                                     x,
                                                                     y,
                                                                     fallback,
                                                                     FitDialect::Corrected,
                                                                     {},
                                                                     [&calls, stopAt](std::size_t) { return ++calls == stopAt; }));
        EXPECT_EQ(calls, stopAt);
    }
}

TEST(CurveFit, CancellationStopsTheChecksAfterTheFit)
{
    // The checks after the fit never evaluate the model, and the minimizers evaluate it between any two polls. So once
    // the model has been evaluated, several polls in a row without an evaluation are inside the checks.
    const FitFunction exponential = builtInFit(BuiltInFit::Exponential);
    const auto x = grid(0, 1e-4, 30'000);
    const auto y = wiggle(evaluate(exponential, std::vector<double>{2, -1.5, 0.5}, x), 0.02);
    // Each pass over the 30,000 points polls about every 4,096 of them. The check against the line makes four passes,
    // with one stop in each, and then the score of the fitted rate makes three. From the user's values, two more scores
    // follow: one for a faster and one for a slower rate.
    struct Stop
    {
        FitStart start;
        std::size_t after;
    };
    for (const auto [start, stopAfter] : {Stop{.start = FitStart::FromScratch, .after = 3},
                                          Stop{.start = FitStart::FromScratch, .after = 12},
                                          Stop{.start = FitStart::FromScratch, .after = 18},
                                          Stop{.start = FitStart::FromScratch, .after = 25},
                                          Stop{.start = FitStart::FromScratch, .after = 33},
                                          Stop{.start = FitStart::FromScratch, .after = 40},
                                          Stop{.start = FitStart::FromScratch, .after = 46},
                                          Stop{.start = FitStart::FromCurrent, .after = 60},
                                          Stop{.start = FitStart::FromCurrent, .after = 80}})
    {
        SCOPED_TRACE(testing::Message() << (start == FitStart::FromScratch ? "from scratch" : "from the user's values"));
        std::size_t evaluations = 0;
        std::size_t evaluationsAtLastPoll = 0;
        std::size_t pollsWithoutEvaluation = 0;
        std::size_t stops = 0;
        std::size_t evaluationsAtStop = 0;
        FitFunction counting = exponentialWith({2, -1.5, 0.5});
        counting.model = [&evaluations, model = exponential.model](double value, std::span<const double> parameters)
        {
            ++evaluations;
            return model(value, parameters);
        };
        FitOptions settings;
        settings.start = start;
        settings.cancelled = [&]
        {
            pollsWithoutEvaluation = evaluations > 0 && evaluations == evaluationsAtLastPoll ? pollsWithoutEvaluation + 1 : 0;
            evaluationsAtLastPoll = evaluations;
            if (pollsWithoutEvaluation != stopAfter || stops != 0)
            {
                return false; // Only once, as a button that is released would.
            }
            ++stops;
            evaluationsAtStop = evaluations;
            return true;
        };
        const FitResult result = fitCurve(counting, x, y, settings);
        EXPECT_EQ(stops, 1u) << stopAfter;
        EXPECT_EQ(result.status, FitStatus::Cancelled) << stopAfter;
        EXPECT_EQ(evaluations, evaluationsAtStop) << stopAfter;
    }
}

TEST(CurveFit, FixedValuesChangeOnlyCorrectedsExponentialGuess)
{
    using motrack::science::fit_detail::builtInDefaults;
    using motrack::science::fit_detail::initialGuess;
    // Compared bit for bit: a NaN, which Tracker's Gaussian guess can hold, never equals itself.
    const auto bits = [](const std::optional<std::vector<double>>& guess)
    {
        std::vector<std::uint64_t> result;
        for (const double value : guess.value_or(std::vector<double>{}))
        {
            result.push_back(std::bit_cast<std::uint64_t>(value));
        }
        return std::pair(guess.has_value(), result);
    };
    const auto x = grid(0.1, 0.1, 31);
    const std::vector<std::vector<double>> data = {
        wiggle(evaluate(builtInFit(BuiltInFit::Exponential), std::vector<double>{2, -1.5, 0.5}, x), 0.02),
        wiggle(evaluate(builtInFit(BuiltInFit::Sinusoid), std::vector<double>{1.5, 4, 0.7, 2}, x), 0.02),
        wiggle(evaluate(builtInFit(BuiltInFit::Gaussian), std::vector<double>{3, 1.2, 0.7}, x), 0.02)};
    std::size_t changed = 0;
    for (const auto& y : data)
    {
        for (const BuiltInFit kind : ALL_BUILT_IN_FITS)
        {
            const auto defaults = builtInDefaults(kind);
            for (const FitDialect dialect : DIALECTS)
            {
                const auto free = bits(initialGuess(kind, x, y, defaults, dialect));
                for (std::size_t mask = 1; mask < (std::size_t{1} << defaults.size()); ++mask)
                {
                    std::vector<std::optional<double>> fixed(defaults.size());
                    for (std::size_t i = 0; i < fixed.size(); ++i)
                    {
                        fixed[i] = ((mask >> i) & 1U) != 0 ? std::optional(1.25) : std::nullopt;
                    }
                    const bool same = bits(initialGuess(kind, x, y, defaults, dialect, fixed)) == free;
                    if (kind == BuiltInFit::Exponential && dialect == FitDialect::Corrected)
                    {
                        changed += same ? 0 : 1;
                    }
                    else
                    {
                        EXPECT_TRUE(same) << static_cast<int>(kind) << ' ' << static_cast<int>(dialect) << ' ' << mask;
                    }
                }
            }
        }
    }
    EXPECT_GT(changed, 0u);
}

TEST(CurveFit, SubstitutionCollisions)
{
    using motrack::science::trackerSubstitutionCollisions;
    for (const BuiltInFit kind : ALL_BUILT_IN_FITS)
    {
        EXPECT_TRUE(trackerSubstitutionCollisions(builtInFit(kind)).empty());
    }
    FitFunction cosine;
    cosine.expression = "a*cos(b*x)+c";
    cosine.parameters = {parameter("a", 1), parameter("b", 2), parameter("c", 0)};
    EXPECT_EQ(trackerSubstitutionCollisions(cosine), (std::vector<std::string>{"c"}));
    EXPECT_EQ(trackerSubstitutionCollisions(cosine, {false, false, true}), (std::vector<std::string>{"c"}));
    FitFunction damped = builtInFit(BuiltInFit::DampedSine);
    damped.parameters[3].value = 1.0e-4;
    EXPECT_EQ(trackerSubstitutionCollisions(damped, {false, false, false, true, false}), (std::vector<std::string>{"E"}));
    damped.parameters[3].value = 0.5;
    EXPECT_TRUE(trackerSubstitutionCollisions(damped, {false, false, false, true, false}).empty());
    damped.parameters[3].value = -2.5e7;
    EXPECT_EQ(trackerSubstitutionCollisions(damped, {false, false, false, true, false}), (std::vector<std::string>{"E"}));
    FitFunction exponent;
    exponent.expression = "A+E7*x";
    exponent.parameters = {parameter("A", 1.0e7), parameter("E7", 1)};
    EXPECT_EQ(trackerSubstitutionCollisions(exponent, {true, false}), (std::vector<std::string>{"E7"}));
    exponent.parameters[0].value = NOT_A_NUMBER;
    EXPECT_TRUE(trackerSubstitutionCollisions(exponent, {true, false}).empty());
    exponent.parameters[0].value = 0.0;
    EXPECT_TRUE(trackerSubstitutionCollisions(exponent, {true, false}).empty());
    FitFunction prefix;
    prefix.expression = "k*x+k2";
    prefix.parameters = {parameter("k", 1), parameter("k2", 2), parameter("", 0)};
    EXPECT_EQ(trackerSubstitutionCollisions(prefix), (std::vector<std::string>{"k"}));
}

/// A user fit compiled by the K1 expression kernel over {x, parameters...}, as slice I4 binds it.
FitFunction expressionFit(const std::string& text, std::vector<motrack::science::FitParameter> parameters)
{
    std::vector<std::string> names{"x"};
    for (const auto& p : parameters)
    {
        names.push_back(p.name);
    }
    const auto compiled = motrack::science::parseExpression(text, names);
    EXPECT_TRUE(compiled.hasValue()) << text;
    FitFunction f;
    f.name = "user";
    f.expression = text;
    f.parameters = std::move(parameters);
    if (compiled)
    {
        f.model = [expression = *compiled](double x, std::span<const double> p)
        {
            std::vector<double> values{x};
            values.insert(values.end(), p.begin(), p.end());
            return expression.evaluate(values);
        };
    }
    return f;
}

/// Tracker's Fit Builder parses user fits through OSP's UserFunction, which rejects a `+` exponent and
/// fits the constant 0 instead (#215). MoTrack fits the model as written: the same parameters as for the
/// plus-free spelling, bit for bit, and the synthetic ones that generated the data.
TEST(CurveFit, UserFitWithAPlusExponentLiteral)
{
    struct Case
    {
        std::string text;
        std::string plusFree;
        std::vector<std::string> names;
        std::vector<double> truth;
        std::vector<double> y;
    };
    const auto x = grid(0, 0.1, 21);
    std::vector<double> line;
    std::vector<double> decay;
    line.reserve(x.size());
    decay.reserve(x.size());
    for (const double xi : x)
    {
        line.push_back((0.0025 * xi * 1000.0) - 1.5);
        decay.push_back((2.0 * std::exp(-xi * 10.0 / 3.0)) + 0.5);
    }
    const std::vector<Case> cases = {
        {.text = "m*x*1e+3+b", .plusFree = "m*x*1e3+b", .names = {"m", "b"}, .truth = {0.0025, -1.5}, .y = line},
        {.text = "A*exp(-x*1e+1/T)+C", .plusFree = "A*exp(-x*1e1/T)+C", .names = {"A", "T", "C"}, .truth = {2.0, 3.0, 0.5}, .y = decay},
    };
    for (const Case& c : cases)
    {
        SCOPED_TRACE(c.text);
        std::vector<std::string_view> names{"x"};
        names.insert(names.end(), c.names.begin(), c.names.end());
        const auto parsed = motrack::science::parseExpression(c.text, names);
        const auto parsedPlain = motrack::science::parseExpression(c.plusFree, names);
        ASSERT_TRUE(parsed.hasValue() && parsedPlain.hasValue());
        EXPECT_TRUE(parsed->trackerDifferences().plusExponentSign); // I4 warns that Tracker fits 0 here.
        EXPECT_FALSE(parsedPlain->trackerDifferences().any());
        std::vector<motrack::science::FitParameter> start;
        start.reserve(c.names.size());
        for (std::size_t i = 0; i < c.names.size(); ++i)
        {
            start.push_back(parameter(c.names[i], c.truth[i] * 1.03));
        }
        const FitFunction plus = expressionFit(c.text, start);
        const FitFunction plain = expressionFit(c.plusFree, start);
        ASSERT_TRUE(plus.model && plain.model);
        for (const FitDialect dialect : DIALECTS)
        {
            SCOPED_TRACE(dialect == FitDialect::Tracker ? "tracker" : "corrected");
            const FitResult result = fitCurve(plus, x, c.y, options(dialect, FitStart::FromCurrent));
            EXPECT_TRUE(result.status == FitStatus::Fitted || result.status == FitStatus::NotImproved);
            expectNear(c.truth, result.parameters, 1e-6);
            EXPECT_LT(result.rmsDeviation, 1e-6);
            EXPECT_FALSE(result.nonRealValues);
            const FitResult reference = fitCurve(plain, x, c.y, options(dialect, FitStart::FromCurrent));
            EXPECT_EQ(result.parameters, reference.parameters);
            EXPECT_EQ(result.status, reference.status);
        }
    }
}

TEST(CurveFit, UncertaintyText)
{
    using motrack::science::formatUncertainParameter;
    EXPECT_EQ(formatUncertainParameter(2.0100000000000002, 0.041231056256139244), "2.01 \xC2\xB1 0.04");
    EXPECT_EQ(formatUncertainParameter(-0.0, 0.25), "-0.0 \xC2\xB1 0.3");
    EXPECT_EQ(formatUncertainParameter(9.99, 0.004), "9.990 \xC2\xB1 0.004");
    EXPECT_EQ(formatUncertainParameter(0.996, 0.004), "(9.96 \xC2\xB1 0.04) E-1");
    EXPECT_EQ(formatUncertainParameter(5.0e-7, 0.4), "(0 \xC2\xB1 4) E-1");
    EXPECT_FALSE(formatUncertainParameter(INFINITE, 1.0));
    EXPECT_FALSE(formatUncertainParameter(1.0, INFINITE));
    EXPECT_FALSE(formatUncertainParameter(NOT_A_NUMBER, 1.0));
}

TEST(CurveFit, MinimizersHandleEmptyAndUndefinedObjectives)
{
    std::vector<double> none;
    const auto objective = [](std::span<const double>)
    {
        return 0.0;
    };
    EXPECT_EQ(motrack::science::hessianMinimize(objective, none, 20, 1e-6).iterations, 0);
    EXPECT_FALSE(motrack::science::levenbergMarquardtMinimize(objective, none, 20, 1e-6).converged);
    std::vector<double> x = {0.5};
    const auto undefined = [](std::span<const double>)
    {
        return NOT_A_NUMBER;
    };
    const auto result = motrack::science::hessianMinimize(undefined, x, 20, 1e-6);
    EXPECT_TRUE(std::isnan(result.error));
    EXPECT_FALSE(result.reachedTolerance);
    EXPECT_EQ(x[0], 0.5);
    // OSP's LevenbergMarquardt reports success after a NaN step; reachedTolerance does not.
    const auto lm = motrack::science::levenbergMarquardtMinimize(undefined, x, 20, 1e-6);
    EXPECT_TRUE(lm.converged);
    EXPECT_FALSE(lm.reachedTolerance);
    const auto bowl = [](std::span<const double> p)
    {
        return ((p[0] - 1) * (p[0] - 1)) + 1;
    };
    EXPECT_TRUE(motrack::science::hessianMinimize(bowl, x, 20, 1e-6).reachedTolerance);
    EXPECT_TRUE(motrack::science::levenbergMarquardtMinimize(bowl, x, 20, 1e-6).reachedTolerance);
}

TEST(CurveFit, GaussianDividesLikeTheParserAtZeroWidth)
{
    // OSP evaluates the Gaussian through SuryonoParser, which divides by 1.0e-128 instead of 0 (#374): at zero width
    // the model is A at x = B and 0 elsewhere, not the NaN of a native 0/0.
    const FitFunction gaussian = builtInFit(BuiltInFit::Gaussian);
    const std::vector<double> zeroWidth{2, 0.25, 0};
    EXPECT_EQ(gaussian.model(0.25, zeroWidth), 2.0);
    EXPECT_EQ(gaussian.model(0.5, zeroWidth), 0.0);
    EXPECT_EQ(gaussian.model(-3, zeroWidth), 0.0);
    // A width whose square underflows to zero divides the same way.
    const std::vector<double> underflow{2, 0.25, 1e-200};
    EXPECT_EQ(gaussian.model(0.25, underflow), 2.0);
    EXPECT_EQ(gaussian.model(0.5, underflow), 0.0);
    // A start at zero width is therefore defined, and both dialects fit from it instead of reporting an undefined
    // start. The fit oracle's gaussian/zero-width cases pin Tracker's numbers.
    const auto x = grid(-1, 0.25, 9);
    const auto y = evaluate(gaussian, std::vector<double>{2, 0.1, 0.5}, x);
    for (const FitDialect dialect : {FitDialect::Tracker, FitDialect::Corrected})
    {
        const FitResult result =
            fitCurve(withValues(gaussian, std::vector<double>{2, 0, 0}), x, y, options(dialect, FitStart::FromCurrent));
        EXPECT_NE(result.status, FitStatus::UndefinedAtStart);
        EXPECT_FALSE(result.nonRealValues);
        EXPECT_TRUE(std::isfinite(result.rmsDeviation));
    }
}

void expectMinimumOrNoEstimate(const FitResult& result, std::span<const double> minimum);

TEST(CurveFit, CorrectedLeavesAStartWhoseSquaredDeviationsOverflow)
{
    // Every model value is finite at this start, but the largest deviation is about 1.4e217 and its square overflows:
    // the plain sum of squares is +inf for the start and for every vector near it (#372).
    const auto x = grid(0, 0.5, 21);
    FitFunction exponential = builtInFit(BuiltInFit::Exponential);
    const auto y = wiggle(evaluate(exponential, std::vector<double>{1.5, -0.3, 0.2}, x), 0.01);
    const std::vector<double> start{1, 50, 0};
    exponential = withValues(exponential, start);
    const double largest = exponential.model(x.back(), start);
    ASSERT_TRUE(std::isfinite(largest));
    ASSERT_TRUE(std::isinf(largest * largest));
    // Tracker reports the infinite rms without a warning (the fit oracle's exponential/overflowing-start case).
    const FitResult tracker = fitCurve(exponential, x, y, options(FitDialect::Tracker, FitStart::FromCurrent));
    EXPECT_TRUE(std::isinf(tracker.rmsDeviation));
    EXPECT_FALSE(tracker.nonRealValues);
    // Corrected reports the start's rms, which is representable: the largest deviation over sqrt(points), to rounding.
    FitOptions manual = options(FitDialect::Corrected, FitStart::FromCurrent);
    manual.autofit = false;
    const FitResult evaluated = fitCurve(exponential, x, y, manual);
    EXPECT_EQ(evaluated.status, FitStatus::Manual);
    EXPECT_FALSE(evaluated.nonRealValues);
    EXPECT_NEAR(evaluated.rmsDeviation / (largest / std::sqrt(static_cast<double>(x.size()))), 1.0, 1e-9);
    // With Autofit it minimizes on deviations divided by the largest one, so it can leave the region.
    const FitResult corrected = fitCurve(exponential, x, y, options(FitDialect::Corrected, FitStart::FromCurrent));
    EXPECT_NE(corrected.status, FitStatus::UndefinedAtStart);
    EXPECT_FALSE(corrected.nonRealValues);
    ASSERT_TRUE(std::isfinite(corrected.rmsDeviation));
    // It lowers the deviation and moves the rate toward the data. From so far away (the deviation spans 200 orders of
    // magnitude in the rate) it stops long before the minimum with glibc's exp, and says so: NotConverged, without
    // uncertainties. It may only ever report Fitted at the least-squares minimum (#406).
    EXPECT_LT(corrected.rmsDeviation, evaluated.rmsDeviation);
    EXPECT_LT(corrected.parameters[1], start[1]);
    expectMinimumOrNoEstimate(corrected, exponentialLeastSquares(x, y, {1.5, -0.3, 0.2}));
}

// ---------------------------------------------------------------------------------------------
// Corrected reports Fitted only at a minimum, whatever the magnitude of the start or the data (#406).

/// MoTrack #406's line: y = 2x + 1 plus a wiggle of 0.01 at x = 0..20, times `factor`.
std::vector<double> issueLine(std::span<const double> x, double factor)
{
    std::vector<double> y;
    for (const double xi : x)
    {
        y.push_back((2 * xi) + 1);
    }
    y = wiggle(std::move(y), 0.01);
    for (double& value : y)
    {
        value *= factor;
    }
    return y;
}

struct LeastSquares
{
    std::vector<double> parameters;
    std::vector<double> sigmas;
    double rms = 0.0;
};

/// Least squares for A*x + B with B fixed: A = sum x (y - B) / sum x^2, with the standard error of A.
LeastSquares slopeLeastSquares(std::span<const double> x, std::span<const double> y, double intercept)
{
    double sxy = 0;
    double sxx = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        sxy += x[i] * (y[i] - intercept);
        sxx += x[i] * x[i];
    }
    const double slope = sxy / sxx;
    double residuals = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        const double residual = y[i] - intercept - (slope * x[i]);
        residuals += residual * residual;
    }
    const auto count = static_cast<double>(x.size());
    return {.parameters = {slope, intercept}, .sigmas = {std::sqrt(residuals / (count - 1) / sxx)}, .rms = std::sqrt(residuals / count)};
}

/// Least squares for a*f(x) + c from the 2x2 normal equations: the line (f = x) and the exponential with a fixed rate.
template <typename Basis> LeastSquares linearLeastSquares(std::span<const double> x, std::span<const double> y, const Basis& basis)
{
    double sff = 0;
    double sf = 0;
    double sfy = 0;
    double sy = 0;
    const auto count = static_cast<double>(x.size());
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        const double f = basis(x[i]);
        sff += f * f;
        sf += f;
        sfy += f * y[i];
        sy += y[i];
    }
    const double determinant = (sff * count) - (sf * sf);
    const double a = ((sfy * count) - (sf * sy)) / determinant;
    const double c = ((sff * sy) - (sf * sfy)) / determinant;
    double residuals = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        const double residual = y[i] - (a * basis(x[i])) - c;
        residuals += residual * residual;
    }
    const double variance = residuals / (count - 2);
    return {.parameters = {a, c},
            .sigmas = {std::sqrt(variance * count / determinant), std::sqrt(variance * sff / determinant)},
            .rms = std::sqrt(residuals / count)};
}

void expectRelative(double expected, double actual, double relative, const char* what)
{
    EXPECT_LE(std::abs(actual - expected), relative * std::abs(expected)) << what << ": " << actual << " instead of " << expected;
}

void expectNoEstimate(const FitResult& result)
{
    EXPECT_TRUE(std::ranges::none_of(result.uncertaintyStatus, [](UncertaintyStatus s) { return s == UncertaintyStatus::Estimated; }));
    EXPECT_TRUE(std::ranges::all_of(result.uncertainties, [](double sigma) { return sigma == 0 || std::isnan(sigma); }));
    EXPECT_TRUE(result.uncertaintyBand.empty());
}

/// A fit is either at the least-squares minimum and Fitted, or says that it is not a minimum and estimates nothing.
void expectMinimumOrNoEstimate(const FitResult& result, std::span<const double> minimum)
{
    if (result.status == FitStatus::Fitted)
    {
        expectNear(minimum, result.parameters, 1e-5);
        return;
    }
    EXPECT_TRUE(result.status == FitStatus::NotConverged || result.status == FitStatus::NotImproved) << static_cast<int>(result.status);
    expectNoEstimate(result);
}

/// Magnitudes from the smallest to nearly the largest double, each also negated by the tests.
constexpr std::array START_MAGNITUDES = {0.0,  1e-300, 1e-100, 1e-20, 1e-6, 1e-3,  1.0,   50.0,  1e3,   1e6,  1e9,
                                         1e12, 1e13,   1e16,   1e20,  1e50, 1e100, 1e160, 1e200, 1e250, 1e300};

/// Refitting from a Fitted result leaves it in place: Fitted again, the parameters within `relative` and no
/// deviation lower by more than one part in a million.
void expectRefitStays(const FitFunction& f,
                      const FitResult& result,
                      std::span<const double> x,
                      std::span<const double> y,
                      const FitOptions& how,
                      double relative)
{
    FitOptions again = how;
    again.start = FitStart::FromCurrent;
    const FitResult refit = fitCurve(withValues(f, result.parameters), x, y, again);
    EXPECT_EQ(refit.status, FitStatus::Fitted);
    ASSERT_EQ(refit.parameters.size(), result.parameters.size());
    for (std::size_t i = 0; i < refit.parameters.size(); ++i)
    {
        expectRelative(result.parameters[i], refit.parameters[i], relative, "refitted parameter");
    }
    EXPECT_GE(refit.rmsDeviation, result.rmsDeviation * (1 - 1e-6));
}

TEST(CurveFit, CorrectedLineReachesItsMinimumFromEveryStartingMagnitude)
{
    // MoTrack #406: with B fixed, A starting at 1e200 ended at 1.16e199 and A = 1e20 at 2.5e12 +/- 5.6e11, both
    // Fitted, because a step that is small relative to |A|^2 counted as convergence. The model is a quadratic in A
    // with its minimum at A = 2.0000384, evaluated with + - * / only, so every platform computes the same fit.
    const auto x = grid(0, 1, 21);
    const auto y = issueLine(x, 1.0);
    const LeastSquares expected = slopeLeastSquares(x, y, 1.0);
    ASSERT_NEAR(expected.parameters[0], 2.0, 1e-3);
    const FitFunction line = builtInFit(BuiltInFit::Line);
    FitOptions how = options(FitDialect::Corrected, FitStart::FromCurrent);
    how.fixed = {false, true};
    for (const double magnitude : START_MAGNITUDES)
    {
        for (const double sign : {1.0, -1.0})
        {
            const double start = sign * magnitude;
            SCOPED_TRACE(start);
            const FitResult result = fitCurve(withValues(line, std::vector<double>{start, 1.0}), x, y, how);
            ASSERT_EQ(result.status, FitStatus::Fitted);
            expectRelative(expected.parameters[0], result.parameters[0], 1e-9, "A");
            EXPECT_EQ(result.parameters[1], 1.0);
            expectRelative(expected.rms, result.rmsDeviation, 1e-9, "rms");
            ASSERT_EQ(result.uncertaintyStatus, (std::vector<UncertaintyStatus>{UncertaintyStatus::Estimated, UncertaintyStatus::Fixed}));
            expectRelative(expected.sigmas[0], result.uncertainties[0], 1e-3, "sigma A");
            EXPECT_EQ(result.uncertaintyBand.size(), 2U);
            expectRefitStays(line, result, x, y, how, 1e-9);
        }
    }
}

TEST(CurveFit, CorrectedFitsDataOfEveryMagnitude)
{
    // The same line in other units. The minimizers' derivative step of (|p| + 1) / 1e5 does not register in data of
    // 1e13 (the start came back as Fitted), their step tolerance of 1e-12 exceeds every step in data of 1e-20, and
    // squares of data of 1e170 overflow (#372, #406). The fit is the unit fit times the factor.
    const auto x = grid(0, 1, 21);
    const auto unit = issueLine(x, 1.0);
    const LeastSquares slope = slopeLeastSquares(x, unit, 1.0);
    const LeastSquares both = linearLeastSquares(x, unit, [](double xi) { return xi; });
    const FitFunction line = builtInFit(BuiltInFit::Line);
    FitFunction user;
    user.expression = "m*x+b";
    user.parameters = {parameter("m", 0), parameter("b", 0)};
    user.model = [](double xi, std::span<const double> p)
    {
        return (p[0] * xi) + p[1];
    };
    for (const double factor : {1e-170, 1e-100, 1e-20, 1e-6, 1e3, 1e6, 1e10, 1e13, 1e20, 1e100, 1e170})
    {
        SCOPED_TRACE(factor);
        const auto y = issueLine(x, factor);
        // The squares of the deviations are representable: chi squared, and so the uncertainty, can be computed.
        const bool squares = factor > 1e-140 && factor < 1e140;
        FitOptions how = options(FitDialect::Corrected, FitStart::FromCurrent);
        how.fixed = {false, true};
        const FitResult fixed = fitCurve(withValues(line, std::vector<double>{1.0, factor}), x, y, how);
        ASSERT_EQ(fixed.status, FitStatus::Fitted);
        expectRelative(slope.parameters[0] * factor, fixed.parameters[0], 1e-9, "A");
        expectRelative(slope.rms * factor, fixed.rmsDeviation, 1e-9, "rms");
        if (squares)
        {
            ASSERT_EQ(fixed.uncertaintyStatus, (std::vector<UncertaintyStatus>{UncertaintyStatus::Estimated, UncertaintyStatus::Fixed}));
            expectRelative(slope.sigmas[0] * factor, fixed.uncertainties[0], 1e-3, "sigma A");
        }
        else
        {
            expectNoEstimate(fixed);
        }
        expectRefitStays(line, fixed, x, y, how, 1e-9);

        const FitOptions free = options(FitDialect::Corrected, FitStart::FromCurrent);
        const FitResult fitted = fitCurve(user, x, y, free);
        ASSERT_EQ(fitted.status, FitStatus::Fitted);
        expectRelative(both.parameters[0] * factor, fitted.parameters[0], 1e-9, "m");
        expectRelative(both.parameters[1] * factor, fitted.parameters[1], 1e-9, "b");
        expectRelative(both.rms * factor, fitted.rmsDeviation, 1e-9, "rms");
        if (squares)
        {
            ASSERT_EQ(fitted.uncertaintyStatus,
                      (std::vector<UncertaintyStatus>{UncertaintyStatus::Estimated, UncertaintyStatus::Estimated}));
            expectRelative(both.sigmas[0] * factor, fitted.uncertainties[0], 1e-3, "sigma m");
            expectRelative(both.sigmas[1] * factor, fitted.uncertainties[1], 1e-3, "sigma b");
        }
        else
        {
            expectNoEstimate(fitted);
        }
        expectRefitStays(user, fitted, x, y, free, 1e-9);
    }
}

TEST(CurveFit, CorrectedExponentialIsFittedOnlyAtItsMinimum)
{
    const auto x = grid(0, 0.5, 21);
    const FitFunction exponential = builtInFit(BuiltInFit::Exponential);
    const auto y = wiggle(evaluate(exponential, std::vector<double>{1.5, -0.3, 0.2}, x), 0.01);
    const std::vector<double> minimum = exponentialLeastSquares(x, y, {1.5, -0.3, 0.2});
    const FitOptions how = options(FitDialect::Corrected, FitStart::FromCurrent);
    // MoTrack #406: from A = 1e200 the first port reported Fitted with A unchanged. Three coupled parameters do
    // not all recover from a start 200 orders of magnitude away: with glibc's exp the fit ends where A and C
    // cancel to rounding (2e185 and -2e185) and reports NotConverged. Another exp may take another path, but
    // Fitted is reported at the minimum only.
    const std::vector<double> huge{1e200, -0.3, 0.2};
    FitOptions manual = how;
    manual.autofit = false;
    const double startRms = fitCurve(withValues(exponential, huge), x, y, manual).rmsDeviation;
    const FitResult far = fitCurve(withValues(exponential, huge), x, y, how);
    expectMinimumOrNoEstimate(far, minimum);
    ASSERT_TRUE(std::isfinite(far.rmsDeviation));
    EXPECT_LT(far.rmsDeviation, startRms * 1e-20);
    // Data of 1e170: the first port returned the start (1, -1, 0), from scratch as well, as Fitted. In normalized
    // units this is the ordinary fit, so it converges. The Exponential's uncertainties are calculated from scaled
    // deviations since #426, so they are those of the data at 1: A and C times the factor, B the same.
    constexpr double FACTOR = 1e170;
    std::vector<double> large = y;
    for (double& value : large)
    {
        value *= FACTOR;
    }
    double residuals = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        const double residual = y[i] - exponential.model(x[i], minimum);
        residuals += residual * residual;
    }
    const double rms = std::sqrt(residuals / static_cast<double>(x.size()));
    for (const FitStart start : {FitStart::FromCurrent, FitStart::FromScratch})
    {
        SCOPED_TRACE(static_cast<int>(start));
        const FitResult result = fitCurve(exponential, x, large, options(FitDialect::Corrected, start));
        ASSERT_EQ(result.status, FitStatus::Fitted);
        expectRelative(minimum[0] * FACTOR, result.parameters[0], 1e-5, "A");
        expectRelative(minimum[1], result.parameters[1], 1e-5, "B");
        expectRelative(minimum[2] * FACTOR, result.parameters[2], 1e-5, "C");
        expectRelative(rms * FACTOR, result.rmsDeviation, 1e-6, "rms");
        const FitResult plain = fitCurve(exponential, x, y, options(FitDialect::Corrected, start));
        ASSERT_EQ(plain.status, FitStatus::Fitted);
        ASSERT_EQ(result.uncertainties.size(), plain.uncertainties.size());
        EXPECT_EQ(result.uncertaintyStatus, plain.uncertaintyStatus);
        for (std::size_t i = 0; i < plain.uncertainties.size(); ++i)
        {
            const double unit = i == 1 ? 1 : FACTOR;
            if (plain.uncertaintyStatus.at(i) == UncertaintyStatus::Estimated)
            {
                expectRelative(plain.uncertainties[i] * unit, result.uncertainties[i], 1e-4, "sigma");
            }
        }
        // The band is hidden at this size, not at 1, as on main before #427 (#517). Nothing wrong is shown; the test
        // records it so that a change shows.
        EXPECT_FALSE(plain.uncertaintyBand.empty());
        EXPECT_TRUE(result.uncertaintyBand.empty());
    }
}

TEST(CurveFit, CorrectedFittedResultsAreMinima)
{
    // Three problems with one minimum each (linear in their free parameters), from starts spanning the doubles in
    // both signs and in mixed magnitudes. Every result must be Fitted, agree with independent least squares to
    // 1e-9 and stay within 1e-9 when refitted; a result that is not Fitted would have to say so and estimate nothing.
    const auto x = grid(0, 1, 21);
    const auto y = issueLine(x, 1.0);
    FitFunction user;
    user.expression = "m*x+b";
    user.parameters = {parameter("m", 0), parameter("b", 0)};
    user.model = [](double xi, std::span<const double> p)
    {
        return (p[0] * xi) + p[1];
    };
    const FitOptions free = options(FitDialect::Corrected, FitStart::FromCurrent);
    const LeastSquares line = linearLeastSquares(x, y, [](double xi) { return xi; });
    const std::vector<std::pair<double, double>> pairs = {{0, 0},
                                                          {1e200, 1e-20},
                                                          {-1e20, 1e20},
                                                          {1e-300, -1e300},
                                                          {1e300, 1e300},
                                                          {-1e150, 1e160},
                                                          {1e13, -1e13},
                                                          {1e-20, 1e-20},
                                                          {1e6, -1e-6},
                                                          {-1e250, 3},
                                                          {5, 1e200},
                                                          {-1e-100, -1e100}};
    int fitted = 0;
    const auto check = [&fitted](const FitFunction& f,
                                 const FitResult& result,
                                 std::span<const double> expected,
                                 std::span<const double> xs,
                                 std::span<const double> ys,
                                 const FitOptions& how)
    {
        if (result.status != FitStatus::Fitted)
        {
            ADD_FAILURE() << "status " << static_cast<int>(result.status);
            expectNoEstimate(result);
            return;
        }
        ++fitted;
        for (std::size_t i = 0; i < expected.size(); ++i)
        {
            expectRelative(expected[i], result.parameters[i], 1e-9, "parameter");
        }
        expectRefitStays(f, result, xs, ys, how, 1e-9);
    };
    for (const auto& [m, b] : pairs)
    {
        SCOPED_TRACE(testing::Message() << "m*x+b from " << m << ", " << b);
        const FitResult result = fitCurve(withValues(user, std::vector<double>{m, b}), x, y, free);
        check(user, result, line.parameters, x, y, free);
        if (result.status == FitStatus::Fitted)
        {
            expectRelative(line.sigmas[0], result.uncertainties[0], 1e-3, "sigma m");
            expectRelative(line.sigmas[1], result.uncertainties[1], 1e-3, "sigma b");
        }
    }
    // A*exp(B*x)+C with the rate fixed is linear in A and C.
    const auto xe = grid(0, 0.5, 21);
    const FitFunction exponential = builtInFit(BuiltInFit::Exponential);
    const auto ye = wiggle(evaluate(exponential, std::vector<double>{1.5, -0.3, 0.2}, xe), 0.01);
    const LeastSquares decay = linearLeastSquares(xe, ye, [](double xi) { return std::exp(-0.3 * xi); });
    FitOptions rateFixed = free;
    rateFixed.fixed = {false, true, false};
    for (const auto& [a, c] : pairs)
    {
        SCOPED_TRACE(testing::Message() << "A*exp(-0.3*x)+C from " << a << ", " << c);
        const FitResult result = fitCurve(withValues(exponential, std::vector<double>{a, -0.3, c}), xe, ye, rateFixed);
        check(exponential, result, std::vector<double>{decay.parameters[0], -0.3, decay.parameters[1]}, xe, ye, rateFixed);
        if (result.status == FitStatus::Fitted)
        {
            expectRelative(decay.sigmas[0], result.uncertainties[0], 1e-3, "sigma A");
            expectRelative(decay.sigmas[1], result.uncertainties[2], 1e-3, "sigma C");
        }
    }
    EXPECT_EQ(fitted, static_cast<int>(2 * pairs.size()));
}

TEST(CurveFit, CorrectedPolynomialUncertaintiesAreFiniteForExtremeData)
{
    // The closed-form fit summed squared residuals, which overflow for data of 1e170: both standard errors of the
    // line were infinite and Estimated, with a band (#406). Squares of data of 1e-170 vanish: the rms was 0.
    const auto x = grid(0, 1, 21);
    const auto unit = issueLine(x, 1.0);
    for (const BuiltInFit kind : {BuiltInFit::Line, BuiltInFit::Parabola})
    {
        const FitFunction polynomial = builtInFit(kind);
        const std::size_t count = polynomial.parameters.size();
        const FitResult reference = fitCurve(polynomial, x, unit, options(FitDialect::Corrected));
        ASSERT_EQ(reference.status, FitStatus::Fitted);
        ASSERT_EQ(reference.uncertaintyBand.size(), 2 * count);
        for (const double factor : {1e170, 1e-170})
        {
            SCOPED_TRACE(testing::Message() << polynomial.name << " times " << factor);
            const FitResult result = fitCurve(polynomial, x, issueLine(x, factor), options(FitDialect::Corrected));
            ASSERT_EQ(result.status, FitStatus::Fitted);
            EXPECT_EQ(result.method, FitMethod::ClosedForm);
            for (std::size_t i = 0; i < count; ++i)
            {
                expectRelative(reference.parameters[i] * factor, result.parameters[i], 1e-9, "coefficient");
            }
            expectRelative(reference.rmsDeviation * factor, result.rmsDeviation, 1e-9, "rms");
            if (factor < 1)
            {
                // The squared correlation of such data underflows as well, which discards the uncertainties as it
                // does for constant y.
                continue;
            }
            ASSERT_EQ(result.uncertaintyStatus, std::vector<UncertaintyStatus>(count, UncertaintyStatus::Estimated));
            ASSERT_EQ(result.uncertaintyBand.size(), 2 * count);
            for (std::size_t i = 0; i < count; ++i)
            {
                expectRelative(reference.uncertainties[i] * factor, result.uncertainties[i], 1e-9, "sigma");
                for (std::size_t k = 0; k < count; ++k)
                {
                    for (const std::size_t set : {2 * i, (2 * i) + 1})
                    {
                        EXPECT_NEAR(result.uncertaintyBand[set][k],
                                    reference.uncertaintyBand[set][k] * factor,
                                    1e-9 * factor * std::abs(reference.parameters[k]))
                            << set << " " << k;
                    }
                }
            }
        }
    }
    // A variance that overflows although the residuals' squares do not (residuals of 1e148 over an x range of 2e-9)
    // is computed in units of the largest residual too.
    {
        const auto narrow = grid(0, 1e-10, 21);
        const FitResult reference = fitCurve(builtInFit(BuiltInFit::Line), narrow, unit, options(FitDialect::Corrected));
        const FitResult result = fitCurve(builtInFit(BuiltInFit::Line), narrow, issueLine(x, 1e150), options(FitDialect::Corrected));
        ASSERT_EQ(result.status, FitStatus::Fitted);
        ASSERT_EQ(result.uncertaintyStatus, (std::vector<UncertaintyStatus>{UncertaintyStatus::Estimated, UncertaintyStatus::Estimated}));
        ASSERT_EQ(reference.uncertainties.size(), 2U);
        EXPECT_GT(result.uncertainties[0], 1e154);
        expectRelative(reference.uncertainties[0] * 1e150, result.uncertainties[0], 1e-9, "sigma A");
        expectRelative(reference.uncertainties[1] * 1e150, result.uncertainties[1], 1e-9, "sigma B");
        EXPECT_EQ(result.uncertaintyBand.size(), 4U);
    }
    // A standard error that is itself too large for a double is undetermined, not an infinite estimate, and no band
    // is drawn from sets that overflow. y is symmetric about the middle x, so the slope is zero to rounding; x in steps
    // of 5e-161 puts its standard error at about 1e309.
    const auto narrow = grid(0, 5e-161, 21);
    std::vector<double> y;
    y.reserve(narrow.size());
    for (std::size_t i = 0; i < narrow.size(); ++i)
    {
        y.push_back(1e150 * std::cos(1.7 * (static_cast<double>(i) - 10)));
    }
    const FitResult result = fitCurve(builtInFit(BuiltInFit::Line), narrow, y, options(FitDialect::Corrected));
    ASSERT_EQ(result.status, FitStatus::Fitted);
    EXPECT_TRUE(std::isfinite(result.parameters[0]));
    ASSERT_EQ(result.uncertaintyStatus, (std::vector<UncertaintyStatus>{UncertaintyStatus::Undetermined, UncertaintyStatus::Estimated}));
    EXPECT_EQ(result.uncertainties[0], 0.0);
    EXPECT_TRUE(std::isfinite(result.uncertainties[1]));
    EXPECT_GT(result.uncertainties[1], 0.0);
    for (const auto& set : result.uncertaintyBand)
    {
        EXPECT_TRUE(std::ranges::all_of(set, [](double value) { return std::isfinite(value); }));
    }
}

TEST(CurveFit, CancellationIsPolledWhileCorrectedContinuesToAMinimum)
{
    // From A = 1e200 nearly all the work is the continuation in normalized units, which polls like the minimizers:
    // with 4096 points every evaluation of the deviation asks.
    const auto x = grid(0, 1, 4096);
    const auto y = issueLine(x, 1.0);
    const FitFunction line = withValues(builtInFit(BuiltInFit::Line), std::vector<double>{1e200, 1.0});
    FitOptions how = options(FitDialect::Corrected, FitStart::FromCurrent);
    how.fixed = {false, true};
    int polls = 0;
    how.cancelled = [&polls]
    {
        ++polls;
        return false;
    };
    ASSERT_EQ(fitCurve(line, x, y, how).status, FitStatus::Fitted);
    const int total = polls;
    ASSERT_GT(total, 300);
    for (const int limit : {100, 200, total - 100})
    {
        polls = 0;
        how.cancelled = [&polls, limit]
        {
            return ++polls > limit;
        };
        const FitResult result = fitCurve(line, x, y, how);
        EXPECT_EQ(result.status, FitStatus::Cancelled) << limit;
        EXPECT_EQ(result.parameters, (std::vector<double>{1e200, 1.0})) << limit;
        EXPECT_LE(polls, limit + 1) << limit;
    }
}

TEST(CurveFit, CorrectedExponentialFromTheUsersStartEndsInTheStartsValley)
{
    // fixed/A/wrong/user/x15/unit1/17 of the fit studies (#501): A fixed at -8.0281, from B = -0.11326 and C = 3.4407. The
    // best rms with that A falls from the start's rate to the best minimum, B = -0.120642 with a sum of squares of
    // 8.3503e-4, but rises to 0.0708 at B = -0.06 before a second minimum at B = -0.022984 with 3.7767e-3 (60 digits).
    // The minimizers stepped over the rise; the user's start chooses the first.
    const std::vector<double> x{15,
                                15.244279261828101,
                                15.488558523656202,
                                15.732837785484303,
                                15.977117047312404,
                                16.221396309140506,
                                16.465675570968607,
                                16.709954832796708,
                                16.95423409462481,
                                17.198513356452906,
                                17.442792618281008,
                                17.68707188010911,
                                17.93135114193721,
                                18.17563040376531,
                                18.419909665593412,
                                18.664188927421513,
                                18.908468189249614,
                                19.152747451077715};
    const std::vector<double> y{1.5780278377579844,
                                1.6282346314589682,
                                1.6655258830911235,
                                1.7015583577729168,
                                1.7424426046838297,
                                1.7753114027570667,
                                1.801096781736229,
                                1.8476007891763142,
                                1.8720408054300897,
                                1.9068479860668102,
                                1.9396013546818316,
                                1.954826925263575,
                                1.9801614686086872,
                                2.0100860928774056,
                                2.0419609547222803,
                                2.0538094869322716,
                                2.085248783675287,
                                2.098509103975765};
    FitOptions how = options(FitDialect::Corrected, FitStart::FromCurrent);
    how.fixed = {true, false, false};
    const FitResult result = fitCurve(exponentialWith({-8.028080029131845, -0.1132560290449089, 3.4407435851603023}), x, y, how);
    ASSERT_EQ(result.status, FitStatus::Fitted);
    EXPECT_EQ(result.parameters[0], -8.028080029131845);
    EXPECT_NEAR(result.parameters[1], -0.12064151708350747, 1e-6);
    EXPECT_NEAR(result.parameters[2], 2.9063601804492363, 1e-4);
    const double ss = result.rmsDeviation * result.rmsDeviation * static_cast<double>(x.size());
    EXPECT_NEAR(ss, 8.350347056372473e-4, 1e-9);
    // From a start next to the second minimum, the user chose that one, and it stays (fixed/A/right/user/x15/unit1/17).
    const FitResult second = fitCurve(exponentialWith({-8.028080029131845, -0.025, 7.1}), x, y, how);
    ASSERT_EQ(second.status, FitStatus::Fitted);
    EXPECT_NEAR(second.parameters[1], -0.0229840621343377, 1e-6);
}

} // namespace
