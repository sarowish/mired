// Running a test's body on a Loop alongside the services it talks to, such
// as a fake compositor and the connection to it:
//
//     test::run_with(loop, body(), compositor.run(), connection.run());
export module mired.test.run;

import std;
import mired.err;
import mired.event;

namespace mired::test {

// Runs `body`, then stops the services, whether `body` succeeded or failed:
// they have their own stop token, which run_with's when_all can't reach.
auto stopping(event::Task<> body, ex::inplace_stop_source& stop) -> event::Task<>;

} // namespace mired::test

export namespace mired::test {

// Runs `body` while `services` run, and stops them once `body` has succeeded
// or failed. (A `body` that is stopped would leave them running; tests don't
// stop theirs.)
template <typename... Services>
auto run_with(
    event::Loop& loop,
    event::Task<> body,
    Services... services
) -> err::Result<std::optional<std::monostate>> {
    ex::inplace_stop_source stop;
    auto running = ex::write_env(
                       ex::when_all(std::move(services)...),
                       ex::prop(ex::get_stop_token, stop.get_token())
                   )
                   | ex::upon_stopped([]() noexcept {});
    auto then_stop = stopping(std::move(body), stop);
    return loop.run(ex::when_all(std::move(running), std::move(then_stop)));
}

} // namespace mired::test
