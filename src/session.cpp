module;

#include "dbus/sd-bus.h"

module mired.session;

import std;
import mired.dbus;
import mired.err;
import mired.event;
import mired.log;

namespace mired::session {

namespace {

// `path` as a D-Bus address value (D-Bus Specification, "Server
// Addresses"): bytes other than [-0-9A-Za-z_/.\*] become %xx.
auto escape(std::string_view path) -> std::string {
    std::string escaped;
    for (const char c : path) {
        const bool plain = ('0' <= c && c <= '9') || ('A' <= c && c <= 'Z')
                           || ('a' <= c && c <= 'z') || std::string_view("-_/.\\*").contains(c);
        if (plain) {
            escaped += c;
        } else {
            std::format_to(std::back_inserter(escaped), "%{:02x}", static_cast<unsigned char>(c));
        }
    }
    return escaped;
}

auto failed(const char* call, int result) -> err::Error {
    return err::Error(err::SystemCallFailed{.call = call, .code = err::Errno{-result}});
}

// Whether a ListJobs reply holds a job that ends the session.
auto ends_session(sd_bus_message* reply) -> err::Result<bool> {
    if (const int result = sd_bus_message_enter_container(reply, 'a', "(usssoo)"); result < 0) {
        return std::unexpected(failed("sd_bus_message_enter_container", result));
    }
    while (true) {
        std::uint32_t id = 0;
        const char* unit = nullptr;
        const char* type = nullptr;
        const char* state = nullptr;
        const char* job = nullptr;
        const char* unit_path = nullptr;
        const int result =
            sd_bus_message_read(reply, "(usssoo)", &id, &unit, &type, &state, &job, &unit_path);
        if (result < 0) {
            return std::unexpected(failed("sd_bus_message_read", result));
        }
        if (result == 0) {
            return false;
        }
        const std::string_view name(unit);
        const std::string_view kind(type);
        if ((name == "graphical-session.target" && kind == "stop")
            || ((name == "shutdown.target" || name == "exit.target") && kind == "start"))
        {
            return true;
        }
    }
}

// Asks for the manager's jobs and records whether one ends the session,
// then ends the connection.
auto ask(
    dbus::Bus& bus,
    std::optional<bool>& answer,
    ex::inplace_stop_source& end
) -> event::Task<> {
    auto message = dbus::method_call(
        bus.get(),
        "org.freedesktop.systemd1",
        "/org/freedesktop/systemd1",
        "org.freedesktop.systemd1.Manager",
        "ListJobs"
    );
    if (message) {
        auto reply = co_await event::into_result(dbus::call(std::move(*message)));
        if (reply) {
            if (auto ending = ends_session(reply->get())) {
                answer = *ending;
            } else {
                log::debug({{"error", ending.error()}}, "can't read systemd's jobs");
            }
        } else {
            log::debug({{"error", reply.error()}}, "systemd didn't list its jobs");
        }
    } else {
        log::debug({{"error", message.error()}}, "can't ask systemd for its jobs");
    }
    end.request_stop();
}

// Ends the attempt at `deadline`, however far connecting and asking got,
// or at once if it can't wait.
auto give_up(event::Deadline deadline, ex::inplace_stop_source& end) -> event::Task<> {
    if (auto waited = co_await event::into_result(event::sleep_until(deadline)); !waited) {
        log::debug({{"error", waited.error()}}, "can't wait for systemd");
    }
    end.request_stop();
}

} // namespace

auto Environment::current() -> Environment {
    Environment environment;
    if (const char* runtime_dir = std::getenv("XDG_RUNTIME_DIR"); runtime_dir != nullptr) {
        environment.runtime_dir = runtime_dir;
    }
    if (const char* manager = std::getenv("MANAGERPID"); manager != nullptr) {
        const std::string_view text(manager);
        std::int32_t pid = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), pid);
        if (error == std::errc{} && end == text.data() + text.size() && pid > 0) {
            environment.manager_pid = pid;
        }
    }
    return environment;
}

auto ending(
    Environment environment,
    std::int32_t sender,
    std::chrono::milliseconds wait
) -> event::Task<bool> {
    std::optional<bool> answer;
    if (!environment.runtime_dir.empty()) {
        const auto address = "unix:path=" + escape(environment.runtime_dir + "/systemd/private");
        if (auto bus = dbus::Bus::connect_to_peer(address)) {
            ex::inplace_stop_source end;
            auto asked = co_await event::into_result(
                ex::when_all(
                    event::until_ended(bus->run(), end),
                    event::until_ended(give_up(std::chrono::steady_clock::now() + wait, end), end),
                    event::until_ended(ask(*bus, answer, end), end)
                )
            );
            if (!asked) {
                log::debug({{"error", asked.error()}}, "lost the connection to systemd");
            }
        } else {
            log::debug({{"error", bus.error()}}, "can't reach systemd");
        }
    }
    if (answer) {
        co_return *answer;
    }
    log::debug({{"sender", sender}}, "no answer from systemd; going by who sent the signal");
    co_return environment.manager_pid && *environment.manager_pid == sender;
}

} // namespace mired::session
