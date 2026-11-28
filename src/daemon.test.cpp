// GoogleTest's header has to come before `import std;` in the same file.
#include <gtest/gtest.h>

import std;
import mired.backend;
import mired.color;
import mired.daemon;
import mired.err;
import mired.event;
import mired.log;
import mired.test.compositor;
import mired.test.run;
import mired.wayland;

namespace {

namespace backend = mired::backend;
namespace color = mired::color;
namespace daemon = mired::daemon;
namespace err = mired::err;
namespace event = mired::event;
namespace log = mired::log;
namespace test = mired::test;
namespace wayland = mired::wayland;

auto make_loop() -> event::Loop {
    auto loop = event::Loop::create();
    EXPECT_TRUE(loop.has_value());
    return std::move(*loop);
}

// A compositor with the given outputs, each with four-entry ramps, and a
// connection to it.
struct World {
    const log::Capture capture;
    event::Loop loop = make_loop();
    test::Compositor compositor;
    wayland::Connection connection;

    explicit World(bool gamma_manager = true) : connection(connect(compositor, gamma_manager)) {}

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
        return test::run_with(
            loop,
            daemon::run(settings, {.wayland = connection}, std::move(shutdown)),
            compositor.run()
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
    int controls = -1;
    const auto outcome = world.run({}, once_applied(world.connection, world.compositor, controls));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // Holding a control would keep other tools off the output.
    EXPECT_EQ(controls, 0);
    EXPECT_TRUE(world.compositor.uploads().empty());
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

TEST(Daemon, FailsWithStatus1WhenTheCompositorHangsUp) {
    World world;
    const auto outcome = world.run(
        {.temperature = color::Temperature(3400)},
        hang_up(world.connection, world.compositor)
    );
    ASSERT_FALSE(outcome.has_value());
    EXPECT_TRUE(outcome.error().is<wayland::ConnectionLost>())
        << std::format("{}", outcome.error());
    EXPECT_EQ(daemon::exit_status(outcome.error()), 1);
}

} // namespace
