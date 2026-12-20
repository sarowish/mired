module;

#include <sys/eventfd.h>
#include <unistd.h>

module mired.transition;

import std;
import mired.backend;
import mired.color;
import mired.err;
import mired.event;

namespace mired::transition {

namespace {

auto mired(const color::Temperature& temperature) -> double {
    return 1e6 / static_cast<double>(temperature.kelvin());
}

// How far apart two looks are, in steps: the largest move of any part over
// its step, identity counting as the default look.
auto steps_between(const backend::Look& a, const backend::Look& b, const Steps& steps) -> double {
    const auto first = on_screen(a);
    const auto second = on_screen(b);
    const auto lightness = [](const color::Brightness& brightness) {
        return static_cast<double>(brightness.percent());
    };
    const auto log_gamma = [](const color::Gamma& gamma) {
        return std::log(gamma.value());
    };
    return std::max(
        {
            std::abs(mired(first.temperature) - mired(second.temperature)) / steps.mired,
            std::abs(lightness(first.brightness) - lightness(second.brightness)) / steps.lightness,
            std::abs(log_gamma(first.gamma) - log_gamma(second.gamma)) / steps.log_gamma,
        }
    );
}

struct OwnedFd {
    int fd;

    ~OwnedFd() {
        if (fd >= 0) {
            close(fd);
        }
    }
};

// Clears the Driver's wake fd when run() ends, however it ends.
struct Detach {
    int* fd;

    ~Detach() {
        *fd = -1;
    }
};

} // namespace

auto ease(double t) -> double {
    return t * t * (3 - 2 * t);
}

auto Transition::at(Clock::time_point now) const -> backend::Look {
    if (now >= ends()) {
        return to_;
    }
    const auto elapsed = std::chrono::duration<double>(now - start_);
    const double t = std::clamp(elapsed / std::chrono::duration<double>(duration_), 0.0, 1.0);
    const double eased = ease(t);
    return {
        .identity = false,
        .temperature = color::mix(from_.temperature, to_.temperature, eased),
        .brightness = color::mix(from_.brightness, to_.brightness, eased),
        .gamma = color::mix(from_.gamma, to_.gamma, eased),
    };
}

auto Transition::distance(
    const backend::Look& shown,
    const Steps& steps,
    Clock::time_point now
) const -> double {
    const auto frame = at(now);
    if (frame.identity != shown.identity) {
        return std::numeric_limits<double>::infinity();
    }
    return steps_between(frame, shown, steps);
}

auto Transition::worth_sending(
    const backend::Look& shown,
    const Steps& steps,
    Clock::time_point from
) const -> Clock::time_point {
    if (from >= ends() || distance(shown, steps, from) >= 1) {
        return from;
    }
    // Each part of the look only moves away from `shown`, a frame of this
    // transition or its start, so the largest of their distances grows with
    // time: bisect for where it reaches a step, or find it never does before
    // the end.
    auto before = from;
    auto after = ends() - std::chrono::milliseconds(1);
    if (distance(shown, steps, after) < 1) {
        return ends();
    }
    while (after - before > std::chrono::milliseconds(1)) {
        const auto middle = before + (after - before) / 2;
        if (distance(shown, steps, middle) >= 1) {
            after = middle;
        } else {
            before = middle;
        }
    }
    return after;
}

auto Driver::due(Clock::time_point now) const -> Clock::time_point {
    const auto earliest = sent_ ? std::max(now, *sent_ + interval_) : now;
    return transition_->worth_sending(shown_, steps_, earliest);
}

auto Driver::request(backend::Look target, std::chrono::milliseconds duration) -> void {
    target = on_screen(target);
    move_to(target, duration);
    // After any frame for it has gone out, so the outputs join at the
    // frame on screen.
    if (!target.identity) {
        screen_.reacquire_lost(screen_.driven);
    }
}

auto Driver::move_to(const backend::Look& target, std::chrono::milliseconds duration) -> void {
    if (target == shown_) {
        // The outputs show it already: whatever was on its way is called off.
        transition_.reset();
        wake();
        return;
    }
    // A move of at most a step shows nothing on the way, only the jump at
    // its end, so the wait would hold the outputs for nothing: as when
    // giving them back from the default look.
    if (steps_between(target, shown_, steps_) <= 1) {
        duration = std::chrono::milliseconds(0);
    }
    const auto now = Clock::now();
    // A transition already on its way to `target` that arrives within
    // `duration` carries on: restarting it would only slow it down, and a
    // client repeating the same request, as a held key does, would keep it
    // from ever arriving.
    const bool carry_on =
        transition_ && transition_->to() == target && transition_->ends() <= now + duration;
    if (!carry_on) {
        transition_.emplace(shown_, target, now, duration);
    }
    if (!in_flight_ && due(now) <= now) {
        tick(now);
    }
    wake();
}

auto Driver::tick(Clock::time_point now) -> void {
    const auto frame = transition_->at(now);
    if (frame != shown_) {
        screen_.apply(screen_.driven, frame);
        shown_ = frame;
        in_flight_ = true;
    }
    // Even when nothing went out, so a frame that rounds to the one shown
    // waits for the next interval instead of being tried again at once.
    sent_ = now;
    if (now >= transition_->ends()) {
        transition_.reset();
    }
}

auto Driver::wake() -> void {
    if (wake_fd_ < 0) {
        return;
    }
    const std::uint64_t one = 1;
    // Fails only if the counter is about to overflow, when run() is due to
    // look anyway.
    [[maybe_unused]] const auto written = write(wake_fd_, &one, sizeof one);
}

auto Driver::run() -> event::Task<> {
    return drive(false);
}

auto Driver::finish() -> event::Task<> {
    return drive(true);
}

auto Driver::drive(bool until_done) -> event::Task<> {
    const OwnedFd woken{eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    if (woken.fd < 0) {
        co_yield ex::with_error(
            err::Error(err::SystemCallFailed{.call = "eventfd", .code = err::Errno::last()})
        );
    }
    wake_fd_ = woken.fd;
    const Detach detach{&wake_fd_};

    while (!until_done || transition_ || in_flight_) {
        // Nothing goes out until the compositor has the last frame; a
        // request meanwhile only replaces the transition.
        if (in_flight_) {
            auto settled = co_await event::into_result(screen_.settled(screen_.driven));
            if (!settled) {
                co_yield ex::with_error(std::move(settled).error());
            }
            in_flight_ = false;
            continue;
        }
        std::optional<Clock::time_point> deadline;
        if (transition_) {
            const auto now = Clock::now();
            if (const auto when = due(now); when > now) {
                deadline = when;
            } else {
                tick(now);
                continue;
            }
        }
        auto events = co_await event::into_result(event::wait(woken.fd, event::readable, deadline));
        if (!events) {
            co_yield ex::with_error(std::move(events).error());
        }
        if (events->contains(event::readable)) {
            std::uint64_t count = 0;
            [[maybe_unused]] const auto read_bytes = read(woken.fd, &count, sizeof count);
        }
    }
}

} // namespace mired::transition
