// mired itself: the colour temperature it's started with, kept on every
// output until it's told to shut down.
//
//     auto outcome = loop.run(daemon::run(settings, {.wayland = connection}, shutdown));
//
// The caller makes the connections and decides when to shut down, so main
// can use the real ones and tests fakes.
export module mired.daemon;

import std;
import mired.color;
import mired.err;
import mired.event;
import mired.wayland;

export namespace mired::daemon {

// What mired is started with.
struct Settings {
    // Without one, the outputs keep the compositor's own gamma.
    std::optional<color::Temperature> temperature;
};

// The connections mired works through, made by the caller.
struct Services {
    wayland::Connection& wayland;
};

// Applies the starting look and keeps it on every output, as outputs come
// and go, until `shutdown` completes. Then it gives every output's gamma
// back and waits until the compositor has restored it. Fails if the
// compositor lacks wlr-gamma-control (backend::GammaControlUnsupported) or
// the connection fails. Stopping it ends it without giving the gamma back
// first; the compositor restores it when the connection closes anyway.
auto run(Settings settings, Services services, event::Task<> shutdown) -> event::Task<>;

// The exit status for an error that ended mired: 3 (LSB's "unimplemented
// feature") if the compositor lacks wlr-gamma-control, so the systemd unit
// doesn't restart it, and 1 for anything else.
auto exit_status(const err::Error& error) -> int;

} // namespace mired::daemon
