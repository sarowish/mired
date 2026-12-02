module;

#include <poll.h>
#include <unistd.h>

#include "dbus/sd-bus.h"

module mired.dbus;

import std;
import mired.err;
import mired.event;

namespace mired::dbus {

struct Registration {
    Registry* registry;
    Registration* previous = nullptr;
    Registration* next = nullptr;
    Slot slot;
    std::string path;
    const char* interface;
    const void* object;
    std::span<const PropertyRead> properties;
    // The values last announced, or seen when the object was added.
    std::vector<Value> announced;
};

struct Registry {
    sd_bus* bus;
    Registration* first = nullptr;
};

namespace {

// Announces the object's properties that changed since last time, in one
// PropertiesChanged signal. If it can't be sent, they're announced on a
// later try.
auto announce(sd_bus* bus, Registration& registration) -> void {
    std::vector<Value> current;
    std::vector<const char*> changed;
    for (std::size_t i = 0; i < registration.properties.size(); ++i) {
        const auto& property = registration.properties[i];
        current.push_back(property.read(registration.object));
        if (current.back() != registration.announced[i]) {
            changed.push_back(property.name);
        }
    }
    if (changed.empty()) {
        return;
    }
    changed.push_back(nullptr);
    // sd-bus reads the values from the getters itself.
    const int result = sd_bus_emit_properties_changed_strv(
        bus,
        registration.path.c_str(),
        registration.interface,
        const_cast<char**>(changed.data())
    );
    if (result >= 0) {
        registration.announced = std::move(current);
    }
}

auto announce_all(Registry& registry) -> void {
    for (auto* registration = registry.first; registration != nullptr;
        registration = registration->next)
    {
        announce(registry.bus, *registration);
    }
}

// sd-bus returns errors as negative errno values.
auto code(int result) -> err::Errno {
    return {-result};
}

auto on_reply(sd_bus_message* reply, void* userdata, sd_bus_error*) -> int {
    auto* target = static_cast<ReplyTarget*>(userdata);
    CallOutcome outcome;
    if (sd_bus_message_is_method_error(reply, nullptr) > 0) {
        const sd_bus_error* error = sd_bus_message_get_error(reply);
        const char* interface = sd_bus_message_get_interface(target->call);
        const char* member = sd_bus_message_get_member(target->call);
        outcome.error = err::Error(
            CallFailed{
                .method = std::format(
                    "{}.{}",
                    interface != nullptr ? interface : "",
                    member != nullptr ? member : ""
                ),
                .error = error->name != nullptr ? error->name : "",
                .message = error->message != nullptr ? error->message : "",
            }
        );
    } else {
        outcome.reply = Message(sd_bus_message_ref(reply));
    }
    target->deliver(target, std::move(outcome));
    return 0;
}

// Wakes run() when what it waits for has gone out of date while it waited:
// a message sent since didn't fit in the socket, so the rest waits until the
// socket is writable, or sd-bus has work due sooner, such as messages it
// read while sending.
struct Waker {
    sd_bus* bus;
    Registry* objects;
    // What run()'s current wait is for.
    bool writable = false;
    std::uint64_t timeout = 0;
    // Stops that wait; null while run() isn't waiting.
    ex::inplace_stop_source* wake = nullptr;

    // Also announces the changes made since the bus last handled a message,
    // first, so that a signal that doesn't fit in the socket wakes run()
    // too.
    static auto before_wait(void* context) noexcept -> void {
        auto& self = *static_cast<Waker*>(context);
        announce_all(*self.objects);
        if (self.wake == nullptr) {
            return;
        }
        const int events = sd_bus_get_events(self.bus);
        std::uint64_t timeout = 0;
        const int got_timeout = sd_bus_get_timeout(self.bus, &timeout);
        // Failures go to run() too, which reports them.
        if (events < 0 || got_timeout < 0 || ((events & POLLOUT) != 0 && !self.writable)
            || timeout < self.timeout)
        {
            self.wake->request_stop();
        }
    }
};

struct Forward {
    ex::inplace_stop_source* to;

    auto operator()() const noexcept -> void {
        to->request_stop();
    }
};

// The wire value of RequestName's DBUS_NAME_FLAG_DO_NOT_QUEUE, and its
// replies that make the caller the owner (D-Bus Specification, "Message
// Bus Messages": org.freedesktop.DBus.RequestName).
constexpr std::uint32_t do_not_queue = 4;
constexpr std::uint32_t primary_owner = 1;
constexpr std::uint32_t already_owner = 4;

} // namespace

auto send_call(sd_bus_message* call, Slot& slot, ReplyTarget* target) -> std::optional<err::Error> {
    target->call = call;
    sd_bus_slot* pending = nullptr;
    const int result =
        sd_bus_call_async(sd_bus_message_get_bus(call), &pending, call, &on_reply, target, 0);
    if (result < 0) {
        return err::Error(err::SystemCallFailed{.call = "sd_bus_call_async", .code = code(result)});
    }
    slot.reset(pending);
    return std::nullopt;
}

auto CloseBus::operator()(sd_bus* bus) const noexcept -> void {
    sd_bus_close(bus);
    sd_bus_unref(bus);
}

auto DeleteRegistry::operator()(Registry* registry) const noexcept -> void {
    // Objects go before their bus.
    contract_assert(registry->first == nullptr);
    delete registry;
}

auto DeleteRegistration::operator()(Registration* registration) const noexcept -> void {
    auto& registry = *registration->registry;
    if (registration->previous != nullptr) {
        registration->previous->next = registration->next;
    } else {
        registry.first = registration->next;
    }
    if (registration->next != nullptr) {
        registration->next->previous = registration->previous;
    }
    delete registration;
}

auto add_object(
    Bus& bus,
    std::string path,
    const char* interface,
    const sd_bus_vtable* vtable,
    void* object,
    std::span<const PropertyRead> properties
) -> err::Result<std::unique_ptr<Registration, DeleteRegistration>> {
    Registry& registry = *bus.objects_;
    sd_bus_slot* slot = nullptr;
    if (const int result =
            sd_bus_add_object_vtable(registry.bus, &slot, path.c_str(), interface, vtable, object);
        result < 0)
    {
        return err::fail(
            err::SystemCallFailed{.call = "sd_bus_add_object_vtable", .code = code(result)}
        );
    }
    std::unique_ptr<Registration, DeleteRegistration> registration(new Registration{
        .registry = &registry,
        .previous = nullptr,
        .next = registry.first,
        .slot = Slot(slot),
        .path = std::move(path),
        .interface = interface,
        .object = object,
        .properties = properties,
        .announced = {},
    });
    // Its values when added are already there for anyone to read.
    for (const auto& property : properties) {
        registration->announced.push_back(property.read(object));
    }
    if (registry.first != nullptr) {
        registry.first->previous = registration.get();
    }
    registry.first = registration.get();
    return registration;
}

auto fail_call(sd_bus_error* error, std::string_view interface, const err::Error& failure) -> int {
    const auto name = std::format("{}.Error.{}", interface, failure.name());
    const auto message = std::format("{}", failure);
    return sd_bus_error_set(error, name.c_str(), message.c_str());
}

Bus::Bus(sd_bus* bus) : bus_(bus), objects_(new Registry{.bus = bus, .first = nullptr}) {}

auto call(Message call) -> CallSender {
    return {std::move(call)};
}

auto method_call(
    sd_bus* bus,
    const char* destination,
    const char* path,
    const char* interface,
    const char* member
) -> err::Result<Message> {
    sd_bus_message* message = nullptr;
    const int result =
        sd_bus_message_new_method_call(bus, &message, destination, path, interface, member);
    if (result < 0) {
        return err::fail(
            err::SystemCallFailed{.call = "sd_bus_message_new_method_call", .code = code(result)}
        );
    }
    return Message(message);
}

auto Bus::user() -> err::Result<Bus> {
    sd_bus* bus = nullptr;
    const int result = sd_bus_open_user(&bus);
    if (result < 0) {
        return err::fail(ConnectFailed{.bus = "the session bus", .code = code(result)});
    }
    return Bus(bus);
}

auto Bus::connect_to_fd(int fd) -> err::Result<Bus> {
    const auto failed = [&](int result) {
        return err::fail(
            ConnectFailed{.bus = std::format("the bus on fd {}", fd), .code = code(result)}
        );
    };
    sd_bus* raw = nullptr;
    if (const int result = sd_bus_new(&raw); result < 0) {
        close(fd);
        return failed(result);
    }
    Bus bus(raw);
    if (const int result = sd_bus_set_fd(raw, fd, fd); result < 0) {
        close(fd);
        return failed(result);
    }
    // Says Hello once started, as to a bus daemon.
    if (const int result = sd_bus_set_bus_client(raw, 1); result < 0) {
        return failed(result);
    }
    // Lets every peer call methods and set properties, as sd-bus does on the
    // session bus, whose peers are all the same user.
    if (const int result = sd_bus_set_trusted(raw, 1); result < 0) {
        return failed(result);
    }
    if (const int result = sd_bus_start(raw); result < 0) {
        return failed(result);
    }
    return bus;
}

auto Bus::connect_to_peer(const std::string& address) -> err::Result<Bus> {
    const auto failed = [&](int result) {
        return err::fail(ConnectFailed{.bus = address, .code = code(result)});
    };
    sd_bus* raw = nullptr;
    if (const int result = sd_bus_new(&raw); result < 0) {
        return failed(result);
    }
    Bus bus(raw);
    if (const int result = sd_bus_set_address(raw, address.c_str()); result < 0) {
        return failed(result);
    }
    // Starts connecting without waiting: run() finishes it.
    if (const int result = sd_bus_start(raw); result < 0) {
        return failed(result);
    }
    return bus;
}

// sd-bus's sequence for running in another loop: process until there's
// nothing left to do, then wait for what sd_bus_get_events asks for, until
// the deadline sd_bus_get_timeout gives.
auto Bus::run() -> event::Task<> {
    sd_bus* bus = bus_.get();
    const auto scheduler = co_await ex::read_env(ex::get_scheduler);
    const auto stop = co_await ex::read_env(ex::get_stop_token);
    Waker waker{.bus = bus, .objects = objects_.get()};
    const event::BeforeWait hook(scheduler, &waker, &Waker::before_wait);

    while (true) {
        while (true) {
            const int processed = sd_bus_process(bus, nullptr);
            if (processed < 0) {
                co_yield ex::with_error(err::Error(ConnectionLost{.code = code(processed)}));
            }
            if (processed == 0) {
                break;
            }
            // After each message, so a change one call makes is announced
            // even if the next undoes it.
            announce_all(*objects_);
        }

        const int fd = sd_bus_get_fd(bus);
        const int events = sd_bus_get_events(bus);
        std::uint64_t timeout = 0;
        const int got_timeout = sd_bus_get_timeout(bus, &timeout);
        for (const int result : {fd, events, got_timeout}) {
            if (result < 0) {
                co_yield ex::with_error(err::Error(ConnectionLost{.code = code(result)}));
            }
        }
        // An absolute CLOCK_MONOTONIC time in microseconds, which is the clock
        // steady_clock reads; UINT64_MAX for none.
        std::optional<event::Deadline> deadline;
        if (timeout != std::numeric_limits<std::uint64_t>::max()) {
            deadline =
                event::Deadline(std::chrono::microseconds(static_cast<std::int64_t>(timeout)));
        }
        const bool writable = (events & POLLOUT) != 0;

        ex::inplace_stop_source wake;
        std::optional<ex::stop_callback_for_t<decltype(stop), Forward>> forward;
        forward.emplace(stop, Forward{&wake});
        waker.writable = writable;
        waker.timeout = timeout;
        waker.wake = &wake;
        auto ready = co_await event::into_result(
            ex::stopped_as_optional(
                ex::write_env(
                    event::wait(
                        fd,
                        writable ? event::readable | event::writable : event::readable,
                        deadline
                    ),
                    ex::prop(ex::get_stop_token, wake.get_token())
                )
            )
        );
        waker.wake = nullptr;
        forward.reset();

        if (!ready) {
            co_yield ex::with_error(std::move(ready).error());
        }
        if (!*ready && stop.stop_requested()) {
            co_await ex::just_stopped();
        }
        // Readable, writable, past the deadline, or woken: processing again
        // handles each.
    }
}

auto Bus::request_name(std::string name) -> event::Task<> {
    auto message = method_call(
        bus_.get(),
        "org.freedesktop.DBus",
        "/org/freedesktop/DBus",
        "org.freedesktop.DBus",
        "RequestName"
    );
    if (!message) {
        co_yield ex::with_error(std::move(message).error());
    }
    if (const int result = sd_bus_message_append(message->get(), "su", name.c_str(), do_not_queue);
        result < 0)
    {
        co_yield ex::with_error(
            err::Error(err::SystemCallFailed{.call = "sd_bus_message_append", .code = code(result)})
        );
    }
    auto reply = co_await event::into_result(call(std::move(*message)));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
    std::uint32_t outcome = 0;
    if (const int result = sd_bus_message_read(reply->get(), "u", &outcome); result < 0) {
        co_yield ex::with_error(
            err::Error(err::SystemCallFailed{.call = "sd_bus_message_read", .code = code(result)})
        );
    }
    // Anything else leaves another connection the owner.
    if (outcome != primary_owner && outcome != already_owner) {
        co_yield ex::with_error(err::Error(NameTaken{.name = std::move(name)}));
    }
}

auto call_to(
    Bus& bus,
    const Target& target,
    const char* interface,
    const char* member
) -> err::Result<Message> {
    auto message =
        method_call(bus.get(), target.destination.c_str(), target.path.c_str(), interface, member);
    if (!message) {
        return message;
    }
    if (!target.start) {
        if (const int result = sd_bus_message_set_auto_start(message->get(), 0); result < 0) {
            return std::unexpected(failure("sd_bus_message_set_auto_start", result));
        }
    }
    return message;
}

auto failure(const char* call, int result) -> err::Error {
    return err::Error(err::SystemCallFailed{.call = call, .code = code(result)});
}

auto check_reply(
    sd_bus_message* reply,
    std::string_view member,
    std::string_view expected
) -> err::Result<void> {
    const char* signature = sd_bus_message_get_signature(reply, 1);
    const std::string_view got = signature != nullptr ? signature : "";
    if (got != expected) {
        return err::fail(
            UnexpectedReply{
                .member = std::string(member),
                .expected = std::string(expected),
                .got = std::string(got),
            }
        );
    }
    return {};
}

auto enter_variant(
    sd_bus_message* reply,
    std::string_view member,
    std::string_view expected
) -> err::Result<void> {
    char type = 0;
    const char* contents = nullptr;
    const int peeked = sd_bus_message_peek_type(reply, &type, &contents);
    if (peeked < 0) {
        return std::unexpected(failure("sd_bus_message_peek_type", peeked));
    }
    const std::string_view held = type == 'v' && contents != nullptr ? contents : "";
    if (peeked == 0 || type != 'v' || held != expected) {
        const char* signature = sd_bus_message_get_signature(reply, 1);
        return err::fail(
            UnexpectedReply{
                .member = std::string(member),
                .expected = std::format("v({})", expected),
                .got = type == 'v' ? std::format("v({})", held)
                                   : std::string(signature != nullptr ? signature : ""),
            }
        );
    }
    if (const int result = sd_bus_message_enter_container(reply, 'v', contents); result < 0) {
        return std::unexpected(failure("sd_bus_message_enter_container", result));
    }
    return {};
}

} // namespace mired::dbus
