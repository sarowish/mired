module;

#include <errno.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-server.h>
#include <wlr-gamma-control-unstable-v1-server-protocol.h>

module mired.test.compositor;

import std;
import mired.err;
import mired.event;
import mired.wayland;

namespace mired::test {

struct Compositor::State {
    struct Output {
        State* state;
        OutputSpec spec;
        wl_global* global = nullptr;
    };

    struct GammaControl {
        State* state;
        Output* output;
        wl_resource* resource;
    };

    wl_display* display = nullptr;
    wl_client* client = nullptr;
    int client_fd = -1;
    std::vector<std::unique_ptr<Output>> outputs;
    std::vector<std::unique_ptr<GammaControl>> controls;
    std::vector<Upload> uploads;
    ReadStyle style = ReadStyle::niri;
    wl_resource* last_output = nullptr;
    int released = 0;
};

namespace {

using State = Compositor::State;

auto output_of(wl_resource* resource) -> State::Output& {
    return *static_cast<State::Output*>(wl_resource_get_user_data(resource));
}

const struct wl_output_interface output_requests = {
    .release =
        [](wl_client*, wl_resource* resource) {
            ++output_of(resource).state->released;
            wl_resource_destroy(resource);
        },
};

auto output_destroyed(wl_resource* resource) -> void {
    auto& state = *output_of(resource).state;
    if (state.last_output == resource) {
        state.last_output = nullptr;
    }
}

auto bind_output(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) -> void {
    auto& output = *static_cast<State::Output*>(data);
    wl_resource* resource =
        wl_resource_create(client, &wl_output_interface, static_cast<int>(version), id);
    wl_resource_set_implementation(resource, &output_requests, &output, &output_destroyed);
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

// Reads `size` bytes from `fd` into `out`, from the current offset or, with
// `offset`, from there. Fails on errors and on ending early.
auto read_exactly(int fd, std::byte* out, std::size_t size, std::optional<off_t> offset) -> bool {
    std::size_t done = 0;
    while (done < size) {
        const auto count =
            offset ? pread(fd, out + done, size - done, *offset + static_cast<off_t>(done))
                   : read(fd, out + done, size - done);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        done += static_cast<std::size_t>(count);
    }
    return true;
}

auto control_of(wl_resource* resource) -> State::GammaControl& {
    return *static_cast<State::GammaControl*>(wl_resource_get_user_data(resource));
}

auto set_gamma(wl_client*, wl_resource* resource, std::int32_t fd) -> void {
    auto& control = control_of(resource);
    const std::size_t size = control.output->spec.gamma_size;
    std::vector<std::uint16_t> table(3 * size);
    auto* bytes = reinterpret_cast<std::byte*>(table.data());
    const auto length = table.size() * sizeof(std::uint16_t);
    bool valid = false;
    if (control.state->style == ReadStyle::niri) {
        std::byte extra{};
        valid = read_exactly(fd, bytes, length, std::nullopt) && read(fd, &extra, 1) == 0;
    } else {
        valid = read_exactly(fd, bytes, length, 0);
    }
    close(fd);
    if (!valid) {
        wl_resource_post_error(
            resource,
            ZWLR_GAMMA_CONTROL_V1_ERROR_INVALID_GAMMA,
            "the file doesn't hold exactly the gamma ramps"
        );
        return;
    }
    const auto channel = [&](std::size_t index) {
        const auto start = table.begin() + static_cast<std::ptrdiff_t>(index * size);
        return std::vector(start, start + static_cast<std::ptrdiff_t>(size));
    };
    control.state->uploads.push_back(
        {
            .output = control.output->spec.name,
            .red = channel(0),
            .green = channel(1),
            .blue = channel(2),
        }
    );
}

const struct zwlr_gamma_control_v1_interface gamma_control_requests = {
    .set_gamma = &set_gamma,
    .destroy = [](wl_client*, wl_resource* resource) { wl_resource_destroy(resource); },
};

auto gamma_control_destroyed(wl_resource* resource) -> void {
    auto& control = control_of(resource);
    std::erase_if(control.state->controls, [&](const auto& other) {
        return other.get() == &control;
    });
}

auto get_gamma_control(
    wl_client* client,
    wl_resource* manager,
    std::uint32_t id,
    wl_resource* output_resource
) -> void {
    auto& state = *static_cast<State*>(wl_resource_get_user_data(manager));
    auto& output = output_of(output_resource);
    wl_resource* resource = wl_resource_create(
        client,
        &zwlr_gamma_control_v1_interface,
        wl_resource_get_version(manager),
        id
    );
    auto& control = *state.controls.emplace_back(
        std::make_unique<State::GammaControl>(&state, &output, resource)
    );
    wl_resource_set_implementation(
        resource,
        &gamma_control_requests,
        &control,
        &gamma_control_destroyed
    );
    zwlr_gamma_control_v1_send_gamma_size(resource, output.spec.gamma_size);
}

const struct zwlr_gamma_control_manager_v1_interface gamma_manager_requests = {
    .get_gamma_control = &get_gamma_control,
    .destroy = [](wl_client*, wl_resource* resource) { wl_resource_destroy(resource); },
};

auto bind_gamma_manager(
    wl_client* client,
    void* data,
    std::uint32_t version,
    std::uint32_t id
) -> void {
    wl_resource* resource = wl_resource_create(
        client,
        &zwlr_gamma_control_manager_v1_interface,
        static_cast<int>(version),
        id
    );
    wl_resource_set_implementation(resource, &gamma_manager_requests, data, nullptr);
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
        state_.get(),
        &bind_gamma_manager
    );
}

auto Compositor::read_uploads_like(ReadStyle style) -> void {
    state_->style = style;
}

auto Compositor::uploads() const -> const std::vector<Upload>& {
    return state_->uploads;
}

auto Compositor::gamma_controls() const -> int {
    return static_cast<int>(state_->controls.size());
}

auto Compositor::fail_gamma_control(std::string_view output) -> void {
    for (const auto& control : state_->controls) {
        if (control->output->spec.name == output) {
            zwlr_gamma_control_v1_send_failed(control->resource);
        }
    }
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

namespace {

// Runs `body`, then stops the services, whether `body` succeeded or failed:
// they have their own stop token, which run_with's when_all can't reach.
auto stopping(event::Task<> body, ex::inplace_stop_source& stop) -> event::Task<> {
    auto outcome = co_await event::into_result(std::move(body));
    stop.request_stop();
    if (!outcome) {
        co_yield ex::with_error(std::move(outcome).error());
    }
}

} // namespace

auto run_with(
    event::Loop& loop,
    Compositor& compositor,
    wayland::Connection& connection,
    event::Task<> body
) -> err::Result<std::optional<std::monostate>> {
    ex::inplace_stop_source stop;
    auto services = ex::write_env(
                        ex::when_all(compositor.run(), connection.run()),
                        ex::prop(ex::get_stop_token, stop.get_token())
                    )
                    | ex::upon_stopped([]() noexcept {});
    auto then_stop = stopping(std::move(body), stop);
    return loop.run(ex::when_all(std::move(services), std::move(then_stop)));
}

} // namespace mired::test
