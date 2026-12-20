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
import mired.test.private_bus;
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

struct [[=err::display("the reader has gone")]]
ReaderGone {};

// mired as ctl sees it, noting each change it's asked for.
class FakeMired final : public control::Interface {
public:
    std::uint32_t kelvin = 4000;
    std::uint32_t percent = 100;
    // The gamma.
    double level = 1;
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

    auto brightness() const -> std::uint32_t override {
        return percent;
    }

    auto set_brightness(std::uint32_t value) -> err::Result<void> override {
        return apply_brightness(value, -1);
    }

    auto apply_brightness(
        std::uint32_t value,
        std::int32_t duration_ms
    ) -> err::Result<void> override {
        changes.push_back(std::format("ApplyBrightness {} {}", value, duration_ms));
        percent = value;
        off = false;
        return {};
    }

    auto adjust_brightness(
        std::int32_t delta,
        std::int32_t duration_ms
    ) -> err::Result<std::uint32_t> override {
        changes.push_back(std::format("AdjustBrightness {} {}", delta, duration_ms));
        percent = static_cast<std::uint32_t>(static_cast<std::int32_t>(percent) + delta);
        off = false;
        return percent;
    }

    auto gamma() const -> double override {
        return level;
    }

    auto set_gamma(double value) -> err::Result<void> override {
        return apply_gamma(value, -1);
    }

    auto apply_gamma(double value, std::int32_t duration_ms) -> err::Result<void> override {
        changes.push_back(std::format("ApplyGamma {} {}", value, duration_ms));
        level = value;
        off = false;
        return {};
    }

    auto adjust_gamma(double factor, std::int32_t duration_ms) -> err::Result<double> override {
        changes.push_back(std::format("AdjustGamma {} {}", factor, duration_ms));
        level *= factor;
        off = false;
        return level;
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

// Runs each command line in turn on `bus`, noting what each printed.
auto run_each(
    std::vector<Args> commands,
    dbus::Bus& bus,
    dbus::Target target,
    std::vector<std::string>& outputs
) -> event::Task<> {
    for (const auto& args : commands) {
        std::string printed;
        const auto print = [&printed](std::string_view text) -> err::Result<void> {
            printed += text;
            return {};
        };
        auto done = co_await event::into_result(ctl::run(ctl_of(args), bus, target, print));
        if (!done) {
            co_yield ex::with_error(std::move(done).error());
        }
        outputs.push_back(std::move(printed));
    }
}

TEST(Ctl, EachCommandPrintsTheValueItLeaves) {
    World world;
    std::vector<std::string> outputs;
    const auto outcome = world.run(run_each(
        {
            {"temperature"},
            {"temperature", "3000"},
            {"temperature", "+500", "--transition", "0"},
            {"temperature", "-500"},
            {"brightness"},
            {"brightness", "70"},
            {"brightness", "-10", "--transition", "0"},
            {"gamma"},
            {"gamma", "1.1"},
            {"gamma", "x1.1", "--transition", "0"},
            {"gamma", "/1.1"},
            {"filter"},
            {"filter", "off", "--transition", "2s"},
            {"filter", "toggle"},
            {"filter", "on"},
            {"status"},
            {"status", "--json"},
        },
        world.daemon.bus(),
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
            "100\n",
            "70\n",
            "60\n",
            "1\n",
            "1.1\n",
            // 1.1 × 1.1 is 1.2100000000000002 in doubles: to 6 digits, 1.21.
            "1.21\n",
            "1.1\n",
            "on\n",
            "off\n",
            "on\n",
            "on\n",
            "filter       on\ntemperature  3000 K\nbrightness   60 %\ngamma        1.1\n",
            "{\"running\":true,\"filter\":true,\"temperature\":3000,\"brightness\":60,"
            "\"gamma\":1.1}\n",
        })
    );
    // -1 is mired's default duration. /1.1 multiplies by 1 / 1.1.
    EXPECT_EQ(
        world.mired.changes,
        (std::vector<std::string>{
            "ApplyTemperature 3000 -1",
            "AdjustTemperature 500 0",
            "AdjustTemperature -500 -1",
            "ApplyBrightness 70 -1",
            "AdjustBrightness -10 0",
            "ApplyGamma 1.1 -1",
            "AdjustGamma 1.1 0",
            "AdjustGamma 0.9090909090909091 -1",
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
        {
            {"temperature"},
            {"temperature", "3000"},
            {"brightness"},
            {"brightness", "+10"},
            {"gamma"},
            {"gamma", "/1.05"},
            {"filter"},
            {"filter", "toggle"},
            {"status"},
            {"status", "--json"},
        },
        world.daemon.bus(),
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
            {"AdjustBrightness", true},
            {"Get", false},
            {"AdjustGamma", true},
            {"Get", false},
            {"ToggleIdentity", true},
            // One reading, so its values are from the same moment.
            {"GetAll", false},
            {"GetAll", false},
        })
    );
}

auto run_failing(
    Args args,
    dbus::Bus& bus,
    dbus::Target target,
    std::optional<err::Error>& failure
) -> event::Task<> {
    const auto ignore = [](std::string_view) -> err::Result<void> {
        return {};
    };
    auto done = co_await event::into_result(ctl::run(ctl_of(args), bus, std::move(target), ignore));
    if (!done) {
        failure = std::move(done).error();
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

auto read_gammas(
    World& world,
    std::vector<std::string>& outputs,
    std::vector<err::Error>& failures
) -> event::Task<> {
    // Outside the range mired takes now, as a later mired might allow.
    world.mired.level = 20;
    co_await run_each(
        {{"gamma"}, {"status", "--json"}},
        world.daemon.bus(),
        at_the_client(),
        outputs
    );
    // `nan` and `inf` aren't numbers JSON can hold.
    for (const double level :
        {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()})
    {
        world.mired.level = level;
        for (const auto& args :
            std::initializer_list<Args>{
                {"gamma"},
                {"gamma", "x1.1"},
                {"status"},
                {"status", "--json"},
            })
        {
            std::optional<err::Error> failure;
            co_await run_failing(args, world.daemon.bus(), at_the_client(), failure);
            if (failure) {
                failures.push_back(std::move(*failure));
            }
        }
    }
}

TEST(Ctl, PrintsAnyFiniteGammaMiredGivesAndFailsOnTheRest) {
    World world;
    std::vector<std::string> outputs;
    std::vector<err::Error> failures;
    const auto outcome = world.run(read_gammas(world, outputs, failures));
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(
        outputs,
        (std::vector<std::string>{
            "20\n",
            "{\"running\":true,\"filter\":true,\"temperature\":4000,\"brightness\":100,"
            "\"gamma\":20}\n",
        })
    );
    ASSERT_EQ(failures.size(), 8u);
    for (const auto& failure : failures) {
        EXPECT_TRUE(failure.is<ctl::GammaNotFinite>()) << std::format("{}", failure);
    }
}

TEST(Ctl, FailsWhenItCantPrint) {
    World world;
    const auto gone = [](std::string_view) -> err::Result<void> {
        return err::fail(ReaderGone{});
    };
    std::optional<err::Error> failure;
    const auto status = [&]() -> event::Task<> {
        auto done = co_await event::into_result(
            ctl::run(ctl_of({"status"}), world.daemon.bus(), at_the_client(), gone)
        );
        if (!done) {
            failure = std::move(done).error();
        }
    };
    const auto outcome = world.run(status());
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    ASSERT_TRUE(failure.has_value());
    EXPECT_TRUE(failure->is<ReaderGone>()) << std::format("{}", *failure);
}

auto without_mired(
    World& world,
    std::optional<err::Error>& read,
    std::optional<err::Error>& change,
    std::vector<std::string>& json
) -> event::Task<> {
    co_await run_failing({"status"}, world.bus, ctl::mired(), read);
    co_await run_failing({"temperature", "3000"}, world.bus, ctl::mired(), change);
    co_await run_each({{"status", "--json"}}, world.bus, ctl::mired(), json);
}

TEST(Ctl, WithoutMiredReadsSayItIsntRunningAndChangesThatItCantStart) {
    World world;
    // Calls from the client, to a bus that has no mired.
    world.daemon.absent(control::bus_name);
    std::optional<err::Error> read;
    std::optional<err::Error> change;
    std::vector<std::string> json;
    const auto outcome = world.run(without_mired(world, read, change, json));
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
    // As JSON, that's the answer, not a failure.
    EXPECT_EQ(json, (std::vector<std::string>{"{\"running\":false}\n"}));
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
            {{"brightness", "--transition", "2s"}, "brightness"},
            {{"gamma", "--transition", "2s"}, "gamma"},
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

// Watch, on a real bus.

// Waits until `done`, looking every few milliseconds, failing the test if
// 10 s pass first.
auto until(std::function<bool()> done) -> event::Task<> {
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done() && std::chrono::steady_clock::now() < give_up) {
        co_await event::sleep_until(
            std::chrono::steady_clock::now() + std::chrono::milliseconds(2)
        );
    }
    if (!done()) {
        ADD_FAILURE() << "gave up waiting";
    }
}

// Runs `task`, then stops `end`.
auto then_end(event::Task<> task, ex::inplace_stop_source& end) -> event::Task<> {
    if (auto done = co_await event::into_result(std::move(task)); !done) {
        co_yield ex::with_error(std::move(done).error());
    }
    end.request_stop();
}

// What mired does while watch watches, each step once watch has printed
// the line before it.
auto change_the_look(
    dbus::Bus& bus,
    FakeMired& mired,
    const std::vector<std::string>& lines
) -> event::Task<> {
    co_await bus.request_name(control::bus_name);
    co_await until([&] { return lines.size() >= 2; });
    // Announced as the loop is about to wait.
    mired.kelvin = 3000;
    co_await until([&] { return lines.size() >= 3; });
    // Four at once: one signal.
    mired.kelvin = 5000;
    mired.percent = 60;
    mired.level = 1.1 * 1.1;
    mired.off = true;
    co_await until([&] { return lines.size() >= 4; });
    // 1.1 × 1.1 is 1.2100000000000002 in doubles, which printed as 1.21
    // already: only the temperature changes.
    mired.level = 1.21;
    mired.kelvin = 4500;
    co_await until([&] { return lines.size() >= 5; });
}

auto come_and_go(
    const test::PrivateBus& private_bus,
    const std::vector<std::string>& lines
) -> event::Task<> {
    co_await until([&] { return lines.size() >= 1; });
    {
        auto bus = dbus::Bus::connect(private_bus.address());
        if (!bus) {
            co_yield ex::with_error(std::move(bus).error());
        }
        FakeMired mired;
        auto object = dbus::Object<control::Interface>::add(*bus, control::object_path, mired);
        if (!object) {
            co_yield ex::with_error(std::move(object).error());
        }
        ex::inplace_stop_source end;
        auto ran = co_await event::into_result(
            ex::when_all(
                event::until_ended(bus->run(), end),
                then_end(change_the_look(*bus, mired, lines), end)
            )
        );
        if (!ran) {
            co_yield ex::with_error(std::move(ran).error());
        }
    }
    // Its connection closed: mired is gone.
    co_await until([&] { return lines.size() >= 6; });
}

TEST(Watch, FollowsTheLookAsItChangesAndAsMiredComesAndGoes) {
    auto private_bus = test::PrivateBus::start();
    ASSERT_TRUE(private_bus.has_value()) << private_bus.error();
    auto loop = make_loop();
    auto bus = dbus::Bus::connect(private_bus->address());
    ASSERT_TRUE(bus.has_value()) << std::format("{}", bus.error());
    std::vector<std::string> lines;
    const auto print = [&lines](std::string_view line) -> err::Result<void> {
        lines.emplace_back(line);
        return {};
    };
    const auto outcome = test::run_with(
        loop,
        come_and_go(*private_bus, lines),
        bus->run(),
        ctl::run(ctl_of({"watch"}), *bus, ctl::mired(), print)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(
        lines,
        (std::vector<std::string>{
            "{\"running\":false,\"changed\":[\"running\"]}\n",
            "{\"running\":true,\"filter\":true,\"temperature\":4000,\"brightness\":100,\"gamma\":1,"
            "\"changed\":[\"running\",\"filter\",\"temperature\",\"brightness\",\"gamma\"]}\n",
            "{\"running\":true,\"filter\":true,\"temperature\":3000,\"brightness\":100,\"gamma\":1,"
            "\"changed\":[\"temperature\"]}\n",
            "{\"running\":true,\"filter\":false,\"temperature\":5000,\"brightness\":60,"
            "\"gamma\":1.21,\"changed\":[\"filter\",\"temperature\",\"brightness\",\"gamma\"]}\n",
            "{\"running\":true,\"filter\":false,\"temperature\":4500,\"brightness\":60,"
            "\"gamma\":1.21,\"changed\":[\"temperature\"]}\n",
            "{\"running\":false,\"changed\":[\"running\"]}\n",
        })
    );
}

// mired leaves and comes back twice before watch hears of it: the first
// owner leaves, a passing one takes the name and leaves, and the last takes
// it. The calls block, so watch only reads again once the last has the name,
// with all four changes waiting behind the reading.
auto pass_through(
    dbus::Bus& first,
    dbus::Bus& passing,
    dbus::Bus& last,
    FakeMired& last_mired,
    const std::vector<std::string>& lines
) -> event::Task<> {
    co_await until([&] { return lines.size() >= 1; });
    co_await first.request_name(control::bus_name);
    co_await until([&] { return lines.size() >= 2; });
    EXPECT_GE(sd_bus_release_name(first.get(), control::bus_name), 0);
    EXPECT_GE(sd_bus_request_name(passing.get(), control::bus_name, 0), 0);
    EXPECT_GE(sd_bus_release_name(passing.get(), control::bus_name), 0);
    EXPECT_GE(sd_bus_request_name(last.get(), control::bus_name, 0), 0);
    co_await until([&] { return lines.size() >= 4; });
    // A change after the four, so the test ends once watch has heard them.
    last_mired.kelvin = 5000;
    co_await until([&] { return lines.back().contains("5000"); });
}

TEST(Watch, PassesOverOwnersThatLeftBeforeItsReading) {
    auto private_bus = test::PrivateBus::start();
    ASSERT_TRUE(private_bus.has_value()) << private_bus.error();
    auto loop = make_loop();
    auto bus = dbus::Bus::connect(private_bus->address());
    auto first = dbus::Bus::connect(private_bus->address());
    auto passing = dbus::Bus::connect(private_bus->address());
    auto last = dbus::Bus::connect(private_bus->address());
    ASSERT_TRUE(bus && first && passing && last);
    FakeMired first_mired;
    FakeMired last_mired;
    last_mired.kelvin = 3000;
    auto first_object =
        dbus::Object<control::Interface>::add(*first, control::object_path, first_mired);
    auto last_object =
        dbus::Object<control::Interface>::add(*last, control::object_path, last_mired);
    ASSERT_TRUE(first_object && last_object);
    std::vector<std::string> lines;
    const auto print = [&lines](std::string_view line) -> err::Result<void> {
        lines.emplace_back(line);
        return {};
    };
    const auto outcome = test::run_with(
        loop,
        pass_through(*first, *passing, *last, last_mired, lines),
        bus->run(),
        first->run(),
        last->run(),
        ctl::run(ctl_of({"watch"}), *bus, ctl::mired(), print)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // The first owner's leaving, then the last owner's reading; the passing
    // owner's changes, and the last's coming, were before that reading.
    EXPECT_EQ(
        lines,
        (std::vector<std::string>{
            "{\"running\":false,\"changed\":[\"running\"]}\n",
            "{\"running\":true,\"filter\":true,\"temperature\":4000,\"brightness\":100,\"gamma\":1,"
            "\"changed\":[\"running\",\"filter\",\"temperature\",\"brightness\",\"gamma\"]}\n",
            "{\"running\":false,\"changed\":[\"running\"]}\n",
            "{\"running\":true,\"filter\":true,\"temperature\":3000,\"brightness\":100,\"gamma\":1,"
            "\"changed\":[\"running\",\"filter\",\"temperature\",\"brightness\",\"gamma\"]}\n",
            "{\"running\":true,\"filter\":true,\"temperature\":5000,\"brightness\":100,\"gamma\":1,"
            "\"changed\":[\"temperature\"]}\n",
        })
    );
}

// Takes method calls without answering them, noting that one came.
auto swallow(sd_bus_message* message, void* userdata, sd_bus_error*) -> int {
    if (sd_bus_message_is_method_call(message, nullptr, nullptr) <= 0) {
        return 0;
    }
    *static_cast<bool*>(userdata) = true;
    return 1;
}

// The mired on `leaving` leaves once it has been called, without answering.
auto leave_unanswered(
    std::optional<dbus::Bus>& leaving,
    const bool& called,
    const std::vector<std::string>& lines
) -> event::Task<> {
    // Nothing else runs its connection.
    co_await until([&] {
        while (sd_bus_process(leaving->get(), nullptr) > 0) {
        }
        return called;
    });
    leaving.reset();
    co_await until([&] { return !lines.empty(); });
}

TEST(Watch, AsksAgainWhenMiredLeavesBeforeAnswering) {
    auto private_bus = test::PrivateBus::start();
    ASSERT_TRUE(private_bus.has_value()) << private_bus.error();
    auto loop = make_loop();
    auto bus = dbus::Bus::connect(private_bus->address());
    auto connected = dbus::Bus::connect(private_bus->address());
    ASSERT_TRUE(bus && connected);
    std::optional<dbus::Bus> leaving = std::move(*connected);
    bool called = false;
    ASSERT_GE(sd_bus_add_filter(leaving->get(), nullptr, &swallow, &called), 0);
    ASSERT_GE(sd_bus_request_name(leaving->get(), control::bus_name, 0), 0);
    std::vector<std::string> lines;
    const auto print = [&lines](std::string_view line) -> err::Result<void> {
        lines.emplace_back(line);
        return {};
    };
    const auto outcome = test::run_with(
        loop,
        leave_unanswered(leaving, called, lines),
        bus->run(),
        ctl::run(ctl_of({"watch"}), *bus, ctl::mired(), print)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    // Asked again, the bus says nothing owns the name.
    EXPECT_EQ(lines, (std::vector<std::string>{"{\"running\":false,\"changed\":[\"running\"]}\n"}));
}

// Runs watch until it fails, keeping why in `failure`.
auto watch_until_failure(
    dbus::Bus& bus,
    std::function_ref<err::Result<void>(std::string_view)> print,
    std::optional<err::Error>& failure
) -> event::Task<> {
    auto done = co_await event::into_result(ctl::run(ctl_of({"watch"}), bus, ctl::mired(), print));
    if (!done) {
        failure = std::move(done).error();
    }
}

// mired comes once watch has printed its first line.
auto come_after_first(
    dbus::Bus& bus,
    const std::vector<std::string>& lines,
    const std::optional<err::Error>& failure
) -> event::Task<> {
    co_await until([&] { return lines.size() >= 1; });
    co_await bus.request_name(control::bus_name);
    co_await until([&] { return failure.has_value(); });
}

TEST(Watch, EndsWhenItCantPrint) {
    auto private_bus = test::PrivateBus::start();
    ASSERT_TRUE(private_bus.has_value()) << private_bus.error();
    auto loop = make_loop();
    auto bus = dbus::Bus::connect(private_bus->address());
    auto mired_bus = dbus::Bus::connect(private_bus->address());
    ASSERT_TRUE(bus && mired_bus);
    FakeMired mired;
    auto object = dbus::Object<control::Interface>::add(*mired_bus, control::object_path, mired);
    ASSERT_TRUE(object.has_value());
    std::vector<std::string> lines;
    // Fails from the second line on, as once a status bar has closed the pipe.
    const auto print = [&lines](std::string_view line) -> err::Result<void> {
        if (!lines.empty()) {
            return err::fail(ReaderGone{});
        }
        lines.emplace_back(line);
        return {};
    };
    std::optional<err::Error> failure;
    const auto outcome = test::run_with(
        loop,
        come_after_first(*mired_bus, lines, failure),
        bus->run(),
        mired_bus->run(),
        watch_until_failure(*bus, print, failure)
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    ASSERT_TRUE(failure.has_value());
    EXPECT_TRUE(failure->is<ReaderGone>()) << std::format("{}", *failure);
    EXPECT_EQ(lines, (std::vector<std::string>{"{\"running\":false,\"changed\":[\"running\"]}\n"}));
}

TEST(TemperatureChange, IsATemperatureOrASignedMove) {
    EXPECT_EQ(
        ctl::parse_temperature_change("4000"),
        ctl::TemperatureChange(color::Temperature(4000))
    );
    EXPECT_EQ(ctl::parse_temperature_change("+500"), ctl::TemperatureChange(ctl::By{.delta = 500}));
    EXPECT_EQ(
        ctl::parse_temperature_change("-500"),
        ctl::TemperatureChange(ctl::By{.delta = -500})
    );
    for (const auto* text : {"", "+", "-", "4000K", "++5", "-+5", " 4000", "warm", "99999999999"}) {
        const auto parsed = ctl::parse_temperature_change(text);
        ASSERT_FALSE(parsed.has_value()) << text;
        EXPECT_TRUE(parsed.error().is<ctl::ExpectedTemperatureChange>()) << text;
    }
    // Out of range, as the daemon's --temperature says.
    const auto hot = ctl::parse_temperature_change("30000");
    ASSERT_FALSE(hot.has_value());
    EXPECT_TRUE(hot.error().is<color::TemperatureOutOfRange>()) << std::format("{}", hot.error());
}

TEST(BrightnessChange, IsABrightnessOrASignedMove) {
    EXPECT_EQ(ctl::parse_brightness_change("70"), ctl::BrightnessChange(color::Brightness(70)));
    EXPECT_EQ(ctl::parse_brightness_change("+10"), ctl::BrightnessChange(ctl::By{.delta = 10}));
    EXPECT_EQ(ctl::parse_brightness_change("-10"), ctl::BrightnessChange(ctl::By{.delta = -10}));
    // Plain numbers: brightness is a percentage already.
    for (const auto* text : {"70%", "-10%", "0.5"}) {
        const auto parsed = ctl::parse_brightness_change(text);
        ASSERT_FALSE(parsed.has_value()) << text;
        EXPECT_TRUE(parsed.error().is<ctl::ExpectedBrightnessChange>()) << text;
    }
    const auto dark = ctl::parse_brightness_change("4");
    ASSERT_FALSE(dark.has_value());
    EXPECT_TRUE(dark.error().is<color::BrightnessOutOfRange>()) << std::format("{}", dark.error());
}

TEST(GammaChange, IsAGammaOrAFactor) {
    EXPECT_EQ(ctl::parse_gamma_change("1.5"), ctl::GammaChange(color::Gamma(1.5)));
    EXPECT_EQ(ctl::parse_gamma_change("2"), ctl::GammaChange(color::Gamma(2)));
    EXPECT_EQ(ctl::parse_gamma_change("x1.1"), ctl::GammaChange(ctl::Times{.factor = 1.1}));
    EXPECT_EQ(ctl::parse_gamma_change("x0.5"), ctl::GammaChange(ctl::Times{.factor = 0.5}));
    EXPECT_EQ(ctl::parse_gamma_change("/2"), ctl::GammaChange(ctl::Times{.factor = 0.5}));
    // A factor is written as a gamma is, right after its `x` or `/`. `*`
    // isn't taken for `x`: shells expand it.
    for (const auto* text : {"x", "/", "x.5", "/1e1", "x 2", "1.1x", "*1.1", "+0.1", "+10%", ""}) {
        const auto parsed = ctl::parse_gamma_change(text);
        ASSERT_FALSE(parsed.has_value()) << text;
        EXPECT_TRUE(parsed.error().is<ctl::ExpectedGammaChange>()) << text;
    }
    for (const auto* text : {"x0", "/0", "x-1"}) {
        const auto parsed = ctl::parse_gamma_change(text);
        ASSERT_FALSE(parsed.has_value()) << text;
        EXPECT_TRUE(parsed.error().is<color::InvalidGammaFactor>()) << text;
    }
    const auto flat = ctl::parse_gamma_change("0.05");
    ASSERT_FALSE(flat.has_value());
    EXPECT_TRUE(flat.error().is<color::GammaOutOfRange>()) << std::format("{}", flat.error());
}

} // namespace
