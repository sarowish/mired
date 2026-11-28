module;

#include <sys/socket.h>
#include <unistd.h>

#include "dbus/sd-bus.h"

module mired.test.bus;

import std;
import mired.dbus;
import mired.event;

namespace mired::test {

namespace {

struct UnrefSlot {
    auto operator()(sd_bus_slot* slot) const noexcept -> void {
        sd_bus_slot_unref(slot);
    }
};

using Slot = std::unique_ptr<sd_bus_slot, UnrefSlot>;

} // namespace

struct BusDaemon::State {
    std::optional<dbus::Bus> bus;
    Slot driver;
    Slot peer;
    int client_fd = -1;
    bool disconnected = false;
    std::set<std::string, std::less<>> taken;
    std::set<std::string, std::less<>> denied;
    std::set<std::string, std::less<>> owned;
    std::vector<NameRequest> requests;
};

namespace {

using State = BusDaemon::State;

// RequestName's DBUS_NAME_FLAG_DO_NOT_QUEUE, and its replies (D-Bus
// Specification, "Message Bus Messages").
constexpr std::uint32_t do_not_queue = 4;
constexpr std::uint32_t primary_owner = 1;
constexpr std::uint32_t in_queue = 2;
constexpr std::uint32_t exists = 3;
constexpr std::uint32_t already_owner = 4;

auto request_name(State& state, sd_bus_message* message) -> int {
    const char* name = nullptr;
    std::uint32_t flags = 0;
    if (const int result = sd_bus_message_read(message, "su", &name, &flags); result < 0) {
        return result;
    }
    state.requests.push_back({.name = name, .flags = flags});
    if (state.denied.contains(name)) {
        return sd_bus_reply_method_errorf(
            message,
            "org.freedesktop.DBus.Error.AccessDenied",
            "Connection is not allowed to own the service \"%s\"",
            name
        );
    }
    if (state.taken.contains(name)) {
        return sd_bus_reply_method_return(
            message,
            "u",
            (flags & do_not_queue) != 0 ? exists : in_queue
        );
    }
    const bool already = !state.owned.emplace(name).second;
    return sd_bus_reply_method_return(message, "u", already ? already_owner : primary_owner);
}

// The bus's own object, which a client says Hello to and asks for names.
auto handle_driver(sd_bus_message* message, void* userdata, sd_bus_error*) -> int {
    auto& state = *static_cast<State*>(userdata);
    if (sd_bus_message_is_method_call(message, "org.freedesktop.DBus", "Hello") > 0) {
        return sd_bus_reply_method_return(message, "s", ":1.1");
    }
    if (sd_bus_message_is_method_call(message, "org.freedesktop.DBus", "RequestName") > 0) {
        return request_name(state, message);
    }
    return 0;
}

auto handle_peer(sd_bus_message* message, void*, sd_bus_error*) -> int {
    if (sd_bus_message_is_method_call(message, "test.Peer", "Ping") > 0) {
        return sd_bus_reply_method_return(message, nullptr);
    }
    // Handled, but never answered.
    if (sd_bus_message_is_method_call(message, "test.Peer", "Ignore") > 0) {
        return 1;
    }
    return 0;
}

} // namespace

BusDaemon::BusDaemon() : state_(std::make_unique<State>()) {
    std::array<int, 2> fds{};
    const int paired = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds.data());
    contract_assert(paired == 0);
    state_->client_fd = fds[1];

    sd_bus* bus = nullptr;
    const int created = sd_bus_new(&bus);
    contract_assert(created >= 0);
    state_->bus.emplace(dbus::Bus::adopt(bus));
    // The bus end: it authenticates the client, and has a bus id to say.
    sd_id128_t id{};
    id.bytes[0] = 1;
    const int fd_set = sd_bus_set_fd(bus, fds[0], fds[0]);
    const int server_set = sd_bus_set_server(bus, 1, id);
    const int started = sd_bus_start(bus);
    contract_assert(fd_set >= 0 && server_set >= 0 && started >= 0);

    sd_bus_slot* driver = nullptr;
    sd_bus_slot* peer = nullptr;
    const int driver_added =
        sd_bus_add_object(bus, &driver, "/org/freedesktop/DBus", &handle_driver, state_.get());
    const int peer_added = sd_bus_add_object(bus, &peer, "/test", &handle_peer, nullptr);
    contract_assert(driver_added >= 0 && peer_added >= 0);
    state_->driver.reset(driver);
    state_->peer.reset(peer);
}

BusDaemon::~BusDaemon() {
    if (state_->client_fd >= 0) {
        close(state_->client_fd);
    }
    // Before the connection: their callbacks would see a freed State.
    state_->driver.reset();
    state_->peer.reset();
}

auto BusDaemon::take_client_fd() -> int {
    return std::exchange(state_->client_fd, -1);
}

auto BusDaemon::run() -> event::Task<> {
    auto outcome = co_await event::into_result(state_->bus->run());
    // disconnect() ends it with ConnectionLost.
    if (!outcome && !state_->disconnected) {
        co_yield ex::with_error(std::move(outcome).error());
    }
}

auto BusDaemon::give_away(std::string name) -> void {
    state_->taken.insert(std::move(name));
}

auto BusDaemon::deny(std::string name) -> void {
    state_->denied.insert(std::move(name));
}

auto BusDaemon::name_requests() const -> const std::vector<NameRequest>& {
    return state_->requests;
}

auto BusDaemon::disconnect() -> void {
    state_->disconnected = true;
    // The fd stays open, so run()'s wait on it ends with a hangup.
    shutdown(sd_bus_get_fd(state_->bus->get()), SHUT_RDWR);
}

} // namespace mired::test
