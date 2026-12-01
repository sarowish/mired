module;

#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "dbus/sd-bus.h"

module mired.test.systemd;

import std;
import mired.dbus;
import mired.event;

namespace mired::test {

namespace {

struct UnrefSlot {
    auto operator()(sd_bus_slot* slot) const noexcept -> void {
        sd_bus_slot_unref(slot);
    }
};

} // namespace

struct Manager::State {
    std::string runtime_dir;
    std::string socket_path;
    int listening = -1;
    std::vector<Job> jobs;
    bool ignoring = false;
    bool silent = false;
};

namespace {

using State = Manager::State;

auto list_jobs(State& state, sd_bus_message* call) -> int {
    sd_bus_message* reply = nullptr;
    if (const int result = sd_bus_message_new_method_return(call, &reply); result < 0) {
        return result;
    }
    const std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)> owned(
        reply,
        &sd_bus_message_unref
    );
    int result = sd_bus_message_open_container(reply, 'a', "(usssoo)");
    std::uint32_t id = 1;
    for (const auto& job : state.jobs) {
        if (result < 0) {
            return result;
        }
        const auto job_path = std::format("/org/freedesktop/systemd1/job/{}", id);
        result = sd_bus_message_append(
            reply,
            "(usssoo)",
            id,
            job.unit.c_str(),
            job.type.c_str(),
            "waiting",
            job_path.c_str(),
            "/org/freedesktop/systemd1/unit/test"
        );
        ++id;
    }
    if (result < 0 || (result = sd_bus_message_close_container(reply)) < 0) {
        return result;
    }
    return sd_bus_send(nullptr, reply, nullptr);
}

auto handle_manager(sd_bus_message* message, void* userdata, sd_bus_error*) -> int {
    auto& state = *static_cast<State*>(userdata);
    if (sd_bus_message_is_method_call(message, "org.freedesktop.systemd1.Manager", "ListJobs") > 0)
    {
        // Handled, but never answered.
        if (state.ignoring) {
            return 1;
        }
        return list_jobs(state, message);
    }
    return 0;
}

} // namespace

Manager::Manager() : state_(std::make_unique<State>()) {
    auto pattern = (std::filesystem::temp_directory_path() / "mired-test-XXXXXX").string();
    const char* made = mkdtemp(pattern.data());
    contract_assert(made != nullptr);
    state_->runtime_dir = pattern;
    std::filesystem::create_directory(state_->runtime_dir + "/systemd");
    state_->socket_path = state_->runtime_dir + "/systemd/private";

    state_->listening = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    contract_assert(state_->listening >= 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    contract_assert(state_->socket_path.size() < sizeof address.sun_path);
    std::ranges::copy(state_->socket_path, address.sun_path);
    const int bound =
        bind(state_->listening, reinterpret_cast<const sockaddr*>(&address), sizeof address);
    const int listened = listen(state_->listening, 1);
    contract_assert(bound == 0 && listened == 0);
}

Manager::~Manager() {
    close(state_->listening);
    std::error_code ignored;
    std::filesystem::remove_all(state_->runtime_dir, ignored);
}

auto Manager::runtime_dir() const -> const std::string& {
    return state_->runtime_dir;
}

auto Manager::set_jobs(std::vector<Job> jobs) -> void {
    state_->jobs = std::move(jobs);
}

auto Manager::ignore_calls() -> void {
    state_->ignoring = true;
}

auto Manager::stay_silent() -> void {
    state_->silent = true;
}

auto Manager::run() -> event::Task<> {
    auto ready = co_await event::into_result(event::wait(state_->listening, event::readable));
    if (!ready) {
        co_yield ex::with_error(std::move(ready).error());
    }
    const int fd = accept4(state_->listening, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    contract_assert(fd >= 0);
    if (state_->silent) {
        // Closed when stopped, which is how this ends.
        const struct Closing {
            int fd;

            ~Closing() {
                close(fd);
            }
        } closing{fd};
        co_await event::sleep_until(std::chrono::steady_clock::now() + std::chrono::hours(1));
        co_return;
    }

    sd_bus* raw = nullptr;
    const int created = sd_bus_new(&raw);
    contract_assert(created >= 0);
    auto bus = dbus::Bus::adopt(raw);
    // The manager's end of a private connection: it authenticates the
    // client, with no bus in between.
    sd_id128_t id{};
    id.bytes[0] = 1;
    const int fd_set = sd_bus_set_fd(raw, fd, fd);
    const int server_set = sd_bus_set_server(raw, 1, id);
    const int started = sd_bus_start(raw);
    contract_assert(fd_set >= 0 && server_set >= 0 && started >= 0);
    sd_bus_slot* slot = nullptr;
    const int added =
        sd_bus_add_object(raw, &slot, "/org/freedesktop/systemd1", &handle_manager, state_.get());
    contract_assert(added >= 0);
    // Before the connection: its callback would see a freed State.
    const std::unique_ptr<sd_bus_slot, UnrefSlot> owned(slot);

    auto served = co_await event::into_result(bus.run());
    // The client hanging up is how a connection ends here.
    if (!served && bus.is_open()) {
        co_yield ex::with_error(std::move(served).error());
    }
}

} // namespace mired::test
