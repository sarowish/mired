// GoogleTest's header has to come before `import std;` in the same file.
#include <gtest/gtest.h>
#include <stdlib.h>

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

// A client connected to a fake bus daemon.
struct World {
    event::Loop loop = make_loop();
    test::BusDaemon daemon;
    dbus::Bus bus = connect(daemon);

    auto run(event::Task<> body) -> err::Result<std::optional<std::monostate>> {
        return test::run_with(loop, std::move(body), daemon.run(), bus.run());
    }
};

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

} // namespace
