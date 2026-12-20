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
// never replies. Tests call the client's objects through bus(), and see what
// they announce in properties_changed().
module;

#include "dbus/sd-bus.h"

export module mired.test.bus;

import std;
import mired.dbus;
import mired.event;

export namespace mired::test {

// A value of one of the basic types D-Bus objects use.
using Value = std::variant<bool, std::int32_t, std::uint32_t, double, std::string>;

// Reads a variant holding a Value; empty if it holds another type.
auto read_variant(sd_bus_message* message) -> std::optional<Value>;

// Appends `value` as a variant.
auto append_variant(sd_bus_message* message, const Value& value) -> int;

// A PropertiesChanged signal the daemon received.
struct PropertiesChanged {
    std::string path;
    std::string interface;
    std::map<std::string, Value> changed;
    // Its serial number on the connection: messages sent later have higher
    // ones.
    std::uint64_t cookie;
};

// How a bus answers a call that allows auto-start, to a name nothing owns.
enum class Activation {
    // No service file provides the name: ServiceUnknown.
    unprovided,
    // One does, but starting it fails: NameHasNoOwner, with the reason, as
    // dbus-broker says.
    failing,
};

// A RequestName call the daemon received.
struct NameRequest {
    std::string name;
    std::uint32_t flags;

    auto operator==(const NameRequest&) const -> bool = default;
};

class BusDaemon {
public:
    // The unique name the daemon gives its client in reply to Hello. Calls
    // to the client's objects have to name it as their destination: a bus
    // client ignores calls that don't.
    static constexpr const char* client_name = ":1.1";

    BusDaemon();
    ~BusDaemon();
    BusDaemon(const BusDaemon&) = delete;
    auto operator=(const BusDaemon&) -> BusDaemon& = delete;

    // The client's end of the connection, which the caller takes over.
    auto take_client_fd() -> int;

    // Handles the client's messages, until stopped or until the connection
    // ends: the client leaving, or disconnect().
    auto run() -> event::Task<>;

    // Gives `name` to another client.
    auto give_away(std::string name) -> void;

    // Answers requests for `name` with an AccessDenied error, as a bus does
    // for names its policy keeps from the client.
    auto deny(std::string name) -> void;

    // Answers the client's calls to `name` as a bus does when nothing owns
    // it: NameHasNoOwner for calls without auto-start, and as `activation`
    // says for those with it.
    auto absent(std::string name, Activation activation = Activation::unprovided) -> void;

    // Every RequestName received, in order.
    auto name_requests() const -> const std::vector<NameRequest>&;

    // Every PropertiesChanged signal received, in order.
    auto properties_changed() const -> const std::vector<PropertiesChanged>&;

    // Completes once `count` PropertiesChanged signals have arrived in all.
    // It waits for nothing but the daemon's own reading, so it shows
    // whether the client sends them by itself. One of this and
    // name_requested at a time.
    auto changes_arrived(std::size_t count) -> event::Task<>;

    // Completes once `count` RequestName calls have arrived in all. The
    // client has said Hello by then, so calls to it can follow.
    auto name_requested(std::size_t count) -> event::Task<>;

    // The daemon's end of the connection.
    auto bus() -> dbus::Bus&;

    // Closes the connection.
    auto disconnect() -> void;

    struct State;

private:
    std::unique_ptr<State> state_;
};

} // namespace mired::test
