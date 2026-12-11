// Seeded studies of Corrected's Exponential fit (#426 item 2), judged against an independent reference minimum.
//
// Development tool, not part of the application or the default build (MOTRACK_BUILD_FIT_STUDY). It replaces the
// private study programs that were lost with an earlier machine: those were never committed and had no recorded
// seeds, so these studies follow the recipes posted on #404 as closely as the record allows, but are new studies,
// not reproductions (docs/curve-fitting.md, "Studies").
//
//   motrack_fit_study [--study NAME] [--seed N] [--out FILE] [--limit N]
//
// Every fit uses only the public `fitCurve`, so the same source builds against `main` and against a branch, and two
// runs can be compared line by line. The reference never calls MoTrack: for each rate B the free ones of A and C are
// solved in closed form in binary128 (`__float128`), and B is searched over |B|·range(x) from 1e-11 to 100 on both
// sides, as the posted rate rule did, then refined. A `Fitted` result is *wrong* by the distance rule agreed on #404
// (7288093479 point 3, 7288165131): its sum of squares is above the reference minimum by more than 0.01 of the
// variance there, and its curve is farther than 1e-6 of the range of y from the minimum's curve, measured as
// sqrt((SS - SS_min) / n). Every output line is one fit; the last lines summarize each study.

#include "science/fit/curve_fit.hpp"

#include <quadmath.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using Quad = __float128;
using motrack::science::FitStatus;

/// splitmix64: a fixed, platform-independent sequence, unlike the distributions of <random>.
class Random
{
  public:
    explicit Random(std::uint64_t seed) : m_State(seed)
    {}

    std::uint64_t next()
    {
        std::uint64_t z = (m_State += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31U);
    }

    /// Uniform in [0, 1).
    double uniform()
    {
        return static_cast<double>(next() >> 11U) * 0x1.0p-53;
    }

    double uniform(double low, double high)
    {
        return low + ((high - low) * uniform());
    }

    /// Uniform in log space between two positive bounds.
    double logUniform(double low, double high)
    {
        return std::exp(uniform(std::log(low), std::log(high)));
    }

    /// Standard normal (Box-Muller). The last bits can differ between C libraries; the studies record the platform.
    double normal()
    {
        const double u = 1.0 - uniform();
        return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * std::numbers::pi * uniform());
    }

    bool coin()
    {
        return (next() & 1U) != 0;
    }

  private:
    std::uint64_t m_State;
};

/// One fit to run: data, the starting values and which parameters are fixed.
struct Case
{
    std::string id;
    std::vector<double> x;
    std::vector<double> y;
    std::array<double, 3> start = {1.0, -1.0, 0.0};
    std::array<bool, 3> fixed = {false, false, false};
    bool fromScratch = true;
};

struct Reference
{
    Quad ss = 0;
    std::array<Quad, 3> parameters = {};
    bool found = false;
    /// The lowest value is a limit of infinitely fast growth or decay, not a minimum at a finite rate.
    bool limit = false;
    /// The best reachable point is only the edge of what doubles can store, and no minimum: just beyond its rate the best
    /// A or C cannot be stored as a double, or exp(B x) overflows, and a lower sum of squares, by more than the rule
    /// allows, lies beyond the edge. No double fit is at a minimum then.
    bool unstorable = false;
};

Quad sumOfSquares(const Case& c, const std::array<Quad, 3>& p)
{
    Quad ss = 0;
    for (std::size_t i = 0; i < c.x.size(); ++i)
    {
        const Quad d = (p[0] * expq(p[1] * static_cast<Quad>(c.x[i]))) + p[2] - static_cast<Quad>(c.y[i]);
        ss += d * d;
    }
    return ss;
}

/// The best free A and C for the values `e` of the exponential at each x (fixed ones keep their value), and its sum
/// of squares. With A free, `e` may be scaled by any positive factor: A absorbs it.
std::optional<std::pair<Quad, std::array<Quad, 3>>> solve(const Case& c, const std::vector<Quad>& e)
{
    const std::size_t n = c.x.size();
    for (const Quad v : e)
        if (isinfq(v) || isnanq(v))
            return std::nullopt;
    Quad a = static_cast<Quad>(c.start[0]);
    Quad offset = static_cast<Quad>(c.start[2]);
    const auto ys = [&](std::size_t i)
    {
        return static_cast<Quad>(c.y[i]);
    };
    if (!c.fixed[0] && !c.fixed[2])
    {
        Quad me = 0;
        Quad my = 0;
        for (std::size_t i = 0; i < n; ++i)
        {
            me += e[i];
            my += ys(i);
        }
        me /= static_cast<Quad>(n);
        my /= static_cast<Quad>(n);
        Quad see = 0;
        Quad sey = 0;
        for (std::size_t i = 0; i < n; ++i)
        {
            see += (e[i] - me) * (e[i] - me);
            sey += (e[i] - me) * (ys(i) - my);
        }
        if (see <= 0)
            return std::nullopt;
        a = sey / see;
        offset = my - (a * me);
    }
    else if (!c.fixed[0])
    {
        Quad see = 0;
        Quad sey = 0;
        for (std::size_t i = 0; i < n; ++i)
        {
            see += e[i] * e[i];
            sey += e[i] * (ys(i) - offset);
        }
        if (see <= 0)
            return std::nullopt;
        a = sey / see;
    }
    else if (!c.fixed[2])
    {
        Quad mean = 0;
        for (std::size_t i = 0; i < n; ++i)
            mean += ys(i) - (a * e[i]);
        offset = mean / static_cast<Quad>(n);
    }
    Quad ss = 0;
    for (std::size_t i = 0; i < n; ++i)
    {
        const Quad d = (a * e[i]) + offset - ys(i);
        ss += d * d;
    }
    return std::pair{ss, std::array<Quad, 3>{a, 0, offset}};
}

/// Whether double parameters can reach this point: exp(b x) must not overflow a double at any x (MoTrack evaluates
/// A*exp(B*x) in double), and A must be a finite double that does not round to 0. Subnormal A count, because MoTrack
/// stores them too (#512 review). A lower sum of squares that only binary128 can reach would mark fits wrong that no
/// double fit can improve.
bool reachable(const Case& c, Quad b, Quad a)
{
    constexpr Quad LOG_MAX = 709.78Q; // just below log(DBL_MAX)
    for (const double x : c.x)
        if (b * static_cast<Quad>(x) > LOG_MAX)
            return false;
    return a == 0 || (fabsq(a) <= static_cast<Quad>(std::numeric_limits<double>::max()) &&
                      fabsq(a) >= static_cast<Quad>(std::numeric_limits<double>::denorm_min()));
}

/// `solve` at rate `b`. A free A is solved with the basis exp(b (x - x0)) so that large x do not overflow, then
/// rescaled. Null where double parameters cannot reach the result (`reachable`).
std::optional<std::pair<Quad, std::array<Quad, 3>>> profile(const Case& c, Quad b, bool onlyReachable = true)
{
    const Quad x0 = static_cast<Quad>(*std::ranges::min_element(c.x));
    std::vector<Quad> e;
    e.reserve(c.x.size());
    for (const double x : c.x)
        e.push_back(c.fixed[0] ? expq(b * static_cast<Quad>(x)) : expq(b * (static_cast<Quad>(x) - x0)));
    auto result = solve(c, e);
    if (result)
    {
        result->second[0] *= c.fixed[0] ? 1 : expq(-b * x0);
        result->second[1] = b;
        if (onlyReachable && !reachable(c, b, result->second[0]))
            return std::nullopt;
    }
    return result;
}

/// `solve` in the limit of infinitely fast decay (`sign` -1) or growth (+1). With A free, the scaled exponential tends
/// to 1 at the first (decay) or last (growth) x and to 0 elsewhere; a double A reaches that only when that x is 0, since
/// otherwise A itself overflows or underflows. With A fixed, exp(B x) tends to 1 at x = 0, to 0 where B x tends to minus
/// infinity, and grows without bound elsewhere, so that limit fits no data. A double rate reaches these limits, because
/// exp underflows to 0.
std::optional<std::pair<Quad, std::array<Quad, 3>>> fastLimit(const Case& c, int sign)
{
    const auto [lo, hi] = std::ranges::minmax(c.x);
    const double end = sign < 0 ? lo : hi;
    if (!c.fixed[0] && end != 0)
        return std::nullopt;
    std::vector<Quad> e;
    e.reserve(c.x.size());
    for (const double x : c.x)
    {
        if (!c.fixed[0])
            e.push_back(x == end ? 1 : 0);
        else if (x == 0)
            e.push_back(1);
        else if ((sign < 0) == (x > 0))
            e.push_back(0);
        else
            return std::nullopt;
    }
    auto result = solve(c, e);
    if (result)
        result->second[1] = sign < 0 ? -std::numeric_limits<Quad>::infinity() : std::numeric_limits<Quad>::infinity();
    return result;
}

/// The lowest sum of squares over the searched rates (or the closed form, with B fixed).
Reference reference(const Case& c)
{
    Reference best;
    // The lowest sum of squares at a rate where only binary128 reaches the best A and C (see `Reference::unstorable`).
    Quad unreachable = std::numeric_limits<Quad>::infinity();
    const auto consider = [&](Quad b)
    {
        const auto p = profile(c, b, false);
        if (p && !reachable(c, b, p->second[0]))
        {
            unreachable = fminq(unreachable, p->first);
            return std::numeric_limits<Quad>::infinity();
        }
        if (p && (!best.found || p->first < best.ss))
            best = {.ss = p->first, .parameters = p->second, .found = true, .limit = false, .unstorable = false};
        return p ? p->first : std::numeric_limits<Quad>::infinity();
    };
    if (c.fixed[1])
    {
        consider(static_cast<Quad>(c.start[1]));
        return best;
    }
    const auto [lo, hi] = std::ranges::minmax(c.x);
    const Quad range = static_cast<Quad>(hi - lo);
    if (range <= 0)
        return best;
    // The infimum can be a limit of infinitely fast growth or decay, outside every searched rate.
    for (const int sign : {-1, 1})
        if (const auto limit = fastLimit(c, sign); limit && (!best.found || limit->first < best.ss))
            best = {.ss = limit->first, .parameters = limit->second, .found = true, .limit = true, .unstorable = false};
    // A log grid of |B|·range from 1e-11 to 1e4 on both sides (the posted rate rule searched to 100), then golden-section
    // refinement around each local minimum of the grid.
    constexpr int PER_SIDE = 700;
    std::vector<Quad> rates;
    for (int sign : {-1, 1})
        for (int k = 0; k < PER_SIDE; ++k)
        {
            const Quad u = powq(10, -11 + (15 * static_cast<Quad>(k) / (PER_SIDE - 1)));
            rates.push_back(static_cast<Quad>(sign) * u / range);
        }
    std::ranges::sort(rates);
    std::vector<Quad> values;
    values.reserve(rates.size());
    for (const Quad b : rates)
        values.push_back(consider(b));
    for (std::size_t k = 1; k + 1 < rates.size(); ++k)
    {
        if (!(values[k] <= values[k - 1] && values[k] <= values[k + 1]))
            continue;
        Quad a = rates[k - 1];
        Quad d = rates[k + 1];
        constexpr Quad GOLDEN = 0.6180339887498948482045868343656381Q;
        Quad b1 = d - (GOLDEN * (d - a));
        Quad b2 = a + (GOLDEN * (d - a));
        Quad f1 = consider(b1);
        Quad f2 = consider(b2);
        for (int step = 0; step < 200 && fabsq(d - a) > 1e-30Q * fabsq(b1); ++step)
        {
            if (f1 <= f2)
            {
                d = b2;
                b2 = b1;
                f2 = f1;
                b1 = d - (GOLDEN * (d - a));
                f1 = consider(b1);
            }
            else
            {
                a = b1;
                b1 = b2;
                f1 = f2;
                b2 = a + (GOLDEN * (d - a));
                f2 = consider(b2);
            }
        }
    }
    // Lower than the reachable best by more than the rule allows: that best is only the edge of what doubles can store
    // (edge/level+10000/31 of #426: at x near 1e4, the sum of squares falls until B near 3, where A is near 1e-13037).
    if (best.found && !best.limit && finiteq(unreachable))
    {
        const auto n = static_cast<Quad>(c.x.size());
        const auto free = static_cast<Quad>(std::ranges::count(c.fixed, false));
        const auto [ylo, yhi] = std::ranges::minmax(c.y);
        const Quad curveLimit = 1e-6Q * static_cast<Quad>(yhi - ylo);
        const Quad allowed = fmaxq(n > free ? 0.01Q * best.ss / (n - free) : 0, n * curveLimit * curveLimit);
        // Only where the best is at the edge: just beyond its rate, doubles cannot store the best A and C. An interior
        // minimum that doubles can store is a real one, even if a lower one lies beyond the edge elsewhere.
        const Quad b = best.parameters[1];
        const auto atEdge = [&](Quad factor)
        {
            const auto p = profile(c, b * factor, false);
            return p && !reachable(c, b * factor, p->second[0]);
        };
        best.unstorable = unreachable < best.ss - allowed && b != 0 && (atEdge(1 + 1e-9Q) || atEdge(1 - 1e-9Q));
    }
    return best;
}

std::string_view statusName(FitStatus status)
{
    switch (status)
    {
    case FitStatus::Fitted:
        return "Fitted";
    case FitStatus::NotImproved:
        return "NotImproved";
    case FitStatus::NotConverged:
        return "NotConverged";
    case FitStatus::Manual:
        return "Manual";
    case FitStatus::NothingToFit:
        return "NothingToFit";
    case FitStatus::TooFewPoints:
        return "TooFewPoints";
    case FitStatus::UndefinedAtStart:
        return "UndefinedAtStart";
    case FitStatus::DegenerateData:
        return "DegenerateData";
    case FitStatus::Cancelled:
        return "Cancelled";
    case FitStatus::InvalidRequest:
        return "InvalidRequest";
    }
    return "?";
}

std::string number(double value)
{
    std::array<char, 32> buffer{};
    const auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    return error == std::errc{} ? std::string(buffer.data(), end) : std::string("nan");
}

std::string number(Quad value)
{
    std::array<char, 64> buffer{};
    quadmath_snprintf(buffer.data(), buffer.size(), "%.20Qg", value);
    return buffer.data();
}

struct Verdict
{
    FitStatus status = FitStatus::InvalidRequest;
    /// "ok", "wrong", or "invalid" when the case cannot be judged (non-finite data or no finite reference): a defect of
    /// the study, which compare.py refuses.
    std::string_view name = "ok";
};

/// Fits one case with MoTrack, judges it and writes one line.
Verdict run(const Case& c, std::ostream& out, const std::optional<FitStatus>& skipped = std::nullopt)
{
    motrack::science::FitResult result;
    if (skipped)
        result.status = *skipped;
    else
    {
        auto function = motrack::science::builtInFit(motrack::science::BuiltInFit::Exponential);
        for (std::size_t k = 0; k < 3; ++k)
            function.parameters[k].value = c.start[k];
        motrack::science::FitOptions options;
        options.start = c.fromScratch ? motrack::science::FitStart::FromScratch : motrack::science::FitStart::FromCurrent;
        options.fixed = {c.fixed[0], c.fixed[1], c.fixed[2]};
        result = motrack::science::fitCurve(function, c.x, c.y, options);
    }
    const auto ref = reference(c);
    Verdict verdict{.status = result.status};
    const auto n = static_cast<Quad>(c.x.size());
    const int free = static_cast<int>(std::ranges::count(c.fixed, false));
    const auto [ylo, yhi] = std::ranges::minmax(c.y);
    const Quad yRange = static_cast<Quad>(yhi - ylo);
    const bool finiteData = std::ranges::all_of(c.y, [](double y) { return std::isfinite(y); });
    // The rule in excess of the minimum's sum of squares: (a) 1 % of the residual variance at the minimum, SS_min / (n -
    // free parameters), and (b) a root mean square of 1e-6 of the range of y. Wrong when the excess passes both.
    Quad allowed = std::numeric_limits<Quad>::quiet_NaN();
    Quad excess = std::numeric_limits<Quad>::quiet_NaN();
    Quad ss = std::numeric_limits<Quad>::quiet_NaN();
    if (!finiteData || !ref.found || !finiteq(ref.ss))
        verdict.name = "invalid";
    else
    {
        const Quad variance = n > free ? ref.ss / (n - free) : 0;
        const Quad curveLimit = 1e-6Q * yRange;
        allowed = fmaxq(0.01Q * variance, n * curveLimit * curveLimit);
        if (result.parameters.size() == 3)
        {
            ss = sumOfSquares(c, {result.parameters[0], result.parameters[1], result.parameters[2]});
            excess = ss - ref.ss;
        }
        // A `Fitted` result whose curve is not finite is wrong, too.
        if (result.status == FitStatus::Fitted && (!finiteq(excess) || excess > allowed))
            verdict.name = "wrong";
    }
    out << c.id << '\t' << statusName(result.status) << '\t' << verdict.name << '\t';
    for (const double p : result.parameters)
        out << number(p) << ' ';
    out << '\t' << number(ss) << '\t' << (ref.found ? number(ref.ss) : std::string("none")) << '\t' << number(excess) << '\t'
        << (ref.limit        ? "limit"
            : ref.unstorable ? "unstorable"
                             : "rate")
        << '\t' << number(allowed) << '\n';
    return verdict;
}

// --- Studies --------------------------------------------------------------------------------------------------------

std::vector<double> linspace(double low, double high, int count)
{
    std::vector<double> values(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i)
        values[static_cast<std::size_t>(i)] = low + ((high - low) * i / (count - 1));
    return values;
}

std::vector<double> curve(std::span<const double> x, double a, double b, double offset)
{
    std::vector<double> y;
    y.reserve(x.size());
    for (const double v : x)
        y.push_back((a * std::exp(b * v)) + offset);
    return y;
}

/// Users' values (posted recipe: users' starts 5 % or 30 % off, noise 1e-5 to 0.02, offsets in y of 0, 1e3, 1e4,
/// 1e5, 1e6 and 1e9; the grid of A, B and n follows CorrectedExponentialFromAUserStartIsCloseForLargeOffsets).
std::vector<Case> usersValues(Random& random)
{
    std::vector<Case> cases;
    const std::array offsets = {0.0, 1e3, 1e4, 1e5, 1e6, 1e9};
    const std::array rates = {-3.0, -1.5, -0.5, 0.5, 1.2};
    const std::array magnitudes = {2.0, -2.0, 0.3};
    const std::array counts = {12, 31, 60};
    const std::array noises = {1e-5, 1e-4, 1e-3, 0.02};
    const std::array misses = {0.05, 0.30};
    for (const double offset : offsets)
        for (const double b : rates)
            for (const double a : magnitudes)
                for (const int n : counts)
                    for (const double noise : noises)
                        for (const double miss : misses)
                        {
                            Case c;
                            c.x = linspace(0, 3, n);
                            c.y = curve(c.x, a, b, offset + 0.5);
                            for (double& y : c.y)
                                y += noise * random.normal();
                            const double sign = random.coin() ? 1.0 : -1.0;
                            c.start = {a * (1 + (sign * miss)), b * (1 - (sign * miss)), offset + 0.5 + (sign * miss * std::abs(a))};
                            c.fromScratch = false;
                            c.id = "users/off" + number(offset) + "/A" + number(a) + "/B" + number(b) + "/n" + std::to_string(n) +
                                   "/noise" + number(noise) + "/miss" + number(miss);
                            cases.push_back(std::move(c));
                        }
    return cases;
}

/// Edge fits (posted recipe: almost level lines with three decimals at x offsets 0 to 1e5; exact and noisy curves with
/// |B| from 0.3 to 2 at x offsets -300 to 1000, each fitted from scratch and refitted from that result).
std::vector<Case> edgeFits(Random& random)
{
    std::vector<Case> cases;
    for (const double xOffset : {0.0, 1e3, 1e4, 1e5})
        for (int i = 0; i < 40; ++i)
        {
            Case c;
            const int n = 8 + static_cast<int>(random.next() % 25U);
            c.x = linspace(xOffset, xOffset + random.uniform(1, 10), n);
            const double level = random.uniform(-5, 5);
            const double slope = random.uniform(-1e-3, 1e-3);
            for (const double x : c.x)
                c.y.push_back(std::round((level + (slope * (x - xOffset)) + (2e-3 * random.normal())) * 1000) / 1000);
            c.id = "edge/level+" + number(xOffset) + "/" + std::to_string(i);
            cases.push_back(std::move(c));
        }
    for (const double xOffset : {-300.0, -100.0, 0.0, 100.0, 300.0, 1000.0})
        for (const bool noisy : {false, true})
            for (int i = 0; i < 40; ++i)
            {
                Case c;
                const int n = 8 + static_cast<int>(random.next() % 25U);
                const double span = random.uniform(1, 5);
                c.x = linspace(xOffset, xOffset + span, n);
                // One draw per statement: the order of two calls in one expression is unspecified in C++.
                const double rateSign = random.coin() ? 1 : -1;
                const double rate = rateSign * random.uniform(0.3, 2) / span;
                const double aSign = random.coin() ? 1 : -1;
                const double a = aSign * random.logUniform(0.1, 10);
                // A is the size of the curve at the start of the data: evaluating relative to it keeps every y finite.
                const double offset = random.uniform(-5, 5);
                for (const double x : c.x)
                    c.y.push_back((a * std::exp(rate * (x - xOffset))) + offset);
                if (noisy)
                {
                    const auto [lo, hi] = std::ranges::minmax(c.y);
                    for (double& y : c.y)
                        y += 0.01 * (hi - lo) * random.normal();
                }
                const std::string id =
                    std::string("edge/curve-") + (noisy ? "noisy" : "exact") + "+" + number(xOffset) + "/" + std::to_string(i);
                c.id = id + "/scratch";
                cases.push_back(c);
                c.id = id + "/refit";
                c.fromScratch = false; // The start is replaced by the scratch result in main().
                cases.push_back(std::move(c));
            }
    return cases;
}

/// Every combination of one or two fixed values, right and wrong fixed values, from scratch and a user's start, x near
/// and far from 0, and three units of y.
std::vector<Case> fixedValues(Random& random)
{
    std::vector<Case> cases;
    const std::array<std::array<bool, 3>, 6> masks = {
        {{true, false, false}, {false, true, false}, {false, false, true}, {true, true, false}, {true, false, true}, {false, true, true}}};
    for (const auto& mask : masks)
        for (const bool rightValue : {true, false})
            for (const bool fromScratch : {true, false})
                for (const double xStart : {0.0, 15.0})
                    for (const double unit : {1e-3, 1.0, 1e3})
                        for (int i = 0; i < 25; ++i)
                        {
                            Case c;
                            const int n = 6 + static_cast<int>(random.next() % 20U);
                            const double span = random.uniform(1, 5);
                            c.x = linspace(xStart, xStart + span, n);
                            const double bSign = random.coin() ? 1 : -1;
                            const double b = bSign * random.uniform(0.2, 2.5) / span;
                            const double aSign = random.coin() ? 1 : -1;
                            const double a = unit * aSign * random.logUniform(0.1, 10) * std::exp(-b * xStart);
                            const double offset = unit * random.uniform(-5, 5);
                            c.y = curve(c.x, a, b, offset);
                            const auto [lo, hi] = std::ranges::minmax(c.y);
                            const double noise = std::array{1e-4, 1e-3, 1e-2}[random.next() % 3U];
                            for (double& y : c.y)
                                y += noise * (hi - lo) * random.normal();
                            std::array<double, 3> truth = {a, b, offset};
                            c.fixed = mask;
                            for (std::size_t k = 0; k < 3; ++k)
                            {
                                double miss = 0;
                                if (!rightValue && mask[k])
                                {
                                    miss = random.uniform(0.1, 0.4);
                                    miss *= random.coin() ? 1 : -1;
                                }
                                c.start[k] = truth[k] * (1 + miss) + (k == 2 && !rightValue && mask[k] ? 0.2 * (hi - lo) : 0.0);
                            }
                            if (!fromScratch)
                                for (std::size_t k = 0; k < 3; ++k)
                                    if (!mask[k])
                                        c.start[k] = truth[k] * (1 + (random.coin() ? 0.3 : -0.3));
                            c.fromScratch = fromScratch;
                            c.id = std::string("fixed/") + (mask[0] ? "A" : "") + (mask[1] ? "B" : "") + (mask[2] ? "C" : "") + "/" +
                                   (rightValue ? "right" : "wrong") + "/" + (fromScratch ? "scratch" : "user") + "/x" + number(xStart) +
                                   "/unit" + number(unit) + "/" + std::to_string(i);
                            cases.push_back(std::move(c));
                        }
    return cases;
}

/// Checks the reference against minima computed independently with 60 digits: set271 (A and C fixed, both wrong on
/// purpose) at x from 1000 and from 15, as in CorrectedExponentialWithAAndCFixedFindsANarrowValley. Returns the
/// number of mismatches.
int checkReference(std::ostream& out)
{
    struct Expected
    {
        double from;
        double magnitude;
        double rate;
        double rms;
    };
    const std::vector<double> y{
        -1815.3854585912081, -2281.495187112732, -2564.2048475698452, -2735.6782944277875, -2839.679938194236, -2902.7602344115103};
    int mismatches = 0;
    for (const auto& [from, magnitude, rate, rms] :
         {Expected{.from = 1000, .magnitude = 2.3278019210086264e+220, .rate = -0.50095048505290252, .rms = 219.97689366160314},
          Expected{.from = 15, .magnitude = 1175619.9296522841, .rate = -0.50315192668559965, .rms = 219.68577545996347}})
    {
        Case c;
        c.x = linspace(from, from + static_cast<double>(y.size() - 1), static_cast<int>(y.size()));
        c.y = y;
        c.start = {magnitude, 0, -2644.6156575860336};
        c.fixed = {true, false, true};
        const auto ref = reference(c);
        const auto gotRate = static_cast<double>(ref.parameters[1]);
        const auto gotRms = static_cast<double>(sqrtq(ref.ss / static_cast<Quad>(y.size())));
        const bool ok = ref.found && std::abs(gotRate - rate) <= 1e-12 * std::abs(rate) && std::abs(gotRms - rms) <= 1e-12 * rms;
        mismatches += ok ? 0 : 1;
        out << "# check set271 x from " << number(from) << ": B " << number(gotRate) << " (60 digits " << number(rate) << "), rms "
            << number(gotRms) << " (" << number(rms) << ") " << (ok ? "ok" : "MISMATCH") << '\n';
    }
    // The closed form with A and C free: exact data of 2 exp(-0.5 x) + 1 has its minimum at B = -0.5 with a sum of
    // squares at rounding level.
    {
        Case c;
        c.x = linspace(0, 5, 11);
        c.y = curve(c.x, 2, -0.5, 1);
        const auto ref = reference(c);
        const auto gotRate = static_cast<double>(ref.parameters[1]);
        const bool ok = ref.found && !ref.limit && std::abs(gotRate + 0.5) <= 1e-9 && ref.ss <= 1e-28Q;
        mismatches += ok ? 0 : 1;
        out << "# check exact A, B and C free: B " << number(gotRate) << ", SS " << number(ref.ss) << ' ' << (ok ? "ok" : "MISMATCH")
            << '\n';
    }
    // A subnormal A is reachable (#512 review): exact data of 1e-310 exp(0.7 x) + 1 for x from 1000 to 1010 have their
    // minimum at B = 0.7, where A is subnormal and A exp(B x) is about 1e-6 to 1e-3. It is a rate, not the edge.
    {
        Case c;
        c.x = linspace(1000, 1010, 11);
        c.y = curve(c.x, 1e-310, 0.7, 1);
        const auto ref = reference(c);
        const auto gotRate = static_cast<double>(ref.parameters[1]);
        const bool ok = ref.found && !ref.limit && !ref.unstorable && std::abs(gotRate - 0.7) <= 1e-6 && ref.ss <= 1e-24Q;
        mismatches += ok ? 0 : 1;
        out << "# check subnormal A: B " << number(gotRate) << ", SS " << number(ref.ss) << ' ' << (ok ? "ok" : "MISMATCH") << '\n';
    }
    // A limit: a single step at x = 0 is fitted exactly only by infinitely fast decay, which every finite rate misses.
    {
        Case c;
        c.x = linspace(0, 5, 6);
        c.y = {1, 0, 0, 0, 0, 0};
        const auto ref = reference(c);
        const bool ok = ref.found && ref.limit && ref.ss == 0;
        mismatches += ok ? 0 : 1;
        out << "# check fast-decay limit: SS " << number(ref.ss) << (ref.limit ? " (limit) " : " (rate) ") << (ok ? "ok" : "MISMATCH")
            << '\n';
    }
    return mismatches;
}

} // namespace

int main(int argc, char** argv)
{
    std::string study = "all";
    std::uint64_t seed = 426;
    std::string outPath;
    std::size_t limit = std::numeric_limits<std::size_t>::max();
    const auto usage = []
    {
        std::cerr << "usage: motrack_fit_study [--study users|edge|fixed|all] [--seed N] [--out FILE] [--limit N]\n";
        return 2;
    };
    const auto parse = [](std::string_view text, auto& value)
    {
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        return error == std::errc{} && end == text.data() + text.size();
    };
    if (argc % 2 == 0)
        return usage();
    for (int i = 1; i + 1 < argc; i += 2)
    {
        const std::string_view key = argv[i];
        const std::string_view value = argv[i + 1];
        bool valid = true;
        if (key == "--study")
        {
            study = value;
            valid = study == "all" || study == "users" || study == "edge" || study == "fixed";
        }
        else if (key == "--seed")
            valid = parse(value, seed);
        else if (key == "--out")
            outPath = value;
        else if (key == "--limit")
            valid = parse(value, limit);
        else
            valid = false;
        if (!valid)
            return usage();
    }
    std::ofstream file;
    if (!outPath.empty())
        file.open(std::filesystem::path(outPath)); // text-api: allowed (development tool; ASCII paths only)
    std::ostream& out = outPath.empty() ? std::cout : file;

    if (checkReference(out) != 0)
    {
        std::cerr << "The reference does not reproduce the 60-digit minima; no study is run.\n";
        return 1;
    }
    std::map<std::string, std::vector<Case>> studies;
    // Each study has its own stream, so adding a study does not change the data of another.
    if (study == "all" || study == "users")
    {
        Random random(seed * 1000 + 1);
        studies["users"] = usersValues(random);
    }
    if (study == "all" || study == "edge")
    {
        Random random(seed * 1000 + 2);
        studies["edge"] = edgeFits(random);
    }
    if (study == "all" || study == "fixed")
    {
        Random random(seed * 1000 + 3);
        studies["fixed"] = fixedValues(random);
    }
    for (auto& [name, cases] : studies)
    {
        std::map<std::string, int> counts;
        std::map<std::string_view, int> verdicts;
        for (std::size_t k = 0; k < cases.size() && k < limit; ++k)
        {
            auto& c = cases[k];
            std::optional<FitStatus> skipped;
            if (c.id.ends_with("/refit"))
            {
                // Refit from the parameters the scratch fit of the same data ended with. Without any, the line records
                // the scratch fit's status, so that every run lists every fit.
                auto function = motrack::science::builtInFit(motrack::science::BuiltInFit::Exponential);
                const auto first = motrack::science::fitCurve(function, c.x, c.y, {});
                if (first.parameters.size() == 3)
                    c.start = {first.parameters[0], first.parameters[1], first.parameters[2]};
                else
                    skipped = first.status;
            }
            const auto verdict = run(c, out, skipped);
            ++counts[std::string(statusName(verdict.status))];
            ++verdicts[verdict.name];
        }
        out << "# " << name << ": " << std::min(cases.size(), limit) << " fits, " << verdicts["wrong"] << " wrong";
        for (const auto& [status, count] : counts)
            out << ", " << status << ' ' << count;
        out << ", invalid " << verdicts["invalid"] << '\n';
    }
    return 0;
}
