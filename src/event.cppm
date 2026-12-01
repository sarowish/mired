// The event loop: a single-threaded epoll scheduler for C++26
// std::execution, which beman.execution provides until libstdc++ does.
//
// A Loop runs one root sender, normally the daemon's top-level Task, until
// it finishes. Tasks run on the loop, and operations find the loop through
// the awaiting task's environment, so nothing passes it around:
//
//     auto loop = event::Loop::create();
//     const auto outcome = loop->run(daemon::run(options));
//
// Everything runs on the thread that calls Loop::run, stop requests
// included.
//
// Errors travel through std::execution's error channel as err::Error.
// Awaiting a sender that can fail goes through into_result, because a task
// would turn the error into an exception:
//
//     auto ready = co_await event::into_result(event::wait(fd, event::readable));
//     if (!ready) {
//         co_yield ex::with_error(std::move(ready).error());
//     }
export module mired.event;

export import beman.execution;

import std;
import mired.err;

export namespace mired {

// std::execution, as provided by beman.execution; the one place to change
// when libstdc++ ships it.
namespace ex = beman::execution;

} // namespace mired

export namespace mired::event {

class BeforeWait;

} // namespace mired::event

namespace mired::event {

class Waiter;

// What epoll reports an fd's events to: a wait, for its fd or for its
// deadline's timer.
struct Watch {
    Waiter* waiter;
    bool timer;
};

// Something the loop resumes later, from its ready queue.
struct Operation {
    void (*complete)(Operation*) noexcept;
    Operation* next = nullptr;
};

// The loop's state, on the heap so a Loop can move while operations point
// at it.
class State {
public:
    explicit State(int epoll_fd) : epoll_fd_(epoll_fd) {}
    ~State();
    State(const State&) = delete;
    auto operator=(const State&) -> State& = delete;

    // Completes `operation` from the ready queue, after everything queued
    // before it.
    auto enqueue(Operation* operation) noexcept -> void;

    // Has epoll report `fd`'s `events` (epoll flags) to `watch`.
    auto watch(int fd, std::uint32_t events, Watch* watch) noexcept -> err::Result<void>;

    // Stops reporting `fd`, which is still the file it was when watched.
    auto unwatch(int fd) noexcept -> void;

    auto add(BeforeWait* hook) noexcept -> void;
    auto remove(BeforeWait* hook) noexcept -> void;

    // Completes queued operations and waits for events until `done` is set.
    auto run_until(const bool& done) -> void;

private:
    int epoll_fd_;
    Operation* first_ = nullptr;
    Operation* last_ = nullptr;
    // How many fds epoll reports.
    int watched_ = 0;
    // A list linked through the hooks themselves.
    BeforeWait* hooks_ = nullptr;
};

} // namespace mired::event

export namespace mired::event {

class Scheduler;

} // namespace mired::event

namespace mired::event {

template <typename Receiver>
struct WaitOperation;

template <typename Receiver>
struct ScheduleOperation : Operation {
    using operation_state_concept = ex::operation_state_tag;

    Receiver receiver;
    State* state;

    ScheduleOperation(Receiver r, State* s)
            : Operation{.complete = &finish}, receiver(std::move(r)), state(s) {}

    auto start() & noexcept -> void {
        state->enqueue(this);
    }

    static auto finish(Operation* operation) noexcept -> void {
        ex::set_value(std::move(static_cast<ScheduleOperation*>(operation)->receiver));
    }
};

struct ScheduleSender {
    using sender_concept = ex::sender_tag;
    using completion_signatures = ex::completion_signatures<ex::set_value_t()>;

    template <typename...>
    static consteval auto get_completion_signatures() noexcept {
        return completion_signatures{};
    }

    struct Environment {
        State* state;

        template <typename Tag>
        auto query(ex::get_completion_scheduler_t<Tag>) const noexcept -> Scheduler;
    };

    State* state;

    auto get_env() const noexcept -> Environment {
        return {state};
    }

    template <typename Receiver>
    auto connect(Receiver receiver) && -> ScheduleOperation<Receiver> {
        return {std::move(receiver), state};
    }
};

} // namespace mired::event

export namespace mired::event {

// Schedules work on a Loop. Comparable, so std::execution can tell whether
// two operations run on the same loop.
class Scheduler {
public:
    using scheduler_concept = ex::scheduler_tag;

    // Completes from the loop's ready queue, after work already queued.
    auto schedule() const noexcept -> ScheduleSender {
        return {state_};
    }

    // One thread runs everything, so nothing waits on another thread.
    static constexpr auto query(ex::get_forward_progress_guarantee_t) noexcept
        -> ex::forward_progress_guarantee {
        return ex::forward_progress_guarantee::parallel;
    }

    auto operator==(const Scheduler&) const -> bool = default;

private:
    friend class Loop;
    friend struct ScheduleSender::Environment;
    friend struct RunEnvironment;
    template <typename Receiver>
    friend struct WaitOperation;
    friend class BeforeWait;

    explicit Scheduler(State* state) : state_(state) {}

    State* state_;
};

// Calls `run(context)` each time the loop has run everything ready and is
// about to wait for events, for as long as it exists. Work that `run` starts
// runs before the loop waits. The Wayland connection sends its queued
// requests this way, so whatever code made them needn't.
class BeforeWait {
public:
    BeforeWait(Scheduler scheduler, void* context, void (*run)(void* context) noexcept);
    ~BeforeWait();
    BeforeWait(const BeforeWait&) = delete;
    auto operator=(const BeforeWait&) -> BeforeWait& = delete;

private:
    friend class State;

    State* state_;
    void* context_;
    void (*run_)(void* context) noexcept;
    BeforeWait* previous_ = nullptr;
    BeforeWait* next_ = nullptr;
};

// What a Task's environment holds: the loop it runs on, and err::Error as
// its only error.
struct TaskEnvironment {
    using start_scheduler_type = Scheduler;
    using error_types = ex::completion_signatures<ex::set_error_t(err::Error)>;
};

// A coroutine that runs on a Loop. Fails with `co_yield ex::with_error(e)`.
template <typename T = void>
using Task = ex::task<T, TaskEnvironment>;

} // namespace mired::event

namespace mired::event {

template <typename Tag>
auto ScheduleSender::Environment::query(ex::get_completion_scheduler_t<Tag>) const noexcept
    -> Scheduler {
    return Scheduler(state);
}

// The single value a sender completes with: `void` for none.
template <typename... Values>
struct OneValue {
    static_assert(sizeof...(Values) <= 1, "a sender for this must complete with at most one value");
};
template <>
struct OneValue<> {
    using type = void;
};
template <typename Value>
struct OneValue<Value> {
    using type = std::decay_t<Value>;
};

template <typename... Alternatives>
struct OnlyAlternative {
    static_assert(sizeof...(Alternatives) <= 1, "a sender for this must complete in only one way");
};
// No value completion at all, as with ex::just_stopped(): no value.
template <>
struct OnlyAlternative<> {
    using type = void;
};
template <typename Alternative>
struct OnlyAlternative<Alternative> {
    using type = typename Alternative::type;
};

template <typename Sender, typename Environment>
using ValueOf = typename ex::value_types_of_t<Sender, Environment, OneValue, OnlyAlternative>::type;

template <typename... Errors>
struct AllErrErrors : std::bool_constant<(std::same_as<std::decay_t<Errors>, err::Error> && ...)> {
};

template <typename Sender, typename Environment>
concept FailsOnlyWithErrErrors = ex::error_types_of_t<Sender, Environment, AllErrErrors>::value;

template <typename Value, typename Receiver>
struct IntoResultReceiver {
    using receiver_concept = ex::receiver_tag;

    Receiver receiver;

    template <typename... Values>
    auto set_value(Values&&... values) && noexcept -> void {
        ex::set_value(
            std::move(receiver),
            err::Result<Value>(std::in_place, std::forward<Values>(values)...)
        );
    }

    auto set_error(err::Error error) && noexcept -> void {
        ex::set_value(std::move(receiver), err::Result<Value>(std::unexpect, std::move(error)));
    }

    auto set_stopped() && noexcept -> void {
        ex::set_stopped(std::move(receiver));
    }

    auto get_env() const noexcept -> decltype(auto) {
        return ex::get_env(receiver);
    }
};

template <typename Sender>
struct IntoResultSender {
    using sender_concept = ex::sender_tag;

    Sender sender;

    template <typename Self, typename Environment>
    static consteval auto get_completion_signatures() {
        using Value = ValueOf<Sender, Environment>;
        return ex::
            completion_signatures<ex::set_value_t(err::Result<Value>), ex::set_stopped_t()>{};
    }

    template <typename Receiver>
    auto connect(Receiver receiver) && {
        using Environment = ex::env_of_t<Receiver>;
        static_assert(
            FailsOnlyWithErrErrors<Sender, Environment>,
            "into_result only takes senders that fail with err::Error"
        );
        using Value = ValueOf<Sender, Environment>;
        return ex::connect(
            std::move(sender),
            IntoResultReceiver<Value, Receiver>{std::move(receiver)}
        );
    }
};

struct IntoResult : ex::sender_adaptor_closure<IntoResult> {
    template <ex::sender Sender>
    auto operator()(Sender&& sender) const -> IntoResultSender<std::decay_t<Sender>> {
        return {std::forward<Sender>(sender)};
    }
};

// What the root sender sees from Loop::run.
struct RunEnvironment {
    State* state;

    auto query(ex::get_scheduler_t) const noexcept -> Scheduler;
    auto query(ex::get_start_scheduler_t) const noexcept -> Scheduler;
};

template <typename Stored>
struct RunReceiver {
    using receiver_concept = ex::receiver_tag;

    std::optional<err::Result<std::optional<Stored>>>* outcome;
    bool* done;
    State* state;

    template <typename... Values>
    auto set_value(Values&&... values) && noexcept -> void {
        outcome->emplace(std::in_place, std::in_place, std::forward<Values>(values)...);
        *done = true;
    }

    auto set_error(err::Error error) && noexcept -> void {
        outcome->emplace(std::unexpect, std::move(error));
        *done = true;
    }

    auto set_stopped() && noexcept -> void {
        outcome->emplace(std::in_place, std::nullopt);
        *done = true;
    }

    auto get_env() const noexcept -> RunEnvironment {
        return {state};
    }
};

} // namespace mired::event

export namespace mired::event {

// Turns a sender's outcome into a value, so a Task can await it: its value
// becomes an err::Result holding it, its err::Error an err::Result holding
// that, and being stopped stays stopped. Call it, or pipe into it:
// `event::into_result(sender)`, `sender | event::into_result`.
inline constexpr IntoResult into_result{};

// A sender's value as Loop::run reports it: std::monostate for none.
template <typename Sender>
using RunValue = std::conditional_t<
    std::is_void_v<ValueOf<Sender, RunEnvironment>>,
    std::monostate,
    ValueOf<Sender, RunEnvironment>>;

// An epoll event loop.
class Loop {
public:
    static auto create() -> err::Result<Loop>;

    auto scheduler() const noexcept -> Scheduler {
        return Scheduler(state_.get());
    }

    // Runs `sender` until it finishes: its value, its error, or nullopt if
    // it was stopped. Like std::this_thread::sync_wait, without exceptions.
    template <ex::sender Sender>
    auto run(Sender&& sender) -> err::Result<std::optional<RunValue<Sender>>> {
        static_assert(
            FailsOnlyWithErrErrors<Sender, RunEnvironment>,
            "Loop::run only takes senders that fail with err::Error"
        );
        std::optional<err::Result<std::optional<RunValue<Sender>>>> outcome;
        bool done = false;
        auto operation = ex::connect(
            std::forward<Sender>(sender),
            RunReceiver<RunValue<Sender>>{&outcome, &done, state_.get()}
        );
        ex::start(operation);
        state_->run_until(done);
        return std::move(*outcome);
    }

private:
    explicit Loop(std::unique_ptr<State> state) : state_(std::move(state)) {}

    std::unique_ptr<State> state_;
};

} // namespace mired::event

export namespace mired::event {

class Events;

} // namespace mired::event

namespace mired::event {

consteval auto event_bit(int bit) -> Events;

} // namespace mired::event

export namespace mired::event {

// Things that can happen to an fd.
class Events {
public:
    // None.
    constexpr Events() = default;

    constexpr auto empty() const -> bool {
        return bits_ == 0;
    }

    // Whether everything in `events` is in this set.
    constexpr auto contains(Events events) const -> bool {
        return (bits_ & events.bits_) == events.bits_;
    }

    constexpr auto operator|(Events events) const -> Events {
        return Events(static_cast<std::uint8_t>(bits_ | events.bits_));
    }

    constexpr auto operator==(const Events&) const -> bool = default;

private:
    friend consteval auto event_bit(int bit) -> Events;

    explicit constexpr Events(std::uint8_t bits) : bits_(bits) {}

    std::uint8_t bits_ = 0;
};

} // namespace mired::event

namespace mired::event {

consteval auto event_bit(int bit) -> Events {
    return Events(static_cast<std::uint8_t>(1U << bit));
}

} // namespace mired::event

export namespace mired::event {

// There is something to read, or end of file.
inline constexpr Events readable = event_bit(0);
// Writing won't block.
inline constexpr Events writable = event_bit(1);
// The other end hung up, or a socket's peer shut down its writing side.
inline constexpr Events hangup = event_bit(2);
// An error is pending on the fd.
inline constexpr Events error = event_bit(3);

// When a wait gives up, on std::chrono::steady_clock: Linux's
// CLOCK_MONOTONIC.
using Deadline = std::chrono::steady_clock::time_point;

} // namespace mired::event

namespace mired::event {

// The part of a wait that doesn't depend on its receiver: it watches the fd
// and the deadline's timer, and records the outcome until the loop
// completes the wait from its ready queue.
class Waiter : public Operation {
public:
    Waiter(
        State* state,
        int fd,
        Events events,
        std::optional<Deadline> deadline,
        void (*completion)(Operation*) noexcept
    )
            : Operation{.complete = completion}, state_(state), fd_(fd), events_(events),
              deadline_(deadline) {}

    Waiter(const Waiter&) = delete;
    auto operator=(const Waiter&) -> Waiter& = delete;

    // Starts watching the fd and the deadline, or queues the failure.
    auto watch() noexcept -> void;

    // What epoll reported: the fd's events, or the timer expiring.
    auto ready(bool timer, std::uint32_t events) noexcept -> void;

    // A stop request: queues completion as stopped, unless the wait already
    // has an outcome.
    auto stop() noexcept -> void;

    // Stops watching, and gives the outcome: what happened, the error, or
    // nullopt if stopped.
    auto finish() noexcept -> err::Result<std::optional<Events>>;

private:
    auto fail(err::Error error) noexcept -> void;
    auto queue() noexcept -> void;

    State* state_;
    int fd_;
    Events events_;
    std::optional<Deadline> deadline_;
    Watch fd_watch_{.waiter = this, .timer = false};
    Watch timer_watch_{.waiter = this, .timer = true};
    int timer_fd_ = -1;
    bool fd_watched_ = false;
    bool timer_watched_ = false;

    bool queued_ = false;
    bool stopped_ = false;
    std::optional<err::Error> error_;
    Events happened_;
};

template <typename Receiver>
struct WaitOperation : Waiter {
    using operation_state_concept = ex::operation_state_tag;

    struct OnStop {
        Waiter* waiter;

        auto operator()() const noexcept -> void {
            waiter->stop();
        }
    };

    using StopToken = ex::stop_token_of_t<ex::env_of_t<Receiver>>;

    Receiver receiver;
    std::optional<ex::stop_callback_for_t<StopToken, OnStop>> on_stop;

    WaitOperation(Receiver r, int fd, Events events, std::optional<Deadline> deadline)
            : Waiter(ex::get_scheduler(ex::get_env(r)).state_, fd, events, deadline, &finish),
              receiver(std::move(r)) {}

    auto start() & noexcept -> void {
        if constexpr (!ex::unstoppable_token<StopToken>) {
            // Calls stop() right away if stop was already requested.
            on_stop.emplace(ex::get_stop_token(ex::get_env(receiver)), OnStop{this});
        }
        watch();
    }

    static auto finish(Operation* operation) noexcept -> void {
        auto& self = static_cast<WaitOperation&>(static_cast<Waiter&>(*operation));
        self.on_stop.reset();
        auto outcome = self.Waiter::finish();
        if (!outcome) {
            ex::set_error(std::move(self.receiver), std::move(outcome).error());
        } else if (*outcome) {
            ex::set_value(std::move(self.receiver), **outcome);
        } else {
            ex::set_stopped(std::move(self.receiver));
        }
    }
};

struct WaitSender {
    using sender_concept = ex::sender_tag;
    using completion_signatures = ex::completion_signatures<
        ex::set_value_t(Events),
        ex::set_error_t(err::Error),
        ex::set_stopped_t()>;

    template <typename...>
    static consteval auto get_completion_signatures() noexcept {
        return completion_signatures{};
    }

    int fd;
    Events events;
    std::optional<Deadline> deadline;

    template <typename Receiver>
    auto connect(Receiver receiver) && -> WaitOperation<Receiver> {
        static_assert(
            std::same_as<
                std::remove_cvref_t<decltype(ex::get_scheduler(ex::get_env(receiver)))>,
                Scheduler>,
            "event::wait has to run on an event::Loop"
        );
        return {std::move(receiver), fd, events, deadline};
    }
};

} // namespace mired::event

export namespace mired::event {

// Waits until one of `events` happens to `fd`, or until `deadline` passes,
// and completes with what happened: empty if the deadline passed first.
// hangup and error end every wait, asked for or not, because epoll always
// reports them; asking for hangup also catches a socket's peer shutting
// down its writing side. One wait per fd at a time, and the fd stays open
// until the wait completes.
//
// Defined in event.cpp: GCC 16 fails to link an inline function with
// contracts from the files that import its module.
auto wait(int fd, Events events, std::optional<Deadline> deadline = std::nullopt)
    -> WaitSender pre(fd >= 0) pre(!events.empty());

// Completes once `deadline` has passed.
auto sleep_until(Deadline deadline) -> Task<>;

// Runs `task` until `end` is asked to stop, or until this is stopped: for
// running a service, such as a connection, alongside work that ends it.
// Ended by `end`, it succeeds; stopped from outside, it's stopped.
auto until_ended(Task<> task, ex::inplace_stop_source& end) -> Task<>;

// A signal that arrived, and who sent it.
struct Signal {
    int number;
    // The sending process, or 0 if it was the kernel, as for Ctrl-C in a
    // terminal.
    std::int32_t sender;
};

// Takes over some signals: blocks them for the calling thread and reads
// them from a signalfd, so a Task can wait for them. Destroying it discards
// those that arrived unread and unblocks the ones it blocked. Child
// processes inherit blocked signals, so have to be started with these
// unblocked.
class Signals {
public:
    static auto create(
        std::initializer_list<int> signals
    )
        -> err::Result<Signals> pre(
            signals.size() > 0
        );

    ~Signals();
    Signals(Signals&& other) noexcept
            : fd_(std::exchange(other.fd_, -1)), blocked_(std::move(other.blocked_)) {}
    auto operator=(Signals&&) -> Signals& = delete;

    // The next signal to arrive. The Signals has to outlive the task.
    auto next() const -> Task<Signal>;

private:
    Signals(int fd, std::vector<int> blocked) : fd_(fd), blocked_(std::move(blocked)) {}

    int fd_;
    // Those of the signals that weren't blocked before.
    std::vector<int> blocked_;
};

} // namespace mired::event
