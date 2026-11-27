// The Wayland protocol layer, over libwayland's client library and the
// code wayland-scanner generates for the protocols in
// third_party/wlr-protocols/.
//
// Proxies are owned by Handles, which destroy them with the right request.
// A proxy's events go to a handler object's member functions of the same
// names, bound at compile time:
//
//     struct OutputEvents {
//         auto name(const char* name) -> void;
//         auto done() -> void;
//     };
//
//     wayland::listen(output.get(), events);
//
// Events the handler has no function for are ignored, and a public function
// that matches no event is a compile error, so a misspelled handler can't
// silently miss its event.
module;

#include <wayland-client.h>
#include <wlr-gamma-control-unstable-v1-client-protocol.h>

export module mired.wayland;

import std;
import mired.err;
import mired.event;
import mired.reflect;

namespace mired::wayland {

// Destroy a proxy with its interface's destructor request, or client-side
// only for interfaces without one. Defined in wayland.cpp, which also
// documents each.
auto destroy(wl_registry* registry) noexcept -> void;
auto destroy(wl_callback* callback) noexcept -> void;
auto destroy(wl_output* output) noexcept -> void;
auto destroy(zwlr_gamma_control_manager_v1* manager) noexcept -> void;
auto destroy(zwlr_gamma_control_v1* control) noexcept -> void;

// The listener struct wayland-scanner generates for a proxy's events.
template <typename Proxy>
struct ListenerFor;
template <>
struct ListenerFor<wl_registry> {
    using type = wl_registry_listener;
};
template <>
struct ListenerFor<wl_callback> {
    using type = wl_callback_listener;
};
template <>
struct ListenerFor<wl_output> {
    using type = wl_output_listener;
};
template <>
struct ListenerFor<zwlr_gamma_control_v1> {
    using type = zwlr_gamma_control_v1_listener;
};

// A listener entry: forwards the event's arguments after the proxy to the
// handler's member function, or ignores them.
template <typename Function>
struct Thunk;
template <typename Proxy, typename... Arguments>
struct Thunk<void (*)(void*, Proxy*, Arguments...)> {
    template <typename Handler, auto member>
    static auto call(void* data, Proxy*, Arguments... arguments) -> void {
        (static_cast<Handler*>(data)->*member)(arguments...);
    }

    static auto ignore(void*, Proxy*, Arguments...) -> void {}
};

// Handler's public member functions that can handle events: named, and not
// constructors, destructors or assignments.
consteval auto handler_functions(std::meta::info handler) -> std::vector<std::meta::info> {
    std::vector<std::meta::info> functions;
    for (const auto member :
        std::meta::members_of(handler, std::meta::access_context::unprivileged()))
    {
        if (std::meta::is_function(member) && std::meta::has_identifier(member)
            && !std::meta::is_special_member_function(member))
        {
            functions.push_back(member);
        }
    }
    return functions;
}

// Handler's function for the event called `name`, or a null reflection.
template <typename Handler>
consteval auto handler_for(std::string_view name) -> std::meta::info {
    for (const auto function : handler_functions(^^Handler)) {
        if (std::meta::identifier_of(function) == name) {
            return function;
        }
    }
    return {};
}

} // namespace mired::wayland

export namespace mired::wayland {

// Owns a proxy, destroying it when it goes away. Exists for the proxy types
// mired uses; each is destroyed as its protocol says (see `destroy` in
// wayland.cpp).
template <typename Proxy>
class Handle {
public:
    Handle() = default;
    explicit Handle(Proxy* proxy) noexcept : proxy_(proxy) {}
    Handle(Handle&& other) noexcept : proxy_(std::exchange(other.proxy_, nullptr)) {}
    auto operator=(Handle&& other) noexcept -> Handle& {
        if (this != &other) {
            reset();
            proxy_ = std::exchange(other.proxy_, nullptr);
        }
        return *this;
    }
    ~Handle() {
        reset();
    }

    auto get() const noexcept -> Proxy* {
        return proxy_;
    }

    explicit operator bool() const noexcept {
        return proxy_ != nullptr;
    }

    auto reset() noexcept -> void {
        if (proxy_ != nullptr) {
            destroy(std::exchange(proxy_, nullptr));
        }
    }

private:
    Proxy* proxy_ = nullptr;
};

// Problems with Handler as a handler of Listener's events, or an empty
// string if there are none. `listener` checks this with a static_assert, so
// the message becomes the compile error.
template <typename Listener, typename Handler>
consteval auto check_handler() -> std::string {
    const auto handler = std::string(std::meta::identifier_of(^^Handler));
    const auto events =
        std::meta::nonstatic_data_members_of(^^Listener, std::meta::access_context::unchecked());
    const auto functions = handler_functions(^^Handler);
    for (const auto function : functions) {
        const auto name = std::meta::identifier_of(function);
        const auto same_name = [&](std::meta::info other) {
            return std::meta::identifier_of(other) == name;
        };
        if (std::ranges::none_of(events, same_name)) {
            return handler + "::" + std::string(name) + " matches no event of "
                   + std::string(std::meta::identifier_of(^^Listener));
        }
        if (std::ranges::count_if(functions, same_name) > 1) {
            return handler + "::" + std::string(name) + " is overloaded";
        }
    }
    return {};
}

// The listener that sends each event to Handler's member function of the
// same name, called on the object passed to libwayland as the listener's
// data. Events Handler has no function for are ignored.
template <typename Listener, typename Handler>
inline constexpr Listener listener = [] {
    static_assert(check_handler<Listener, Handler>().empty(), check_handler<Listener, Handler>());
    Listener result{};
    template for (constexpr auto event : reflect::members<Listener>()) {
        using Function = typename[:std::meta::type_of(event):];
        constexpr auto function = handler_for<Handler>(std::meta::identifier_of(event));
        if constexpr (function == std::meta::info{}) {
            result.[:event:] = &Thunk<Function>::ignore;
        } else {
            result.[:event:] = &Thunk<Function>::template call<Handler, &[:function:]>;
        }
    }
    return result;
}();

// Sends `proxy`'s events to `handler` (see `listener`), which has to outlive
// the proxy. A proxy takes one listener, set once.
template <typename Proxy, typename Handler>
auto listen(Proxy* proxy, Handler& handler) -> void {
    using Listener = typename ListenerFor<Proxy>::type;
    const int result = wl_proxy_add_listener(
        reinterpret_cast<wl_proxy*>(proxy),
        reinterpret_cast<void (**)()>(const_cast<Listener*>(&listener<Listener, Handler>)),
        &handler
    );
    contract_assert(result == 0);
}

} // namespace mired::wayland

export namespace mired::wayland {

struct [[=err::display("can't connect to Wayland display {display}: {code}")]]
ConnectFailed {
    std::string display;
    err::Errno code;
};

// The compositor closed the connection, or the socket failed.
struct [[=err::display("lost the connection to the Wayland compositor: {code}")]]
ConnectionLost {
    err::Errno code;
};

// The compositor rejected a request, and ended the connection.
struct [[=err::display("the Wayland compositor rejected a request: error {code} on {interface}@{id}")]]
ProtocolError {
    std::string interface;
    std::uint32_t id;
    std::uint32_t code;
};

} // namespace mired::wayland

namespace mired::wayland {

template <typename Receiver>
struct RoundtripOperation {
    using operation_state_concept = ex::operation_state_tag;

    // The sync callback's handler.
    struct Done {
        RoundtripOperation* operation;

        auto done(std::uint32_t) -> void {
            operation->finish(false);
        }
    };

    // Completes the receiver from the loop's ready queue rather than from
    // inside the dispatch that delivered `done`.
    struct Hop {
        using receiver_concept = ex::receiver_tag;

        RoundtripOperation* operation;

        auto set_value() && noexcept -> void {
            operation->complete();
        }
    };

    struct OnStop {
        RoundtripOperation* operation;

        auto operator()() const noexcept -> void {
            operation->finish(true);
        }
    };

    using StopToken = ex::stop_token_of_t<ex::env_of_t<Receiver>>;
    using HopOperation =
        ex::connect_result_t<decltype(std::declval<event::Scheduler>().schedule()), Hop>;

    Receiver receiver;
    wl_display* display;
    Handle<wl_callback> callback;
    Done handler{this};
    HopOperation hop;
    std::optional<ex::stop_callback_for_t<StopToken, OnStop>> on_stop;
    bool finished = false;
    bool stopped = false;

    RoundtripOperation(Receiver r, wl_display* d)
            : receiver(std::move(r)), display(d),
              hop(ex::connect(ex::get_scheduler(ex::get_env(receiver)).schedule(), Hop{this})) {}

    auto start() & noexcept -> void {
        if constexpr (!ex::unstoppable_token<StopToken>) {
            // Calls finish right away if stop was already requested.
            on_stop.emplace(ex::get_stop_token(ex::get_env(receiver)), OnStop{this});
        }
        if (finished) {
            return;
        }
        callback = Handle<wl_callback>(wl_display_sync(display));
        listen(callback.get(), handler);
    }

    auto finish(bool stop) noexcept -> void {
        if (finished) {
            return;
        }
        finished = true;
        stopped = stop;
        // A callback is destroyed once it's done; destroying it before
        // makes the compositor's `done` go nowhere.
        callback.reset();
        ex::start(hop);
    }

    auto complete() noexcept -> void {
        on_stop.reset();
        if (stopped) {
            ex::set_stopped(std::move(receiver));
        } else {
            ex::set_value(std::move(receiver));
        }
    }
};

struct RoundtripSender {
    using sender_concept = ex::sender_tag;
    using completion_signatures = ex::completion_signatures<ex::set_value_t(), ex::set_stopped_t()>;

    template <typename...>
    static consteval auto get_completion_signatures() noexcept {
        return completion_signatures{};
    }

    wl_display* display;

    template <typename Receiver>
    auto connect(Receiver receiver) && -> RoundtripOperation<Receiver> {
        return {std::move(receiver), display};
    }
};

struct Disconnect {
    auto operator()(wl_display* display) const noexcept -> void;
};

} // namespace mired::wayland

export namespace mired::wayland {

// A connection to the compositor. Its events are read and handled while
// run() runs, and the requests made through it are sent each time the loop
// is about to wait.
class Connection {
public:
    // To the compositor $WAYLAND_DISPLAY names, `wayland-0` if it's unset,
    // or over the socket $WAYLAND_SOCKET passes.
    static auto connect() -> err::Result<Connection>;

    // Over `fd`, a connected socket, which the connection takes over.
    static auto connect_to_fd(int fd) -> err::Result<Connection>;

    auto display() const noexcept -> wl_display* {
        return display_.get();
    }

    // Reads and handles events, and sends requests, until stopped or until
    // the connection fails: with ConnectionLost, or ProtocolError.
    auto run() -> event::Task<>;

    // Completes once the compositor has handled every request made before
    // it, and so sent the events they cause. run() has to be running.
    auto roundtrip() const noexcept -> RoundtripSender {
        return {display_.get()};
    }

private:
    explicit Connection(wl_display* display) : display_(display) {}

    std::unique_ptr<wl_display, Disconnect> display_;
};

class Outputs;

// An output, from the time it has sent its name until the compositor
// removes it.
class Output {
public:
    // The compositor's name for it, such as "DP-1"; for outputs older than
    // wl_output version 4, which have none, `output-<registry name>`.
    auto name() const noexcept -> std::string_view {
        return name_;
    }

    // A human-readable description, empty before wl_output version 4.
    auto description() const noexcept -> std::string_view {
        return description_;
    }

    auto proxy() const noexcept -> wl_output* {
        return proxy_.get();
    }

private:
    friend class Outputs;

    struct Events {
        Output* output;

        auto name(const char* name) -> void;
        auto description(const char* description) -> void;
        auto done() -> void;
    };

    Output(Outputs* outputs, std::uint32_t registry_name, wl_output* proxy);

    Outputs* outputs_;
    std::uint32_t registry_name_;
    Handle<wl_output> proxy_;
    Events events_{this};
    std::string name_;
    std::string description_;
    // Whether output_added has been called.
    bool announced_ = false;
};

} // namespace mired::wayland

namespace mired::wayland {

// The events Outputs reports, in the shape of a protocol listener so the
// same binding sends them to the handler's functions.
struct OutputsListener {
    void (*output_added)(void* data, Outputs* outputs, Output& output);
    void (*output_removed)(void* data, Outputs* outputs, Output& output);
};

} // namespace mired::wayland

export namespace mired::wayland {

// The compositor's outputs, and its gamma manager. Calls `handler`'s
//
//     output_added(wayland::Output& output)
//     output_removed(wayland::Output& output)
//
// once an output has sent its name and description (its first `done`), and
// just before an output the compositor removed is destroyed. Either can be
// left out; `handler` has to outlive the Outputs.
class Outputs {
public:
    template <typename Handler>
    Outputs(Connection& connection, Handler& handler)
            : Outputs(connection, &handler, &listener<OutputsListener, Handler>) {}

    ~Outputs();
    Outputs(const Outputs&) = delete;
    auto operator=(const Outputs&) -> Outputs& = delete;

    // The compositor's zwlr_gamma_control_manager_v1, or null if it has
    // none. Known after the first roundtrip.
    auto gamma_manager() const noexcept -> zwlr_gamma_control_manager_v1* {
        return gamma_manager_.get();
    }

private:
    friend class Output;

    struct RegistryEvents {
        Outputs* outputs;

        auto global(std::uint32_t name, const char* interface, std::uint32_t version) -> void;
        auto global_remove(std::uint32_t name) -> void;
    };

    Outputs(Connection& connection, void* handler, const OutputsListener* listener);

    auto announce(Output& output) -> void;

    void* handler_;
    const OutputsListener* listener_;
    RegistryEvents registry_events_{this};
    Handle<wl_registry> registry_;
    std::vector<std::unique_ptr<Output>> outputs_;
    Handle<zwlr_gamma_control_manager_v1> gamma_manager_;
    std::uint32_t gamma_manager_name_ = 0;
    // Whether the log has said that old outputs get made-up names.
    bool noted_unnamed_ = false;
};

} // namespace mired::wayland
