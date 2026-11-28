module mired.test.run;

import std;
import mired.err;
import mired.event;

namespace mired::test {

auto stopping(event::Task<> body, ex::inplace_stop_source& stop) -> event::Task<> {
    auto outcome = co_await event::into_result(std::move(body));
    stop.request_stop();
    if (!outcome) {
        co_yield ex::with_error(std::move(outcome).error());
    }
}

} // namespace mired::test
