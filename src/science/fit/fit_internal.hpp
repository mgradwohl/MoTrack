#pragma once

#include "science/fit/curve_fit.hpp"

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace motrack::science::fit_detail
{

/// Ports `org.opensourcephysics.numerics.LUPDecomposition`: Doolittle LU with partial pivoting on a
/// copy of a square row-major matrix, decomposed on first use. Like Java's double arithmetic it never
/// fails: a zero pivot yields infinities and NaN in the solution.
class LupDecomposition
{
  public:
    LupDecomposition(std::span<const double> rowMajor, std::size_t size);

    /// `solve(c)`: forward then backward substitution.
    [[nodiscard]] std::vector<double> solve(std::span<const double> constants);

    /// `inverseMatrixComponents()`: nothing when any column of the inverse contains NaN.
    [[nodiscard]] std::optional<std::vector<double>> inverse();

  private:
    void decompose();
    [[nodiscard]] double& at(std::size_t row, std::size_t column);

    std::vector<double> m_Rows;
    std::vector<std::size_t> m_Permutation;
    std::size_t m_Size;
    bool m_Decomposed = false;
};

/// `PolynomialLeastSquareFit.fitData` on coefficients ordered constant term first. Returns false,
/// leaving them unchanged, when there are fewer points than coefficients or the inverse of the normal
/// matrix contains NaN.
[[nodiscard]] bool solvePolynomialNormalEquations(std::span<const double> x, std::span<const double> y, std::vector<double>& coefficients);

/// `Polynomial.evaluate`: Horner's rule on coefficients ordered constant term first.
[[nodiscard]] double evaluatePolynomial(std::span<const double> coefficients, double x) noexcept;

/// `DatasetCurveFitter.getScratchParams`: the built-in fit's initial guess for every parameter from the
/// valid points, or nothing (polynomials, user fits, too few points, or an unusable heuristic). `fallback`
/// supplies values the heuristic does not estimate. `fixed` holds the value of each fixed parameter, or is empty when
/// nothing is fixed. Only Corrected's Exponential guess uses it, so that the other values fit the fixed ones; the caller
/// puts the fixed values back for every fit. That guess also calls `poll` with the number of model
/// evaluations since the last call and stops when it returns true. Its result is then nothing, as for an unusable
/// heuristic, so the caller must ask whether it was cancelled. With nothing fixed, that guess also sets `lowestRms` to
/// the lowest `exponentialRmsAtRate` of all the rates it tried, including those whose A or C cannot be stored, also when
/// that is all of them and there is no guess.
[[nodiscard]] std::optional<std::vector<double>> initialGuess(BuiltInFit kind,
                                                              std::span<const double> x,
                                                              std::span<const double> y,
                                                              std::span<const double> fallback,
                                                              FitDialect dialect,
                                                              std::span<const std::optional<double>> fixed = {},
                                                              const std::function<bool(std::size_t)>& poll = {},
                                                              double* lowestRms = nullptr);

/// The sizes of the fastest rates that are worth trying, for growth and for decay. Growth depends on the last gap
/// between different x, and decay on the first one. Beyond them, nothing is left of the exponential at any point but
/// those at the last or the first x, so the deviation stays the same in doubles. Not finite for constant x, or where a
/// gap is too small.
struct FastestRates
{
    double growth = 0;
    double decay = 0;
};
[[nodiscard]] FastestRates fastestExponentialRates(std::span<const double> x);

/// The probability that Student's t with `freedom` degrees of freedom is at least `t`, for t >= 0 and freedom >= 1.
[[nodiscard]] double studentTail(double t, std::size_t freedom);

/// The sum of squares of `count` differences about their mean, from their sum and the sum of their squares: never below 0,
/// and NaN stays NaN. (`std::max(0.0, NaN)` is 0, so an overflow would look like an exact fit.)
[[nodiscard]] inline double squaresAboutMean(double squares, double sum, double count)
{
    const double result = squares - (sum * sum / count);
    return result < 0 ? 0 : result;
}

/// The values of A and C that are fixed in a fit. The others are at their best for each rate.
struct FixedLevels
{
    std::optional<double> magnitude;
    std::optional<double> offset;
};

/// The rms deviation of A*exp(rate*x)+C with the best A and C for this rate, in units of the range of y. A and C are not
/// rounded and need not be storable, so this says how good a rate is and nothing about the stored curve. NaN where it is
/// not defined, as for a rate of 0 or for constant x or y. It calls `poll` as the guess does, and what it returns after
/// `poll` returned true means nothing.
[[nodiscard]] double exponentialRmsAtRate(std::span<const double> x,
                                          std::span<const double> y,
                                          double rate,
                                          const std::function<bool(std::size_t)>& poll,
                                          const FixedLevels& fixed = {});

/// The lowest `exponentialRmsAtRate` near a rate, where the rms there is `own`. It goes away from the rate in both
/// directions, each time from `own` and as long as the rms does not rise. So a result at a minimum gives `own`, also when
/// there is a better minimum elsewhere, which is why a second minimum can be a result. It says nothing about the
/// straight line. A minimum that is closer than the first step, or behind a small rise, is missed.
/// `poll` works as for `exponentialRmsAtRate`.
[[nodiscard]] double lowestExponentialRmsNear(std::span<const double> x,
                                              std::span<const double> y,
                                              double rate,
                                              double own,
                                              const std::function<bool(std::size_t)>& poll,
                                              const FixedLevels& fixed = {});

/// A rate and its `exponentialRmsAtRate`.
struct RateAndRms
{
    double rate = 0;
    double rms = 0;
};

/// The nearest minimum of the rms from a rate, with the same steps and rises as `lowestExponentialRmsNear`, and never
/// over a rise (#426 item 2). It also searches the last interval before a rise, where a doubled step can pass a narrow
/// valley, as with A fixed and x far from 0, also between the rate and its first step, for a minimum closer than that
/// step. The rate itself where nothing is lower. `poll` works as for `exponentialRmsAtRate`.
[[nodiscard]] RateAndRms nearestExponentialMinimum(std::span<const double> x,
                                                   std::span<const double> y,
                                                   double rate,
                                                   double own,
                                                   const std::function<bool(std::size_t)>& poll,
                                                   const FixedLevels& fixed = {});

/// How much more the stored curve A*exp(B*x)+C deviates than the best one at `rate` with the fixed values kept, as
/// `exponentialRmsAtRate` finds it. All in units of the range of y: `excess` is the difference of the sums of squares,
/// taken from the differences of the two curves at each point, so that no large sums are subtracted (#426 item 2);
/// `least` is the sum of squares of the best curve; `rounding` is the largest rounding of a point of either curve. Not
/// finite where the stored curve is not.
struct ExponentialExcess
{
    double excess = 0;
    double least = 0;
    double rounding = 0;
};
[[nodiscard]] ExponentialExcess exponentialExcess(
    std::span<const double> x, std::span<const double> y, double rate, const FixedLevels& fixed, std::span<const double> stored);

/// A and C of A*exp(rate*x)+C, with the fixed ones kept and the others at their best for this rate, as
/// `exponentialRmsAtRate` finds them. Nothing where one cannot be stored, or where they are not defined.
[[nodiscard]] std::optional<std::pair<double, double>>
exponentialLevelsAtRate(std::span<const double> x, std::span<const double> y, double rate, const FixedLevels& fixed = {});

/// Whether the rms never rises on the way from a rate, where it is `own`, to the fastest rate of the same sign. Then
/// there is no minimum on the way, and the limit of infinitely fast growth or decay is as good or better. The steps are
/// at most 10 % of the rate, so a narrower rise can be missed. `poll` works as for `exponentialRmsAtRate`.
[[nodiscard]] bool exponentialRmsOnlyFallsToTheFastestRate(std::span<const double> x,
                                                           std::span<const double> y,
                                                           double rate,
                                                           double own,
                                                           const std::function<bool(std::size_t)>& poll,
                                                           const FixedLevels& fixed = {});

/// Corrected only: the Sinusoid or DampedSine guess with zero crossings counted with hysteresis (MoTrack #310),
/// or nothing when it finds fewer than two crossings, a value is not finite, or `kind` is not a sine fit.
/// `fitCurve` starts from it instead of Tracker's guess when it has the lower, defined starting deviation.
[[nodiscard]] std::optional<std::vector<double>>
hysteresisSineGuess(BuiltInFit kind, std::span<const double> x, std::span<const double> y, std::span<const double> fallback);

/// Default parameter values of a built-in fit.
[[nodiscard]] std::vector<double> builtInDefaults(BuiltInFit kind);

} // namespace motrack::science::fit_detail
