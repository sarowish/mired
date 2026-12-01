module;

#include <errno.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

module mired.event;

import std;
import mired.err;

namespace mired::event {

namespace {

auto to_epoll(Events events) -> std::uint32_t {
    std::uint32_t flags = 0;
    if (events.contains(readable)) {
        flags |= EPOLLIN;
    }
    if (events.contains(writable)) {
        flags |= EPOLLOUT;
    }
    // epoll always reports EPOLLHUP and EPOLLERR.
    if (events.contains(hangup)) {
        flags |= EPOLLRDHUP;
    }
    return flags;
}

auto from_epoll(std::uint32_t flags) -> Events {
    Events events;
    if ((flags & EPOLLIN) != 0) {
        events = events | readable;
    }
    if ((flags & EPOLLOUT) != 0) {
        events = events | writable;
    }
    if ((flags & (EPOLLHUP | EPOLLRDHUP)) != 0) {
        events = events | hangup;
    }
    if ((flags & EPOLLERR) != 0) {
        events = events | error;
    }
    return events;
}

auto signal_set(std::span<const int> signals) -> sigset_t {
    sigset_t set;
    sigemptyset(&set);
    for (const int signal : signals) {
        sigaddset(&set, signal);
    }
    return set;
}

// Discards those of `signals` that are pending, then unblocks them.
// Unblocking would deliver the pending ones with their default action,
// which for most signals ends the process, though they arrived while this
// thread had taken them over.
auto release(std::span<const int> signals) -> void {
    if (signals.empty()) {
        return;
    }
    const auto set = signal_set(signals);
    const timespec now{};
    while (sigtimedwait(&set, nullptr, &now) > 0 || errno == EINTR) {
    }
    pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
}

} // namespace

State::~State() {
    close(epoll_fd_);
}

auto State::enqueue(Operation* operation) noexcept -> void {
    operation->next = nullptr;
    if (last_ == nullptr) {
        first_ = operation;
    } else {
        last_->next = operation;
    }
    last_ = operation;
}

auto State::watch(int fd, std::uint32_t events, Watch* watch) noexcept -> err::Result<void> {
    epoll_event event{.events = events, .data = {.ptr = watch}};
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) != 0) {
        return err::fail(err::SystemCallFailed{.call = "epoll_ctl", .code = err::Errno::last()});
    }
    ++watched_;
    return {};
}

auto State::unwatch(int fd) noexcept -> void {
    // Fails only if `fd` was closed, or closed and reused, while watched.
    const int result = epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
    contract_assert(result == 0);
    --watched_;
}

auto State::add(BeforeWait* hook) noexcept -> void {
    hook->next_ = hooks_;
    if (hooks_ != nullptr) {
        hooks_->previous_ = hook;
    }
    hooks_ = hook;
}

auto State::remove(BeforeWait* hook) noexcept -> void {
    if (hook->previous_ != nullptr) {
        hook->previous_->next_ = hook->next_;
    } else {
        hooks_ = hook->next_;
    }
    if (hook->next_ != nullptr) {
        hook->next_->previous_ = hook->previous_;
    }
}

auto State::run_until(const bool& done) -> void {
    std::array<epoll_event, 16> ready{};
    while (!done) {
        if (first_ != nullptr) {
            // One at a time, so `done` is checked after each completion.
            auto* operation = first_;
            first_ = operation->next;
            if (first_ == nullptr) {
                last_ = nullptr;
            }
            operation->complete(operation);
            continue;
        }

        // About to wait. A hook may queue work, which comes first.
        for (auto* hook = hooks_; hook != nullptr;) {
            // Read first: a hook may remove itself.
            auto* next = hook->next_;
            hook->run_(hook->context_);
            hook = next;
        }
        if (first_ != nullptr) {
            continue;
        }

        // With nothing queued or watched, the root sender can never finish.
        contract_assert(watched_ > 0);
        const int count = epoll_wait(epoll_fd_, ready.data(), static_cast<int>(ready.size()), -1);
        if (count < 0) {
            // Interrupted by a signal handler; anything else means bad
            // arguments.
            contract_assert(errno == EINTR);
            continue;
        }
        // This only queues completions, so no operation ends while later
        // entries still point at it.
        for (const auto& event : std::span(ready).first(static_cast<std::size_t>(count))) {
            const auto* watch = static_cast<const Watch*>(event.data.ptr);
            watch->waiter->ready(watch->timer, event.events);
        }
    }
    // The root finishes after everything it started, so nothing is left to
    // point at its operations.
    contract_assert(first_ == nullptr && watched_ == 0);
}

auto Waiter::watch() noexcept -> void {
    // Stopped before it started.
    if (queued_) {
        return;
    }
    if (deadline_) {
        timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        if (timer_fd_ < 0) {
            fail(
                err::Error(
                    err::SystemCallFailed{.call = "timerfd_create", .code = err::Errno::last()}
                )
            );
            return;
        }
        // An expiry of zero would disarm the timer, so a deadline at or
        // before the clock's start becomes its first nanosecond, which has
        // passed too.
        const auto since_start = std::max(
            std::chrono::duration_cast<std::chrono::nanoseconds>(deadline_->time_since_epoch()),
            std::chrono::nanoseconds(1)
        );
        const auto seconds = std::chrono::floor<std::chrono::seconds>(since_start);
        itimerspec expiry{};
        expiry.it_value.tv_sec = seconds.count();
        expiry.it_value.tv_nsec = (since_start - seconds).count();
        if (timerfd_settime(timer_fd_, TFD_TIMER_ABSTIME, &expiry, nullptr) != 0) {
            fail(
                err::Error(
                    err::SystemCallFailed{.call = "timerfd_settime", .code = err::Errno::last()}
                )
            );
            return;
        }
        if (auto watched = state_->watch(timer_fd_, EPOLLIN, &timer_watch_); !watched) {
            fail(std::move(watched).error());
            return;
        }
        timer_watched_ = true;
    }
    if (auto watched = state_->watch(fd_, to_epoll(events_), &fd_watch_); !watched) {
        fail(std::move(watched).error());
        return;
    }
    fd_watched_ = true;
}

auto Waiter::ready(bool timer, std::uint32_t events) noexcept -> void {
    if (stopped_) {
        return;
    }
    // If the fd and the timer are both reported, the fd's events win.
    if (!timer) {
        happened_ = happened_ | from_epoll(events);
    }
    queue();
}

auto Waiter::stop() noexcept -> void {
    if (queued_) {
        return;
    }
    stopped_ = true;
    queue();
}

auto Waiter::finish() noexcept -> err::Result<std::optional<Events>> {
    if (fd_watched_) {
        state_->unwatch(fd_);
        fd_watched_ = false;
    }
    if (timer_watched_) {
        state_->unwatch(timer_fd_);
        timer_watched_ = false;
    }
    if (timer_fd_ >= 0) {
        close(timer_fd_);
        timer_fd_ = -1;
    }
    if (error_) {
        return std::unexpected(std::move(*error_));
    }
    if (stopped_) {
        return std::optional<Events>();
    }
    return std::optional(happened_);
}

auto Waiter::fail(err::Error error) noexcept -> void {
    error_ = std::move(error);
    queue();
}

auto Waiter::queue() noexcept -> void {
    if (!queued_) {
        queued_ = true;
        state_->enqueue(this);
    }
}

BeforeWait::BeforeWait(Scheduler scheduler, void* context, void (*run)(void* context) noexcept)
        : state_(scheduler.state_), context_(context), run_(run) {
    state_->add(this);
}

BeforeWait::~BeforeWait() {
    state_->remove(this);
}

auto RunEnvironment::query(ex::get_scheduler_t) const noexcept -> Scheduler {
    return Scheduler(state);
}

auto RunEnvironment::query(ex::get_start_scheduler_t) const noexcept -> Scheduler {
    return Scheduler(state);
}

auto Loop::create() -> err::Result<Loop> {
    const int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd < 0) {
        return err::fail(
            err::SystemCallFailed{.call = "epoll_create1", .code = err::Errno::last()}
        );
    }
    return Loop(std::make_unique<State>(epoll_fd));
}

auto wait(int fd, Events events, std::optional<Deadline> deadline) -> WaitSender {
    return {.fd = fd, .events = events, .deadline = deadline};
}

namespace {

// Closes the fd when it goes, such as with the frame of a stopped coroutine.
struct OwnedFd {
    int fd;

    ~OwnedFd() {
        if (fd >= 0) {
            close(fd);
        }
    }
};

// Passes a stop request on to another stop source.
struct Forward {
    ex::inplace_stop_source* to;

    auto operator()() const noexcept -> void {
        to->request_stop();
    }
};

} // namespace

auto until_ended(Task<> task, ex::inplace_stop_source& end) -> Task<> {
    const auto stop = co_await ex::read_env(ex::get_stop_token);
    const ex::stop_callback_for_t<decltype(stop), Forward> forward(stop, Forward{&end});
    bool stopped = false;
    auto outcome = co_await into_result(
        ex::write_env(std::move(task), ex::prop(ex::get_stop_token, end.get_token()))
        | ex::upon_stopped([&stopped]() noexcept { stopped = true; })
    );
    if (!outcome) {
        co_yield ex::with_error(std::move(outcome).error());
    }
    // Stopped from outside, not by `end`: whatever awaits this has to stop
    // too, not carry on as if the work were done.
    if (stopped && stop.stop_requested()) {
        co_await ex::just_stopped();
    }
}

auto sleep_until(Deadline deadline) -> Task<> {
    // A wait on an fd that never becomes ready ends at its deadline.
    const OwnedFd never{eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    if (never.fd < 0) {
        co_yield ex::with_error(
            err::Error(err::SystemCallFailed{.call = "eventfd", .code = err::Errno::last()})
        );
    }
    auto waited = co_await into_result(wait(never.fd, readable, deadline));
    if (!waited) {
        co_yield ex::with_error(std::move(waited).error());
    }
}

auto Signals::create(std::initializer_list<int> signals) -> err::Result<Signals> {
    sigset_t set;
    sigemptyset(&set);
    for (const int signal : signals) {
        if (sigaddset(&set, signal) != 0) {
            return err::fail(
                err::SystemCallFailed{.call = "sigaddset", .code = err::Errno::last()}
            );
        }
    }
    sigset_t previous;
    // Returns the error number rather than setting errno.
    if (const int code = pthread_sigmask(SIG_BLOCK, &set, &previous); code != 0) {
        return err::fail(err::SystemCallFailed{.call = "pthread_sigmask", .code = {code}});
    }
    std::vector<int> blocked;
    for (const int signal : signals) {
        if (sigismember(&previous, signal) == 0 && !std::ranges::contains(blocked, signal)) {
            blocked.push_back(signal);
        }
    }
    const int fd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    if (fd < 0) {
        const auto code = err::Errno::last();
        release(blocked);
        return err::fail(err::SystemCallFailed{.call = "signalfd", .code = code});
    }
    return Signals(fd, std::move(blocked));
}

Signals::~Signals() {
    // Moved from.
    if (fd_ < 0) {
        return;
    }
    close(fd_);
    release(blocked_);
}

auto Signals::next() const -> Task<Signal> {
    while (true) {
        auto ready = co_await into_result(wait(fd_, readable));
        if (!ready) {
            co_yield ex::with_error(std::move(ready).error());
        }
        signalfd_siginfo info{};
        const auto size = read(fd_, &info, sizeof info);
        if (size >= 0) {
            // signalfd reads whole records.
            contract_assert(static_cast<std::size_t>(size) == sizeof info);
            co_return Signal{
                .number = static_cast<int>(info.ssi_signo),
                .sender = static_cast<std::int32_t>(info.ssi_pid),
            };
        }
        // EAGAIN: something else took the signal first.
        if (errno != EAGAIN && errno != EINTR) {
            co_yield ex::with_error(
                err::Error(err::SystemCallFailed{.call = "read", .code = err::Errno::last()})
            );
        }
    }
}

} // namespace mired::event
