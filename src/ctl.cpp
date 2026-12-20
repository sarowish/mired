module mired.ctl;

import std;
import mired.cli;
import mired.color;
import mired.control;
import mired.dbus;
import mired.err;
import mired.event;
import mired.io;

namespace mired::ctl {

namespace {

using Interface = control::Interface;
// run()'s `print`, as it hands it to the tasks it awaits, which end before
// it does.
using Print = std::function_ref<err::Result<void>(std::string_view)>;

// The duration to send for `transition`: -1 for mired's default. The
// command line keeps durations within what D-Bus can say.
auto duration_ms(const std::optional<std::chrono::milliseconds>& transition) -> std::int32_t {
    return transition ? static_cast<std::int32_t>(transition->count()) : -1;
}

// Whether the filter is on, as `filter` prints it, from Identity.
auto filter_text(bool identity) -> std::string_view {
    return identity ? "off" : "on";
}

// A gamma as ctl prints it: to 6 significant digits, so a product such as
// 1.1 × 1.1 prints as 1.21.
auto gamma_text(double gamma) -> std::string {
    return std::format("{:.6g}", gamma);
}

// `gamma`, as mired gave it, if ctl can print it: any finite number, even
// outside the range mired takes now, as a later mired might. Fails with
// GammaNotFinite for NaN or an infinity, which would print as `nan` or `inf`,
// neither of them JSON.
auto printable(double gamma) -> err::Result<double> {
    if (!std::isfinite(gamma)) {
        return err::fail(GammaNotFinite{.gamma = gamma});
    }
    return gamma;
}

// Whether `error` is the bus saying nothing owns the name called, as
// dbus-broker and dbus-daemon answer calls without auto-start.
auto is_unowned(const err::Error& error) -> bool {
    const auto* failed = error.as<dbus::CallFailed>();
    return failed != nullptr && failed->error == "org.freedesktop.DBus.Error.NameHasNoOwner";
}

// The look as `watch` and `status --json` print it, the gamma already as
// gamma_text() writes it, so two looks that print the same are the same.
// Only `running` is known while mired isn't running.
struct Look {
    bool running = false;
    std::optional<bool> filter = {};
    std::optional<std::uint32_t> temperature = {};
    std::optional<std::uint32_t> brightness = {};
    std::optional<std::string> gamma = {};

    auto operator==(const Look&) const -> bool = default;

    // Takes in what `values` say; others stay as they were. Fails with
    // GammaNotFinite, taking in nothing, if they give a gamma ctl can't print.
    auto update(const dbus::Properties& values) -> err::Result<void> {
        // First, so a failure takes in nothing.
        if (const auto value = dbus::value_of<^^Interface::gamma>(values)) {
            auto checked = printable(*value);
            if (!checked) {
                return std::unexpected(std::move(checked).error());
            }
            gamma = gamma_text(*checked);
        }
        if (const auto identity = dbus::value_of<^^Interface::identity>(values)) {
            filter = !*identity;
        }
        if (const auto kelvin = dbus::value_of<^^Interface::temperature>(values)) {
            temperature = *kelvin;
        }
        if (const auto percent = dbus::value_of<^^Interface::brightness>(values)) {
            brightness = *percent;
        }
        return {};
    }
};

// What differs from `before` to `after`, as `changed` lists it: `running`,
// and each value `after` has that `before` didn't, or had otherwise.
// Everything, without a `before`.
auto changes(
    const std::optional<Look>& before,
    const Look& after
) -> std::vector<std::string_view> {
    std::vector<std::string_view> changed;
    if (!before || before->running != after.running) {
        changed.push_back("running");
    }
    if (after.filter && (!before || before->filter != after.filter)) {
        changed.push_back("filter");
    }
    if (after.temperature && (!before || before->temperature != after.temperature)) {
        changed.push_back("temperature");
    }
    if (after.brightness && (!before || before->brightness != after.brightness)) {
        changed.push_back("brightness");
    }
    if (after.gamma && (!before || before->gamma != after.gamma)) {
        changed.push_back("gamma");
    }
    return changed;
}

// `look` as one line of JSON, with `changed` unless it's null.
auto json(const Look& look, const std::vector<std::string_view>* changed) -> std::string {
    auto line = std::format("{{\"running\":{}", look.running);
    if (look.filter) {
        line += std::format(",\"filter\":{}", *look.filter);
    }
    if (look.temperature) {
        line += std::format(",\"temperature\":{}", *look.temperature);
    }
    if (look.brightness) {
        line += std::format(",\"brightness\":{}", *look.brightness);
    }
    if (look.gamma) {
        line += std::format(",\"gamma\":{}", *look.gamma);
    }
    if (changed != nullptr) {
        line += ",\"changed\":[";
        for (std::size_t i = 0; i < changed->size(); ++i) {
            line += std::format("{}\"{}\"", i == 0 ? "" : ",", (*changed)[i]);
        }
        line += "]";
    }
    return line + "}\n";
}

// Whether `error` says a call got no answer: its callee left first, or took
// too long.
auto is_unanswered(const err::Error& error) -> bool {
    const auto* failed = error.as<dbus::CallFailed>();
    return failed != nullptr && failed->error == "org.freedesktop.DBus.Error.NoReply";
}

// Everything mired's object says, or nullopt if mired isn't running.
auto read_all(
    dbus::Bus& bus,
    const dbus::Target& read
) -> event::Task<std::optional<dbus::Snapshot>> {
    auto snapshot = co_await event::into_result(dbus::get_all<Interface>(bus, read));
    // Once more, in case mired left before answering: the bus then sends
    // the call on to whoever owns the name, if anyone does. A hung mired
    // doesn't answer either time.
    if (!snapshot && is_unanswered(snapshot.error())) {
        snapshot = co_await event::into_result(dbus::get_all<Interface>(bus, read));
    }
    if (!snapshot) {
        if (is_unowned(snapshot.error())) {
            co_return std::nullopt;
        }
        co_yield ex::with_error(std::move(snapshot).error());
    }
    co_return std::move(*snapshot);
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
            std::get<By>(*command.value).delta,
            duration
        )
    );
    if (!moved) {
        co_yield ex::with_error(std::move(moved).error());
    }
    co_return std::format("{}\n", *moved);
}

auto perform(
    const Brightness& command,
    dbus::Bus& bus,
    const dbus::Target& target
) -> event::Task<std::string> {
    if (!command.value) {
        auto percent = co_await event::into_result(dbus::get<^^Interface::brightness>(bus, target));
        if (!percent) {
            co_yield ex::with_error(std::move(percent).error());
        }
        co_return std::format("{}\n", *percent);
    }
    const auto duration = duration_ms(command.transition);
    if (const auto* to = std::get_if<color::Brightness>(&*command.value)) {
        auto applied = co_await event::into_result(
            dbus::call<^^Interface::apply_brightness>(bus, target, to->percent(), duration)
        );
        if (!applied) {
            co_yield ex::with_error(std::move(applied).error());
        }
        co_return std::format("{}\n", to->percent());
    }
    // The brightness it ends at, which the range may have stopped short.
    auto moved = co_await event::into_result(
        dbus::call<^^Interface::adjust_brightness>(
            bus,
            target,
            std::get<By>(*command.value).delta,
            duration
        )
    );
    if (!moved) {
        co_yield ex::with_error(std::move(moved).error());
    }
    co_return std::format("{}\n", *moved);
}

auto perform(
    const Gamma& command,
    dbus::Bus& bus,
    const dbus::Target& target
) -> event::Task<std::string> {
    if (!command.value) {
        auto value = co_await event::into_result(dbus::get<^^Interface::gamma>(bus, target));
        if (!value) {
            co_yield ex::with_error(std::move(value).error());
        }
        auto gamma = printable(*value);
        if (!gamma) {
            co_yield ex::with_error(std::move(gamma).error());
        }
        co_return std::format("{}\n", gamma_text(*gamma));
    }
    const auto duration = duration_ms(command.transition);
    if (const auto* to = std::get_if<color::Gamma>(&*command.value)) {
        auto applied = co_await event::into_result(
            dbus::call<^^Interface::apply_gamma>(bus, target, to->value(), duration)
        );
        if (!applied) {
            co_yield ex::with_error(std::move(applied).error());
        }
        co_return std::format("{}\n", gamma_text(to->value()));
    }
    // The gamma it ends at, which the range may have stopped short.
    auto moved = co_await event::into_result(
        dbus::call<^^Interface::adjust_gamma>(
            bus,
            target,
            std::get<Times>(*command.value).factor,
            duration
        )
    );
    if (!moved) {
        co_yield ex::with_error(std::move(moved).error());
    }
    auto gamma = printable(*moved);
    if (!gamma) {
        co_yield ex::with_error(std::move(gamma).error());
    }
    co_return std::format("{}\n", gamma_text(*gamma));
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
    const Status& command,
    dbus::Bus& bus,
    const dbus::Target& target
) -> event::Task<std::string> {
    // Every value from one reply, so from the same moment.
    auto snapshot = co_await event::into_result(read_all(bus, target));
    if (!snapshot) {
        co_yield ex::with_error(std::move(snapshot).error());
    }
    if (command.json) {
        Look look;
        if (*snapshot) {
            look.running = true;
            if (auto updated = look.update((*snapshot)->values); !updated) {
                co_yield ex::with_error(std::move(updated).error());
            }
        }
        co_return json(look, nullptr);
    }
    if (!*snapshot) {
        co_yield ex::with_error(err::Error(NotRunning{}));
    }
    const auto& values = (*snapshot)->values;
    auto identity = dbus::require<^^Interface::identity>(values);
    if (!identity) {
        co_yield ex::with_error(std::move(identity).error());
    }
    auto kelvin = dbus::require<^^Interface::temperature>(values);
    if (!kelvin) {
        co_yield ex::with_error(std::move(kelvin).error());
    }
    auto percent = dbus::require<^^Interface::brightness>(values);
    if (!percent) {
        co_yield ex::with_error(std::move(percent).error());
    }
    auto gamma = dbus::require<^^Interface::gamma>(values).and_then(&printable);
    if (!gamma) {
        co_yield ex::with_error(std::move(gamma).error());
    }
    co_return std::format(
        "filter       {}\ntemperature  {} K\nbrightness   {} %\ngamma        {}\n",
        filter_text(*identity),
        *kelvin,
        *percent,
        gamma_text(*gamma)
    );
}

// Follows mired's look as it changes, and as mired comes and goes: signals
// from mired say what changed, and when its name changes owner, everything
// is read again. Each reading prints a line if the look changed.
auto perform(
    const Watch&,
    dbus::Bus& bus,
    const dbus::Target& target,
    Print print
) -> event::Task<> {
    // Subscribed before the first reading, so no change falls between.
    auto signals = co_await event::into_result(
        dbus::Subscription::add(
            bus,
            {
                {
                    .sender = "org.freedesktop.DBus",
                    .path = "/org/freedesktop/DBus",
                    .interface = "org.freedesktop.DBus",
                    .member = "NameOwnerChanged",
                    .arg0 = target.destination,
                },
                {
                    .sender = target.destination,
                    .path = target.path,
                    .interface = "org.freedesktop.DBus.Properties",
                    .member = "PropertiesChanged",
                    // The interface's name, which is mired's bus name.
                    .arg0 = control::bus_name,
                },
            }
        )
    );
    if (!signals) {
        co_yield ex::with_error(std::move(signals).error());
    }

    std::optional<Look> shown;
    Look look;
    // The unique name of the connection the last reading came from, none if
    // mired wasn't running, and the reading's serial number: older signals
    // say less.
    std::optional<std::string> owner;
    std::uint64_t read_at = 0;
    // Prints a line if the look changed since the last.
    const auto show = [&] -> err::Result<void> {
        const auto changed = changes(shown, look);
        if (changed.empty()) {
            return {};
        }
        shown = look;
        return print(json(look, &changed));
    };
    const auto take = [&](std::optional<dbus::Snapshot> snapshot) -> err::Result<void> {
        look = Look{};
        owner.reset();
        if (snapshot) {
            look.running = true;
            owner = std::move(snapshot->sender);
            read_at = snapshot->serial;
            return look.update(snapshot->values);
        }
        return {};
    };

    auto first = co_await event::into_result(read_all(bus, target));
    if (!first) {
        co_yield ex::with_error(std::move(first).error());
    }
    if (auto taken = take(std::move(*first)); !taken) {
        co_yield ex::with_error(std::move(taken).error());
    }
    // Shows the first reading, then what each signal changed, if anything.
    while (true) {
        if (auto printed = show(); !printed) {
            co_yield ex::with_error(std::move(printed).error());
        }
        auto signal = co_await event::into_result(signals->next());
        if (!signal) {
            co_yield ex::with_error(std::move(signal).error());
        }
        if (dbus::member_of(*signal) == "NameOwnerChanged") {
            auto change = dbus::read_owner_change(*signal);
            if (!change) {
                co_yield ex::with_error(std::move(change).error());
            }
            // Owner changes arrive in the order they happened. If this one
            // starts from an owner other than the one the last reading came
            // from, it happened before that reading, so it's out of date.
            if (change->old_owner != owner.value_or("")) {
                continue;
            }
            std::optional<dbus::Snapshot> reading;
            if (!change->new_owner.empty()) {
                auto read = co_await event::into_result(read_all(bus, target));
                if (!read) {
                    co_yield ex::with_error(std::move(read).error());
                }
                reading = std::move(*read);
            }
            if (auto taken = take(std::move(reading)); !taken) {
                co_yield ex::with_error(std::move(taken).error());
            }
        } else {
            auto changed = dbus::read_changes<Interface>(*signal);
            if (!changed) {
                co_yield ex::with_error(std::move(changed).error());
            }
            // From an owner that's gone, or older than the last reading.
            if (!owner || changed->sender != *owner || changed->serial <= read_at) {
                continue;
            }
            if (auto updated = look.update(changed->values); !updated) {
                co_yield ex::with_error(std::move(updated).error());
            }
        }
    }
}

// Whether `command` changes the look, which may start mired, rather than
// reading it.
auto is_change(const Temperature& command) -> bool {
    return command.value.has_value();
}

auto is_change(const Brightness& command) -> bool {
    return command.value.has_value();
}

auto is_change(const Gamma& command) -> bool {
    return command.value.has_value();
}

auto is_change(const Filter& command) -> bool {
    return command.state.has_value();
}

auto is_change(const Status&) -> bool {
    return false;
}

auto is_change(const Watch&) -> bool {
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
    // With auto-start, dbus-broker says so when starting mired failed.
    if (is_unowned(error)) {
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

// Runs `command`, then prints what it completed with.
auto print_after(event::Task<std::string> command, Print print) -> event::Task<> {
    auto output = co_await event::into_result(std::move(command));
    if (!output) {
        co_yield ex::with_error(std::move(output).error());
    }
    if (auto printed = print(*output); !printed) {
        co_yield ex::with_error(std::move(printed).error());
    }
}

// A command that completes prints its output once it has.
template <typename Command>
auto perform_and_print(
    const Command& command,
    dbus::Bus& bus,
    const dbus::Target& target,
    Print print
) -> event::Task<> {
    return print_after(perform(command, bus, target), print);
}

// Runs `watch`, which prints as it goes.
auto perform_and_print(
    const Watch& watch,
    dbus::Bus& bus,
    const dbus::Target& target,
    Print print
) -> event::Task<> {
    return perform(watch, bus, target, print);
}

// Reads `text`: whole digits as a Value, made by `from`, which fails if it's
// out of range, or the same after `+` or `-` as a move. Fails with an
// Expected otherwise.
template <typename Value, typename Expected>
auto parse_change(
    std::string_view text,
    err::Result<Value> (*from)(std::uint32_t)
) -> err::Result<std::variant<Value, By>> {
    const auto expected = [] {
        return err::fail(Expected{});
    };
    if (text.empty()) {
        return expected();
    }
    const bool relative = text.front() == '+' || text.front() == '-';
    const auto digits = relative ? text.substr(1) : text;
    // from_chars would take a second sign.
    if (digits.empty() || !std::ranges::all_of(digits, [](char c) { return '0' <= c && c <= '9'; }))
    {
        return expected();
    }
    const auto* end = digits.data() + digits.size();
    if (relative) {
        std::int32_t delta = 0;
        if (std::from_chars(digits.data(), end, delta).ec != std::errc{}) {
            return expected();
        }
        return By{.delta = text.front() == '-' ? -delta : delta};
    }
    std::uint32_t number = 0;
    if (std::from_chars(digits.data(), end, number).ec != std::errc{}) {
        return expected();
    }
    auto value = from(number);
    if (!value) {
        return std::unexpected(std::move(value).error());
    }
    return *value;
}

// Runs `task`, then stops `end`.
auto then_end(event::Task<> task, ex::inplace_stop_source& end) -> event::Task<> {
    if (auto done = co_await event::into_result(std::move(task)); !done) {
        co_yield ex::with_error(std::move(done).error());
    }
    end.request_stop();
}

} // namespace

auto parse_temperature_change(std::string text) -> err::Result<TemperatureChange> {
    return parse_change<color::Temperature, ExpectedTemperatureChange>(
        text,
        &color::Temperature::from_kelvin
    );
}

auto parse_brightness_change(std::string text) -> err::Result<BrightnessChange> {
    return parse_change<color::Brightness, ExpectedBrightnessChange>(
        text,
        &color::Brightness::from_percent
    );
}

auto parse_gamma_change(std::string text) -> err::Result<GammaChange> {
    const auto expected = [] {
        return err::fail(ExpectedGammaChange{});
    };
    const std::string_view given = text;
    const bool multiplies = given.starts_with('x');
    const bool divides = given.starts_with('/');
    const auto number = cli::parse_number(multiplies || divides ? given.substr(1) : given);
    if (!number) {
        return expected();
    }
    if (multiplies || divides) {
        if (*number <= 0) {
            return err::fail(color::InvalidGammaFactor{.factor = *number});
        }
        return Times{.factor = multiplies ? *number : 1 / *number};
    }
    auto gamma = color::Gamma::from_value(*number);
    if (!gamma) {
        return std::unexpected(std::move(gamma).error());
    }
    return *gamma;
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
    if (const auto* brightness = std::get_if<Brightness>(&ctl.command);
        brightness != nullptr && brightness->transition && !brightness->value)
    {
        return err::fail(
            TransitionWithoutChange{
                .command = "brightness",
                .change = "changing the brightness",
            }
        );
    }
    if (const auto* gamma = std::get_if<Gamma>(&ctl.command);
        gamma != nullptr && gamma->transition && !gamma->value)
    {
        return err::fail(
            TransitionWithoutChange{
                .command = "gamma",
                .change = "changing the gamma",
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

auto run(
    Ctl ctl,
    dbus::Bus& bus,
    dbus::Target target,
    std::move_only_function<err::Result<void>(std::string_view)> print
) -> event::Task<> {
    auto done = co_await event::into_result(
        std::visit(
            [&](const auto& command) {
                target.start = is_change(command);
                return perform_and_print(command, bus, target, print);
            },
            ctl.command
        )
    );
    if (!done) {
        co_yield ex::with_error(explain(std::move(done).error(), target.start));
    }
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
    ex::inplace_stop_source end;
    // If the command fails, when_all stops the bus. io::print doesn't
    // buffer, so watch's lines reach status bars at once.
    const auto outcome = loop->run(
        ex::when_all(
            event::until_ended(bus->run(), end),
            then_end(run(std::move(ctl), *bus, mired(), io::print), end)
        )
    );
    if (!outcome) {
        return fail(outcome.error());
    }
    return 0;
}

} // namespace mired::ctl
