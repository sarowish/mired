// GoogleTest's header has to come before `import std;` in the same file.
#include <errno.h>
#include <gtest/gtest.h>

import std;
import mired.backend;
import mired.color;
import mired.control;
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
namespace control = mired::control;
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

// For tests about where a change ends up rather than how it gets there.
constexpr std::chrono::milliseconds instant{0};
// Longer than any test runs, so a transition is still under way.
constexpr std::chrono::milliseconds endless{60'000};

// What a four-entry output gets for `kelvin` at `percent` brightness and
// `gamma`.
auto ramp_for(std::uint32_t kelvin, std::uint32_t percent = 100, double gamma = 1) -> color::Ramp {
    return color::ramp(
        color::white_point(*color::Temperature::from_kelvin(kelvin)),
        *color::Brightness::from_percent(percent),
        *color::Gamma::from_value(gamma),
        4
    );
}

auto shows(const test::Upload& upload, const color::Ramp& ramp) -> bool {
    return std::ranges::equal(upload.red, ramp.red())
           && std::ranges::equal(upload.green, ramp.green())
           && std::ranges::equal(upload.blue, ramp.blue());
}

// The uploads `output` got, in order.
auto uploads_to(
    const std::vector<test::Upload>& uploads,
    std::string_view output
) -> std::vector<test::Upload> {
    std::vector<test::Upload> found;
    std::ranges::copy_if(uploads, std::back_inserter(found), [&](const test::Upload& upload) {
        return upload.output == output;
    });
    return found;
}

// Completes with `how` once `body` has.
auto then_shut_down(event::Task<> body, daemon::Shutdown how) -> event::Task<daemon::Shutdown> {
    if (auto done = co_await event::into_result(std::move(body)); !done) {
        co_yield ex::with_error(std::move(done).error());
    }
    co_return how;
}

// Doesn't complete within a test.
auto never() -> event::Task<> {
    co_await event::sleep_until(std::chrono::steady_clock::now() + std::chrono::hours(1));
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
    // How many times mired has said it's ready.
    int readied = 0;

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

    // Runs mired until `shutdown` completes, then lets it shut down at once.
    auto run(
        daemon::Settings settings,
        event::Task<> shutdown
    ) -> err::Result<std::optional<std::monostate>> {
        return run(settings, then_shut_down(std::move(shutdown), daemon::Shutdown::immediate));
    }

    // Runs mired until `shutdown` completes, then lets it shut down as that
    // says, `hurry` cutting a transition back short.
    auto
    run(daemon::Settings settings,
        event::Task<daemon::Shutdown> shutdown,
        event::Task<> hurry = never()) -> err::Result<std::optional<std::monostate>> {
        const auto connect = [this] {
            return connect_bus();
        };
        const auto ready = [this] {
            ++readied;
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
                std::move(shutdown),
                std::move(hurry)
            ),
            compositor.run(),
            buses[0].run(),
            buses[1].run()
        );
    }
};

// Waits, a roundtrip at a time, until `done`, failing the test if `limit`
// passes first.
auto until(
    wayland::Connection& connection,
    std::function<bool()> done,
    std::chrono::milliseconds limit = std::chrono::milliseconds(10'000)
) -> event::Task<> {
    const auto give_up = std::chrono::steady_clock::now() + limit;
    while (!done() && std::chrono::steady_clock::now() < give_up) {
        co_await event::sleep_until(
            std::chrono::steady_clock::now() + std::chrono::milliseconds(5)
        );
        co_await connection.roundtrip();
    }
    if (!done()) {
        ADD_FAILURE() << "gave up waiting after " << limit;
    }
}

// Shuts down once mired is ready, the starting look's first frame with the
// compositor, noting how many gamma controls it holds then.
auto once_ready(World& world, int& controls) -> event::Task<> {
    co_await until(world.connection, [&world] { return world.readied > 0; });
    controls = world.compositor.gamma_controls();
}

TEST(Daemon, PutsTheStartingTemperatureOnEveryOutput) {
    World world;
    int controls = 0;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = instant},
        once_ready(world, controls)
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

TEST(Daemon, ABrightnessOrAGammaAloneStartsWithTheFilterOn) {
    // 6500 K at L* 50: every channel tops out at 0.18419 ^ (1 / 2.2) ×
    // 65535 = 30373.83, and with four entries runs through its thirds. At
    // gamma 2, every channel runs through 65535 times the square roots of
    // 1/3 and 2/3: 37836.65 and 53509.10.
    const std::vector<std::pair<daemon::Settings, std::vector<std::uint16_t>>> starts{
        {{.brightness = color::Brightness(50), .transition = instant}, {0, 10'125, 20'249, 30'374}},
        {{.gamma = color::Gamma(2), .transition = instant}, {0, 37'837, 53'509, 65'535}},
    };
    for (const auto& [settings, ramp] : starts) {
        World world;
        int controls = 0;
        const auto outcome = world.run(settings, once_ready(world, controls));
        ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
        EXPECT_EQ(controls, 2);
        const auto& uploads = world.compositor.uploads();
        ASSERT_EQ(uploads.size(), 2u);
        for (const auto& upload : uploads) {
            EXPECT_EQ(upload.red, ramp);
            EXPECT_EQ(upload.green, ramp);
            EXPECT_EQ(upload.blue, ramp);
        }
    }
}

TEST(Daemon, WithoutAStartingLookTheOutputsAreLeftAlone) {
    World world;
    int readied = 0;
    world.on_ready = [&] {
        ++readied;
        return err::Result<void>{};
    };
    int controls = -1;
    const auto outcome = world.run({}, once_ready(world, controls));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // Holding a control would keep other tools off the output.
    EXPECT_EQ(controls, 0);
    EXPECT_TRUE(world.compositor.uploads().empty());
    // Applying nothing doesn't keep it from being ready.
    EXPECT_EQ(readied, 1);
}

TEST(Daemon, IsReadyOnceTheTransitionToTheStartingLookHasBegun) {
    World world;
    std::vector<std::vector<test::Upload>> uploads_when_ready;
    world.on_ready = [&] {
        uploads_when_ready.push_back(world.compositor.uploads());
        return err::Result<void>{};
    };
    int controls = 0;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = endless},
        once_ready(world, controls)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // Once, with both outputs' first frame already there: the compositor's
    // own white, from which the transition starts. Waiting for the end
    // would hold up whatever waits for mired.
    ASSERT_EQ(uploads_when_ready.size(), 1u);
    ASSERT_EQ(uploads_when_ready[0].size(), 2u);
    for (const auto& upload : uploads_when_ready[0]) {
        EXPECT_TRUE(shows(upload, ramp_for(6500))) << upload.output;
    }
}

auto until_both_show(World& world, std::uint32_t kelvin) -> event::Task<> {
    co_await until(world.connection, [&world, kelvin] {
        return std::ranges::all_of(std::array{"DP-1", "HDMI-A-1"}, [&](const char* output) {
            const auto uploads = uploads_to(world.compositor.uploads(), output);
            return !uploads.empty() && shows(uploads.back(), ramp_for(kelvin));
        });
    });
}

TEST(Daemon, TransitionsFromTheCompositorsGammaToTheStartingTemperature) {
    World world;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = std::chrono::milliseconds(300)},
        until_both_show(world, 3400)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    for (const auto* output : {"DP-1", "HDMI-A-1"}) {
        const auto uploads = uploads_to(world.compositor.uploads(), output);
        ASSERT_GE(uploads.size(), 3u) << output;
        EXPECT_TRUE(shows(uploads.front(), ramp_for(6500))) << output;
        // Every frame after, at least as warm as the one before: no more blue.
        for (std::size_t i = 1; i < uploads.size(); ++i) {
            EXPECT_LE(uploads[i].blue.back(), uploads[i - 1].blue.back()) << output << " " << i;
        }
        EXPECT_TRUE(shows(uploads.back(), ramp_for(3400))) << output;
    }
}

// Once the outputs show the starting 3400 K, optionally takes DP-1's
// control away, notes how many uploads there have been, and shuts down as
// `how` says.
auto shut_down_once_warm(
    World& world,
    daemon::Shutdown how,
    std::size_t& uploads_before,
    bool lose_dp1 = false
) -> event::Task<daemon::Shutdown> {
    co_await until_both_show(world, 3400);
    if (lose_dp1) {
        world.compositor.fail_gamma_control("DP-1");
        co_await world.connection.roundtrip();
        co_await world.connection.roundtrip();
    }
    uploads_before = world.compositor.uploads().size();
    co_return how;
}

TEST(Daemon, StoppedDirectlyItTransitionsBackToTheCompositorsGamma) {
    World world;
    std::size_t before = 0;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = std::chrono::milliseconds(300)},
        shut_down_once_warm(world, daemon::Shutdown::transition, before)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    const std::vector<test::Upload> after(
        world.compositor.uploads().begin() + static_cast<std::ptrdiff_t>(before),
        world.compositor.uploads().end()
    );
    for (const auto* output : {"DP-1", "HDMI-A-1"}) {
        const auto frames = uploads_to(after, output);
        // Frames on the way back, cooler each time: more blue.
        ASSERT_FALSE(frames.empty()) << output;
        EXPECT_GT(frames.front().blue.back(), ramp_for(3400).blue().back()) << output;
        // A frame on the way, not a jump to neutral.
        EXPECT_LT(frames.front().blue.back(), ramp_for(6500).blue().back()) << output;
        for (std::size_t i = 1; i < frames.size(); ++i) {
            EXPECT_GE(frames[i].blue.back(), frames[i - 1].blue.back()) << output << " " << i;
        }
    }
    EXPECT_EQ(world.compositor.gamma_controls(), 0);
}

TEST(Daemon, WhenTheSessionEndsItGivesTheGammaBackAtOnce) {
    World world;
    std::size_t before = 0;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = std::chrono::milliseconds(300)},
        shut_down_once_warm(world, daemon::Shutdown::immediate, before)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(world.compositor.uploads().size(), before);
    EXPECT_EQ(world.compositor.gamma_controls(), 0);
}

TEST(Daemon, TransitioningBackLeavesLostOutputsAlone) {
    World world;
    std::size_t before = 0;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = std::chrono::milliseconds(300)},
        shut_down_once_warm(world, daemon::Shutdown::transition, before, /*lose_dp1=*/true)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    const std::vector<test::Upload> after(
        world.compositor.uploads().begin() + static_cast<std::ptrdiff_t>(before),
        world.compositor.uploads().end()
    );
    // Taking DP-1 back only to give it up would show mired's look on it
    // first.
    EXPECT_TRUE(uploads_to(after, "DP-1").empty());
    EXPECT_FALSE(uploads_to(after, "HDMI-A-1").empty());
}

auto hurry_soon() -> event::Task<> {
    co_await event::sleep_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(50));
}

auto at_once() -> event::Task<> {
    co_return;
}

TEST(Daemon, ASignalBeforeItsReadyEndsTheStartup) {
    World world;
    // Already there as mired starts, as a stop while systemd starts it is.
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = endless},
        then_shut_down(at_once(), daemon::Shutdown::transition)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(world.readied, 0);
    // It never tried to reach the bus.
    EXPECT_EQ(world.connected, 0u);
    EXPECT_EQ(world.compositor.gamma_controls(), 0);
}

TEST(Daemon, ACompositorThatDoesntAnswerCantKeepItFromStopping) {
    World world;
    world.compositor.freeze();
    // The first signal ends the startup, the second the wait for the
    // compositor to take the gamma back.
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        then_shut_down(at_once(), daemon::Shutdown::transition),
        hurry_soon()
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(world.readied, 0);
}

// Once mired is ready, stops the compositor answering, then lets mired shut
// down at once, as when the session ends.
auto freeze_once_ready(World& world) -> event::Task<daemon::Shutdown> {
    int controls = 0;
    co_await once_ready(world, controls);
    world.compositor.freeze();
    co_return daemon::Shutdown::immediate;
}

TEST(Daemon, ASecondSignalEndsTheWaitForTheCompositorToTakeTheGammaBack) {
    World world;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        freeze_once_ready(world),
        hurry_soon()
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
}

TEST(Daemon, FailsWithStatus1WhenItCantSayItsReady) {
    World world;
    world.on_ready = [] -> err::Result<void> {
        return err::fail(err::SystemCallFailed{.call = "send", .code = {ECONNREFUSED}});
    };
    int controls = 0;
    const auto outcome =
        world.run({.temperature = color::Temperature(3400)}, once_ready(world, controls));
    ASSERT_FALSE(outcome.has_value());
    EXPECT_TRUE(outcome.error().is<err::SystemCallFailed>()) << std::format("{}", outcome.error());
    EXPECT_EQ(daemon::exit_status(outcome.error()), 1);
    // It never got on the bus.
    EXPECT_TRUE(world.buses[0].name_requests().empty());
}

TEST(Daemon, ShuttingDownGivesEveryOutputsGammaBack) {
    World world;
    int controls = 0;
    const auto outcome =
        world.run({.temperature = color::Temperature(3400)}, once_ready(world, controls));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(controls, 2);
    // Given back before run() returned: the compositor has handled it.
    EXPECT_EQ(world.compositor.gamma_controls(), 0);
}

TEST(Daemon, FailsWithStatus3WithoutGammaControl) {
    World world(/*gamma_manager=*/false);
    int controls = 0;
    const auto outcome =
        world.run({.temperature = color::Temperature(3400)}, once_ready(world, controls));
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

// Once mired is ready, ends its connection with a protocol error.
auto reject_a_request(World& world) -> event::Task<> {
    int controls = 0;
    co_await once_ready(world, controls);
    world.compositor.fail_last_output(7);
    co_await world.connection.roundtrip();
}

TEST(Daemon, FailsWithStatus1WhenTheCompositorRejectsARequest) {
    World world;
    const auto outcome =
        world.run({.temperature = color::Temperature(3400)}, reject_a_request(world));
    ASSERT_FALSE(outcome.has_value());
    EXPECT_TRUE(outcome.error().is<wayland::ProtocolError>()) << std::format("{}", outcome.error());
    EXPECT_EQ(daemon::exit_status(outcome.error()), 1);
}

// The D-Bus activation file is named after the bus name, as the bus
// expects, and starts mired for that name.
TEST(Daemon, TheActivationFileIsForItsBusName) {
    // $MIRED_DIST_DIR, when set, stands in for the source tree's dist/,
    // for a test binary run away from where it was built.
    const char* dist = std::getenv("MIRED_DIST_DIR");
    std::ifstream file(
        std::format(
            "{}/{}.service.in",
            dist != nullptr && *dist != '\0' ? dist : MIRED_DIST_DIR,
            control::bus_name
        )
    );
    ASSERT_TRUE(file.is_open());
    std::optional<std::string> name;
    for (std::string line; std::getline(file, line);) {
        if (line.starts_with("Name=")) {
            name = line.substr(std::string_view("Name=").size());
        }
    }
    EXPECT_EQ(name, std::optional<std::string>(control::bus_name));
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

using Interface = control::Interface;

auto mired() -> dbus::Target {
    return {.destination = test::BusDaemon::client_name, .path = control::object_path};
}

template <std::meta::info Getter>
auto get(test::BusDaemon& bus) {
    return dbus::get<Getter>(bus.bus(), mired());
}

template <std::meta::info Getter, typename Value>
auto set(test::BusDaemon& bus, Value value) {
    return dbus::set<Getter>(bus.bus(), mired(), std::move(value));
}

auto adjust(
    test::BusDaemon& bus,
    std::int32_t delta,
    std::int32_t duration_ms = -1
) -> event::Task<std::uint32_t> {
    return dbus::call<^^Interface::adjust_temperature>(bus.bus(), mired(), delta, duration_ms);
}

auto adjust_brightness(
    test::BusDaemon& bus,
    std::int32_t delta,
    std::int32_t duration_ms = -1
) -> event::Task<std::uint32_t> {
    return dbus::call<^^Interface::adjust_brightness>(bus.bus(), mired(), delta, duration_ms);
}

auto adjust_gamma(
    test::BusDaemon& bus,
    double factor,
    std::int32_t duration_ms = -1
) -> event::Task<double> {
    return dbus::call<^^Interface::adjust_gamma>(bus.bus(), mired(), factor, duration_ms);
}

auto toggle_identity(test::BusDaemon& bus, std::int32_t duration_ms) -> event::Task<bool> {
    return dbus::call<^^Interface::toggle_identity>(bus.bus(), mired(), duration_ms);
}

auto apply_temperature(
    test::BusDaemon& bus,
    std::uint32_t kelvin,
    std::int32_t duration_ms
) -> event::Task<> {
    return dbus::call<^^Interface::apply_temperature>(bus.bus(), mired(), kelvin, duration_ms);
}

auto apply_identity(
    test::BusDaemon& bus,
    bool identity,
    std::int32_t duration_ms
) -> event::Task<> {
    return dbus::call<^^Interface::apply_identity>(bus.bus(), mired(), identity, duration_ms);
}

// Two roundtrips: for the gamma controls a change takes, then the uploads
// their sizes cause.
auto settle(wayland::Connection& connection) -> event::Task<> {
    co_await connection.roundtrip();
    co_await connection.roundtrip();
}

auto set_temperature(World& world) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    co_await set<^^Interface::temperature>(world.buses[0], std::uint32_t{4000});
    co_await settle(world.connection);
    co_await world.buses[0].changes_arrived(1);
}

TEST(Daemon, ATemperatureSetOverDBusReachesEveryOutput) {
    World world;
    const auto outcome = world.run({.transition = instant}, set_temperature(world));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    const auto expected = ramp_for(4000);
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
    EXPECT_EQ(changes[0].path, control::object_path);
    EXPECT_EQ(changes[0].interface, control::bus_name);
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
    answers.push_back(co_await get<^^Interface::temperature>(world.buses[0]));
}

TEST(Daemon, AdjustTemperatureStopsAtTheSupportedRange) {
    World world;
    std::vector<std::uint32_t> answers;
    const auto outcome =
        world.run({.temperature = color::Temperature(3400)}, adjust_past_both_ends(world, answers));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(answers, (std::vector<std::uint32_t>{1000, 25'000, 25'000}));
}

auto adjust_brightness_past_both_ends(
    World& world,
    std::vector<std::uint32_t>& answers
) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    // As far as a delta goes, which mustn't overflow on the way.
    answers.push_back(co_await adjust_brightness(world.buses[0], -10));
    answers.push_back(
        co_await adjust_brightness(world.buses[0], std::numeric_limits<std::int32_t>::min())
    );
    answers.push_back(
        co_await adjust_brightness(world.buses[0], std::numeric_limits<std::int32_t>::max())
    );
    answers.push_back(co_await get<^^Interface::brightness>(world.buses[0]));
}

TEST(Daemon, AdjustBrightnessStopsAtTheSupportedRange) {
    World world;
    std::vector<std::uint32_t> answers;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        adjust_brightness_past_both_ends(world, answers)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(answers, (std::vector<std::uint32_t>{90, 5, 100, 100}));
}

auto adjust_gamma_past_the_top(
    World& world,
    std::vector<double>& answers,
    std::optional<err::Error>& refusal
) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    answers.push_back(co_await adjust_gamma(world.buses[0], 2));
    answers.push_back(co_await adjust_gamma(world.buses[0], 1e308));
    auto refused = co_await event::into_result(adjust_gamma(world.buses[0], 0));
    if (refused) {
        ADD_FAILURE() << "a factor of 0 was accepted";
    } else {
        refusal = std::move(refused).error();
    }
    answers.push_back(co_await get<^^Interface::gamma>(world.buses[0]));
}

TEST(Daemon, AdjustGammaMultipliesAsFarAsTheRangeAllows) {
    World world;
    std::vector<double> answers;
    std::optional<err::Error> refusal;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        adjust_gamma_past_the_top(world, answers, refusal)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // From 1: twice, then as far as 10 goes; the refused factor changed
    // nothing.
    EXPECT_EQ(answers, (std::vector<double>{2, 10, 10}));
    ASSERT_TRUE(refusal.has_value());
    const auto* failed = refusal->as<dbus::CallFailed>();
    ASSERT_NE(failed, nullptr) << std::format("{}", *refusal);
    EXPECT_EQ(failed->error, "io.github.sarowish.Mired1.Error.InvalidGammaFactor");
}

auto change_one_at_a_time(World& world) -> event::Task<> {
    // Until each output has had `count` uploads: an instant change still
    // waits for the next frame, if one went out less than a frame interval
    // ago.
    const auto uploaded = [&world](std::size_t count) {
        return until(world.connection, [&world, count] {
            return uploads_to(world.compositor.uploads(), "DP-1").size() >= count
                   && uploads_to(world.compositor.uploads(), "HDMI-A-1").size() >= count;
        });
    };
    co_await world.buses[0].name_requested(1);
    co_await set<^^Interface::brightness>(world.buses[0], std::uint32_t{50});
    co_await uploaded(2);
    co_await apply_temperature(world.buses[0], 4000, 0);
    co_await uploaded(3);
    co_await set<^^Interface::gamma>(world.buses[0], 2.0);
    co_await uploaded(4);
    co_await world.buses[0].changes_arrived(3);
}

TEST(Daemon, ChangingOnePartOfTheLookKeepsTheOthers) {
    World world;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = instant},
        change_one_at_a_time(world)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    for (const auto* output : {"DP-1", "HDMI-A-1"}) {
        const auto uploads = uploads_to(world.compositor.uploads(), output);
        ASSERT_EQ(uploads.size(), 4u) << output;
        // Each change kept the parts it didn't change.
        EXPECT_TRUE(shows(uploads[1], ramp_for(3400, 50))) << output;
        EXPECT_TRUE(shows(uploads[2], ramp_for(4000, 50))) << output;
        EXPECT_TRUE(shows(uploads[3], ramp_for(4000, 50, 2))) << output;
    }
    // Identity was off already: only what changed.
    const auto& changes = world.buses[0].properties_changed();
    ASSERT_EQ(changes.size(), 3u);
    EXPECT_EQ(
        changes[0].changed,
        (std::map<std::string, test::Value>{{"Brightness", std::uint32_t{50}}})
    );
    EXPECT_EQ(
        changes[1].changed,
        (std::map<std::string, test::Value>{{"Temperature", std::uint32_t{4000}}})
    );
    EXPECT_EQ(changes[2].changed, (std::map<std::string, test::Value>{{"Gamma", 2.0}}));
}

auto toggle_twice(World& world, std::vector<bool>& answers) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    answers.push_back(co_await toggle_identity(world.buses[0], 0));
    answers.push_back(co_await get<^^Interface::identity>(world.buses[0]));
    answers.push_back(co_await toggle_identity(world.buses[0], 0));
    answers.push_back(co_await get<^^Interface::identity>(world.buses[0]));
}

TEST(Daemon, ToggleIdentityFlipsItAndReturnsTheNewValue) {
    World world;
    std::vector<bool> answers;
    const auto outcome =
        world.run({.temperature = color::Temperature(3400)}, toggle_twice(world, answers));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // From off: on, then off again, each answer the value it left.
    EXPECT_EQ(answers, (std::vector{true, true, false, false}));
}

auto turn_identity_on(
    World& world,
    int& controls,
    std::uint32_t& temperature,
    std::uint32_t& brightness,
    double& gamma
) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    co_await set<^^Interface::identity>(world.buses[0], true);
    // An instant change still waits for the next frame, if one went out
    // less than a frame interval ago.
    co_await until(
        world.connection,
        [&world] { return world.compositor.gamma_controls() == 0; },
        std::chrono::milliseconds(1000)
    );
    controls = world.compositor.gamma_controls();
    temperature = co_await get<^^Interface::temperature>(world.buses[0]);
    brightness = co_await get<^^Interface::brightness>(world.buses[0]);
    gamma = co_await get<^^Interface::gamma>(world.buses[0]);
}

TEST(Daemon, IdentityGivesTheOutputsBackAndKeepsTheLook) {
    World world;
    int controls = -1;
    std::uint32_t temperature = 0;
    std::uint32_t brightness = 0;
    double gamma = 0;
    const auto outcome = world.run(
        {
            .temperature = color::Temperature(3400),
            .brightness = color::Brightness(50),
            .gamma = color::Gamma(2),
            .transition = instant,
        },
        turn_identity_on(world, controls, temperature, brightness, gamma)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(controls, 0);
    EXPECT_EQ(temperature, 3400u);
    EXPECT_EQ(brightness, 50u);
    EXPECT_EQ(gamma, 2.0);
}

auto set_out_of_range(
    World& world,
    std::vector<err::Error>& refusals,
    std::uint32_t& temperature,
    std::uint32_t& brightness,
    double& gamma
) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    auto kelvin = co_await event::into_result(
        set<^^Interface::temperature>(world.buses[0], std::uint32_t{500})
    );
    if (!kelvin) {
        refusals.push_back(std::move(kelvin).error());
    }
    auto percent =
        co_await event::into_result(set<^^Interface::brightness>(world.buses[0], std::uint32_t{3}));
    if (!percent) {
        refusals.push_back(std::move(percent).error());
    }
    auto value = co_await event::into_result(set<^^Interface::gamma>(world.buses[0], 20.0));
    if (!value) {
        refusals.push_back(std::move(value).error());
    }
    temperature = co_await get<^^Interface::temperature>(world.buses[0]);
    brightness = co_await get<^^Interface::brightness>(world.buses[0]);
    gamma = co_await get<^^Interface::gamma>(world.buses[0]);
}

TEST(Daemon, OutOfRangeValuesAreRefused) {
    World world;
    std::vector<err::Error> refusals;
    std::uint32_t temperature = 0;
    std::uint32_t brightness = 0;
    double gamma = 0;
    const auto outcome = world.run(
        {
            .temperature = color::Temperature(3400),
            .brightness = color::Brightness(50),
            .gamma = color::Gamma(2),
        },
        set_out_of_range(world, refusals, temperature, brightness, gamma)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    std::vector<std::string> errors;
    for (const auto& refusal : refusals) {
        const auto* failed = refusal.as<dbus::CallFailed>();
        ASSERT_NE(failed, nullptr) << std::format("{}", refusal);
        errors.push_back(failed->error);
    }
    EXPECT_EQ(
        errors,
        (std::vector<std::string>{
            "io.github.sarowish.Mired1.Error.TemperatureOutOfRange",
            "io.github.sarowish.Mired1.Error.BrightnessOutOfRange",
            "io.github.sarowish.Mired1.Error.GammaOutOfRange",
        })
    );
    // None changed anything.
    EXPECT_EQ(temperature, 3400u);
    EXPECT_EQ(brightness, 50u);
    EXPECT_EQ(gamma, 2.0);
}

auto apply_with_duration(
    World& world,
    std::int32_t duration_ms,
    std::vector<err::Error>& refusals,
    std::uint32_t& temperature,
    std::uint32_t& brightness,
    bool& identity
) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    auto applied =
        co_await event::into_result(apply_temperature(world.buses[0], 4000, duration_ms));
    if (!applied) {
        refusals.push_back(std::move(applied).error());
    }
    auto toggled = co_await event::into_result(toggle_identity(world.buses[0], duration_ms));
    if (!toggled) {
        refusals.push_back(std::move(toggled).error());
    }
    // An adjustment works its value out first, but mustn't keep it.
    auto adjusted =
        co_await event::into_result(adjust_brightness(world.buses[0], -10, duration_ms));
    if (!adjusted) {
        refusals.push_back(std::move(adjusted).error());
    }
    temperature = co_await get<^^Interface::temperature>(world.buses[0]);
    brightness = co_await get<^^Interface::brightness>(world.buses[0]);
    identity = co_await get<^^Interface::identity>(world.buses[0]);
}

TEST(Daemon, DurationsBelowMinus1AreRefused) {
    World world;
    std::vector<err::Error> refusals;
    std::uint32_t temperature = 0;
    std::uint32_t brightness = 0;
    bool identity = false;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        apply_with_duration(world, -2, refusals, temperature, brightness, identity)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    ASSERT_EQ(refusals.size(), 3u);
    for (const auto& refusal : refusals) {
        const auto* failed = refusal.as<dbus::CallFailed>();
        ASSERT_NE(failed, nullptr) << std::format("{}", refusal);
        EXPECT_EQ(failed->error, "io.github.sarowish.Mired1.Error.InvalidDuration");
    }
    // None changed anything.
    EXPECT_EQ(temperature, 3400u);
    EXPECT_EQ(brightness, 100u);
    EXPECT_FALSE(identity);
}

auto apply_at_once_then_settle(World& world) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    co_await apply_temperature(world.buses[0], 4000, 0);
    co_await settle(world.connection);
}

TEST(Daemon, ADurationOf0ChangesTheOutputsAtOnce) {
    World world;
    // With the default, they'd still be on their way.
    const auto outcome = world.run({.transition = endless}, apply_at_once_then_settle(world));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    for (const auto* output : {"DP-1", "HDMI-A-1"}) {
        const auto uploads = uploads_to(world.compositor.uploads(), output);
        ASSERT_FALSE(uploads.empty()) << output;
        EXPECT_TRUE(shows(uploads.back(), ramp_for(4000))) << output;
    }
}

auto set_then_settle(World& world, std::vector<test::Upload>& uploads) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    co_await set<^^Interface::temperature>(world.buses[0], std::uint32_t{4000});
    co_await settle(world.connection);
    uploads = world.compositor.uploads();
}

TEST(Daemon, WritingAPropertyTakesTheDefaultDuration) {
    World world;
    std::vector<test::Upload> uploads;
    const auto outcome = world.run({.transition = endless}, set_then_settle(world, uploads));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // The transition has only begun: from the compositor's own white.
    ASSERT_EQ(uploads.size(), 2u);
    for (const auto& upload : uploads) {
        EXPECT_TRUE(shows(upload, ramp_for(6500))) << upload.output;
    }
}

auto adjust_twice(World& world, std::vector<std::uint32_t>& answers) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    answers.push_back(co_await adjust(world.buses[0], -100));
    answers.push_back(co_await adjust(world.buses[0], -100));
}

TEST(Daemon, AdjustmentsAddUpWhileTheOutputsAreStillOnTheirWay) {
    World world;
    std::vector<std::uint32_t> answers;
    // The outputs are near 6500 K, still on their way to 3400 K.
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = endless},
        adjust_twice(world, answers)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(answers, (std::vector<std::uint32_t>{3300, 3200}));
}

auto turn_identity_on_at_once(World& world, int& controls) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    co_await apply_identity(world.buses[0], true, 0);
    // An instant change still waits for the next frame, if one went out
    // less than a frame interval ago.
    co_await until(
        world.connection,
        [&world] { return world.compositor.gamma_controls() == 0; },
        std::chrono::milliseconds(1000)
    );
    controls = world.compositor.gamma_controls();
}

TEST(Daemon, ApplyIdentityCanGiveTheOutputsBackAtOnce) {
    World world;
    int controls = -1;
    // A transition back would hold the outputs until it ends.
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = endless},
        turn_identity_on_at_once(world, controls)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(controls, 0);
}

auto lose_then_turn_identity_on(World& world, std::size_t& to_dp1) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    world.compositor.fail_gamma_control("DP-1");
    co_await settle(world.connection);
    const auto before = uploads_to(world.compositor.uploads(), "DP-1").size();
    co_await apply_identity(world.buses[0], true, 300);
    co_await until(world.connection, [&world] { return world.compositor.gamma_controls() == 0; });
    to_dp1 = uploads_to(world.compositor.uploads(), "DP-1").size() - before;
}

TEST(Daemon, TurningIdentityOnLeavesLostOutputsAlone) {
    World world;
    std::size_t to_dp1 = 0;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = instant},
        lose_then_turn_identity_on(world, to_dp1)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // Taking DP-1 back would show the warm look on it, only to move it to
    // neutral and give it up again.
    EXPECT_EQ(to_dp1, 0u);
}

// Once the outputs show 3400 K, a client starts a 20 s transition back to
// identity, and mired is told to stop.
auto stop_during_a_long_transition(World& world) -> event::Task<daemon::Shutdown> {
    co_await until_both_show(world, 3400);
    co_await world.buses[0].name_requested(1);
    co_await apply_identity(world.buses[0], true, 20'000);
    co_return daemon::Shutdown::transition;
}

TEST(Daemon, StoppingTakesItsOwnTimeEvenDuringAClientsLongerTransition) {
    World world;
    const auto start = std::chrono::steady_clock::now();
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = std::chrono::milliseconds(300)},
        stop_during_a_long_transition(world)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(world.compositor.gamma_controls(), 0);
    // Nowhere near the client's 20 s.
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
}

// Once mired is on the bus, has a client put 3400 K on the outputs at once,
// then shuts down in a transition, which has all its way to go: from the
// compositor's white, it would be over at once.
auto shut_down_once_warm(World& world) -> event::Task<daemon::Shutdown> {
    co_await world.buses[0].name_requested(1);
    co_await apply_temperature(world.buses[0], 3400, 0);
    co_await until_both_show(world, 3400);
    co_return daemon::Shutdown::transition;
}

// As the second signal: once calls to mired fail, so it's off the bus.
auto hurry_once_off_the_bus(World& world, bool& left) -> event::Task<> {
    while (true) {
        if (auto got = co_await event::into_result(get<^^Interface::temperature>(world.buses[0]));
            !got)
        {
            break;
        }
        co_await event::sleep_until(
            std::chrono::steady_clock::now() + std::chrono::milliseconds(5)
        );
    }
    left = true;
}

TEST(Daemon, LeavesTheBusBeforeTransitioningBack) {
    World world;
    bool left = false;
    const auto start = std::chrono::steady_clock::now();
    const auto outcome = world.run(
        {.transition = std::chrono::seconds(20)},
        shut_down_once_warm(world),
        hurry_once_off_the_bus(world, left)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_TRUE(left);
    // Still on the bus, it would take changes that retarget the transition
    // back, and only leave once the 20 s were up.
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
}

TEST(Daemon, ASecondSignalCutsTheTransitionBackShort) {
    World world;
    const auto start = std::chrono::steady_clock::now();
    const auto outcome = world.run(
        {.transition = std::chrono::seconds(20)},
        shut_down_once_warm(world),
        hurry_soon()
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // Nowhere near the transition's 20 s. The compositor may not have the
    // gamma back yet: mired didn't wait for it.
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
}

auto lose_then_repeat(World& world, int& controls) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    world.compositor.fail_gamma_control("DP-1");
    co_await settle(world.connection);
    co_await set<^^Interface::temperature>(world.buses[0], std::uint32_t{3400});
    co_await settle(world.connection);
    controls = world.compositor.gamma_controls();
}

TEST(Daemon, RequestingTheSameTemperatureAgainTakesBackALostOutput) {
    World world;
    int controls = -1;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = instant},
        lose_then_repeat(world, controls)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(controls, 2);
}

auto lose_the_bus(World& world, std::uint32_t& temperature) -> event::Task<> {
    co_await world.buses[0].name_requested(1);
    world.buses[0].disconnect();
    co_await world.buses[1].name_requested(1);
    temperature = co_await get<^^Interface::temperature>(world.buses[1]);
}

TEST(Daemon, ReconnectsAfterLosingTheBus) {
    World world;
    std::uint32_t temperature = 0;
    const auto outcome =
        world.run({.temperature = color::Temperature(3400)}, lose_the_bus(world, temperature));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // The object is back, and the name was asked for again.
    EXPECT_EQ(temperature, 3400u);
    EXPECT_EQ(world.buses[1].name_requests().size(), 1u);
    EXPECT_EQ(world.warnings(), 1u);
}

auto never(World& world) -> event::Task<> {
    // Nothing connects to the second bus.
    co_await world.buses[1].name_requested(1);
}

TEST(Daemon, FailsWithStatus1IfAnotherConnectionHasTheName) {
    World world;
    world.buses[0].give_away(control::bus_name);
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
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400), .transition = instant},
        wait_for_the_bus(world, uploads)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // The outputs had the temperature before the bus was there.
    EXPECT_EQ(uploads, 2u);
    // One warning for the whole outage.
    EXPECT_EQ(world.warnings(), 1u);
}

} // namespace
