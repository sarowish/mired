// GoogleTest's header has to come before `import std;` in the same file.
#include <gtest/gtest.h>

import std;
import mired.color;

namespace color = mired::color;

namespace {

using color::Temperature;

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

TEST(Ramp, ChannelsAreLinesThroughTheEncodedWhitePoint) {
    // 0.5 ^ (1 / 2.2) × 65535 = 47823.51 and 0.25 ^ (1 / 2.2) × 65535 =
    // 34898.73; the middle entries are half of those, and 32767.5 rounds up.
    const auto ramp = color::ramp({.red = 1, .green = 0.5, .blue = 0.25}, 3);
    EXPECT_EQ(ramp.size(), 3u);
    EXPECT_TRUE(std::ranges::equal(ramp.red(), std::array<std::uint16_t, 3>{0, 32'768, 65'535}));
    EXPECT_TRUE(std::ranges::equal(ramp.green(), std::array<std::uint16_t, 3>{0, 23'912, 47'824}));
    EXPECT_TRUE(std::ranges::equal(ramp.blue(), std::array<std::uint16_t, 3>{0, 17'449, 34'899}));
}

TEST(Ramp, BytesAreRedThenGreenThenBlue) {
    const auto ramp = color::ramp({.red = 1, .green = 0.5, .blue = 0.25}, 3);
    const std::array<std::uint16_t, 9>
        expected{0, 32'768, 65'535, 0, 23'912, 47'824, 0, 17'449, 34'899};
    EXPECT_TRUE(std::ranges::equal(ramp.bytes(), std::as_bytes(std::span(expected))));
}

TEST(Ramp, SingleEntryIsTheEncodedWhitePoint) {
    const auto ramp = color::ramp({.red = 1, .green = 0.5, .blue = 0.25}, 1);
    EXPECT_TRUE(std::ranges::equal(ramp.red(), std::array<std::uint16_t, 1>{65'535}));
    EXPECT_TRUE(std::ranges::equal(ramp.green(), std::array<std::uint16_t, 1>{47'824}));
    EXPECT_TRUE(std::ranges::equal(ramp.blue(), std::array<std::uint16_t, 1>{34'899}));
}

} // namespace
