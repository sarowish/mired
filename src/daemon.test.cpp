// GoogleTest's header has to come before `import std;` in the same file.
#include <errno.h>
#include <gtest/gtest.h>

#include "dbus/sd-bus.h"

import std;
import mired.backend;
import mired.color;
import mired.daemon;
import mired.dbus;
import mired.err;
import mired.event;
import mired.log;
import mired.test.bus;
import mired.test.compositor;
import mired.test.run;
import mired.wayland;

namespace {

namespace backend = mired::backend;
namespace color = mired::color;
namespace daemon = mired::daemon;
namespace dbus = mired::dbus;
namespace err = mired::err;
namespace event = mired::event;
namespace ex = mired::ex;
namespace log = mired::log;
namespace test = mired::test;
namespace wayland = mired::wayland;

auto make_loop() -> event::Loop {
    auto loop = event::Loop::create();
    EXPECT_TRUE(loop.has_value());
    return std::move(*loop);
}

// A compositor with two outputs, each with four-entry ramps, a connection
// to it, and a session bus that mired can reach twice: each connection goes
// to the next of two fake bus daemons.
struct World {
    const log::Capture capture;
    event::Loop loop = make_loop();
    test::Compositor compositor;
    wayland::Connection connection;
    std::array<test::BusDaemon, 2> buses;
    // How many attempts to reach the bus fail before one succeeds.
    int unreachable = 0;
    std::size_t connected = 0;
    // What mired's call to say it's ready does.
    std::function<err::Result<void>()> on_ready = [] {
        return err::Result<void>{};
    };

    explicit World(bool gamma_manager = true) : connection(connect(compositor, gamma_manager)) {}

    auto connect_bus() -> err::Result<dbus::Bus> {
        if (unreachable > 0 || connected == buses.size()) {
            --unreachable;
            return err::fail(dbus::ConnectFailed{.bus = "the session bus", .code = {ENOENT}});
        }
        return dbus::Bus::connect_to_fd(buses[connected++].take_client_fd());
    }

    auto warnings() const -> std::size_t {
        return static_cast<std::size_t>(
            std::ranges::count(capture.records(), log::Level::warning, &log::Record::level)
        );
    }

    static auto connect(test::Compositor& compositor, bool gamma_manager) -> wayland::Connection {
        if (gamma_manager) {
            compositor.add_gamma_manager();
        }
        compositor.add_output({.name = "DP-1", .gamma_size = 4});
        compositor.add_output({.name = "HDMI-A-1", .gamma_size = 4});
        auto connection = wayland::Connection::connect_to_fd(compositor.take_client_fd());
        EXPECT_TRUE(connection.has_value());
        return std::move(*connection);
    }

    // Runs mired until `shutdown` completes, then lets it shut down.
    auto run(
        daemon::Settings settings,
        event::Task<> shutdown
    ) -> err::Result<std::optional<std::monostate>> {
        const auto connect = [this] {
            return connect_bus();
        };
        const auto ready = [this] {
            return on_ready();
        };
        // Milliseconds, so reconnecting doesn't slow the tests down.
        const daemon::Backoff backoff{
            .first = std::chrono::milliseconds(1),
            .factor = 1.6,
            .longest = std::chrono::milliseconds(10),
        };
        return test::run_with(
            loop,
            daemon::run(
                settings,
                {.wayland = connection, .connect_bus = connect, .ready = ready, .backoff = backoff},
                std::move(shutdown)
            ),
            compositor.run(),
            buses[0].run(),
            buses[1].run()
        );
    }
};

// Shuts down once the starting look has reached the compositor: two
// roundtrips, for the gamma controls' sizes and then the uploads they cause.
auto once_applied(
    wayland::Connection& connection,
    test::Compositor& compositor,
    int& controls
) -> event::Task<> {
    co_await connection.roundtrip();
    co_await connection.roundtrip();
    controls = compositor.gamma_controls();
}

TEST(Daemon, PutsTheStartingTemperatureOnEveryOutput) {
    World world;
    int controls = 0;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        once_applied(world.connection, world.compositor, controls)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(controls, 2);
    const auto& uploads = world.compositor.uploads();
    ASSERT_EQ(uploads.size(), 2u);
    for (const auto& upload : uploads) {
        // Warm white: blue is cut more than green, which is cut too.
        ASSERT_EQ(upload.blue.size(), 4u);
        EXPECT_LT(upload.green.back(), 65'535);
        EXPECT_LT(upload.blue.back(), upload.green.back());
    }
}

TEST(Daemon, WithoutATemperatureTheOutputsKeepTheirGamma) {
    World world;
    int readied = 0;
    world.on_ready = [&] {
        ++readied;
        return err::Result<void>{};
    };
    int controls = -1;
    const auto outcome = world.run({}, once_applied(world.connection, world.compositor, controls));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // Holding a control would keep other tools off the output.
    EXPECT_EQ(controls, 0);
    EXPECT_TRUE(world.compositor.uploads().empty());
    // Applying nothing doesn't keep it from being ready.
    EXPECT_EQ(readied, 1);
}

TEST(Daemon, IsReadyOnceTheCompositorHasTheStartingLook) {
    World world;
    std::vector<std::size_t> uploads_when_ready;
    world.on_ready = [&] {
        uploads_when_ready.push_back(world.compositor.uploads().size());
        return err::Result<void>{};
    };
    int controls = 0;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        once_applied(world.connection, world.compositor, controls)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // Once, with both outputs' ramps already there.
    EXPECT_EQ(uploads_when_ready, std::vector<std::size_t>{2});
}

TEST(Daemon, FailsWithStatus1WhenItCantSayItsReady) {
    World world;
    world.on_ready = [] -> err::Result<void> {
        return err::fail(err::SystemCallFailed{.call = "send", .code = {ECONNREFUSED}});
    };
    int controls = 0;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        once_applied(world.connection, world.compositor, controls)
    );
    ASSERT_FALSE(outcome.has_value());
    EXPECT_TRUE(outcome.error().is<err::SystemCallFailed>()) << std::format("{}", outcome.error());
    EXPECT_EQ(daemon::exit_status(outcome.error()), 1);
    // It never got on the bus.
    EXPECT_TRUE(world.buses[0].name_requests().empty());
}

TEST(Daemon, ShuttingDownGivesEveryOutputsGammaBack) {
    World world;
    int controls = 0;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        once_applied(world.connection, world.compositor, controls)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(controls, 2);
    // Given back before run() returned: the compositor has handled it.
    EXPECT_EQ(world.compositor.gamma_controls(), 0);
}

TEST(Daemon, FailsWithStatus3WithoutGammaControl) {
    World world(/*gamma_manager=*/false);
    int controls = 0;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        once_applied(world.connection, world.compositor, controls)
    );
    ASSERT_FALSE(outcome.has_value());
    EXPECT_TRUE(outcome.error().is<backend::GammaControlUnsupported>());
    EXPECT_EQ(daemon::exit_status(outcome.error()), 3);
}

// Hangs up on mired while it runs; it never gets to shut down.
auto hang_up(wayland::Connection& connection, test::Compositor& compositor) -> event::Task<> {
    co_await connection.roundtrip();
    compositor.disconnect();
    co_await connection.roundtrip();
}

TEST(Daemon, StopsWhenTheCompositorHangsUp) {
    World world;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        hang_up(world.connection, world.compositor)
    );
    EXPECT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
}

// Lets mired shut down once the starting look is applied, but hangs up
// first, so giving the gamma back finds the compositor gone: as when the
// compositor quits just before mired is told to stop.
auto shut_down_after_hanging_up(
    wayland::Connection& connection,
    test::Compositor& compositor
) -> event::Task<> {
    co_await connection.roundtrip();
    co_await connection.roundtrip();
    compositor.disconnect();
}

TEST(Daemon, StopsWhenTheCompositorIsGoneWhileShuttingDown) {
    World world;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        shut_down_after_hanging_up(world.connection, world.compositor)
    );
    EXPECT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
}

// Ends mired's connection with a protocol error.
auto reject_a_request(
    wayland::Connection& connection,
    test::Compositor& compositor
) -> event::Task<> {
    co_await connection.roundtrip();
    compositor.fail_last_output(7);
    co_await connection.roundtrip();
}

TEST(Daemon, FailsWithStatus1WhenTheCompositorRejectsARequest) {
    World world;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        reject_a_request(world.connection, world.compositor)
    );
    ASSERT_FALSE(outcome.has_value());
    EXPECT_TRUE(outcome.error().is<wayland::ProtocolError>()) << std::format("{}", outcome.error());
    EXPECT_EQ(daemon::exit_status(outcome.error()), 1);
}

// The D-Bus activation file is named after the bus name, as the bus
// expects, and starts mired for that name.
TEST(Daemon, TheActivationFileIsForItsBusName) {
    std::ifstream file(std::format("{}/{}.service.in", MIRED_DIST_DIR, daemon::bus_name));
    ASSERT_TRUE(file.is_open());
    std::optional<std::string> name;
    for (std::string line; std::getline(file, line);) {
        if (line.starts_with("Name=")) {
            name = line.substr(std::string_view("Name=").size());
        }
    }
    EXPECT_EQ(name, std::optional<std::string>(daemon::bus_name));
}

TEST(Backoff, GrowsLikeGrpcsUpToTheLongestWait) {
    // gRPC's connection backoff: min(1 s × 1.6ⁿ, 120 s), in whole
    // milliseconds.
    const std::vector<std::int64_t> expected{
        1000,
        1600,
        2560,
        4096,
        6553,
        10'485,
        16'777,
        26'843,
        42'949,
        68'719,
        109'951,
        120'000,
    };
    const daemon::Backoff backoff;
    for (std::size_t retry = 0; retry < expected.size(); ++retry) {
        EXPECT_EQ(backoff.wait(static_cast<int>(retry)).count(), expected[retry]) << retry;
    }
}

// Calls to mired's object, from a bus daemon it's connected to.

auto control_call(
    test::BusDaemon& bus,
    const char* interface,
    const char* member
) -> dbus::Message {
    auto message = dbus::method_call(
        bus.bus().get(),
        test::BusDaemon::client_name,
        daemon::object_path,
        interface,
        member
    );
    EXPECT_TRUE(message.has_value());
    return std::move(*message);
}

auto set(test::BusDaemon& bus, const char* property, test::Value value) -> event::Task<> {
    auto message = control_call(bus, "org.freedesktop.DBus.Properties", "Set");
    EXPECT_GE(sd_bus_message_append(message.get(), "ss", daemon::bus_name, property), 0);
    EXPECT_GE(test::append_variant(message.get(), value), 0);
    auto reply = co_await event::into_result(dbus::call(std::move(message)));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
}

auto get(test::BusDaemon& bus, const char* property) -> event::Task<test::Value> {
    auto message = control_call(bus, "org.freedesktop.DBus.Properties", "Get");
    EXPECT_GE(sd_bus_message_append(message.get(), "ss", daemon::bus_name, property), 0);
    auto reply = co_await event::into_result(dbus::call(std::move(message)));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
    auto value = test::read_variant(reply->get());
    EXPECT_TRUE(value.has_value());
    co_return value.value_or(test::Value{});
}

auto adjust(test::BusDaemon& bus, std::int32_t delta) -> event::Task<std::uint32_t> {
    auto message = control_call(bus, daemon::bus_name, "AdjustTemperature");
    EXPECT_GE(sd_bus_message_append(message.get(), "i", delta), 0);
    auto reply = co_await event::into_result(dbus::call(std::move(message)));
    if (!reply) {
        co_yield ex::with_error(std::move(reply).error());
    }
    std::uint32_t kelvin = 0;
    EXPECT_GT(sd_bus_message_read(reply->get(), "u", &kelvin), 0);
    co_return kelvin;
}

// Two roundtrips: for the gamma controls a change takes, then the uploads
// their sizes cause.
auto settle(wayland::Connection& connection) -> event::Task<> {
    co_await connection.roundtrip();
    co_await connection.roundtrip();
}

auto set_temperature(World& world) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    co_await set(world.buses[0], "Temperature", std::uint32_t{4000});
    co_await settle(world.connection);
    co_await world.buses[0].changes_arrived(1);
}

TEST(Daemon, ATemperatureSetOverDBusReachesEveryOutput) {
    World world;
    const auto outcome = world.run({}, set_temperature(world));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    const auto expected = color::ramp(color::white_point(color::Temperature(4000)), 4);
    const auto& uploads = world.compositor.uploads();
    ASSERT_EQ(uploads.size(), 2u);
    for (const auto& upload : uploads) {
        EXPECT_TRUE(std::ranges::equal(upload.red, expected.red()));
        EXPECT_TRUE(std::ranges::equal(upload.green, expected.green()));
        EXPECT_TRUE(std::ranges::equal(upload.blue, expected.blue()));
    }
    // Setting a temperature turns identity off: both in one signal.
    const auto& changes = world.buses[0].properties_changed();
    ASSERT_EQ(changes.size(), 1u);
    EXPECT_EQ(changes[0].path, daemon::object_path);
    EXPECT_EQ(changes[0].interface, daemon::bus_name);
    EXPECT_EQ(
        changes[0].changed,
        (std::map<std::string, test::Value>{
            {"Identity", false},
            {"Temperature", std::uint32_t{4000}},
        })
    );
}

auto adjust_past_both_ends(World& world, std::vector<std::uint32_t>& answers) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    answers.push_back(co_await adjust(world.buses[0], -5000));
    answers.push_back(co_await adjust(world.buses[0], 30'000));
    answers.push_back(std::get<std::uint32_t>(co_await get(world.buses[0], "Temperature")));
}

TEST(Daemon, AdjustTemperatureStopsAtTheSupportedRange) {
    World world;
    std::vector<std::uint32_t> answers;
    const auto outcome =
        world.run({.temperature = color::Temperature(3400)}, adjust_past_both_ends(world, answers));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(answers, (std::vector<std::uint32_t>{1000, 25'000, 25'000}));
}

auto turn_identity_on(World& world, int& controls, test::Value& temperature) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    co_await set(world.buses[0], "Identity", true);
    co_await settle(world.connection);
    controls = world.compositor.gamma_controls();
    temperature = co_await get(world.buses[0], "Temperature");
}

TEST(Daemon, IdentityGivesTheOutputsBackAndKeepsTheTemperature) {
    World world;
    int controls = -1;
    test::Value temperature;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        turn_identity_on(world, controls, temperature)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(controls, 0);
    EXPECT_EQ(temperature, test::Value(std::uint32_t{3400}));
}

auto set_out_of_range(
    World& world,
    std::optional<err::Error>& refusal,
    test::Value& temperature
) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    auto refused =
        co_await event::into_result(set(world.buses[0], "Temperature", std::uint32_t{500}));
    if (refused) {
        ADD_FAILURE() << "500 K was accepted";
    } else {
        refusal = std::move(refused).error();
    }
    temperature = co_await get(world.buses[0], "Temperature");
}

TEST(Daemon, AnOutOfRangeTemperatureIsRefused) {
    World world;
    std::optional<err::Error> refusal;
    test::Value temperature;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        set_out_of_range(world, refusal, temperature)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    ASSERT_TRUE(refusal.has_value());
    const auto* failed = refusal->as<dbus::CallFailed>();
    ASSERT_NE(failed, nullptr) << std::format("{}", *refusal);
    EXPECT_EQ(failed->error, "io.github.sarowish.Mired1.Error.TemperatureOutOfRange");
    EXPECT_EQ(temperature, test::Value(std::uint32_t{3400}));
}

auto lose_the_bus(World& world, test::Value& temperature) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    world.buses[0].disconnect();
    co_await world.buses[1].name_requested(1);
    temperature = co_await get(world.buses[1], "Temperature");
}

TEST(Daemon, ReconnectsAfterLosingTheBus) {
    World world;
    test::Value temperature;
    const auto outcome =
        world.run({.temperature = color::Temperature(3400)}, lose_the_bus(world, temperature));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // The object is back, and the name was asked for again.
    EXPECT_EQ(temperature, test::Value(std::uint32_t{3400}));
    EXPECT_EQ(world.buses[1].name_requests().size(), 1u);
    EXPECT_EQ(world.warnings(), 1u);
}

auto never(World& world) -> event::Task<> {
    // Nothing connects to the second bus.
    co_await world.buses[1].name_requested(1);
}

TEST(Daemon, FailsWithStatus1IfAnotherConnectionHasTheName) {
    World world;
    world.buses[0].give_away(daemon::bus_name);
    const auto outcome = world.run({.temperature = color::Temperature(3400)}, never(world));
    ASSERT_FALSE(outcome.has_value());
    EXPECT_TRUE(outcome.error().is<dbus::NameTaken>()) << std::format("{}", outcome.error());
    EXPECT_EQ(daemon::exit_status(outcome.error()), 1);
}

auto wait_for_the_bus(World& world, std::size_t& uploads) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    uploads = world.compositor.uploads().size();
}

TEST(Daemon, RunsWithoutABusUntilOneAppears) {
    World world;
    world.unreachable = 3;
    std::size_t uploads = 0;
    const auto outcome =
        world.run({.temperature = color::Temperature(3400)}, wait_for_the_bus(world, uploads));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // The outputs had the temperature before the bus was there.
    EXPECT_EQ(uploads, 2u);
    // One warning for the whole outage.
    EXPECT_EQ(world.warnings(), 1u);
}

} // namespace
