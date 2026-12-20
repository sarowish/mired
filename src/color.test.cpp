// GoogleTest's header has to come before `import std;` in the same file.
#include <gtest/gtest.h>

import std;
import mired.color;

namespace color = mired::color;

namespace {

using color::Brightness;
using color::Gamma;
using color::Temperature;

constexpr Brightness full(Brightness::max_percent);
constexpr Gamma unchanged(1);

auto distance(color::Xy a, color::Xy b) -> double {
    return std::hypot(a.x - b.x, a.y - b.y);
}

auto at(std::uint32_t kelvin) -> Temperature {
    return Temperature::from_kelvin(kelvin).value();
}

// 6500 K is the display's white, whatever the matrix or loci.
static_assert(color::white_point(Temperature(6500)) == color::Rgb{1, 1, 1});

TEST(Temperature, FromKelvinAcceptsOnlyTheSupportedRange) {
    EXPECT_EQ(Temperature::from_kelvin(1000).value().kelvin(), 1000u);
    EXPECT_EQ(Temperature::from_kelvin(25'000).value().kelvin(), 25'000u);
    for (const std::uint32_t kelvin : {999u, 25'001u}) {
        const auto result = Temperature::from_kelvin(kelvin);
        ASSERT_FALSE(result.has_value());
        const auto* error = result.error().as<color::TemperatureOutOfRange>();
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->kelvin, kelvin);
    }
}

TEST(Brightness, FromPercentAcceptsOnlyTheSupportedRange) {
    EXPECT_EQ(Brightness::from_percent(5).value().percent(), 5u);
    EXPECT_EQ(Brightness::from_percent(100).value().percent(), 100u);
    for (const std::uint32_t percent : {4u, 101u}) {
        const auto result = Brightness::from_percent(percent);
        ASSERT_FALSE(result.has_value());
        const auto* error = result.error().as<color::BrightnessOutOfRange>();
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->percent, percent);
    }
}

TEST(Gamma, FromValueAcceptsOnlyTheSupportedRange) {
    EXPECT_EQ(Gamma::from_value(0.1).value().value(), 0.1);
    EXPECT_EQ(Gamma::from_value(10).value().value(), 10.0);
    for (const double value : {0.099'999,
             10.000'01,
             std::numeric_limits<double>::quiet_NaN(),
             std::numeric_limits<double>::infinity()})
    {
        const auto result = Gamma::from_value(value);
        ASSERT_FALSE(result.has_value()) << value;
        const auto* error = result.error().as<color::GammaOutOfRange>();
        ASSERT_NE(error, nullptr) << value;
        EXPECT_TRUE(error->gamma == value || (std::isnan(error->gamma) && std::isnan(value)));
    }
}

TEST(Gamma, ScaledMultipliesAsFarAsTheRangeAllows) {
    EXPECT_EQ(Gamma(2).scaled(1.5).value(), Gamma(3));
    EXPECT_EQ(Gamma(2).scaled(100).value(), Gamma(10));
    EXPECT_EQ(Gamma(2).scaled(0.001).value(), Gamma(0.1));
    // Products past what a double holds: infinity, and below the smallest
    // gamma however it rounds.
    EXPECT_EQ(Gamma(10).scaled(1e308).value(), Gamma(10));
    EXPECT_EQ(Gamma(0.1).scaled(1e-320).value(), Gamma(0.1));
}

TEST(Gamma, ScaledTakesOnlyFiniteFactorsAboveZero) {
    for (const double factor : {0.0,
             -1.0,
             std::numeric_limits<double>::quiet_NaN(),
             std::numeric_limits<double>::infinity(),
             -std::numeric_limits<double>::infinity()})
    {
        const auto result = Gamma(2).scaled(factor);
        ASSERT_FALSE(result.has_value()) << factor;
        EXPECT_TRUE(result.error().is<color::InvalidGammaFactor>()) << factor;
    }
}

TEST(Luminance, InvertsCieLightness) {
    // CIE 015:2018: L* = 116 (Y / Yn)^(1/3) − 16 down to L* 8, and below it
    // a straight toe, L* = (29/3)³ Y / Yn, so L* 5 is 5 × 27/24389 =
    // 0.0055353 where the cube would give 0.0059. Mid grey, L* 50, is
    // (66/116)³ = 0.18419.
    EXPECT_NEAR(color::luminance(Brightness(5)), 0.0055353, 1e-7);
    EXPECT_NEAR(color::luminance(Brightness(50)), 0.18419, 1e-5);
    EXPECT_EQ(color::luminance(full), 1.0);
}

TEST(Chromaticity, BlackBodyAt2856KIsCieIlluminantA) {
    // CIE 015:2018, table 1: illuminant A is a black body at 2856 K.
    const auto a = color::chromaticity(Temperature(2856));
    EXPECT_NEAR(a.x, 0.44757, 5e-5);
    EXPECT_NEAR(a.y, 0.40745, 5e-5);
}

TEST(Chromaticity, DaylightAt5003KAnd6504KIsCieD50AndD65) {
    // CIE 015:2018, table 1. The daylight formula and CIE's tabulated
    // values differ by up to 1e-4.
    const auto d50 = color::chromaticity(Temperature(5003));
    EXPECT_NEAR(d50.x, 0.34567, 1e-4);
    EXPECT_NEAR(d50.y, 0.35850, 1e-4);
    const auto d65 = color::chromaticity(Temperature(6504));
    EXPECT_NEAR(d65.x, 0.31271, 1e-4);
    EXPECT_NEAR(d65.y, 0.32902, 1e-4);
}

TEST(Chromaticity, ChangesSmoothlyAcrossTheBlend) {
    // The two loci are about Δuv 0.003 apart, so switching between them
    // anywhere without blending makes one 1 K step much larger than its
    // neighbours.
    for (std::uint32_t kelvin = 3500; kelvin <= 5500; ++kelvin) {
        const auto before =
            distance(color::chromaticity(at(kelvin - 1)), color::chromaticity(at(kelvin)));
        const auto step =
            distance(color::chromaticity(at(kelvin)), color::chromaticity(at(kelvin + 1)));
        const auto after =
            distance(color::chromaticity(at(kelvin + 1)), color::chromaticity(at(kelvin + 2)));
        ASSERT_LE(step, 2 * std::max(before, after)) << "at " << kelvin << " K";
    }
}

TEST(WhitePoint, WarmerIsLessBlueAndCoolerIsLessRed) {
    auto previous = color::white_point(at(Temperature::min_kelvin));
    for (std::uint32_t kelvin = Temperature::min_kelvin + 1; kelvin <= Temperature::max_kelvin;
        ++kelvin)
    {
        const auto current = color::white_point(at(kelvin));
        if (kelvin <= Temperature::identity_kelvin) {
            ASSERT_EQ(current.red, 1.0) << "at " << kelvin << " K";
            ASSERT_GE(current.green, previous.green) << "at " << kelvin << " K";
            ASSERT_GE(current.blue, previous.blue) << "at " << kelvin << " K";
        } else {
            ASSERT_EQ(current.blue, 1.0) << "at " << kelvin << " K";
            ASSERT_LE(current.green, previous.green) << "at " << kelvin << " K";
            ASSERT_LE(current.red, previous.red) << "at " << kelvin << " K";
        }
        previous = current;
    }
}

TEST(DisplayModel, MapsD65ToEqualRedGreenAndBlue) {
    // IEC 61966-2-1 defines sRGB's white as D65 (x 0.3127, y 0.3290), with
    // equal amounts of each primary. Its matrix is rounded to four decimals,
    // which leaves 1.6e-4 of error; a wrong digit in the first three
    // decimals leaves about 1e-3 or more.
    constexpr double x = 0.3127;
    constexpr double y = 0.3290;
    const std::array<double, 3> d65{x / y, 1, (1 - x - y) / y};
    for (const auto& row : color::DisplayModel::from_xyz) {
        EXPECT_NEAR(row[0] * d65[0] + row[1] * d65[1] + row[2] * d65[2], 1.0, 5e-4);
    }
}

TEST(WhitePoint, ColoursOutsideTheGamutLoseTheirNegativeBlue) {
    // A 1000 K black body needs negative blue on sRGB primaries.
    const auto white = color::white_point(Temperature(1000));
    EXPECT_EQ(white.red, 1.0);
    EXPECT_EQ(white.blue, 0.0);
}

TEST(Mix, MovesEvenlyInMiredNotKelvin) {
    // 2500 K and 6500 K are 400 and 153.85 mired; halfway is 276.92 mired,
    // 3611.1 K, where kelvin would give 4500 K.
    EXPECT_EQ(color::mix(at(2500), at(6500), 0.5), at(3611));
    EXPECT_EQ(color::mix(at(6500), at(2500), 0.5), at(3611));
    // A quarter of the way from 1000 mired to 40: 760 mired, 1315.8 K.
    EXPECT_EQ(color::mix(at(1000), at(25'000), 0.25), at(1316));
    EXPECT_EQ(color::mix(at(2500), at(6500), 0), at(2500));
    EXPECT_EQ(color::mix(at(2500), at(6500), 1), at(6500));
}

TEST(Mix, MovesEvenlyInLightness) {
    EXPECT_EQ(color::mix(full, Brightness(50), 0.5), Brightness(75));
    // A quarter of the way from 5 to 100: 28.75.
    EXPECT_EQ(color::mix(Brightness(5), full, 0.25), Brightness(29));
    EXPECT_EQ(color::mix(Brightness(5), full, 0), Brightness(5));
    EXPECT_EQ(color::mix(Brightness(5), full, 1), full);
}

TEST(Mix, MovesEvenlyInLogGamma) {
    // Halfway from 1 to 4 in ln γ is 2; a quarter of the way from 0.1 to
    // 10 is 10^-0.5.
    EXPECT_DOUBLE_EQ(color::mix(unchanged, Gamma(4), 0.5).value(), 2);
    EXPECT_DOUBLE_EQ(color::mix(Gamma(0.1), Gamma(10), 0.25).value(), std::sqrt(0.1));
}

TEST(Mix, KeepsGammasExactlyAtTheEndsAndInRange) {
    // exp(ln 3) is 3.0000000000000004, and exp(ln 5) is 4.999999999999999.
    EXPECT_EQ(color::mix(Gamma(3), Gamma(3), 0.5), Gamma(3));
    EXPECT_EQ(color::mix(Gamma(3), Gamma(5), 0), Gamma(3));
    EXPECT_EQ(color::mix(Gamma(3), Gamma(5), 1), Gamma(5));
    // Too little of the way to move ln 10, whose exp is 10.000000000000002.
    EXPECT_EQ(color::mix(Gamma(10), unchanged, 1e-18), Gamma(10));
}

TEST(Ramp, BrightnessScalesTheWhitePointsLight) {
    // Brightness 50 keeps 0.18419 of the light: red's top is
    // 0.18419 ^ (1 / 2.2) × 65535 = 30373.83, green's (0.5 × 0.18419) ^
    // (1 / 2.2) × 65535 = 22165.00, and blue's 16174.69.
    const auto ramp =
        color::ramp({.red = 1, .green = 0.5, .blue = 0.25}, Brightness(50), unchanged, 2);
    EXPECT_TRUE(std::ranges::equal(ramp.red(), std::array<std::uint16_t, 2>{0, 30'374}));
    EXPECT_TRUE(std::ranges::equal(ramp.green(), std::array<std::uint16_t, 2>{0, 22'165}));
    EXPECT_TRUE(std::ranges::equal(ramp.blue(), std::array<std::uint16_t, 2>{0, 16'175}));
}

TEST(Ramp, AtGamma1ChannelsAreLinesThroughTheEncodedWhitePoint) {
    // 0.5 ^ (1 / 2.2) × 65535 = 47823.51 and 0.25 ^ (1 / 2.2) × 65535 =
    // 34898.73; the middle entries are half of those, and 32767.5 rounds up.
    const auto ramp = color::ramp({.red = 1, .green = 0.5, .blue = 0.25}, full, unchanged, 3);
    EXPECT_EQ(ramp.size(), 3u);
    EXPECT_TRUE(std::ranges::equal(ramp.red(), std::array<std::uint16_t, 3>{0, 32'768, 65'535}));
    EXPECT_TRUE(std::ranges::equal(ramp.green(), std::array<std::uint16_t, 3>{0, 23'912, 47'824}));
    EXPECT_TRUE(std::ranges::equal(ramp.blue(), std::array<std::uint16_t, 3>{0, 17'449, 34'899}));
}

TEST(Ramp, GammaRaisesTheInputBeforeTheWhitePointScalesIt) {
    // At brightness 50 the tops are 30373.83, 22165.00 and 16174.69 (as
    // above); gamma 2 takes the middle entry's input, 0.5, to its square
    // root, 0.70711: 21477.54, 15673.02 and 11437.23.
    const auto ramp =
        color::ramp({.red = 1, .green = 0.5, .blue = 0.25}, Brightness(50), Gamma(2), 3);
    EXPECT_TRUE(std::ranges::equal(ramp.red(), std::array<std::uint16_t, 3>{0, 21'478, 30'374}));
    EXPECT_TRUE(std::ranges::equal(ramp.green(), std::array<std::uint16_t, 3>{0, 15'673, 22'165}));
    EXPECT_TRUE(std::ranges::equal(ramp.blue(), std::array<std::uint16_t, 3>{0, 11'437, 16'175}));
}

TEST(Ramp, BytesAreRedThenGreenThenBlue) {
    const auto ramp = color::ramp({.red = 1, .green = 0.5, .blue = 0.25}, full, unchanged, 3);
    const std::array<std::uint16_t, 9>
        expected{0, 32'768, 65'535, 0, 23'912, 47'824, 0, 17'449, 34'899};
    EXPECT_TRUE(std::ranges::equal(ramp.bytes(), std::as_bytes(std::span(expected))));
}

TEST(Ramp, SingleEntryIsTheEncodedWhitePoint) {
    const auto ramp = color::ramp({.red = 1, .green = 0.5, .blue = 0.25}, full, unchanged, 1);
    EXPECT_TRUE(std::ranges::equal(ramp.red(), std::array<std::uint16_t, 1>{65'535}));
    EXPECT_TRUE(std::ranges::equal(ramp.green(), std::array<std::uint16_t, 1>{47'824}));
    EXPECT_TRUE(std::ranges::equal(ramp.blue(), std::array<std::uint16_t, 1>{34'899}));
}

} // namespace
