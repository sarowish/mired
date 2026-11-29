// Putting a look on the compositor's outputs.
//
// A backend takes the look the daemon wants and keeps every output showing
// it: those there now, those that appear later, and those it has to
// re-acquire. What happens to a single output is the backend's to log and
// to retry on the next change, so apply() reports nothing.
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

    auto operator==(const Look&) const -> bool = default;
};

// Puts a Look on every output, now and as outputs come and go.
template <typename T>
concept Backend = requires(T& backend, const Look& look) { backend.apply(look); };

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

    auto apply(const Look& look) -> void;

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
    auto upload(Output& output) -> void;

    wayland::Connection* connection_;
    Look look_;
    OutputEvents events_{this};
    wayland::Outputs wayland_outputs_;
    // After wayland_outputs_, so the controls go before their outputs.
    std::vector<std::unique_ptr<Output>> outputs_;
};

static_assert(Backend<WlrGammaControl>);

} // namespace mired::backend
