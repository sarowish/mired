// Transitions: moving the outputs from one look to another over time
// instead of all at once.
//
// A Transition goes from the look on screen to a target over a fixed
// duration. A Driver puts transitions on a backend: it sends a frame only
// once the look has moved far enough to be worth showing, never while the
// compositor still has the last one, and starts each new transition from
// the last frame it sent, so a change that arrives mid-transition never
// jumps.
//
//     transition::Driver driver(transition::Screen::of(backend));
//     driver.request(look, std::chrono::milliseconds(500));
//     co_await driver.run(); // alongside, until stopped
export module mired.transition;

import std;
import mired.backend;
import mired.color;
import mired.err;
import mired.event;

export namespace mired::transition {

using Clock = std::chrono::steady_clock;

// How often a Driver sends frames at most: 60 a second. There's nothing to
// synchronise with, since gamma ramps belong to no surface.
inline constexpr Clock::duration frame_interval =
    std::chrono::round<Clock::duration>(std::chrono::duration<double>(1) / 60);

// How far each part of the look moves between a transition's frames: about
// half the smallest change that shows, so the jumps between frames don't.
// More frames would only cost: niri blocks its main thread for a refresh or
// two on every ramp. A frame is worth sending once any part has moved its
// step.
struct Steps {
    // In mired: half the smallest change seen in a rough check by eye
    // (6 mired).
    double mired = 3;
    // In L*: about half the smallest colour difference people see (a
    // ΔE*ab of about 2.3), and brightness's own resolution.
    double lightness = 1;
    // In ln γ: 1 L* on the grey that gamma moves most, whatever the gamma,
    // since its L* changes by at most 116/e per unit of ln γ.
    double log_gamma = std::numbers::e / 116;
};

struct [[=err::display(
    "{duration_ms} ms isn't a transition duration: it takes 0 or more, or -1 for the default"
)]]
InvalidDuration {
    std::int32_t duration_ms;
};

// How far a transition has moved `t` of the way through its time: starting
// and stopping gently, fastest halfway (smoothstep, t²(3 − 2t)). It suits
// transitions of about a second; much longer ones may look better with a
// curve that gets going sooner.
auto ease(double t) -> double pre(0 <= t && t <= 1);

// `look` as the outputs show it. An identity look keeps its values for when
// identity goes off, but on screen every identity look is the same, so it
// becomes the default one.
constexpr auto on_screen(const backend::Look& look) -> backend::Look {
    return look.identity ? backend::Look{} : look;
}

// A move from one look to another, starting at `start` and taking
// `duration`.
class Transition {
public:
    Transition(
        backend::Look from,
        backend::Look to,
        Clock::time_point start,
        std::chrono::milliseconds duration
    )
            : from_(on_screen(from)), to_(on_screen(to)), start_(start), duration_(duration) {}

    auto to() const -> const backend::Look& {
        return to_;
    }

    // When it reaches its target.
    auto ends() const -> Clock::time_point {
        return start_ + duration_;
    }

    // The frame for `now`: from the end on, the target itself; before
    // that, a look between the two, eased, with the temperature mixed in
    // mired, the brightness in L* and the gamma in ln γ, and identity
    // counting as the default look. Only the end can be identity, so
    // leaving or reaching identity holds the outputs until then.
    auto at(Clock::time_point now) const -> backend::Look;

    // When the next frame is worth sending, `shown` being the last one sent:
    // the first time from `from` on that any part of its look is a step of
    // `steps` from `shown`'s, at once if the outputs have to be taken or
    // given back, and at the end at the latest. Exact to a millisecond.
    auto worth_sending(const backend::Look& shown, const Steps& steps, Clock::time_point from) const
        -> Clock::time_point;

private:
    // How far, in steps, the frame for `now` is from `shown`. Infinite when
    // one of the two is identity and the other isn't: taking the outputs or
    // giving them back always needs a frame, however close the looks.
    auto distance(const backend::Look& shown, const Steps& steps, Clock::time_point now) const
        -> double;

    backend::Look from_;
    backend::Look to_;
    Clock::time_point start_;
    std::chrono::milliseconds duration_;
};

// What a Driver drives: a backend, behind function pointers so the Driver
// isn't a template.
struct Screen {
    void* driven;
    void (*apply)(void* driven, const backend::Look& look);
    void (*reacquire_lost)(void* driven);
    event::Task<> (*settled)(void* driven);

    template <backend::Backend Backend>
    static auto of(Backend& driven) -> Screen {
        return {
            .driven = &driven,
            .apply =
                [](void* pointer, const backend::Look& look) {
                    static_cast<Backend*>(pointer)->apply(look);
                },
            .reacquire_lost =
                [](void* pointer) { static_cast<Backend*>(pointer)->reacquire_lost(); },
            .settled = [](void* pointer) { return static_cast<Backend*>(pointer)->settled(); },
        };
    }
};

// Moves a backend's outputs from look to look in transitions. It assumes
// they start with the compositor's own gamma (identity).
//
// A frame goes out once any part of the look has moved its step of `steps`
// since the last one, at most once per `interval`, and never while the
// compositor still has the last one, so a compositor that's slow to take
// ramps gets them no faster than it can. The target goes out at the end,
// and instant requests as soon as those last two allow. A move of at most a
// step goes out as an instant one.
class Driver {
public:
    explicit Driver(Screen screen, Clock::duration interval = frame_interval, Steps steps = {})
            : screen_(screen), interval_(interval), steps_(steps) {}

    Driver(const Driver&) = delete;
    auto operator=(const Driver&) -> Driver& = delete;

    // Moves the outputs to `target`, over `duration` from the last frame
    // sent; 0 changes them at once, as does a move of at most a step,
    // identity counting as the default look. If the outputs show `target`
    // already, any transition still on its way is called off. A transition
    // already headed for `target` carries on if it gets there within
    // `duration`; otherwise the outputs start again from the last frame
    // sent, so no request makes them arrive later than it asks.
    // A frame that's due goes out now, unless the compositor still has the
    // last one, so it's already with the backend when this returns; run()
    // sends the rest.
    // Unless `target` is identity, it also asks the backend to take back
    // the outputs whose control was lost: a change that needs them is the
    // time to try again, while one that gives them up has nothing to show
    // on them.
    auto request(
        backend::Look target,
        std::chrono::milliseconds duration
    )
        -> void pre(
            duration >= std::chrono::milliseconds(0)
        );

    // When the transition under way reaches its target; nullopt if there's
    // none.
    auto ends() const -> std::optional<Clock::time_point> {
        if (!transition_) {
            return std::nullopt;
        }
        return transition_->ends();
    }

    // Sends transitions' frames as they come due, each once the compositor
    // has the last, until stopped. The Driver has to outlive it, and only
    // one can run at a time.
    auto run() -> event::Task<>;

    // As run(), but completes once the outputs show the target and the
    // compositor has it: for a last transition, with run() no longer
    // running.
    auto finish() -> event::Task<>;

private:
    // When the next frame is due, from `now` on.
    auto due(Clock::time_point now) const -> Clock::time_point;

    // request() without taking back lost outputs.
    auto move_to(const backend::Look& target, std::chrono::milliseconds duration) -> void;

    // run() and finish(): until stopped, or until `until_done` and done.
    auto drive(bool until_done) -> event::Task<>;

    // Sends the frame for `now` unless the outputs show it already.
    auto tick(Clock::time_point now) -> void;

    // Has run() look again at what's due.
    auto wake() -> void;

    Screen screen_;
    Clock::duration interval_;
    Steps steps_;
    // The last frame sent, and when.
    backend::Look shown_{};
    std::optional<Clock::time_point> sent_;
    // Whether the compositor may still be taking the last frame: until
    // run() has seen the backend settle after it.
    bool in_flight_ = false;
    std::optional<Transition> transition_;
    // run()'s eventfd while it runs, otherwise -1.
    int wake_fd_ = -1;
};

} // namespace mired::transition
