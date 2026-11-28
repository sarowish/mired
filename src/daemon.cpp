module mired.daemon;

import std;
import mired.backend;
import mired.color;
import mired.err;
import mired.event;
import mired.log;
import mired.wayland;

namespace mired::daemon {

namespace {

struct Forward {
    ex::inplace_stop_source* to;

    auto operator()() const noexcept -> void {
        to->request_stop();
    }
};

// Runs the connection until `end` is asked to stop, or until this is
// stopped.
auto serve(wayland::Connection& connection, ex::inplace_stop_source& end) -> event::Task<> {
    const auto stop = co_await ex::read_env(ex::get_stop_token);
    const ex::stop_callback_for_t<decltype(stop), Forward> forward(stop, Forward{&end});
    auto served = co_await event::into_result(
        ex::write_env(connection.run(), ex::prop(ex::get_stop_token, end.get_token()))
        | ex::upon_stopped([]() noexcept {})
    );
    if (!served) {
        co_yield ex::with_error(std::move(served).error());
    }
}

auto starting_look(const Settings& settings) -> backend::Look {
    if (!settings.temperature) {
        return {};
    }
    return {.identity = false, .temperature = *settings.temperature};
}

auto operate(
    Settings settings,
    wayland::Connection& connection,
    event::Task<> shutdown,
    ex::inplace_stop_source& end_connection
) -> event::Task<> {
    std::optional<backend::WlrGammaControl> gamma(std::in_place, connection);
    if (auto ready = co_await event::into_result(gamma->ready()); !ready) {
        co_yield ex::with_error(std::move(ready).error());
    }
    gamma->apply(starting_look(settings));
    if (settings.temperature) {
        log::info(
            {{"kelvin", settings.temperature->kelvin()}},
            "applied the starting colour temperature"
        );
    } else {
        log::info("started without a colour temperature; the outputs keep their gamma");
    }

    if (auto done = co_await event::into_result(std::move(shutdown)); !done) {
        co_yield ex::with_error(std::move(done).error());
    }
    // Destroying the controls gives each output's gamma back; once the
    // compositor has answered a roundtrip, it has restored them.
    gamma.reset();
    co_await connection.roundtrip();
    log::info("shut down; the outputs have the compositor's gamma again");
    end_connection.request_stop();
}

} // namespace

auto run(Settings settings, Services services, event::Task<> shutdown) -> event::Task<> {
    ex::inplace_stop_source end_connection;
    // If either fails, when_all stops the other.
    auto outcome = co_await event::into_result(
        ex::when_all(
            serve(services.wayland, end_connection),
            operate(settings, services.wayland, std::move(shutdown), end_connection)
        )
    );
    if (!outcome) {
        co_yield ex::with_error(std::move(outcome).error());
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
