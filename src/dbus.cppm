// D-Bus, over sd-bus (src/dbus/sd-bus.h).
//
// A Bus is one connection. Its messages are read and handled while run()
// runs, the same way as the Wayland connection's:
//
//     auto bus = dbus::Bus::user();
//     co_await bus->request_name("io.github.sarowish.Mired1");
//
// Method calls are asynchronous: `call` sends one and completes with the
// reply.
//
// An object on the bus is a class whose annotated member functions make up a
// D-Bus interface, and Object puts one on a Bus:
//
//     class [[=dbus::interface("io.github.sarowish.Mired1")]]
//     Control {
//     public:
//         [[=dbus::property]]
//         auto temperature() const -> std::uint32_t;
//         auto set_temperature(std::uint32_t kelvin) -> err::Result<void>;
//
//         [[=dbus::method,
//           =dbus::returns("temperature")]]
//         auto adjust_temperature(std::int32_t delta, std::int32_t duration_ms)
//             -> err::Result<std::uint32_t>;
//     };
//
//     auto object = dbus::Object<Control>::add(*bus, "/io/github/sarowish/Mired1", control);
//
// Names go from snake_case to D-Bus's CamelCase: the property Temperature,
// the method AdjustTemperature. Parameters keep theirs, and dbus::returns
// names what a method returns: AdjustTemperature(i delta, i duration_ms) ->
// (u temperature), as introspection shows it (except with basu, which has
// no names). A failing setter or method answers with the error
// <interface>.Error.<variant name>, such as
// io.github.sarowish.Mired1.Error.TemperatureOutOfRange, and the error's text
// as its message.
//
// Changed properties are announced with PropertiesChanged, found by
// comparing every property with what was last announced: after each message
// the bus handles, which catches changes D-Bus calls make, and each time the
// loop is about to wait, which catches every other change. So getters have
// to be cheap and change nothing.
module;

#include "dbus/sd-bus.h"

export module mired.dbus;

import std;
import mired.err;
import mired.event;
import mired.reflect;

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

// A reply didn't have the type the caller's declaration of the member
// says, as when client and object were built from different declarations.
struct [[=err::display("{member} answered with \"{got}\", not \"{expected}\"")]]
UnexpectedReply {
    // interface.Member, the method or property called.
    std::string member;
    // D-Bus signatures.
    std::string expected;
    std::string got;
};

// Properties read from an object lack one the caller needs, as when the
// object was built from an older declaration of the interface.
struct [[=err::display("{interface} has no property {property}")]]
MissingProperty {
    std::string interface;
    // Its D-Bus name, such as Temperature.
    std::string property;
};

// Where call(), get() and set() go: the object at `path` of the connection
// that owns `destination`.
struct Target {
    std::string destination;
    std::string path;
    // Whether the bus may start `destination`'s service, if nothing owns the
    // name, to deliver the call (D-Bus activation).
    bool start = true;
};

struct UnrefMessage {
    auto operator()(sd_bus_message* message) const noexcept -> void {
        sd_bus_message_unref(message);
    }
};

// A message, holding a reference to it.
using Message = std::unique_ptr<sd_bus_message, UnrefMessage>;

// A value of one of the types properties can have.
using Value = std::variant<bool, std::int32_t, std::uint32_t, double, std::string>;

// Properties by D-Bus name, as GetAll and PropertiesChanged give them.
using Properties = std::map<std::string, Value, std::less<>>;

// A PropertiesChanged signal, or a GetAll reply, as read for interface T.
// `serial` is the message's serial number from `sender`, whose later messages
// have higher ones.
struct Snapshot {
    Properties values;
    std::string sender;
    std::uint64_t serial;
};

// A NameOwnerChanged signal: `name` went from `old_owner` to `new_owner`,
// unique names, each empty for none.
struct OwnerChange {
    std::string name;
    std::string old_owner;
    std::string new_owner;
};

// A rule for the signals a Subscription receives (D-Bus Specification,
// "Match Rules"). Names hold no quotes.
struct Rule {
    std::string sender;
    std::string path;
    std::string interface;
    std::string member;
    // The first argument, which for NameOwnerChanged is the name and for
    // PropertiesChanged the interface.
    std::string arg0 = {};
};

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

// The objects on a bus, and what each last announced; defined in dbus.cpp.
struct Registry;

struct DeleteRegistry {
    auto operator()(Registry* registry) const noexcept -> void;
};

// One object on a bus.
struct Registration;

struct DeleteRegistration {
    auto operator()(Registration* registration) const noexcept -> void;
};

// How to read one of an object's properties.
struct PropertyRead {
    // The D-Bus name.
    const char* name;
    auto (*read)(const void* object) -> Value;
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
class Bus;

} // namespace mired::dbus

namespace mired::dbus {

// Puts `object` on `bus` at `path`, with `vtable` describing `interface`.
auto add_object(
    Bus& bus,
    std::string path,
    const char* interface,
    const sd_bus_vtable* vtable,
    void* object,
    std::span<const PropertyRead> properties
) -> err::Result<std::unique_ptr<Registration, DeleteRegistration>>;

} // namespace mired::dbus

export namespace mired::dbus {

class Bus {
public:
    // To the user's session bus: $DBUS_SESSION_BUS_ADDRESS, or
    // $XDG_RUNTIME_DIR/bus if that's unset.
    static auto user() -> err::Result<Bus>;

    // To a bus over `fd`, a connected socket, which the Bus takes over.
    static auto connect_to_fd(int fd) -> err::Result<Bus>;

    // Straight to a peer at `address`, a D-Bus address such as
    // `unix:path=/run/user/1000/systemd/private`, rather than to a bus: it
    // says no Hello and has no name. The connection completes while run()
    // runs, and calls made before then wait for it.
    static auto connect_to_peer(const std::string& address) -> err::Result<Bus>;

    // To the bus at `address`, a D-Bus address, trusting its peers as user()
    // does the session bus's: any of them may call methods and set
    // properties. So only for a bus whose peers are all the same user.
    static auto connect(const std::string& address) -> err::Result<Bus>;

    // Takes over `bus`, a started connection, such as one sd-bus was told to
    // serve as the bus end of.
    static auto adopt(sd_bus* bus) noexcept -> Bus {
        return Bus(bus);
    }

    auto get() const noexcept -> sd_bus* {
        return bus_.get();
    }

    // False once the connection has closed, as after run() failed with
    // ConnectionLost.
    auto is_open() const noexcept -> bool {
        return sd_bus_is_open(bus_.get()) > 0;
    }

    // Reads and handles messages, and writes those sent, until stopped or
    // until the connection fails with ConnectionLost.
    auto run() -> event::Task<>;

    // Asks the bus for `name`, failing with NameTaken if another connection
    // has it: the request isn't queued for when it's free.
    auto request_name(std::string name) -> event::Task<>;

private:
    friend auto add_object(
        Bus& bus,
        std::string path,
        const char* interface,
        const sd_bus_vtable* vtable,
        void* object,
        std::span<const PropertyRead> properties
    ) -> err::Result<std::unique_ptr<Registration, DeleteRegistration>>;

    explicit Bus(sd_bus* bus);

    std::unique_ptr<sd_bus, CloseBus> bus_;
    // On the heap, so objects can point to it while the Bus moves.
    std::unique_ptr<Registry, DeleteRegistry> objects_;
};

} // namespace mired::dbus

export namespace mired::dbus {

struct Interface {
    reflect::FixedString<256> name;
};

struct Property {};

struct Method {};

struct Returns {
    reflect::FixedString<256> name;
};

// On a class: the name of the D-Bus interface its annotated members make up.
consteval auto interface(const char* name) -> Interface {
    return {reflect::FixedString<256>(name)};
}

// On a const member function taking nothing: a property, read with it. A
// member function `set_<name>` taking the property's type and returning
// err::Result<void> makes it writable.
inline constexpr Property property{};

// On a member function: a method. It runs to completion before the reply.
inline constexpr Method method{};

// On a method that returns a value: the value's name. D-Bus names a
// method's arguments either all or none, and a return value has no name in
// C++.
consteval auto returns(const char* name) -> Returns {
    return {reflect::FixedString<256>(name)};
}

} // namespace mired::dbus

namespace mired::dbus {

// Aliases to reflect: std's are using-declarations, which `^^` can't take.
using Int32 = std::int32_t;
using Uint32 = std::uint32_t;

// The D-Bus type code of `type` (D-Bus Specification, "Basic types"), for
// the types objects can use, or 0 for any other.
consteval auto type_code(std::meta::info type) -> char {
    const auto real = std::meta::dealias(std::meta::remove_cvref(type));
    if (real == ^^bool) {
        return 'b';
    }
    if (real == std::meta::dealias(^^Int32)) {
        return 'i';
    }
    if (real == std::meta::dealias(^^Uint32)) {
        return 'u';
    }
    if (real == ^^double) {
        return 'd';
    }
    if (real == std::meta::dealias(^^std::string)) {
        return 's';
    }
    return 0;
}

consteval auto is_result(std::meta::info type) -> bool {
    const auto real = std::meta::dealias(type);
    if (!std::meta::has_template_arguments(real) || std::meta::template_of(real) != ^^std::expected)
    {
        return false;
    }
    return std::meta::dealias(std::meta::template_arguments_of(real)[1]) == ^^err::Error;
}

// What a method or property returns to the caller: T for err::Result<T>.
consteval auto returned_value(std::meta::info type) -> std::meta::info {
    return is_result(type) ? std::meta::template_arguments_of(std::meta::dealias(type))[0] : type;
}

// The public, named member functions of `type`, other than constructors,
// destructors and assignments. Not a template: a consteval template over
// members_of crashes GCC 16 here, as in mired.wayland.
consteval auto functions_of(std::meta::info type) -> std::vector<std::meta::info> {
    std::vector<std::meta::info> functions;
    for (const auto member : std::meta::members_of(type, std::meta::access_context::unprivileged()))
    {
        if (std::meta::is_function(member) && std::meta::has_identifier(member)
            && !std::meta::is_special_member_function(member))
        {
            functions.push_back(member);
        }
    }
    return functions;
}

consteval auto functions_with(
    std::meta::info type,
    std::meta::info annotation
) -> std::vector<std::meta::info> {
    std::vector<std::meta::info> found;
    for (const auto function : functions_of(type)) {
        if (!std::meta::annotations_of_with_type(function, annotation).empty()) {
            found.push_back(function);
        }
    }
    return found;
}

// The property `getter`'s setter, or a null reflection.
consteval auto setter_of(std::meta::info type, std::meta::info getter) -> std::meta::info {
    const auto name = "set_" + std::string(std::meta::identifier_of(getter));
    for (const auto function : functions_of(type)) {
        if (std::meta::identifier_of(function) == name) {
            return function;
        }
    }
    return {};
}

// Whether `name` can name a D-Bus member or argument (D-Bus Specification,
// "Member names").
consteval auto is_member_name(std::string_view name) -> bool {
    const auto letter = [](char c) {
        return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || c == '_';
    };
    const auto digit = [](char c) {
        return '0' <= c && c <= '9';
    };
    return !name.empty() && name.size() <= 255 && letter(name.front())
           && std::ranges::all_of(name, [&](char c) { return letter(c) || digit(c); });
}

// `adjust_temperature` as `AdjustTemperature`.
consteval auto camel_case(std::string_view snake) -> std::string {
    std::string camel;
    bool upper = true;
    for (const char c : snake) {
        if (c == '_') {
            upper = true;
            continue;
        }
        camel += upper && 'a' <= c && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        upper = false;
    }
    return camel;
}

// Text sd-bus's vtable points to, kept in static storage. Each FixedString
// is zero-filled past its text, so its text ends in a null character.
using Text = reflect::FixedString<256>;

struct MethodText {
    Text member;
    Text signature;
    Text result;
    // Each parameter's name, then the result's, each followed by a null
    // character, as sd-bus's introspection reads them.
    Text names;
};

struct PropertyText {
    Text member;
    Text signature;
};

consteval auto method_text(std::meta::info function) -> MethodText {
    std::string signature;
    std::string names;
    for (const auto parameter : std::meta::parameters_of(function)) {
        signature += type_code(std::meta::type_of(parameter));
        names += std::meta::identifier_of(parameter);
        names += '\0';
    }
    const auto returned = returned_value(std::meta::return_type_of(function));
    std::string result;
    if (returned != ^^void) {
        result = std::string(1, type_code(returned));
        names += reflect::annotation<Returns>(function)->name.view();
        names += '\0';
    }
    return {
        .member = Text(camel_case(std::meta::identifier_of(function))),
        .signature = Text(signature),
        .result = Text(result),
        .names = Text(names),
    };
}

consteval auto property_text(std::meta::info getter) -> PropertyText {
    return {
        .member = Text(camel_case(std::meta::identifier_of(getter))),
        .signature = Text(std::string(1, type_code(std::meta::return_type_of(getter)))),
    };
}

} // namespace mired::dbus

export namespace mired::dbus {

// Problems with `type` as an object's class, or an empty string if there
// are none. Object checks this with a static_assert, so the message becomes
// the compile error.
consteval auto check_interface(std::meta::info type) -> std::string {
    const auto name = std::string(std::meta::identifier_of(type));
    if (std::meta::annotations_of_with_type(type, ^^Interface).size() != 1) {
        return name + " needs exactly one dbus::interface";
    }
    for (const auto member :
        std::meta::nonstatic_data_members_of(type, std::meta::access_context::unchecked()))
    {
        if (!std::meta::annotations_of_with_type(member, ^^Property).empty()
            || !std::meta::annotations_of_with_type(member, ^^Method).empty()
            || !std::meta::annotations_of_with_type(member, ^^Returns).empty())
        {
            return std::string(std::meta::identifier_of(member))
                   + ": dbus::property, dbus::method and dbus::returns go on member functions";
        }
    }
    const auto functions = functions_of(type);
    for (const auto function : functions) {
        const auto function_name = std::string(std::meta::identifier_of(function));
        const bool is_property = !std::meta::annotations_of_with_type(function, ^^Property).empty();
        const bool is_method = !std::meta::annotations_of_with_type(function, ^^Method).empty();
        const auto returns_count = reflect::annotation_count<Returns>(function);
        if (returns_count != 0 && !is_method) {
            return function_name + ": dbus::returns goes on a dbus::method";
        }
        if (!is_property && !is_method) {
            continue;
        }
        if (is_property && is_method) {
            return function_name + " can't be both a dbus::property and a dbus::method";
        }
        const auto same_name = [&](std::meta::info other) {
            return std::meta::identifier_of(other) == function_name;
        };
        if (std::ranges::count_if(functions, same_name) > 1) {
            return function_name + " is overloaded";
        }
        if (std::meta::is_static_member(function)) {
            return function_name + " must be a non-static member function";
        }

        if (is_property) {
            const auto value = std::meta::return_type_of(function);
            if (!std::meta::is_const(function) || !std::meta::parameters_of(function).empty()) {
                return function_name
                       + ": a dbus::property must be a const member function taking nothing";
            }
            if (type_code(value) == 0) {
                return function_name
                       + ": a property must be bool, std::int32_t, std::uint32_t, double or "
                         "std::string";
            }
            if (const auto setter = setter_of(type, function); setter != std::meta::info{}) {
                const auto parameters = std::meta::parameters_of(setter);
                const bool takes_value =
                    parameters.size() == 1
                    && std::meta::dealias(
                           std::meta::remove_cvref(std::meta::type_of(parameters[0]))
                       ) == std::meta::dealias(value);
                const auto returned = std::meta::return_type_of(setter);
                if (!takes_value || !is_result(returned) || returned_value(returned) != ^^void) {
                    return "set_" + function_name
                           + " must take the property's type and return err::Result<void>";
                }
            }
        } else {
            for (const auto parameter : std::meta::parameters_of(function)) {
                if (type_code(std::meta::type_of(parameter)) == 0) {
                    return function_name
                           + ": a method's parameters must be bool, std::int32_t, std::uint32_t, "
                             "double or std::string";
                }
                if (!std::meta::has_identifier(parameter)) {
                    return function_name + ": name every parameter; D-Bus shows the names";
                }
            }
            const auto value = returned_value(std::meta::return_type_of(function));
            if (type_code(value) == 0 && value != ^^void) {
                return function_name
                       + ": a method must return void, a property's type, or err::Result of either";
            }
            if (value == ^^void) {
                if (returns_count != 0) {
                    return function_name + " returns nothing, so it takes no dbus::returns";
                }
            } else if (returns_count != 1) {
                return function_name + " returns a value, so it needs exactly one dbus::returns";
            } else if (!is_member_name(reflect::annotation<Returns>(function)->name.view())) {
                return function_name
                       + ": dbus::returns takes letters, digits and underscores, not starting "
                         "with a digit";
            }
        }
    }
    return {};
}

template <typename T>
consteval auto check_interface() -> std::string {
    return check_interface(^^T);
}

} // namespace mired::dbus

namespace mired::dbus {

template <typename V>
auto append(sd_bus_message* message, const V& value) -> int {
    if constexpr (std::same_as<V, bool>) {
        const int wire = value ? 1 : 0;
        return sd_bus_message_append_basic(message, 'b', &wire);
    } else if constexpr (std::same_as<V, std::string>) {
        return sd_bus_message_append_basic(message, 's', value.c_str());
    } else {
        return sd_bus_message_append_basic(message, type_code(^^V), &value);
    }
}

template <typename V>
auto read(sd_bus_message* message, V& value) -> int {
    if constexpr (std::same_as<V, bool>) {
        int wire = 0;
        const int result = sd_bus_message_read_basic(message, 'b', &wire);
        value = wire != 0;
        return result;
    } else if constexpr (std::same_as<V, std::string>) {
        const char* text = nullptr;
        const int result = sd_bus_message_read_basic(message, 's', &text);
        if (result > 0) {
            value = text;
        }
        return result;
    } else {
        return sd_bus_message_read_basic(message, type_code(^^V), &value);
    }
}

// Answers `call` with `value`.
template <typename V>
auto reply(sd_bus_message* call, const V& value) -> int {
    sd_bus_message* raw = nullptr;
    if (const int result = sd_bus_message_new_method_return(call, &raw); result < 0) {
        return result;
    }
    const Message message(raw);
    if (const int result = append(raw, value); result < 0) {
        return result;
    }
    return sd_bus_send(nullptr, raw, nullptr);
}

// Fails a call or a property write with `failure`, as the error
// <interface>.Error.<variant name> with the error's text; returns what the
// callback has to.
auto fail_call(sd_bus_error* error, std::string_view interface, const err::Error& failure) -> int;

template <typename T>
inline constexpr auto interface_name = *reflect::annotation<Interface>(^^T);

template <typename T>
inline constexpr auto method_functions = std::define_static_array(functions_with(^^T, ^^Method));

template <typename T>
inline constexpr auto property_functions =
    std::define_static_array(functions_with(^^T, ^^Property));

template <typename T>
inline constexpr auto method_texts = [] {
    std::array<MethodText, method_functions<T>.size()> texts{};
    for (std::size_t i = 0; i < texts.size(); ++i) {
        texts[i] = method_text(method_functions<T>[i]);
    }
    return texts;
}();

template <typename T>
inline constexpr auto property_texts = [] {
    std::array<PropertyText, property_functions<T>.size()> texts{};
    for (std::size_t i = 0; i < texts.size(); ++i) {
        texts[i] = property_text(property_functions<T>[i]);
    }
    return texts;
}();

template <typename T, std::meta::info Getter>
auto get_property(
    sd_bus*,
    const char*,
    const char*,
    const char*,
    sd_bus_message* reply,
    void* object,
    sd_bus_error*
) -> int {
    return append(reply, static_cast<const T*>(object)->[:Getter:]());
}

template <typename T, std::meta::info Getter>
auto read_property(const void* object) -> Value {
    return Value(static_cast<const T*>(object)->[:Getter:]());
}

template <typename T, std::meta::info Setter>
auto set_property(
    sd_bus*,
    const char*,
    const char* interface,
    const char*,
    sd_bus_message* value,
    void* object,
    sd_bus_error* error
) -> int {
    using V =
        std::remove_cvref_t<typename[:std::meta::type_of(std::meta::parameters_of(Setter)[0]):]>;
    V decoded{};
    if (const int result = read(value, decoded); result < 0) {
        return result;
    }
    auto result = static_cast<T*>(object)->[:Setter:](std::move(decoded));
    if (!result) {
        return fail_call(error, interface, result.error());
    }
    return 0;
}

consteval auto argument_types(std::meta::info function) -> std::vector<std::meta::info> {
    std::vector<std::meta::info> types;
    for (const auto parameter : std::meta::parameters_of(function)) {
        types.push_back(std::meta::remove_cvref(std::meta::type_of(parameter)));
    }
    return types;
}

template <typename T, std::meta::info Function>
auto call_method(sd_bus_message* message, void* object, sd_bus_error* error) -> int {
    using Arguments = typename[:std::meta::substitute(^^std::tuple, argument_types(Function)):];
    using Returned = typename[:std::meta::return_type_of(Function):];
    Arguments arguments;
    int status = 0;
    std::apply(
        [&](auto&... argument) { ((status = status < 0 ? status : read(message, argument)), ...); },
        arguments
    );
    if (status < 0) {
        return status;
    }
    auto& self = *static_cast<T*>(object);
    const auto invoke = [&] {
        return std::apply(
            [&](auto&... argument) { return self.[:Function:](std::move(argument)...); },
            arguments
        );
    };
    int result = 0;
    if constexpr (std::is_void_v<Returned>) {
        invoke();
        result = sd_bus_reply_method_return(message, nullptr);
    } else if constexpr (is_result(^^Returned)) {
        auto returned = invoke();
        if (!returned) {
            return fail_call(error, interface_name<T>.name.view(), returned.error());
        }
        if constexpr (std::is_void_v<typename Returned::value_type>) {
            result = sd_bus_reply_method_return(message, nullptr);
        } else {
            result = reply(message, *returned);
        }
    } else {
        result = reply(message, invoke());
    }
    // Positive: the call is answered.
    return result < 0 ? result : 1;
}

// sd-bus's description of T's interface: its methods, then its properties.
// Each property announces its changes with its value. In static storage,
// whose unused bytes are zero, as sd-bus needs.
template <typename T>
inline constexpr auto vtable = [] {
    std::array<sd_bus_vtable, method_functions<T>.size() + property_functions<T>.size() + 2>
        table{};
    std::size_t entry = 0;
    table[entry++] = sd_bus_vtable SD_BUS_VTABLE_START(0);
    // Unused for an interface with no members: the loops expand to nothing.
    [[maybe_unused]] std::size_t index = 0;
    template for (constexpr auto function : method_functions<T>) {
        const auto& text = method_texts<T>[index++];
#if defined(SD_BUS_METHOD_WITH_NAMES)
        table[entry++] = sd_bus_vtable SD_BUS_METHOD_WITH_NAMES(
            text.member.text,
            text.signature.text,
            text.names.text,
            text.result.text,
            ,
            (&call_method<T, function>),
            0
        );
#else
        // basu: without parameter names.
        table[entry++] = sd_bus_vtable SD_BUS_METHOD(
            text.member.text,
            text.signature.text,
            text.result.text,
            (&call_method<T, function>),
            0
        );
#endif
    }
    index = 0;
    template for (constexpr auto getter : property_functions<T>) {
        const auto& text = property_texts<T>[index++];
        constexpr auto setter = setter_of(^^T, getter);
        if constexpr (setter == std::meta::info{}) {
            table[entry++] = sd_bus_vtable SD_BUS_PROPERTY(
                text.member.text,
                text.signature.text,
                (&get_property<T, getter>),
                0,
                SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE
            );
        } else {
            table[entry++] = sd_bus_vtable SD_BUS_WRITABLE_PROPERTY(
                text.member.text,
                text.signature.text,
                (&get_property<T, getter>),
                (&set_property<T, setter>),
                0,
                SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE
            );
        }
    }
    table[entry++] = sd_bus_vtable SD_BUS_VTABLE_END;
    return table;
}();

template <typename T>
inline constexpr auto property_reads = [] {
    std::array<PropertyRead, property_functions<T>.size()> reads{};
    // Unused for an interface with no properties: the loop expands to nothing.
    [[maybe_unused]] std::size_t index = 0;
    template for (constexpr auto getter : property_functions<T>) {
        reads[index] = {
            .name = property_texts<T>[index].member.text,
            .read = &read_property<T, getter>,
        };
        ++index;
    }
    return reads;
}();

} // namespace mired::dbus

export namespace mired::dbus {

// An object on a bus, there until the Object goes. T's annotated member
// functions make up its interface (see the top of this file).
template <typename T>
class Object {
public:
    // Puts `object` on `bus` at `path`. The bus and the object have to
    // outlive the Object.
    static auto add(Bus& bus, std::string path, T& object) -> err::Result<Object> {
        static_assert(check_interface<T>().empty(), check_interface<T>());
        auto registration = add_object(
            bus,
            std::move(path),
            interface_name<T>.name.text,
            vtable<T>.data(),
            &object,
            property_reads<T>
        );
        if (!registration) {
            return std::unexpected(std::move(registration).error());
        }
        return Object(std::move(*registration));
    }

private:
    explicit Object(std::unique_ptr<Registration, DeleteRegistration> registration)
            : registration_(std::move(registration)) {}

    std::unique_ptr<Registration, DeleteRegistration> registration_;
};

} // namespace mired::dbus

namespace mired::dbus {

// A method call to `member` of `interface` on `target`'s object, sent with
// or without auto-start as `target` says.
auto call_to(
    Bus& bus,
    const Target& target,
    const char* interface,
    const char* member
) -> err::Result<Message>;

// sd-bus's `call` failing with `result`, a negative errno.
auto failure(const char* call, int result) -> err::Error;

// Fails with UnexpectedReply, naming `member`, unless `reply`'s signature
// is `expected`.
auto check_reply(
    sd_bus_message* reply,
    std::string_view member,
    std::string_view expected
) -> err::Result<void>;

// Enters the variant that is `reply`'s value, failing with UnexpectedReply,
// naming `member`, unless it holds a value of signature `expected`.
auto enter_variant(
    sd_bus_message* reply,
    std::string_view member,
    std::string_view expected
) -> err::Result<void>;

// The class whose member `member` is.
template <std::meta::info Member>
using InterfaceOf = typename[:std::meta::parent_of(Member):];

// What calling `Function` takes and returns.
template <std::meta::info Function>
using Arguments = typename[:std::meta::substitute(^^std::tuple, argument_types(Function)):];

template <std::meta::info Function>
using Returned = typename[:returned_value(std::meta::return_type_of(Function)):];

template <std::meta::info Getter>
using PropertyType = std::remove_cvref_t<typename[:std::meta::return_type_of(Getter):]>;

template <std::meta::info Member>
consteval auto check_member(std::meta::info annotation) -> bool {
    return !std::meta::annotations_of_with_type(Member, annotation).empty();
}

template <std::meta::info Function>
inline constexpr auto client_method_text = method_text(Function);

template <std::meta::info Getter>
inline constexpr auto client_property_text = property_text(Getter);

template <std::meta::info Function>
auto send(
    Bus& bus,
    Target target,
    Arguments<Function> arguments
) -> event::Task<Returned<Function>> {
    using T = InterfaceOf<Function>;
    const char* interface = interface_name<T>.name.text;
    const auto& text = client_method_text<Function>;
    auto message = call_to(bus, target, interface, text.member.text);
    if (!message) {
        co_yield ex::with_error(std::move(message).error());
    }
    int status = 0;
    std::apply(
        [&](const auto&... argument) {
            ((status = status < 0 ? status : append(message->get(), argument)), ...);
        },
        arguments
    );
    if (status < 0) {
        co_yield ex::with_error(failure("sd_bus_message_append", status));
    }
    auto reply = co_await event::into_result(call(std::move(*message)));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
    const auto member = std::format("{}.{}", interface, text.member.view());
    if (auto checked = check_reply(reply->get(), member, text.result.view()); !checked) {
        co_yield ex::with_error(std::move(checked).error());
    }
    if constexpr (!std::is_void_v<Returned<Function>>) {
        Returned<Function> value{};
        if (const int result = read(reply->get(), value); result < 0) {
            co_yield ex::with_error(failure("sd_bus_message_read", result));
        }
        co_return value;
    }
}

} // namespace mired::dbus

export namespace mired::dbus {

// Calls `Function`, a dbus::method of an annotated interface, on `target`'s
// object, and completes with what it returns. Its interface and member
// names, and the types of its arguments and value, all come from its
// declaration; `arguments` convert to its parameters as for a C++ call:
//
//     auto kelvin = co_await dbus::call<^^Lamp::adjust_temperature>(bus, target, -500);
//
// Fails with CallFailed if the object answers with an error, as when the
// member fails, or if no answer comes; and with UnexpectedReply if the
// answer isn't of the type the declaration says. The bus's run() has to be
// running.
template <std::meta::info Function, typename... Values>
    requires std::constructible_from<Arguments<Function>, Values...>
auto call(Bus& bus, Target target, Values&&... arguments) -> event::Task<Returned<Function>> {
    static_assert(check_member<Function>(^^Method), "call takes a dbus::method");
    static_assert(check_interface<InterfaceOf<Function>>().empty());
    // Converted here, not in the coroutine, which would keep references to
    // temporaries that are gone by the time it runs.
    return send<Function>(
        bus,
        std::move(target),
        Arguments<Function>(std::forward<Values>(arguments)...)
    );
}

// Reads the property `Getter`, a dbus::property of an annotated interface,
// from `target`'s object, as call() calls methods.
template <std::meta::info Getter>
auto get(Bus& bus, Target target) -> event::Task<PropertyType<Getter>> {
    static_assert(check_member<Getter>(^^Property), "get takes a dbus::property");
    static_assert(check_interface<InterfaceOf<Getter>>().empty());
    const char* interface = interface_name<InterfaceOf<Getter>>.name.text;
    const auto& text = client_property_text<Getter>;
    auto message = call_to(bus, target, "org.freedesktop.DBus.Properties", "Get");
    if (!message) {
        co_yield ex::with_error(std::move(message).error());
    }
    if (const int result = sd_bus_message_append(message->get(), "ss", interface, text.member.text);
        result < 0)
    {
        co_yield ex::with_error(failure("sd_bus_message_append", result));
    }
    auto reply = co_await event::into_result(call(std::move(*message)));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
    const auto member = std::format("{}.{}", interface, text.member.view());
    if (auto entered = enter_variant(reply->get(), member, text.signature.view()); !entered) {
        co_yield ex::with_error(std::move(entered).error());
    }
    PropertyType<Getter> value{};
    if (const int result = read(reply->get(), value); result < 0) {
        co_yield ex::with_error(failure("sd_bus_message_read", result));
    }
    co_return value;
}

// Writes `value` to the property `Getter` of `target`'s object, which has
// to have a setter, as call() calls methods.
template <std::meta::info Getter>
auto set(Bus& bus, Target target, PropertyType<Getter> value) -> event::Task<> {
    static_assert(check_member<Getter>(^^Property), "set takes a dbus::property");
    static_assert(
        setter_of(std::meta::parent_of(Getter), Getter) != std::meta::info{},
        "set takes a property with a setter"
    );
    static_assert(check_interface<InterfaceOf<Getter>>().empty());
    const char* interface = interface_name<InterfaceOf<Getter>>.name.text;
    const auto& text = client_property_text<Getter>;
    auto message = call_to(bus, target, "org.freedesktop.DBus.Properties", "Set");
    if (!message) {
        co_yield ex::with_error(std::move(message).error());
    }
    sd_bus_message* raw = message->get();
    int result = sd_bus_message_append(raw, "ss", interface, text.member.text);
    if (result >= 0) {
        result = sd_bus_message_open_container(raw, 'v', text.signature.text);
    }
    if (result >= 0) {
        result = append(raw, value);
    }
    if (result >= 0) {
        result = sd_bus_message_close_container(raw);
    }
    if (result < 0) {
        co_yield ex::with_error(failure("sd_bus_message_append", result));
    }
    auto reply = co_await event::into_result(call(std::move(*message)));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
    const auto member = std::format("{}.{}", interface, text.member.view());
    if (auto checked = check_reply(reply->get(), member, ""); !checked) {
        co_yield ex::with_error(std::move(checked).error());
    }
}

} // namespace mired::dbus

namespace mired::dbus {

// The entries of the a{sv} `message` is at whose names are among `known`,
// the properties of `interface`; others are skipped, so a client reads what
// its declaration of the interface knows. Fails with UnexpectedReply if a
// known one has another type.
auto read_dictionary(
    sd_bus_message* message,
    std::string_view interface,
    std::span<const PropertyText> known
) -> err::Result<Properties>;

// A Snapshot of `values`, read from `message`, with its sender and serial
// number.
auto snapshot_of(sd_bus_message* message, Properties values) -> Snapshot;

} // namespace mired::dbus

export namespace mired::dbus {

// The signals that match some rules, as a connection to a bus receives
// them: from when the bus has confirmed the rules until the Subscription
// is destroyed, which has to happen before the Bus is. Only on connections
// to a bus, which confirm rules; a peer connection never would.
//
//     auto changes = co_await dbus::Subscription::add(bus, rules);
//     auto signal = co_await changes.next();
class Subscription {
public:
    // Asks the bus to send the signals that match any of `rules`, and
    // completes once it has confirmed every rule, so signals sent from then
    // on arrive. Fails with CallFailed if the bus refuses one.
    static auto add(Bus& bus, std::vector<Rule> rules) -> event::Task<Subscription>;

    Subscription(Subscription&&) noexcept;
    auto operator=(Subscription&&) noexcept -> Subscription&;
    ~Subscription();

    // The next signal, in the order they arrived; waits for one if none
    // is waiting.
    auto next() -> event::Task<Message>;

    struct State;

private:
    explicit Subscription(std::unique_ptr<State> state);

    std::unique_ptr<State> state_;
};

// Reads the NameOwnerChanged signal `signal`.
auto read_owner_change(const Message& signal) -> err::Result<OwnerChange>;

// The member a message calls or signals, such as PropertiesChanged.
auto member_of(const Message& message) -> std::string_view;

// Reads the PropertiesChanged signal `signal` for interface T: the changed
// properties its declaration knows. A signal for another interface changes
// nothing. Fails with UnexpectedReply if one of them has another type.
template <typename T>
auto read_changes(const Message& signal) -> err::Result<Snapshot> {
    static_assert(check_interface<T>().empty(), check_interface<T>());
    const char* interface = nullptr;
    if (const int result = sd_bus_message_read(signal.get(), "s", &interface); result < 0) {
        return std::unexpected(failure("sd_bus_message_read", result));
    }
    if (std::string_view(interface) != interface_name<T>.name.view()) {
        return snapshot_of(signal.get(), {});
    }
    auto values = read_dictionary(signal.get(), interface_name<T>.name.view(), property_texts<T>);
    if (!values) {
        return std::unexpected(std::move(values).error());
    }
    return snapshot_of(signal.get(), std::move(*values));
}

// Reads every property of T that `target`'s object has, with GetAll, as
// call() calls methods. Fails with UnexpectedReply if one has another type.
template <typename T>
auto get_all(Bus& bus, Target target) -> event::Task<Snapshot> {
    static_assert(check_interface<T>().empty(), check_interface<T>());
    const char* interface = interface_name<T>.name.text;
    auto message = call_to(bus, target, "org.freedesktop.DBus.Properties", "GetAll");
    if (!message) {
        co_yield ex::with_error(std::move(message).error());
    }
    if (const int result = sd_bus_message_append(message->get(), "s", interface); result < 0) {
        co_yield ex::with_error(failure("sd_bus_message_append", result));
    }
    auto reply = co_await event::into_result(call(std::move(*message)));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
    const auto member = std::format("{}.GetAll", interface);
    if (auto checked = check_reply(reply->get(), member, "a{sv}"); !checked) {
        co_yield ex::with_error(std::move(checked).error());
    }
    auto values = read_dictionary(reply->get(), interface, property_texts<T>);
    if (!values) {
        co_yield ex::with_error(std::move(values).error());
    }
    co_return snapshot_of(reply->get(), std::move(*values));
}

// The value of the property `Getter` in `properties`, if they have it.
template <std::meta::info Getter>
auto value_of(const Properties& properties) -> std::optional<PropertyType<Getter>> {
    static_assert(check_member<Getter>(^^Property), "value_of takes a dbus::property");
    const auto found = properties.find(client_property_text<Getter>.member.view());
    if (found == properties.end()) {
        return std::nullopt;
    }
    if (const auto* value = std::get_if<PropertyType<Getter>>(&found->second)) {
        return *value;
    }
    return std::nullopt;
}

// The value of the property `Getter` in `properties`. Fails with
// MissingProperty if they don't have it.
template <std::meta::info Getter>
auto require(const Properties& properties) -> err::Result<PropertyType<Getter>> {
    static_assert(check_member<Getter>(^^Property), "require takes a dbus::property");
    if (auto value = value_of<Getter>(properties)) {
        return *value;
    }
    return err::fail(
        MissingProperty{
            .interface = interface_name<InterfaceOf<Getter>>.name.text,
            .property = client_property_text<Getter>.member.text,
        }
    );
}

} // namespace mired::dbus
