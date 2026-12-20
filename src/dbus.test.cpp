// GoogleTest's header has to come before `import std;` in the same file.
#include <gtest/gtest.h>
#include <stdlib.h>

#include <fcntl.h>
#include <unistd.h>

#include "dbus/sd-bus.h"

import std;
import mired.dbus;
import mired.err;
import mired.event;
import mired.test.bus;
import mired.test.run;

namespace {

namespace dbus = mired::dbus;
namespace err = mired::err;
namespace event = mired::event;
namespace ex = mired::ex;
namespace test = mired::test;

auto make_loop() -> event::Loop {
    auto loop = event::Loop::create();
    EXPECT_TRUE(loop.has_value());
    return std::move(*loop);
}

auto connect(test::BusDaemon& daemon) -> dbus::Bus {
    auto bus = dbus::Bus::connect_to_fd(daemon.take_client_fd());
    EXPECT_TRUE(bus.has_value());
    return std::move(*bus);
}

// A call to the fake daemon's own object (see tests/bus.cppm).
auto peer_call(dbus::Bus& bus, const char* member) -> dbus::Message {
    auto message = dbus::method_call(bus.get(), nullptr, "/test", "test.Peer", member);
    EXPECT_TRUE(message.has_value());
    return std::move(*message);
}

auto ping(dbus::Bus& bus) -> event::Task<> {
    auto reply = co_await event::into_result(dbus::call(peer_call(bus, "Ping")));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
}

// Runs `body` once the client has said Hello: as with a real bus, the
// daemon can't send it anything before that.
auto once_connected(dbus::Bus& bus, event::Task<> body) -> event::Task<> {
    co_await ping(bus);
    auto outcome = co_await event::into_result(std::move(body));
    if (!outcome) {
        co_yield ex::with_error(std::move(outcome).error());
    }
}

// A client connected to a fake bus daemon.
struct World {
    event::Loop loop = make_loop();
    test::BusDaemon daemon;
    dbus::Bus bus = connect(daemon);

    auto run(event::Task<> body) -> err::Result<std::optional<std::monostate>> {
        return test::run_with(loop, once_connected(bus, std::move(body)), daemon.run(), bus.run());
    }
};

TEST(Bus, RequestNameOwnsAFreeNameWithoutQueueing) {
    World world;
    const auto outcome = world.run(world.bus.request_name("io.example.Free"));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // Queued, a request for a taken name would make the client the owner
    // whenever the other let go; 4 is DBUS_NAME_FLAG_DO_NOT_QUEUE.
    EXPECT_EQ(
        world.daemon.name_requests(),
        (std::vector<test::NameRequest>{{.name = "io.example.Free", .flags = 4}})
    );
}

TEST(Bus, RequestNameFailsIfAnotherClientHasTheName) {
    World world;
    world.daemon.give_away("io.example.Taken");
    const auto outcome = world.run(world.bus.request_name("io.example.Taken"));
    ASSERT_FALSE(outcome.has_value());
    const auto* taken = outcome.error().as<dbus::NameTaken>();
    ASSERT_NE(taken, nullptr) << std::format("{}", outcome.error());
    EXPECT_EQ(taken->name, "io.example.Taken");
}

TEST(Bus, RequestNameFailsWithTheErrorTheBusReplies) {
    World world;
    world.daemon.deny("io.example.Denied");
    const auto outcome = world.run(world.bus.request_name("io.example.Denied"));
    ASSERT_FALSE(outcome.has_value());
    const auto* failed = outcome.error().as<dbus::CallFailed>();
    ASSERT_NE(failed, nullptr) << std::format("{}", outcome.error());
    EXPECT_EQ(failed->method, "org.freedesktop.DBus.RequestName");
    EXPECT_EQ(failed->error, "org.freedesktop.DBus.Error.AccessDenied");
}

auto hang_up(dbus::Bus& bus, test::BusDaemon& daemon) -> event::Task<> {
    co_await ping(bus);
    daemon.disconnect();
}

TEST(Bus, RunFailsOnceTheBusHangsUp) {
    auto loop = make_loop();
    test::BusDaemon daemon;
    auto bus = connect(daemon);
    const auto outcome = loop.run(ex::when_all(daemon.run(), bus.run(), hang_up(bus, daemon)));
    ASSERT_FALSE(outcome.has_value());
    // sd_bus_process(3): "-ECONNRESET: The bus connection has been
    // terminated just now."
    EXPECT_EQ(
        std::format("{}", outcome.error()),
        "lost the connection to the D-Bus bus: Connection reset by peer (ECONNRESET)"
    );
}

// Bigger than the socket's buffers, so sd-bus writes part of it and leaves
// the rest until the socket is writable; sent while run() waits only to read.
auto send_big(dbus::Bus& bus) -> event::Task<> {
    co_await ping(bus);
    auto message = peer_call(bus, "Ping");
    const std::string big(8 * 1024 * 1024, 'x');
    EXPECT_GE(sd_bus_message_append(message.get(), "s", big.c_str()), 0);
    auto reply = co_await event::into_result(dbus::call(std::move(message)));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
}

TEST(Bus, SendsWhatDoesntFitInTheSocketOnceItCan) {
    World world;
    // Calls without a timeout, so that a call's deadline doesn't wake run()
    // too: only the socket's need to be writable is left to.
    ASSERT_GE(sd_bus_set_method_call_timeout(world.bus.get(), UINT64_MAX), 0);
    const auto outcome = world.run(send_big(world.bus));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
}

TEST(Bus, ACallWithNoReplyFailsAtTheTimeout) {
    World world;
    ASSERT_GE(sd_bus_set_method_call_timeout(world.bus.get(), 20'000), 0);
    const auto outcome = world.run([](dbus::Bus& bus) -> event::Task<> {
        auto reply = co_await event::into_result(dbus::call(peer_call(bus, "Ignore")));
        if (!reply) {
            co_yield ex::with_error(std::move(reply).error());
        }
    }(world.bus));
    ASSERT_FALSE(outcome.has_value());
    const auto* failed = outcome.error().as<dbus::CallFailed>();
    ASSERT_NE(failed, nullptr) << std::format("{}", outcome.error());
    // sd-bus's error for a method call that timed out.
    EXPECT_EQ(failed->error, "org.freedesktop.DBus.Error.NoReply");
}

// Stops `stop` once the daemon has had every call made before.
auto stop_after_ping(dbus::Bus& bus, ex::inplace_stop_source& stop) -> event::Task<> {
    co_await ping(bus);
    stop.request_stop();
}

// Stops a call the daemon never answers; `stopped` records whether it ended
// stopped.
auto stop_a_call(dbus::Bus& bus, std::optional<bool>& stopped) -> event::Task<> {
    ex::inplace_stop_source stop;
    auto ignored = ex::write_env(
                       dbus::call(peer_call(bus, "Ignore")),
                       ex::prop(ex::get_stop_token, stop.get_token())
                   )
                   | ex::stopped_as_optional;
    auto reply =
        co_await event::into_result(ex::when_all(std::move(ignored), stop_after_ping(bus, stop)));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
    stopped = !reply->has_value();
}

TEST(Bus, StoppingACallEndsIt) {
    World world;
    // Calls without a timeout: one ending at its deadline isn't stopped.
    ASSERT_GE(sd_bus_set_method_call_timeout(world.bus.get(), UINT64_MAX), 0);
    std::optional<bool> stopped;
    const auto outcome = world.run(stop_a_call(world.bus, stopped));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(stopped, true);
}

TEST(Bus, UserFailsToConnectWithoutABus) {
    const char* before = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    const std::optional<std::string> saved =
        before != nullptr ? std::optional<std::string>(before) : std::nullopt;
    setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/mired-test-bus", 1);
    const auto bus = dbus::Bus::user();
    if (saved) {
        setenv("DBUS_SESSION_BUS_ADDRESS", saved->c_str(), 1);
    } else {
        unsetenv("DBUS_SESSION_BUS_ADDRESS");
    }
    ASSERT_FALSE(bus.has_value());
    EXPECT_EQ(
        std::format("{}", bus.error()),
        "can't connect to the session bus: No such file or directory (ENOENT)"
    );
}

// Objects.

struct [[=err::display("{kelvin} K is outside 1000 to 25000 K")]]
OutOfRange {
    std::int64_t kelvin;
};

// Stands in for mired's interface.
class [[=dbus::interface("io.example.Lamp")]]
Lamp {
public:
    std::uint32_t kelvin = 6500;
    bool off = true;
    std::string label = "desk";
    double gain = 1.5;

    [[=dbus::property]]
    auto temperature() const -> std::uint32_t {
        return kelvin;
    }

    auto set_temperature(std::uint32_t value) -> err::Result<void> {
        if (value < 1000 || value > 25'000) {
            return err::fail(OutOfRange{.kelvin = value});
        }
        kelvin = value;
        off = false;
        return {};
    }

    [[=dbus::property]]
    auto identity() const -> bool {
        return off;
    }

    auto set_identity(bool value) -> err::Result<void> {
        off = value;
        return {};
    }

    [[=dbus::property]]
    auto name() const -> std::string {
        return label;
    }

    [[=dbus::property]]
    auto level() const -> double {
        return gain;
    }

    auto set_level(double value) -> err::Result<void> {
        gain = value;
        return {};
    }

    [[=dbus::method,
      =dbus::returns("level")]]
    auto scale_level(double factor) -> double {
        gain *= factor;
        return gain;
    }

    [[=dbus::method,
      =dbus::returns("temperature")]]
    auto adjust_temperature(std::int32_t delta) -> err::Result<std::uint32_t> {
        const auto target = static_cast<std::int64_t>(kelvin) + delta;
        if (target < 1000 || target > 25'000) {
            return err::fail(OutOfRange{.kelvin = target});
        }
        kelvin = static_cast<std::uint32_t>(target);
        off = false;
        return kelvin;
    }

    [[=dbus::method]]
    auto reset() -> void {
        kelvin = 6500;
        off = true;
    }
};

static_assert(dbus::check_interface<Lamp>().empty(), dbus::check_interface<Lamp>());

class NoInterface {
public:
    [[=dbus::property]]
    auto level() const -> std::uint32_t;
};

static_assert(
    dbus::check_interface<NoInterface>() == "NoInterface needs exactly one dbus::interface"
);

class [[=dbus::interface("io.example.Bad")]]
WrongSetter {
public:
    [[=dbus::property]]
    auto level() const -> std::uint32_t;
    auto set_level(std::int32_t level) -> err::Result<void>;
};

static_assert(
    dbus::check_interface<WrongSetter>()
    == "set_level must take the property's type and return err::Result<void>"
);

class [[=dbus::interface("io.example.Bad")]]
UnsupportedType {
public:
    [[=dbus::property]]
    auto ratio() const -> float;
};

static_assert(
    dbus::check_interface<UnsupportedType>()
    == "ratio: a property must be bool, std::int32_t, std::uint32_t, double or std::string"
);

class [[=dbus::interface("io.example.Bad")]]
MutatingGetter {
public:
    [[=dbus::property]]
    auto level() -> std::uint32_t;
};

static_assert(
    dbus::check_interface<MutatingGetter>()
    == "level: a dbus::property must be a const member function taking nothing"
);

class [[=dbus::interface("io.example.Bad")]]
UnnamedParameter {
public:
    [[=dbus::method]]
    auto adjust(std::int32_t) -> void;
};

static_assert(
    dbus::check_interface<UnnamedParameter>()
    == "adjust: name every parameter; D-Bus shows the names"
);

class [[=dbus::interface("io.example.Bad")]]
UnnamedResult {
public:
    [[=dbus::method]]
    auto level() -> std::uint32_t;
};

static_assert(
    dbus::check_interface<UnnamedResult>()
    == "level returns a value, so it needs exactly one dbus::returns"
);

class [[=dbus::interface("io.example.Bad")]]
NamedNothing {
public:
    [[=dbus::method,
      =dbus::returns("nothing")]]
    auto reset() -> void;
};

static_assert(
    dbus::check_interface<NamedNothing>() == "reset returns nothing, so it takes no dbus::returns"
);

class [[=dbus::interface("io.example.Bad")]]
BadResultName {
public:
    [[=dbus::method,
      =dbus::returns("new-level")]]
    auto raise() -> std::uint32_t;
};

static_assert(
    dbus::check_interface<BadResultName>()
    == "raise: dbus::returns takes letters, digits and underscores, not starting with a digit"
);

auto add(dbus::Bus& bus, Lamp& lamp, std::string path) -> std::optional<dbus::Object<Lamp>> {
    auto object = dbus::Object<Lamp>::add(bus, std::move(path), lamp);
    EXPECT_TRUE(object.has_value()) << std::format("{}", object.error());
    if (!object) {
        return std::nullopt;
    }
    return std::move(*object);
}

// A Lamp on the client's bus at /lamp, which the daemon's end calls.
struct LampWorld : World {
    Lamp lamp;
    std::optional<dbus::Object<Lamp>> object = add(bus, lamp, "/lamp");
};

auto lamp_call(
    test::BusDaemon& daemon,
    const char* interface,
    const char* member
) -> dbus::Message {
    auto message = dbus::method_call(
        daemon.bus().get(),
        test::BusDaemon::client_name,
        "/lamp",
        interface,
        member
    );
    EXPECT_TRUE(message.has_value());
    return std::move(*message);
}

auto get_call(test::BusDaemon& daemon, const char* property) -> dbus::Message {
    auto message = lamp_call(daemon, "org.freedesktop.DBus.Properties", "Get");
    EXPECT_GE(sd_bus_message_append(message.get(), "ss", "io.example.Lamp", property), 0);
    return message;
}

auto set_call(
    test::BusDaemon& daemon,
    const char* property,
    const test::Value& value
) -> dbus::Message {
    auto message = lamp_call(daemon, "org.freedesktop.DBus.Properties", "Set");
    EXPECT_GE(sd_bus_message_append(message.get(), "ss", "io.example.Lamp", property), 0);
    EXPECT_GE(test::append_variant(message.get(), value), 0);
    return message;
}

auto adjust_call(test::BusDaemon& daemon, std::int32_t delta) -> dbus::Message {
    auto message = lamp_call(daemon, "io.example.Lamp", "AdjustTemperature");
    EXPECT_GE(sd_bus_message_append(message.get(), "i", delta), 0);
    return message;
}

// Completes once the loop has been about to wait, and so has run its
// BeforeWait hooks.
auto after_the_loop_waits() -> event::Task<> {
    std::array<int, 2> fds{};
    EXPECT_EQ(pipe2(fds.data(), O_CLOEXEC), 0);
    // Never readable: the deadline, already past, ends the wait.
    auto waited = co_await event::into_result(
        event::wait(fds[0], event::readable, std::chrono::steady_clock::now())
    );
    close(fds[0]);
    close(fds[1]);
    if (!waited) {
        co_yield ex::with_error(std::move(waited).error());
    }
}

auto get_each(test::BusDaemon& daemon, std::vector<test::Value>& values) -> event::Task<> {
    for (const char* property : {"Temperature", "Identity", "Name", "Level"}) {
        auto reply = co_await event::into_result(dbus::call(get_call(daemon, property)));
        if (!reply) {
            co_yield ex::with_error(std::move(reply).error());
        }
        auto value = test::read_variant(reply->get());
        EXPECT_TRUE(value.has_value());
        if (value) {
            values.push_back(std::move(*value));
        }
    }
}

TEST(Object, GetReadsEachPropertyFromItsGetter) {
    LampWorld world;
    world.lamp.kelvin = 4500;
    world.lamp.off = false;
    std::vector<test::Value> values;
    const auto outcome = world.run(get_each(world.daemon, values));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(
        values,
        (std::vector<test::Value>{std::uint32_t{4500}, false, std::string("desk"), 1.5})
    );
}

auto set_temperature(
    test::BusDaemon& daemon,
    dbus::Bus& bus,
    std::uint64_t& reply_cookie
) -> event::Task<> {
    auto reply = co_await event::into_result(
        dbus::call(set_call(daemon, "Temperature", std::uint32_t{4000}))
    );
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
    sd_bus_message_get_cookie(reply->get(), &reply_cookie);
    // Whatever the lamp sent before has reached the daemon once this is
    // back.
    co_await ping(bus);
}

TEST(Object, SetWritesThroughTheSetterThenAnnouncesEveryChangeAtOnce) {
    LampWorld world;
    std::uint64_t reply_cookie = 0;
    const auto outcome = world.run(set_temperature(world.daemon, world.bus, reply_cookie));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(world.lamp.kelvin, 4000u);
    // Setting a temperature turns identity off: both in one signal.
    const auto& changes = world.daemon.properties_changed();
    ASSERT_EQ(changes.size(), 1u);
    EXPECT_EQ(changes[0].path, "/lamp");
    EXPECT_EQ(changes[0].interface, "io.example.Lamp");
    EXPECT_EQ(
        changes[0].changed,
        (std::map<std::string, test::Value>{
            {"Identity", false},
            {"Temperature", std::uint32_t{4000}},
        })
    );
    // The reply comes first.
    EXPECT_LT(reply_cookie, changes[0].cookie);
}

auto reject_then_repeat(
    test::BusDaemon& daemon,
    dbus::Bus& bus,
    std::optional<err::Error>& rejection
) -> event::Task<> {
    auto rejected = co_await event::into_result(
        dbus::call(set_call(daemon, "Temperature", std::uint32_t{500}))
    );
    if (rejected) {
        ADD_FAILURE() << "a temperature of 500 K was accepted";
    } else {
        rejection = std::move(rejected).error();
    }
    // Identity is already true.
    auto repeated = co_await event::into_result(dbus::call(set_call(daemon, "Identity", true)));
    if (!repeated) {
        co_yield ex::with_error(std::move(repeated).error());
    }
    co_await ping(bus);
}

TEST(Object, AFailedSetterAnswersWithItsErrorAndNothingIsAnnounced) {
    LampWorld world;
    std::optional<err::Error> rejection;
    const auto outcome = world.run(reject_then_repeat(world.daemon, world.bus, rejection));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    ASSERT_TRUE(rejection.has_value());
    const auto* failed = rejection->as<dbus::CallFailed>();
    ASSERT_NE(failed, nullptr) << std::format("{}", *rejection);
    EXPECT_EQ(failed->error, "io.example.Lamp.Error.OutOfRange");
    EXPECT_EQ(failed->message, "500 K is outside 1000 to 25000 K");
    EXPECT_EQ(world.lamp.kelvin, 6500u);
    EXPECT_TRUE(world.daemon.properties_changed().empty());
}

auto adjust_and_reset(
    test::BusDaemon& daemon,
    std::optional<std::uint32_t>& adjusted,
    std::optional<err::Error>& rejection
) -> event::Task<> {
    auto reply = co_await event::into_result(dbus::call(adjust_call(daemon, -1000)));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
    std::uint32_t kelvin = 0;
    EXPECT_GT(sd_bus_message_read(reply->get(), "u", &kelvin), 0);
    adjusted = kelvin;

    auto too_far = co_await event::into_result(dbus::call(adjust_call(daemon, -6000)));
    if (too_far) {
        ADD_FAILURE() << "adjusting to -500 K was accepted";
    } else {
        rejection = std::move(too_far).error();
    }

    auto reset =
        co_await event::into_result(dbus::call(lamp_call(daemon, "io.example.Lamp", "Reset")));
    if (!reset) {
        co_yield ex::with_error(std::move(reset).error());
    }
}

TEST(Object, MethodsTakeTheirArgumentsAndAnswerWithWhatTheyReturn) {
    LampWorld world;
    std::optional<std::uint32_t> adjusted;
    std::optional<err::Error> rejection;
    const auto outcome = world.run(adjust_and_reset(world.daemon, adjusted, rejection));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(adjusted, 5500u);
    ASSERT_TRUE(rejection.has_value());
    const auto* failed = rejection->as<dbus::CallFailed>();
    ASSERT_NE(failed, nullptr) << std::format("{}", *rejection);
    EXPECT_EQ(failed->error, "io.example.Lamp.Error.OutOfRange");
    // Reset, a method returning nothing, ran and was answered.
    EXPECT_EQ(world.lamp.kelvin, 6500u);
    EXPECT_TRUE(world.lamp.off);
}

auto flip_and_back(test::BusDaemon& daemon, dbus::Bus& bus) -> event::Task<> {
    const auto answered = [](dbus::Message) noexcept {
    };
    // Sent together, so the lamp handles all three before the loop waits
    // again.
    auto replies = co_await event::into_result(
        ex::when_all(
            dbus::call(set_call(daemon, "Identity", false)) | ex::then(answered),
            dbus::call(get_call(daemon, "Identity")) | ex::then(answered),
            dbus::call(set_call(daemon, "Identity", true)) | ex::then(answered)
        )
    );
    if (!replies) {
        co_yield ex::with_error(std::move(replies).error());
    }
    co_await ping(bus);
}

TEST(Object, AChangeIsAnnouncedEvenIfTheNextCallUndoesIt) {
    LampWorld world;
    const auto outcome = world.run(flip_and_back(world.daemon, world.bus));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // The Get saw false, so a client caching Identity has to hear both.
    const auto& changes = world.daemon.properties_changed();
    ASSERT_EQ(changes.size(), 2u);
    EXPECT_EQ(changes[0].changed, (std::map<std::string, test::Value>{{"Identity", false}}));
    EXPECT_EQ(changes[1].changed, (std::map<std::string, test::Value>{{"Identity", true}}));
}

auto change_directly(Lamp& lamp, dbus::Bus& bus) -> event::Task<> {
    lamp.kelvin = 3000;
    co_await after_the_loop_waits();
    co_await ping(bus);
}

TEST(Object, ChangesMadeOutsideCallsAreAnnouncedToo) {
    LampWorld world;
    const auto outcome = world.run(change_directly(world.lamp, world.bus));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    const auto& changes = world.daemon.properties_changed();
    ASSERT_EQ(changes.size(), 1u);
    EXPECT_EQ(
        changes[0].changed,
        (std::map<std::string, test::Value>{{"Temperature", std::uint32_t{3000}}})
    );
}

auto settle(dbus::Bus& bus) -> event::Task<> {
    co_await after_the_loop_waits();
    co_await ping(bus);
}

TEST(Object, AddingAnObjectAnnouncesNothing) {
    LampWorld world;
    const auto outcome = world.run(settle(world.bus));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_TRUE(world.daemon.properties_changed().empty());
}

auto change_both_remove_one(
    Lamp& first,
    Lamp& second,
    std::optional<dbus::Object<Lamp>>& removed,
    dbus::Bus& bus
) -> event::Task<> {
    first.kelvin = 3000;
    second.kelvin = 4000;
    removed.reset();
    co_await settle(bus);
}

TEST(Object, AnObjectIsAnnouncedOnlyWhileItIsOnTheBus) {
    World world;
    Lamp first;
    Lamp second;
    auto first_object = add(world.bus, first, "/first");
    auto second_object = add(world.bus, second, "/second");
    const auto outcome = world.run(change_both_remove_one(first, second, first_object, world.bus));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    const auto& changes = world.daemon.properties_changed();
    ASSERT_EQ(changes.size(), 1u);
    EXPECT_EQ(changes[0].path, "/second");
}

// Announced when the loop is about to wait, and bigger than the socket's
// buffers, so the rest waits until the socket is writable. Nothing else
// happens on the bus meanwhile to wake the client.
auto rename_long(Lamp& lamp, test::BusDaemon& daemon, std::size_t length) -> event::Task<> {
    lamp.label = std::string(length, 'x');
    co_await daemon.changes_arrived(1);
}

TEST(Object, AnAnnouncementBiggerThanTheSocketGetsThrough) {
    LampWorld world;
    constexpr std::size_t length = 8 * 1024 * 1024;
    const auto outcome = world.run(rename_long(world.lamp, world.daemon, length));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    const auto& changes = world.daemon.properties_changed();
    ASSERT_EQ(changes.size(), 1u);
    const auto name = changes[0].changed.find("Name");
    ASSERT_NE(name, changes[0].changed.end());
    EXPECT_EQ(std::get<std::string>(name->second).size(), length);
}

#if defined(SD_BUS_METHOD_WITH_NAMES)
auto introspect(test::BusDaemon& daemon, std::string& xml) -> event::Task<> {
    auto reply = co_await event::into_result(
        dbus::call(lamp_call(daemon, "org.freedesktop.DBus.Introspectable", "Introspect"))
    );
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
    const char* text = nullptr;
    EXPECT_GT(sd_bus_message_read(reply->get(), "s", &text), 0);
    xml = text != nullptr ? text : "";
}

// basu's vtables have no parameter names.
TEST(Object, IntrospectionNamesMethodArguments) {
    LampWorld world;
    std::string xml;
    const auto outcome = world.run(introspect(world.daemon, xml));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_TRUE(xml.contains(R"(<arg type="i" name="delta" direction="in"/>)")) << xml;
    EXPECT_TRUE(xml.contains(R"(<arg type="u" name="temperature" direction="out"/>)")) << xml;
}
#endif

// Clients.

// The LampWorld's lamp, as the daemon's end calls it.
auto lamp_target() -> dbus::Target {
    return {.destination = test::BusDaemon::client_name, .path = "/lamp"};
}

auto call_each(
    test::BusDaemon& daemon,
    std::uint32_t& adjusted,
    double& scaled,
    std::optional<err::Error>& refusal
) -> event::Task<> {
    adjusted = co_await dbus::call<^^Lamp::adjust_temperature>(daemon.bus(), lamp_target(), -500);
    scaled = co_await dbus::call<^^Lamp::scale_level>(daemon.bus(), lamp_target(), 0.5);
    auto refused = co_await event::into_result(
        dbus::call<^^Lamp::adjust_temperature>(daemon.bus(), lamp_target(), 100'000)
    );
    if (!refused) {
        refusal = std::move(refused).error();
    }
    co_await dbus::call<^^Lamp::reset>(daemon.bus(), lamp_target());
}

TEST(Client, CallsMethodsAsTheirDeclarationsSay) {
    LampWorld world;
    std::uint32_t adjusted = 0;
    double scaled = 0;
    std::optional<err::Error> refusal;
    const auto outcome = world.run(call_each(world.daemon, adjusted, scaled, refusal));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(adjusted, 6000u);
    EXPECT_EQ(scaled, 0.75);
    ASSERT_TRUE(refusal.has_value());
    const auto* failed = refusal->as<dbus::CallFailed>();
    ASSERT_NE(failed, nullptr) << std::format("{}", *refusal);
    EXPECT_EQ(failed->error, "io.example.Lamp.Error.OutOfRange");
    // Reset, which returns nothing, ran.
    EXPECT_EQ(world.lamp.kelvin, 6500u);
    EXPECT_TRUE(world.lamp.off);
}

struct Read {
    std::uint32_t temperature = 0;
    bool identity = false;
    std::string name;
    double level = 0;
};

auto get_and_set(
    test::BusDaemon& daemon,
    Read& before,
    std::optional<err::Error>& refusal
) -> event::Task<> {
    before.temperature = co_await dbus::get<^^Lamp::temperature>(daemon.bus(), lamp_target());
    before.identity = co_await dbus::get<^^Lamp::identity>(daemon.bus(), lamp_target());
    before.name = co_await dbus::get<^^Lamp::name>(daemon.bus(), lamp_target());
    before.level = co_await dbus::get<^^Lamp::level>(daemon.bus(), lamp_target());
    co_await dbus::set<^^Lamp::level>(daemon.bus(), lamp_target(), 0.25);
    co_await dbus::set<^^Lamp::temperature>(daemon.bus(), lamp_target(), 4000);
    auto refused = co_await event::into_result(
        dbus::set<^^Lamp::temperature>(daemon.bus(), lamp_target(), 500)
    );
    if (!refused) {
        refusal = std::move(refused).error();
    }
}

TEST(Client, GetsAndSetsPropertiesAsTheirDeclarationsSay) {
    LampWorld world;
    world.lamp.kelvin = 4500;
    world.lamp.off = false;
    Read before;
    std::optional<err::Error> refusal;
    const auto outcome = world.run(get_and_set(world.daemon, before, refusal));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(before.temperature, 4500u);
    EXPECT_FALSE(before.identity);
    EXPECT_EQ(before.name, "desk");
    EXPECT_EQ(before.level, 1.5);
    EXPECT_EQ(world.lamp.kelvin, 4000u);
    EXPECT_EQ(world.lamp.gain, 0.25);
    ASSERT_TRUE(refusal.has_value());
    const auto* failed = refusal->as<dbus::CallFailed>();
    ASSERT_NE(failed, nullptr) << std::format("{}", *refusal);
    EXPECT_EQ(failed->error, "io.example.Lamp.Error.OutOfRange");
}

// io.example.Lamp as a client built from another declaration would see it:
// the same names, other types.
class [[=dbus::interface("io.example.Lamp")]]
OtherLamp {
public:
    virtual ~OtherLamp() = default;

    [[=dbus::property]]
    virtual auto temperature() const -> std::string = 0;

    [[=dbus::method,
      =dbus::returns("temperature")]]
    virtual auto adjust_temperature(std::int32_t delta) -> err::Result<std::string> = 0;
};

auto call_as_another(test::BusDaemon& daemon, std::vector<err::Error>& failures) -> event::Task<> {
    auto adjusted = co_await event::into_result(
        dbus::call<^^OtherLamp::adjust_temperature>(daemon.bus(), lamp_target(), -500)
    );
    if (!adjusted) {
        failures.push_back(std::move(adjusted).error());
    }
    auto got = co_await event::into_result(
        dbus::get<^^OtherLamp::temperature>(daemon.bus(), lamp_target())
    );
    if (!got) {
        failures.push_back(std::move(got).error());
    }
    auto all = co_await event::into_result(dbus::get_all<OtherLamp>(daemon.bus(), lamp_target()));
    if (!all) {
        failures.push_back(std::move(all).error());
    }
}

TEST(Client, AReplyOfAnotherTypeFailsInsteadOfBeingMisread) {
    LampWorld world;
    std::vector<err::Error> failures;
    const auto outcome = world.run(call_as_another(world.daemon, failures));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    ASSERT_EQ(failures.size(), 3u);
    EXPECT_EQ(
        std::format("{}", failures[0]),
        R"(io.example.Lamp.AdjustTemperature answered with "u", not "s")"
    );
    EXPECT_EQ(
        std::format("{}", failures[1]),
        R"x(io.example.Lamp.Temperature answered with "v(u)", not "v(s)")x"
    );
    // In GetAll's reply, as when get gets it.
    EXPECT_EQ(
        std::format("{}", failures[2]),
        R"x(io.example.Lamp.Temperature answered with "v(u)", not "v(s)")x"
    );
}

// io.example.Lamp as a client built from a newer declaration would see it:
// with a property this lamp doesn't have yet.
class [[=dbus::interface("io.example.Lamp")]]
NewerLamp {
public:
    virtual ~NewerLamp() = default;

    [[=dbus::property]]
    virtual auto temperature() const -> std::uint32_t = 0;

    [[=dbus::property]]
    virtual auto level() const -> double = 0;

    [[=dbus::property]]
    virtual auto brightness() const -> std::uint32_t = 0;
};

auto get_all_as_newer(
    test::BusDaemon& daemon,
    std::optional<dbus::Snapshot>& all
) -> event::Task<> {
    all = co_await dbus::get_all<NewerLamp>(daemon.bus(), lamp_target());
}

TEST(Client, GetAllReadsWhatTheObjectHasAndRequireSaysWhatItLacks) {
    LampWorld world;
    world.lamp.kelvin = 4500;
    std::optional<dbus::Snapshot> all;
    const auto outcome = world.run(get_all_as_newer(world.daemon, all));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    ASSERT_TRUE(all.has_value());
    const auto temperature = dbus::require<^^NewerLamp::temperature>(all->values);
    ASSERT_TRUE(temperature.has_value()) << std::format("{}", temperature.error());
    EXPECT_EQ(*temperature, 4500u);
    const auto level = dbus::require<^^NewerLamp::level>(all->values);
    ASSERT_TRUE(level.has_value()) << std::format("{}", level.error());
    EXPECT_EQ(*level, 1.5);
    const auto brightness = dbus::require<^^NewerLamp::brightness>(all->values);
    ASSERT_FALSE(brightness.has_value());
    EXPECT_TRUE(brightness.error().is<dbus::MissingProperty>())
        << std::format("{}", brightness.error());
    EXPECT_EQ(std::format("{}", brightness.error()), "io.example.Lamp has no property Brightness");
}

// Answers whether the call it's answering may start a service.
class [[=dbus::interface("io.example.Probe")]]
Probe {
public:
    sd_bus* bus = nullptr;

    [[=dbus::method,
      =dbus::returns("start")]]
    auto auto_start() -> bool {
        return sd_bus_message_get_auto_start(sd_bus_get_current_message(bus)) > 0;
    }
};

auto ask_both_ways(test::BusDaemon& daemon, std::vector<bool>& answers) -> event::Task<> {
    dbus::Target target{.destination = test::BusDaemon::client_name, .path = "/probe"};
    answers.push_back(co_await dbus::call<^^Probe::auto_start>(daemon.bus(), target));
    target.start = false;
    answers.push_back(co_await dbus::call<^^Probe::auto_start>(daemon.bus(), target));
}

TEST(Client, CallsMayStartTheServiceUnlessTheTargetSaysNot) {
    World world;
    Probe probe{.bus = world.bus.get()};
    auto object = dbus::Object<Probe>::add(world.bus, "/probe", probe);
    ASSERT_TRUE(object.has_value()) << std::format("{}", object.error());
    std::vector<bool> answers;
    const auto outcome = world.run(ask_both_ways(world.daemon, answers));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(answers, (std::vector{true, false}));
}

} // namespace
