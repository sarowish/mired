// A fake compositor for tests, on libwayland-server: one client, connected
// over a socketpair, served on the same event loop as the client. Both
// sides take turns, so tests are deterministic.
//
//     test::Compositor compositor;
//     compositor.add_output({.name = "DP-1"});
//     auto connection = wayland::Connection::connect_to_fd(compositor.take_client_fd());
//     test::run_with(loop, compositor, *connection, test_body());
module;

#include <wayland-server.h>

export module mired.test.compositor;

import std;
import mired.err;
import mired.event;
import mired.wayland;

export namespace mired::test {

struct OutputSpec {
    std::string name;
    std::string description = {};
    // The wl_output version the global is advertised at.
    std::uint32_t version = 4;
    // Entries per channel of the output's gamma ramps.
    std::uint32_t gamma_size = 256;
};

// How the compositor reads the file a set_gamma request passes.
enum class ReadStyle {
    // As niri does: exactly the ramps' size from the file's current offset,
    // rejecting the file if more follows.
    niri,
    // As wlroots does: the ramps' size from offset 0.
    wlroots,
};

// Gamma ramps an output was sent.
struct Upload {
    std::string output;
    std::vector<std::uint16_t> red;
    std::vector<std::uint16_t> green;
    std::vector<std::uint16_t> blue;
};

class Compositor {
public:
    Compositor();
    ~Compositor();
    Compositor(const Compositor&) = delete;
    auto operator=(const Compositor&) -> Compositor& = delete;

    // The client's end of the connection, which the caller takes over.
    auto take_client_fd() -> int;

    // Handles the client's requests and sends it events, until stopped.
    auto run() -> event::Task<>;

    // Advertises an output, and returns its registry name. A client that
    // binds it gets the name and description (from version 4) and `done`
    // (from version 2).
    auto add_output(OutputSpec spec) -> std::uint32_t;

    // Withdraws the output with that registry name.
    auto remove_output(std::uint32_t name) -> void;

    // Advertises zwlr_gamma_control_manager_v1. A gamma control sends its
    // output's gamma_size as soon as it's created.
    auto add_gamma_manager() -> void;

    // Niri's by default.
    auto read_uploads_like(ReadStyle style) -> void;

    // Every set_gamma received, in order.
    auto uploads() const -> const std::vector<Upload>&;

    // How many gamma controls the client holds.
    auto gamma_controls() const -> int;

    // Sends `failed` on the output's gamma control.
    auto fail_gamma_control(std::string_view output) -> void;

    // How many wl_output.release requests have arrived.
    auto released_outputs() const -> int;

    // Sends a protocol error with `code` on the most recently bound output;
    // returns that output's object id.
    auto fail_last_output(std::uint32_t code) -> std::uint32_t;

    // Closes the connection.
    auto disconnect() -> void;

    struct State;

private:
    std::unique_ptr<State> state_;
};

// Runs `body` while the compositor and the connection run, and stops them
// once `body` has succeeded or failed. (A `body` that is stopped would leave
// them running; tests don't stop theirs.)
auto run_with(
    event::Loop& loop,
    Compositor& compositor,
    wayland::Connection& connection,
    event::Task<> body
) -> err::Result<std::optional<std::monostate>>;

} // namespace mired::test
