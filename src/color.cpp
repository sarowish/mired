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

auto ramp(Rgb white, Brightness brightness, std::size_t size) -> Ramp {
    Ramp ramp(size);
    const double light = luminance(brightness);
    const std::array<std::pair<double, std::span<std::uint16_t>>, 3> channels{{
        {white.red, std::span(ramp.values_).first(size)},
        {white.green, std::span(ramp.values_).subspan(size, size)},
        {white.blue, std::span(ramp.values_).last(size)},
    }};
    // The input level entry `i` stands for, from 0 to 1. With one entry
    // there is no line, only its end point.
    const auto input = [size](std::size_t i) {
        return size == 1 ? 1.0 : static_cast<double>(i) / static_cast<double>(size - 1);
    };

    for (const auto& [linear, entries] : channels) {
        const double top = std::pow(linear * light, 1 / DisplayModel::gamma) * 65'535;
        for (std::size_t i = 0; i < size; ++i) {
            entries[i] = static_cast<std::uint16_t>(std::lround(top * input(i)));
        }
    }
    return ramp;
}

} // namespace mired::color
