module mired.color;

import std;

namespace mired::color {

auto mix(Temperature from, Temperature to, double t) -> Temperature {
    const auto mired = [](Temperature temperature) {
        return 1e6 / static_cast<double>(temperature.kelvin());
    };
    const double between = mired(from) + (mired(to) - mired(from)) * t;
    // Between two supported temperatures, so supported too.
    return *Temperature::from_kelvin(static_cast<std::uint32_t>(std::lround(1e6 / between)));
}

auto mix(Brightness from, Brightness to, double t) -> Brightness {
    const auto lightness = [](Brightness brightness) {
        return static_cast<double>(brightness.percent());
    };
    const double between = lightness(from) + (lightness(to) - lightness(from)) * t;
    // Between two supported brightnesses, so supported too.
    return *Brightness::from_percent(static_cast<std::uint32_t>(std::lround(between)));
}

auto Gamma::clamped(double value) -> Gamma {
    return Gamma(Unchecked{}, std::clamp(value, min_value, max_value));
}

auto mix(Gamma from, Gamma to, double t) -> Gamma {
    // The ends exactly: exp(log(x)) needn't give x back, and at the
    // range's ends it can land just outside it.
    if (t == 0 || from == to) {
        return from;
    }
    if (t == 1) {
        return to;
    }
    const double log_from = std::log(from.value());
    const double log_to = std::log(to.value());
    return Gamma::clamped(std::exp(log_from + (log_to - log_from) * t));
}

auto ramp(Rgb white, Brightness brightness, Gamma gamma, std::size_t size) -> Ramp {
    Ramp ramp(size);
    const double light = luminance(brightness);
    // A channel's encoded white point, in 16 bits.
    const auto top = [light](double linear) {
        return std::pow(linear * light, 1 / DisplayModel::gamma) * 65'535;
    };
    const std::array<std::pair<double, std::span<std::uint16_t>>, 3> channels{{
        {top(white.red), std::span(ramp.values_).first(size)},
        {top(white.green), std::span(ramp.values_).subspan(size, size)},
        {top(white.blue), std::span(ramp.values_).last(size)},
    }};
    const double exponent = 1 / gamma.value();
    for (std::size_t i = 0; i < size; ++i) {
        // The input level entry `i` stands for, from 0 to 1, raised to
        // 1 / gamma. With one entry there is no curve, only its end point.
        const double input =
            size == 1 ? 1.0 : static_cast<double>(i) / static_cast<double>(size - 1);
        const double level = std::pow(input, exponent);
        for (const auto& [white_top, entries] : channels) {
            entries[i] = static_cast<std::uint16_t>(std::lround(white_top * level));
        }
    }
    return ramp;
}

} // namespace mired::color
