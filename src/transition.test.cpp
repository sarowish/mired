// GoogleTest's header has to come before `import std;` in the same file.
#include <gtest/gtest.h>

import std;
import mired.backend;
import mired.color;
import mired.event;
import mired.test.run;
import mired.transition;

namespace {

namespace backend = mired::backend;
namespace color = mired::color;
namespace event = mired::event;
namespace test = mired::test;
namespace transition = mired::transition;

using namespace std::chrono_literals;
using transition::Clock;

auto look(std::uint32_t kelvin, std::uint32_t percent = 100, double gamma = 1) -> backend::Look {
    return {
        .identity = false,
        .temperature = *color::Temperature::from_kelvin(kelvin),
        .brightness = *color::Brightness::from_percent(percent),
        .gamma = *color::Gamma::from_value(gamma),
    };
}

auto kelvin(const backend::Look& look) -> std::uint32_t {
    return look.temperature.kelvin();
}

TEST(Ease, StartsAndStopsGently) {
    // t²(3 − 2t): a quarter of the time in, 5/32 of the way; halfway,
    // halfway; symmetric about it.
    EXPECT_EQ(transition::ease(0), 0);
    EXPECT_EQ(transition::ease(0.25), 0.15625);
    EXPECT_EQ(transition::ease(0.5), 0.5);
    EXPECT_EQ(transition::ease(0.75), 0.84375);
    EXPECT_EQ(transition::ease(1), 1);
}

TEST(Transition, GoesFromItsStartToItsTargetEasedAndInMired) {
    const auto start = Clock::now();
    const transition::Transition moving(look(2500), look(6500), start, 1000ms);
    EXPECT_EQ(moving.at(start), look(2500));
    // 5/32 of the way from 400 mired to 153.85: 361.54 mired, 2766.0 K.
    EXPECT_EQ(moving.at(start + 250ms), look(2766));
    // Halfway: 276.92 mired, 3611.1 K.
    EXPECT_EQ(moving.at(start + 500ms), look(3611));
    EXPECT_EQ(moving.at(start + 1000ms), look(6500));
    EXPECT_EQ(moving.at(start + 2000ms), look(6500));
}

TEST(Transition, MixesBrightnessEasedAndInLightness) {
    const auto start = Clock::now();
    const transition::Transition dimming(look(6500, 100), look(6500, 50), start, 1000ms);
    // 5/32 of the way from L* 100 to 50: 92.19.
    EXPECT_EQ(dimming.at(start + 250ms), look(6500, 92));
    // Halfway: 75.
    EXPECT_EQ(dimming.at(start + 500ms), look(6500, 75));
    EXPECT_EQ(dimming.at(start + 1000ms), look(6500, 50));
}

TEST(Transition, MixesGammaEasedAndInLogGamma) {
    const auto start = Clock::now();
    const transition::Transition lifting(look(6500), look(6500, 100, 4), start, 1000ms);
    // 5/32 of the way from ln 1 to ln 4: 4^(5/32) = 1.241858.
    EXPECT_NEAR(lifting.at(start + 250ms).gamma.value(), 1.241858, 1e-6);
    // Halfway: 2.
    EXPECT_NEAR(lifting.at(start + 500ms).gamma.value(), 2, 1e-12);
    EXPECT_EQ(lifting.at(start + 1000ms), look(6500, 100, 4));
}

TEST(Transition, HoldsTheOutputsUntilItReachesIdentity) {
    const auto start = Clock::now();
    const transition::Transition leaving(backend::Look{}, look(3400), start, 1000ms);
    // Identity is shown as the display's own white, held from the start.
    EXPECT_EQ(leaving.at(start), look(6500));

    const transition::Transition returning(look(3400), backend::Look{}, start, 1000ms);
    EXPECT_FALSE(returning.at(start + 999ms).identity);
    EXPECT_EQ(returning.at(start + 1000ms), backend::Look{});
}

TEST(Transition, WithNoDurationIsAtItsTargetAtOnce) {
    const auto start = Clock::now();
    const transition::Transition instant(look(6500), look(2500), start, 0ms);
    EXPECT_EQ(instant.at(start), look(2500));
}

TEST(Transition, IsWorthSendingOnceTheColourHasMovedAStep) {
    const auto start = Clock::now();
    const transition::Transition moving(look(2500), look(6500), start, 1000ms);
    // 100 of its 246.15 mired is 40.625% of the way, which smoothstep
    // reaches where t²(3 − 2t) = 0.40625: t = 0.43717, 437.2 ms in.
    // Rounding to whole kelvins and a millisecond's precision may add a
    // little.
    const auto worth = moving.worth_sending(look(2500), {.mired = 100}, start);
    EXPECT_GE(worth, start + 437ms);
    EXPECT_LE(worth, start + 439ms);
    // Never before `from`.
    EXPECT_EQ(moving.worth_sending(look(2500), {.mired = 100}, start + 500ms), start + 500ms);
}

TEST(Transition, IsWorthSendingOnceTheBrightnessHasMovedAStep) {
    const auto start = Clock::now();
    // The temperature stays put; only the brightness can make a frame.
    const transition::Transition dimming(look(4000, 100), look(4000, 50), start, 1000ms);
    // Frames are in whole L*, so the frame is 10 from 100 once the mix is
    // below 90.5: 0.19 of the way, which smoothstep reaches where
    // t²(3 − 2t) = 0.19: t = 0.27895, 279 ms in.
    const auto worth = dimming.worth_sending(look(4000, 100), {.lightness = 10}, start);
    EXPECT_GE(worth, start + 278ms);
    EXPECT_LE(worth, start + 280ms);
}

TEST(Transition, IsWorthSendingOnceTheGammaHasMovedAStep) {
    const auto start = Clock::now();
    // Only the gamma moves: 0.5 of ln 4 = 1.3863 is 0.36067 of the way,
    // which smoothstep reaches where t²(3 − 2t) = 0.36067: t = 0.40601,
    // 406.0 ms in.
    const transition::Transition lifting(look(4000), look(4000, 100, 4), start, 1000ms);
    const auto worth = lifting.worth_sending(look(4000), {.log_gamma = 0.5}, start);
    EXPECT_GE(worth, start + 406ms);
    EXPECT_LE(worth, start + 407ms);
}

TEST(Transition, IsWorthSendingAtTheEndIfItNeverMovesAStep) {
    const auto start = Clock::now();
    const transition::Transition nudge(look(6500), look(6400), start, 1000ms);
    // 2.4 mired in all.
    EXPECT_EQ(nudge.worth_sending(look(6500), {.mired = 4}, start), start + 1000ms);
    EXPECT_EQ(nudge.worth_sending(look(6500), {.mired = 4}, start + 2000ms), start + 2000ms);
}

TEST(Transition, IsWorthSendingAtOnceToTakeTheOutputs) {
    const auto start = Clock::now();
    // Its first frame, the display's own white, looks the same as identity
    // but has to take the outputs' controls.
    const transition::Transition leaving(backend::Look{}, look(6400), start, 1000ms);
    EXPECT_EQ(leaving.worth_sending(backend::Look{}, {.mired = 4}, start), start);
}

// A backend that records what it's asked to do, and takes `delay` to settle,
// as a slow compositor would. It counts frames sent before it settled after
// the last one.
struct Recorder {
    std::vector<backend::Look> applied;
    int reacquired = 0;
    std::chrono::milliseconds delay{0};
    bool unsettled = false;
    int sent_unsettled = 0;

    auto apply(const backend::Look& look) -> void {
        if (unsettled) {
            ++sent_unsettled;
        }
        unsettled = true;
        applied.push_back(look);
    }

    auto reacquire_lost() -> void {
        ++reacquired;
    }

    auto settled() -> event::Task<> {
        co_await event::sleep_until(Clock::now() + delay);
        unsettled = false;
    }
};

struct World {
    event::Loop loop = [] {
        auto created = event::Loop::create();
        EXPECT_TRUE(created.has_value());
        return std::move(*created);
    }();
    Recorder recorder;
    transition::Driver driver{transition::Screen::of(recorder)};

    // Runs `body` while the driver runs.
    auto run(event::Task<> body) -> void {
        const auto outcome = test::run_with(loop, std::move(body), driver.run());
        ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    }
};

// Waits until `done`, looking every few milliseconds.
auto until(std::function<bool()> done) -> event::Task<> {
    while (!done()) {
        co_await event::sleep_until(Clock::now() + 2ms);
    }
}

auto until_finished(transition::Driver& driver) -> event::Task<> {
    co_await until([&driver] { return !driver.ends(); });
}

TEST(Driver, SendsTheFirstChangeAtOnceThenAtMostOneAFrame) {
    World world;
    world.driver.request(look(3000), 0ms);
    // Before any frame interval has passed.
    world.driver.request(look(3500), 0ms);
    world.driver.request(look(4000), 0ms);
    EXPECT_EQ(world.recorder.applied, std::vector{look(3000)});

    world.run(until_finished(world.driver));
    // The newest at the next slot; the one between never went out.
    EXPECT_EQ(world.recorder.applied, (std::vector{look(3000), look(4000)}));
}

TEST(Driver, MovesFromTheCompositorsGammaThroughFramesToTheTarget) {
    World world;
    world.driver.request(look(2500), 200ms);
    world.run(until_finished(world.driver));

    const auto& applied = world.recorder.applied;
    ASSERT_GE(applied.size(), 3u);
    EXPECT_EQ(applied.front(), look(6500));
    EXPECT_EQ(applied.back(), look(2500));
    for (std::size_t i = 1; i < applied.size(); ++i) {
        // Each frame warmer than the last: same frames aren't sent twice.
        EXPECT_LT(kelvin(applied[i]), kelvin(applied[i - 1])) << i;
    }
}

TEST(Driver, SendsAFrameOnlyOnceTheColourHasMovedAStep) {
    World world;
    world.driver.request(look(6500), 0ms);
    world.driver.request(look(2500), 300ms);
    world.run(until_finished(world.driver));

    const auto& applied = world.recorder.applied;
    ASSERT_GE(applied.size(), 3u);
    EXPECT_EQ(applied.back(), look(2500));
    const auto mired = [](const backend::Look& look) {
        return 1e6 / static_cast<double>(kelvin(look));
    };
    // The last frame is the target, however near; rounding to whole
    // kelvins can take up to 0.1 mired off the others.
    for (std::size_t i = 1; i + 1 < applied.size(); ++i) {
        EXPECT_GE(mired(applied[i]) - mired(applied[i - 1]), transition::Steps{}.mired - 0.1) << i;
    }
}

auto drag(World& world) -> event::Task<> {
    // A slider's events, faster than the compositor takes frames.
    for (std::uint32_t kelvin = 3000; kelvin <= 3900; kelvin += 100) {
        world.driver.request(look(kelvin), 0ms);
        co_await event::sleep_until(Clock::now() + 5ms);
    }
    co_await until_finished(world.driver);
    co_await until([&world] { return !world.recorder.unsettled; });
}

TEST(Driver, NeverSendsWhileTheCompositorHasTheLastFrame) {
    World world;
    world.recorder.delay = 30ms;
    world.run(drag(world));
    // Each frame waited for the last: no backlog, however fast the events.
    EXPECT_EQ(world.recorder.sent_unsettled, 0);
    EXPECT_EQ(world.recorder.applied.back(), look(3900));
}

TEST(Driver, GivesTheOutputsBackOnlyAtTheEndOfATransitionToIdentity) {
    World world;
    world.driver.request(look(3400), 0ms);
    world.driver.request(backend::Look{}, 200ms);
    world.run(until_finished(world.driver));

    const auto& applied = world.recorder.applied;
    ASSERT_GE(applied.size(), 3u);
    EXPECT_EQ(applied.back(), backend::Look{});
    for (const auto& frame : applied | std::views::take(applied.size() - 1)) {
        EXPECT_FALSE(frame.identity);
    }
}

TEST(Driver, IdentityIsIdentityWhateverItsTemperature) {
    World world;
    // The outputs have the compositor's gamma already: nothing to send, and
    // no control to take for a transition to it.
    world.driver.request({.identity = true, .temperature = color::Temperature(3400)}, 200ms);
    EXPECT_TRUE(world.recorder.applied.empty());
    EXPECT_EQ(world.driver.ends(), std::nullopt);
}

auto retarget(World& world, std::size_t& before) -> event::Task<> {
    world.driver.request(look(2500), 1000ms);
    co_await event::sleep_until(Clock::now() + 100ms);
    before = world.recorder.applied.size();
    world.driver.request(look(4000), 1000ms);
    co_await until([&] { return world.recorder.applied.size() > before; });
    // Done with it.
    world.driver.request(look(4000), 0ms);
    co_await until_finished(world.driver);
}

TEST(Driver, StartsANewTransitionFromTheLastFrameSent) {
    World world;
    std::size_t before = 0;
    world.run(retarget(world, before));

    const auto& applied = world.recorder.applied;
    ASSERT_GE(before, 1u);
    ASSERT_GT(applied.size(), before);
    // Starting from either end of the old transition would jump.
    const auto last = kelvin(applied[before - 1]);
    const auto next = kelvin(applied[before]);
    EXPECT_GE(next, std::min(last, 4000u));
    EXPECT_LE(next, std::max(last, 4000u));
    EXPECT_EQ(applied.back(), look(4000));
}

auto call_off_while_releasing(World& world) -> event::Task<> {
    world.driver.request(look(3400), 0ms);
    co_await until([&world] { return !world.recorder.unsettled; });
    world.driver.request(backend::Look{}, 0ms);
    co_await until([&world] { return world.recorder.applied.back() == backend::Look{}; });
    // While the compositor still has the release: a change, queued behind
    // it, then called off, as a toggle key repeating would.
    world.driver.request(look(3000), 1000ms);
    world.driver.request(backend::Look{}, 300ms);
    co_await until_finished(world.driver);
    co_await until([&world] { return !world.recorder.unsettled; });
}

TEST(Driver, AskingForWhatTheOutputsShowCallsOffWhatsQueued) {
    World world;
    world.recorder.delay = 30ms;
    world.run(call_off_while_releasing(world));
    // Going from identity to identity would take the controls for nothing.
    EXPECT_EQ(world.recorder.applied, (std::vector{look(3400), backend::Look{}}));
}

TEST(Driver, CarriesOnWhenAskedForItsTargetAgain) {
    World world;
    world.driver.request(look(2500), 1000ms);
    const auto ends = world.driver.ends();
    ASSERT_TRUE(ends.has_value());
    // Asking again, as a held key repeats, doesn't start it over.
    world.driver.request(look(2500), 1000ms);
    EXPECT_EQ(world.driver.ends(), ends);
}

TEST(Driver, CarryingOnStillSendsAFrameThatsDue) {
    World world;
    world.driver.request(look(6500), 0ms);
    // Until the compositor has that frame; then run() stops.
    world.run(until([&world] { return !world.recorder.unsettled; }));
    // Within a frame of the last, so it waits; no run() sends it.
    world.driver.request(look(2500), 10ms);
    std::this_thread::sleep_for(30ms);
    // Its end has passed but its frame hasn't gone out: asking again, which
    // carries it on, sends it.
    world.driver.request(look(2500), 0ms);
    EXPECT_EQ(world.recorder.applied.back(), look(2500));
    EXPECT_EQ(world.driver.ends(), std::nullopt);
}

TEST(Driver, ASoonerRequestForItsTargetGetsThereSooner) {
    World world;
    world.driver.request(look(2500), 1000ms);
    // As mired being stopped while a client's long transition runs.
    const auto asked = Clock::now();
    world.driver.request(look(2500), 100ms);
    const auto ends = world.driver.ends();
    ASSERT_TRUE(ends.has_value());
    EXPECT_LE(*ends, Clock::now() + 100ms);
    EXPECT_GE(*ends, asked + 100ms);
}

TEST(Driver, AnInstantRequestForItsTargetEndsTheTransition) {
    World world;
    world.driver.request(look(2500), 1000ms);
    // As a slider let go on the value it's already heading for.
    world.driver.request(look(2500), 0ms);
    const auto ends = world.driver.ends();
    EXPECT_TRUE(!ends || *ends <= Clock::now());

    world.run(until_finished(world.driver));
    EXPECT_EQ(world.recorder.applied.back(), look(2500));
}

TEST(Driver, MovesOfAtMostAStepHappenAtOnce) {
    World world;
    world.driver.request(look(4000), 0ms);
    // 250 to 247.5 mired: nothing to show on the way.
    world.driver.request(look(4040), 1000ms);
    const auto ends = world.driver.ends();
    EXPECT_TRUE(!ends || *ends <= Clock::now());

    // One whole L*, the smallest brightness change: there's no frame between
    // the two, so waiting would only delay the jump.
    world.driver.request(look(4040, 99), 1000ms);
    const auto nudged = world.driver.ends();
    EXPECT_TRUE(!nudged || *nudged <= Clock::now());

    // 250 to 246.3 mired: more than a step takes its time.
    world.driver.request(look(4060, 99), 1000ms);
    const auto moving = world.driver.ends();
    ASSERT_TRUE(moving.has_value());
    EXPECT_GT(*moving, Clock::now() + 500ms);
}

TEST(Driver, ABrightnessOrGammaChangeTakesItsTimeHoweverLittleTheColourMoves) {
    // Less than a step in mired, but 50 in L*, or ln 2 = 0.69 in ln γ,
    // about 30 steps.
    for (const auto& to : {look(4040, 50), look(4040, 100, 2)}) {
        World world;
        world.driver.request(look(4000), 0ms);
        world.driver.request(to, 1000ms);
        const auto moving = world.driver.ends();
        ASSERT_TRUE(moving.has_value());
        EXPECT_GT(*moving, Clock::now() + 500ms);
    }
}

TEST(Driver, ADimOrLiftedLookFadesBackToIdentity) {
    // The display's own white, but dimmed, or with lifted mid-tones:
    // unlike from 6500 K at full brightness and gamma 1, there's a way to go.
    for (const auto& from : {look(6500, 50), look(6500, 100, 2)}) {
        World world;
        world.driver.request(from, 0ms);
        world.driver.request(backend::Look{}, 1000ms);
        const auto moving = world.driver.ends();
        ASSERT_TRUE(moving.has_value());
        EXPECT_GT(*moving, Clock::now() + 500ms);
    }
}

TEST(Driver, GivesTheOutputsBackAtOnceFromTheDisplaysOwnWhite) {
    World world;
    world.driver.request(look(6500), 0ms);
    // Identity looks the same as 6500 K: only the controls change.
    world.driver.request(backend::Look{}, 1000ms);
    const auto ends = world.driver.ends();
    EXPECT_TRUE(!ends || *ends <= Clock::now());

    world.run(until_finished(world.driver));
    EXPECT_EQ(world.recorder.applied.back(), backend::Look{});
}

auto request_three_times(World& world) -> event::Task<> {
    world.driver.request(look(2500), 200ms);
    world.driver.request(look(2500), 200ms);
    co_await until_finished(world.driver);
    world.driver.request(look(2500), 0ms);
}

TEST(Driver, AsksForLostOutputsOnceARequestNeverAFrame) {
    World world;
    world.run(request_three_times(world));
    EXPECT_GE(world.recorder.applied.size(), 3u);
    // Including the requests that changed nothing.
    EXPECT_EQ(world.recorder.reacquired, 3);
    // But not for identity, which has nothing to show on them.
    world.driver.request(backend::Look{}, 0ms);
    EXPECT_EQ(world.recorder.reacquired, 3);
}

TEST(Driver, FinishCompletesOnceTheCompositorHasTheTarget) {
    World world;
    world.recorder.delay = 10ms;
    world.driver.request(look(6500), 0ms);
    world.driver.request(look(2500), 200ms);
    // Without run(), as for the last transition at shutdown.
    const auto outcome = world.loop.run(world.driver.finish());
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(world.recorder.applied.back(), look(2500));
    EXPECT_FALSE(world.recorder.unsettled);
    EXPECT_EQ(world.driver.ends(), std::nullopt);
}

auto turn_back(World& world) -> event::Task<> {
    world.driver.request(look(3400), 0ms);
    world.driver.request(backend::Look{}, 1000ms);
    co_await event::sleep_until(Clock::now() + 50ms);
    world.driver.request(look(3400), 1000ms);
    co_await event::sleep_until(Clock::now() + 50ms);
    world.driver.request(look(3400), 0ms);
    co_await until_finished(world.driver);
}

TEST(Driver, TurningBackFromIdentityKeepsTheOutputs) {
    World world;
    world.run(turn_back(world));
    for (const auto& frame : world.recorder.applied) {
        EXPECT_FALSE(frame.identity);
    }
    EXPECT_EQ(world.recorder.applied.back(), look(3400));
}

} // namespace
