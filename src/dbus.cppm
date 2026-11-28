// D-Bus, over sd-bus (src/dbus/sd-bus.h).
//
// A Bus is one connection. Its messages are read and handled while run()
// runs, the same way as the Wayland connection's:
//
//     auto bus = dbus::Bus::user();
//     co_await bus->request_name("io.github.sarowish.Mired1");
//
// Method calls are asynchronous: `call` sends one and completes with the
// reply, and calls made from a handler are answered by later dispatches.
module;

#include "dbus/sd-bus.h"

export module mired.dbus;

import std;
import mired.err;
import mired.event;

export namespace mired::dbus {

struct [[=err::display("can't connect to {bus}: {code}")]]
ConnectFailed {
    std::string bus;
    err::Errno code;
};

// The bus closed the connection, or the socket failed.
struct [[=err::display("lost the connection to the D-Bus bus: {code}")]]
ConnectionLost {
    err::Errno code;
};

// Another connection owns the name.
struct [[=err::display("{name} already has an owner on the D-Bus bus")]]
NameTaken {
    std::string name;
};

// A method call was answered with an error, or got no answer in time.
struct [[=err::display("{method} failed: {error}: {message}")]]
CallFailed {
    // interface.member, such as org.freedesktop.DBus.RequestName.
    std::string method;
    // The error's D-Bus name, such as org.freedesktop.DBus.Error.NoReply.
    std::string error;
    std::string message;
};

struct UnrefMessage {
    auto operator()(sd_bus_message* message) const noexcept -> void {
        sd_bus_message_unref(message);
    }
};

// A message, holding a reference to it.
using Message = std::unique_ptr<sd_bus_message, UnrefMessage>;

} // namespace mired::dbus

namespace mired::dbus {

struct UnrefSlot {
    auto operator()(sd_bus_slot* slot) const noexcept -> void {
        sd_bus_slot_unref(slot);
    }
};

using Slot = std::unique_ptr<sd_bus_slot, UnrefSlot>;

// What a call's reply handler found, kept until the hop completes the call.
struct CallOutcome {
    Message reply;
    std::optional<err::Error> error;
};

// What a call's reply goes to.
struct ReplyTarget {
    void (*deliver)(ReplyTarget* target, CallOutcome outcome) noexcept;
    // The call it answers, set by send_call.
    sd_bus_message* call = nullptr;
};

// Sends `call`, and has `target` get its reply, with error replies turned
// into CallFailed; `slot` keeps the call pending. Fails if the call can't be
// sent.
auto send_call(sd_bus_message* call, Slot& slot, ReplyTarget* target) -> std::optional<err::Error>;

template <typename Receiver>
struct CallOperation : ReplyTarget {
    using operation_state_concept = ex::operation_state_tag;

    // Completes the receiver from the loop's ready queue rather than from
    // inside the dispatch that delivered the reply.
    struct Hop {
        using receiver_concept = ex::receiver_tag;

        CallOperation* operation;

        auto set_value() && noexcept -> void {
            operation->complete();
        }
    };

    struct OnStop {
        CallOperation* operation;

        auto operator()() const noexcept -> void {
            operation->finish(std::nullopt);
        }
    };

    using StopToken = ex::stop_token_of_t<ex::env_of_t<Receiver>>;
    using HopOperation =
        ex::connect_result_t<decltype(std::declval<event::Scheduler>().schedule()), Hop>;

    Receiver receiver;
    Message call;
    Slot slot;
    HopOperation hop;
    std::optional<ex::stop_callback_for_t<StopToken, OnStop>> on_stop;
    // Empty if stopped.
    std::optional<CallOutcome> outcome;
    bool finished = false;

    CallOperation(Receiver r, Message c)
            : ReplyTarget{.deliver = &deliver_reply}, receiver(std::move(r)), call(std::move(c)),
              hop(ex::connect(ex::get_scheduler(ex::get_env(receiver)).schedule(), Hop{this})) {}

    auto start() & noexcept -> void {
        if constexpr (!ex::unstoppable_token<StopToken>) {
            // Calls finish right away if stop was already requested.
            on_stop.emplace(ex::get_stop_token(ex::get_env(receiver)), OnStop{this});
        }
        if (finished) {
            return;
        }
        if (auto error = send_call(call.get(), slot, this)) {
            finish(CallOutcome{.reply = nullptr, .error = std::move(error)});
        }
    }

    static auto deliver_reply(ReplyTarget* target, CallOutcome outcome) noexcept -> void {
        static_cast<CallOperation*>(target)->finish(std::move(outcome));
    }

    auto finish(std::optional<CallOutcome> result) noexcept -> void {
        if (finished) {
            return;
        }
        finished = true;
        outcome = std::move(result);
        // Releasing the slot before the reply arrives cancels the call: the
        // reply, if it comes, is dropped.
        slot.reset();
        ex::start(hop);
    }

    auto complete() noexcept -> void {
        on_stop.reset();
        if (!outcome) {
            ex::set_stopped(std::move(receiver));
        } else if (outcome->error) {
            ex::set_error(std::move(receiver), std::move(*outcome->error));
        } else {
            ex::set_value(std::move(receiver), std::move(outcome->reply));
        }
    }
};

struct CallSender {
    using sender_concept = ex::sender_tag;
    using completion_signatures = ex::completion_signatures<
        ex::set_value_t(Message),
        ex::set_error_t(err::Error),
        ex::set_stopped_t()>;

    template <typename...>
    static consteval auto get_completion_signatures() noexcept {
        return completion_signatures{};
    }

    Message call;

    template <typename Receiver>
    auto connect(Receiver receiver) && -> CallOperation<Receiver> {
        return {std::move(receiver), std::move(call)};
    }
};

struct CloseBus {
    auto operator()(sd_bus* bus) const noexcept -> void;
};

} // namespace mired::dbus

export namespace mired::dbus {

// Sends `call`, a method call, on its connection, and completes with the
// reply; with CallFailed if the reply is an error, or if none comes within
// the connection's method call timeout (25 s unless set). The connection's
// run() has to be running. Stopping it drops the reply.
auto call(Message call) -> CallSender pre(call != nullptr);

// A method call to `member` of `interface` on the object at `path` of
// `destination`, for `call` once its arguments are appended.
auto method_call(
    sd_bus* bus,
    const char* destination,
    const char* path,
    const char* interface,
    const char* member
) -> err::Result<Message>;

// A connection to a D-Bus bus. Messages are read and handled, and those
// sent are written, while run() runs.
class Bus {
public:
    // To the user's session bus: $DBUS_SESSION_BUS_ADDRESS, or
    // $XDG_RUNTIME_DIR/bus if that's unset.
    static auto user() -> err::Result<Bus>;

    // To a bus over `fd`, a connected socket, which the Bus takes over.
    static auto connect_to_fd(int fd) -> err::Result<Bus>;

    // Takes over `bus`, a started connection, such as one sd-bus was told to
    // serve as the bus end of.
    static auto adopt(sd_bus* bus) noexcept -> Bus {
        return Bus(bus);
    }

    auto get() const noexcept -> sd_bus* {
        return bus_.get();
    }

    // Reads and handles messages, and writes those sent, until stopped or
    // until the connection fails with ConnectionLost.
    auto run() -> event::Task<>;

    // Asks the bus for `name`, failing with NameTaken if another connection
    // has it: the request isn't queued for when it's free.
    auto request_name(std::string name) -> event::Task<>;

private:
    explicit Bus(sd_bus* bus) : bus_(bus) {}

    std::unique_ptr<sd_bus, CloseBus> bus_;
};

} // namespace mired::dbus
