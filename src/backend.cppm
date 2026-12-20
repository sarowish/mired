// Putting a look on the compositor's outputs.
//
// A backend takes the look the daemon wants and keeps every output showing
// it: those there now and those that appear later. apply() can come as often
// as a transition's frames. An output that loses its control, to another
// client or to a failed upload, is logged and left alone until
// reacquire_lost() asks, which the daemon does once per change, so apply()
// reports nothing and never retries.
//
//     backend::WlrGammaControl backend(connection);
//     co_await backend.ready();
//     backend.apply({.identity = false, .temperature = color::Temperature(3400)});
export module mired.backend;

import std;
import mired.color;
import mired.err;
import mired.event;
import mired.wayland;

export namespace mired::backend {

// What the outputs show.
struct Look {
    // Leave the compositor's own gamma ramps in place.
    bool identity = true;
    color::Temperature temperature = color::Temperature(color::Temperature::identity_kelvin);
    color::Brightness brightness = color::Brightness(color::Brightness::max_percent);
    color::Gamma gamma = color::Gamma(1);

    auto operator==(const Look&) const -> bool = default;
};

// Puts a Look on every output, now and as outputs come and go, takes back
// lost outputs when asked, and says when the compositor has caught up.
template <typename T>
concept Backend = requires(T& backend, const Look& look) {
    backend.apply(look);
    backend.reacquire_lost();
    { backend.settled() } -> std::same_as<event::Task<>>;
};

struct [[=err::display("the compositor doesn't support wlr-gamma-control-unstable-v1")]]
GammaControlUnsupported {};

// The backend for compositors with wlr-gamma-control-unstable-v1: wlroots
// ones, niri and others. It takes an output's gamma control while the look
// isn't identity and gives it back otherwise, which restores the
// compositor's ramps (and frees the output for other tools).
class WlrGammaControl {
public:
    explicit WlrGammaControl(wayland::Connection& connection);
    ~WlrGammaControl();
    WlrGammaControl(const WlrGammaControl&) = delete;
    auto operator=(const WlrGammaControl&) -> WlrGammaControl& = delete;

    // Waits until the compositor's globals and outputs are known. Fails with
    // GammaControlUnsupported if it has no gamma manager. The connection
    // has to be running.
    auto ready() -> event::Task<>;

    // Shows `look` on every output it can: takes the control of outputs that
    // need one, except lost ones, and gives back every control for identity.
    auto apply(const Look& look) -> void;

    // Tries once more to take the control of each output that lost it.
    auto reacquire_lost() -> void;

    // Completes once the compositor has every ramp apply() has asked for so
    // far. A new gamma control sends its ramps only when the compositor has
    // said its size. The connection has to be running.
    auto settled() -> event::Task<>;

private:
    struct OutputEvents {
        WlrGammaControl* backend;

        auto output_added(wayland::Output& output) -> void;
        auto output_removed(wayland::Output& output) -> void;
    };

    // An output's gamma control and what it needs; defined in wlr.cpp.
    struct Output;

    auto acquire(Output& output) -> void;
    auto upload(Output& output, const color::Ramp& ramp) -> void;

    wayland::Connection* connection_;
    Look look_;
    OutputEvents events_{this};
    wayland::Outputs wayland_outputs_;
    // After wayland_outputs_, so the controls go before their outputs.
    std::vector<std::unique_ptr<Output>> outputs_;
};

static_assert(Backend<WlrGammaControl>);

} // namespace mired::backend
