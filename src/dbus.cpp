module;

#include <poll.h>
#include <unistd.h>

#include "dbus/sd-bus.h"

module mired.dbus;

import std;
import mired.err;
import mired.event;

namespace mired::dbus {

namespace {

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
    // What run()'s current wait is for.
    bool writable = false;
    std::uint64_t timeout = 0;
    // Stops that wait; null while run() isn't waiting.
    ex::inplace_stop_source* wake = nullptr;

    static auto before_wait(void* context) noexcept -> void {
        auto& self = *static_cast<Waker*>(context);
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
    Waker waker{.bus = bus};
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

} // namespace mired::dbus
