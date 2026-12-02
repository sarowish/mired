// mired itself: the look it's started with, kept on every output and
// changed over D-Bus, until it's told to shut down.
//
//     auto outcome = loop.run(daemon::run(settings, services, shutdown, hurry));
//
// The caller makes the connections and decides when and how to shut down,
// so main can use the real ones and tests fakes.
export module mired.daemon;

import std;
import mired.color;
import mired.dbus;
import mired.err;
import mired.event;
import mired.wayland;

export namespace mired::daemon {

// The name mired takes on the session bus, and its interface's name.
inline constexpr const char* bus_name = "io.github.sarowish.Mired1";

// Where its object is.
inline constexpr const char* object_path = "/io/github/sarowish/Mired1";

// How long changes take unless a client says otherwise.
inline constexpr std::chrono::milliseconds default_transition{1000};

// What mired is started with.
struct Settings {
    // Without one, the outputs keep the compositor's own gamma.
    std::optional<color::Temperature> temperature = {};
    // How long changes take, the starting temperature's included, unless a
    // client says otherwise; 0 for at once.
    std::chrono::milliseconds transition = default_transition;
};

// How long to wait before each attempt to reach the session bus again:
// gRPC's connection backoff (`first` × `factor`ⁿ, at most `longest`),
// without its random jitter, which spreads many clients of one server
// apart, while mired is one client of the bus.
struct Backoff {
    std::chrono::milliseconds first{1000};
    double factor = 1.6;
    std::chrono::milliseconds longest{120'000};

    // The wait before attempt `retry`, counting from 0.
    auto wait(int retry) const -> std::chrono::milliseconds;
};

// The connections mired works through, made by the caller.
struct Services {
    wayland::Connection& wayland;
    // Connects to the session bus: once at first, and again each time the
    // connection is lost or the bus can't be reached.
    std::function_ref<err::Result<dbus::Bus>()> connect_bus;
    // Tells whatever started mired that it's ready, such as with
    // notify::ready(). Its failure ends mired.
    std::function_ref<err::Result<void>()> ready;
    Backoff backoff = {};
};

// How mired is to shut down, as the caller decides it.
enum class Shutdown {
    // Back to the compositor's gamma in a transition, as when someone
    // stops mired directly.
    transition,
    // Giving the gamma back at once, as when the session is ending and a
    // transition would only hold it up.
    immediate,
};

// Moves the outputs from the compositor's gamma to the starting look in a
// transition, and keeps the look on every output, as outputs come and go,
// until `shutdown` completes, which it heeds from the start. Then it leaves
// the bus, moves the outputs back to the compositor's gamma as `shutdown`
// says, gives every output's gamma back and waits until the compositor has
// restored it. `hurry`, awaited once `shutdown` has completed, ends all that
// without waiting for the compositor, as a second signal should: once mired
// exits, the compositor restores the gamma anyway.
//
// It's ready once the transition to the starting look has begun, its first
// frame with the compositor, or, without a starting look, once the
// compositor is known to have wlr-gamma-control; then it calls
// `services.ready`, before the bus, which mired doesn't need. A `shutdown`
// that completes earlier ends the startup: it never calls `services.ready`
// or joins the bus.
//
// Once ready, it also puts its object on the session bus and takes the
// name, so clients can change the look, in transitions of their own. It
// runs without the bus while there's none, and reconnects when the
// connection is lost.
//
// It also ends, successfully, when the compositor closes the connection, as
// it does when the session ends.
//
// Fails if the compositor lacks wlr-gamma-control
// (backend::GammaControlUnsupported), if the Wayland connection fails any
// other way, such as the compositor rejecting a request
// (wayland::ProtocolError), or if another connection has the bus name
// (dbus::NameTaken). Stopping it ends it without giving the gamma back
// first; the compositor restores it when the connection closes anyway.
auto run(
    Settings settings,
    Services services,
    event::Task<Shutdown> shutdown,
    event::Task<> hurry
) -> event::Task<>;

// The exit status for an error that ended mired: 3 (LSB's "unimplemented
// feature") if the compositor lacks wlr-gamma-control, so the systemd unit
// doesn't restart it, and 1 for anything else.
auto exit_status(const err::Error& error) -> int;

} // namespace mired::daemon
