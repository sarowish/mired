// mired's D-Bus API: the interface its object implements, and where to find
// it. The daemon implements Interface; clients call it through its
// reflected members, so both sides share these declarations.
//
//     auto object = dbus::Object<control::Interface>::add(bus, control::object_path, control);
export module mired.control;

import std;
import mired.dbus;
import mired.err;

export namespace mired::control {

// The name mired takes on the session bus, and its interface's name.
inline constexpr const char* bus_name = "io.github.sarowish.Mired1";

// Where its object is.
inline constexpr const char* object_path = "/io/github/sarowish/Mired1";

// The look, as D-Bus clients see and change it. Every change moves the
// outputs to the new look in a transition.
class [[=dbus::interface(bus_name)]]
Interface {
public:
    Interface() = default;
    Interface(const Interface&) = delete;
    auto operator=(const Interface&) -> Interface& = delete;
    virtual ~Interface() = default;

    // The requested temperature, in kelvins, kept while Identity is on.
    // Reads the target, not what a transition shows on the way.
    [[=dbus::property]]
    virtual auto temperature() const -> std::uint32_t = 0;

    // As ApplyTemperature over the default duration.
    virtual auto set_temperature(std::uint32_t kelvin) -> err::Result<void> = 0;

    // Whether the outputs have, or are on their way back to, the
    // compositor's own gamma.
    [[=dbus::property]]
    virtual auto identity() const -> bool = 0;

    // As ApplyIdentity over the default duration.
    virtual auto set_identity(bool value) -> err::Result<void> = 0;

    // Sets the temperature and turns Identity off, over `duration_ms`
    // milliseconds: -1 for mired's default, 0 at once, as a dragged slider
    // wants. Fails with color::TemperatureOutOfRange or
    // transition::InvalidDuration, changing nothing.
    [[=dbus::method]]
    virtual auto apply_temperature(
        std::uint32_t kelvin,
        std::int32_t duration_ms
    ) -> err::Result<void> = 0;

    // Turns Identity on or off over `duration_ms`, as for ApplyTemperature.
    [[=dbus::method]]
    virtual auto apply_identity(bool identity, std::int32_t duration_ms) -> err::Result<void> = 0;

    // Turns Identity off if it's on and on if it's off, over `duration_ms`
    // as for ApplyTemperature, and returns its new value. In one call, two
    // clients toggling at once can't both read the same value and set the
    // same one, as reading Identity and then writing it would let them.
    [[=dbus::method,
      =dbus::returns("identity")]]
    virtual auto toggle_identity(std::int32_t duration_ms) -> err::Result<bool> = 0;

    // Moves the requested temperature by `delta` kelvins, as far as the
    // supported range allows, turns Identity off, and returns the new
    // temperature. The duration is as for ApplyTemperature. Adjusting the
    // requested temperature, not what a transition shows, lets quick steps
    // add up.
    [[=dbus::method,
      =dbus::returns("temperature")]]
    virtual auto adjust_temperature(
        std::int32_t delta,
        std::int32_t duration_ms
    ) -> err::Result<std::uint32_t> = 0;

    // The requested brightness, kept while Identity is on: how light white
    // looks, as a percentage of the temperature's full white on the CIE 1976
    // L* scale, from 5 to 100. Reads the target, not what a transition
    // shows on the way.
    [[=dbus::property]]
    virtual auto brightness() const -> std::uint32_t = 0;

    // As ApplyBrightness over the default duration.
    virtual auto set_brightness(std::uint32_t percent) -> err::Result<void> = 0;

    // Sets the brightness and turns Identity off, over `duration_ms` as for
    // ApplyTemperature. Fails with color::BrightnessOutOfRange or
    // transition::InvalidDuration, changing nothing.
    [[=dbus::method]]
    virtual auto apply_brightness(
        std::uint32_t percent,
        std::int32_t duration_ms
    ) -> err::Result<void> = 0;

    // Moves the requested brightness by `delta`, as far as 5 to 100 allows,
    // turns Identity off, and returns the new brightness. The duration is
    // as for ApplyTemperature.
    [[=dbus::method,
      =dbus::returns("brightness")]]
    virtual auto adjust_brightness(
        std::int32_t delta,
        std::int32_t duration_ms
    ) -> err::Result<std::uint32_t> = 0;

    // The requested gamma, from 0.1 to 10, kept while Identity is on: each
    // channel's input level x, from 0 to 1, becomes x^(1/gamma), so above 1
    // lightens the mid-tones, below 1 darkens them, and black and white
    // stay. Reads the target, not what a transition shows on the way.
    [[=dbus::property]]
    virtual auto gamma() const -> double = 0;

    // As ApplyGamma over the default duration.
    virtual auto set_gamma(double value) -> err::Result<void> = 0;

    // Sets the gamma and turns Identity off, over `duration_ms` as for
    // ApplyTemperature. Fails with color::GammaOutOfRange or
    // transition::InvalidDuration, changing nothing.
    [[=dbus::method]]
    virtual auto apply_gamma(double value, std::int32_t duration_ms) -> err::Result<void> = 0;

    // Multiplies the requested gamma by `factor`, as far as 0.1 to 10
    // allows, turns Identity off, and returns the new gamma. The duration is
    // as for ApplyTemperature. Fails with color::InvalidGammaFactor unless
    // `factor` is finite and above 0, or with transition::InvalidDuration,
    // changing nothing.
    [[=dbus::method,
      =dbus::returns("gamma")]]
    virtual auto adjust_gamma(double factor, std::int32_t duration_ms) -> err::Result<double> = 0;
};

} // namespace mired::control
