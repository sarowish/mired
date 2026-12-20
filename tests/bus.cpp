module;

#include <sys/eventfd.h>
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
    Slot signals;
    int client_fd = -1;
    std::set<std::string, std::less<>> taken;
    std::set<std::string, std::less<>> denied;
    std::set<std::string, std::less<>> owned;
    std::map<std::string, Activation, std::less<>> absent;
    Slot unowned;
    std::vector<NameRequest> requests;
    std::vector<PropertiesChanged> changes;
    // Readable after each PropertiesChanged signal and RequestName call, for
    // changes_arrived and name_requested.
    int arrived = -1;
};

namespace {

using State = BusDaemon::State;

auto note_arrival(State& state) -> void {
    const std::uint64_t one = 1;
    const auto written = write(state.arrived, &one, sizeof one);
    contract_assert(written == sizeof one);
}

// Waits until `seen` holds `count` entries, checking each time `arrived`
// says something came.
auto until(State& state, const auto& seen, std::size_t count) -> event::Task<> {
    while (seen.size() < count) {
        auto ready = co_await event::into_result(event::wait(state.arrived, event::readable));
        if (!ready) {
            co_yield ex::with_error(std::move(ready).error());
        }
        std::uint64_t arrivals = 0;
        const auto got = read(state.arrived, &arrivals, sizeof arrivals);
        contract_assert(got == sizeof arrivals);
    }
}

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
    note_arrival(state);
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
        return sd_bus_reply_method_return(message, "s", BusDaemon::client_name);
    }
    if (sd_bus_message_is_method_call(message, "org.freedesktop.DBus", "RequestName") > 0) {
        return request_name(state, message);
    }
    return 0;
}

auto read_changes(sd_bus_message* message) -> std::optional<PropertiesChanged> {
    const char* interface = nullptr;
    if (sd_bus_message_read(message, "s", &interface) < 0
        || sd_bus_message_enter_container(message, 'a', "{sv}") < 0)
    {
        return std::nullopt;
    }
    std::uint64_t cookie = 0;
    sd_bus_message_get_cookie(message, &cookie);
    PropertiesChanged changes{
        .path = sd_bus_message_get_path(message),
        .interface = interface,
        .changed = {},
        .cookie = cookie,
    };
    while (sd_bus_message_enter_container(message, 'e', "sv") > 0) {
        const char* name = nullptr;
        if (sd_bus_message_read(message, "s", &name) < 0) {
            return std::nullopt;
        }
        auto value = read_variant(message);
        if (!value || sd_bus_message_exit_container(message) < 0) {
            return std::nullopt;
        }
        changes.changed.emplace(name, std::move(*value));
    }
    return changes;
}

// Records the PropertiesChanged signals the client sends.
auto handle_signal(sd_bus_message* message, void* userdata, sd_bus_error*) -> int {
    auto& state = *static_cast<State*>(userdata);
    if (sd_bus_message_is_signal(message, "org.freedesktop.DBus.Properties", "PropertiesChanged")
        > 0)
    {
        auto changes = read_changes(message);
        contract_assert(changes.has_value());
        state.changes.push_back(std::move(*changes));
        note_arrival(state);
    }
    // Others may handle it too.
    return 0;
}

// Answers calls to names nothing owns as dbus-broker and dbus-daemon do:
// NameHasNoOwner without auto-start, and with it, as the name's Activation
// says.
auto handle_unowned(sd_bus_message* message, void* userdata, sd_bus_error*) -> int {
    auto& state = *static_cast<State*>(userdata);
    const char* destination = sd_bus_message_get_destination(message);
    if (sd_bus_message_is_method_call(message, nullptr, nullptr) <= 0 || destination == nullptr) {
        return 0;
    }
    const auto absent = state.absent.find(destination);
    if (absent == state.absent.end()) {
        return 0;
    }
    if (sd_bus_message_get_auto_start(message) <= 0) {
        sd_bus_reply_method_errorf(
            message,
            "org.freedesktop.DBus.Error.NameHasNoOwner",
            "Name \"%s\" does not exist",
            destination
        );
    } else if (absent->second == Activation::unprovided) {
        sd_bus_reply_method_errorf(
            message,
            "org.freedesktop.DBus.Error.ServiceUnknown",
            "The name %s was not provided by any .service files",
            destination
        );
    } else {
        sd_bus_reply_method_errorf(
            message,
            "org.freedesktop.DBus.Error.NameHasNoOwner",
            "Could not activate remote peer '%s': startup job failed",
            destination
        );
    }
    return 1;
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
    state_->arrived = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    contract_assert(state_->arrived >= 0);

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
    sd_bus_slot* signals = nullptr;
    const int filter_added = sd_bus_add_filter(bus, &signals, &handle_signal, state_.get());
    sd_bus_slot* unowned = nullptr;
    const int unowned_added = sd_bus_add_filter(bus, &unowned, &handle_unowned, state_.get());
    contract_assert(
        driver_added >= 0 && peer_added >= 0 && filter_added >= 0 && unowned_added >= 0
    );
    state_->unowned.reset(unowned);
    state_->driver.reset(driver);
    state_->peer.reset(peer);
    state_->signals.reset(signals);
}

auto read_variant(sd_bus_message* message) -> std::optional<Value> {
    char type = 0;
    const char* contents = nullptr;
    if (sd_bus_message_peek_type(message, &type, &contents) <= 0 || type != 'v'
        || sd_bus_message_enter_container(message, 'v', contents) < 0)
    {
        return std::nullopt;
    }
    std::optional<Value> value;
    switch (contents[0]) {
    case 'b': {
        int wire = 0;
        if (sd_bus_message_read_basic(message, 'b', &wire) > 0) {
            value = wire != 0;
        }
        break;
    }
    case 'i': {
        std::int32_t number = 0;
        if (sd_bus_message_read_basic(message, 'i', &number) > 0) {
            value = number;
        }
        break;
    }
    case 'u': {
        std::uint32_t number = 0;
        if (sd_bus_message_read_basic(message, 'u', &number) > 0) {
            value = number;
        }
        break;
    }
    case 'd': {
        double number = 0;
        if (sd_bus_message_read_basic(message, 'd', &number) > 0) {
            value = number;
        }
        break;
    }
    case 's': {
        const char* text = nullptr;
        if (sd_bus_message_read_basic(message, 's', &text) > 0) {
            value = std::string(text);
        }
        break;
    }
    default:
        break;
    }
    if (sd_bus_message_exit_container(message) < 0) {
        return std::nullopt;
    }
    return value;
}

auto append_variant(sd_bus_message* message, const Value& value) -> int {
    return std::visit(
        [&](const auto& held) {
            using Held = std::remove_cvref_t<decltype(held)>;
            if constexpr (std::same_as<Held, bool>) {
                return sd_bus_message_append(message, "v", "b", held ? 1 : 0);
            } else if constexpr (std::same_as<Held, std::int32_t>) {
                return sd_bus_message_append(message, "v", "i", held);
            } else if constexpr (std::same_as<Held, std::uint32_t>) {
                return sd_bus_message_append(message, "v", "u", held);
            } else if constexpr (std::same_as<Held, double>) {
                return sd_bus_message_append(message, "v", "d", held);
            } else {
                return sd_bus_message_append(message, "v", "s", held.c_str());
            }
        },
        value
    );
}

BusDaemon::~BusDaemon() {
    if (state_->client_fd >= 0) {
        close(state_->client_fd);
    }
    close(state_->arrived);
    // Before the connection: their callbacks would see a freed State.
    state_->driver.reset();
    state_->peer.reset();
    state_->signals.reset();
}

auto BusDaemon::take_client_fd() -> int {
    return std::exchange(state_->client_fd, -1);
}

auto BusDaemon::run() -> event::Task<> {
    auto outcome = co_await event::into_result(state_->bus->run());
    // The connection ending, from either end, is a client leaving the bus.
    if (!outcome && !outcome.error().is<dbus::ConnectionLost>()) {
        co_yield ex::with_error(std::move(outcome).error());
    }
}

auto BusDaemon::give_away(std::string name) -> void {
    state_->taken.insert(std::move(name));
}

auto BusDaemon::deny(std::string name) -> void {
    state_->denied.insert(std::move(name));
}

auto BusDaemon::absent(std::string name, Activation activation) -> void {
    state_->absent.insert_or_assign(std::move(name), activation);
}

auto BusDaemon::name_requests() const -> const std::vector<NameRequest>& {
    return state_->requests;
}

auto BusDaemon::properties_changed() const -> const std::vector<PropertiesChanged>& {
    return state_->changes;
}

auto BusDaemon::changes_arrived(std::size_t count) -> event::Task<> {
    return until(*state_, state_->changes, count);
}

auto BusDaemon::name_requested(std::size_t count) -> event::Task<> {
    return until(*state_, state_->requests, count);
}

auto BusDaemon::bus() -> dbus::Bus& {
    return *state_->bus;
}

auto BusDaemon::disconnect() -> void {
    // The fd stays open, so run()'s wait on it ends with a hangup.
    shutdown(sd_bus_get_fd(state_->bus->get()), SHUT_RDWR);
}

} // namespace mired::test
