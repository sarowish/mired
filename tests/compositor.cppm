// A fake compositor for tests, on libwayland-server: one client, connected
// over a socketpair, served on the same event loop as the client. Both
// sides take turns, so tests are deterministic.
//
//     test::Compositor compositor;
//     compositor.add_output({.name = "DP-1"});
//     auto connection = wayland::Connection::connect_to_fd(compositor.take_client_fd());
//     loop.run(ex::when_all(compositor.run(), connection->run(), test_body()));
module;

#include <wayland-server.h>

export module mired.test.compositor;

import std;
import mired.event;

export namespace mired::test {

struct OutputSpec {
    std::string name;
    std::string description = {};
    // The wl_output version the global is advertised at.
    std::uint32_t version = 4;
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

    // Advertises zwlr_gamma_control_manager_v1.
    auto add_gamma_manager() -> void;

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

} // namespace mired::test
