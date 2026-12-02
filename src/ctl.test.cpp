// GoogleTest's header has to come before `import std;` in the same file.
#include <gtest/gtest.h>

#include "dbus/sd-bus.h"

import std;
import mired.cli;
import mired.color;
import mired.control;
import mired.ctl;
import mired.dbus;
import mired.err;
import mired.event;
import mired.test.bus;
import mired.test.run;

namespace {

namespace cli = mired::cli;
namespace color = mired::color;
namespace control = mired::control;
namespace ctl = mired::ctl;
namespace dbus = mired::dbus;
namespace err = mired::err;
namespace event = mired::event;
namespace ex = mired::ex;
namespace test = mired::test;

struct [[=err::display("refused for the test")]]
Refusal {};

// mired as ctl sees it, noting each change it's asked for.
class FakeMired final : public control::Interface {
public:
    std::uint32_t kelvin = 4000;
    bool off = false;
    std::vector<std::string> changes;

    auto temperature() const -> std::uint32_t override {
        return kelvin;
    }

    auto set_temperature(std::uint32_t value) -> err::Result<void> override {
        return apply_temperature(value, -1);
    }

    auto identity() const -> bool override {
        return off;
    }

    auto set_identity(bool value) -> err::Result<void> override {
        return apply_identity(value, -1);
    }

    auto apply_temperature(
        std::uint32_t value,
        std::int32_t duration_ms
    ) -> err::Result<void> override {
        changes.push_back(std::format("ApplyTemperature {} {}", value, duration_ms));
        kelvin = value;
        off = false;
        return {};
    }

    auto apply_identity(bool identity, std::int32_t duration_ms) -> err::Result<void> override {
        changes.push_back(std::format("ApplyIdentity {} {}", identity, duration_ms));
        off = identity;
        return {};
    }

    auto toggle_identity(std::int32_t duration_ms) -> err::Result<bool> override {
        changes.push_back(std::format("ToggleIdentity {}", duration_ms));
        off = !off;
        return off;
    }

    // Refuses a move of 999 K.
    auto adjust_temperature(
        std::int32_t delta,
        std::int32_t duration_ms
    ) -> err::Result<std::uint32_t> override {
        if (delta == 999) {
            return err::fail(Refusal{});
        }
        changes.push_back(std::format("AdjustTemperature {} {}", delta, duration_ms));
        kelvin = static_cast<std::uint32_t>(static_cast<std::int32_t>(kelvin) + delta);
        off = false;
        return kelvin;
    }
};

// A method call mired received: its member, and whether it may start mired.
struct Received {
    std::string member;
    bool start;
};

auto record(sd_bus_message* message, void* userdata, sd_bus_error*) -> int {
    if (sd_bus_message_is_method_call(message, nullptr, nullptr) > 0) {
        static_cast<std::vector<Received>*>(userdata)->push_back(
            {
                .member = sd_bus_message_get_member(message),
                .start = sd_bus_message_get_auto_start(message) > 0,
            }
        );
    }
    // Handled by the object.
    return 0;
}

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

struct UnrefSlot {
    auto operator()(sd_bus_slot* slot) const noexcept -> void {
        sd_bus_slot_unref(slot);
    }
};

// A FakeMired on a client of a fake bus daemon, whose end ctl calls it
// from.
struct World {
    event::Loop loop = make_loop();
    test::BusDaemon daemon;
    dbus::Bus bus = connect(daemon);
    FakeMired mired;
    std::vector<Received> received;
    std::unique_ptr<sd_bus_slot, UnrefSlot> filter = [this] {
        sd_bus_slot* slot = nullptr;
        EXPECT_GE(sd_bus_add_filter(bus.get(), &slot, &record, &received), 0);
        return std::unique_ptr<sd_bus_slot, UnrefSlot>(slot);
    }();
    std::optional<dbus::Object<control::Interface>> object = [this] {
        auto added = dbus::Object<control::Interface>::add(bus, control::object_path, mired);
        EXPECT_TRUE(added.has_value());
        return added ? std::optional(std::move(*added)) : std::nullopt;
    }();

    auto run(event::Task<> body) -> err::Result<std::optional<std::monostate>> {
        return test::run_with(loop, once_connected(std::move(body)), daemon.run(), bus.run());
    }

    // Runs `body` once the client has said Hello, as before the daemon can
    // call it.
    auto once_connected(event::Task<> body) -> event::Task<> {
        auto ping = dbus::method_call(bus.get(), nullptr, "/test", "test.Peer", "Ping");
        EXPECT_TRUE(ping.has_value());
        auto pinged = co_await event::into_result(dbus::call(std::move(*ping)));
        if (!pinged) {
            co_yield ex::with_error(std::move(pinged).error());
        }
        auto outcome = co_await event::into_result(std::move(body));
        if (!outcome) {
            co_yield ex::with_error(std::move(outcome).error());
        }
    }
};

// mired at the far end of the fake daemon's connection.
auto at_the_client() -> dbus::Target {
    return {.destination = test::BusDaemon::client_name, .path = control::object_path};
}

auto ctl_of(std::initializer_list<std::string_view> args) -> ctl::Ctl {
    const auto parsed = cli::parse<ctl::Ctl>("mired ctl", std::span(args.begin(), args.size()));
    EXPECT_TRUE(parsed.has_value()) << std::format("{}", parsed.error());
    return parsed ? parsed->options : ctl::Ctl{};
}

using Args = std::initializer_list<std::string_view>;

// Runs each command line in turn from the daemon's end, noting outputs.
auto run_each(
    World& world,
    std::vector<Args> commands,
    dbus::Target target,
    std::vector<std::string>& outputs
) -> event::Task<> {
    for (const auto& args : commands) {
        auto output =
            co_await event::into_result(ctl::run(ctl_of(args), world.daemon.bus(), target));
        if (!output) {
            co_yield ex::with_error(std::move(output).error());
        }
        outputs.push_back(std::move(*output));
    }
}

TEST(Ctl, EachCommandPrintsTheValueItLeaves) {
    World world;
    std::vector<std::string> outputs;
    const auto outcome = world.run(run_each(
        world,
        {
            {"temperature"},
            {"temperature", "3000"},
            {"temperature", "+500", "--transition", "0"},
            {"temperature", "-500"},
            {"filter"},
            {"filter", "off", "--transition", "2s"},
            {"filter", "toggle"},
            {"filter", "on"},
            {"status"},
        },
        at_the_client(),
        outputs
    ));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(
        outputs,
        (std::vector<std::string>{
            "4000\n",
            "3000\n",
            "3500\n",
            "3000\n",
            "on\n",
            "off\n",
            "on\n",
            "on\n",
            "filter       on\ntemperature  3000 K\n",
        })
    );
    // -1 is mired's default duration.
    EXPECT_EQ(
        world.mired.changes,
        (std::vector<std::string>{
            "ApplyTemperature 3000 -1",
            "AdjustTemperature 500 0",
            "AdjustTemperature -500 -1",
            "ApplyIdentity true 2000",
            "ToggleIdentity -1",
            "ApplyIdentity false -1",
        })
    );
}

TEST(Ctl, ChangesMayStartMiredButReadsDont) {
    World world;
    std::vector<std::string> outputs;
    const auto outcome = world.run(run_each(
        world,
        {{"temperature"}, {"temperature", "3000"}, {"filter"}, {"filter", "toggle"}, {"status"}},
        at_the_client(),
        outputs
    ));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // What ctl asks for, whatever the target says.
    std::vector<std::pair<std::string, bool>> calls;
    for (const auto& call : world.received) {
        calls.emplace_back(call.member, call.start);
    }
    EXPECT_EQ(
        calls,
        (std::vector<std::pair<std::string, bool>>{
            {"Get", false},
            {"ApplyTemperature", true},
            {"Get", false},
            {"ToggleIdentity", true},
            {"Get", false},
            {"Get", false},
        })
    );
}

auto run_failing(
    Args args,
    dbus::Bus& bus,
    dbus::Target target,
    std::optional<err::Error>& failure
) -> event::Task<> {
    auto output = co_await event::into_result(ctl::run(ctl_of(args), bus, std::move(target)));
    if (!output) {
        failure = std::move(output).error();
    }
}

TEST(Ctl, ARefusalShowsOnlyMiredsMessage) {
    World world;
    std::optional<err::Error> failure;
    const auto outcome = world.run(
        run_failing({"temperature", "+999"}, world.daemon.bus(), at_the_client(), failure)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    ASSERT_TRUE(failure.has_value());
    EXPECT_TRUE(failure->is<ctl::Refused>()) << std::format("{}", *failure);
    EXPECT_EQ(std::format("{}", *failure), "refused for the test");
}

TEST(Ctl, WithoutMiredReadsSayItIsntRunningAndChangesThatItCantStart) {
    World world;
    // Calls from the client, to a bus that has no mired.
    world.daemon.absent(control::bus_name);
    std::optional<err::Error> read;
    std::optional<err::Error> change;
    const auto both = [&]() -> event::Task<> {
        co_await run_failing({"status"}, world.bus, ctl::mired(), read);
        co_await run_failing({"temperature", "3000"}, world.bus, ctl::mired(), change);
    };
    const auto outcome = world.run(both());
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    ASSERT_TRUE(read.has_value());
    EXPECT_TRUE(read->is<ctl::NotRunning>()) << std::format("{}", *read);
    EXPECT_EQ(std::format("{}", *read), "mired isn't running");
    ASSERT_TRUE(change.has_value());
    EXPECT_EQ(
        std::format("{}", *change),
        "mired isn't running, and D-Bus can't start it: The name io.github.sarowish.Mired1 was "
        "not provided by any .service files"
    );
}

TEST(Ctl, WhenStartingMiredFailsAChangeSaysWhy) {
    World world;
    // dbus-broker's answer then is the one a read gets when mired isn't
    // running, with the reason.
    world.daemon.absent(control::bus_name, test::Activation::failing);
    std::optional<err::Error> change;
    const auto outcome =
        world.run(run_failing({"filter", "toggle"}, world.bus, ctl::mired(), change));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    ASSERT_TRUE(change.has_value());
    EXPECT_TRUE(change->is<ctl::CantStart>()) << std::format("{}", *change);
    EXPECT_EQ(
        std::format("{}", *change),
        "mired isn't running, and D-Bus can't start it: Could not activate remote peer "
        "'io.github.sarowish.Mired1': startup job failed"
    );
}

TEST(Check, RejectsATransitionWithoutAChange) {
    for (const auto& [args, command] :
        std::initializer_list<std::pair<Args, std::string_view>>{
            {{"temperature", "--transition", "2s"}, "temperature"},
            {{"filter", "--transition", "2s"}, "filter"},
        })
    {
        const auto checked = ctl::check(ctl_of(args));
        ASSERT_FALSE(checked.has_value()) << command;
        const auto* misuse = checked.error().as<ctl::TransitionWithoutChange>();
        ASSERT_NE(misuse, nullptr) << std::format("{}", checked.error());
        EXPECT_EQ(misuse->command, command);
    }
    for (const auto& args :
        std::initializer_list<Args>{
            {"temperature", "4000", "--transition", "2s"},
            {"filter", "toggle", "--transition", "0"},
            {"temperature"},
            {"status"},
        })
    {
        const auto checked = ctl::check(ctl_of(args));
        EXPECT_TRUE(checked.has_value()) << std::format("{}", checked.error());
    }
}

TEST(TemperatureChange, IsATemperatureOrASignedMove) {
    EXPECT_EQ(ctl::parse_change("4000"), ctl::TemperatureChange(color::Temperature(4000)));
    EXPECT_EQ(ctl::parse_change("+500"), ctl::TemperatureChange(ctl::By{.kelvin = 500}));
    EXPECT_EQ(ctl::parse_change("-500"), ctl::TemperatureChange(ctl::By{.kelvin = -500}));
    for (const auto* text : {"", "+", "-", "4000K", "++5", "-+5", " 4000", "warm", "99999999999"}) {
        const auto parsed = ctl::parse_change(text);
        ASSERT_FALSE(parsed.has_value()) << text;
        EXPECT_TRUE(parsed.error().is<ctl::ExpectedChange>()) << text;
    }
    // Out of range, as the daemon's --temperature says.
    const auto hot = ctl::parse_change("30000");
    ASSERT_FALSE(hot.has_value());
    EXPECT_TRUE(hot.error().is<color::TemperatureOutOfRange>()) << std::format("{}", hot.error());
}

} // namespace
