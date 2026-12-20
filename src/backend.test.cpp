// GoogleTest's header has to come before `import std;` in the same file.
#include <gtest/gtest.h>

import std;
import mired.backend;
import mired.color;
import mired.err;
import mired.event;
import mired.log;
import mired.test.compositor;
import mired.test.run;
import mired.wayland;

namespace {

namespace backend = mired::backend;
namespace color = mired::color;
namespace event = mired::event;
namespace log = mired::log;
namespace test = mired::test;
namespace wayland = mired::wayland;

// At 6500 K every channel is a straight line from 0 to 65535: with four
// entries, the thirds.
const std::vector<std::uint16_t> straight{0, 21'845, 43'690, 65'535};

const backend::Look identity{};
const backend::Look neutral{.identity = false};
const backend::Look warm{.identity = false, .temperature = color::Temperature(3400)};
// Brightness 50 is L* 50, a relative luminance of (66 / 116)³ = 0.184187; its
// encoded top is 0.184187 ^ (1 / 2.2) × 65535 = 30373.83. With four entries
// and gamma 2, the curve runs through the top times the square roots of
// 1/3 and 2/3: 17536.34 and 24800.13.
const backend::Look dim_lifted{
    .identity = false,
    .brightness = color::Brightness(50),
    .gamma = color::Gamma(2),
};
const std::vector<std::uint16_t> dim_lifted_curve{0, 17'536, 24'800, 30'374};
const backend::Look warm_dim_lifted{
    .identity = false,
    .temperature = color::Temperature(3400),
    .brightness = color::Brightness(50),
    .gamma = color::Gamma(2),
};

auto make_loop() -> event::Loop {
    auto loop = event::Loop::create();
    EXPECT_TRUE(loop.has_value());
    return std::move(*loop);
}

// A compositor with a gamma manager and the given outputs, each with
// four-entry ramps, and a connection to it.
struct World {
    event::Loop loop = make_loop();
    test::Compositor compositor;
    wayland::Connection connection;

    explicit World(std::initializer_list<std::string_view> outputs)
            : connection(connect(compositor, outputs)) {}

    static auto connect(
        test::Compositor& compositor,
        std::initializer_list<std::string_view> outputs
    ) -> wayland::Connection {
        compositor.add_gamma_manager();
        for (const auto name : outputs) {
            compositor.add_output({.name = std::string(name), .gamma_size = 4});
        }
        auto connection = wayland::Connection::connect_to_fd(compositor.take_client_fd());
        EXPECT_TRUE(connection.has_value());
        return std::move(*connection);
    }

    // Runs `body`, which has to finish.
    auto run(event::Task<> body) -> void {
        const auto outcome =
            test::run_with(loop, std::move(body), compositor.run(), connection.run());
        ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
        EXPECT_TRUE(outcome->has_value());
    }
};

// Two roundtrips: one for requests, one for the requests their events
// cause, such as a new output's gamma control.
auto settle(wayland::Connection& connection) -> event::Task<> {
    co_await connection.roundtrip();
    co_await connection.roundtrip();
}

auto apply_and_settle(backend::WlrGammaControl& gamma, backend::Look look) -> event::Task<> {
    co_await gamma.ready();
    gamma.apply(look);
    co_await gamma.settled();
}

auto names(const std::vector<test::Upload>& uploads) -> std::vector<std::string> {
    std::vector<std::string> result;
    for (const auto& upload : uploads) {
        result.push_back(upload.output);
    }
    std::ranges::sort(result);
    return result;
}

TEST(WlrGammaControl, ReadyFailsWithoutAGammaManager) {
    auto loop = make_loop();
    test::Compositor compositor;
    auto connection = wayland::Connection::connect_to_fd(compositor.take_client_fd());
    ASSERT_TRUE(connection.has_value());
    backend::WlrGammaControl gamma(*connection);
    const auto outcome = test::run_with(loop, gamma.ready(), compositor.run(), connection->run());
    ASSERT_FALSE(outcome.has_value());
    EXPECT_TRUE(outcome.error().is<backend::GammaControlUnsupported>());
}

TEST(WlrGammaControl, UploadsRedGreenBlueRampsTheCompositorCanRead) {
    for (const auto style : {test::ReadStyle::niri, test::ReadStyle::wlroots}) {
        World world{"DP-1", "HDMI-A-1"};
        world.compositor.read_uploads_like(style);
        backend::WlrGammaControl gamma(world.connection);
        world.run(apply_and_settle(gamma, warm));

        const auto& uploads = world.compositor.uploads();
        EXPECT_EQ(names(uploads), (std::vector<std::string>{"DP-1", "HDMI-A-1"}));
        for (const auto& upload : uploads) {
            // Warm white is mostly red: red keeps its full line, and blue
            // is cut more than green.
            EXPECT_EQ(upload.red, straight);
            ASSERT_EQ(upload.green.size(), 4u);
            ASSERT_EQ(upload.blue.size(), 4u);
            EXPECT_LT(upload.green.back(), 65'535);
            EXPECT_LT(upload.blue.back(), upload.green.back());
        }
    }
}

auto apply_twice_then_settle(backend::WlrGammaControl& gamma) -> event::Task<> {
    co_await gamma.ready();
    // Both before the gamma sizes arrive.
    gamma.apply(warm);
    gamma.apply(dim_lifted);
    co_await gamma.settled();
}

TEST(WlrGammaControl, AnOutputGetsTheLatestLookOnceItsSizeArrives) {
    World world{"DP-1"};
    backend::WlrGammaControl gamma(world.connection);
    world.run(apply_twice_then_settle(gamma));

    const auto& uploads = world.compositor.uploads();
    ASSERT_EQ(uploads.size(), 1u);
    EXPECT_EQ(uploads[0].red, dim_lifted_curve);
    EXPECT_EQ(uploads[0].green, dim_lifted_curve);
    EXPECT_EQ(uploads[0].blue, dim_lifted_curve);
}

auto hotplug(
    wayland::Connection& connection,
    test::Compositor& compositor,
    backend::WlrGammaControl& gamma,
    std::uint32_t first
) -> event::Task<> {
    co_await apply_and_settle(gamma, warm);
    compositor.add_output({.name = "HDMI-A-1", .gamma_size = 4});
    // Globals, then the output's events, then the control's size.
    co_await settle(connection);
    co_await connection.roundtrip();
    compositor.remove_output(first);
    co_await settle(connection);
}

TEST(WlrGammaControl, FollowsOutputsAsTheyComeAndGo) {
    World world{};
    const auto first = world.compositor.add_output({.name = "DP-1", .gamma_size = 4});
    backend::WlrGammaControl gamma(world.connection);
    world.run(hotplug(world.connection, world.compositor, gamma, first));

    const auto& uploads = world.compositor.uploads();
    EXPECT_EQ(names(uploads), (std::vector<std::string>{"DP-1", "HDMI-A-1"}));
    ASSERT_EQ(uploads.size(), 2u);
    EXPECT_EQ(uploads[0].blue, uploads[1].blue);
    // DP-1's control went with DP-1.
    EXPECT_EQ(world.compositor.gamma_controls(), 1);
}

auto toggle_identity(
    test::Compositor& compositor,
    backend::WlrGammaControl& gamma,
    std::vector<int>& controls
) -> event::Task<> {
    co_await apply_and_settle(gamma, warm);
    controls.push_back(compositor.gamma_controls());
    gamma.apply(identity);
    co_await gamma.settled();
    controls.push_back(compositor.gamma_controls());
    gamma.apply(warm);
    co_await gamma.settled();
    controls.push_back(compositor.gamma_controls());
}

TEST(WlrGammaControl, IdentityGivesControlBackAndATemperatureTakesItAgain) {
    World world{"DP-1", "HDMI-A-1"};
    backend::WlrGammaControl gamma(world.connection);
    std::vector<int> controls;
    world.run(toggle_identity(world.compositor, gamma, controls));

    EXPECT_EQ(controls, (std::vector{2, 0, 2}));
    // Before identity and after it.
    EXPECT_EQ(world.compositor.uploads().size(), 4u);
}

auto fail_then_change(
    wayland::Connection& connection,
    test::Compositor& compositor,
    backend::WlrGammaControl& gamma,
    std::vector<int>& controls
) -> event::Task<> {
    co_await apply_and_settle(gamma, warm);
    compositor.fail_gamma_control("DP-1");
    co_await settle(connection);
    controls.push_back(compositor.gamma_controls());
    // Another look, as a transition's next frame would be.
    gamma.apply(neutral);
    co_await gamma.settled();
    controls.push_back(compositor.gamma_controls());
    gamma.reacquire_lost();
    co_await gamma.settled();
    controls.push_back(compositor.gamma_controls());
}

TEST(WlrGammaControl, ALostOutputWaitsUntilAskedToReacquireIt) {
    World world{"DP-1", "HDMI-A-1"};
    backend::WlrGammaControl gamma(world.connection);
    std::vector<int> controls;
    const log::Capture capture;
    world.run(fail_then_change(world.connection, world.compositor, gamma, controls));

    // The failed control is let go, and apply() doesn't take it again:
    // applying every frame of a transition would retry it every frame.
    EXPECT_EQ(controls, (std::vector{1, 1, 2}));
    ASSERT_EQ(capture.records().size(), 1u);
    EXPECT_EQ(capture.records()[0].level, log::Level::warning);
    // Warm on both, then neutral on HDMI-A-1, then on DP-1 once it's back.
    const auto& uploads = world.compositor.uploads();
    ASSERT_EQ(uploads.size(), 4u);
    EXPECT_EQ(uploads[2].output, "HDMI-A-1");
    EXPECT_EQ(uploads[3].output, "DP-1");
    EXPECT_EQ(uploads[2].blue, straight);
    EXPECT_EQ(uploads[3].blue, straight);
}

// Applies `warm_dim_lifted` twice: the first time the sizes are still on their way,
// so the second is the one whose ramps the outputs share.
auto apply_once_sized(backend::WlrGammaControl& gamma) -> event::Task<> {
    co_await apply_and_settle(gamma, warm_dim_lifted);
    gamma.apply(warm_dim_lifted);
    co_await gamma.settled();
}

TEST(WlrGammaControl, EachOutputGetsARampOfItsOwnSize) {
    World world{};
    world.compositor.add_output({.name = "DP-1", .gamma_size = 4});
    world.compositor.add_output({.name = "HDMI-A-1", .gamma_size = 8});
    world.compositor.add_output({.name = "DP-2", .gamma_size = 4});
    backend::WlrGammaControl gamma(world.connection);
    world.run(apply_once_sized(gamma));

    const auto& uploads = world.compositor.uploads();
    ASSERT_EQ(uploads.size(), 6u);
    for (const auto& upload : uploads | std::views::drop(3)) {
        const auto size = upload.output == "HDMI-A-1" ? 8u : 4u;
        const auto& look = warm_dim_lifted;
        const auto expected =
            color::ramp(color::white_point(look.temperature), look.brightness, look.gamma, size);
        EXPECT_TRUE(std::ranges::equal(upload.red, expected.red())) << upload.output;
        EXPECT_TRUE(std::ranges::equal(upload.green, expected.green())) << upload.output;
        EXPECT_TRUE(std::ranges::equal(upload.blue, expected.blue())) << upload.output;
    }
}

auto destroy_backend(
    wayland::Connection& connection,
    test::Compositor& compositor,
    std::optional<backend::WlrGammaControl>& gamma,
    std::vector<int>& controls
) -> event::Task<> {
    co_await apply_and_settle(*gamma, warm);
    controls.push_back(compositor.gamma_controls());
    gamma.reset();
    co_await connection.roundtrip();
    controls.push_back(compositor.gamma_controls());
}

TEST(WlrGammaControl, DestroyingItGivesBackEveryControl) {
    World world{"DP-1", "HDMI-A-1"};
    std::optional<backend::WlrGammaControl> gamma(std::in_place, world.connection);
    std::vector<int> controls;
    world.run(destroy_backend(world.connection, world.compositor, gamma, controls));
    EXPECT_EQ(controls, (std::vector{2, 0}));
}

} // namespace
