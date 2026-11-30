"""Writes correlation_reference.hpp: paired values and their exact squared Pearson correlation (#426).

The expected values come from exact rational and integer arithmetic on the same doubles, rounded once at the end. They
use no MoTrack or Tracker code, so a formula that is wrong the same way twice cannot pass. Only `random.random()` is
used for random values, because Python guarantees its sequence for a seed.

Usage: python correlation_reference.py            writes the header next to this file
       python correlation_reference.py --check    exits with 1 when the header differs from what this would write
"""

from fractions import Fraction
import math
from pathlib import Path
import random
import sys

HEADER = Path(__file__).with_name("correlation_reference.hpp")
LARGEST = 1.7976931348623157e308
SMALLEST = 5e-324
LONG_LENGTHS = (1_000, 30_000, 1_000_000)


def exact(x, y):
    """(The correlation, rounded once, or None where it is undefined; whether x or y is constant.)"""
    if len(x) < 3:
        return None, False
    x, y = [Fraction(value) for value in x], [Fraction(value) for value in y]
    n = len(x)
    xx = n * sum(value * value for value in x) - sum(x) ** 2
    yy = n * sum(value * value for value in y) - sum(y) ** 2
    if xx == 0 or yy == 0:
        return None, True
    xy = n * sum(a * b for a, b in zip(x, y)) - sum(x) * sum(y)
    return float(xy * xy / (xx * yy)), False


def exact_integers(x, y):
    """The correlation of two columns of integers, rounded once. A common factor of either column does not change it."""
    n = len(x)
    sum_x, sum_y = sum(x), sum(y)
    xx = n * sum(value * value for value in x) - sum_x * sum_x
    yy = n * sum(value * value for value in y) - sum_y * sum_y
    xy = n * sum(a * b for a, b in zip(x, y)) - sum_x * sum_y
    return float(Fraction(xy * xy, xx * yy))


def replaced(values, at, value):
    changed = list(values)
    changed[at] = value
    return changed


def short_cases():
    """(Name, x, y) of every short case. A name's first word is its group."""
    rng = random.Random(426)

    def noise(size):
        return size * (rng.random() + rng.random() - 1)

    def noisy_line(n, size):
        slope = noise(5)
        return [i / 30 for i in range(n)], [1.25 + slope * i / 30 + noise(size) for i in range(n)]

    for n in (3, 4, 10, 30):
        for size in (1e-3, 0.1, 5.0):
            yield f"ordinary line, {n} points, noise {size}", *noisy_line(n, size)
    for n in (5, 10, 40):
        for number in (1, 2):
            yield f"uncorrelated, {n} points, set {number}", [i / 30 for i in range(n)], [noise(1) for _ in range(n)]
    for n, bit in ((5, 30), (11, 40), (41, 45), (41, 51)):
        x = [float(i - n // 2) for i in range(n)]
        y = [value * value * 0.1 + 3.3 for value in x]
        y[-1] *= 1 + 2.0**-bit
        yield f"cancelling, {n} points, changed by 2^-{bit}", x, y
    for offset in (1e6, 1e9, 1e12):
        x, y = noisy_line(20, 0.5)
        yield f"offset of {offset:g} on both axes", [offset + value for value in x], [offset + value for value in y]
    x, y = noisy_line(12, 1.0)
    for power_x, power_y in ((560, 0), (0, 560), (560, 560), (-560, 0), (0, -560), (-560, -560), (560, -560), (-1000, 900)):
        yield (f"scaled by 2^{power_x} and 2^{power_y}", [math.ldexp(value, power_x) for value in x],
               [math.ldexp(value, power_y) for value in y])
    x, y = [1.0, 2.0, 3.0, 4.0, 5.0], [2.0, 1.0, 4.0, 3.0, 7.0]
    for size_x, size_y in ((1e170, 1.0), (1.0, 1e170), (1e-170, 1.0), (1.0, 1e-170), (1e170, 1e170), (1e-170, 1e-170),
                           (1e170, 1e-170)):
        yield f"sizes {size_x:g} and {size_y:g}", [value * size_x for value in x], [value * size_y for value in y]
    yield "extreme: opposite signs near the largest double", [1.0, 2.0, 3.0], [LARGEST, -LARGEST, LARGEST / 2]
    yield "extreme: near the largest double on both axes", [LARGEST, LARGEST / 2, -LARGEST], [LARGEST, LARGEST / 4, -LARGEST]
    yield "extreme: subnormal y", [1.0, 2.0, 3.0], [SMALLEST, 2 * SMALLEST, 4 * SMALLEST]
    yield "extreme: subnormal x and y", [SMALLEST, 2 * SMALLEST, 3 * SMALLEST], [SMALLEST, 5 * SMALLEST, 2 * SMALLEST]
    for small in (1.0, 1e-300, SMALLEST):
        yield (f"extreme: one largest double, the others about {small:g}", [1.0, 2.0, 3.0, 4.0, 5.0],
               [2 * small, small, LARGEST, -small, 3 * small])
    yield "extreme: the largest double first", [1.0, 2.0, 3.0, 4.0], [LARGEST, 1.0, 2.0, 5.0]
    for value in (0.1, 1.0, 123.456, 1e9, 1e170, 1e-170, 1e-310):
        for n in (3, 12):
            y = [value] * n
            y[n // 3] = math.nextafter(value, math.inf)
            yield f"last bit of one of {n} values of {value:g}", [float(i) for i in range(n)], y
    for value in (0.1, 0.3, 1 / 3, 9.81, 1e-170, 1e170, SMALLEST):
        for n in (3, 10, 47):
            yield f"constant y of {value:g}, {n} points", [i / 30 for i in range(n)], [value] * n
    yield "constant x", [0.1] * 6, [1.0, 4.0, 2.0, 8.0, 5.0, 7.0]
    yield "constant y of both zeros", [1.0, 2.0, 3.0, 4.0], [0.0, -0.0, 0.0, -0.0]
    yield "zero correlation", [-1.0, 0.0, 1.0], [1.0, 0.0, 1.0]
    for n in (3, 10, 31):
        x = [i / 30 for i in range(n)]
        for slope, start in ((1.0, 0.0), (-0.1, 0.1), (1 / 3, 250.5)):
            yield f"perfect line, {n} points, slope {slope:.3g}", x, [start + slope * value for value in x]
    # One value far from the others. When it is the first one, which is subtracted from all, every difference is large.
    for n in (10, 40):
        x, y = noisy_line(n, 0.5)
        far_x, far_y = [1e12 + value for value in x], [1e12 + value for value in y]
        for where, at in (("first", 0), ("last", n - 1)):
            for distance in (1e3, 1e9, 1e15):
                yield f"outlier: {where} x {distance:g} away, {n} points", replaced(x, at, distance), y
            yield f"outlier: {where} y 1e+12 away, {n} points", x, replaced(y, at, 1e12)
            yield f"outlier: {where} x and y 1e+09 away, {n} points", replaced(x, at, 1e9), replaced(y, at, -1e9)
            yield f"outlier: {where} x and y 0, others near 1e+12, {n} points", replaced(far_x, at, 0.0), replaced(far_y, at, 0.0)
            yield f"outlier: {where} x 0, others near 1e+12, {n} points", replaced(far_x, at, 0.0), y
    yield "few: two pairs", [0.0, 1.0], [3.0, 5.0]
    yield "few: two pairs of one value", [0.0, 0.0], [3.0, 3.0]


def long_cases():
    """(Name, number of points, correlation). `longSeries` in data_analysis_test.cpp makes the same doubles."""
    mantissa, _ = (0.1).as_integer_ratio()  # 0.1 is this integer times 2^-55, and the next double adds 2^-56.
    for n in LONG_LENGTHS:
        index = range(n)
        half = [2 * mantissa + (i >= n // 2) for i in index]
        yield "lastBit", n, exact_integers(index, half)
        yield "offset", n, exact_integers(index, [2 * i + i * i % 1009 for i in index])
        line = [2 * i + i * 7919 % 101 for i in index]
        yield "line", n, exact_integers(index, line)
        far_index, far_line = [10**12 + i for i in index], [10**12 + value for value in line]
        for where, at in (("First", 0), ("Last", n - 1)):
            yield f"opposite{where}", n, exact_integers(replaced(index, at, 10**9), replaced(line, at, -(10**9)))
            yield f"zero{where}", n, exact_integers(replaced(far_index, at, 0), replaced(far_line, at, 0))


def literal(value):
    return "std::numeric_limits<double>::quiet_NaN()" if value is None else value.hex()


def header():
    if (0.1).as_integer_ratio()[1] != 2**55 or math.nextafter(0.1, 1) - 0.1 != 2.0**-56:
        raise SystemExit("0.1 is not the double that long_cases() expects")
    lines = [
        "#pragma once",
        "",
        "// Generated by correlation_reference.py, which describes it. Do not edit: run the script again instead.",
        "",
        "#include <cstddef>",
        "#include <limits>",
        "#include <string_view>",
        "#include <vector>",
        "",
        "namespace motrack::test",
        "{",
        "",
        "/// Paired values and their exact squared Pearson correlation, rounded once (NaN: undefined).",
        "struct CorrelationCase",
        "{",
        "    std::string_view name;",
        "    std::vector<double> x;",
        "    std::vector<double> y;",
        "    double rSquared;",
        "    bool constant;",
        "};",
        "",
        "/// A series that the test makes itself, from its name and number of points.",
        "struct LongCorrelationCase",
        "{",
        "    std::string_view name;",
        "    std::size_t points;",
        "    double rSquared;",
        "};",
        "",
        "// clang-format off",
        "// These values are data. One that happens to be close to a constant, such as 13/30 to log10(e), is not that constant.",
        "// NOLINTBEGIN(modernize-use-std-numbers)",
        "inline std::vector<CorrelationCase> correlationCases()",
        "{",
        "    return {",
    ]
    names = set()
    for name, x, y in short_cases():
        if name in names or len(x) != len(y) or not all(map(math.isfinite, [*x, *y])):
            raise SystemExit(f"invalid case: {name}")
        names.add(name)
        value, constant = exact(x, y)
        columns = ", ".join(f".{axis} = {{" + ", ".join(v.hex() for v in column) + "}" for axis, column in (("x", x), ("y", y)))
        lines.append(f'        {{.name = "{name}", {columns}, .rSquared = {literal(value)}, .constant = {str(constant).lower()}}},')
    lines += ["    };", "}", "", "inline std::vector<LongCorrelationCase> longCorrelationCases()", "{", "    return {"]
    lines += [f'        {{.name = "{name}", .points = {points}, .rSquared = {literal(value)}}},'
              for name, points, value in long_cases()]
    lines += ["    };", "}", "// NOLINTEND(modernize-use-std-numbers)", "// clang-format on", "",
              "} // namespace motrack::test", ""]
    return "\n".join(lines)


def main():
    text = header()
    if sys.argv[1:] == ["--check"]:
        if not HEADER.is_file() or HEADER.read_text(encoding="utf-8") != text:
            raise SystemExit(f"{HEADER.name} differs from what {Path(__file__).name} writes; run the script again")
        print(f"{HEADER.name} is up to date")
    elif not sys.argv[1:]:
        HEADER.write_text(text, encoding="utf-8", newline="\n")
        print(f"wrote {HEADER.name}")
    else:
        raise SystemExit(__doc__)


if __name__ == "__main__":
    main()
