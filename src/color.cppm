// From colour temperature, brightness and gamma to the ramps an output takes.
//
// chromaticity() gives the colour of a temperature: a black body's (the
// Planckian locus) up to 4000 K, CIE daylight's (the daylight locus) from
// 5000 K, and in between a mix of the two weighted by temperature, as
// CIE 224:2017 builds its reference illuminants. white_point() expresses it
// relative to the display's white, which is 6500 K, so 6500 K changes
// nothing. luminance() turns a brightness into a share of that white's
// light, and ramp() turns the white point, the brightness and a gamma into
// an output's ramps for DisplayModel.
export module mired.color;

import std;
import mired.err;

export namespace mired::color {

struct [[=err::display("colour temperature {kelvin} K is outside {min_kelvin} to {max_kelvin} K")]]
TemperatureOutOfRange {
    std::uint32_t kelvin;
    std::uint32_t min_kelvin;
    std::uint32_t max_kelvin;
};

struct [[=err::display("brightness {percent} is outside {min_percent} to {max_percent}")]]
BrightnessOutOfRange {
    std::uint32_t percent;
    std::uint32_t min_percent;
    std::uint32_t max_percent;
};

struct [[=err::display("gamma {gamma} is outside {min_value} to {max_value}")]]
GammaOutOfRange {
    double gamma;
    double min_value;
    double max_value;
};

struct [[=err::display("{factor} isn't a gamma factor: it takes a finite number above 0")]]
InvalidGammaFactor {
    double factor;
};

} // namespace mired::color

namespace mired::color {

// Not constexpr, so calling it while constructing a Temperature at compile
// time makes the construction fail, naming the problem.
[[noreturn]] inline auto temperature_out_of_range() -> void {
    std::abort();
}

// The same, for a Brightness.
[[noreturn]] inline auto brightness_out_of_range() -> void {
    std::abort();
}

// The same, for a Gamma.
[[noreturn]] inline auto gamma_out_of_range() -> void {
    std::abort();
}

// The same, for a CIE table row that doesn't hold the expected wavelength.
[[noreturn]] inline auto observer_table_is_malformed() -> void {
    std::abort();
}

} // namespace mired::color

export namespace mired::color {

// A colour temperature mired supports, in whole kelvins.
class Temperature {
public:
    static constexpr std::uint32_t min_kelvin = 1000;
    static constexpr std::uint32_t max_kelvin = 25'000;
    // The display's own white: this temperature leaves colours unchanged.
    static constexpr std::uint32_t identity_kelvin = 6500;

    // For temperatures known at compile time: `Temperature(3400)`.
    consteval explicit Temperature(std::uint32_t kelvin) : kelvin_(kelvin) {
        if (kelvin < min_kelvin || kelvin > max_kelvin) {
            temperature_out_of_range();
        }
    }

    static auto from_kelvin(std::uint32_t kelvin) -> err::Result<Temperature> {
        if (kelvin < min_kelvin || kelvin > max_kelvin) {
            return err::fail(
                TemperatureOutOfRange{
                    .kelvin = kelvin,
                    .min_kelvin = min_kelvin,
                    .max_kelvin = max_kelvin,
                }
            );
        }
        return Temperature(Unchecked{}, kelvin);
    }

    // `kelvin` if it's supported, or else the end of the range it's past.
    static constexpr auto clamped(std::int64_t kelvin) -> Temperature {
        return Temperature(
            Unchecked{},
            static_cast<std::uint32_t>(std::clamp<std::int64_t>(kelvin, min_kelvin, max_kelvin))
        );
    }

    constexpr auto kelvin() const -> std::uint32_t {
        return kelvin_;
    }

    constexpr auto operator==(const Temperature&) const -> bool = default;

private:
    struct Unchecked {};

    constexpr Temperature(Unchecked, std::uint32_t kelvin) : kelvin_(kelvin) {}

    std::uint32_t kelvin_;
};

// How light white looks, as a percentage of the full lightness of the
// colour temperature's white, on the CIE 1976 L* scale: equal steps look
// equally large anywhere on it. 100 leaves colours unchanged. The lowest,
// 5, keeps 0.55% of the light: at 6500 K, white stays about five times as
// light as a typical IPS panel's black (1000:1), so brightness alone can't
// turn the screen dark by mistake.
class Brightness {
public:
    static constexpr std::uint32_t min_percent = 5;
    static constexpr std::uint32_t max_percent = 100;

    // For brightnesses known at compile time: `Brightness(70)`.
    consteval explicit Brightness(std::uint32_t percent) : percent_(percent) {
        if (percent < min_percent || percent > max_percent) {
            brightness_out_of_range();
        }
    }

    static auto from_percent(std::uint32_t percent) -> err::Result<Brightness> {
        if (percent < min_percent || percent > max_percent) {
            return err::fail(
                BrightnessOutOfRange{
                    .percent = percent,
                    .min_percent = min_percent,
                    .max_percent = max_percent,
                }
            );
        }
        return Brightness(Unchecked{}, percent);
    }

    // `percent` if it's supported, or else the end of the range it's past.
    static constexpr auto clamped(std::int64_t percent) -> Brightness {
        return Brightness(
            Unchecked{},
            static_cast<std::uint32_t>(std::clamp<std::int64_t>(percent, min_percent, max_percent))
        );
    }

    constexpr auto percent() const -> std::uint32_t {
        return percent_;
    }

    constexpr auto operator==(const Brightness&) const -> bool = default;

private:
    struct Unchecked {};

    constexpr Brightness(Unchecked, std::uint32_t percent) : percent_(percent) {}

    std::uint32_t percent_;
};

// How light the mid-tones are: each channel's input level x, from 0 for
// black to 1 for white, becomes x^(1/gamma) before the white point and the
// brightness scale it, so black, white and white's colour stay as they are.
// Above 1 lightens the mid-tones, below 1 darkens them, and 1 leaves them
// unchanged.
class Gamma {
public:
    static constexpr double min_value = 0.1;
    static constexpr double max_value = 10;

    // For gammas known at compile time: `Gamma(1.5)`.
    consteval explicit Gamma(double value) : value_(value) {
        // Negated, so NaN, for which every comparison is false, fails too.
        if (!(min_value <= value && value <= max_value)) {
            gamma_out_of_range();
        }
    }

    static auto from_value(double value) -> err::Result<Gamma> {
        if (!(min_value <= value && value <= max_value)) {
            return err::fail(
                GammaOutOfRange{
                    .gamma = value,
                    .min_value = min_value,
                    .max_value = max_value,
                }
            );
        }
        return Gamma(Unchecked{}, value);
    }

    // `value` if it's supported, or else the end of the range it's past.
    static auto clamped(double value) -> Gamma pre(!std::isnan(value));

    // This gamma times `factor`, as far as the supported range allows, even
    // when the product is past what a double holds.
    // Fails with InvalidGammaFactor unless `factor` is finite and above 0.
    auto scaled(double factor) const -> err::Result<Gamma> {
        if (!std::isfinite(factor) || factor <= 0) {
            return err::fail(InvalidGammaFactor{.factor = factor});
        }
        return clamped(value_ * factor);
    }

    constexpr auto value() const -> double {
        return value_;
    }

    constexpr auto operator==(const Gamma&) const -> bool = default;

private:
    struct Unchecked {};

    constexpr Gamma(Unchecked, double value) : value_(value) {}

    double value_;
};

// CIE 1931 chromaticity coordinates.
struct Xy {
    double x;
    double y;
};

// Linear-light amounts of the display's red, green and blue primaries.
struct Rgb {
    double red;
    double green;
    double blue;

    constexpr auto operator==(const Rgb&) const -> bool = default;
};

// The display ramps are computed for: sRGB (ITU-R BT.709) primaries and a
// pure 2.2 power-law transfer function. Monitors that differ come out
// slightly off, which no gamma ramp can correct without knowing them.
struct DisplayModel {
    // CIE XYZ to linear RGB for sRGB primaries (IEC 61966-2-1:1999).
    static constexpr std::array<std::array<double, 3>, 3> from_xyz{{
        {3.2406, -1.5372, -0.4986},
        {-0.9689, 1.8758, 0.0415},
        {0.0557, -0.2040, 1.0570},
    }};
    // Encoded value = linear value ^ (1 / gamma).
    static constexpr double gamma = 2.2;
};

} // namespace mired::color

namespace mired::color {

// One row of CIE's colour-matching-function table.
struct Observer {
    double x;
    double y;
    double z;
};

// CIE's table of the CIE 1931 2° observer (third_party/cie/NOTICE has its
// source and licence). One row per nanometre from 360 to 830 nm:
// wavelength, x̄, ȳ, z̄.
//
// Found through `--embed-dir=third_party`. Quoted rather than in `<…>`,
// which clang-format 23 doesn't know in #embed and spaces apart. xmake 3.1
// doesn't rebuild this module when the file changes; the data is fixed, but
// rebuild with `xmake -r` after editing it.
constexpr char observer_csv[] = {
#embed "cie/CIE_xyz_1931_2deg.csv"
};

constexpr std::size_t first_wavelength = 360;
constexpr std::size_t observer_rows = 471;

// A decimal from the table, exactly: values have at most 14 digits (below
// 2^53) and 13 decimals (10^13 is exact), so one correctly rounded division
// gives the correctly rounded double.
consteval auto parse_decimal(std::string_view text) -> double {
    if (text.empty() || text.size() > 16) {
        observer_table_is_malformed();
    }
    std::uint64_t digits = 0;
    int decimals = 0;
    bool fraction = false;
    for (const char c : text) {
        if (c == '.' && !fraction) {
            fraction = true;
        } else if ('0' <= c && c <= '9') {
            digits = digits * 10 + static_cast<std::uint64_t>(c - '0');
            decimals += fraction ? 1 : 0;
        } else {
            observer_table_is_malformed();
        }
    }
    double scale = 1;
    for (int i = 0; i < decimals; ++i) {
        scale *= 10;
    }
    return static_cast<double>(digits) / scale;
}

consteval auto parse_observer() -> std::array<Observer, observer_rows> {
    std::array<Observer, observer_rows> rows{};
    std::string_view text(observer_csv, std::size(observer_csv));
    for (std::size_t row = 0; row < observer_rows; ++row) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        // CIE's file ends its lines with CR LF.
        if (line.ends_with('\r')) {
            line.remove_suffix(1);
        }

        std::array<double, 4> fields{};
        for (auto& field : fields) {
            const auto comma = line.find(',');
            field = parse_decimal(line.substr(0, comma));
            line.remove_prefix(comma == std::string_view::npos ? line.size() : comma + 1);
        }
        if (fields[0] != static_cast<double>(first_wavelength + row)) {
            observer_table_is_malformed();
        }
        rows[row] = {.x = fields[1], .y = fields[2], .z = fields[3]};
    }
    if (!text.empty()) {
        observer_table_is_malformed();
    }
    return rows;
}

constexpr auto observer = parse_observer();

// CIE XYZ, scaled so Y = 1.
struct Xyz {
    double x;
    double y;
    double z;
};

constexpr auto to_xyz(Xy c) -> Xyz {
    return {.x = c.x / c.y, .y = 1, .z = (1 - c.x - c.y) / c.y};
}

constexpr auto to_xy(Xyz c) -> Xy {
    const auto sum = c.x + c.y + c.z;
    return {.x = c.x / sum, .y = c.y / sum};
}

// A black body at `kelvin`: Planck's law weighted by the observer, summed
// at its 1 nm steps. c2 is the second radiation constant CIE 015:2018 uses
// for Planckian radiators.
constexpr auto planckian(double kelvin) -> Xyz {
    constexpr double c2 = 1.4388e-2;
    Xyz sum{.x = 0, .y = 0, .z = 0};
    for (std::size_t row = 0; row < observer_rows; ++row) {
        const double metres = static_cast<double>(first_wavelength + row) * 1e-9;
        const double radiance = 1
                                / ((metres * metres * metres * metres * metres)
                                    * (std::exp(c2 / (metres * kelvin)) - 1));
        sum.x += radiance * observer[row].x;
        sum.y += radiance * observer[row].y;
        sum.z += radiance * observer[row].z;
    }
    return {.x = sum.x / sum.y, .y = 1, .z = sum.z / sum.y};
}

// CIE daylight at `kelvin` (CIE 015:2018, equations 4.7 and 4.8), defined
// from 4000 to 25000 K.
constexpr auto daylight(double kelvin) -> Xyz {
    const double t = kelvin;
    const double x = t <= 7000
                         ? -4.6070e9 / (t * t * t) + 2.9678e6 / (t * t) + 0.09911e3 / t + 0.244063
                         : -2.0064e9 / (t * t * t) + 1.9018e6 / (t * t) + 0.24748e3 / t + 0.237040;
    return to_xyz({.x = x, .y = -3.000 * x * x + 2.870 * x - 0.275});
}

constexpr auto linear_rgb(Xyz c) -> Rgb {
    const auto& m = DisplayModel::from_xyz;
    return {
        .red = m[0][0] * c.x + m[0][1] * c.y + m[0][2] * c.z,
        .green = m[1][0] * c.x + m[1][1] * c.y + m[1][2] * c.z,
        .blue = m[2][0] * c.x + m[2][1] * c.y + m[2][2] * c.z,
    };
}

} // namespace mired::color

export namespace mired::color {

// The colour of `temperature`. Between 4000 and 5000 K, the black body and
// daylight are mixed at equal luminance, daylight's share growing linearly
// with temperature (CIE 224:2017).
constexpr auto chromaticity(Temperature temperature) -> Xy {
    constexpr double planckian_below = 4000;
    constexpr double daylight_above = 5000;
    const auto kelvin = static_cast<double>(temperature.kelvin());
    if (kelvin <= planckian_below) {
        return to_xy(planckian(kelvin));
    }
    if (kelvin >= daylight_above) {
        return to_xy(daylight(kelvin));
    }
    const double share = (kelvin - planckian_below) / (daylight_above - planckian_below);
    const auto black_body = planckian(kelvin);
    const auto day = daylight(kelvin);
    return to_xy(
        {
            .x = (1 - share) * black_body.x + share * day.x,
            .y = 1,
            .z = (1 - share) * black_body.z + share * day.z,
        }
    );
}

// How much of each primary shows `temperature`'s colour on the display: each
// channel relative to the display's white (6500 K gives exactly {1, 1, 1}),
// then scaled so the largest is 1. Colours outside the display's gamut lose
// their negative amounts.
constexpr auto white_point(Temperature temperature) -> Rgb {
    constexpr auto white =
        linear_rgb(to_xyz(chromaticity(Temperature(Temperature::identity_kelvin))));
    const auto rgb = linear_rgb(to_xyz(chromaticity(temperature)));
    const Rgb relative{
        .red = rgb.red / white.red,
        .green = rgb.green / white.green,
        .blue = rgb.blue / white.blue,
    };
    const auto largest = std::max({relative.red, relative.green, relative.blue});
    return {
        .red = std::max(relative.red / largest, 0.0),
        .green = std::max(relative.green / largest, 0.0),
        .blue = std::max(relative.blue / largest, 0.0),
    };
}

// The temperature `t` of the way from `from` to `to`, in whole kelvins.
// It moves evenly in mired (10⁶ / K) rather than in kelvin: an equal mired
// step changes the colour about equally anywhere on the scale, while 100 K
// near 1000 K changes it about fifty times more than near 15000 K.
auto mix(Temperature from, Temperature to, double t) -> Temperature pre(0 <= t && t <= 1);

// The share of its light that white keeps at `brightness`: the relative
// luminance whose CIE 1976 L* is the brightness, inverted with the exact
// constants of CIE 015:2018 (a linear toe up to L* 8, a cube above).
constexpr auto luminance(Brightness brightness) -> double {
    const auto lightness = static_cast<double>(brightness.percent());
    if (lightness <= 8) {
        return lightness * 27 / 24'389;
    }
    const double root = (lightness + 16) / 116;
    return root * root * root;
}

// The brightness `t` of the way from `from` to `to`, in whole percent.
// It moves evenly in L*, the scale brightness is on.
auto mix(Brightness from, Brightness to, double t) -> Brightness pre(0 <= t && t <= 1);

// The gamma `t` of the way from `from` to `to`. It moves evenly in ln γ,
// where an equal step changes the mid-tones about equally anywhere in the
// range.
auto mix(Gamma from, Gamma to, double t) -> Gamma pre(0 <= t && t <= 1);

class Ramp;

// The ramp that shows `white`, dimmed to `brightness`, as the display's
// white on an output with `size` entries per channel, its mid-tones set by
// `gamma`. Each channel follows x^(1/gamma) from 0 to the encoded white
// point, x being the entry's input level from 0 to 1: DisplayModel's power
// law makes scaling linear light by `white` and luminance(brightness) the
// same as scaling encoded values by their product ^ (1 / DisplayModel::gamma).
// A single entry is the encoded white point itself.
auto ramp(Rgb white, Brightness brightness, Gamma gamma, std::size_t size) -> Ramp pre(size >= 1);

// Gamma ramps for one output: `size` 16-bit entries per channel, red then
// green then blue, as wlr-gamma-control-unstable-v1 takes them.
class Ramp {
public:
    auto size() const -> std::size_t {
        return size_;
    }
    auto red() const -> std::span<const std::uint16_t> {
        return std::span(values_).first(size_);
    }
    auto green() const -> std::span<const std::uint16_t> {
        return std::span(values_).subspan(size_, size_);
    }
    auto blue() const -> std::span<const std::uint16_t> {
        return std::span(values_).last(size_);
    }
    // All three channels as uploaded, in host byte order.
    auto bytes() const -> std::span<const std::byte> {
        return std::as_bytes(std::span(values_));
    }

private:
    friend auto ramp(Rgb white, Brightness brightness, Gamma gamma, std::size_t size) -> Ramp;

    explicit Ramp(std::size_t size) : values_(3 * size), size_(size) {}

    std::vector<std::uint16_t> values_;
    std::size_t size_;
};

} // namespace mired::color
