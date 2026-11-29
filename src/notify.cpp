module;

#include <errno.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

module mired.notify;

import std;
import mired.err;
import mired.log;

namespace mired::notify {

namespace {

// Closes the socket when it goes.
struct Socket {
    int fd;

    ~Socket() {
        if (fd >= 0) {
            close(fd);
        }
    }
};

auto variable(const char* name) -> std::optional<std::string> {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') {
        return std::nullopt;
    }
    return value;
}

} // namespace

auto send(std::string_view address, std::string_view state) -> err::Result<void> {
    if (address.empty() || (address.front() != '/' && address.front() != '@')) {
        return err::fail(UnsupportedAddress{.address = std::string(address)});
    }
    sockaddr_un socket_address{};
    socket_address.sun_family = AF_UNIX;
    // As sd_notify(3)'s own implementation does: leave room for a path's
    // terminating null, whichever kind of address it is.
    if (address.size() >= sizeof(socket_address.sun_path)) {
        return err::fail(AddressTooLong{.address = std::string(address)});
    }
    std::ranges::copy(address, socket_address.sun_path);
    // An abstract name starts with a null byte instead.
    if (address.front() == '@') {
        socket_address.sun_path[0] = '\0';
    }

    const auto fail = [&](std::string_view call) -> err::Result<void> {
        err::Result<void> failed =
            err::fail(err::SystemCallFailed{.call = call, .code = err::Errno::last()});
        return failed.transform_error(err::context(SendFailed{.address = std::string(address)}));
    };
    const Socket socket{::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0)};
    if (socket.fd < 0) {
        return fail("socket");
    }
    const auto length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + address.size());
    if (connect(socket.fd, reinterpret_cast<const sockaddr*>(&socket_address), length) < 0) {
        return fail("connect");
    }
    // A datagram goes whole or not at all.
    while (::send(socket.fd, state.data(), state.size(), MSG_NOSIGNAL) < 0) {
        if (errno != EINTR) {
            return fail("send");
        }
    }
    return {};
}

auto Environment::current() -> Environment {
    return {
        .notify_socket = variable("NOTIFY_SOCKET"),
        .exec_pid = variable("SYSTEMD_EXEC_PID"),
        .pid = getpid(),
    };
}

auto ready(const Environment& environment) -> err::Result<void> {
    if (!environment.notify_socket) {
        return {};
    }
    auto sent = send(*environment.notify_socket, "READY=1");
    if (sent) {
        log::debug(
            {{"address", *environment.notify_socket}},
            "told the service manager mired is ready"
        );
        return {};
    }
    // The unit waits for this: without it, it would time out and kill mired.
    if (environment.exec_pid == std::to_string(environment.pid)) {
        return sent;
    }
    log::warning(
        {{"error", sent.error()}},
        "can't tell the service manager mired is ready; going on, since it isn't waiting for this "
        "process"
    );
    return {};
}

auto ready() -> err::Result<void> {
    return ready(Environment::current());
}

} // namespace mired::notify
