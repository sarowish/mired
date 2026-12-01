// GoogleTest's header has to come before `import std;` in the same file.
#include <gtest/gtest.h>

import std;
import mired.event;
import mired.session;
import mired.test.run;
import mired.test.systemd;

namespace {

namespace event = mired::event;
namespace session = mired::session;
namespace test = mired::test;

using namespace std::chrono_literals;

constexpr std::int32_t manager_pid = 1234;
constexpr std::int32_t someone_else = 4321;

auto make_loop() -> event::Loop {
    auto loop = event::Loop::create();
    EXPECT_TRUE(loop.has_value());
    return std::move(*loop);
}

auto ask(
    session::Environment environment,
    std::int32_t sender,
    std::optional<bool>& answer,
    std::chrono::milliseconds wait = session::patience
) -> event::Task<> {
    answer = co_await session::ending(std::move(environment), sender, wait);
}

// Whether a manager listing `jobs` says the session is ending, for a signal
// from `sender`.
auto ending_with(std::vector<test::Job> jobs, std::int32_t sender) -> std::optional<bool> {
    auto loop = make_loop();
    test::Manager manager;
    manager.set_jobs(std::move(jobs));
    std::optional<bool> answer;
    const auto outcome = test::run_with(
        loop,
        ask({.runtime_dir = manager.runtime_dir(), .manager_pid = manager_pid}, sender, answer),
        manager.run()
    );
    EXPECT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    return answer;
}

TEST(Ending, IsSoWhenSystemdStopsTheGraphicalSessionOrItself) {
    // The signal's sender alone wouldn't say so.
    const std::vector<std::vector<test::Job>> endings{
        {{.unit = "mired.service", .type = "stop"},
            {.unit = "graphical-session.target", .type = "stop"}},
        {{.unit = "mired.service", .type = "stop"}, {.unit = "shutdown.target", .type = "start"}},
        {{.unit = "mired.service", .type = "stop"}, {.unit = "exit.target", .type = "start"}},
    };
    for (const auto& jobs : endings) {
        EXPECT_EQ(ending_with(jobs, someone_else), std::optional(true)) << jobs.back().unit;
    }
}

TEST(Ending, IsNotForAStopOrRestartOfMiredAlone) {
    // Even from the manager: systemctl stop and restart send it too.
    const std::vector<std::vector<test::Job>> direct{
        {{.unit = "mired.service", .type = "stop"}},
        {{.unit = "mired.service", .type = "restart"}},
        // Starting the session isn't ending it.
        {{.unit = "graphical-session.target", .type = "start"}},
        {},
    };
    for (const auto& jobs : direct) {
        EXPECT_EQ(ending_with(jobs, manager_pid), std::optional(false)) << jobs.size();
    }
}

TEST(Ending, WithoutSystemdGoesByWhoSentTheSignal) {
    auto loop = make_loop();
    const auto nowhere = (std::filesystem::temp_directory_path() / "mired-test-none").string();
    const std::array<std::pair<session::Environment, std::int32_t>, 4> cases{{
        {{.runtime_dir = nowhere, .manager_pid = manager_pid}, manager_pid},
        {{.runtime_dir = nowhere, .manager_pid = manager_pid}, someone_else},
        {{.runtime_dir = "", .manager_pid = manager_pid}, manager_pid},
        {{.runtime_dir = nowhere, .manager_pid = std::nullopt}, someone_else},
    }};
    const std::array<bool, 4> expected{true, false, true, false};
    for (std::size_t i = 0; i < cases.size(); ++i) {
        std::optional<bool> answer;
        const auto outcome = loop.run(ask(cases[i].first, cases[i].second, answer));
        ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
        EXPECT_EQ(answer, std::optional(expected[i])) << i;
    }
}

TEST(Ending, GoesByWhoSentTheSignalWhenSystemdDoesntAnswerInTime) {
    for (const auto& [sender, expected] :
        {std::pair{manager_pid, true}, std::pair{someone_else, false}})
    {
        auto loop = make_loop();
        test::Manager manager;
        manager.set_jobs({{.unit = "graphical-session.target", .type = "stop"}});
        manager.ignore_calls();
        std::optional<bool> answer;
        const auto start = std::chrono::steady_clock::now();
        const auto outcome = test::run_with(
            loop,
            ask({.runtime_dir = manager.runtime_dir(), .manager_pid = manager_pid},
                sender,
                answer,
                50ms),
            manager.run()
        );
        ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
        EXPECT_EQ(answer, std::optional(expected));
        // A stuck manager mustn't hold up the shutdown.
        EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
    }
}

TEST(Ending, GoesByWhoSentTheSignalWhenSystemdIsStuck) {
    auto loop = make_loop();
    test::Manager manager;
    manager.stay_silent();
    std::optional<bool> answer;
    const auto start = std::chrono::steady_clock::now();
    const auto outcome = test::run_with(
        loop,
        ask({.runtime_dir = manager.runtime_dir(), .manager_pid = manager_pid},
            manager_pid,
            answer,
            50ms),
        manager.run()
    );
    ASSERT_TRUE(outcome.has_value()) << std::format("{}", outcome.error());
    EXPECT_EQ(answer, std::optional(true));
    // The attempt's own deadline ends it, long before sd-bus would give up
    // on connecting.
    EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
}

} // namespace
