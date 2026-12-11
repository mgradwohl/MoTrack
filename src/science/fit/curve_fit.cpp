#include "science/fit/curve_fit.hpp"

#include "science/analysis/data_analysis.hpp"
#include "science/fit/fit_internal.hpp"
#include "science/fit/minimizers.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

// A port of DatasetCurveFitter.fit (OSP d56207b, Tracker 6.3.5) and the methods it calls. The Java
// fitter fits a "test function" whose fixed parameters are substituted, minimizes through an objective
// that writes every evaluated parameter vector into that function, and then reads the function's
// parameters: the last vector evaluated, which is not always the minimizer's result. `Curve` carries
// that state. The Corrected dialect keeps each minimizer's best vector instead and treats a vector for
// which the model is undefined at a valid point as undefined rather than as zero deviations.

namespace motrack::science
{
namespace
{

using fit_detail::evaluatePolynomial;

constexpr double NOT_A_NUMBER = std::numeric_limits<double>::quiet_NaN();
/// Dataset.append keeps at most the last Dataset.defaultMaxPoints (16 * 1024) rows times
/// Dataset.maxPointsMultiplier, which Tracker.start sets to 32: 524288 rows, a deliberate capacity limit.
constexpr std::size_t TRACKER_DATASET_CAPACITY = std::size_t{16} * 1024 * 32;
/// getUncertainties widens or narrows its parameter step at most ten times.
constexpr int UNCERTAINTY_TRIES = 10;
/// getUncertainties aims for 0.001 <= chi2(p - delta) + chi2(p + delta) - 2 chi2_min <= 2.
constexpr double SMALLEST_CURVATURE = 0.001;
/// Model evaluations between two calls of the cancellation callback.
constexpr std::size_t CANCEL_POLL_EVALUATIONS = 4096;
/// Corrected restarts LevenbergMarquardt from its best point while it keeps lowering the deviation
/// without reaching its tolerance (each run stops after about three accepted steps), at most this often.
constexpr int LEVENBERG_MARQUARDT_RUNS = 100;
/// Corrected reports a minimum only after minimizing once more in normalized units (see `refineToMinimum`) without
/// finding a materially lower deviation, and repeats that at most this often while it does find one. A linear
/// parameter 300 orders of magnitude from its minimum needs 16 rounds: each gains about 20 orders, the resolution
/// of a central difference with a relative step of 2e-5.
constexpr int VERIFICATION_ROUNDS = 24;
/// A deviation (sum of squares) is materially lower when it is lower by more than this fraction: a parameter
/// then lies within 0.001 sqrt(N - free) standard errors of its least-squares value.
constexpr double MATERIAL_DECREASE = 1e-6;
/// ... or, for a fit that reproduces the data to their resolution, by more than this fraction of the sum of squared
/// y (an rms deviation of 1e-6 of the rms of y). The finite-difference minimizers end exact data at deviations of up
/// to 1e-8 of the data, which a refit lowers by a large fraction of almost nothing.
constexpr double DATA_RESOLUTION = 1e-12;
/// A deviation is unresolved when setting one parameter to zero, or doubling it, multiplies the sum of squares by
/// more than this, that is the deviations by 1e13: they are then within about 500 rounding errors of the model's
/// own terms, which cancel (A*exp(B*x)+C with B = 1e-17 and C = -A), and rounding, not the data, decides which
/// vector is lower. A fit with a signal-to-residual ratio that high is within DATA_RESOLUTION instead.
constexpr double CANCELLATION = 1e26;
/// A sum of squares below this may consist of subnormal squares (deviations below about 1e-146) and is then
/// computed from deviations divided by the largest one, like one that overflows.
constexpr double SMALLEST_NORMAL_SUM = std::numeric_limits<double>::min() / std::numeric_limits<double>::epsilon();
/// A round of `refineToMinimum` moves no parameter by more than this many of its scale units. The minimum of a
/// well-scaled valley lies within about one unit; Newton's crude guess can jump much further along a direction
/// without curvature.
constexpr double LOCAL_REACH = 100.0;
/// Factor between two steps of the search for a parameter's scale.
constexpr double SCALE_STEP = 10.0;
/// The step of the minimizers' central differences relative to |parameter| + 1.
constexpr double DERIVATIVE_STEP = 1e-5;

struct Points
{
    std::vector<double> x;
    std::vector<double> y;

    [[nodiscard]] std::size_t size() const noexcept
    {
        return x.size();
    }
};

/// What the fitter receives in Tracker: Dataset.append moves rows with NaN/infinite x or infinite y
/// to the front without shortening the arrays (it ignores removeBadData's count), so the last rows
/// appear twice; getValidXPoints then drops NaN y.
Points trackerPoints(std::span<const double> x, std::span<const double> y)
{
    const std::size_t offset = x.size() > TRACKER_DATASET_CAPACITY ? x.size() - TRACKER_DATASET_CAPACITY : 0;
    std::vector<double> rowsX(x.begin() + static_cast<std::ptrdiff_t>(offset), x.end());
    std::vector<double> rowsY(y.begin() + static_cast<std::ptrdiff_t>(offset), y.end());
    std::size_t removed = 0;
    for (std::size_t i = 0; i < rowsX.size(); ++i)
    {
        const double xi = rowsX[i];
        const double yi = rowsY[i];
        if (std::isnan(xi) || std::isinf(xi) || std::isinf(yi))
        {
            ++removed;
            continue;
        }
        if (removed > 0)
        {
            rowsX[i - removed] = xi;
            rowsY[i - removed] = yi;
        }
    }
    Points points;
    for (std::size_t i = 0; i < rowsX.size(); ++i)
    {
        if (!std::isnan(rowsY[i]))
        {
            points.x.push_back(rowsX[i]);
            points.y.push_back(rowsY[i]);
        }
    }
    return points;
}

Points finitePoints(std::span<const double> x, std::span<const double> y)
{
    Points points;
    for (std::size_t i = 0; i < x.size(); ++i)
    {
        if (std::isfinite(x[i]) && std::isfinite(y[i]))
        {
            points.x.push_back(x[i]);
            points.y.push_back(y[i]);
        }
    }
    return points;
}

/// A fit function with some parameters fixed, evaluated as the Java object would be: a KnownPolynomial
/// by Horner's rule, a UserFunction through the model with a NaN result reported as 0 plus a flag.
class Curve
{
  public:
    Curve(const FitFunction& function, std::vector<double> values, const std::vector<bool>& fixed, bool knownPolynomial)
        : m_Function(&function), m_Values(std::move(values)), m_KnownPolynomial(knownPolynomial)
    {
        for (std::size_t i = 0; i < m_Values.size(); ++i)
        {
            if (fixed.empty() || !fixed[i])
            {
                m_Free.push_back(i);
            }
        }
    }

    [[nodiscard]] const std::vector<double>& values() const noexcept
    {
        return m_Values;
    }

    [[nodiscard]] const std::vector<std::size_t>& free() const noexcept
    {
        return m_Free;
    }

    [[nodiscard]] std::vector<double> freeValues() const
    {
        std::vector<double> result;
        result.reserve(m_Free.size());
        for (const std::size_t index : m_Free)
        {
            result.push_back(m_Values[index]);
        }
        return result;
    }

    void setFreeValues(std::span<const double> values)
    {
        for (std::size_t k = 0; k < m_Free.size(); ++k)
        {
            m_Values[m_Free[k]] = values[k];
        }
    }

    void setValues(std::vector<double> values)
    {
        m_Values = std::move(values);
    }

    /// f(x); `undefined` becomes true when a UserFunction evaluated to NaN, which OSP's parser
    /// (`SuryonoParser.Func.evaluate`, reached through `UserFunction`) returns as 0. OSP passes an infinity
    /// through as a value, so log(0) or an overflowing exp gives an infinite deviation; Corrected treats it as
    /// undefined, like NaN (MoTrack #311).
    [[nodiscard]] double value(double x, bool& undefined, FitDialect dialect) const
    {
        if (m_KnownPolynomial)
        {
            m_Coefficients.assign(m_Values.rbegin(), m_Values.rend());
            return evaluatePolynomial(m_Coefficients, x);
        }
        const double result = m_Function->model(x, m_Values);
        if (std::isnan(result) || (dialect == FitDialect::Corrected && std::isinf(result)))
        {
            undefined = true;
            return 0.0;
        }
        return result;
    }

    /// getTestFunction(f, name, value): a UserFunction with one more parameter fixed.
    [[nodiscard]] Curve fixing(std::size_t parameter, double value) const
    {
        Curve test = *this;
        test.m_KnownPolynomial = false;
        test.m_Values[parameter] = value;
        std::erase(test.m_Free, parameter);
        return test;
    }

  private:
    const FitFunction* m_Function;
    std::vector<double> m_Values;
    std::vector<std::size_t> m_Free;
    bool m_KnownPolynomial;
    mutable std::vector<double> m_Coefficients;
};

/// The state DatasetCurveFitter keeps across one fit() call.
struct Session
{
    const Points& points;
    FitDialect dialect;
    const std::function<bool()>& cancelled;
    /// fitEvaluatedToNaN after the latest getDevSquared.
    bool nonReal = false;
    bool stopped = false;
    /// Corrected only: every deviation is divided by this before it is squared. 1 except while a fit starts where
    /// the plain sum of squares overflows on finite deviations (#372).
    double residualScale = 1.0;
    std::size_t sincePoll = 0;

    [[nodiscard]] bool corrected() const noexcept
    {
        return dialect == FitDialect::Corrected;
    }

    bool cancel()
    {
        if (!stopped && cancelled && cancelled())
        {
            stopped = true;
        }
        return stopped;
    }

    /// Counts `evaluations` model evaluations and calls the cancellation callback every CANCEL_POLL_EVALUATIONS.
    bool poll(std::size_t evaluations)
    {
        sincePoll += evaluations;
        if (sincePoll < CANCEL_POLL_EVALUATIONS)
        {
            return stopped;
        }
        sincePoll = 0;
        return cancel();
    }
};

/// getDevSquared: the sum of squared deviations, or NaN when a UserFunction evaluated to NaN (Corrected:
/// or to an infinity).
double deviationSquared(const Curve& curve, Session& session)
{
    bool undefined = false;
    double total = 0;
    for (std::size_t i = 0; i < session.points.size(); ++i)
    {
        const double next = curve.value(session.points.x[i], undefined, session.dialect);
        const double deviation = (next - session.points.y[i]) / session.residualScale;
        total += deviation * deviation;
    }
    session.nonReal = undefined;
    return undefined ? NOT_A_NUMBER : total;
}

/// The largest finite |deviation| of the curve on the data, or 0 when a value is undefined or a deviation is not
/// finite: the scale by which Corrected divides deviations when their squares overflow (#372).
double largestDeviation(const Curve& curve, Session& session)
{
    bool undefined = false;
    double largest = 0;
    for (std::size_t i = 0; i < session.points.size(); ++i)
    {
        const double deviation = std::abs(curve.value(session.points.x[i], undefined, session.dialect) - session.points.y[i]);
        if (undefined || !std::isfinite(deviation))
        {
            return 0;
        }
        largest = std::max(largest, deviation);
    }
    return largest;
}

/// sqrt(sum of squared deviations / points) from deviations scaled by the largest one, which stays finite where
/// the plain sum of squares overflows. NaN when the curve is undefined on the data; infinite only when a
/// deviation itself is.
double scaledRmsDeviation(const Curve& curve, Session& session)
{
    const double scale = largestDeviation(curve, session);
    if (scale == 0)
    {
        return std::sqrt(deviationSquared(curve, session) / static_cast<double>(session.points.size()));
    }
    const double previousScale = std::exchange(session.residualScale, scale);
    const double scaled = deviationSquared(curve, session);
    session.residualScale = previousScale;
    return scale * std::sqrt(scaled / static_cast<double>(session.points.size()));
}

/// The rms of a stored curve whose sum of squares is `deviation`. That sum overflows for deviations above about 1e154,
/// and loses its precision when it is not a normal double, so there the deviations are scaled first (#512 review: with A
/// or C fixed, y near 1e160 refused right fits). Otherwise √(deviation / n) as before, which keeps every other result.
double storedRms(double deviation, const Curve& curve, Session& session)
{
    constexpr double SMALLEST = 1e-290;
    const double mean = deviation / static_cast<double>(session.points.size());
    if (std::isfinite(mean) && (mean == 0 || mean >= SMALLEST))
    {
        return std::sqrt(mean);
    }
    return scaledRmsDeviation(curve, session);
}

struct UserFitOutcome
{
    double deviation = 0.0;
    bool skipped = false;
    bool restored = false;
    bool levenbergMarquardt = false;
    /// Corrected: the deviation decreased, but the returned vector is not a verified minimum.
    bool unconverged = false;
};

struct Minimized
{
    double deviation = 0.0;
    /// The minimizer whose vector is kept reached its step tolerance.
    bool converged = false;
    bool levenbergMarquardt = false;
};

/// Corrected step 3 (docs/curve-fitting.md) on `objective`, whose deviation at a vector `measure` returns and is
/// `deviation` at `params`: Levenberg-Marquardt, restarted from its best point while it lowers the deviation without
/// reaching its tolerance.
template <typename Measure>
Minimized levenbergMarquardtRuns(
    const MultiVarObjective& objective, std::span<double> params, double deviation, const Measure& measure, const Session& session)
{
    Minimized result{.deviation = deviation, .converged = false, .levenbergMarquardt = true};
    for (int run = 0; run < LEVENBERG_MARQUARDT_RUNS && !session.stopped; ++run)
    {
        const double before = result.deviation;
        result.converged = levenbergMarquardtMinimize(objective, params, TRACKER_FIT_ITERATIONS, TRACKER_FIT_TOLERANCE).reachedTolerance;
        result.deviation = measure(params);
        if (result.converged || !(result.deviation < before))
        {
            break;
        }
    }
    return result;
}

/// Corrected steps 1 to 3: Newton's best vector, then Levenberg-Marquardt from it unless Newton reached its
/// tolerance with its last iterate kept and a lower deviation than `previousDeviation`.
template <typename Measure>
Minimized minimizeCorrected(
    const MultiVarObjective& objective, std::span<double> params, double previousDeviation, const Measure& measure, const Session& session)
{
    const HessianMinimizeResult hessian = hessianMinimize(objective, params, TRACKER_FIT_ITERATIONS, TRACKER_FIT_TOLERANCE);
    const double deviation = measure(params);
    // Newton converged only if the vector it kept is its last iterate, not the start or the crude guess.
    if (hessian.reachedTolerance && hessian.keptLastIterate && deviation < previousDeviation)
    {
        return {.deviation = deviation, .converged = true, .levenbergMarquardt = false};
    }
    return levenbergMarquardtRuns(objective, params, deviation, measure, session);
}

/// Sum of the squares of y / `scale`: the size of the data in the units of a scaled deviation.
double dataSquares(const Points& points, double scale)
{
    double total = 0;
    for (const double y : points.y)
    {
        total += (y / scale) * (y / scale);
    }
    return total;
}

struct ParameterScale
{
    double scale = 1.0;
    /// The larger deviation of the two vectors that move the parameter by its magnitude (to zero and to twice its
    /// value) or, for a parameter below the minimizers' step, by the smallest step tried; 0 where both are undefined.
    double widest = 0.0;
};

/// The scale of free parameter `index` at `params`: the larger of its magnitude and the distance over which the
/// deviation `start` at least doubles, searched in decades from the minimizers' own step. The minimizers assume
/// that scale to be |p| + 1, which hides a parameter whose effect begins many orders above its value (a slope of 1
/// on data of 1e170) and misjudges one far below 1 (data of 1e-20). A parameter that never doubles the deviation
/// inside the model's domain (one without effect, or a frequency) keeps |p| + 1.
ParameterScale
parameterScale(const MultiVarObjective& objective, std::span<const double> params, std::size_t index, double start, const Session& session)
{
    enum class Response : std::uint8_t
    {
        /// Neither side changes the deviation by its own size.
        None,
        Doubles,
        /// The model is undefined on both sides.
        Outside,
    };
    const double value = params[index];
    const double magnitude = std::abs(value);
    const double derivativeStep = (magnitude + 1.0) * DERIVATIVE_STEP;
    std::vector<double> trial(params.begin(), params.end());
    double widest = 0;
    const auto respond = [&](double step)
    {
        widest = 0;
        bool doubles = false;
        int undefined = 0;
        for (const double sign : {-1.0, 1.0})
        {
            trial[index] = value + (sign * step);
            const double deviation = std::isfinite(trial[index]) ? objective(trial) : NOT_A_NUMBER;
            if (std::isnan(deviation))
            {
                ++undefined;
                continue;
            }
            widest = std::max(widest, deviation);
            doubles = doubles || std::abs(deviation - start) >= start;
        }
        return doubles ? Response::Doubles : undefined == 2 ? Response::Outside : Response::None;
    };
    // Larger steps until the deviation doubles; beyond the model's domain (or once cancelled) there is nothing to find.
    const auto grow = [&](double step, double fallback)
    {
        while (std::isfinite(step))
        {
            const Response response = respond(step);
            if (response == Response::Doubles)
            {
                return step;
            }
            if (response == Response::Outside)
            {
                break;
            }
            step *= SCALE_STEP;
        }
        return fallback;
    };
    if (magnitude >= derivativeStep)
    {
        // Zero and twice the value: a change by the parameter's own magnitude.
        const Response response = respond(magnitude);
        const double atMagnitude = widest;
        const double scale = response == Response::None ? grow(magnitude * SCALE_STEP, magnitude + 1.0) : magnitude;
        return {.scale = scale, .widest = atMagnitude};
    }
    // A parameter at or near zero: its scale lies above or below the minimizers' step.
    double step = derivativeStep;
    if (respond(step) == Response::None)
    {
        return {.scale = grow(step * SCALE_STEP, magnitude + 1.0), .widest = widest};
    }
    while (step / SCALE_STEP > magnitude && step / SCALE_STEP >= std::numeric_limits<double>::min() && !session.stopped &&
           respond(step / SCALE_STEP) != Response::None)
    {
        step /= SCALE_STEP;
    }
    return {.scale = step, .widest = widest};
}

struct Refined
{
    /// `params` is a verified minimum.
    bool minimum = false;
    /// `params` changed, to a vector with a strictly lower deviation.
    bool lowered = false;
    /// The minimization that produced the changed `params` ran Levenberg-Marquardt.
    bool levenbergMarquardt = false;
};

/// Corrected step 4: decides whether `params` is a minimum and continues from it when it is not (#406). `converged`
/// says whether the minimizers reported it as converged; otherwise it is a start they could not improve.
///
/// The minimizers' own tests are not that decision. They accept a step below 1e-12 or below 1e-12 |p|^2, take
/// derivatives with steps of (|p| + 1) / 1e5 and add an absolute damping to the Hessian, all of which assume
/// parameters and deviations of order one: at |A| = 1e20 any step counts as small, at |A| = 1e-13 every step does,
/// and data of 1e13 do not respond to a step of 1e-5 at all, so the start itself "converges".
///
/// Each round therefore repeats the same minimization (steps 1 to 3) in normalized units: every free parameter
/// divided by its scale (`parameterScale`) and every deviation by the largest one, so that the vector and the
/// objective are of order one whatever the units of the data, and within LOCAL_REACH units of where the round
/// begins. `params` is a minimum when
///  - the deviation is within DATA_RESOLUTION of the squared data, where nothing can be materially lower; or
///  - the minimization that produced it reached its step tolerance, a round starting from it lowers the deviation
///    by no more than MATERIAL_DECREASE of its value (or DATA_RESOLUTION of the squared data), and the deviation is
///    resolved: no parameter's term exceeds the deviations by CANCELLATION, beyond which the rounding of the
///    model's own terms decides every comparison.
/// Otherwise the round's result replaces `params` and the next round judges it, at most VERIFICATION_ROUNDS times.
/// A vector that passes at once is returned bit for bit, so fits that were minima before are unchanged.
Refined refineToMinimum(Curve& curve, std::vector<double>& params, const MultiVarObjective& objective, Session& session, bool converged)
{
    const double outerScale = session.residualScale;
    const std::size_t count = params.size();
    Refined result;
    std::vector<double> units(count);
    std::vector<double> natural(count);
    std::vector<double> normalized(count);
    const auto toNatural = [&units, &natural, count](std::span<const double> values)
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            natural[i] = values[i] * units[i];
        }
    };
    // A round is local: a vector more than LOCAL_REACH scale units from where the round began is undefined to the
    // minimizers, which reject it and shorten their step, so a lower vector in a distant valley is not a descent.
    std::vector<double> origin(count);
    const MultiVarObjective normalizedObjective = [&objective, &toNatural, &natural, &origin, count](std::span<const double> values)
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            if (!(std::abs(values[i] - origin[i]) <= LOCAL_REACH))
            {
                return NOT_A_NUMBER;
            }
        }
        toNatural(values);
        return objective(natural);
    };
    const auto measure = [&curve, &session, &toNatural, &natural](std::span<const double> values)
    {
        toNatural(values);
        curve.setFreeValues(natural);
        return deviationSquared(curve, session);
    };
    for (int round = 0; round < VERIFICATION_ROUNDS && !session.stopped; ++round)
    {
        curve.setFreeValues(params);
        const double scale = largestDeviation(curve, session);
        if (!(scale > 0))
        {
            // Every deviation is exactly zero, which nothing can lower; or one is not finite, which nothing can judge.
            session.residualScale = 1.0;
            result.minimum = deviationSquared(curve, session) == 0;
            break;
        }
        session.residualScale = scale;
        const double start = deviationSquared(curve, session);
        const double resolution = DATA_RESOLUTION * dataSquares(session.points, scale);
        if (start <= resolution)
        {
            result.minimum = true;
            break;
        }
        double widest = 0;
        for (std::size_t i = 0; i < count; ++i)
        {
            const ParameterScale unit = parameterScale(objective, params, i, start, session);
            units[i] = unit.scale;
            widest = std::max(widest, unit.widest);
            normalized[i] = params[i] / unit.scale;
            origin[i] = normalized[i];
        }
        const Minimized pass = minimizeCorrected(normalizedObjective, normalized, start, measure, session);
        if (session.stopped)
        {
            break;
        }
        if (!(pass.deviation < start - std::max(MATERIAL_DECREASE * start, resolution)))
        {
            result.minimum = converged && !(widest > CANCELLATION * start);
            // The round found nothing materially lower. Its own vector matters only if it is an equivalent one,
            // slightly lower and reached within tolerance: a verified minimum then keeps the lower of the two, unless
            // it is the vector the fit arrived with, and the next round judges an unverified one.
            const bool equivalent = pass.deviation < start && pass.converged;
            if (!equivalent || (result.minimum && !result.lowered))
            {
                break;
            }
        }
        toNatural(normalized);
        params = natural;
        converged = pass.converged;
        result.lowered = true;
        result.levenbergMarquardt = pass.levenbergMarquardt;
        if (result.minimum)
        {
            break;
        }
    }
    curve.setFreeValues(params);
    session.residualScale = outerScale;
    return result;
}

/// The UserFunction branch of fit(): HessianMinimize, then LevenbergMarquardt from the Hessian result
/// when that is worse than the start, restoring the start when neither improves.
///
/// Tracker compares and keeps the last vector each minimizer evaluated, often one it rejected, and counts
/// an undefined model value as zero deviation. Corrected keeps each minimizer's best vector, makes a vector
/// undefined anywhere on the data undefined, and falls back to LevenbergMarquardt whenever Newton stopped
/// short of its tolerance, kept an earlier vector or did not lower the deviation, restarting it from its best point while it keeps
/// lowering the deviation without reaching its tolerance. It keeps a result that lowered the deviation, or
/// one at the start when LevenbergMarquardt's shrinking steps found nothing lower, and marks it unconverged unless
/// the minimizer it came from reached its tolerance and, for the main fit (`verify`), `refineToMinimum` confirms
/// or reaches a minimum. The refits of the uncertainty estimate start one step from such a minimum and skip that.
UserFitOutcome minimizeUserFunction(Curve& curve, double previousDeviation, Session& session, bool verify)
{
    const std::size_t count = curve.free().size();
    if (count == 0 || count > session.points.size())
    {
        return {.deviation = 0.0, .skipped = true, .restored = false, .levenbergMarquardt = false};
    }
    std::vector<double> params = curve.freeValues();
    const std::vector<double> previous = params;
    // MinimizeUserFunction: writes the parameters into the function, NaN values count as 0.
    const MultiVarObjective objective = [&curve, &session](std::span<const double> values)
    {
        curve.setFreeValues(values);
        const Points& points = session.points;
        // Once cancelled every vector is undefined, which ends both minimizers within a few evaluations.
        if (session.poll(points.size()))
        {
            return NOT_A_NUMBER;
        }
        bool undefined = false;
        double sum = 0.0;
        for (std::size_t i = 0; i < points.size(); ++i)
        {
            const double deviation = (points.y[i] - curve.value(points.x[i], undefined, session.dialect)) / session.residualScale;
            sum += deviation * deviation;
        }
        return session.corrected() && undefined ? NOT_A_NUMBER : sum;
    };
    if (session.corrected())
    {
        // A start whose deviations are finite but whose squares overflow would leave every comparison at infinity, so
        // nothing could improve on it. Deviations are then divided by the largest one while minimizing, which changes
        // neither the minimum nor the order of any two vectors (#372).
        const double startDeviation = previousDeviation;
        if (std::isinf(previousDeviation))
        {
            if (const double scale = largestDeviation(curve, session); scale > 0)
            {
                session.residualScale = scale;
                previousDeviation = deviationSquared(curve, session);
            }
        }
        const auto measure = [&curve, &session](std::span<const double> values)
        {
            curve.setFreeValues(values);
            return deviationSquared(curve, session);
        };
        const Minimized minimized = minimizeCorrected(objective, params, previousDeviation, measure, session);
        const bool lowered = minimized.deviation < previousDeviation;
        bool kept = lowered || (minimized.deviation == previousDeviation && minimized.converged);
        bool unconverged = !minimized.converged;
        bool usedLevenbergMarquardt = minimized.levenbergMarquardt;
        // A vector the minimizers call converged is verified, and a start they could not improve is minimized in
        // normalized units, where a derivative step too small for the data no longer hides the descent. A lower vector
        // that stopped short of its tolerance stays what it is (NotConverged).
        if (verify && (!kept || minimized.converged))
        {
            if (!kept)
            {
                params = previous;
            }
            const Refined refined = refineToMinimum(curve, params, objective, session, kept);
            unconverged = !refined.minimum;
            usedLevenbergMarquardt = refined.lowered ? refined.levenbergMarquardt : usedLevenbergMarquardt;
            // A vector that is neither a minimum nor lower than the start is no result: the start is kept.
            kept = refined.minimum || (kept && lowered) || refined.lowered;
        }
        // The outcome's deviation is the plain sum of squares again, which may still be infinite.
        session.residualScale = 1.0;
        if (kept)
        {
            return {.deviation = deviationSquared(curve, session),
                    .skipped = false,
                    .restored = false,
                    .levenbergMarquardt = usedLevenbergMarquardt,
                    .unconverged = unconverged};
        }
        curve.setFreeValues(previous);
        return {.deviation = startDeviation,
                .skipped = false,
                .restored = true,
                .levenbergMarquardt = usedLevenbergMarquardt,
                .unconverged = false};
    }
    static_cast<void>(hessianMinimize(objective, params, TRACKER_FIT_ITERATIONS, TRACKER_FIT_TOLERANCE));
    double deviation = deviationSquared(curve, session);
    bool success = true;
    bool usedLevenbergMarquardt = false;
    if (deviation > previousDeviation)
    {
        usedLevenbergMarquardt = true;
        curve.setFreeValues(previous);
        success = levenbergMarquardtMinimize(objective, params, TRACKER_FIT_ITERATIONS, TRACKER_FIT_TOLERANCE).converged;
        deviation = deviationSquared(curve, session);
    }
    if (!success || deviation > previousDeviation)
    {
        curve.setFreeValues(previous);
        return {.deviation = previousDeviation, .skipped = false, .restored = true, .levenbergMarquardt = true};
    }
    return {.deviation = deviation, .skipped = false, .restored = false, .levenbergMarquardt = usedLevenbergMarquardt};
}

/// fit(test) for a test function inside getUncertainties.
void fitTestFunction(Curve& test, Session& session)
{
    const double previous = deviationSquared(test, session);
    double deviation = 0;
    if (!std::isnan(previous))
    {
        deviation = minimizeUserFunction(test, previous, session, false).deviation;
    }
    if (deviation == 0)
    {
        static_cast<void>(deviationSquared(test, session));
    }
}

struct Uncertainties
{
    std::vector<double> sigmas;
    std::vector<std::vector<double>> band;
};

/// No sigma (0, undetermined) for each free parameter and NaN for each fixed one, where Tracker would estimate them.
std::optional<Uncertainties> undeterminedUncertainties(const Curve& fitted, const Session& session)
{
    if (fitted.free().empty() || session.points.size() <= fitted.free().size())
    {
        return std::nullopt;
    }
    Uncertainties result{.sigmas = std::vector<double>(fitted.values().size(), NOT_A_NUMBER), .band = {}};
    for (const std::size_t index : fitted.free())
    {
        result.sigmas[index] = 0.0;
    }
    return result;
}

/// The uncertainties of A, B and C of Corrected's exponential without refits: from the second derivatives of half the sum
/// of squares at its best A and C for this rate, with the terms of the deviations. Leaving those out (J^T J) can change
/// sigma by a factor of 1.8 for five points with much noise, but the refits use the real curvature. At a minimum, the
/// gradient is 0, so the second derivatives convert exactly to other parameters.
///
/// With x in units of its range and measured from the end where the exponential is 1, and y in units of its range:
/// y = p * expm1(b*u) / b + c, with p = a*b. For a slow rate, A and C are huge and nearly cancel. But the derivatives by p,
/// b and c are then close to u, p*u^2/2 and 1, so they stay different. Subtracting the means of the first two takes c out.
/// With B fixed, only p and c are left. With C fixed, A and B are, and the level has no mean to subtract. The derivatives
/// by a and b are then e^z and a*u*e^z, which stay different for a slow rate. The value of a fixed parameter is NaN.
/// Nothing if this is no minimum, or if a result is not finite. At most one of B and C may be fixed, and A may not.
struct ExponentialSigmas
{
    std::array<double, 3> sigmas{};
    double variance = 0; ///< Of y, in units of its range squared.
};

std::optional<ExponentialSigmas>
exponentialSigmas(const Points& points, std::span<const double> parameters, bool fixedRate, bool fixedOffset, Session& session)
{
    const auto count = static_cast<double>(points.x.size());
    const auto finite = [](const ExponentialSigmas& found) -> std::optional<ExponentialSigmas>
    {
        if (!std::ranges::all_of(found.sigmas, [](double value) { return std::isnan(value) || (std::isfinite(value) && value > 0); }))
        {
            return std::nullopt;
        }
        return found;
    };
    const auto [lowX, highX] = std::ranges::minmax(points.x);
    const auto [lowY, highY] = std::ranges::minmax(points.y);
    const double rangeX = highX - lowX;
    const double rangeY = highY - lowY;
    const double rate = parameters[1] * rangeX;
    if (!(rangeX > 0) || !std::isfinite(rangeX) || !(rangeY > 0) || !std::isfinite(rangeY) || rate == 0 || !std::isfinite(rate))
    {
        return std::nullopt;
    }
    const double reference = rate > 0 ? highX : lowX;
    // expm1(z) / z, and the first two derivatives of z * (expm1(z) / z) by the rate, over powers of u. For small z their
    // digits cancel, and so the series are used. z is never above 0. The closed form of `third` is off by 0.1 % at a z of
    // 1e-6 and by a factor of 16 at 1e-8. But it is multiplied by the deviations, which must be very small where such a
    // bend can be seen. So no test is known to need the series.
    struct Terms
    {
        double first = 0;  // expm1(z) / z
        double second = 0; // (z * e^z - expm1(z)) / z^2
        double third = 0;  // The derivative of `second`
    };
    const auto termsAt = [](double z)
    {
        Terms terms;
        if (std::abs(z) < 1)
        {
            double power = 1; // z^n / (n + 2)!
            for (int n = 0; n < 20; ++n)
            {
                power = n == 0 ? 0.5 : power * z / (n + 2);
                terms.first += power * (n + 2);
                terms.second += power * (n + 1);
                terms.third += power * (n + 1) * (n + 2) / (n + 3);
            }
            return terms;
        }
        const double exponential = std::exp(z);
        terms.first = std::expm1(z) / z;
        terms.second = ((z * exponential) - std::expm1(z)) / (z * z);
        terms.third = (exponential - (2 * terms.second)) / z;
        return terms;
    };
    const auto forEachPoint = [&](const auto& visit)
    {
        for (std::size_t begin = 0; begin < points.x.size() && !session.stopped; begin += CANCEL_POLL_EVALUATIONS)
        {
            const std::size_t end = std::min(points.x.size(), begin + CANCEL_POLL_EVALUATIONS);
            for (std::size_t i = begin; i < end; ++i)
            {
                const double u = (points.x[i] - reference) / rangeX;
                visit(u, termsAt(rate * u), (points.y[i] - lowY) / rangeY);
            }
            static_cast<void>(session.poll(end - begin));
        }
    };
    if (fixedOffset)
    {
        const double level = (parameters[2] - lowY) / rangeY;
        double squares = 0;
        double products = 0;
        forEachPoint(
            [&](double u, const Terms&, double y)
            {
                const double basis = std::exp(rate * u);
                squares += basis * basis;
                products += basis * (y - level);
            });
        const double a = products / squares;
        double deviation = 0;
        double ab = 0;
        double bb = 0;
        forEachPoint(
            [&](double u, const Terms&, double y)
            {
                const double basis = std::exp(rate * u);
                const double difference = y - level - (a * basis);
                deviation += difference * difference;
                ab += a * u * basis * basis; // Less the sum of difference * u * basis, which is 0 at the best rate.
                bb += (a * a * u * u * basis * basis) - (difference * a * u * u * basis);
            });
        const double determinant = (squares * bb) - (ab * ab);
        if (session.stopped || !(determinant > 0) || !(squares > 0))
        {
            return std::nullopt;
        }
        // A = a * e^(-B * reference).
        const double variance = deviation / (count - 2);
        const double byA = 1 / a;
        const double byB = -reference / rangeX;
        const double relative = ((byA * byA * bb) - (2 * byA * byB * ab) + (byB * byB * squares)) / determinant;
        return finite({.sigmas = {std::abs(parameters[0]) * std::sqrt(variance * relative),
                                  std::sqrt(variance * squares / determinant) / rangeX,
                                  NOT_A_NUMBER},
                       .variance = variance});
    }
    if (!fixedRate && std::abs(rate) >= 1)
    {
        // For fast rates, the derivatives by p and b become proportional, and the determinant below is lost to rounding:
        // sigma(B) was 10,000 times too small. The derivatives by a and b, e^z and a * u * e^z, stay different. For slow
        // rates, it is the other way round. At 1, both forms are right to less than 1e-12. The sum of
        // difference * u * e^z is 0 at the best rate, as below.
        double meanBasis = 0;
        double meanWeighted = 0; // Of u * e^z.
        double meanValue = 0;
        forEachPoint(
            [&](double u, const Terms&, double y)
            {
                const double basis = std::exp(rate * u);
                meanBasis += basis;
                meanWeighted += u * basis;
                meanValue += y;
            });
        meanBasis /= count;
        meanWeighted /= count;
        meanValue /= count;
        double aa = 0;
        double products = 0;
        forEachPoint(
            [&](double u, const Terms&, double y)
            {
                const double basis = std::exp(rate * u) - meanBasis;
                aa += basis * basis;
                products += basis * (y - meanValue);
            });
        const double a = products / aa;
        double deviation = 0;
        double ab = 0;
        double bb = 0;
        forEachPoint(
            [&](double u, const Terms&, double y)
            {
                const double exponential = std::exp(rate * u);
                const double basis = exponential - meanBasis;
                const double weighted = a * ((u * exponential) - meanWeighted);
                const double difference = (y - meanValue) - (a * basis);
                deviation += difference * difference;
                ab += basis * weighted;
                bb += (weighted * weighted) - (difference * a * u * u * exponential);
            });
        const double determinant = (aa * bb) - (ab * ab);
        if (session.stopped || !(determinant > 0) || !(aa > 0))
        {
            return std::nullopt;
        }
        const double variance = deviation / (count - 3);
        const auto sigma = [&](double byA, double byB, double more)
        {
            return std::sqrt(variance * ((((byA * byA * bb) - (2 * byA * byB * ab) + (byB * byB * aa)) / determinant) + more));
        };
        // A = a * e^(-B * reference), and C is the mean of y less a times that of e^z.
        return finite({.sigmas = {std::abs(parameters[0]) * sigma(1 / a, -reference / rangeX, 0),
                                  sigma(0, 1, 0) / rangeX,
                                  rangeY * sigma(-meanBasis, -a * meanWeighted, 1 / count)},
                       .variance = variance});
    }
    double meanSlope = 0;
    double meanBend = 0; // Without its factor p.
    double meanY = 0;
    forEachPoint(
        [&](double u, const Terms& terms, double y)
        {
            meanSlope += u * terms.first;
            meanBend += u * u * terms.second;
            meanY += y;
        });
    meanSlope /= count;
    meanBend /= count;
    meanY /= count;
    double squares = 0;
    double products = 0;
    forEachPoint(
        [&](double u, const Terms& terms, double y)
        {
            const double slope = (u * terms.first) - meanSlope;
            squares += slope * slope;
            products += slope * (y - meanY);
        });
    const double p = products / squares;
    double deviation = 0;
    double pp = 0;
    double pb = 0;
    double bb = 0;
    forEachPoint(
        [&](double u, const Terms& terms, double y)
        {
            const double slope = (u * terms.first) - meanSlope;
            const double bend = p * ((u * u * terms.second) - meanBend);
            const double difference = (y - meanY) - (p * slope);
            deviation += difference * difference;
            pp += slope * slope;
            pb += slope * bend; // Less the sum of difference * u^2 * terms.second, which is 0 at the best rate.
            bb += (bend * bend) - (difference * p * u * u * u * terms.third);
        });
    if (fixedRate)
    {
        if (session.stopped || !(pp > 0))
        {
            return std::nullopt;
        }
        const double variance = deviation / (count - 2);
        const double byP = meanSlope + (1 / rate);
        return finite({.sigmas = {std::abs(parameters[0] / p) * std::sqrt(variance / pp),
                                  NOT_A_NUMBER,
                                  rangeY * std::sqrt(variance * ((byP * byP / pp) + (1 / count)))},
                       .variance = variance});
    }
    const double determinant = (pp * bb) - (pb * pb);
    if (session.stopped || !(determinant > 0) || !(pp > 0))
    {
        return std::nullopt;
    }
    const double variance = deviation / (count - 3);
    const auto sigma = [&](double byP, double byB, double more)
    {
        return std::sqrt(variance * ((((byP * byP * bb) - (2 * byP * byB * pb) + (byB * byB * pp)) / determinant) + more));
    };
    // A = (p / b) * e^(-B * reference), and C = c - p / b.
    return finite({.sigmas = {std::abs(parameters[0]) * sigma(1 / p, -((1 / rate) + (reference / rangeX)), 0),
                              sigma(0, 1, 0) / rangeX,
                              rangeY * sigma(-meanSlope - (1 / rate), (p / (rate * rate)) - (p * meanBend), 1 / count)},
                   .variance = variance});
}

/// About how much lower the sum of squares of an exponential can still get when only the parameters in `free` change, in
/// units of the range of y squared. One Newton step lowers it by g^T H^-1 g, where g and H are the first and second
/// derivatives of half the sum of squares. It is 0 at a minimum, and NaN where the second derivatives show no minimum. A
/// is used as a relative change, so that a tiny or a huge one has about the same scale as the others. No minimizer is
/// used, so this can check one.
double
remainingExponentialSquares(const Points& points, std::span<const double> parameters, std::span<const std::size_t> free, Session& session)
{
    if (free.empty() || free.size() > 2)
    {
        return free.empty() ? 0 : NOT_A_NUMBER;
    }
    const auto [lowX, highX] = std::ranges::minmax(points.x);
    const auto [lowY, highY] = std::ranges::minmax(points.y);
    const double rangeX = highX - lowX;
    const double rangeY = highY - lowY;
    const double reference = parameters[1] > 0 ? highX : lowX;
    const double scale = parameters[0] * std::exp(parameters[1] * reference) / rangeY;
    std::array<double, 3> gradient{};
    std::array<std::array<double, 3>, 3> second{};
    for (std::size_t begin = 0; begin < points.x.size() && !session.stopped; begin += CANCEL_POLL_EVALUATIONS)
    {
        const std::size_t end = std::min(points.x.size(), begin + CANCEL_POLL_EVALUATIONS);
        for (std::size_t i = begin; i < end; ++i)
        {
            const double curve = scale * std::exp(parameters[1] * (points.x[i] - reference));
            const double difference = ((points.y[i] - parameters[2]) / rangeY) - curve;
            const double x = points.x[i] / rangeX;
            const std::array<double, 3> by = {curve, curve * x, 1};
            for (std::size_t j = 0; j < 3; ++j)
            {
                gradient[j] -= difference * by[j];
                for (std::size_t k = 0; k < 3; ++k)
                {
                    second[j][k] += by[j] * by[k];
                }
            }
            // The residual terms of the exact second derivatives. Near a minimum the gradient is about 0, so they change
            // the result very little, and no test catches removing them. They make H exact where the start is far off.
            second[0][1] -= difference * curve * x;
            second[1][0] -= difference * curve * x;
            second[1][1] -= difference * curve * x * x;
        }
        static_cast<void>(session.poll(end - begin));
    }
    const double first = gradient[free[0]];
    const double h = second[free[0]][free[0]];
    if (free.size() == 1)
    {
        return h > 0 ? first * first / h : NOT_A_NUMBER;
    }
    const double other = gradient[free[1]];
    const double mixed = second[free[0]][free[1]];
    const double k = second[free[1]][free[1]];
    const double determinant = (h * k) - (mixed * mixed);
    return h > 0 && determinant > 0 ? ((first * first * k) - (2 * first * other * mixed) + (other * other * h)) / determinant
                                    : NOT_A_NUMBER;
}

/// getUncertainties: sigma_i = delta * sqrt(2 / (chi2(p_i - delta) + chi2(p_i + delta) - 2 chi2_min)), with
/// chi squared calibrated to N - free parameters at the best fit and the other parameters refitted at each
/// shifted value (Bevington, Data Reduction and Error Analysis, eq. 8.13). Tracker accepts any positive
/// curvature; Corrected leaves sigma undetermined unless the ten tries reached 0.001, since a smaller
/// difference is rounding noise along a direction the data do not determine.
std::optional<Uncertainties> curvatureUncertainties(const Curve& fitted, std::span<const double> original, Session& session)
{
    const std::size_t fitCount = fitted.free().size();
    const std::size_t pointCount = session.points.size();
    if (fitCount == 0 || pointCount <= fitCount)
    {
        return std::nullopt;
    }
    const auto freedom = static_cast<double>(pointCount - fitCount);
    const double sigmaYSquared = deviationSquared(fitted, session) / freedom;
    const double minimumChiSquared = freedom;
    const std::size_t count = fitted.values().size();
    Uncertainties result{.sigmas = std::vector<double>(count, 0.0), .band = {}};
    for (std::size_t i = 0; i < count; ++i)
    {
        if (std::ranges::find(fitted.free(), i) == fitted.free().end())
        {
            result.sigmas[i] = NOT_A_NUMBER;
            continue;
        }
        const double value = fitted.values()[i];
        double delta = (std::abs(value) + 1.0) / 1e5;
        double twiceDeltaChiSquared = 0;
        int tries = 0;
        while ((twiceDeltaChiSquared < SMALLEST_CURVATURE || twiceDeltaChiSquared > 2) && tries < UNCERTAINTY_TRIES)
        {
            if (session.cancel())
            {
                return std::nullopt;
            }
            if (twiceDeltaChiSquared < SMALLEST_CURVATURE && twiceDeltaChiSquared != 0)
            {
                delta *= 10;
            }
            else if (twiceDeltaChiSquared > 2)
            {
                delta /= 10;
            }
            double chiSquared = 0;
            for (int j = 0; j < 2; ++j)
            {
                Curve test = fitted.fixing(i, j == 0 ? value - delta : value + delta);
                fitTestFunction(test, session);
                chiSquared += deviationSquared(test, session) / sigmaYSquared;
            }
            twiceDeltaChiSquared = chiSquared - (2 * minimumChiSquared);
            ++tries;
        }
        const bool determined = session.corrected() ? twiceDeltaChiSquared >= SMALLEST_CURVATURE && std::isfinite(twiceDeltaChiSquared)
                                                    : twiceDeltaChiSquared > 0;
        const double sigma = determined ? delta * std::sqrt(2 / twiceDeltaChiSquared) : 0.0;
        // Corrected never reports a standard error that overflowed as an estimate.
        if (determined && (!session.corrected() || std::isfinite(sigma)))
        {
            result.sigmas[i] = sigma;
            if (session.cancel())
            {
                return std::nullopt;
            }
            for (int j = 0; j < 2; ++j)
            {
                const double shifted = j == 0 ? value - sigma : value + sigma;
                Curve test = fitted.fixing(i, shifted);
                fitTestFunction(test, session);
                // Tracker's inner `continue` overwrites the refitted values with the original ones.
                std::vector<double> set =
                    session.dialect == FitDialect::Tracker ? std::vector<double>(original.begin(), original.end()) : test.values();
                set[i] = shifted;
                result.band.push_back(std::move(set));
            }
        }
    }
    return result;
}

/// The uncertainties of Corrected's exponential with nothing fixed, or only B or only C: from `exponentialSigmas`, and not
/// from refits. The minimizers cannot move a tiny A, as in a clip that starts at 20 s, so a refit can stop far from its
/// minimum. Chi squared then rises much too fast, and sigma was too small, by a factor of 157 in one case. With noise,
/// refits also fail for x near 0, and sigma was then up to 3,000 times wrong.
///
/// The band still needs refits, one for each parameter plus and minus its sigma. Chi squared rises by about 1 in each. If
/// one of them could still lower it by more than `REFIT`, there is no band.
std::optional<Uncertainties> exponentialUncertainties(const Curve& fitted, Session& session)
{
    constexpr double REFIT = 0.02;
    const auto isFree = [&fitted](std::size_t parameter)
    {
        return std::ranges::find(fitted.free(), parameter) != fitted.free().end();
    };
    if (session.points.size() <= fitted.free().size())
    {
        return std::nullopt;
    }
    const auto found = exponentialSigmas(session.points, fitted.values(), !isFree(1), !isFree(2), session);
    if (session.stopped)
    {
        return std::nullopt;
    }
    if (!found)
    {
        return undeterminedUncertainties(fitted, session);
    }
    Uncertainties result{.sigmas = std::vector<double>(found->sigmas.begin(), found->sigmas.end()), .band = {}};
    bool right = true;
    for (const std::size_t i : fitted.free())
    {
        for (const double sign : {-1.0, 1.0})
        {
            if (session.cancel())
            {
                return std::nullopt;
            }
            Curve test = fitted.fixing(i, fitted.values()[i] + (sign * result.sigmas[i]));
            fitTestFunction(test, session);
            // Not `>`: what cannot be checked is not known to be right either.
            right = right && remainingExponentialSquares(session.points, test.values(), test.free(), session) <= REFIT * found->variance;
            if (!right)
            {
                break;
            }
            result.band.push_back(test.values());
        }
    }
    if (session.stopped)
    {
        return std::nullopt;
    }
    if (!right)
    {
        result.band.clear();
    }
    return result;
}

struct Regression
{
    double correlation = NOT_A_NUMBER;
    /// doLinearRegression discards the uncertainties when x or y is constant (three or more points).
    bool discardUncertainties = false;
};

/// The squared Pearson correlation of the data from the shared kernel (#268): doLinearRegression's in the Tracker
/// dialect and the corrected one, with its exact test for a constant, in the Corrected dialect (#426). A Corrected fit
/// also discards its uncertainties where only doLinearRegression's test finds x or y constant, such as for values near
/// 1e-170 that vary, because they cannot be trusted for such data yet. Item 1 of #426 is to correct them and then to
/// remove that test.
Regression linearRegression(const Points& points, FitDialect dialect)
{
    const LinearCorrelation tracker = linearCorrelation(points.x, points.y);
    if (dialect == FitDialect::Tracker)
    {
        return {.correlation = tracker.rSquared, .discardUncertainties = tracker.constant};
    }
    const LinearCorrelation corrected = correctedLinearCorrelation(points.x, points.y);
    return {.correlation = corrected.rSquared, .discardUncertainties = corrected.constant || tracker.constant};
}

struct PolynomialFit
{
    FitStatus status = FitStatus::Fitted;
    std::vector<double> parameters;
    std::optional<Uncertainties> uncertainties;
};

/// Corrected polynomial least squares: the normal equations in x' = (x - centre) / halfRange, which keeps
/// them well conditioned for offset or very small x, converted back to powers of x. Standard errors and
/// band come from the covariance s^2 T (V'^T V')^-1 T^T, which the curvature method estimates numerically.
PolynomialFit scaledPolynomialFit(const Points& points, std::span<const double> current)
{
    PolynomialFit fit{.status = FitStatus::Fitted, .parameters = {current.begin(), current.end()}, .uncertainties = std::nullopt};
    const std::size_t count = current.size();
    const std::size_t n = points.size();
    if (n < count)
    {
        fit.status = FitStatus::TooFewPoints;
        return fit;
    }
    std::vector<double> sorted = points.x;
    std::ranges::sort(sorted);
    const auto distinct = static_cast<std::size_t>(std::distance(sorted.begin(), std::ranges::unique(sorted).begin()));
    if (distinct < count)
    {
        fit.status = FitStatus::DegenerateData;
        return fit;
    }
    const double low = sorted.front();
    const double high = sorted.back();
    const double centre = (low / 2) + (high / 2);
    const double scale = (high / 2) - (low / 2);
    std::vector<double> u(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        u[i] = (points.x[i] - centre) / scale;
    }
    std::vector<double> matrix(count * count, 0.0);
    std::vector<double> constants(count, 0.0);
    for (std::size_t i = 0; i < n; ++i)
    {
        double power = 1;
        std::vector<double> powers(count);
        for (std::size_t k = 0; k < count; ++k)
        {
            powers[k] = power;
            power *= u[i];
        }
        for (std::size_t j = 0; j < count; ++j)
        {
            constants[j] += powers[j] * points.y[i];
            for (std::size_t k = 0; k < count; ++k)
            {
                matrix[(j * count) + k] += powers[j] * powers[k];
            }
        }
    }
    fit_detail::LupDecomposition system(matrix, count);
    const std::optional<std::vector<double>> inverse = system.inverse();
    if (!inverse)
    {
        fit.status = FitStatus::DegenerateData;
        return fit;
    }
    const std::vector<double> scaled = system.solve(constants);
    // transform[j][k]: coefficient of x^j in ((x - centre) / scale)^k.
    std::vector<double> transform(count * count, 0.0);
    for (std::size_t k = 0; k < count; ++k)
    {
        std::vector<double> basis(count, 0.0);
        basis[0] = 1;
        for (std::size_t step = 0; step < k; ++step)
        {
            for (std::size_t j = count; j-- > 0;)
            {
                const double shifted = j > 0 ? basis[j - 1] : 0.0;
                basis[j] = (shifted - (centre * basis[j])) / scale;
            }
        }
        for (std::size_t j = 0; j < count; ++j)
        {
            transform[(j * count) + k] = basis[j];
        }
    }
    std::vector<double> coefficients(count, 0.0);
    for (std::size_t j = 0; j < count; ++j)
    {
        for (std::size_t k = 0; k < count; ++k)
        {
            coefficients[j] += transform[(j * count) + k] * scaled[k];
        }
    }
    for (std::size_t j = 0; j < count; ++j)
    {
        fit.parameters[count - 1 - j] = coefficients[j];
    }
    if (!std::ranges::all_of(fit.parameters, [](double value) { return std::isfinite(value); }))
    {
        fit.parameters.assign(current.begin(), current.end());
        fit.status = FitStatus::DegenerateData;
        return fit;
    }
    if (n == count)
    {
        return fit;
    }
    std::vector<double> residuals(n);
    double largest = 0;
    double residualSquares = 0;
    for (std::size_t i = 0; i < n; ++i)
    {
        residuals[i] = points.y[i] - evaluatePolynomial(scaled, u[i]);
        largest = std::max(largest, std::abs(residuals[i]));
        residualSquares += residuals[i] * residuals[i];
    }
    // T (V'^T V')^-1 T^T, indexed by power: the covariance of the power coefficients for unit variance.
    std::vector<double> shape(count * count, 0.0);
    for (std::size_t a = 0; a < count; ++a)
    {
        for (std::size_t b = 0; b < count; ++b)
        {
            double sum = 0;
            for (std::size_t k = 0; k < count; ++k)
            {
                for (std::size_t l = 0; l < count; ++l)
                {
                    sum += transform[(a * count) + k] * (*inverse)[(k * count) + l] * transform[(b * count) + l];
                }
            }
            shape[(a * count) + b] = sum;
        }
    }
    double variance = residualSquares / static_cast<double>(n - count);
    const auto overflows = [&shape, count](double factor)
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            if (std::isfinite(shape[(i * count) + i]) && !std::isfinite(factor * shape[(i * count) + i]))
            {
                return true;
            }
        }
        return false;
    };
    // Squares of finite residuals overflow for data of about 1e154 and lose their digits below about 1e-146, and a
    // finite variance can overflow in a coefficient's. The residuals are then summed in units of the largest one,
    // which every standard error gets back as a factor (#406).
    double unit = 1.0;
    if (largest > 0 && std::isfinite(largest) &&
        (std::isinf(residualSquares) || residualSquares < SMALLEST_NORMAL_SUM || overflows(variance)))
    {
        unit = largest;
        residualSquares = 0;
        for (const double residual : residuals)
        {
            residualSquares += (residual / unit) * (residual / unit);
        }
        variance = residualSquares / static_cast<double>(n - count);
    }
    // covariance of the power coefficients, indexed by power, in units of `unit` squared.
    std::vector<double> covariance(count * count, 0.0);
    for (std::size_t i = 0; i < covariance.size(); ++i)
    {
        covariance[i] = variance * shape[i];
    }
    Uncertainties uncertainties{.sigmas = std::vector<double>(count, 0.0), .band = {}};
    for (std::size_t i = 0; i < count; ++i)
    {
        const std::size_t powerIndex = count - 1 - i;
        const double root = std::sqrt(covariance[(powerIndex * count) + powerIndex]);
        const double sigma = unit * root;
        // A standard error that is not a finite positive number is undetermined, not an estimate.
        if (!(sigma > 0) || !std::isfinite(sigma))
        {
            continue;
        }
        uncertainties.sigmas[i] = sigma;
        // Holding coefficient i at value -/+ sigma, least squares moves the others along its covariance column.
        std::vector<std::vector<double>> sets;
        for (const double sign : {-1.0, 1.0})
        {
            std::vector<double> set = fit.parameters;
            for (std::size_t k = 0; k < count; ++k)
            {
                set[count - 1 - k] += (sign * covariance[(k * count) + powerIndex] / root) * unit;
            }
            set[i] = fit.parameters[i] + (sign * sigma);
            sets.push_back(std::move(set));
        }
        // No band is drawn from a set that overflowed.
        if (std::ranges::all_of(
                sets, [](const std::vector<double>& set) { return std::ranges::all_of(set, [](double v) { return std::isfinite(v); }); }))
        {
            std::ranges::move(sets, std::back_inserter(uncertainties.band));
        }
    }
    fit.uncertainties = std::move(uncertainties);
    return fit;
}

/// KnownPolynomial.setParameterValue ignores NaN; UserFunction stores it.
void assign(std::vector<double>& values, std::size_t index, double value, bool knownPolynomial)
{
    if (knownPolynomial && std::isnan(value))
    {
        return;
    }
    values[index] = value;
}

bool validRequest(const FitFunction& function, std::span<const double> x, std::span<const double> y, const FitOptions& options)
{
    const std::size_t count = function.parameters.size();
    return x.size() == y.size() && static_cast<bool>(function.model) && (options.fixed.empty() || options.fixed.size() == count) &&
           (options.scratchFallback.empty() || options.scratchFallback.size() == count) && function.polynomialDegree >= 0 &&
           (function.polynomialDegree == 0 || count == static_cast<std::size_t>(function.polynomialDegree) + 1);
}

/// Whether the points lie on a straight line that is not level, apart from rounding. A*exp(B*x)+C has no best fit to
/// them: as B approaches 0 with growing A and C it comes ever closer to the line, so any B would only show where the
/// search stopped. Data that were rounded when they were recorded, or that are noisy, do not count.
///
/// The line goes through a point with the smallest x and one with the largest, each with the smallest y there, so the
/// order of the points does not matter. Unlike a least-squares line it needs no sums, whose rounding would grow with
/// the number of points. If no point is further than e from the true line, none is further than 2e from this one. e
/// covers data made with four rounded operations for each column, half a unit in the last place (EPSILON / 2) each, so
/// 2 * EPSILON * (|y| + |slope * x|), and twice that for the line. It is not a bound for every way to make a line.
/// Computing a distance from the differences adds at most about as much again. No test needs the differences: in
/// 200,000 random lines, a distance from slope * x + intercept was within EPSILON * (|y| + |slope * x|) of this one.
/// When anything is not finite, nothing can be said and the rule does not apply: an infinite limit would accept every
/// curve.
bool straightWithinRounding(const Points& points)
{
    constexpr double ROUNDING = 8 * std::numeric_limits<double>::epsilon();
    std::size_t begin = 0;
    std::size_t end = 0;
    for (std::size_t i = 1; i < points.x.size(); ++i)
    {
        if (points.x[i] < points.x[begin] || (points.x[i] == points.x[begin] && points.y[i] < points.y[begin]))
        {
            begin = i;
        }
        if (points.x[i] > points.x[end] || (points.x[i] == points.x[end] && points.y[i] < points.y[end]))
        {
            end = i;
        }
    }
    const double slope = (points.y[end] - points.y[begin]) / (points.x[end] - points.x[begin]);
    if (!std::isfinite(slope) || slope == 0)
    {
        return false;
    }
    double largestX = 0;
    double largestY = 0;
    for (std::size_t i = 0; i < points.x.size(); ++i)
    {
        largestX = std::max(largestX, std::abs(points.x[i]));
        largestY = std::max(largestY, std::abs(points.y[i]));
    }
    const double limit = ROUNDING * (largestY + (std::abs(slope) * largestX));
    if (!std::isfinite(limit))
    {
        return false;
    }
    for (std::size_t i = 0; i < points.x.size(); ++i)
    {
        // Not `>`: a distance that is NaN is not within the limit either.
        if (!(std::abs((points.y[i] - points.y[begin]) - (slope * (points.x[i] - points.x[begin]))) <= limit))
        {
            return false;
        }
    }
    return true;
}

/// Whether x has fewer than three different values and y is not constant. The best curve then goes through the mean of y
/// at each x. With one x, almost any A, B and C give such a curve. With two, an exponential with any rate other than 0
/// does, as long as its values stay finite, or if the means are equal, A is 0 and no rate matters. So the data does not
/// determine B, however much y varies. Constant y is left out because it has an exact answer, which the fit from
/// scratch finds.
bool fewerThanThreeDifferentX(const Points& points)
{
    const auto [low, high] = std::ranges::minmax(points.x);
    const auto [lowY, highY] = std::ranges::minmax(points.y);
    return lowY < highY && std::ranges::all_of(points.x, [low, high](double x) { return x == low || x == high; });
}

/// Whether y is constant and A*exp(B*x)+C with these parameters is y at every point, and not only by the luck of its
/// rounding. With a huge A and C that nearly cancel and a tiny B, exp(B*x) is 1 in doubles and the plain curve is level,
/// although the real one is not. `noDeviation` is whether the plain curve is y at every point.
///
/// (A + C) + A * expm1(B * x) shows that, as in `worseThanLine`: where A and C nearly cancel, A + C is exact. It loses
/// digits where |B * x| is above 0.5 and A is larger than C, as where e^(Bx) is almost 0 at every x, so it is not asked
/// there. exp(B * x) then differs between points unless they are almost equal, so a level plain curve has an A * exp(B
/// * x) below about the rounding of C. If all x are equal, rounding can still be luck, but one x cannot determine a
/// curve anyway. Where this form decides and y is not 0, accepted curves can be up to about the limit of 4 * EPSILON *
/// |y| from y. With 60 digits, the furthest one was 1.1 * EPSILON * |y| away in one set of random starts, and 4.0 in
/// another. This is no proof. No test needs the limit of 0.5: if this wrongly says no, the checks after the fit decide.
/// In 20,000 random starts above it, the results were the same without the limit.
///
/// No test needs the check that y is constant. An exact curve only rises or only falls, so data that it fits, and that
/// vary by as little as the limit, are on a straight line apart from rounding. They are refused before.
bool isExactConstant(const Points& points, std::span<const double> parameters, bool noDeviation)
{
    constexpr double SMALL_EXPONENT = 0.5;
    const double level = points.y.front();
    if (!noDeviation || !std::ranges::all_of(points.y, [level](double y) { return y == level; }))
    {
        return false;
    }
    const auto [low, high] = std::ranges::minmax(points.x);
    if (std::abs(parameters[1]) * std::max(std::abs(low), std::abs(high)) > SMALL_EXPONENT)
    {
        return true;
    }
    const double limit = 4 * std::numeric_limits<double>::epsilon() * std::abs(level);
    const double fromLevel = level - (parameters[0] + parameters[2]);
    // Not `>`: a difference that is NaN is not within the limit either.
    return std::ranges::all_of(points.x,
                               [&](double x) { return std::abs(fromLevel - (parameters[0] * std::expm1(parameters[1] * x))) <= limit; });
}

/// Whether A*exp(B*x)+C with these parameters fits worse than the least-squares line. As B approaches 0 an exponential
/// comes as close to any line as one likes, so the best one is never worse than the line and such parameters are not a
/// minimum. That happens when the best B is so small that doubles cannot hold A and C closely enough. Passing this
/// check does not show that a fit is the best one. Only for fits with nothing fixed. The caller must ask whether the
/// session was stopped, in which case the answer means nothing.
///
/// The parameters are used as stored, because they are the result. The line stays about its means: it is the limit of
/// the exponentials, and not itself a result, and rounding its intercept would hide a worse fit at large offsets in x.
///
/// The limit allows for the rounding of the calculation only, not for that of A and C, which is what this finds.
/// Adding n squares accounts for (n + 8) * EPSILON of the line's rms. With Y and X for the largest |y| and |x| and s for
/// |slope|, the differences are at most 2Y and 2X, and each operation rounds by at most EPSILON / 2 of its result. For
/// the line, y less the first y and less the mean gives 2 * EPSILON * Y, the same for x, times the slope,
/// 2 * EPSILON * s * X, the product EPSILON * s * X and the last difference EPSILON * (Y + s * X). For the exponential,
/// the last difference gives EPSILON * Y. Together that is 4 * EPSILON * (Y + s * X).
///
/// The rounding of the means and the slope is left out. It can only make the line's rms larger, and so the check more
/// lenient, because the least-squares line has the smallest sum of squares. With 500,000 points and x near 1e9 it was
/// 2e-14, where the limit allows 4e-7 for the rounding of the stored x.
bool worseThanLine(const Points& points, std::span<const double> parameters, Session& session)
{
    constexpr double EPSILON = std::numeric_limits<double>::epsilon();
    const auto count = static_cast<double>(points.x.size());
    const auto forEachPoint = [&](const auto& visit)
    {
        for (std::size_t begin = 0; begin < points.x.size() && !session.stopped; begin += CANCEL_POLL_EVALUATIONS)
        {
            const std::size_t end = std::min(points.x.size(), begin + CANCEL_POLL_EVALUATIONS);
            for (std::size_t i = begin; i < end; ++i)
            {
                visit(points.x[i], points.y[i]);
            }
            static_cast<void>(session.poll(end - begin));
        }
    };
    double largestX = 0;
    double largestY = 0;
    double lowX = points.x.front();
    double highX = lowX;
    double lowY = points.y.front();
    double highY = lowY;
    forEachPoint(
        [&](double x, double y)
        {
            largestX = std::max(largestX, std::abs(x));
            largestY = std::max(largestY, std::abs(y));
            lowX = std::min(lowX, x);
            highX = std::max(highX, x);
            lowY = std::min(lowY, y);
            highY = std::max(highY, y);
        });
    // Powers of two that bring the largest |x| and |y| to between 1/2 and 1. Scaling is exact, apart from values that
    // are too small beside the largest one to matter. Each value is scaled, because 1 / scale can overflow.
    const int exponentX = largestX > 0 ? std::ilogb(largestX) + 1 : 0;
    const int exponentY = largestY > 0 ? std::ilogb(largestY) + 1 : 0;
    const double firstX = std::ldexp(points.x.front(), -exponentX);
    const double firstY = std::ldexp(points.y.front(), -exponentY);
    largestX = std::ldexp(largestX, -exponentX);
    double meanX = 0;
    double meanY = 0;
    forEachPoint(
        [&](double x, double y)
        {
            meanX += (std::ldexp(x, -exponentX) - firstX) / count;
            meanY += (std::ldexp(y, -exponentY) - firstY) / count;
        });
    double squares = 0;
    double products = 0;
    forEachPoint(
        [&](double x, double y)
        {
            const double fromMean = (std::ldexp(x, -exponentX) - firstX) - meanX;
            squares += fromMean * fromMean;
            products += fromMean * ((std::ldexp(y, -exponentY) - firstY) - meanY);
        });
    const double slope = products / squares;
    // At a slow rate A and C are huge and nearly cancel, so A * exp(B * x) + C is off by up to about EPSILON * |A| at
    // each point. By luck that can make a curve that is worse than the line look better. (A + C) + A * expm1(B * x)
    // does not lose those digits: where A and C nearly cancel, A + C is exact, and otherwise its rounding is the same
    // at every point. The rest is only as large as the change in y since x = 0.
    // Far from x = 0 that is much more than the change over the data, so it is used for the first point's value only,
    // and the other points add their change from there. The rounding of the first value is then the same at every
    // point, which hardly changes the deviation, because the deviations of a good curve add up to about 0. It is
    // subtracted from y first: adding the change to it would round by the size of y, which the limit below does not
    // allow for.
    //
    // The plain form must pass too, because it is what is drawn. The rounding in the plain form grows with
    // |A| * exp(B * x), and in this one with |A * expm1(B * x)|, which is no larger while B * x is at least -log(2),
    // about -0.69. Below that this form is the worse one, as for a decay far from x = 0, so it is used only up to 0.5.
    constexpr double SMALL_EXPONENT = 0.5;
    const bool slow = std::abs(parameters[1]) * std::ldexp(largestX, exponentX) <= SMALL_EXPONENT;
    const double startX = points.x.front();
    const double startExponent = parameters[1] * startX;
    const double startValue = (parameters[0] + parameters[2]) + (parameters[0] * std::expm1(startExponent));
    const double startMagnitude = parameters[0] * std::exp(startExponent);
    double line = 0;
    double exponential = 0;
    double accurate = 0;
    forEachPoint(
        [&](double x, double y)
        {
            const double scaledY = std::ldexp(y, -exponentY);
            const double fromLine = ((scaledY - firstY) - meanY) - (slope * ((std::ldexp(x, -exponentX) - firstX) - meanX));
            const double curve = (parameters[0] * std::exp(parameters[1] * x)) + parameters[2];
            const double fromExponential = scaledY - std::ldexp(curve, -exponentY);
            line += fromLine * fromLine;
            exponential += fromExponential * fromExponential;
            if (slow)
            {
                const double value = startMagnitude * std::expm1(parameters[1] * (x - startX));
                const double fromAccurate = (scaledY - std::ldexp(startValue, -exponentY)) - std::ldexp(value, -exponentY);
                accurate += fromAccurate * fromAccurate;
            }
        });
    if (session.stopped || !std::isfinite(line))
    {
        return false; // Stopped, or there is no line to compare with.
    }
    const double lineRms = std::sqrt(line / count);
    // The rounding in the differences above. A difference is rounded by its own size, which the ranges limit, and not by
    // the size of x and y. How x and y were rounded before does not matter: both curves are compared with the same
    // values. What is left out is the rounding of the first point's value and of its difference from y, which grow
    // with x far from 0. It changes the rms by about that error times the mean of the deviations, divided by the rms. In
    // one of 12,900 recorded lines, with x from 1,000,000 to 1,000,003 and y to 6 decimals, A and C were above 3e8 and
    // nearly cancelled. The error was 1.6e-10, where the limit allows 7e-15, and the mean was 1.8e-9. So a curve that was
    // 1e-6 of the rms worse than the line looked 2e-6 better and was Fitted. Measuring x from its first value avoids it.
    //
    // The curve must be better than the line by more than that. Data without a bend has no best exponential: the closer
    // B is to 0, the closer the curve is to the line, so A and B would come from rounding alone. Nothing is better
    // than a deviation of 0, so it always passes. No data is known that needs this, so no test does. Constant y gives a
    // limit of 0. Otherwise the limit would have to be below 0, with a line so close that the curve's A is huge. Its
    // rounding then makes y far from straight.
    // The allowance has two parts: one for adding the squares, and one for the rounding of each difference. Without both,
    // simple lines recorded to one decimal are Fitted, and a test fails. Each part alone is enough for the tests' data, so
    // no test shows that both are needed. They are kept because they allow for different rounding.
    const double rangeX = std::ldexp(highX, -exponentX) - std::ldexp(lowX, -exponentX);
    const double rangeY = std::ldexp(highY, -exponentY) - std::ldexp(lowY, -exponentY);
    const double limit = (lineRms * (1 - ((count + 8) * EPSILON))) - (4 * EPSILON * (rangeY + (std::abs(slope) * rangeX)));
    // Not `>`: an exponential whose deviation is NaN is not better than the line either.
    const auto better = [limit](double rms)
    {
        return rms == 0 || rms <= limit;
    };
    return std::isfinite(limit) && !(better(std::sqrt(exponential / count)) && better(std::sqrt(accurate / count)));
}

/// Whether an exponential's rate is not a minimum: another rate leaves a clearly smaller deviation. Such a result stopped
/// where A would have become too large to store, or the minimizers moved away from the minimum. Only exact deviations are
/// compared, with the best A and C for each rate, so it does not matter whether those can be stored. `lowestRms` is the
/// lowest one of the guess. Without it, as from the user's values, the rates near this one are compared: the result has to
/// be a minimum, but there may be a better one elsewhere, and choosing the start is how a user chooses between them.
/// `worseThanLine` is for every start, so a second minimum that fits worse than the line is not Fitted.
bool worseThanAnotherRate(const Points& points, double rate, double lowestRms, const fit_detail::FixedLevels& levels, Session& session)
{
    constexpr double EPSILON = std::numeric_limits<double>::epsilon();
    const auto [lowX, highX] = std::ranges::minmax(points.x);
    const auto [lowY, highY] = std::ranges::minmax(points.y);
    const double rangeX = highX - lowX;
    const double rangeY = highY - lowY;
    if (!(rangeX > 0) || !std::isfinite(rangeX) || !(rangeY > 0) || !std::isfinite(rangeY))
    {
        // Every rate fits constant y equally well, and there is no guess if a range overflows. Fewer than three different
        // x only get here with constant y, so no test needs the guard for x, except that its range could overflow.
        return false;
    }
    const auto poll = [&session](std::size_t evaluations)
    {
        return session.poll(evaluations);
    };
    const double own = fit_detail::exponentialRmsAtRate(points.x, points.y, rate, poll, levels);
    // Also from scratch: the guess searches with steps, and the minimizers can go to a rate that it did not try. No data is
    // known where this changes a result from scratch, so no test needs it there.
    lowestRms = std::min(lowestRms, fit_detail::lowestExponentialRmsNear(points.x, points.y, rate, own, poll, levels));
    if (session.stopped)
    {
        return false;
    }
    // The limit of 1e-6 is strict. With 1e-4, 69 more of 2,160 fits from users' values with and without offsets in y are
    // Fitted, and their B is at most 0.11 correct uncertainties from the best one. So no test requires that such good
    // results are refused. A limit in units of the uncertainty would fit better: B is about sqrt(2 * r * (n - 3))
    // uncertainties away where the rms is a fraction r above the lowest one.
    //
    // The second allowance is for rounding in the rms itself. An rms is a length, so an error in the deviations changes
    // it by no more than that error, however small it is. It does not grow with the number of points: the rounding of
    // the means and the scale does, but it is taken out of both rms. A wider allowance would hide real differences in
    // long data with little noise.
    //
    // In units of the range of y, no operation for a point works with more than about 1, also at fast rates, where
    // the exponential is measured from the end at which it is 1. For almost exact data, if expm1 is off by at most
    // EPSILON, a point is off by about 1.5 * EPSILON from y, 3.5 * EPSILON from the basis and 0.5 * EPSILON from the
    // last difference, and so the rms by at most about 5.5 * EPSILON. Two rms could only differ by more than 8 * EPSILON
    // from rounding if almost all of these errors were at their largest, and had opposite effects on the two. This is
    // an estimate and no proof. Against 60 digits, the largest error of 600 scores of exact curves was 0.29 * EPSILON,
    // with rates of about 0.01 to 630 / (range of x). No test needs exactly 8: with 2 or 64, the tests pass, and 13,450
    // lines of output from studies are the same. The last one is for y: rounding each y and the last addition
    // of the curve's value change a point by up to EPSILON * |y|, so a curve within that agrees with the data as closely
    // as doubles can show.
    const double limit = std::max((lowestRms * (1 + 1e-6)) + (8 * EPSILON), EPSILON * std::max(std::abs(lowY), std::abs(highY)) / rangeY);
    return !(own <= limit);
}

/// Moves a Corrected exponential to the nearest minimum in its free values (#426 item 2): the rate to the one that
/// `nearestExponentialMinimum` finds, never over a rise, and the free A and C to their best values for it. The fixed
/// values stay. Only if the stored values then fit better, so a curve that cannot be stored there is kept as it is.
void moveToNearestMinimum(
    const Points& points, Curve& fitted, bool rateFree, double& deviation, const fit_detail::FixedLevels& levels, Session& session)
{
    const auto poll = [&session](std::size_t n)
    {
        return session.poll(n);
    };
    const double rate = fitted.values()[1];
    double target = rate;
    if (rateFree)
    {
        const double own = fit_detail::exponentialRmsAtRate(points.x, points.y, rate, poll, levels);
        if (!std::isfinite(own))
        {
            return;
        }
        target = fit_detail::nearestExponentialMinimum(points.x, points.y, rate, own, poll, levels).rate;
    }
    if (session.stopped)
    {
        return;
    }
    const auto found = fit_detail::exponentialLevelsAtRate(points.x, points.y, target, levels);
    if (!found)
    {
        return;
    }
    std::vector<double> values = fitted.values();
    values[0] = found->first;
    values[1] = target;
    values[2] = found->second;
    if (!levels.offset)
    {
        // Rounding A moves the whole curve up or down. The best C for the stored A and B takes that back, as far as C can
        // be stored, as in the guess. For slow rates, A can be much larger than the changes of the curve, so their part is
        // taken with expm1, as the check after the fit does, and A is subtracted last.
        constexpr double SMALL_EXPONENT = 0.5; // As in the guess.
        const auto [lowX, highX] = std::ranges::minmax(points.x);
        const double lowY = std::ranges::min(points.y);
        const bool slow = std::abs(values[1]) * std::max(std::abs(lowX), std::abs(highX)) <= SMALL_EXPONENT;
        // Above the smallest y, as in the guess: for a large offset in y, a mean of the plain values would be off by
        // several units in the last place of C.
        double mean = 0;
        for (std::size_t i = 0; i < points.size(); ++i)
        {
            const double change = slow ? values[0] * std::expm1(values[1] * points.x[i]) : values[0] * std::exp(values[1] * points.x[i]);
            mean += ((points.y[i] - lowY) - change) / static_cast<double>(points.size());
        }
        const double refitted = slow ? (mean + lowY) - values[0] : mean + lowY;
        if (std::isfinite(refitted))
        {
            values[2] = refitted;
        }
    }
    if (values == fitted.values())
    {
        return;
    }
    Curve moved = fitted;
    moved.setValues(values);
    // Compared as rms from scaled deviations, which stay finite where the plain sums of squares overflow (#372). Only
    // a decrease by more than the rounding of the rms counts: smaller ones can be no improvement at all in exact
    // arithmetic. A point of either curve is off by a few EPSILON of its terms, and of e^(B * x) also by those of B * x,
    // which matters for x far from 0.
    double largest = 0;
    for (const std::vector<double>* curve : {&fitted.values(), static_cast<const std::vector<double>*>(&values)})
    {
        const auto& v = *curve;
        for (std::size_t i = 0; i < points.size(); ++i)
        {
            const double exponent = v[1] * points.x[i];
            largest = std::max(largest,
                               (std::abs(v[0] * std::exp(exponent)) * (2 + std::abs(exponent))) + std::abs(v[2]) + std::abs(points.y[i]));
        }
    }
    const double rounding = 4 * std::numeric_limits<double>::epsilon() * largest;
    if (scaledRmsDeviation(moved, session) < scaledRmsDeviation(fitted, session) - rounding)
    {
        fitted.setValues(std::move(values));
        deviation = deviationSquared(fitted, session);
    }
}

/// How an exponential compares with the nearest minimum in all its free values (#426 item 2, B2 and S1). Only the
/// returned values count, and not only their rate: the minimizers can stop far away in A or C, which are a linear
/// problem. With the rate free, the nearest minimum follows the best rms down from the returned rate, never over a rise
/// (`lowestExponentialRmsNear`), so a second minimum that the user chose stays a minimum. Where the best A cannot be
/// stored, the stored curve is far from it, so no result is at the minimum.
struct Distance
{
    /// The stored sum of squares is more than 1 % of the variance at the nearest minimum above that minimum's.
    bool uncertaintiesWrong = false;
    /// Also, √((SS − SS_min) / n) is more than 1e-6 of the range of y.
    bool notAtMinimum = false;
};

Distance distanceFromBest(const Points& points,
                          std::span<const double> values,
                          bool rateFree,
                          std::size_t freeCount,
                          const fit_detail::FixedLevels& levels,
                          Session& session)
{
    // 1 % of the variance moves a parameter by about 0.1 of its uncertainty. Almost exact data have almost no variance,
    // where the minimizers stop a little before the minimum. The second limit keeps these results Fitted.
    constexpr double VARIANCE = 0.01;
    constexpr double RANGE = 1e-6;
    const double rate = values[1];
    const auto [lowY, highY] = std::ranges::minmax(points.y);
    const double rangeY = highY - lowY;
    if (!(rangeY > 0) || !std::isfinite(rangeY) || rate == 0)
    {
        return {};
    }
    const auto poll = [&session](std::size_t n)
    {
        return session.poll(n);
    };
    const auto count = static_cast<double>(points.y.size());
    double minimum = rate;
    if (rateFree)
    {
        const double own = fit_detail::exponentialRmsAtRate(points.x, points.y, rate, poll, levels);
        if (std::isfinite(own))
        {
            minimum = fit_detail::nearestExponentialMinimum(points.x, points.y, rate, own, poll, levels).rate;
        }
    }
    if (session.stopped)
    {
        return {};
    }
    const fit_detail::ExponentialExcess measured = fit_detail::exponentialExcess(points.x, points.y, minimum, levels, values);
    const double freedom = std::max(1.0, count - static_cast<double>(freeCount));
    const double best = std::sqrt(measured.least / count);
    const double allowance = count * measured.rounding * ((2 * best) + measured.rounding);
    Distance result;
    // Not `>`: a NaN is not near the minimum. The second comparison is √(excess / n) <= RANGE without the root, so that a
    // NaN does not become 0 in std::max.
    result.uncertaintiesWrong = !(measured.excess <= (VARIANCE * measured.least / freedom) + allowance);
    result.notAtMinimum = result.uncertaintiesWrong && !(measured.excess <= count * RANGE * RANGE);
    return result;
}

/// What an exponential comes closer to the faster it grows or decays: only the points at the last or the first x leave
/// the level. Its rms is in units of the range of y.
struct FastLimit
{
    double rms = std::numeric_limits<double>::infinity();
    bool exact = false; // It fits every point, apart from rounding.
};

/// The better one of the two limits, for growth and for decay, with the fixed values and the best free ones. Where A is
/// free, the points at the end can have any level of their own. A fixed A is the value of the exponential at x = 0, so
/// the curve only stays finite if no point is beyond x = 0. Then the points at x = 0 are at A + C and the others at C,
/// and if there are none at x = 0, all are at C. Infinite for constant y, which every rate fits if A is free, where a
/// range overflows, and where the rate is fixed or has no effect.
FastLimit fastLimit(const Points& points, std::span<const double> values, const std::vector<bool>& fixed, Session& session)
{
    constexpr double EPSILON = std::numeric_limits<double>::epsilon();
    const auto [lowX, highX] = std::ranges::minmax(points.x);
    const auto [lowY, highY] = std::ranges::minmax(points.y);
    const double rangeX = highX - lowX;
    const double rangeY = highY - lowY;
    FastLimit best;
    if (fixed[1] || (fixed[0] && values[0] == 0) || !(rangeX > 0) || !std::isfinite(rangeX) || !(rangeY > 0) || !std::isfinite(rangeY))
    {
        return best;
    }
    const auto count = static_cast<double>(points.x.size());
    const double rounding = 4 * EPSILON * std::max(std::abs(lowY), std::abs(highY)) / rangeY;
    for (const bool growth : {true, false})
    {
        if (fixed[0] && (growth ? highX > 0 : lowX < 0))
        {
            continue;
        }
        const double end = fixed[0] ? 0.0 : (growth ? highX : lowX);
        // A group of points with one level: a fixed one, or their mean. Its points are measured from its first one, and
        // the sum of squares leaves out the rounding of the mean, as in the scores of the rates.
        struct Group
        {
            std::optional<double> level;
            double first = 0;
            double count = 0;
            double sum = 0;
            double low = 0;
            double high = 0;
            double mean = 0;
            double error = 0;
            double squares = 0;
        };
        Group atEnd;
        Group others;
        // With a fixed A, the points at the end are A higher and then belong to the others.
        const double shift = fixed[0] ? values[0] / rangeY : 0;
        if (fixed[2])
        {
            others.level = (values[2] - lowY) / rangeY;
        }
        const auto forEachPoint = [&](const auto& visit)
        {
            for (std::size_t begin = 0; begin < points.x.size() && !session.stopped; begin += CANCEL_POLL_EVALUATIONS)
            {
                const std::size_t stop = std::min(points.x.size(), begin + CANCEL_POLL_EVALUATIONS);
                for (std::size_t i = begin; i < stop; ++i)
                {
                    const bool last = points.x[i] == end;
                    visit(last && !fixed[0] ? atEnd : others, ((points.y[i] - lowY) / rangeY) - (last ? shift : 0.0));
                }
                static_cast<void>(session.poll(stop - begin));
            }
        };
        forEachPoint(
            [](Group& group, double y)
            {
                if (group.count == 0)
                {
                    group.first = y;
                }
                const double value = y - group.level.value_or(group.first);
                group.low = group.count == 0 ? value : std::min(group.low, value);
                group.high = group.count == 0 ? value : std::max(group.high, value);
                group.sum += value;
                ++group.count;
            });
        for (Group* group : {&atEnd, &others})
        {
            group->mean = group->level || group->count == 0 ? 0 : group->sum / group->count;
        }
        forEachPoint(
            [](Group& group, double y)
            {
                const double difference = y - group.level.value_or(group.first) - group.mean;
                group.error += difference;
                group.squares += difference * difference;
            });
        double squares = 0;
        bool exact = true;
        for (const Group& group : {atEnd, others})
        {
            if (group.count == 0)
            {
                continue;
            }
            squares += group.level ? group.squares : fit_detail::squaresAboutMean(group.squares, group.error, group.count);
            exact = exact && (group.level ? std::max(std::abs(group.low), std::abs(group.high)) : group.high - group.low) <= rounding;
        }
        if (const double rms = std::sqrt(squares / count); rms < best.rms)
        {
            best.rms = rms;
        }
        best.exact = best.exact || exact;
    }
    return best;
}

/// Whether an exponential is not better than the limit of infinitely fast growth or decay. Then there is no best rate:
/// the faster, the better, or as good. Where a search happens to end means nothing. `deviation` is the sum of squares of
/// the stored curve and is only used when something is fixed. Otherwise the rms is the exact one at its rate. A finite
/// limit means that there are points and that y has a range.
bool worseThanFastLimit(
    const Points& points, const Curve& fitted, double deviation, bool anyFixed, const FastLimit& limit, Session& session)
{
    constexpr double EPSILON = std::numeric_limits<double>::epsilon();
    if (!std::isfinite(limit.rms))
    {
        return false;
    }
    const auto [lowY, highY] = std::ranges::minmax(points.y);
    const double rms = anyFixed ? storedRms(deviation, fitted, session) / (highY - lowY)
                                : fit_detail::exponentialRmsAtRate(
                                      points.x, points.y, fitted.values()[1], [&session](std::size_t n) { return session.poll(n); });
    // The allowances of `worseThanAnotherRate` for rounding.
    const double rounding = EPSILON * std::max(8.0, std::max(std::abs(lowY), std::abs(highY)) / (highY - lowY));
    return !session.stopped && !(rms < limit.rms - rounding);
}

/// The same question for a start from the user's values with nothing fixed. Choosing the start is how a user chooses
/// between minima, so a minimum stays, also one that fits worse than the limit, as beside a single bad point at one end.
/// But a result has no minimum if the rms never rises on the way to the fastest rate. That includes a flat part, where
/// rates that are far apart can differ by less than `worseThanAnotherRate` allows.
bool leadsToFastLimit(const Points& points, double rate, const FastLimit& limit, Session& session)
{
    if (!std::isfinite(limit.rms))
    {
        return false;
    }
    const auto poll = [&session](std::size_t evaluations)
    {
        return session.poll(evaluations);
    };
    const double own = fit_detail::exponentialRmsAtRate(points.x, points.y, rate, poll);
    return !session.stopped && fit_detail::exponentialRmsOnlyFallsToTheFastestRate(points.x, points.y, rate, own, poll) && !session.stopped;
}

/// Whether an exponential fits as closely as doubles can show. Then its rms only measures rounding and not noise, so it
/// gives no uncertainties. Two things add up in it. Each y is rounded where it is stored, and data that were calculated
/// have the rounding of at least one more operation: together about EPSILON * |y|. And the rms is calculated, for which
/// `worseThanAnotherRate` derives an allowance of 8 * EPSILON of the range of y. A bound is enough for both, because the
/// rms of real noise is usually much larger. Only for a fit that is Fitted, so there are points.
///
/// The rounding of a huge A and C is left out on purpose. For almost straight data it can be larger than real noise,
/// which would then be ignored. With nothing fixed, the rms is the exact one at the rate, which does not have it. With
/// something fixed, it is that of the stored curve, `deviation` being its sum of squares.
bool fitsWithinRounding(const Points& points, const Curve& fitted, double deviation, bool anyFixed, Session& session)
{
    const auto [lowY, highY] = std::ranges::minmax(points.y);
    const double rangeY = highY - lowY;
    const double rms = anyFixed ? storedRms(deviation, fitted, session) / rangeY
                                : fit_detail::exponentialRmsAtRate(
                                      points.x, points.y, fitted.values()[1], [&session](std::size_t n) { return session.poll(n); });
    return rms <= std::numeric_limits<double>::epsilon() * (8 + (std::max(std::abs(lowY), std::abs(highY)) / rangeY));
}

/// Whether the data determine the rate of an exponential that is Fitted: whether infinitely fast growth or decay fits
/// clearly worse. Otherwise the data give no upper limit for the size of B, and an uncertainty would suggest one.
///
/// If the true curve is the limit, B is at the end of its range. About half of the data sets then have no better finite
/// rate. In the others, the improvement over the limit, as F below, is about F(1, n - p), for p free parameters. So the
/// chance of F or more is the one-sided tail of Student's t at sqrt(F). `TAIL` is that of 2 sigma. It was chosen before
/// it was tested.
bool rateIsDetermined(double rms, const FastLimit& limit, std::size_t freedom)
{
    constexpr double TAIL = 0.02275;
    if (!std::isfinite(limit.rms) || rms == 0)
    {
        return true;
    }
    const double ratio = limit.rms / rms;
    const double improvement = (ratio - 1) * (ratio + 1) * static_cast<double>(freedom);
    return improvement > 0 && fit_detail::studentTail(std::sqrt(improvement), freedom) <= TAIL;
}

} // namespace

FitResult fitCurve(const FitFunction& function, std::span<const double> x, std::span<const double> y, const FitOptions& options)
{
    FitResult result;
    const std::size_t count = function.parameters.size();
    std::vector<double> values;
    values.reserve(count);
    for (const auto& parameter : function.parameters)
    {
        values.push_back(parameter.value);
    }
    result.parameters = values;
    if (!validRequest(function, x, y, options))
    {
        return result;
    }
    const FitDialect dialect = options.dialect;
    const bool polynomial = function.polynomialDegree > 0;
    std::vector<bool> fixed = options.fixed.empty() ? std::vector<bool>(count, false) : options.fixed;
    const Points points = dialect == FitDialect::Tracker ? trackerPoints(x, y) : finitePoints(x, y);
    Session session{.points = points, .dialect = dialect, .cancelled = options.cancelled};
    const auto cancelledResult = [&result]
    {
        result.status = FitStatus::Cancelled;
        return result;
    };
    result.points = points.size();
    if (session.cancel())
    {
        return cancelledResult();
    }

    double lowestRms = std::numeric_limits<double>::infinity(); // Of every rate that the Exponential guess tried.
    if (options.start == FitStart::FromScratch && function.builtIn)
    {
        const std::vector<double> fallback =
            options.scratchFallback.empty() ? fit_detail::builtInDefaults(*function.builtIn) : options.scratchFallback;
        if (fallback.size() == count)
        {
            const auto startFrom = [&](const std::vector<double>& guess)
            {
                std::vector<double> start = values;
                for (std::size_t i = 0; i < count; ++i)
                {
                    if (!fixed[i])
                    {
                        assign(start, i, guess[i], polynomial);
                    }
                }
                return start;
            };
            std::vector<std::optional<double>> fixedValues(count);
            for (std::size_t i = 0; i < count; ++i)
            {
                if (fixed[i])
                {
                    fixedValues[i] = values[i];
                }
            }
            const bool constant = std::ranges::all_of(points.y, [&points](double y) { return y == points.y.front(); });
            if (dialect == FitDialect::Corrected && function.builtIn == BuiltInFit::Exponential && constant && points.size() >= count &&
                std::ranges::none_of(fixed, [](bool flag) { return flag; }))
            {
                // A = 0 and C = y fit exactly whatever B is, so B keeps its value. Where e^(Bx) overflows, 0 * infinity is
                // NaN, so B is then 0.
                if (!std::ranges::all_of(points.x, [rate = values[1]](double value) { return std::isfinite(std::exp(rate * value)); }))
                {
                    values[1] = 0;
                }
                values[0] = 0;
                values[2] = points.y.front();
            }
            else if (const auto guess = fit_detail::initialGuess(
                         *function.builtIn,
                         points.x,
                         points.y,
                         fallback,
                         dialect,
                         fixedValues,
                         [&session](std::size_t evaluations) { return session.poll(evaluations); },
                         &lowestRms))
            {
                values = startFrom(*guess);
            }
            if (session.stopped)
            {
                return cancelledResult();
            }
            // Corrected also tries crossings counted with hysteresis (#310). Tracker's count is right for clean,
            // sparse or strongly damped data, where swings stay inside the hysteresis band, and wrong on dense
            // noisy data, so the start with the lower deviation wins; an undefined start never does.
            if (dialect == FitDialect::Corrected)
            {
                if (const auto alternative = fit_detail::hysteresisSineGuess(*function.builtIn, points.x, points.y, fallback))
                {
                    std::vector<double> start = startFrom(*alternative);
                    const double current = deviationSquared(Curve(function, values, {}, polynomial), session);
                    const double proposed = deviationSquared(Curve(function, start, {}, polynomial), session);
                    if (std::isfinite(proposed) && !(current <= proposed))
                    {
                        values = std::move(start);
                    }
                }
            }
        }
    }

    const bool allFixed = std::ranges::all_of(fixed, [](bool flag) { return flag; });
    const bool anyFixed = std::ranges::any_of(fixed, [](bool flag) { return flag; });
    double deviation = 0;
    std::optional<Uncertainties> uncertainties;
    if (allFixed)
    {
        result.status = FitStatus::NothingToFit;
    }
    else
    {
        const bool knownPolynomial = polynomial && !anyFixed;
        Curve fitted(function, values, fixed, knownPolynomial);
        const std::vector<double> original = values;
        // Measured on the function itself: a polynomial with a fixed coefficient is evaluated by Horner's
        // rule here and through its expression while minimizing.
        const double previousDeviation = deviationSquared(Curve(function, values, {}, polynomial), session);
        Distance distance;
        FastLimit limit;
        if (options.autofit && dialect == FitDialect::Corrected && function.builtIn == BuiltInFit::Exponential && points.size() >= count)
        {
            limit = fastLimit(points, values, fixed, session);
            if (session.stopped)
            {
                return cancelledResult();
            }
        }
        if (!options.autofit)
        {
            result.status = FitStatus::Manual;
        }
        else if (limit.exact || (dialect == FitDialect::Corrected && function.builtIn == BuiltInFit::Exponential && !anyFixed &&
                                 points.size() >= count && (fewerThanThreeDifferentX(points) || straightWithinRounding(points))))
        {
            // A jump at one end, for which no rate is the best one, too few different x, or a line. As for a degenerate
            // polynomial, the given values stay, without uncertainties.
            result.status = FitStatus::DegenerateData;
            fitted.setValues(result.parameters);
        }
        else if (std::isnan(previousDeviation))
        {
            result.status = FitStatus::UndefinedAtStart;
        }
        else if (knownPolynomial && dialect == FitDialect::Corrected)
        {
            PolynomialFit fit = scaledPolynomialFit(points, values);
            result.status = fit.status;
            result.method = fit.status == FitStatus::Fitted ? FitMethod::ClosedForm : FitMethod::None;
            fitted.setValues(std::move(fit.parameters));
            uncertainties = std::move(fit.uncertainties);
        }
        else
        {
            if (knownPolynomial)
            {
                std::vector<double> coefficients(values.rbegin(), values.rend());
                const bool solved = fit_detail::solvePolynomialNormalEquations(points.x, points.y, coefficients);
                fitted.setValues(std::vector<double>(coefficients.rbegin(), coefficients.rend()));
                const bool finite = std::ranges::all_of(coefficients, [](double value) { return std::isfinite(value); });
                result.status = points.size() < count ? FitStatus::TooFewPoints
                                : solved && finite    ? FitStatus::Fitted
                                                      : FitStatus::DegenerateData;
                result.method = points.size() < count ? FitMethod::None : FitMethod::ClosedForm;
            }
            else
            {
                if (session.cancel())
                {
                    return cancelledResult();
                }
                const UserFitOutcome outcome = minimizeUserFunction(fitted, previousDeviation, session, true);
                if (session.stopped)
                {
                    return cancelledResult();
                }
                deviation = outcome.deviation;
                result.status = outcome.skipped       ? FitStatus::TooFewPoints
                                : outcome.restored    ? FitStatus::NotImproved
                                : outcome.unconverged ? FitStatus::NotConverged
                                                      : FitStatus::Fitted;
                // Whether y is constant and the start, also the user's, fits it exactly. Each deviation is compared and
                // not their squares, which are 0 for very small y too. The largest one is 0 also when a deviation is
                // not finite, so the squares must be 0 as well. Only for constant y: for other data, a curve can also
                // have no deviation by the luck of its rounding, and the checks below must see it. With something
                // fixed, those checks do not run, so this is not needed there.
                const bool exactConstant =
                    !outcome.skipped && dialect == FitDialect::Corrected && function.builtIn == BuiltInFit::Exponential && !anyFixed &&
                    isExactConstant(points,
                                    original,
                                    previousDeviation == 0 &&
                                        largestDeviation(Curve(function, original, fixed, knownPolynomial), session) == 0);
                const fit_detail::FixedLevels levels{.magnitude = fixed[0] ? std::optional(original[0]) : std::nullopt,
                                                     .offset = fixed.size() > 2 && fixed[2] ? std::optional(original[2]) : std::nullopt};
                if ((result.status == FitStatus::Fitted || result.status == FitStatus::NotConverged) && dialect == FitDialect::Corrected &&
                    function.builtIn == BuiltInFit::Exponential)
                {
                    moveToNearestMinimum(points, fitted, !fixed[1], deviation, levels, session);
                    if (options.start == FitStart::FromCurrent && !fixed[1] && !session.stopped)
                    {
                        // The user's start chooses between minima: the minimum that the best rms reaches from the
                        // start's rate without a rise replaces the minimizers' result where it is clearly lower. They can
                        // step over a rise into another valley, as with A fixed and a start next to the best minimum that
                        // ended at a worse one (#501). A better minimum that they found stays. The search from the start
                        // ends after a limited number of steps or at the fastest rate, so its end is taken only where it
                        // is a minimum; otherwise a real minimum of the minimizers would be replaced by a point that the
                        // checks below refuse. "Clearly" allows for the rounding of y, as `worseThanAnotherRate` does.
                        Curve fromStart = fitted;
                        fromStart.setValues(original);
                        double startDeviation = previousDeviation;
                        moveToNearestMinimum(points, fromStart, true, startDeviation, levels, session);
                        constexpr double CLEARLY_LOWER = 1e-9;
                        const auto [lowY, highY] = std::ranges::minmax(points.y);
                        const double rounding = 8 * std::numeric_limits<double>::epsilon() * std::max(std::abs(lowY), std::abs(highY));
                        if (!session.stopped && fromStart.values() != original &&
                            scaledRmsDeviation(fromStart, session) <
                                (scaledRmsDeviation(fitted, session) * (1 - CLEARLY_LOWER)) - rounding &&
                            !distanceFromBest(points, fromStart.values(), true, fromStart.free().size(), levels, session).notAtMinimum &&
                            !session.stopped)
                        {
                            fitted.setValues(fromStart.values());
                            deviation = startDeviation;
                        }
                    }
                    distance = distanceFromBest(points, fitted.values(), !fixed[1], fitted.free().size(), levels, session);
                    // The minimizers can stop before their tolerance in a narrow valley, as with A fixed and x far from 0
                    // (set271, #426 item 2). Where the move then reaches the nearest minimum, the result is at a minimum
                    // like any other, and the checks below decide.
                    if (result.status == FitStatus::NotConverged && !distance.uncertaintiesWrong && !session.stopped)
                    {
                        result.status = FitStatus::Fitted;
                    }
                }
                else if (result.status == FitStatus::NotImproved && dialect == FitDialect::Corrected &&
                         function.builtIn == BuiltInFit::Exponential && !session.stopped)
                {
                    // The minimizers cannot improve on a start that is already at the minimum, such as a refit of a
                    // Fitted result or a guess that is exact: that start is a fit like any other (maintainer decision,
                    // 2026-12-11). It is checked as the minimizers' results are, and only where it is at the nearest
                    // minimum (within the variance limit, which also implies the range limit) does it count as Fitted;
                    // the checks below then still decide, as for any Fitted result. Otherwise the start stays exactly
                    // as it was.
                    moveToNearestMinimum(points, fitted, !fixed[1], deviation, levels, session);
                    distance = distanceFromBest(points, fitted.values(), !fixed[1], fitted.free().size(), levels, session);
                    if (!session.stopped && !distance.uncertaintiesWrong)
                    {
                        result.status = FitStatus::Fitted;
                    }
                    else
                    {
                        fitted.setValues(original);
                        deviation = previousDeviation;
                        distance = {};
                    }
                }
                if (exactConstant)
                {
                    // Nothing is better than no deviation, so the checks below are not needed. The minimizers accept other
                    // values that have none either (keepBetter compares with <=). Their A can be too small to change the
                    // plain curve, but not the other form that is compared with the line. For huge y, the minimizers
                    // report that they did not improve on the start.
                    result.status = FitStatus::Fitted;
                    fitted.setValues(original);
                    deviation = 0;
                }
                else if (result.status == FitStatus::Fitted && dialect == FitDialect::Corrected &&
                         function.builtIn == BuiltInFit::Exponential &&
                         ((!anyFixed && worseThanLine(points, fitted.values(), session)) ||
                          (!fixed[1] && !(fixed[0] && original[0] == 0) &&
                           worseThanAnotherRate(points, fitted.values()[1], lowestRms, levels, session)) ||
                          distance.notAtMinimum ||
                          (options.start == FitStart::FromCurrent && !anyFixed
                               ? leadsToFastLimit(points, fitted.values()[1], limit, session)
                               : worseThanFastLimit(points, fitted, deviation, anyFixed, limit, session))))
                {
                    // NotConverged promises an improvement on the start, and NotImproved exactly the start. The
                    // minimizers can accept other values with the same deviation (keepBetter compares with <=), as
                    // they can from a level start, so the start is put back.
                    const bool improved = std::isinf(previousDeviation)
                                              ? scaledRmsDeviation(fitted, session) <
                                                    scaledRmsDeviation(Curve(function, original, fixed, knownPolynomial), session)
                                              : outcome.deviation < previousDeviation;
                    if (improved)
                    {
                        result.status = FitStatus::NotConverged;
                    }
                    else
                    {
                        result.status = FitStatus::NotImproved;
                        fitted.setValues(original);
                        deviation = previousDeviation;
                    }
                }
                if (session.stopped)
                {
                    return cancelledResult();
                }
                result.method = outcome.skipped              ? FitMethod::None
                                : outcome.levenbergMarquardt ? FitMethod::LevenbergMarquardt
                                                             : FitMethod::Hessian;
            }
            // With nothing fixed the "original" function is the fitted one; otherwise it still holds the
            // values from before the fit, which Tracker's band therefore uses. Corrected estimates no
            // uncertainty away from a minimum: around starting values the minimizers could not improve, or
            // where they stopped short of their tolerance.
            const bool atMinimum = result.status != FitStatus::NotImproved && result.status != FitStatus::NotConverged;
            const bool exponential = dialect == FitDialect::Corrected && function.builtIn == BuiltInFit::Exponential;
            if (dialect == FitDialect::Corrected &&
                (!atMinimum || distance.uncertaintiesWrong ||
                 (exponential && result.status == FitStatus::Fitted && fitsWithinRounding(points, fitted, deviation, anyFixed, session))))
            {
                uncertainties = undeterminedUncertainties(fitted, session);
            }
            else if (exponential && !fixed[0] && !(fixed[1] && fixed[2]))
            {
                uncertainties = exponentialUncertainties(fitted, session);
            }
            else
            {
                uncertainties = curvatureUncertainties(fitted, anyFixed ? std::span<const double>(original) : fitted.values(), session);
            }
            if (uncertainties && result.status == FitStatus::Fitted && std::isfinite(limit.rms))
            {
                const auto [low, high] = std::ranges::minmax(points.y);
                const double rms = anyFixed
                                       ? storedRms(deviation, fitted, session) / (high - low)
                                       : fit_detail::exponentialRmsAtRate(
                                             points.x, points.y, fitted.values()[1], [&session](std::size_t n) { return session.poll(n); });
                if (!session.stopped && !rateIsDetermined(rms, limit, points.size() - fitted.free().size()))
                {
                    // A changes with B, but C does not have to. The band is drawn for all of them, so there is none.
                    for (const std::size_t i : {std::size_t{0}, std::size_t{1}})
                    {
                        uncertainties->sigmas[i] = fixed[i] ? NOT_A_NUMBER : 0.0;
                    }
                    uncertainties->band.clear();
                }
            }
            if (session.stopped)
            {
                return cancelledResult();
            }
        }
        for (std::size_t i = 0; i < count; ++i)
        {
            if (knownPolynomial)
            {
                values[i] = fitted.values()[i];
            }
            else if (!fixed[i])
            {
                assign(values, i, fitted.values()[i], polynomial);
            }
        }
    }

    const Regression regression = linearRegression(points, dialect);
    result.correlation = regression.correlation;
    const Curve final(function, values, {}, polynomial);
    if (deviation == 0)
    {
        deviation = deviationSquared(final, session);
    }
    if (dialect == FitDialect::Corrected)
    {
        static_cast<void>(deviationSquared(final, session));
    }
    result.nonRealValues = session.nonReal;
    result.rmsDeviation =
        count > points.size() && options.autofit ? NOT_A_NUMBER : std::sqrt(deviation / static_cast<double>(points.size()));
    if (dialect == FitDialect::Corrected && !session.nonReal &&
        (std::isinf(result.rmsDeviation) || (!std::isnan(result.rmsDeviation) && deviation < SMALLEST_NORMAL_SUM)))
    {
        // The squares overflowed although the deviations are finite (#372), or lost their digits to underflow (#406):
        // the rms itself is representable.
        result.rmsDeviation = scaledRmsDeviation(final, session);
    }
    if (uncertainties)
    {
        // Tracker keeps drawing the band after doLinearRegression discards the uncertainties.
        if (dialect == FitDialect::Tracker || !regression.discardUncertainties)
        {
            result.uncertaintyBand = std::move(uncertainties->band);
        }
        if (!regression.discardUncertainties)
        {
            result.uncertainties = std::move(uncertainties->sigmas);
            for (std::size_t i = 0; i < count; ++i)
            {
                const double sigma = result.uncertainties[i];
                result.uncertaintyStatus.push_back(fixed[i]    ? UncertaintyStatus::Fixed
                                                   : sigma > 0 ? UncertaintyStatus::Estimated
                                                               : UncertaintyStatus::Undetermined);
            }
        }
    }
    result.parameters = std::move(values);
    return result;
}

} // namespace motrack::science
