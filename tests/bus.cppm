// A fake D-Bus bus daemon for tests, on sd-bus: the other end of one
// connection, over a socketpair, served on the same event loop as the
// client. It answers the calls a client makes to the bus itself (Hello,
// RequestName) and stands in for the other clients on the bus.
//
//     test::BusDaemon daemon;
//     auto bus = dbus::Bus::connect_to_fd(daemon.take_client_fd());
//     test::run_with(loop, test_body(), daemon.run(), bus->run());
//
// Its own object, /test (interface test.Peer), stands in for another
// client's: `Ping` replies with nothing, whatever it's sent, and `Ignore`
// never replies.
export module mired.test.bus;

import std;
import mired.event;

export namespace mired::test {

// A RequestName call the daemon received.
struct NameRequest {
    std::string name;
    std::uint32_t flags;

    auto operator==(const NameRequest&) const -> bool = default;
};

class BusDaemon {
public:
    BusDaemon();
    ~BusDaemon();
    BusDaemon(const BusDaemon&) = delete;
    auto operator=(const BusDaemon&) -> BusDaemon& = delete;

    // The client's end of the connection, which the caller takes over.
    auto take_client_fd() -> int;

    // Handles the client's messages, until stopped or until disconnect().
    auto run() -> event::Task<>;

    // Gives `name` to another client.
    auto give_away(std::string name) -> void;

    // Answers requests for `name` with an AccessDenied error, as a bus does
    // for names its policy keeps from the client.
    auto deny(std::string name) -> void;

    // Every RequestName received, in order.
    auto name_requests() const -> const std::vector<NameRequest>&;

    // Closes the connection.
    auto disconnect() -> void;

    struct State;

private:
    std::unique_ptr<State> state_;
};

} // namespace mired::test
