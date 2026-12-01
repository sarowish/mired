// Whether the session is ending, when mired is told to stop: so it can tell
// a stop someone asked for (`systemctl --user stop mired`, Ctrl-C, kill),
// which it marks with a transition, from the end of the session (logout,
// poweroff), which a transition would only hold up.
//
//     const bool ending = co_await session::ending(session::Environment::current(), sender);
export module mired.session;

import std;
import mired.event;

export namespace mired::session {

// How long to wait for systemd's answer before going by the sender alone.
inline constexpr std::chrono::milliseconds patience{200};

// Where to ask, as the process's environment says.
struct Environment {
    // $XDG_RUNTIME_DIR, which holds the systemd user manager's private
    // socket, systemd/private; empty if unset.
    std::string runtime_dir;
    // $MANAGERPID: the systemd user manager, for the processes it starts.
    std::optional<std::int32_t> manager_pid;

    static auto current() -> Environment;
};

// Whether a stop signal from the process `sender` comes with the session
// ending. Asks the systemd user manager, over its private socket so no
// session bus is needed, whether it's stopping graphical-session.target or
// starting shutdown.target or exit.target, the user manager's own end.
// Without an answer within `wait`, as without systemd, the session is
// ending only if the user manager sent the signal: one from anywhere else,
// such as Ctrl-C in a terminal or kill, is a direct request. Never fails.
auto ending(
    Environment environment,
    std::int32_t sender,
    std::chrono::milliseconds wait = patience
) -> event::Task<bool>;

} // namespace mired::session
