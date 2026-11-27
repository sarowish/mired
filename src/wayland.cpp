module;

#include <errno.h>
#include <wayland-client.h>
#include <wlr-gamma-control-unstable-v1-client-protocol.h>

module mired.wayland;

import std;
import mired.err;
import mired.event;
import mired.log;

namespace mired::wayland {

// wl_registry has no destructor request; this frees the client side.
auto destroy(wl_registry* registry) noexcept -> void {
    wl_registry_destroy(registry);
}

// wl_callback has no destructor request either.
auto destroy(wl_callback* callback) noexcept -> void {
    wl_callback_destroy(callback);
}

// From version 3, `release` also lets the compositor free its side;
// before, the client side is all there is to free.
auto destroy(wl_output* output) noexcept -> void {
    if (wl_output_get_version(output) >= WL_OUTPUT_RELEASE_SINCE_VERSION) {
        wl_output_release(output);
    } else {
        wl_output_destroy(output);
    }
}

// Existing gamma controls stay valid.
auto destroy(zwlr_gamma_control_manager_v1* manager) noexcept -> void {
    zwlr_gamma_control_manager_v1_destroy(manager);
}

// The compositor restores the output's original gamma ramps.
auto destroy(zwlr_gamma_control_v1* control) noexcept -> void {
    zwlr_gamma_control_v1_destroy(control);
}

namespace {

// Why the display failed: a protocol error, or the connection's errno.
auto failure(wl_display* display) -> err::Error {
    const int code = wl_display_get_error(display);
    if (code == EPROTO) {
        const wl_interface* interface = nullptr;
        std::uint32_t id = 0;
        const auto error = wl_display_get_protocol_error(display, &interface, &id);
        return err::Error(
            ProtocolError{
                .interface = interface != nullptr ? interface->name : "an unknown interface",
                .id = id,
                .code = error,
            }
        );
    }
    return err::Error(ConnectionLost{.code = {code}});
}

// Sends requests before the loop waits. If the socket is full, it leaves
// the rest to run(), which waits until the socket is writable.
struct Flusher {
    wl_display* display;
    // Whether requests are waiting for the socket to be writable.
    bool unsent = false;
    // Stops run()'s current wait, so it starts one that includes writable.
    ex::inplace_stop_source* wake = nullptr;

    static auto before_wait(void* context) noexcept -> void {
        auto& self = *static_cast<Flusher*>(context);
        if (self.unsent) {
            return;
        }
        // Other failures also show up as the socket failing, which run()
        // reports.
        if (wl_display_flush(self.display) < 0 && errno == EAGAIN) {
            self.unsent = true;
            if (self.wake != nullptr) {
                self.wake->request_stop();
            }
        }
    }
};

struct Forward {
    ex::inplace_stop_source* to;

    auto operator()() const noexcept -> void {
        to->request_stop();
    }
};

// wl_output is bound at most at version 4, the first with `name`.
constexpr std::uint32_t output_version = 4;

} // namespace

auto Disconnect::operator()(wl_display* display) const noexcept -> void {
    wl_display_disconnect(display);
}

auto Connection::connect() -> err::Result<Connection> {
    wl_display* display = wl_display_connect(nullptr);
    if (display == nullptr) {
        const auto code = err::Errno::last();
        const char* name = std::getenv("WAYLAND_DISPLAY");
        return err::fail(
            ConnectFailed{
                .display = name != nullptr && *name != '\0' ? name : "wayland-0",
                .code = code,
            }
        );
    }
    return Connection(display);
}

auto Connection::connect_to_fd(int fd) -> err::Result<Connection> {
    wl_display* display = wl_display_connect_to_fd(fd);
    if (display == nullptr) {
        return err::fail(
            ConnectFailed{.display = std::format("on fd {}", fd), .code = err::Errno::last()}
        );
    }
    return Connection(display);
}

// libwayland's sequence for reading from another loop: prepare to read
// (handling events already queued), have requests sent (here by the hook
// before the loop waits), wait until the socket is readable, read, then
// handle what was read.
auto Connection::run() -> event::Task<> {
    wl_display* display = display_.get();
    const int fd = wl_display_get_fd(display);
    const auto scheduler = co_await ex::read_env(ex::get_scheduler);
    const auto stop = co_await ex::read_env(ex::get_stop_token);
    Flusher flusher{.display = display};
    const event::BeforeWait hook(scheduler, &flusher, &Flusher::before_wait);

    while (true) {
        while (wl_display_prepare_read(display) != 0) {
            if (wl_display_dispatch_pending(display) < 0) {
                co_yield ex::with_error(failure(display));
            }
        }

        ex::inplace_stop_source wake;
        std::optional<ex::stop_callback_for_t<decltype(stop), Forward>> forward;
        forward.emplace(stop, Forward{&wake});
        flusher.wake = &wake;
        const auto wanted = flusher.unsent ? event::readable | event::writable : event::readable;
        auto ready = co_await event::into_result(
            ex::stopped_as_optional(
                ex::write_env(
                    event::wait(fd, wanted),
                    ex::prop(ex::get_stop_token, wake.get_token())
                )
            )
        );
        flusher.wake = nullptr;
        forward.reset();

        if (!ready || !*ready) {
            wl_display_cancel_read(display);
            if (!ready) {
                co_yield ex::with_error(std::move(ready).error());
            }
            if (stop.stop_requested()) {
                co_await ex::just_stopped();
            }
            // Woken by the flusher: wait again, for writable too.
            continue;
        }

        const auto happened = **ready;
        if (happened.contains(event::writable)) {
            if (wl_display_flush(display) >= 0) {
                flusher.unsent = false;
            } else if (errno != EAGAIN) {
                wl_display_cancel_read(display);
                co_yield ex::with_error(failure(display));
            }
        }
        if (happened.contains(event::readable) || happened.contains(event::hangup)
            || happened.contains(event::error))
        {
            if (wl_display_read_events(display) < 0) {
                co_yield ex::with_error(failure(display));
            }
        } else {
            wl_display_cancel_read(display);
        }
        if (wl_display_dispatch_pending(display) < 0) {
            co_yield ex::with_error(failure(display));
        }
    }
}

Output::Output(Outputs* outputs, std::uint32_t registry_name, wl_output* proxy)
        : outputs_(outputs), registry_name_(registry_name), proxy_(proxy) {
    listen(proxy, events_);
}

auto Output::Events::name(const char* name) -> void {
    output->name_ = name;
}

auto Output::Events::description(const char* description) -> void {
    output->description_ = description;
}

auto Output::Events::done() -> void {
    if (!output->announced_) {
        output->outputs_->announce(*output);
    }
}

Outputs::Outputs(Connection& connection, void* handler, const OutputsListener* listener)
        : handler_(handler), listener_(listener),
          registry_(wl_display_get_registry(connection.display())) {
    listen(registry_.get(), registry_events_);
}

Outputs::~Outputs() = default;

auto Outputs::announce(Output& output) -> void {
    if (wl_output_get_version(output.proxy()) < WL_OUTPUT_NAME_SINCE_VERSION) {
        output.name_ = std::format("output-{}", output.registry_name_);
        if (!noted_unnamed_) {
            noted_unnamed_ = true;
            log::notice(
                {{"output", output.name_}},
                "the compositor's outputs are older than wl_output version 4, which names "
                "them; naming them by registry number"
            );
        }
    }
    output.announced_ = true;
    listener_->output_added(handler_, this, output);
}

auto Outputs::RegistryEvents::global(
    std::uint32_t name,
    const char* interface,
    std::uint32_t version
) -> void {
    const std::string_view type = interface;
    if (type == wl_output_interface.name) {
        const auto bound = std::min(version, output_version);
        auto* proxy = static_cast<wl_output*>(
            wl_registry_bind(outputs->registry_.get(), name, &wl_output_interface, bound)
        );
        auto& output = *outputs->outputs_.emplace_back(new Output(outputs, name, proxy));
        // Before version 2 an output sends no `done`, so all it will say
        // has been said once it's bound.
        if (bound < WL_OUTPUT_DONE_SINCE_VERSION) {
            outputs->announce(output);
        }
    } else if (type == zwlr_gamma_control_manager_v1_interface.name && !outputs->gamma_manager_) {
        outputs->gamma_manager_ = Handle<zwlr_gamma_control_manager_v1>(
            static_cast<zwlr_gamma_control_manager_v1*>(wl_registry_bind(
                outputs->registry_.get(),
                name,
                &zwlr_gamma_control_manager_v1_interface,
                1
            ))
        );
        outputs->gamma_manager_name_ = name;
    }
}

auto Outputs::RegistryEvents::global_remove(std::uint32_t name) -> void {
    auto& list = outputs->outputs_;
    const auto found =
        std::ranges::find(list, name, [](const auto& output) { return output->registry_name_; });
    if (found != list.end()) {
        if ((*found)->announced_) {
            outputs->listener_->output_removed(outputs->handler_, outputs, **found);
        }
        list.erase(found);
    } else if (outputs->gamma_manager_ && name == outputs->gamma_manager_name_) {
        outputs->gamma_manager_.reset();
    }
}

} // namespace mired::wayland
