// GoogleTest's and the POSIX headers have to come before `import std;` in
// the same file.
#include <gtest/gtest.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

import std;
import mired.err;
import mired.event;

namespace {

namespace err = mired::err;
namespace event = mired::event;
namespace ex = mired::ex;

struct [[=err::display("step {step} failed")]]
StepFailed {
    int step;
};

auto make_loop() -> event::Loop {
    auto loop = event::Loop::create();
    EXPECT_TRUE(loop.has_value());
    return std::move(*loop);
}

auto answer() -> event::Task<int> {
    co_return 42;
}

auto failing(int step) -> event::Task<int> {
    co_yield ex::with_error(err::Error(StepFailed{.step = step}));
    co_return 0;
}

TEST(Loop, RunReportsTheRootsValue) {
    auto loop = make_loop();
    const auto outcome = loop.run(answer());
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::optional(42));
}

TEST(Loop, RunReportsTheRootsError) {
    auto loop = make_loop();
    const auto outcome = loop.run(failing(3));
    ASSERT_FALSE(outcome.has_value());
    const auto* failed = outcome.error().as<StepFailed>();
    ASSERT_NE(failed, nullptr);
    EXPECT_EQ(failed->step, 3);
}

TEST(Loop, RunReportsAStoppedRootAsNullopt) {
    auto loop = make_loop();
    const auto outcome = loop.run(ex::just_stopped());
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::nullopt);
}

TEST(Loop, RunReportsAValuelessRootAsMonostate) {
    auto loop = make_loop();
    const auto outcome = loop.run([]() -> event::Task<> {
        co_return;
    }());
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::optional(std::monostate{}));
}

TEST(Scheduler, CompletesScheduledWorkInTheOrderItWasScheduled) {
    auto loop = make_loop();
    const auto scheduler = loop.scheduler();
    std::vector<int> order;
    const auto record = [&](int step) {
        return scheduler.schedule()
               | ex::then([&order, step]() noexcept { order.push_back(step); });
    };
    ASSERT_TRUE(loop.run(ex::when_all(record(1), record(2), record(3))).has_value());
    EXPECT_EQ(order, (std::vector{1, 2, 3}));
}

TEST(Task, RunsOnTheLoopItWasStartedFrom) {
    auto loop = make_loop();
    const auto outcome = loop.run([]() -> event::Task<event::Scheduler> {
        co_return co_await ex::read_env(ex::get_scheduler);
    }());
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::optional(loop.scheduler()));
}

TEST(IntoResult, GivesTheValueOrTheErrorAsAResult) {
    auto loop = make_loop();
    const auto outcome = loop.run([]() -> event::Task<std::pair<int, int>> {
        const auto value = co_await event::into_result(answer());
        const auto error = co_await (failing(5) | event::into_result);
        const auto* failed = error.error().as<StepFailed>();
        co_return std::pair(*value, failed != nullptr ? failed->step : -1);
    }());
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::optional(std::pair(42, 5)));
}

TEST(IntoResult, KeepsBeingStoppedAsStopped) {
    auto loop = make_loop();
    bool resumed = false;
    const auto outcome = loop.run([](bool& after) -> event::Task<> {
        co_await event::into_result(ex::just_stopped());
        after = true;
    }(resumed));
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::nullopt);
    EXPECT_FALSE(resumed);
}

// Both ends of a pipe, closed when it goes away.
struct Pipe {
    int read_end = -1;
    int write_end = -1;

    Pipe() {
        std::array<int, 2> fds{};
        EXPECT_EQ(pipe2(fds.data(), O_CLOEXEC), 0);
        read_end = fds[0];
        write_end = fds[1];
    }
    ~Pipe() {
        close_end(read_end);
        close_end(write_end);
    }
    Pipe(const Pipe&) = delete;
    auto operator=(const Pipe&) -> Pipe& = delete;

    static auto close_end(int& fd) -> void {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    }

    auto write_byte() const -> bool {
        return write(write_end, "x", 1) == 1;
    }
};

TEST(Wait, CompletesWhenTheFdBecomesReady) {
    auto loop = make_loop();
    const Pipe pipe;
    bool written = false;
    // Scheduled, so the byte arrives after the wait has started.
    auto write_byte = loop.scheduler().schedule()
                      | ex::then([&pipe, &written]() noexcept { written = pipe.write_byte(); });
    const auto outcome =
        loop.run(ex::when_all(event::wait(pipe.read_end, event::readable), std::move(write_byte)));
    ASSERT_TRUE(outcome.has_value());
    EXPECT_TRUE(written);
    EXPECT_EQ(*outcome, std::optional(event::readable));
}

TEST(Wait, ReportsOnlyWhatHappened) {
    auto loop = make_loop();
    std::array<int, 2> sockets{};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
    // Connected, with nothing to read: writable but not readable.
    const auto outcome = loop.run(event::wait(sockets[0], event::readable | event::writable));
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::optional(event::writable));
    close(sockets[0]);
    close(sockets[1]);
}

TEST(Wait, ReportsHangupAndErrorEvenWhenNotAskedFor) {
    auto loop = make_loop();
    // poll(2): POLLHUP on a pipe's read end once the write end is closed,
    // POLLERR on its write end once the read end is closed.
    {
        Pipe pipe;
        Pipe::close_end(pipe.write_end);
        const auto outcome = loop.run(event::wait(pipe.read_end, event::readable));
        ASSERT_TRUE(outcome.has_value());
        ASSERT_TRUE(outcome->has_value());
        EXPECT_TRUE((*outcome)->contains(event::hangup));
    }
    {
        Pipe pipe;
        Pipe::close_end(pipe.read_end);
        const auto outcome = loop.run(event::wait(pipe.write_end, event::writable));
        ASSERT_TRUE(outcome.has_value());
        ASSERT_TRUE(outcome->has_value());
        EXPECT_TRUE((*outcome)->contains(event::error));
    }
}

TEST(Wait, ReportsNothingOnceTheDeadlinePasses) {
    auto loop = make_loop();
    const Pipe pipe;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
    const auto outcome = loop.run(event::wait(pipe.read_end, event::readable, deadline));
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::optional(event::Events{}));
    EXPECT_GE(std::chrono::steady_clock::now(), deadline);
}

TEST(Wait, ADeadlineAtTheClocksStartHasPassed) {
    // sd_bus_get_timeout(3) gives 0 for "now"; a timerfd set to expire at
    // 0 never does.
    auto loop = make_loop();
    const Pipe pipe;
    const auto outcome = loop.run(event::wait(pipe.read_end, event::readable, event::Deadline{}));
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::optional(event::Events{}));
}

TEST(SleepUntil, EndsOnceTheDeadlinePasses) {
    auto loop = make_loop();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
    const auto outcome = loop.run(event::sleep_until(deadline));
    ASSERT_TRUE(outcome.has_value());
    EXPECT_TRUE(outcome->has_value());
    EXPECT_GE(std::chrono::steady_clock::now(), deadline);
}

TEST(SleepUntil, EndsWhenStopped) {
    auto loop = make_loop();
    const auto stop = []() -> event::Task<> {
        co_await ex::just_stopped();
    };
    const auto hour_from_now = std::chrono::steady_clock::now() + std::chrono::hours(1);
    const auto outcome = loop.run(ex::when_all(event::sleep_until(hour_from_now), stop()));
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::nullopt);
}

TEST(UntilEnded, SucceedsWhenEndedButIsStoppedFromOutside) {
    auto loop = make_loop();
    const auto hour_from_now = std::chrono::steady_clock::now() + std::chrono::hours(1);

    ex::inplace_stop_source end;
    auto ending = loop.scheduler().schedule() | ex::then([&end]() noexcept { end.request_stop(); });
    const auto ended = loop.run(
        ex::when_all(event::until_ended(event::sleep_until(hour_from_now), end), std::move(ending))
    );
    ASSERT_TRUE(ended.has_value());
    EXPECT_TRUE(ended->has_value());

    // Stopped from outside, the code awaiting it mustn't carry on as if its
    // work were done.
    ex::inplace_stop_source unused;
    bool carried_on = false;
    const auto awaiting = [&]() -> event::Task<> {
        co_await event::until_ended(event::sleep_until(hour_from_now), unused);
        carried_on = true;
    };
    const auto stop = []() -> event::Task<> {
        co_await ex::just_stopped();
    };
    const auto stopped = loop.run(ex::when_all(awaiting(), stop()));
    ASSERT_TRUE(stopped.has_value());
    EXPECT_FALSE(carried_on);
}

TEST(Wait, BeingStoppedStopsWatchingTheFd) {
    auto loop = make_loop();
    const Pipe pipe;
    // when_all stops the wait once its other sender is stopped.
    const auto stop = []() -> event::Task<> {
        co_await ex::just_stopped();
    };
    const auto stopped =
        loop.run(ex::when_all(event::wait(pipe.read_end, event::readable), stop()));
    ASSERT_TRUE(stopped.has_value());
    EXPECT_EQ(*stopped, std::nullopt);

    // Were the fd still watched, epoll would refuse to watch it again.
    ASSERT_TRUE(pipe.write_byte());
    const auto ready = loop.run(event::wait(pipe.read_end, event::readable));
    ASSERT_TRUE(ready.has_value());
    EXPECT_EQ(*ready, std::optional(event::readable));
}

TEST(Wait, FailsForAnFdEpollCantWatch) {
    auto loop = make_loop();
    // epoll_ctl(2): EPERM for a regular file or a directory.
    const int directory = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    ASSERT_GE(directory, 0);
    const auto outcome = loop.run(event::wait(directory, event::readable));
    close(directory);
    ASSERT_FALSE(outcome.has_value());
    const auto* failed = outcome.error().as<err::SystemCallFailed>();
    ASSERT_NE(failed, nullptr);
    EXPECT_EQ(failed->call, "epoll_ctl");
    EXPECT_EQ(failed->code, err::Errno{EPERM});
}

auto blocked_signals() -> sigset_t {
    sigset_t mask;
    sigemptyset(&mask);
    pthread_sigmask(SIG_BLOCK, nullptr, &mask);
    return mask;
}

TEST(Signals, NextGivesTheSignalThatArrives) {
    auto loop = make_loop();
    const auto signals = event::Signals::create({SIGUSR1, SIGUSR2});
    ASSERT_TRUE(signals.has_value());
    // Unblocked, SIGUSR2 would end the test program.
    auto send = loop.scheduler().schedule() | ex::then([]() noexcept { raise(SIGUSR2); });
    const auto outcome = loop.run(ex::when_all(signals->next(), std::move(send)));
    ASSERT_TRUE(outcome.has_value());
    ASSERT_TRUE(outcome->has_value());
    EXPECT_EQ((*outcome)->number, SIGUSR2);
    // raise() sends it from this process.
    EXPECT_EQ((*outcome)->sender, getpid());
}

TEST(Signals, DestroyingUnblocksOnlyTheSignalsItBlocked) {
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    ASSERT_EQ(pthread_sigmask(SIG_BLOCK, &usr2, nullptr), 0);
    {
        const auto signals = event::Signals::create({SIGUSR1, SIGUSR2});
        ASSERT_TRUE(signals.has_value());
        const auto during = blocked_signals();
        EXPECT_EQ(sigismember(&during, SIGUSR1), 1);
    }
    const auto after = blocked_signals();
    EXPECT_EQ(sigismember(&after, SIGUSR1), 0);
    EXPECT_EQ(sigismember(&after, SIGUSR2), 1);
    pthread_sigmask(SIG_UNBLOCK, &usr2, nullptr);
}

constinit volatile sig_atomic_t delivered = 0;

TEST(Signals, DestroyingDiscardsSignalsLeftUnread) {
    struct sigaction count{};
    count.sa_handler = [](int) {
        delivered = 1;
    };
    struct sigaction previous{};
    ASSERT_EQ(sigaction(SIGUSR1, &count, &previous), 0);
    {
        const auto signals = event::Signals::create({SIGUSR1});
        ASSERT_TRUE(signals.has_value());
        raise(SIGUSR1);
    }
    EXPECT_EQ(delivered, 0);
    sigaction(SIGUSR1, &previous, nullptr);
}

TEST(BeforeWait, RunsBeforeTheLoopWaits) {
    auto loop = make_loop();
    const Pipe pipe;
    struct Writer {
        const Pipe* pipe;
        int runs = 0;
    } writer{.pipe = &pipe};
    // Nothing else writes to the pipe, so without the hook the wait would
    // never end.
    const event::BeforeWait hook(loop.scheduler(), &writer, [](void* context) noexcept {
        auto& self = *static_cast<Writer*>(context);
        ++self.runs;
        EXPECT_TRUE(self.pipe->write_byte());
    });
    const auto outcome = loop.run(event::wait(pipe.read_end, event::readable));
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::optional(event::readable));
    EXPECT_EQ(writer.runs, 1);
}

TEST(BeforeWait, WorkAHookStartsRunsBeforeTheLoopWaits) {
    auto loop = make_loop();
    const Pipe pipe;
    ex::inplace_stop_source stop;
    // Stopping the wait queues its completion; were the loop to wait for
    // events anyway, it would wait forever.
    const event::BeforeWait hook(loop.scheduler(), &stop, [](void* context) noexcept {
        static_cast<ex::inplace_stop_source*>(context)->request_stop();
    });
    const auto outcome = loop.run(
        ex::write_env(
            event::wait(pipe.read_end, event::readable),
            ex::prop(ex::get_stop_token, stop.get_token())
        )
    );
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(*outcome, std::nullopt);
}

TEST(BeforeWait, StopsRunningOnceDestroyed) {
    auto loop = make_loop();
    const Pipe pipe;
    int runs = 0;
    const auto count = [](void* context) noexcept {
        ++*static_cast<int*>(context);
    };
    const event::BeforeWait kept(loop.scheduler(), &runs, count);
    {
        int dropped_runs = 0;
        const event::BeforeWait dropped(loop.scheduler(), &dropped_runs, count);
    }
    const auto outcome = loop.run(event::wait(pipe.read_end, event::readable, event::Deadline{}));
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(runs, 1);
}

} // namespace
