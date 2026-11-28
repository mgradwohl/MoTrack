#include "science/java_math.hpp"

#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <utility>

namespace
{

namespace java = motrack::science::java;

constexpr double INF = std::numeric_limits<double>::infinity();
constexpr double NAN_VALUE = std::numeric_limits<double>::quiet_NaN();

std::uint64_t bits(double value)
{
    return std::bit_cast<std::uint64_t>(value);
}

TEST(JavaMath, PowFollowsJavaSpecialCases)
{
    EXPECT_TRUE(std::isnan(java::pow(1.0, NAN_VALUE)));
    EXPECT_TRUE(std::isnan(java::pow(1.0, INF)));
    EXPECT_TRUE(std::isnan(java::pow(-1.0, -INF)));
    EXPECT_TRUE(std::isnan(java::pow(2.0, NAN_VALUE)));
    EXPECT_EQ(java::pow(NAN_VALUE, 0.0), 1.0);
    EXPECT_EQ(java::pow(2.0, 10.0), 1024.0);
    EXPECT_EQ(java::pow(0.5, INF), 0.0);
    EXPECT_EQ(java::pow(2.0, INF), INF);
    EXPECT_EQ(bits(java::pow(-0.0, -1.0)), bits(-INF));
    EXPECT_TRUE(std::isnan(java::pow(-8.0, 1.0 / 3.0)));
}

TEST(JavaMath, RoundTiesTowardPositiveInfinityAndSaturates)
{
    EXPECT_EQ(bits(java::roundToDouble(NAN_VALUE)), bits(0.0));
    EXPECT_EQ(bits(java::roundToDouble(-0.0)), bits(0.0));
    EXPECT_EQ(bits(java::roundToDouble(-0.4)), bits(0.0));
    EXPECT_EQ(java::roundToDouble(0.5), 1.0);
    EXPECT_EQ(bits(java::roundToDouble(-0.5)), bits(0.0));
    EXPECT_EQ(java::roundToDouble(-2.5), -2.0);
    EXPECT_EQ(java::roundToDouble(2.5), 3.0);
    EXPECT_EQ(java::roundToDouble(0.49999999999999994), 0.0);
    EXPECT_EQ(java::roundToDouble(4503599627370495.5), 4503599627370496.0);
    EXPECT_EQ(java::roundToDouble(1e19), 9223372036854775808.0);
    EXPECT_EQ(java::roundToDouble(INF), 9223372036854775808.0);
    EXPECT_EQ(java::roundToDouble(-INF), -9223372036854775808.0);
    EXPECT_EQ(java::roundToDouble(-9223372036854775808.0), -9223372036854775808.0);
}

TEST(JavaMath, RintSignumMinAndMax)
{
    EXPECT_EQ(java::rint(2.5), 2.0);
    EXPECT_EQ(java::rint(3.5), 4.0);
    EXPECT_EQ(bits(java::rint(-0.4)), bits(-0.0));
    EXPECT_EQ(bits(java::signum(-0.0)), bits(-0.0));
    EXPECT_EQ(java::signum(-3.0), -1.0);
    EXPECT_EQ(java::signum(INF), 1.0);
    EXPECT_TRUE(std::isnan(java::signum(NAN_VALUE)));
    EXPECT_TRUE(std::isnan(java::min(NAN_VALUE, 1.0)));
    EXPECT_TRUE(std::isnan(java::min(1.0, NAN_VALUE)));
    EXPECT_TRUE(std::isnan(java::max(NAN_VALUE, 1.0)));
    EXPECT_TRUE(std::isnan(java::max(1.0, NAN_VALUE)));
    EXPECT_EQ(bits(java::min(0.0, -0.0)), bits(-0.0));
    EXPECT_EQ(bits(java::min(-0.0, 0.0)), bits(-0.0));
    EXPECT_EQ(bits(java::max(-0.0, 0.0)), bits(0.0));
    EXPECT_EQ(bits(java::max(0.0, -0.0)), bits(0.0));
    EXPECT_EQ(java::min(1.0, 2.0), 1.0);
    EXPECT_EQ(java::max(1.0, 2.0), 2.0);
}

TEST(JavaMath, IeeeRemainderRoundsTheQuotientToEven)
{
    EXPECT_EQ(java::ieeeRemainder(5.0, 3.0), -1.0);
    EXPECT_EQ(java::ieeeRemainder(7.0, 2.0), -1.0);
    EXPECT_EQ(java::ieeeRemainder(5.0, 2.0), 1.0);
    EXPECT_EQ(bits(java::ieeeRemainder(-4.0, 2.0)), bits(-0.0));
    EXPECT_EQ(java::ieeeRemainder(1.0, INF), 1.0);
    EXPECT_TRUE(std::isnan(java::ieeeRemainder(1.0, 0.0)));
    EXPECT_TRUE(std::isnan(java::ieeeRemainder(INF, 1.0)));
}

TEST(JavaMath, RoundToLongTiesTowardPositiveInfinityAndSaturates)
{
    EXPECT_EQ(java::roundToLong(2.5), 3);
    EXPECT_EQ(java::roundToLong(-2.5), -2);
    EXPECT_EQ(java::roundToLong(-0.5), 0);
    // Without the floor(x + 0.5) error just below one half.
    EXPECT_EQ(java::roundToLong(0.49999999999999994), 0);
    EXPECT_EQ(java::roundToLong(-1.5000000000000002), -2);
    EXPECT_EQ(java::roundToLong(4503599627370495.5), 4503599627370496);
    EXPECT_EQ(java::roundToLong(NAN_VALUE), 0);
    EXPECT_EQ(java::roundToLong(1e300), std::numeric_limits<std::int64_t>::max());
    EXPECT_EQ(java::roundToLong(-INF), std::numeric_limits<std::int64_t>::min());
}

TEST(JavaMath, NarrowingAndWrappingFollowTheJavaLanguage)
{
    constexpr auto INT_MAX_VALUE = std::numeric_limits<std::int32_t>::max();
    constexpr auto INT_MIN_VALUE = std::numeric_limits<std::int32_t>::min();
    EXPECT_EQ(java::toInt(NAN_VALUE), 0);
    EXPECT_EQ(java::toInt(3.99), 3);
    EXPECT_EQ(java::toInt(-3.99), -3);
    EXPECT_EQ(java::toInt(1e10), INT_MAX_VALUE);
    EXPECT_EQ(java::toInt(-1e10), INT_MIN_VALUE);
    EXPECT_EQ(java::toInt(2.75F), 2);
    EXPECT_EQ(java::toLong(NAN_VALUE), 0);
    EXPECT_EQ(java::toLong(-3.99), -3);
    EXPECT_EQ(java::toLong(1e19), std::numeric_limits<std::int64_t>::max());
    EXPECT_EQ(java::toLong(-1e19), std::numeric_limits<std::int64_t>::min());
    EXPECT_EQ(java::lowBits(std::numeric_limits<std::int64_t>::max()), -1);
    EXPECT_EQ(java::lowBits(0x100000005LL), 5);
    EXPECT_EQ(java::addWrapping(INT_MAX_VALUE, 1), INT_MIN_VALUE);
    EXPECT_EQ(java::multiplyWrapping(65536, 65536), 0);
}

TEST(JavaMath, TrigonometryIsCorrectlyRoundedAndPlatformIndependent)
{
    // Values Java's Math returns (HotSpot x86-64; correctly rounded for these arguments). The oracle
    // sweeps are in the K7 (match-reference.json, trig) and K6 (brightness_trig) reference tests.
    EXPECT_EQ(java::tan(std::numbers::pi / 4), 0.9999999999999999);
    EXPECT_EQ(java::tan(-std::numbers::pi / 4), -0.9999999999999999);
    EXPECT_EQ(java::tan(std::numbers::pi / 2), 1.633123935319537E16);
    EXPECT_EQ(java::tan(std::numbers::pi), -1.2246467991473532E-16);
    EXPECT_EQ(java::tan(0.3), 0.30933624960962325);
    EXPECT_EQ(java::tan(2.0), -2.185039863261519);
    EXPECT_EQ(java::tan(-1.0), -1.5574077246549023);
    EXPECT_EQ(java::sin(std::numbers::pi), 1.2246467991473532E-16);
    // cos(fl(pi / 2)) is the remainder of pi / 2, which the three-part reduction keeps exactly.
    EXPECT_EQ(java::cos(std::numbers::pi / 2), 6.123233995736766E-17);
    EXPECT_EQ(java::cos(std::numbers::pi), -1.0);
    EXPECT_EQ(java::sin(-std::numbers::pi / 2), -1.0);
    EXPECT_EQ(java::tan(1e-11), 1e-11);
    // Signed zeros, non-finite and far arguments follow <cmath>.
    EXPECT_EQ(bits(java::sin(-0.0)), bits(-0.0));
    EXPECT_EQ(bits(java::tan(-0.0)), bits(-0.0));
    EXPECT_EQ(java::cos(0.0), 1.0);
    EXPECT_EQ(java::sinCos(0.0), (std::pair{0.0, 1.0}));
    EXPECT_TRUE(std::isnan(java::sin(NAN_VALUE)));
    EXPECT_TRUE(std::isnan(java::cos(INF)));
    EXPECT_TRUE(std::isnan(java::tan(-INF)));
    EXPECT_TRUE(std::isnan(java::sinCos(INF).first));
    EXPECT_EQ(java::sin(1e300), std::sin(1e300));
    EXPECT_EQ(java::cos(-1e300), std::cos(-1e300));
    EXPECT_EQ(java::tan(3e7), std::tan(3e7));
    EXPECT_EQ(java::sinCos(1e7).first, std::sin(1e7));
    // Every quadrant: sin^2 + cos^2 = 1 and tan = sin / cos to rounding.
    for (const double angle : {0.7, 2.4, -2.4, -0.7, 4.0, -4.0, 1000.25})
    {
        const double s = java::sin(angle);
        const double c = java::cos(angle);
        EXPECT_NEAR((s * s) + (c * c), 1.0, 1e-15) << angle;
        EXPECT_NEAR(java::tan(angle), s / c, 4e-16 * std::abs(s / c)) << angle;
        EXPECT_NEAR(s, std::sin(angle), 2e-16) << angle;
    }
}

TEST(JavaMath, SinCosEqualsSinAndCosAndStaysWithinAnUlpOfTheLibrary)
{
    const auto ulps = [](double a, double b)
    {
        return std::abs(std::bit_cast<std::int64_t>(a) - std::bit_cast<std::int64_t>(b));
    };
    for (int step = -1620; step <= 1620; ++step)
    {
        const double theta = step * 0.01234;
        const auto [sine, cosine] = java::sinCos(theta);
        // One implementation: the pair is the two single results, bit for bit.
        EXPECT_EQ(bits(sine), bits(java::sin(theta))) << theta;
        EXPECT_EQ(bits(cosine), bits(java::cos(theta))) << theta;
        EXPECT_LE(ulps(sine, std::sin(theta)), 1) << theta;
        EXPECT_LE(ulps(cosine, std::cos(theta)), 1) << theta;
    }
    // Both sides of the reduction limit, where the pair and the single results change method together.
    for (const double theta : {0x1p20, -0x1p20, 0x1.0000000000001p20, 1048575.75, -5e-324})
    {
        const auto [sine, cosine] = java::sinCos(theta);
        EXPECT_EQ(bits(sine), bits(java::sin(theta))) << theta;
        EXPECT_EQ(bits(cosine), bits(java::cos(theta))) << theta;
    }
}

} // namespace
