# Curve fitting

`motrack_fit` (`src/science/fit/curve_fit.hpp`, `minimizers.hpp`) reproduces the curve fitting of Tracker's
Data Tool: the built-in fits, user-defined fits, fixed parameters, Autofit, manual fits, parameter
uncertainties, the uncertainty band, rms deviation and the status-bar R². It is a Qt-free kernel (slice K3
of the [full-port plan](migration-plan.md)); the Data Tool and Fit Builder views, persistence and the
binding of user expressions belong to slice I4. Everything is a port of OSP's
`org.opensourcephysics.tools.DatasetCurveFitter` and the numerics it calls (`HessianMinimize`,
`LevenbergMarquardt`, `PolynomialLeastSquareFit`, `LUPDecomposition`) at OSP `d56207b`, the source of the
Tracker 6.3.5 JAR. The current OSP `swingJS` branch differs only in Swing number fields and added `hashCode`
methods.

## Using the kernel

```cpp
using namespace motrack::science;
FitFunction gaussian = builtInFit(BuiltInFit::Gaussian);
FitOptions options;                       // Corrected dialect, Autofit, from scratch, nothing fixed
const FitResult fit = fitCurve(gaussian, x, y, options);
// fit.parameters, fit.uncertainties, fit.uncertaintyBand, fit.rmsDeviation, fit.correlation, fit.status
const auto text = formatUncertainParameter(fit.parameters[0], fit.uncertainties[0]); // e.g. "3.01 ± 0.02"
```

- `fitCurve` is a pure function of its arguments: deterministic, single-threaded, no shared state, no
  exceptions except from the model callback. Run it on a worker: a Damped Sine fit of 10 000 points takes
  tens of seconds. `FitOptions::cancelled` is called on the fitting thread every 4096 model evaluations
  and between uncertainty refits, so it must be safe to call while another thread requests cancellation
  (read an `std::atomic<bool>` or `std::stop_token`); a cancelled fit returns `FitStatus::Cancelled` with
  the input values.
- `x` and `y` are the raw paired columns, including missing values. A `FitFunction` owns its parameter
  values; the caller keeps them between fits (Tracker refits from the current values whenever the data
  change, `FitStart::FromCurrent`, and from scratch when a fit is selected or Autofit is switched on).
- A user-defined fit is a `FitFunction` with names, starting values, the expression text and a `FitModel`
  callback `f(x, parameters)`. Slice I4 implements the callback with the K1 expression engine (see
  [Binding](#binding-for-slice-i4)).
- `FitResult::method` and `status` say how the parameters were obtained; Tracker shows no such status, so
  I4 can add it as an explanation (for example when a fit was skipped or did not improve).

## Fits

The menu shows Line and Parabola first, then the rest by display name (`TRACKER_FIT_MENU_ORDER`, English).
Line is the default. Parameters are listed in order with their default values.

| Menu name (OSP name) | Expression | Parameters (defaults) | Method | Initial guess from scratch |
| --- | --- | --- | --- | --- |
| Line (`Poly1`) | `A*x+B` | A slope, B intercept (0, 0) | normal equations | none |
| Parabola (`Poly2`) | `A*x^2+B*x+C` | (0, 0, 0) | normal equations | none |
| Cubic (`Poly3`) | `A*x^3+B*x^2+C*x+D` | (0, 0, 0, 0) | normal equations | none |
| Gaussian | `A*exp(-(x-B)^2/(2*C^2))`; the division follows OSP's parser, which divides by 1.0e-128 instead of 0, so a zero width gives A at x = B and 0 elsewhere in both dialects ([#374](https://github.com/mgradwohl/MoTrack/issues/374)) | peak height 1, position 0, standard deviation 1 | Hessian, then LM | Jacquelin's integral regression |
| Exponential | `A*exp(B*x)+C` | magnitude 1, rate −1, offset 0 | Hessian, then LM | offset from three equally spaced points, rate and magnitude through the ends |
| Sine (`Sinusoid`) | `A*sin(B*x+C)+D` | amplitude 1, ω 1, phase 0, offset 0 | Hessian, then LM | offset and amplitude from the y range; ω and phase from zero crossings (Corrected: or counted with hysteresis, [#310](#sine-and-damped-sine-guess)) |
| Damped Sine (`DampedSine`) | `A*exp(E*x)*sin(B*x+C)+D` | 1, 1, 0, 0, rate 0 | Hessian, then LM | as Sine; E keeps its fallback value (0) |
| Power | `A*x^B` | coefficient 1, power 1 | Hessian, then LM | line through (ln x, ln y), needs x, y > 0 |
| Log | `A*ln(x)+B` | scale 1, offset 0 | Hessian, then LM | line through (ln x, y), needs x > 0 |

`polynomialFit(degree)` also provides the degree-4 and degree-5 `KnownPolynomial`s OSP supports (names A–F).
OSP's descriptions are kept as untranslated English strings, including three inaccurate ones
([#246](https://github.com/mgradwohl/MoTrack/issues/246)). Each model repeats SuryonoParser's operation
order; `x^2` is evaluated as `x*x`, which is what HotSpot's `Math.pow(x, 2.0)` returns.

## How Tracker fits

**Data.** Tracker fits the rows `Dataset.append` keeps, minus rows whose y is NaN. `append` drops rows with
NaN or infinite x or infinite y by compacting its arrays but keeps their length, so the last rows are counted
again ([#230](https://github.com/mgradwohl/MoTrack/issues/230)), and it keeps only the last 524 288 rows: `Dataset.defaultMaxPoints` (16 384)
times the `maxPointsMultiplier` of 32 that `Tracker.start` sets, a deliberate capacity limit
([#247](https://github.com/mgradwohl/MoTrack/issues/247)). There are no weights or error bars in a fit, and the Data Tool of 6.3.5 shows no residuals.

**Fixed parameters and from-scratch starts.** From scratch, the built-in heuristic replaces every free
parameter; polynomials and user fits keep their values. Fixed parameters keep their values; Tracker fits a
"test function" without them. With every parameter fixed (or none defined) nothing is fitted.

**Autofit.** A polynomial without fixed parameters is solved in closed form. Every other fit (including a
polynomial with a fixed coefficient, evaluated through its expression) is minimized when the number of free
parameters is between 1 and the number of points, and only when the function is defined at every point for
the starting values (otherwise the fit is skipped and Tracker warns "The function returns non-real values
over this range"). Tracker runs `HessianMinimize` (20 iterations, tolerance 1e−6); if the deviation then
exceeds the starting one it restores the start and runs `LevenbergMarquardt` from the Hessian's best point;
if that fails or is worse too, the starting values are kept (`FitStatus::NotImproved`). While minimizing, an
undefined (NaN) function value counts as 0, as OSP's `UserFunction` returns, and a NaN deviation never counts
as worse ([#307](https://github.com/mgradwohl/MoTrack/issues/307)). An infinite value is an ordinary value to
OSP: Log on data with x = 0 (`log/nonpositive-x`) minimizes from an infinite deviation and reports a fit with an
infinite rms and no warning ([#311](https://github.com/mgradwohl/MoTrack/issues/311)). The fitted function then
holds the *last parameter vector the objective
evaluated*, often one the minimizer rejected, and that vector's deviation decides whether the fit improved
([#306](https://github.com/mgradwohl/MoTrack/issues/306)); the Tracker dialect carries that state exactly.

**Minimizers.** `HessianMinimize` first makes five damped (factor 0.35) one-parameter Newton cycles, then full
Newton steps with central-difference Hessian and gradient (steps (|p|+1)/1e5), solved by LU decomposition
with partial pivoting, until the step length, or the step divided by |p|² + tolerance, falls to 1e−12. It
keeps the better of start and result and never a result containing NaN. `LevenbergMarquardt` adds λ to the
Hessian diagonal (λ = 0.001, ÷10 after an improvement, ×10 otherwise) and also stops once λ is no longer above
1e−6, that is after three accepted steps; it reports failure unless its last step met the tolerance. Allowing
more steps did not make the non-converging oracle cases (damped sine from its initial guess) converge, so
MoTrack keeps this behaviour in both dialects.
LU decomposition never fails for doubles; a singular system yields infinities or NaN.

**rms deviation and R².** "rms dev" is √(Σ deviation² / N), NaN without points or when Autofit is on with more
parameters than points. The status bar's "Correlation coefficient (R-squared)" is the squared Pearson
correlation of the data themselves, whatever the fit, and is undefined below three points or when x or y is
constant. A constant x or y also discards the uncertainties. Both come from K5, for exactly the points the fit used:
- **Tracker** uses `linearCorrelation`, the port of `doLinearRegression`, bit for bit. Its test for a constant uses a
  rounded mean, so it can miss one such as 0.1: R² is then near zero instead of undefined, and the uncertainties are
  kept. Its squares underflow for very small data, so it can also call data constant that varies (near 1e-170, for
  example), and overflow for very large data (near 1e170), which leaves R² undefined. Far from zero, its rounded mean
  costs digits: with both x and y near 1e12, the six digits that are shown can be wrong.
- **Corrected** uses `correctedLinearCorrelation` ([how it works](data-analysis-kernels.md#corrected-correlation),
  [#426](https://github.com/mgradwohl/MoTrack/issues/426)), as does the position plot. It finds x or y constant only
  when all its values are equal, with no tolerance. For ordinary data, it shows the same six digits as Tracker.
  **A Corrected fit also discards its uncertainties where only Tracker's test finds the data constant**, although R² is
  defined there, because they cannot be trusted for such data yet (#426, item 1). Data that differs only in its last
  bit can therefore show an R² but no uncertainties.

The fitter does not use `squaredCorrelation`, the Data Tool's status-bar value: that drops NaN y itself and answers
"undefined" for both fewer than three points and a constant ([#268](https://github.com/mgradwohl/MoTrack/issues/268)).

**Uncertainties.** χ² is calibrated so that its minimum equals N − free parameters (σ_y² = Σ deviation² /
(N − free)). For each free parameter, Tracker fixes it at p ± δ, refits the others from the best fit, and
takes σ = δ √(2 / Δ) with Δ = χ²(p − δ) + χ²(p + δ) − 2χ²_min (Bevington, eq. 8.13). δ starts at (|p|+1)/1e5
and is multiplied or divided by 10 (at most ten tries) until Δ lies in [0.001, 2]. For a model linear in its
parameters this is the exact least-squares standard error. A non-positive curvature gives 0 (shown without
an uncertainty), a fixed parameter NaN. Tracker shows none with Autofit off, with no more points than free
parameters, or (three or more points) for constant x or y. `FitResult::uncertaintyStatus` names these cases.
Corrected calculates those of most Exponential fits [in another way](#exponential-uncertainties).

**Band and display.** The shaded band is the envelope of the fit and, for each parameter with an uncertainty,
the curves at p − σ and p + σ. `formatUncertainParameter` reproduces the table text: σ rounded to one
significant digit (plus optional extra places) with the value at the same decimal place and a shared power of
ten, `(7.6 ± 0.4) E1`, using Java's `String.format` half-up rounding of `Double.toString` digits. The port
rounds the shortest round-trip digits (`std::to_chars`) and scales with `std::pow(10, n)`. JDK 17's
`Double.toString` sometimes prints one more digit than the shortest (fixed in JDK 19), so a value just at a
half-up boundary can, rarely, round differently; none of the 36 probes or the oracle's displayed values does.

## Dialects and deliberate differences

`FitDialect::Tracker` reproduces the reference; `FitDialect::Corrected` (the default) fixes the reproduced
defects below and otherwise runs the same algorithms. Neither dialect reproduces the text substitution, which
is a defect of how OSP builds functions rather than of the fit.

Corrected minimizes in four steps:

1. It keeps Newton's best vector.
2. It runs Levenberg-Marquardt from that vector unless Newton reached its tolerance with its last iterate
   kept and a lower deviation. A singular Hessian, for example, leaves Newton at the start. A rejected
   final iterate means the crude guess was kept, which is not a converged point.
3. Each Levenberg-Marquardt run stops after about three accepted steps, so Corrected restarts it from its
   best point while it keeps lowering the deviation without reaching its tolerance, at most 100 times. The
   damped-sine fits that Tracker abandons converge this way (`dampedsine/outlier`: deviation 0.393, where
   one run stops at 17.06).
4. It reports `Fitted` only for a vector that the minimizer reached within its tolerance and that it has
   then verified as a minimum in normalized units ([below](#verified-minimum)).

Otherwise Corrected keeps the start (`FitStatus::NotImproved`), or the lower values reached without
convergence or verification (`FitStatus::NotConverged`, such as a Gaussian fitted to a valley, whose best
width is unbounded). In both cases it estimates no uncertainty. An Exponential whose start the minimizers cannot improve
is checked like their results: if the start is already at the nearest minimum, such as a refit of a `Fitted` result or an
exact guess, and passes the checks below, it is `Fitted` (#426, maintainer decision of 2026-12-11). That includes B
fixed at 0, where the best A + C is the mean of y: it is `Fitted` without uncertainties for A and C, which only their sum
determines. The finite-difference derivatives (steps
(|p|+1)/1e5) still limit both dialects in valleys whose curvatures differ by more than about 10⁸.

**An Exponential with nothing fixed must also be better than the best straight line,** whatever the start. As B
approaches 0, the curve approaches that line, so the best exponential is never worse than it. Otherwise the result is
`NotConverged` or, if it did not improve on the start, `NotImproved`. **It can still be a real local minimum,** as from
a user's start near a second minimum, so for these fits `NotConverged` does not mean that a minimum was not reached.
This is a deliberate change from before #426, when such a fit was `Fitted`. In 400 generated data sets of 5 to 8
points, with whole numbers for y and a fit from the worse of two minima, all 400 were `Fitted` before and 226 are now.
The other 174 are 0.009 % to 10.2 % worse than the line. A fit that is better than the line need not be the best one.

**An Exponential with nothing fixed needs at least three different x, unless y is constant.** With fewer, the best
curve goes through the mean of y at each x, and almost every rate gives such a curve, so the data does not determine B.
With one x, A and C can have almost any value too. The result is `DegenerateData`, as for a polynomial with too few
different x: the given values stay, without uncertainties. This is a deliberate change from before #426, when these fits
could be `Fitted` with arbitrary values. For x = 0, 0, 1, 1 and y = 1, 2, 4, 5, the result was a level line at 3 with an
rms of 1.58, but the line through the means has 0.5. For x = 2, 2, 2, 2 and y = 1, 2, 3, 5, it was a curve through the
mean, with values that came only from the start.

| Tracker 6.3.5 | Corrected | Issue |
| --- | --- | --- |
| Fixed parameters and uncertainty refits replace the parameter's name in the expression text, so `c` in `cos`, or `E` after a fixed value written `1.0E-4`, corrupts the function (uncertainties ≈ 1e−16, fixed fits that do not move) | Values are passed to the model structurally in both dialects; `trackerSubstitutionCollisions()` reports where Tracker computes something else | [#240](https://github.com/mgradwohl/MoTrack/issues/240) |
| The band keeps the other parameters at their original values; with fixed parameters these are the values from before the fit | Band sets hold the refitted parameters | [#241](https://github.com/mgradwohl/MoTrack/issues/241) |
| Initial guesses sort through a TreeMap that keeps one y per x and leaves zero-padded arrays, and can be NaN (constant data, inverted Gaussian), which skips the fit | Every point sorted stably; a non-finite guess or failed inner line fit keeps the current values | [#242](https://github.com/mgradwohl/MoTrack/issues/242) |
| Sine and Damped Sine guess ω from every sign change about the mid-range, so noise on dense data adds crossings: 500 points of (0.8, 3, 0.4, −0.2) at amplitude SNR 10 end at B = 5.75, A = 0.06, rms 0.58, reported as fitted | Also counts crossings with hysteresis and starts from whichever guess has the lower defined starting deviation ([below](#sine-and-damped-sine-guess)); the same fit recovers (0.805, 3.001, 0.389, −0.204), rms 0.076 | [#310](https://github.com/mgradwohl/MoTrack/issues/310) |
| The Exponential guess keeps the offset below all the data and takes its margin from the range of x, so curves that rise and level off, and data with small y, are not fitted, even without noise; a wrong fit can show an uncertainty near zero | The guess searches the rate of both signs and solves for A and C ([below](#exponential-guess)); a fit that is worse than the straight line or than another rate is not `Fitted` | [#426](https://github.com/mgradwohl/MoTrack/issues/426), [osp#70](https://github.com/OpenSourcePhysics/osp/issues/70), [osp#71](https://github.com/OpenSourcePhysics/osp/issues/71) |
| Polynomial normal equations in powers of x: digits lost for offset or narrow x; arbitrary or NaN results for repeated x | Normal equations in x scaled to [−1, 1]; covariance in closed form; `DegenerateData` for fewer distinct x than coefficients | [#244](https://github.com/mgradwohl/MoTrack/issues/244) |
| The last vector each minimizer evaluated, often a rejected one, is kept and decides whether the fit improved, so a worse vector is reported or an improvement is reverted | Each minimizer's best vector is kept, with the Levenberg-Marquardt fallback described above | [#306](https://github.com/mgradwohl/MoTrack/issues/306) |
| An undefined model value counts as zero deviation and a NaN deviation as no worse, so a fit can end where the function is undefined on the data | A vector undefined at any valid point is rejected; a fit is never reported for an undefined function | [#307](https://github.com/mgradwohl/MoTrack/issues/307) |
| An infinite model value (log 0, an overflowing exp) is a value: the fit runs from an infinite deviation and reports an infinite rms without the non-real-values warning | ±∞ is undefined like NaN: such a start is `UndefinedAtStart` with the warning and an undefined (NaN) rms, and the minimizers reject such vectors. | [#311](https://github.com/mgradwohl/MoTrack/issues/311) |
| Finite model values whose squared deviations overflow (a start about 1e154 or more away from the data) sum to an infinite deviation: no vector compares as better, and the fit is reported as fitted with an infinite rms and no warning | While the plain sum overflows, deviations are divided by the largest one, which changes no comparison or minimum, so the minimizers can lower the deviation; the reported rms is computed from scaled deviations and stays finite (also where the squares underflow). The result is `Fitted` only as a [verified minimum](#verified-minimum), otherwise `NotConverged` without uncertainties: Line with B fixed reaches A = 2.0000 from 1e300, Exponential from (1e200, −0.3, 0.2) ends `NotConverged` | [#372](https://github.com/mgradwohl/MoTrack/issues/372), [#406](https://github.com/mgradwohl/MoTrack/issues/406) |
| Convergence, derivative steps and damping assume parameters and deviations of order one, so the Tracker dialect reports a fit far from any minimum, sometimes with an uncertainty, for a start or data many orders of magnitude from 1 | `Fitted` only for a minimum verified in [normalized units](#verified-minimum), from which the fit otherwise continues | [#406](https://github.com/mgradwohl/MoTrack/issues/406) |
| For polynomial data of about 1e154 or more χ² overflows: an infinite rms and no uncertainties | The closed-form standard errors sum squared residuals in units of the largest one where the plain squares overflow or underflow (the first Corrected port reported infinite ones as estimates); a standard error or band set that is still not finite is undetermined and not drawn | [#406](https://github.com/mgradwohl/MoTrack/issues/406) |
| A singular Newton step keeps the start as the fit, and an unconverged improvement is reported as a fit; any positive χ² curvature, rounding noise included, gives an uncertainty, also around a start that was not improved | Levenberg-Marquardt continues, restarting while it improves, and an improvement without convergence is `NotConverged`; σ is undetermined below a curvature of 0.001 after ten tries and for `NotImproved` or `NotConverged` | [#307](https://github.com/mgradwohl/MoTrack/issues/307) |
| NaN or infinite x and infinite y rows repeat the last rows; only the last 524 288 rows are fitted (a deliberate capacity limit) | Rows with any non-finite value are dropped; no row limit | [#230](https://github.com/mgradwohl/MoTrack/issues/230), [#247](https://github.com/mgradwohl/MoTrack/issues/247) |
| The band stays drawn when constant x or y discards the uncertainties | The band is dropped with them | — |
| The warning reflects the last deviation computed, often an uncertainty refit | It reflects the final parameters | — |

Tracker's fits also share their parameter arrays between Data Tool tabs, so the Damped Sine rate guess comes
from the session's last such fit ([#245](https://github.com/mgradwohl/MoTrack/issues/245)); the kernel takes
that value explicitly (`FitOptions::scratchFallback`, default 0). The Tracker dialect assumes a fresh Data
Tool where state matters: Log and Power fall back to a zero Line fit, and a skipped fit returns no
uncertainties instead of the previous fit's. Formatting returns nothing for non-finite values, where Java
prints `NaN ± 0`.

### Verified minimum

The minimizers' own tests assume parameters and deviations of order one
([#406](https://github.com/mgradwohl/MoTrack/issues/406)). A step below 1e−12 |p|² counts as converged, which
is any step at |p| = 1e20; every step is below the absolute 1e−12 for data of 1e−20; a derivative step of
1e−5 does not register in data of 1e13, so the start itself "converges"; and Levenberg-Marquardt's λ is
absolute. Line with B fixed on y ≈ 2x + 1 therefore ended, as `Fitted`, at A = 2.5e12 ± 5.6e11 from A = 1e20, at
1.16e199 from 1e200 and at the start for the same data times 1e13.

Corrected therefore repeats steps 1–3 in normalized units: each free parameter divided by its scale (the
larger of its magnitude and the distance, searched in decades from the derivative step, over which the
deviation doubles; |p| + 1 for a parameter that never doubles it, such as a frequency) and each deviation
divided by the largest one. Such a round is local: it moves no parameter further than 100 scale units, so a
lower vector in a distant valley is not taken for a descent. A vector is a minimum when

- its sum of squared deviations is within 1e−12 Σy², the resolution of the data (nothing is materially
  lower), or
- the minimization that produced it reached its step tolerance, a round started from it lowers the sum of
  squares by no more than 1e−6 of its value (a parameter is then within 0.001 √(N − free) standard errors of
  least squares), and the deviations are resolved: where setting a parameter to zero or doubling it raises
  them more than 1e13 times, the model's terms cancel to within about 500 rounding errors (`A*exp(B*x)+C`
  with B = 1e−17 and C = −A) and rounding decides every comparison.

Otherwise the round's result replaces the vector and the next round judges it, at most 24 times; a linear
parameter 300 orders of magnitude from its minimum needs 16, each gaining about 20. A start that steps 1–3
could not improve gets the same rounds, while an improvement that stopped short of its tolerance stays
`NotConverged`. A vector that passes the first round is returned bit for bit, so a fit that was a minimum is
unchanged; the round costs about as much as one refit of the uncertainty estimate (4–8 % of an Exponential
fit with its uncertainties). `Fitted` means a local minimum: from a start many orders away a fit with several
coupled parameters can still end in another valley or at `NotConverged`. **A deviation that keeps falling towards a
limit at infinity** can pass the test partway along, because each round lowers it by less than 1e−6: `a*exp(b*x)+c`
entered as a user function on 2,000 almost straight points was `Fitted` with A and C near ±600,000 and a sum of
squares 0.5 % above the limit, the line ([#516](https://github.com/mgradwohl/MoTrack/issues/516)). The built-in
Exponential compares itself with the line instead.

Each round is bounded like the fit itself (one Newton run of 20 iterations and at most 100
Levenberg-Marquardt runs of 20, each iteration 2m² + 3m + 1 evaluations of the deviation for m free
parameters) plus at most 630 evaluations per parameter for its scale, so the main fit can evaluate the
deviation about 25 times as often as before in the worst case; the cancellation callback is polled throughout. Such
a case takes seconds: 2.6 to 5.9 s for 2,000 points of a user model without a finite minimum, against 0.4 s
before, so fits run off the GUI thread.

The uncertainty estimate still takes its first step ((|p|+1)/1e5) and its refits in the minimizers' units. It
is exact for a model that is linear in its parameters, undetermined where χ² overflows or underflows
(deviations beyond about 1e±150), and for a nonlinear model with parameters many orders below 1 (data of
1e−20) it can be off by a factor of a few.

### Sine and Damped Sine guess

From scratch, Corrected computes Tracker's Sine and Damped Sine guess and a second one whose crossings count
only when the data pass from beyond ±0.3 of the half range about the mid-range to beyond the other
side, each located at the mean of the sign changes in between. It starts from the second guess only when that finds
at least two crossings and its starting deviation, with any fixed parameters, is defined and strictly lower. Tracker's
count is right for clean data and the only usable one when swings stay inside the band: below about three samples per
period, or once a damped envelope falls by about 63 % per period. Comparing the two starts costs two evaluations of
the model on the data; fitting from both would double the fit time. The band is a fraction of the range-based
amplitude, not a noise estimate, so the guess still fails on dense data at low signal-to-noise ratios (an independent
simulation at amplitude SNR 5 found 93 % of guesses in the basin of the true frequency at 2 000 points and 54 % at
10 000; at SNR 3, 9 % at 2 000), a trend of four amplitudes across the range defeats both guesses, and near one period
in the range the frequency can come out halved.

### Exponential guess

From scratch, Corrected does not use Tracker's guess for A·e^(Bx) + C, which misses two kinds of common data: curves
that level off from below, such as a speed that approaches terminal velocity, and curves with small y
([osp#71](https://github.com/OpenSourcePhysics/osp/issues/71) and
[osp#70](https://github.com/OpenSourcePhysics/osp/issues/70)):

- **The search:** for a given rate B, the best A and C are a linear least-squares problem, so only the rate has to
  be searched. The guess tries rates of both signs from 0.001 divided by the range of x, each 1.35 times the one
  before, and the rate through Tracker's three points. **It goes up to 37 divided by a gap between different x:** the
  last one for growth, and the first one for decay. At faster rates, nothing is left of the exponential at any point
  but those at that end, so the deviation stays the same in doubles. It then refines the best rate with 60
  golden-section steps, to about 3e-13 of its value. If the best rate is at the slow end, it refines from 0 to just
  beyond that end, on both sides. The units of x and y do not matter to the guess, apart from rounding. They can
  matter to the minimizers (see below).
- **The choice:** the rates are compared by their deviations with A and C before these are rounded. Of the rates
  whose sums of squares are within 1e-6 of the smallest one, or within the rounding of y, it keeps the one whose
  stored parameters fit best. At slow rates, it also adjusts C for the rounding of A, unless C is fixed.
- **Fixed parameters** keep their values, and only the others are searched or solved for.
- **The deviation of a rate** leaves out the part that comes from the rounding of the means and of the scale, where
  A and C are both free. That rounding grows with the number of points and depends on their order.
- **After the fit,** if nothing is fixed, the result must be better than the straight line (see above). No rate near
  the result may be clearly better, and from scratch, no rate that the guess tried either. From the user's values,
  only the nearby rates are compared, so a local minimum can still pass this check.
- **From the user's values with B free, the start chooses between minima** (whatever is fixed): where the best rms
  falls from the start's rate, without a rise, to a minimum that is clearly lower than the one the minimizers reached,
  the fit ends there instead. The minimizers can step over a rise into another valley
  ([#501](https://github.com/mgradwohl/MoTrack/issues/501): A fixed, a start next to the best minimum, a result with
  4.5 times its sum of squares). A better minimum that they reach stays, and the checks above and below still decide
  whether the result is `Fitted`. A start in the valley of a worse minimum can therefore end there.
- **Very fast growth or decay has a limit:** a jump, where only the points at the last or the first x leave a level.
  Where that is the best fit, as for y = 2, 2, 2, 2, 2, 10, **the data have no best rate:** the faster it is, the
  better. If the limit fits every point apart from rounding, the result is `DegenerateData`, and the given values
  stay, without uncertainties. From scratch, or with A or C fixed, a result that is not better than both limits by
  more than rounding is not `Fitted`. **From the user's values with nothing fixed, a real minimum stays,** also if a
  jump fits better, for example because of one bad point at an end. It must still be better than the straight line.
  The result is only refused if the rms never rises on the way to the fastest rate. That search takes steps of at
  most 10 % and ignores rises below 1e-9 of the rms, so it can miss a minimum that is narrower or shallower. A fixed
  A is the value of the exponential at x = 0, so growth then has a limit only if no x is above 0, and decay only if
  none is below 0. If B is fixed, or A is fixed at 0, there is no limit to compare with.
- **Constant y** has an exact answer, A = 0 and C = y, which is the start from scratch. If nothing is fixed and the
  start has no deviation at any point, also the user's, the result is exactly that start, and it is `Fitted`. **No
  deviation can also be the luck of rounding,** for constant y when a huge A and C nearly cancel and B is tiny. So
  where |B·x| is at most 0.5, the curve must also be y apart from rounding when it is calculated with `expm1`. For
  other data, the checks above decide.

Known limits of the fit:

- **x far from 0:** A is the value of the exponential part at x = 0. Far from there it can be huge and nearly cancel
  with C, and then A and C cannot be stored closely enough, or not at all: with x near 1000, for |B| above about
  0.71. The fit can then be `NotConverged` or `NotImproved`, although the data has a good curve. **Measure x from
  its first value instead,** for example by starting the time at 0. B and C stay the same, and A is the value at the
  first point. **MoTrack does not shift x by itself,** because that would change what A means. In one of 12,900
  recorded lines, with x from 1,000,000 to 1,000,003, a curve 1e-6 of the rms worse than the line was still
  `Fitted`.
- **User's starts with a large offset in y:** with an offset of 100,000 or more, and y that changed by 0.3 to 71,
  the minimizers often stopped before the minimum in tests. The likely cause is that they compare their steps with
  the size of all parameters together ([#406](https://github.com/mgradwohl/MoTrack/issues/406)). This has not been
  confirmed. The result is then `NotConverged`. Fits from scratch have this problem much less, because their start
  is already close to the best curve. **Subtract a constant from y, or fit from scratch.** Of 2,160 generated fits
  from users' values, 720 had an offset of 100,000 or 1,000,000. Of those, 129 were `Fitted`. The error of B was
  above its uncertainty in 1 of them (2.7 times), with noise of 1e-5. Before the search started with smaller steps,
  it was above in 45 of 269, by up to 17 times.
- **A large range of x, from scratch:** the steps for the derivatives are at least 1e-5, and B is small where x
  covers a large range, so the minimizers cannot improve on the guess
  ([#406](https://github.com/mgradwohl/MoTrack/issues/406)). Before 2026-12-11 such fits were `NotImproved` even where
  the guess was right. Now a guess at the minimum is `Fitted`, as in the tests with x over a range of 2.4 million or in
  units up to 1e300. A guess that is not at the minimum still stays `NotImproved`. **Use a larger unit for x, such as seconds
  instead of milliseconds.**
- **A flat valley, from the user's values:** the rms may be up to 1e-6 above its lowest value nearby, and the search
  can miss a lower value. Of 9,899 `Fitted` results from starts towards a jump, 12 were found away from their
  minimum, and B was 1.3 to 2.1 times as large as there in 5 of them. (The check cannot see a result that is less
  than about 1 % away.) All 12 show no uncertainties for A and B, but their status does not show the problem. For
  C, 7 show none, and in the other 5 it is 0.96 to 0.99 of the uncertainty at the minimum.
- **With A or C fixed,** a user's real minimum is refused if a jump fits better, because there is no search for nearby
  rates.
- **Exact data with y in the millions or above** were `NotImproved` before 2026-12-11, although the guess was right
  to within rounding. This was seen with fast-growing curves, and not in 2,000 sets with noise
  ([#406](https://github.com/mgradwohl/MoTrack/issues/406)). Such a guess is now `Fitted` if it is at the minimum; these
  data have not been tested again.
- **A fit can be a local minimum.** Neither check proves that a fit is the best one.

### Exponential uncertainties

**With nothing fixed, or only B or only C fixed, Corrected calculates the uncertainties of an Exponential without
refits.** They come from the second derivatives of the sum of squares, with the terms of the deviations, and are
converted to A at x = 0, B and C. The other combinations still use refits, as for other fits. Refits failed often:
the minimizers cannot move a tiny or huge A well, as in a clip that starts at 20 s, where σ(B) was 157 times too
small. In 6,000 generated fits with x from −30 to 60 and much or little noise, σ(A) was more than 10 times wrong
in 1,228 fits, σ(B) in 645 and σ(C) in 211 before this change. After it, none was more than 5 % from a separate
calculation, and neither was any in 6,000 new fits. In 20 test cases, all are within 1e-4 of the second difference
of the profile of the sum of squares, calculated with 50 digits.

- **Exact data show no uncertainties and no band.** If the rms is at most ε times the largest |y| plus 8 ε times the
  range of y, it only measures rounding. The rounding of a huge A and C is not included, because it could hide real
  noise.
- **The data must give the rate an upper limit.** Otherwise A and B show no uncertainties, and there is no band. C
  keeps its own, and the status does not change. F compares the fit with the better of the limits of infinitely fast
  growth and decay: F = (n − p) · (rms²(limit) / rms²(fit) − 1) for n points and p free parameters. If the true curve
  is a jump, about half of the data have no better finite rate. In the others, F is about F(1, n − p), so the chance
  of F or more is the one-sided tail of Student's t at √F. Above 2.275 % (one-sided 2 σ), the data do not determine
  B. Noise that is not normal changes this: in simulations of a jump, B had an uncertainty in 2.8 to 3.6 % of the
  data with Laplace noise, and in 0 to 2.4 % with uniform noise.
- **The band still needs a refit for each of its curves,** one for each free parameter plus and minus its
  uncertainty. If a refit could still lower the sum of squares by more than 2 % of the variance, there is no band.
  All 9,990 curves that were shown in a test were within 2 % of a separate search. **But the band is often missing
  far from x = 0:** of the fits that show σ(B), 390 of 400 had one with x from 0, 259 of 400 from 10, and 150 of
  399 from 20.

Known limits of the uncertainties
([#465](https://github.com/mgradwohl/MoTrack/issues/465), required before I4 shows them):

- **A symmetric range describes B well, but not always A and C.** Do not read their uncertainty as a 68 % range.
- **Almost straight data:** where noise hides the bend, the data determine the slope A·B, but hardly B. A is about
  that slope divided by B, so it can be far off. In the worst case that was simulated (B · range 0.05, noise of 2 %
  of the change in y, 10 points), A was more than 3 uncertainties off in 32 % of the data, and C about as often.
  With 31 and 100 points, it was 23 % and 11 %. B was within 3 uncertainties in 97.3 % or more, also for true
  lines. If the range of B includes 0 or almost does, the size of A and C is not known. **A cutoff does not help:**
  it hides many wrong values, but most of those that it still shows are wrong.
- **x far from 0:** in the 6,000 new fits with x from −30 to 60, the true value was within 1, 2 and 3 uncertainties
  in 66.7, 94.5 and 99.3 % of the fits that show them for B, 66.7, 90.9 and 96.3 % for C, and only 67.3, 83.1 and
  87.1 % for A. With |B| times the length at least 1, it was 67.2, 84.6 and 88.7 % for A, but 66.7, 94.5 and
  98.9 % for ln |A| with σ(A) / |A|. So σ(A) has the right size there, and the range of A should be lopsided.
  **Measuring x from its first value avoids most of this.**
- **Data without any change, and weak jumps:** the test above is made for a clear jump, and it does not allow for the
  search of the rate. So A and B can have an uncertainty although the data do not determine them. For normal noise
  alone, that was so in 1.1 ± 0.2, 1.5 ± 0.3 and 4.0 ± 0.4 % of the data with 6, 10 and 31 points, 6.8 ± 0.2 % with
  100, 9.3 ± 0.6 % with 300, 11.9 ± 0.7 % with 1,000 and 12.6 ± 0.7 % with 3,000 (± one standard error). **The share
  grows with the number of points.** With a jump at the first point, which has no rate either, these are the shares
  for jumps of 1, 2, 3 and 4 times the noise (standard errors 0.3 to 0.7 %):

  | Points | 1 | 2 | 3 | 4 |
  | --- | --- | --- | --- | --- |
  | 31 | 4.2 % | 3.9 % | 3.1 % | 2.9 % |
  | 100 | 6.1 % | 5.2 % | 3.4 % | 3.0 % |
  | 300 | 8.0 % | 6.6 % | 3.8 % | 3.1 % |
  | 1,000 | 10.5 % | 6.3 % | 3.9 % | 2.9 % |
- **A fixed value is taken as exact.** The uncertainties of the others do not include an error in it.
- **Only A fixed:** with x from −30 to 60, σ(B) and σ(C) agree with a separate calculation, but the true values are
  within 3 uncertainties in only 95 % of the fits. The reason is not known.

## Kernel oracle

[`tools/reference/FitOracle.java`](../tools/reference/FitOracle.java) runs OSP's real `DatasetCurveFitter.fit`
headless with the pinned JAR. The fitter is a Swing panel whose constructor needs the Fit Builder dialog, so
the oracle allocates it without a constructor and installs the plain objects `fit()` uses (the real
`Dataset`, default fits, minimizers, drawer and parameter table, and a tab whose plot ignores messages);
every decision is OSP's own code. Like `Tracker.start`, it sets `Dataset.maxPointsMultiplier` to 32. It records
[`tests/science/fit-reference.json`](../tests/science/fit-reference.json):

- 161 cases: for every built-in fit exact data, noisy data, an outlier, shuffled order, repeated x, exactly as
  many points as parameters and one fewer, a fixed parameter, a refit from current values, a manual fit and
  four seeded random data sets; missing and infinite values, the 524 288-row limit (evaluated with Autofit
  off), constant and repeated data, undefined starting values, negative fixed values, two fixed cubic
  coefficients, offset x, the substitution defects with the intended fit computed from renamed parameters,
  and user-defined fits (`m*x+b`, `A*(1-exp(-x/T))`, a Lorentzian from two starts, one of which falls back to
  a converging Levenberg-Marquardt, `a*cos(b*x)+c`, a parameterless function, one undefined at the start);
- 14 direct minimizer runs on arithmetic objectives (Rosenbrock, a bowl, a singular flat valley, a quartic,
  an objective that becomes NaN) and 36 formatting probes.

Each case stores the inputs, Java's parameters, uncertainties, band, the refitted band OSP computes before
overwriting it, rms, R², the warning flag, the display text, which minimizer produced the result, the vector
and deviation the minimization started from, and whether the fit is *tied* (ended at its starting deviation,
to 1e−12). 76 cases
also carry an independent expectation computed without OSP: synthetic parameters for exact data, exact
80-digit least squares and standard errors for models linear in their parameters, and a Gauss-Newton minimum
with linearized standard errors for the others. Data and expectations use `StrictMath` (fdlibm), so every JVM
generates identical inputs; only the fits run through OSP's `Math` calls.

### Tolerances

`CurveFitReference.*` in `motrack_tests` checks the Tracker dialect against Java, Java and the Corrected
dialect against the independent expectations, the corrected band against OSP's refits, and the minimizers
and formatting bit for bit. `python tools/corpus.py fit-oracle --java <jdk>/bin/java` regenerates the
fixture with Java in a temporary home and applies the same rules; CI runs it with x86-64 Java on Linux and
with arm64 Java, whose `Math` functions are fdlibm, on macOS. `--record` rewrites it.

- **Exact** (Line, Parabola, `m*x+b`, the Lorentzian, minimizers): only + − × ÷ and √ (`x^2` is `x*x`), so
  results, including the Levenberg-Marquardt path of `user-lorentz/levenberg-marquardt`, are bitwise identical.
- **Polynomial** (Cubic): closed-form coefficients are bitwise; the uncertainty refits evaluate x³ with `pow`.
- **Transcendental** (everything using `exp`, `sin`, `cos`, `ln`, `pow`): Java's `Math` functions differ from
  each C++ library in the last bit, and the finite-difference Hessian amplifies that by about 1e6 per Newton
  step before the 1e−12 step tolerance stops it. Parameters and rms must agree within 1e−7 relative + 1e−9,
  uncertainties and band within 1e−4 relative + 1e−9 (second differences of χ², refitted). Measured on
  Windows (MSVC STL) the largest differences were 3.1e−12 for parameters and 3.7e−4 relative for the
  rounding-level uncertainties of exact data, which the absolute term covers; Linux (glibc) and macOS agree
  within the same bounds outside the chaotic cases. The main-fit path must match too, except for the 11 tied
  fits: from a start already at the minimum (Log's line-fit guess, or exact data) Newton's result, the
  Levenberg-Marquardt fallback and the restored start differ in the last bits, so any of them may reach the
  compared values.
- **Starts.** The starting vector and deviation compare bitwise for exact fits and within the parameter
  tolerance otherwise; `TrackerScratchGuessesMatchJava` checks every from-scratch guess (Sinusoid's, which is
  arithmetic, bitwise). Any fit reported as `Fitted` must end at or below Java's starting deviation.
- **Sensitivity.** The oracle reruns each such case with every y moved by one ulp. Where a quantity moves,
  the tolerance grows to 100 times that movement; a quantity that moves by more than 1e−3 is decided by last
  bits (uncertainties around a non-minimum, for example) and is not compared. Of the 101 such cases, 2 skip
  parameters and 2 skip uncertainties.
- **Chaotic** (11 cases): where Tracker's Newton iteration diverged (its result is more than 1e−6 relative,
  plus 1e−12 Σy², worse than the start) the outcome of the three-step Levenberg-Marquardt fallback depends on
  last bits: `dampedsine/shuffled` converges with HotSpot's `exp`/`sin` and fails with glibc's and Apple's.
  The oracle marks such cases automatically, and the overflowing default start of `A*(1-exp(-x/T))` by hand.
  Another JVM may classify a transcendental case as chaotic or the reverse (`dampedsine/outlier` with fdlibm),
  so the regeneration check then applies the chaotic rule. Data handling always compares, and parameters
  compare (within the transcendental tolerance) when the port took Java's path.

Independent expectations use 1e−6 relative (1e−7 absolute) for synthetic parameters, 1e−6 (1e−8) for least
squares, 1e−4 for linear standard errors and 5 % for nonlinear ones, which the curvature method estimates at a
finite δ rather than by linearization. Chaotic cases carry no expectation, nor do the damped-sine outlier and
fixed-offset fits, which do not converge from Tracker's own initial guess.

## Exponential studies

The oracle covers a few cases of each fit. Changes to how the Corrected dialect fits `A*exp(B*x)+C`
([#426](https://github.com/mgradwohl/MoTrack/issues/426)) are also checked on thousands of seeded data sets by
[`tools/fit_study/fit_study.cpp`](../tools/fit_study/fit_study.cpp), a development tool outside the default
build and coverage. It fits through the public `fitCurve` and needs GCC's libquadmath:

```bash
cmake --preset release -B build/study -DMOTRACK_BUILD_FIT_STUDY=ON
cmake --build build/study --target motrack_fit_study
build/study/motrack_fit_study --out main.tsv      # options: --study users|edge|fixed|all, --seed N, --limit N
```

- **Studies** (seed 426 by default):
  - *users* (2,160 fits): users' values over y offsets up to 10⁹, rates, amplitudes, sizes, noise and missing
    rows.
  - *edge* (1,120): almost level lines with three decimals at x offsets up to 10⁵, and curves at x offsets from
    −300 to 1000, each fitted from scratch and refitted from that result.
  - *fixed* (3,600): every mask of fixed parameters with right and wrong fixed values, from scratch and from a
    user's start, x from 0 or 15, in three units.
- **Reference.** Each fit is compared with its own minimum in binary128. For each rate the free A and C have a closed
  form. The rate is searched on a logarithmic grid of |B|·range from 10⁻¹¹ to 10⁴ on both sides, refined by golden
  section, and the limits of infinitely fast growth or decay are included. Only points that double parameters can
  reach count: exp(B·x) may not overflow a double at any x, and A must be a finite double that does not round to 0
  (subnormal values count).
  Where the binary128 minimum lies beyond that, as for almost level lines far from x = 0, the reference is the best
  point on that boundary, so both runs may get such fits wrong, and only the rule against ending further from the
  minimum compares them. If the best point is on that edge, and a point beyond it is lower by more than the rule
  below allows, the reference is marked `unstorable`: no double fit is at a minimum there, as for a limit. The tool
  first checks that it reproduces two minima computed with 60 digits, an exact fit with A, B and C free, and a
  fast-decay limit.
- **Wrong** means reported as `Fitted` while the sum of squares exceeds the minimum's by more than both of these:
  1 % of the residual variance at the minimum, SS<sub>min</sub>/(n − free parameters), and an amount whose root mean
  square is 10⁻⁶ of the range of y. A `Fitted` curve that isn't finite is wrong too. A fit that the tool can't judge,
  because of data that isn't finite or no finite minimum, is `invalid`.

[`tools/fit_study/compare.py`](../tools/fit_study/compare.py) matches two runs fit by fit and exits with 1 when the
second run:

- gets a fit wrong that the first doesn't;
- refuses a fit that the first gets right, unless only a limit, and no finite rate, is the minimum, or the reference
  is `unstorable`;
- ends a fit that both get wrong further from the minimum by more than the rule allows.

It also fails when the comparison is not valid:

- a fit is in only one run;
- a fit's data differ between the runs;
- a run didn't finish;
- either run has an `invalid` fit.

Run both with the same options on the same platform and toolchain: the data use the C library's `exp`, `log`, `sin`
and `cos`.

## Binding for slice I4

- **User fits.** Compile the Fit Builder expression with K1 over the variables `{x, parameters…}` (after
  `UserFunction`'s space removal and name padding) and evaluate it in the `FitModel`, returning NaN for an
  undefined value; the fitter applies OSP's NaN-as-0 rule (Tracker) or rejects the vector (Corrected, which
  treats ±∞ the same way). The expression dialect (K1 `Corrected` or `Tracker`) decides operator precedence;
  K3 does not depend on it. Clones of the built-in polynomials stay
  `KnownPolynomial`s (closed form) under their own names. Tracker's Fit Builder rejects an expression with a
  `+` exponent literal (`plusExponentSign`, [#215](https://github.com/mgradwohl/MoTrack/issues/215)) and fits
  the constant 0. The kernel fits the expression as written (`CurveFit.UserFitWithAPlusExponentLiteral`); I4
  warns when it opens such a Tracker fit and writes `trackerText()`.
- **State.** Keep each tab's fits, fixed flags, Autofit and the scratch fallback per tab
  ([#245](https://github.com/mgradwohl/MoTrack/issues/245)); refit from current values when data change and
  from scratch on selection or when Autofit is switched on; clear uncertainties when a fit is skipped.
- **Warnings.** Show Tracker's "non-real values" warning from `nonRealValues`, `trackerSubstitutionCollisions()`
  for an opened experiment, and that rows outside the fit selection or with missing values are not fitted.
  Explain `FitStatus::NotImproved` (the start was kept because no defined parameters lowered the
  deviation) and `FitStatus::NotConverged` (lower values, but not a minimum, so no uncertainties). For an
  Exponential, there are three other reasons to show instead, because the values can be a minimum: **a straight line
  fits better**, **a jump at one end fits as well** or better, and **another rate fits better**. For
  `FitStatus::DegenerateData`, say whether there are **too few different x**, or an Exponential's **data is on a
  straight line** or is **a jump at one end**. Where an Exponential is `Fitted` without uncertainties, say why: the
  data are **exact apart from rounding**, or **give no upper limit for the size of B**. The fit result has to report
  these reasons, because the status alone does not show them. It does not do that yet.
- **Uncertainties of an Exponential:** [#465](https://github.com/mgradwohl/MoTrack/issues/465) must be solved first.
  Until then, do not show σ(A) or σ(B), and do not present σ(C) as a 68 % range. Say that a fixed value is taken as
  exact.
- **Threads.** Run fits on a worker and cancel through an atomic flag or `std::stop_token` read by
  `FitOptions::cancelled`; discard a result whose inputs changed meanwhile.
- **Display.** Use `formatUncertainParameter` with the locale's decimal separator, "rms dev" with pattern
  `0.000E0`, translated fit names and descriptions, and draw the band from `uncertaintyBand`.
