module;

#include <errno.h>

module mired.daemon;

import std;
import mired.backend;
import mired.color;
import mired.dbus;
import mired.err;
import mired.event;
import mired.log;
import mired.transition;
import mired.wayland;

namespace mired::daemon {

namespace {

// The look, as D-Bus clients see and change it. Every change goes to the
// driver, which moves the outputs to it in a transition.
class [[=dbus::interface(bus_name)]]
Control {
public:
    // Starts moving the outputs to `look`, over `transition`, the duration
    // changes take unless a client says otherwise.
    Control(transition::Driver& driver, backend::Look look, std::chrono::milliseconds transition)
            : driver_(&driver), look_(look), transition_(transition) {
        driver_->request(look_, transition_);
    }

    // The requested temperature, in kelvins, kept while Identity is on.
    // Reads the target, not what a transition shows on the way.
    [[=dbus::property]]
    auto temperature() const -> std::uint32_t {
        return look_.temperature.kelvin();
    }

    // As ApplyTemperature over the default duration.
    auto set_temperature(std::uint32_t kelvin) -> err::Result<void> {
        return apply_temperature(kelvin, -1);
    }

    // Whether the outputs have, or are on their way back to, the
    // compositor's own gamma.
    [[=dbus::property]]
    auto identity() const -> bool {
        return look_.identity;
    }

    // As ApplyIdentity over the default duration.
    auto set_identity(bool value) -> err::Result<void> {
        return apply_identity(value, -1);
    }

    // Sets the temperature and turns Identity off, over `duration_ms`
    // milliseconds: -1 for mired's default, 0 at once, as a dragged slider
    // wants. Fails with color::TemperatureOutOfRange or
    // transition::InvalidDuration, changing nothing.
    [[=dbus::method]]
    auto apply_temperature(std::uint32_t kelvin, std::int32_t duration_ms) -> err::Result<void> {
        auto temperature = color::Temperature::from_kelvin(kelvin);
        if (!temperature) {
            return std::unexpected(std::move(temperature).error());
        }
        const auto duration = duration_of(duration_ms);
        if (!duration) {
            return std::unexpected(duration.error());
        }
        change({.identity = false, .temperature = *temperature}, *duration);
        return {};
    }

    // Turns Identity on or off over `duration_ms`, as for ApplyTemperature.
    [[=dbus::method]]
    auto apply_identity(bool identity, std::int32_t duration_ms) -> err::Result<void> {
        const auto duration = duration_of(duration_ms);
        if (!duration) {
            return std::unexpected(duration.error());
        }
        change({.identity = identity, .temperature = look_.temperature}, *duration);
        return {};
    }

    // Moves the requested temperature by `delta` kelvins, as far as the
    // supported range allows, turns Identity off, and returns the new
    // temperature. The duration is as for ApplyTemperature. Adjusting the
    // requested temperature, not what a transition shows, lets quick steps
    // add up.
    [[=dbus::method,
      =dbus::returns("temperature")]]
    auto adjust_temperature(
        std::int32_t delta,
        std::int32_t duration_ms
    ) -> err::Result<std::uint32_t> {
        const auto duration = duration_of(duration_ms);
        if (!duration) {
            return std::unexpected(duration.error());
        }
        const auto target = std::clamp<std::int64_t>(
            std::int64_t{look_.temperature.kelvin()} + delta,
            color::Temperature::min_kelvin,
            color::Temperature::max_kelvin
        );
        // In range, so it can't fail.
        const auto temperature =
            color::Temperature::from_kelvin(static_cast<std::uint32_t>(target));
        change({.identity = false, .temperature = *temperature}, *duration);
        return look_.temperature.kelvin();
    }

private:
    auto duration_of(std::int32_t milliseconds) const -> err::Result<std::chrono::milliseconds> {
        if (milliseconds == -1) {
            return transition_;
        }
        if (milliseconds < -1) {
            return err::fail(transition::InvalidDuration{.duration_ms = milliseconds});
        }
        return std::chrono::milliseconds(milliseconds);
    }

    // Every request goes to the driver, even for the look already
    // requested, which decides what it changes: it may take back lost
    // outputs, or end a transition sooner.
    auto change(backend::Look look, std::chrono::milliseconds duration) -> void {
        if (look != look_) {
            log::debug(
                {{"identity", look.identity},
                    {"kelvin", look.temperature.kelvin()},
                    {"transition_ms", duration.count()}},
                "changed the look"
            );
        }
        look_ = look;
        driver_->request(look_, duration);
    }

    transition::Driver* driver_;
    backend::Look look_;
    std::chrono::milliseconds transition_;
};

// Asks for the bus name, and says so once it's mired's.
auto take_name(dbus::Bus& bus, bool& reconnecting) -> event::Task<> {
    if (auto taken = co_await event::into_result(bus.request_name(bus_name)); !taken) {
        co_yield ex::with_error(std::move(taken).error());
    }
    if (reconnecting) {
        log::info({{"name", bus_name}}, "back on the session bus");
        reconnecting = false;
    } else {
        log::info({{"name", bus_name}}, "on the session bus");
    }
}

// Keeps `control` on the session bus, connecting again after a wait
// whenever the connection is lost or the bus can't be reached, until
// stopped. Fails if another connection has the name, if the bus refuses it
// some other way while connected, or if it can't wait.
auto stay_on_the_bus(Services services, Control& control) -> event::Task<> {
    int retry = 0;
    // Whether the bus has been missing since it was last there; each outage
    // gets one warning.
    bool missing = false;
    while (true) {
        if (auto bus = services.connect_bus()) {
            retry = 0;
            auto object = dbus::Object<Control>::add(*bus, object_path, control);
            if (!object) {
                co_yield ex::with_error(std::move(object).error());
            }
            auto served =
                co_await event::into_result(ex::when_all(bus->run(), take_name(*bus, missing)));
            // Never succeeds: run() only ends by failing or being stopped. A
            // failure with the connection still open is the bus refusing
            // something, such as the name (NameTaken), which another try
            // wouldn't change.
            if (bus->is_open()) {
                co_yield ex::with_error(std::move(served).error());
            }
            log::warning(
                {{"error", served.error()}},
                "lost the session bus; reconnecting when it's back"
            );
            missing = true;
        } else if (!missing) {
            log::warning(
                {{"error", bus.error()}},
                "can't reach the session bus; running without D-Bus until it's there"
            );
            missing = true;
        } else {
            log::debug({{"error", bus.error()}}, "still can't reach the session bus");
        }
        auto waited = co_await event::into_result(
            event::sleep_until(std::chrono::steady_clock::now() + services.backoff.wait(retry))
        );
        if (!waited) {
            co_yield ex::with_error(std::move(waited).error());
        }
        ++retry;
    }
}

// Waits for `shutdown`, records how to shut down in `how`, then stops
// `stop`.
auto then_stop(
    event::Task<Shutdown> shutdown,
    Shutdown& how,
    ex::inplace_stop_source& stop
) -> event::Task<> {
    auto asked = co_await event::into_result(std::move(shutdown));
    if (!asked) {
        co_yield ex::with_error(std::move(asked).error());
    }
    how = *asked;
    stop.request_stop();
}

// Runs `task`, then stops `end`.
auto then_end(event::Task<> task, ex::inplace_stop_source& end) -> event::Task<> {
    if (auto done = co_await event::into_result(std::move(task)); !done) {
        co_yield ex::with_error(std::move(done).error());
    }
    end.request_stop();
}

auto log_hurry(event::Task<> hurry) -> event::Task<> {
    if (auto hurried = co_await event::into_result(std::move(hurry)); !hurried) {
        co_yield ex::with_error(std::move(hurried).error());
    }
    log::info("told again to stop; leaving without waiting for the compositor");
}

// Moves the outputs back to the compositor's gamma over `duration`.
auto transition_out(
    transition::Driver& driver,
    std::chrono::milliseconds duration
) -> event::Task<> {
    // Identity takes no lost outputs back, so they aren't taken only to be
    // given up.
    driver.request(backend::Look{}, duration);
    // The outputs show the compositor's gamma already: nothing to move.
    if (!driver.ends()) {
        co_return;
    }
    log::info({{"transition_ms", duration.count()}}, "moving back to the compositor's gamma");
    if (auto finished = co_await event::into_result(driver.finish()); !finished) {
        co_yield ex::with_error(std::move(finished).error());
    }
}

// Whether `error` is the compositor closing the connection: it quit, which
// is how a session normally ends, or it crashed. Either way the session is
// over, and the outputs have the compositor's gamma again.
auto compositor_left(const err::Error& error) -> bool {
    const auto* lost = error.as<wayland::ConnectionLost>();
    return lost != nullptr
           && (lost->code == err::Errno{EPIPE} || lost->code == err::Errno{ECONNRESET});
}

auto starting_look(const Settings& settings) -> backend::Look {
    if (!settings.temperature) {
        return {};
    }
    return {.identity = false, .temperature = *settings.temperature};
}

// Starts the transition to the starting look, says mired is ready once its
// first frame has reached the compositor, and serves the look on the bus,
// until stopped.
auto serve(
    Settings settings,
    Services services,
    backend::WlrGammaControl& gamma,
    transition::Driver& driver
) -> event::Task<> {
    Control control(driver, starting_look(settings), settings.transition);
    if (settings.temperature) {
        log::info(
            {{"kelvin", settings.temperature->kelvin()},
                {"transition_ms", settings.transition.count()}},
            "moving to the starting colour temperature"
        );
    } else {
        log::info("started without a colour temperature; the outputs keep their gamma");
    }
    // The first frame went out with the request, so this is the
    // transition under way, with every output's control taken.
    co_await gamma.settled();
    if (auto ready = services.ready(); !ready) {
        co_yield ex::with_error(std::move(ready).error());
    }

    // The bus comes last, so its name being there means mired works.
    if (auto served = co_await event::into_result(stay_on_the_bus(services, control)); !served) {
        co_yield ex::with_error(std::move(served).error());
    }
}

// Waits until the compositor is known to have wlr-gamma-control, then
// serves while the driver sends the transitions' frames, until stopped.
auto start_and_serve(
    Settings settings,
    Services services,
    backend::WlrGammaControl& gamma,
    transition::Driver& driver
) -> event::Task<> {
    if (auto ready = co_await event::into_result(gamma.ready()); !ready) {
        co_yield ex::with_error(std::move(ready).error());
    }
    // If either fails, when_all stops the other.
    auto served = co_await event::into_result(
        ex::when_all(driver.run(), serve(settings, services, gamma, driver))
    );
    if (!served) {
        co_yield ex::with_error(std::move(served).error());
    }
}

// Moves the outputs back to the compositor's gamma as `how` says, gives
// every output's gamma back, and waits until the compositor has restored
// it.
auto give_back(
    Settings settings,
    Shutdown how,
    std::optional<backend::WlrGammaControl>& gamma,
    std::optional<transition::Driver>& driver,
    wayland::Connection& wayland
) -> event::Task<> {
    // An instant one would only do what giving the gamma back does.
    if (how == Shutdown::transition && settings.transition > std::chrono::milliseconds(0)) {
        auto moved = co_await event::into_result(transition_out(*driver, settings.transition));
        if (!moved) {
            co_yield ex::with_error(std::move(moved).error());
        }
    }
    // Destroying the controls gives each output's gamma back; once the
    // compositor has answered a roundtrip, it has restored them.
    driver.reset();
    gamma.reset();
    co_await wayland.roundtrip();
    log::info("shut down; the outputs have the compositor's gamma again");
}

auto operate(
    Settings settings,
    Services services,
    event::Task<Shutdown> shutdown,
    event::Task<> hurry,
    ex::inplace_stop_source& end_connection
) -> event::Task<> {
    std::optional<backend::WlrGammaControl> gamma(std::in_place, services.wayland);
    // Before anything goes out, so a shutdown that comes first finds
    // nothing to move back.
    std::optional<transition::Driver> driver(std::in_place, transition::Screen::of(*gamma));
    auto how = Shutdown::immediate;
    // `shutdown` is awaited from the start, so a compositor that doesn't
    // answer can't keep mired from hearing it. If either fails, when_all
    // stops the other.
    ex::inplace_stop_source stop_serving;
    auto served = co_await event::into_result(
        ex::when_all(
            event::until_ended(start_and_serve(settings, services, *gamma, *driver), stop_serving),
            then_stop(std::move(shutdown), how, stop_serving)
        )
    );
    if (!served) {
        co_yield ex::with_error(std::move(served).error());
    }
    // `hurry` ends whatever wait on the compositor is left: once mired
    // exits, the compositor gives the gamma back as it handles the
    // disconnect anyway.
    ex::inplace_stop_source stop_leaving;
    auto left = co_await event::into_result(
        ex::when_all(
            event::until_ended(
                then_end(give_back(settings, how, gamma, driver, services.wayland), stop_leaving),
                stop_leaving
            ),
            event::until_ended(then_end(log_hurry(std::move(hurry)), stop_leaving), stop_leaving)
        )
    );
    if (!left) {
        co_yield ex::with_error(std::move(left).error());
    }
    end_connection.request_stop();
}

} // namespace

auto Backoff::wait(int retry) const -> std::chrono::milliseconds {
    const auto grown = std::chrono::duration<double, std::milli>(first) * std::pow(factor, retry);
    if (grown >= longest) {
        return longest;
    }
    return std::chrono::floor<std::chrono::milliseconds>(grown);
}

auto run(
    Settings settings,
    Services services,
    event::Task<Shutdown> shutdown,
    event::Task<> hurry
) -> event::Task<> {
    ex::inplace_stop_source end_connection;
    // If either fails, when_all stops the other.
    auto outcome = co_await event::into_result(
        ex::when_all(
            event::until_ended(services.wayland.run(), end_connection),
            operate(settings, services, std::move(shutdown), std::move(hurry), end_connection)
        )
    );
    if (!outcome) {
        if (compositor_left(outcome.error())) {
            log::info("the compositor closed the connection; stopping");
        } else {
            co_yield ex::with_error(std::move(outcome).error());
        }
    }
}

auto exit_status(const err::Error& error) -> int {
    for (const auto* cause = &error; cause != nullptr; cause = cause->source()) {
        if (cause->is<backend::GammaControlUnsupported>()) {
            return 3;
        }
    }
    return 1;
}

} // namespace mired::daemon
