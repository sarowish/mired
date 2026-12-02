module mired.ctl;

import std;
import mired.color;
import mired.control;
import mired.dbus;
import mired.err;
import mired.event;
import mired.io;

namespace mired::ctl {

namespace {

using Interface = control::Interface;

// The duration to send for `transition`: -1 for mired's default. The
// command line keeps durations within what D-Bus can say.
auto duration_ms(const std::optional<std::chrono::milliseconds>& transition) -> std::int32_t {
    return transition ? static_cast<std::int32_t>(transition->count()) : -1;
}

// Whether the filter is on, as `filter` prints it, from Identity.
auto filter_text(bool identity) -> std::string_view {
    return identity ? "off" : "on";
}

auto perform(
    const Temperature& command,
    dbus::Bus& bus,
    const dbus::Target& target
) -> event::Task<std::string> {
    if (!command.value) {
        auto kelvin = co_await event::into_result(dbus::get<^^Interface::temperature>(bus, target));
        if (!kelvin) {
            co_yield ex::with_error(std::move(kelvin).error());
        }
        co_return std::format("{}\n", *kelvin);
    }
    const auto duration = duration_ms(command.transition);
    if (const auto* to = std::get_if<color::Temperature>(&*command.value)) {
        auto applied = co_await event::into_result(
            dbus::call<^^Interface::apply_temperature>(bus, target, to->kelvin(), duration)
        );
        if (!applied) {
            co_yield ex::with_error(std::move(applied).error());
        }
        co_return std::format("{}\n", to->kelvin());
    }
    // The temperature it ends at, which the range may have stopped short.
    auto moved = co_await event::into_result(
        dbus::call<^^Interface::adjust_temperature>(
            bus,
            target,
            std::get<By>(*command.value).kelvin,
            duration
        )
    );
    if (!moved) {
        co_yield ex::with_error(std::move(moved).error());
    }
    co_return std::format("{}\n", *moved);
}

auto perform(
    const Filter& command,
    dbus::Bus& bus,
    const dbus::Target& target
) -> event::Task<std::string> {
    if (!command.state) {
        auto identity = co_await event::into_result(dbus::get<^^Interface::identity>(bus, target));
        if (!identity) {
            co_yield ex::with_error(std::move(identity).error());
        }
        co_return std::format("{}\n", filter_text(*identity));
    }
    const auto duration = duration_ms(command.transition);
    if (*command.state == Switch::toggle) {
        // What it toggled to, which another client may have changed since
        // it was last read.
        auto identity = co_await event::into_result(
            dbus::call<^^Interface::toggle_identity>(bus, target, duration)
        );
        if (!identity) {
            co_yield ex::with_error(std::move(identity).error());
        }
        co_return std::format("{}\n", filter_text(*identity));
    }
    const bool identity = *command.state == Switch::off;
    auto applied = co_await event::into_result(
        dbus::call<^^Interface::apply_identity>(bus, target, identity, duration)
    );
    if (!applied) {
        co_yield ex::with_error(std::move(applied).error());
    }
    co_return std::format("{}\n", filter_text(identity));
}

auto perform(
    const Status&,
    dbus::Bus& bus,
    const dbus::Target& target
) -> event::Task<std::string> {
    auto identity = co_await event::into_result(dbus::get<^^Interface::identity>(bus, target));
    if (!identity) {
        co_yield ex::with_error(std::move(identity).error());
    }
    auto kelvin = co_await event::into_result(dbus::get<^^Interface::temperature>(bus, target));
    if (!kelvin) {
        co_yield ex::with_error(std::move(kelvin).error());
    }
    co_return std::format("filter       {}\ntemperature  {} K\n", filter_text(*identity), *kelvin);
}

// Whether `command` changes the look, which may start mired, rather than
// reading it.
auto is_change(const Temperature& command) -> bool {
    return command.value.has_value();
}

auto is_change(const Filter& command) -> bool {
    return command.state.has_value();
}

auto is_change(const Status&) -> bool {
    return false;
}

// `error` as the user should see it, from a call to mired's name that
// allowed auto-start or not (`start`): what the bus says when nothing owns
// the name, and mired's own refusals as just their message.
auto explain(err::Error error, bool start) -> err::Error {
    const auto* failed = error.as<dbus::CallFailed>();
    if (failed == nullptr) {
        return error;
    }
    // Without auto-start, from dbus-broker and dbus-daemon. With it, from
    // dbus-broker when starting mired failed.
    if (failed->error == "org.freedesktop.DBus.Error.NameHasNoOwner") {
        if (!start) {
            return err::Error(NotRunning{});
        }
        return err::Error(CantStart{.reason = failed->message});
    }
    // With auto-start, for a name no service file provides.
    if (failed->error == "org.freedesktop.DBus.Error.ServiceUnknown") {
        return err::Error(CantStart{.reason = failed->message});
    }
    if (failed->error.starts_with(std::format("{}.Error.", control::bus_name))) {
        return err::Error(Refused{.message = failed->message});
    }
    return error;
}

// Runs `task`, keeping what it completes with in `output`, then stops
// `end`.
auto then_end(
    event::Task<std::string> task,
    std::string& output,
    ex::inplace_stop_source& end
) -> event::Task<> {
    auto done = co_await event::into_result(std::move(task));
    if (!done) {
        co_yield ex::with_error(std::move(done).error());
    }
    output = std::move(*done);
    end.request_stop();
}

} // namespace

auto parse_change(std::string text) -> err::Result<TemperatureChange> {
    const auto expected = [] {
        return err::fail(ExpectedChange{});
    };
    if (text.empty()) {
        return expected();
    }
    const bool relative = text.front() == '+' || text.front() == '-';
    const std::string_view digits = relative ? std::string_view(text).substr(1) : text;
    // from_chars would take a second sign.
    if (digits.empty() || !std::ranges::all_of(digits, [](char c) { return '0' <= c && c <= '9'; }))
    {
        return expected();
    }
    const auto* end = digits.data() + digits.size();
    if (relative) {
        std::int32_t kelvin = 0;
        if (std::from_chars(digits.data(), end, kelvin).ec != std::errc{}) {
            return expected();
        }
        return By{.kelvin = text.front() == '-' ? -kelvin : kelvin};
    }
    std::uint32_t kelvin = 0;
    if (std::from_chars(digits.data(), end, kelvin).ec != std::errc{}) {
        return expected();
    }
    auto temperature = color::Temperature::from_kelvin(kelvin);
    if (!temperature) {
        return std::unexpected(std::move(temperature).error());
    }
    return *temperature;
}

auto check(const Ctl& ctl) -> err::Result<void> {
    if (const auto* temperature = std::get_if<Temperature>(&ctl.command);
        temperature != nullptr && temperature->transition && !temperature->value)
    {
        return err::fail(
            TransitionWithoutChange{
                .command = "temperature",
                .change = "changing the temperature",
            }
        );
    }
    if (const auto* filter = std::get_if<Filter>(&ctl.command);
        filter != nullptr && filter->transition && !filter->state)
    {
        return err::fail(
            TransitionWithoutChange{
                .command = "filter",
                .change = "turning the filter on or off",
            }
        );
    }
    return {};
}

auto mired() -> dbus::Target {
    return {.destination = control::bus_name, .path = control::object_path};
}

auto run(Ctl ctl, dbus::Bus& bus, dbus::Target target) -> event::Task<std::string> {
    auto output = co_await event::into_result(
        std::visit(
            [&](const auto& command) {
                target.start = is_change(command);
                return perform(command, bus, target);
            },
            ctl.command
        )
    );
    if (!output) {
        co_yield ex::with_error(explain(std::move(output).error(), target.start));
    }
    co_return std::move(*output);
}

auto execute(Ctl ctl) -> int {
    const auto fail = [](const err::Error& error) {
        io::print_error(std::format("error: {}\n", error));
        return 1;
    };
    if (auto checked = check(ctl); !checked) {
        const auto* misuse = checked.error().as<TransitionWithoutChange>();
        // As main prints a misused command line, with 2 for it.
        io::print_error(
            std::format(
                "error: {}\n\nTry 'mired ctl {} --help' for more information.\n",
                checked.error(),
                misuse != nullptr ? misuse->command : ""
            )
        );
        return 2;
    }
    auto loop = event::Loop::create();
    if (!loop) {
        return fail(loop.error());
    }
    auto bus = dbus::Bus::user();
    if (!bus) {
        return fail(bus.error());
    }
    std::string output;
    ex::inplace_stop_source end;
    // If the command fails, when_all stops the bus.
    const auto outcome = loop->run(
        ex::when_all(
            event::until_ended(bus->run(), end),
            then_end(run(std::move(ctl), *bus, mired()), output, end)
        )
    );
    if (!outcome) {
        return fail(outcome.error());
    }
    if (auto printed = io::print(output); !printed) {
        return fail(printed.error());
    }
    return 0;
}

} // namespace mired::ctl
