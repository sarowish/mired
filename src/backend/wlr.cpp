module;

#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wlr-gamma-control-unstable-v1-client-protocol.h>

module mired.backend;

import std;
import mired.color;
import mired.err;
import mired.event;
import mired.log;
import mired.wayland;

namespace mired::backend {

struct WlrGammaControl::Output {
    struct Events {
        Output* output;

        auto gamma_size(std::uint32_t size) -> void;
        auto failed() -> void;
    };

    WlrGammaControl* backend;
    wayland::Output* wayland;
    wayland::Handle<zwlr_gamma_control_v1> control;
    // Entries per channel, once the compositor has said; 0 until then.
    std::uint32_t size = 0;
    Events events{this};

    auto name() const -> std::string_view {
        return wayland->name();
    }

    // Gives the control back, which restores the compositor's ramps.
    auto release() -> void {
        control.reset();
        size = 0;
    }
};

namespace {

// A file holding exactly `bytes`, for set_gamma. pwrite leaves the file's
// offset at 0, where niri starts reading (wlroots reads from 0 anyway). A
// fresh file each time: one reused while the compositor may still be
// reading it could be read from the wrong place.
auto ramp_file(std::span<const std::byte> bytes) -> err::Result<int> {
    const int fd = memfd_create("mired-gamma-ramp", MFD_CLOEXEC);
    if (fd < 0) {
        return err::fail(err::SystemCallFailed{.call = "memfd_create", .code = err::Errno::last()});
    }
    std::size_t written = 0;
    while (written < bytes.size()) {
        const auto count =
            pwrite(fd, bytes.data() + written, bytes.size() - written, static_cast<off_t>(written));
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            const auto code = err::Errno::last();
            close(fd);
            return err::fail(err::SystemCallFailed{.call = "pwrite", .code = code});
        }
        written += static_cast<std::size_t>(count);
    }
    return fd;
}

} // namespace

WlrGammaControl::WlrGammaControl(wayland::Connection& connection)
        : connection_(&connection), wayland_outputs_(connection, events_) {}

WlrGammaControl::~WlrGammaControl() = default;

auto WlrGammaControl::ready() -> event::Task<> {
    // One roundtrip for the globals, one for what the outputs then send.
    co_await connection_->roundtrip();
    co_await connection_->roundtrip();
    if (wayland_outputs_.gamma_manager() == nullptr) {
        co_yield ex::with_error(err::Error(GammaControlUnsupported{}));
    }
}

auto WlrGammaControl::settled() -> event::Task<> {
    // One roundtrip for new controls' sizes, which send their ramps, and one
    // for the compositor to take those.
    co_await connection_->roundtrip();
    co_await connection_->roundtrip();
}

auto WlrGammaControl::apply(const Look& look) -> void {
    look_ = look;
    for (const auto& output : outputs_) {
        if (look_.identity) {
            output->release();
        } else if (!output->control) {
            acquire(*output);
        } else if (output->size != 0) {
            upload(*output);
        }
        // Otherwise the size is still on its way, and look_ goes up once
        // it arrives.
    }
}

auto WlrGammaControl::acquire(Output& output) -> void {
    auto* manager = wayland_outputs_.gamma_manager();
    // Without a manager, ready() has failed.
    if (manager == nullptr) {
        return;
    }
    output.control = wayland::Handle<zwlr_gamma_control_v1>(
        zwlr_gamma_control_manager_v1_get_gamma_control(manager, output.wayland->proxy())
    );
    wayland::listen(output.control.get(), output.events);
}

auto WlrGammaControl::upload(Output& output) -> void {
    const auto ramp = color::ramp(color::white_point(look_.temperature), output.size);
    auto fd = ramp_file(ramp.bytes());
    if (!fd) {
        log::warning(
            {{"output", output.name()}, {"error", fd.error()}},
            "can't set the output's gamma; trying again on the next change"
        );
        output.release();
        return;
    }
    // libwayland duplicates the fd for the request, so ours can go now.
    zwlr_gamma_control_v1_set_gamma(output.control.get(), *fd);
    close(*fd);
}

auto WlrGammaControl::OutputEvents::output_added(wayland::Output& output) -> void {
    // Built in place: its handler points back at it.
    auto& added = *backend->outputs_.emplace_back(std::make_unique<Output>(backend, &output));
    if (!backend->look_.identity) {
        backend->acquire(added);
    }
}

auto WlrGammaControl::OutputEvents::output_removed(wayland::Output& output) -> void {
    std::erase_if(backend->outputs_, [&](const auto& ours) { return ours->wayland == &output; });
}

auto WlrGammaControl::Output::Events::gamma_size(std::uint32_t size) -> void {
    output->size = size;
    output->backend->upload(*output);
}

// Another client took the output's gamma control, or the compositor took
// it back.
auto WlrGammaControl::Output::Events::failed() -> void {
    log::warning(
        {{"output", output->name()}},
        "lost the output's gamma control; trying again on the next change"
    );
    output->release();
}

} // namespace mired::backend
