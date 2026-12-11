#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace motrack::science
{

/// Curve fitting as Tracker 6.3.5's Data Tool performs it (OSP `DatasetCurveFitter`, OSP d56207b).
///
/// `Tracker` reproduces the reference exactly, including its defects; `Corrected`, the default, fixes the
/// reproduced defects listed in docs/curve-fitting.md and otherwise runs the same algorithms.
enum class FitDialect : std::uint8_t
{
    Tracker,
    Corrected,
};

/// Evaluates a fit function f(x; parameters), parameters in declaration order.
///
/// The callback runs synchronously on the fitting thread, many times per fit. It reports an undefined
/// value with NaN rather than throwing. Like OSP, whose parser (`SuryonoParser.Func.evaluate`, reached through
/// `UserFunction`) returns a NaN result as 0, the fitter treats a NaN value as 0 while minimizing and as a
/// "non-real value" when measuring the deviation. OSP passes an infinity, such as log(0) or an overflowing exp,
/// through as a value; the Corrected dialect treats it as undefined, like NaN. (A literal division by zero gives
/// no infinity: the parser divides by 1.0e-128 instead, which K1 keeps.) An exception propagates out of
/// `fitCurve`, which has no side effects. Slice I4 binds user-defined fits to the K1 expression engine by
/// compiling the expression over the variables {x, parameters...} and evaluating it here.
using FitModel = std::function<double(double x, std::span<const double> parameters)>;

/// The fits every Data Tool offers, in OSP's `DatasetCurveFitter.defaultFits` order.
enum class BuiltInFit : std::uint8_t
{
    Line,
    Parabola,
    Cubic,
    Gaussian,
    Exponential,
    Sinusoid,
    DampedSine,
    Power,
    Log,
};

inline constexpr std::array ALL_BUILT_IN_FITS = {
    BuiltInFit::Line,
    BuiltInFit::Parabola,
    BuiltInFit::Cubic,
    BuiltInFit::Gaussian,
    BuiltInFit::Exponential,
    BuiltInFit::Sinusoid,
    BuiltInFit::DampedSine,
    BuiltInFit::Power,
    BuiltInFit::Log,
};

/// The fit menu in an English locale: Line and Parabola first, then the rest sorted by display name,
/// ignoring case. Line is selected by default.
inline constexpr std::array TRACKER_FIT_MENU_ORDER = {
    BuiltInFit::Line,
    BuiltInFit::Parabola,
    BuiltInFit::Cubic,
    BuiltInFit::DampedSine,
    BuiltInFit::Exponential,
    BuiltInFit::Gaussian,
    BuiltInFit::Log,
    BuiltInFit::Power,
    BuiltInFit::Sinusoid,
};

struct FitParameter
{
    std::string name;
    double value = 0.0;
    /// Untranslated English description, as Tracker's tooltip shows it.
    std::string description;
};

/// A fit function and its current parameter values.
struct FitFunction
{
    /// OSP's function name: `Poly1`, `Poly2`, `Poly3`, `Gaussian`, `Exponential`, `Sinusoid`,
    /// `DampedSine`, `Power`, `Log`, or the user's name.
    std::string name;
    /// Untranslated English description.
    std::string description;
    /// The equation Tracker shows after "y =", in the independent variable x and without spaces.
    std::string expression;
    std::vector<FitParameter> parameters;
    /// Evaluates `expression` with SuryonoParser's operation order. For polynomials it is used only for
    /// fits with fixed parameters, which Tracker evaluates through the expression.
    FitModel model;
    /// Selects Tracker's from-scratch initial-guess heuristic.
    std::optional<BuiltInFit> builtIn;
    /// Above 0 for a `KnownPolynomial`: fitted in closed form unless a parameter is fixed, evaluated by
    /// Horner's rule, and unable to hold NaN parameter values.
    int polynomialDegree = 0;
};

/// The built-in fit with OSP's names, expression, parameter names, descriptions and default values.
[[nodiscard]] FitFunction builtInFit(BuiltInFit kind);

/// English display name in Tracker's menu: Line, Parabola, Cubic, Gaussian, Exponential, Sine,
/// Damped Sine, Power, Log.
[[nodiscard]] std::string_view builtInFitDisplayName(BuiltInFit kind) noexcept;

/// A `KnownPolynomial` of degree 1 to 5 with parameters A (highest power) to F, all zero. Nothing for
/// another degree. The built-in Line, Parabola and Cubic are degrees 1-3.
[[nodiscard]] std::optional<FitFunction> polynomialFit(int degree);

enum class FitStart : std::uint8_t
{
    /// Replace the free parameters with the built-in fit's initial guess (Tracker does this the first
    /// time a fit is selected and whenever Autofit is switched on).
    FromScratch,
    /// Start from the current parameter values (Tracker's refit after the data or a parameter changes).
    FromCurrent,
};

struct FitOptions
{
    FitDialect dialect = FitDialect::Corrected;
    /// Tracker's Autofit check box. Off, the parameters are only evaluated (a manual fit).
    bool autofit = true;
    FitStart start = FitStart::FromScratch;
    /// One flag per parameter (empty: none fixed). A fixed parameter keeps its current value.
    std::vector<bool> fixed;
    /// Values the initial guess keeps for parameters it does not estimate (only DampedSine's E). Tracker
    /// uses the values the fit had at its first from-scratch fit in the session (OSP shares them between
    /// Data Tool tabs); empty means the built-in defaults.
    std::vector<double> scratchFallback;
    /// Called on the fitting thread every 4096 model evaluations and between uncertainty refits; returning
    /// true stops the fit with `FitStatus::Cancelled`. Another thread usually requests cancellation, so it must
    /// read thread-safe state, such as an `std::atomic<bool>` or an `std::stop_token`.
    std::function<bool()> cancelled;
};

enum class FitStatus : std::uint8_t
{
    /// Minimized (or solved in closed form) and kept. Corrected: the values are a local minimum of the deviation,
    /// whatever the magnitude of the data or of the starting values (docs/curve-fitting.md). A polynomial is solved in
    /// closed form; an Exponential is moved to its nearest minimum and checked against the best curve for its rate; any
    /// other fit is verified by minimizing once more in normalized units, which does not lower the deviation by more
    /// than a millionth. A model whose deviation keeps falling towards a limit at infinity, as a*exp(b*x)+c entered as
    /// a user function on straight data, can still pass that test partway along (#516).
    Fitted,
    /// The starting values were kept. Tracker: the last vector the minimizers evaluated was worse than the
    /// start. Corrected: no defined vector lowered the deviation and the start is not a verified minimum; there
    /// is then no uncertainty estimate.
    /// Corrected: also an Exponential that did not improve on the start, and that one of the checks for `NotConverged`
    /// refuses, as where doubles cannot hold the A and C of a better one, or where the start already is a second minimum
    /// that is worse than the line.
    NotImproved,
    /// Corrected only: the minimizers lowered the deviation, but stopped (after up to 100 restarts of
    /// Levenberg-Marquardt) without reaching their tolerance, or the values they reached could not be verified
    /// as a minimum. The values are an improvement, not a minimum, so no uncertainty is estimated. Tracker
    /// reports such a fit as Fitted or restores the start.
    /// Also an Exponential that improved on the start, but is not better than the limit of infinitely fast growth or
    /// decay, or with nothing fixed, fits worse than the best straight line or clearly worse than another rate that
    /// was compared. The minimizers can have reached their tolerance. Such values can be a real local minimum, as from
    /// a user's start near a second minimum. Passing these checks does not show that a fit is the best one.
    NotConverged,
    /// Autofit is off: the given parameters were evaluated.
    Manual,
    /// Every parameter is fixed (or there are none).
    NothingToFit,
    /// Fewer valid points than free parameters: the values are unchanged.
    TooFewPoints,
    /// The function is undefined (NaN; Corrected: also infinite) at a valid point for the starting values, so
    /// the fit is skipped.
    UndefinedAtStart,
    /// A polynomial without a unique fit. Corrected: fewer distinct x values than coefficients (the values
    /// are unchanged). Tracker: the normal equations were singular, keeping or giving non-finite values.
    /// Also Corrected's Exponential with nothing fixed, for data on a straight line apart from rounding, or with fewer
    /// than three different x and y that is not constant: the data does not determine an exponential, so the values are
    /// unchanged and have no uncertainties. So are they where the limit of infinitely fast growth or decay fits every
    /// point apart from rounding, also with A or C fixed: no rate is the best one.
    DegenerateData,
    Cancelled,
    /// The arguments are inconsistent (lengths, missing model); nothing was computed.
    InvalidRequest,
};

/// The algorithm of the main fit (the uncertainty refits always minimize). When Corrected continued in
/// normalized units, it is the algorithm of the minimization that produced the values.
enum class FitMethod : std::uint8_t
{
    None,
    /// `PolynomialLeastSquareFit` normal equations (Corrected: scaled normal equations).
    ClosedForm,
    /// `HessianMinimize` alone. Tracker: its last vector did not increase the deviation. Corrected: it
    /// reached its tolerance with a lower deviation.
    Hessian,
    /// `LevenbergMarquardt` from the Hessian result ran (Corrected: restarted while it kept improving); with
    /// `FitStatus::NotImproved` it failed too.
    LevenbergMarquardt,
};

enum class UncertaintyStatus : std::uint8_t
{
    Estimated,
    /// The parameter is fixed (Tracker's NaN).
    Fixed,
    /// The chi-squared curvature was not positive (Tracker's 0, shown without an uncertainty). Corrected also
    /// leaves sigma undetermined for a curvature below 0.001 after ten tries, which is rounding noise along a
    /// direction the data do not determine, and for every parameter of a `NotImproved` or `NotConverged` fit.
    Undetermined,
};

struct FitResult
{
    FitStatus status = FitStatus::InvalidRequest;
    FitMethod method = FitMethod::None;
    std::vector<double> parameters;
    /// Standard errors from the curvature of chi squared, one per parameter, when Tracker shows them:
    /// autofit on, more valid points than free parameters, and neither x nor y constant (three or more
    /// points). Empty otherwise. Tracker's raw values are kept: NaN when fixed, 0 when undetermined.
    std::vector<double> uncertainties;
    std::vector<UncertaintyStatus> uncertaintyStatus;
    /// Parameter sets whose curves, with the fit itself, bound the shaded uncertainty band: for each
    /// parameter with an uncertainty, its value minus and plus sigma. Tracker keeps drawing the band when
    /// the uncertainties are discarded for constant x or y.
    std::vector<std::vector<double>> uncertaintyBand;
    /// sqrt(sum of squared deviations / points), Tracker's "rms dev"; NaN without points or when autofit
    /// has more parameters than points.
    double rmsDeviation = std::numeric_limits<double>::quiet_NaN();
    /// Square of the Pearson correlation of the valid data, whatever the fit: Tracker's status-bar "Correlation
    /// coefficient (R-squared)". NaN for fewer than three points or constant x or y. Tracker's test for a constant can
    /// be wrong, and its value can overflow; Corrected compares the values themselves (docs/curve-fitting.md, #426).
    double correlation = std::numeric_limits<double>::quiet_NaN();
    /// Valid points used: Tracker drops NaN y (and, through `Dataset.append`, NaN or infinite x and
    /// infinite y while repeating its last points); Corrected drops every point with a non-finite value.
    std::size_t points = 0;
    /// Tracker's "The function returns non-real values over this range" warning: a NaN value at a valid
    /// point (Corrected: NaN or infinite).
    bool nonRealValues = false;
};

/// Fits `function` to the paired columns `x` and `y` (equal lengths), as Tracker's Data Tool does.
/// Deterministic, single-threaded and allocation-bounded by the data size; no exceptions are thrown
/// except from the model callback.
[[nodiscard]] FitResult
fitCurve(const FitFunction& function, std::span<const double> x, std::span<const double> y, const FitOptions& options = {});

/// `DatasetCurveFitter.formatUncertainParameter`: "value PM sigma", PM being U+00B1 in UTF-8, with sigma rounded
/// to one significant digit (plus `extraPlaces`) and both scaled by a shared power of ten, e.g. "(7.6 PM 0.4) E1". Nothing when
/// sigma is NaN or not positive, or either value is not finite. Uses '.' as decimal separator; Tracker
/// substitutes the locale's. Rounds the shortest round-trip digits, where JDK 17's Double.toString can
/// print one more, so a value exactly at a half-up boundary may rarely round differently.
[[nodiscard]] std::optional<std::string> formatUncertainParameter(double value, double sigma, int extraPlaces = 0);

/// Parameters for which Tracker computes a different fit from the same expression: Tracker fixes a
/// parameter, and estimates every uncertainty, by replacing the parameter's name in the expression text
/// with its value, so a name that also occurs inside another name or number is corrupted (for example `c`
/// in `cos`, or `E` once a fixed value is written as 1.0E-4). MoTrack substitutes values structurally, so
/// both dialects compute the intended fit; this lets editors warn when an opened experiment is affected.
[[nodiscard]] std::vector<std::string> trackerSubstitutionCollisions(const FitFunction& function, const std::vector<bool>& fixed = {});

} // namespace motrack::science
