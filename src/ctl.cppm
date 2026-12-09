// `mired ctl`: changing and reading the look of a running mired over D-Bus,
// through control::Interface.
//
//     auto output = co_await ctl::run(ctl, bus, ctl::mired());
//
// Each command prints the value it leaves, bare, for scripts; `status`
// prints everything, for people. Changes may start mired through D-Bus
// activation; reads don't, so they never change whether mired runs.
export module mired.ctl;

import std;
import mired.cli;
import mired.color;
import mired.dbus;
import mired.err;
import mired.event;

export namespace mired::ctl {

// A move by this many of the value's units: kelvins for the temperature,
// L* for the brightness.
struct By {
    std::int32_t delta;

    auto operator==(const By&) const -> bool = default;
};

// What `temperature` was given: a temperature to set, or a move.
using TemperatureChange = std::variant<color::Temperature, By>;

// What `brightness` was given: a brightness to set, or a move.
using BrightnessChange = std::variant<color::Brightness, By>;

struct [[=err::display("expected a temperature such as 4000, or a change such as +500 or -500")]]
ExpectedTemperatureChange {};

struct [[=err::display("expected a brightness such as 70, or a change such as +10 or -10")]]
ExpectedBrightnessChange {};

// Reads `4000` as a temperature, failing as color::Temperature::from_kelvin
// does if it's out of range, and `+500` or `-500` as a move.
auto parse_temperature_change(std::string text) -> err::Result<TemperatureChange>;

// Reads `70` as a brightness, failing as color::Brightness::from_percent
// does if it's out of range, and `+10` or `-10` as a move.
auto parse_brightness_change(std::string text) -> err::Result<BrightnessChange>;

enum class Switch {
    on,
    off,
    toggle,
};

struct [[=cli::about("Changes the colour temperature, or prints it.")]]
Temperature {
    [[=cli::positional,
      =cli::value_name("kelvin|+delta|-delta"),
      =cli::help("Set it, 1000 to 25000 K, or move it; either turns the filter on"),
      =cli::parse_with(&parse_temperature_change)]]
    std::optional<TemperatureChange> value;

    [[=cli::help("Take this long to change, such as 500ms or 1.5s, or 0 for at once"),
      =cli::value_name("duration")]]
    std::optional<std::chrono::milliseconds> transition;
};

struct [[=cli::about("Changes the brightness, or prints it.")]]
Brightness {
    [[=cli::positional,
      =cli::value_name("percent|+delta|-delta"),
      =cli::help(
          "Set it as perceived lightness, 5 to 100, or move it; either turns the filter on"
      ),
      =cli::parse_with(&parse_brightness_change)]]
    std::optional<BrightnessChange> value;

    [[=cli::help("Take this long to change, such as 500ms or 1.5s, or 0 for at once"),
      =cli::value_name("duration")]]
    std::optional<std::chrono::milliseconds> transition;
};

struct [[=cli::about("Turns the filter on or off, or prints whether it's on.")]]
Filter {
    [[=cli::positional,
      =cli::help("Turn it on or off, or the other way round")]]
    std::optional<Switch> state;

    [[=cli::help("Take this long to change, such as 500ms or 1.5s, or 0 for at once"),
      =cli::value_name("duration")]]
    std::optional<std::chrono::milliseconds> transition;
};

struct [[=cli::about("Prints whether the filter is on, and the look.")]]
Status {
    [[=cli::help("Print them as one line of JSON")]]
    bool json = false;
};

struct [[=cli::about("Prints the look as a line of JSON, and again each time it changes.")]]
Watch {};

struct [[=cli::about("Changes or reads the look of a running mired.")]]
Ctl {
    [[=cli::commands]]
    std::variant<Temperature, Brightness, Filter, Status, Watch> command;
};

// `command` was given --transition without a change to make, so it would
// only print.
struct [[=err::display("--transition is for {change}, not printing it")]]
TransitionWithoutChange {
    std::string_view command;
    // Such as "changing the temperature".
    std::string_view change;
};

// Nothing owns mired's bus name.
struct [[=err::display("mired isn't running")]]
NotRunning {};

// Nothing owns mired's bus name, and the bus can't start mired: `reason`
// is the bus's.
struct [[=err::display("mired isn't running, and D-Bus can't start it: {reason}")]]
CantStart {
    std::string reason;
};

// mired refused the change: `message` is its own.
struct [[=err::display("{message}")]]
Refused {
    std::string message;
};

// mired's object, on its bus name.
auto mired() -> dbus::Target;

// Runs `ctl`'s command on the mired at `target`, over `bus`, whose run() has
// to be running, giving `print` what to print as it goes. Changes are sent
// with auto-start allowed, reads without, whatever `target` says. `watch`
// runs until stopped, or until `print` fails; the others complete once
// they've printed. Fails with NotRunning, CantStart or Refused, with
// `print`'s error if it fails, or with the bus's.
//
// `watch` and `status --json` print the look as one line of JSON:
//
//     {"running":true,"filter":true,"temperature":4000,"brightness":70,"changed":["temperature"]}
//     {"running":false,"changed":["running"]}
//
// `filter`, `temperature` and `brightness` only while mired runs. `watch`'s
// lines name what changed since the last, the first everything;
// `status --json`'s have no `changed`, and say `{"running":false}` instead
// of failing.
auto run(
    Ctl ctl,
    dbus::Bus& bus,
    dbus::Target target,
    std::move_only_function<err::Result<void>(std::string_view)> print
) -> event::Task<>;

// Fails with TransitionWithoutChange if `ctl` says how long a change should
// take but gives none, which run() would ignore.
auto check(const Ctl& ctl) -> err::Result<void>;

// For main: runs `ctl` on the session bus, prints its output or error, and
// returns the exit status: 0, 1 if it failed, or 2 if check() rejects it.
auto execute(Ctl ctl) -> int;

} // namespace mired::ctl
