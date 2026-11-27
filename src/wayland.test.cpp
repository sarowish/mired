// GoogleTest's and libwayland's headers have to come before `import std;` in
// the same file.
#include <gtest/gtest.h>

#include <stdlib.h>
#include <unistd.h>
#include <wayland-client.h>

import std;
import mired.err;
import mired.event;
import mired.log;
import mired.test.compositor;
import mired.wayland;

namespace {

namespace err = mired::err;
namespace event = mired::event;
namespace ex = mired::ex;
namespace log = mired::log;
namespace test = mired::test;
namespace wayland = mired::wayland;

struct Mode {
    std::uint32_t flags;
    std::int32_t width;
    std::int32_t height;
    std::int32_t refresh;

    auto operator==(const Mode&) const -> bool = default;
};

struct OutputEvents {
    auto name(const char* text) -> void {
        names.emplace_back(text);
    }

    auto mode(
        std::uint32_t flags,
        std::int32_t width,
        std::int32_t height,
        std::int32_t refresh
    ) -> void {
        modes.push_back({.flags = flags, .width = width, .height = height, .refresh = refresh});
    }

    auto done() -> void {
        ++dones;
    }

    std::vector<std::string> names;
    std::vector<Mode> modes;
    int dones = 0;

private:
    // Not public, so not taken for a handler.
    auto unrelated() -> void {}
};

TEST(Listener, SendsEachEventToTheFunctionOfTheSameName) {
    const auto& listener = wayland::listener<wl_output_listener, OutputEvents>;
    OutputEvents events;
    listener.name(&events, nullptr, "DP-1");
    listener.mode(&events, nullptr, WL_OUTPUT_MODE_CURRENT, 2560, 1440, 165'000);
    listener.done(&events, nullptr);

    EXPECT_EQ(events.names, std::vector<std::string>{"DP-1"});
    const std::vector<Mode> modes{
        {.flags = WL_OUTPUT_MODE_CURRENT, .width = 2560, .height = 1440, .refresh = 165'000},
    };
    EXPECT_EQ(events.modes, modes);
    EXPECT_EQ(events.dones, 1);
}

TEST(Listener, IgnoresEventsTheHandlerHasNoFunctionFor) {
    // libwayland calls an event's entry whenever the event arrives, so each
    // needs one, even if it does nothing.
    const auto& listener = wayland::listener<wl_output_listener, OutputEvents>;
    OutputEvents events;
    listener.geometry(
        &events,
        nullptr,
        0,
        0,
        600,
        340,
        WL_OUTPUT_SUBPIXEL_UNKNOWN,
        "Dell",
        "G2724D",
        0
    );
    listener.scale(&events, nullptr, 1);
    listener.description(&events, nullptr, "Dell G2724D");

    EXPECT_TRUE(events.names.empty());
    EXPECT_TRUE(events.modes.empty());
    EXPECT_EQ(events.dones, 0);
}

struct Misspelled {
    auto geometryy() -> void {}
};

struct Overloaded {
    auto done() -> void {}
    auto done(int) -> void {}
};

static_assert(wayland::check_handler<wl_output_listener, OutputEvents>().empty());
static_assert(
    wayland::check_handler<wl_output_listener, Misspelled>()
    == "Misspelled::geometryy matches no event of wl_output_listener"
);
static_assert(
    wayland::check_handler<wl_output_listener, Overloaded>() == "Overloaded::done is overloaded"
);

auto make_loop() -> event::Loop {
    auto loop = event::Loop::create();
    EXPECT_TRUE(loop.has_value());
    return std::move(*loop);
}

auto connect(test::Compositor& compositor) -> wayland::Connection {
    auto connection = wayland::Connection::connect_to_fd(compositor.take_client_fd());
    EXPECT_TRUE(connection.has_value());
    return std::move(*connection);
}

// Runs `body` while the compositor and the connection run, then stops them.
auto run_with(
    event::Loop& loop,
    test::Compositor& compositor,
    wayland::Connection& connection,
    event::Task<> body
) -> void {
    ex::inplace_stop_source stop;
    auto services = ex::write_env(
                        ex::when_all(compositor.run(), connection.run()),
                        ex::prop(ex::get_stop_token, stop.get_token())
                    )
                    | ex::upon_stopped([]() noexcept {});
    auto then_stop = std::move(body) | ex::then([&stop]() noexcept { stop.request_stop(); });
    const auto outcome = loop.run(ex::when_all(std::move(services), std::move(then_stop)));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_TRUE(outcome->has_value());
}

// Records what Outputs reports.
struct Seen {
    auto output_added(wayland::Output& output) -> void {
        added.emplace_back(output.name(), output.description());
    }

    auto output_removed(wayland::Output& output) -> void {
        removed.emplace_back(output.name());
    }

    std::vector<std::pair<std::string, std::string>> added;
    std::vector<std::string> removed;
};

using Added = std::vector<std::pair<std::string, std::string>>;

// Two roundtrips: one for the globals, which binds the outputs, and one
// for what the outputs then send.
auto settle(wayland::Connection& connection) -> event::Task<> {
    co_await connection.roundtrip();
    co_await connection.roundtrip();
}

// Adds an output once the first has been seen, then removes the first.
auto hotplug(
    wayland::Connection& connection,
    test::Compositor& compositor,
    std::uint32_t first
) -> event::Task<> {
    co_await settle(connection);
    compositor.add_output({.name = "HDMI-A-1"});
    co_await settle(connection);
    compositor.remove_output(first);
    // One roundtrip for the removal, one for the release it causes.
    co_await settle(connection);
}

// Removes an output once it has been seen. Sending release to an output
// before version 3 would be a protocol error, which would fail the run.
auto unplug(
    wayland::Connection& connection,
    test::Compositor& compositor,
    std::uint32_t output
) -> event::Task<> {
    co_await settle(connection);
    compositor.remove_output(output);
    co_await settle(connection);
}

auto hang_up(wayland::Connection& connection, test::Compositor& compositor) -> event::Task<> {
    co_await connection.roundtrip();
    compositor.disconnect();
}

// Fails the output once it has been seen; `id` is the output's object id.
auto fail_output(
    wayland::Connection& connection,
    test::Compositor& compositor,
    std::uint32_t& id
) -> event::Task<> {
    co_await settle(connection);
    id = compositor.fail_last_output(7);
}

auto stop_now() -> event::Task<> {
    co_await ex::just_stopped();
}

TEST(Outputs, AnnouncesEachOutputOnceItHasItsName) {
    auto loop = make_loop();
    test::Compositor compositor;
    compositor.add_output({.name = "DP-1", .description = "Dell G2724D"});
    compositor.add_output({.name = "HDMI-A-1", .description = "BenQ RL2455"});
    auto connection = connect(compositor);
    Seen seen;
    const wayland::Outputs outputs(connection, seen);

    run_with(loop, compositor, connection, settle(connection));
    const Added added{{"DP-1", "Dell G2724D"}, {"HDMI-A-1", "BenQ RL2455"}};
    EXPECT_EQ(seen.added, added);
}

TEST(Outputs, NamesOutputsBeforeVersion4ByRegistryNameAndSaysSoOnce) {
    auto loop = make_loop();
    test::Compositor compositor;
    // Version 3 sends `done`; version 1 doesn't.
    const auto three = compositor.add_output({.name = "DP-1", .version = 3});
    const auto one = compositor.add_output({.name = "DP-2", .version = 1});
    auto connection = connect(compositor);
    Seen seen;
    const log::Capture capture;
    const wayland::Outputs outputs(connection, seen);

    run_with(loop, compositor, connection, settle(connection));
    // In no particular order: version 1 has nothing to wait for.
    Added added{{std::format("output-{}", three), ""}, {std::format("output-{}", one), ""}};
    std::ranges::sort(added);
    std::ranges::sort(seen.added);
    EXPECT_EQ(seen.added, added);
    EXPECT_EQ(capture.records().size(), 1u);
}

TEST(Outputs, ReportsOutputsAddedAndRemovedLater) {
    auto loop = make_loop();
    test::Compositor compositor;
    const auto first = compositor.add_output({.name = "DP-1"});
    auto connection = connect(compositor);
    Seen seen;
    const wayland::Outputs outputs(connection, seen);

    run_with(loop, compositor, connection, hotplug(connection, compositor, first));
    const Added added{{"DP-1", ""}, {"HDMI-A-1", ""}};
    EXPECT_EQ(seen.added, added);
    EXPECT_EQ(seen.removed, std::vector<std::string>{"DP-1"});
    // wl_output.release, from version 3.
    EXPECT_EQ(compositor.released_outputs(), 1);
}

TEST(Outputs, DestroysOutputsBeforeVersion3WithoutARequest) {
    auto loop = make_loop();
    test::Compositor compositor;
    const auto old = compositor.add_output({.name = "DP-1", .version = 2});
    auto connection = connect(compositor);
    Seen seen;
    const wayland::Outputs outputs(connection, seen);

    run_with(loop, compositor, connection, unplug(connection, compositor, old));
    EXPECT_EQ(seen.removed.size(), 1u);
    EXPECT_EQ(compositor.released_outputs(), 0);
}

TEST(Outputs, HasTheGammaManagerOnlyIfTheCompositorDoes) {
    for (const bool advertised : {true, false}) {
        auto loop = make_loop();
        test::Compositor compositor;
        if (advertised) {
            compositor.add_gamma_manager();
        }
        auto connection = connect(compositor);
        Seen seen;
        const wayland::Outputs outputs(connection, seen);
        run_with(loop, compositor, connection, settle(connection));
        EXPECT_EQ(outputs.gamma_manager() != nullptr, advertised);
    }
}

TEST(Connection, RunFailsOnceTheCompositorHangsUp) {
    auto loop = make_loop();
    test::Compositor compositor;
    auto connection = connect(compositor);
    const auto outcome =
        loop.run(ex::when_all(compositor.run(), connection.run(), hang_up(connection, compositor)));
    ASSERT_FALSE(outcome.has_value());
    // libwayland reports the end of the stream as EPIPE.
    EXPECT_EQ(
        std::format("{}", outcome.error()),
        "lost the connection to the Wayland compositor: Broken pipe (EPIPE)"
    );
}

TEST(Connection, RunFailsWithTheCompositorsProtocolError) {
    auto loop = make_loop();
    test::Compositor compositor;
    compositor.add_output({.name = "DP-1"});
    auto connection = connect(compositor);
    Seen seen;
    const wayland::Outputs outputs(connection, seen);
    std::uint32_t id = 0;
    const auto outcome = loop.run(
        ex::when_all(compositor.run(), connection.run(), fail_output(connection, compositor, id))
    );
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(
        std::format("{}", outcome.error()),
        std::format("the Wayland compositor rejected a request: error 7 on wl_output@{}", id)
    );
}

TEST(Connection, RoundtripEndsWhenStopped) {
    auto loop = make_loop();
    test::Compositor compositor;
    auto connection = connect(compositor);
    // Nothing answers the roundtrip: neither side runs.
    const auto outcome = loop.run(ex::when_all(connection.roundtrip(), stop_now()));
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::nullopt);
}

TEST(Connection, ConnectFailsNamingTheDisplay) {
    std::array<char, 32> directory{"/tmp/mired-test-XXXXXX"};
    ASSERT_NE(mkdtemp(directory.data()), nullptr);
    const auto restore = [](const char* name, const char* value) {
        if (value != nullptr) {
            setenv(name, value, 1);
        } else {
            unsetenv(name);
        }
    };
    const std::array<std::pair<const char*, std::string>, 3> saved{{
        {"XDG_RUNTIME_DIR", std::getenv("XDG_RUNTIME_DIR") ? std::getenv("XDG_RUNTIME_DIR") : ""},
        {"WAYLAND_DISPLAY", std::getenv("WAYLAND_DISPLAY") ? std::getenv("WAYLAND_DISPLAY") : ""},
        {"WAYLAND_SOCKET", std::getenv("WAYLAND_SOCKET") ? std::getenv("WAYLAND_SOCKET") : ""},
    }};
    setenv("XDG_RUNTIME_DIR", directory.data(), 1);
    setenv("WAYLAND_DISPLAY", "mired-test-missing", 1);
    unsetenv("WAYLAND_SOCKET");

    const auto connection = wayland::Connection::connect();
    for (const auto& [name, value] : saved) {
        restore(name, value.empty() ? nullptr : value.c_str());
    }
    rmdir(directory.data());
    ASSERT_FALSE(connection.has_value());
    EXPECT_EQ(
        std::format("{}", connection.error()),
        "can't connect to Wayland display mired-test-missing: No such file or directory (ENOENT)"
    );
}

} // namespace
