module;

#include <sys/socket.h>
#include <unistd.h>
#include <wayland-server.h>
#include <wlr-gamma-control-unstable-v1-server-protocol.h>

module mired.test.compositor;

import std;
import mired.err;
import mired.event;

namespace mired::test {

struct Compositor::State {
    struct Output {
        State* state;
        OutputSpec spec;
        wl_global* global = nullptr;
    };

    wl_display* display = nullptr;
    wl_client* client = nullptr;
    int client_fd = -1;
    std::vector<std::unique_ptr<Output>> outputs;
    wl_resource* last_output = nullptr;
    int released = 0;
};

namespace {

using State = Compositor::State;

auto state_of(wl_resource* resource) -> State& {
    return *static_cast<State*>(wl_resource_get_user_data(resource));
}

const struct wl_output_interface output_requests = {
    .release =
        [](wl_client*, wl_resource* resource) {
            ++state_of(resource).released;
            wl_resource_destroy(resource);
        },
};

auto output_destroyed(wl_resource* resource) -> void {
    auto& state = state_of(resource);
    if (state.last_output == resource) {
        state.last_output = nullptr;
    }
}

auto bind_output(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) -> void {
    auto& output = *static_cast<State::Output*>(data);
    wl_resource* resource =
        wl_resource_create(client, &wl_output_interface, static_cast<int>(version), id);
    wl_resource_set_implementation(resource, &output_requests, output.state, &output_destroyed);
    output.state->last_output = resource;
    if (version >= WL_OUTPUT_NAME_SINCE_VERSION) {
        wl_output_send_name(resource, output.spec.name.c_str());
    }
    if (version >= WL_OUTPUT_DESCRIPTION_SINCE_VERSION) {
        wl_output_send_description(resource, output.spec.description.c_str());
    }
    if (version >= WL_OUTPUT_DONE_SINCE_VERSION) {
        wl_output_send_done(resource);
    }
}

const struct zwlr_gamma_control_v1_interface gamma_control_requests = {
    .set_gamma = [](wl_client*, wl_resource*, std::int32_t fd) { close(fd); },
    .destroy = [](wl_client*, wl_resource* resource) { wl_resource_destroy(resource); },
};

const struct zwlr_gamma_control_manager_v1_interface gamma_manager_requests = {
    .get_gamma_control =
        [](wl_client* client, wl_resource* manager, std::uint32_t id, wl_resource*) {
            wl_resource* control = wl_resource_create(
                client,
                &zwlr_gamma_control_v1_interface,
                wl_resource_get_version(manager),
                id
            );
            wl_resource_set_implementation(control, &gamma_control_requests, nullptr, nullptr);
        },
    .destroy = [](wl_client*, wl_resource* resource) { wl_resource_destroy(resource); },
};

auto bind_gamma_manager(wl_client* client, void*, std::uint32_t version, std::uint32_t id) -> void {
    wl_resource* resource = wl_resource_create(
        client,
        &zwlr_gamma_control_manager_v1_interface,
        static_cast<int>(version),
        id
    );
    wl_resource_set_implementation(resource, &gamma_manager_requests, nullptr, nullptr);
}

} // namespace

Compositor::Compositor() : state_(std::make_unique<State>()) {
    state_->display = wl_display_create();
    std::array<int, 2> fds{};
    const int paired = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds.data());
    contract_assert(paired == 0);
    state_->client = wl_client_create(state_->display, fds[0]);
    state_->client_fd = fds[1];
}

Compositor::~Compositor() {
    if (state_->client_fd >= 0) {
        close(state_->client_fd);
    }
    // wl_display_destroy leaves clients alone.
    wl_display_destroy_clients(state_->display);
    wl_display_destroy(state_->display);
}

auto Compositor::take_client_fd() -> int {
    return std::exchange(state_->client_fd, -1);
}

auto Compositor::run() -> event::Task<> {
    wl_display* display = state_->display;
    wl_event_loop* loop = wl_display_get_event_loop(display);
    const auto scheduler = co_await ex::read_env(ex::get_scheduler);
    const event::BeforeWait flush(scheduler, display, [](void* context) noexcept {
        wl_display_flush_clients(static_cast<wl_display*>(context));
    });
    while (true) {
        auto ready =
            co_await event::into_result(event::wait(wl_event_loop_get_fd(loop), event::readable));
        if (!ready) {
            co_yield ex::with_error(std::move(ready).error());
        }
        wl_event_loop_dispatch(loop, 0);
    }
}

auto Compositor::add_output(OutputSpec spec) -> std::uint32_t {
    auto& output = *state_->outputs.emplace_back(
        std::make_unique<State::Output>(State::Output{.state = state_.get(),
            .spec = std::move(spec)})
    );
    output.global = wl_global_create(
        state_->display,
        &wl_output_interface,
        static_cast<int>(output.spec.version),
        &output,
        &bind_output
    );
    return wl_global_get_name(output.global, state_->client);
}

auto Compositor::remove_output(std::uint32_t name) -> void {
    for (const auto& output : state_->outputs) {
        if (wl_global_get_name(output->global, state_->client) == name) {
            // Destroyed with the display, after clients have seen it go.
            wl_global_remove(output->global);
        }
    }
}

auto Compositor::add_gamma_manager() -> void {
    wl_global_create(
        state_->display,
        &zwlr_gamma_control_manager_v1_interface,
        1,
        nullptr,
        &bind_gamma_manager
    );
}

auto Compositor::released_outputs() const -> int {
    return state_->released;
}

auto Compositor::fail_last_output(std::uint32_t code) -> std::uint32_t {
    contract_assert(state_->last_output != nullptr);
    const auto id = wl_resource_get_id(state_->last_output);
    wl_resource_post_error(state_->last_output, code, "failed by the test");
    return id;
}

auto Compositor::disconnect() -> void {
    wl_client_destroy(std::exchange(state_->client, nullptr));
}

} // namespace mired::test
