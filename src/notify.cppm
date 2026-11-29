// Telling the service manager that started mired that it's ready, with
// systemd's notification protocol (sd_notify(3)): one datagram to the unix
// socket that $NOTIFY_SOCKET names. mired implements it itself instead of
// calling libsystemd's sd_notify(), because builds that take sd-bus from
// libelogind or basu don't link libsystemd.
//
//     if (auto ready = notify::ready(); !ready) {
//         // A unit is waiting for mired, and won't hear that it's ready.
//     }
export module mired.notify;

import std;
import mired.err;

export namespace mired::notify {

// The address names something other than a unix socket path ("/…") or
// abstract name ("@…"), such as a vsock address, which only virtual
// machines are given.
struct [[=err::display("can't notify {address}: only unix socket paths and abstract names are supported")]]
UnsupportedAddress {
    std::string address;
};

// The address doesn't fit in a unix socket address.
struct [[=err::display("can't notify {address}: too long for a unix socket address")]]
AddressTooLong {
    std::string address;
};

struct [[=err::display("can't notify the service manager at {address}")]]
SendFailed {
    std::string address;
    std::optional<err::Error> source = {};
};

// Sends `state`, such as "READY=1", to the service manager listening at
// `address`: a unix socket path, or an abstract name written with a leading
// "@".
auto send(
    std::string_view address,
    std::string_view state
)
    -> err::Result<void> pre(
        !state.empty()
    );

// What ready() goes by: the parts of the process's environment that tell
// whether a service manager is listening, and whether it waits for this
// process.
struct Environment {
    // $NOTIFY_SOCKET: where the service manager listens. None if it's unset
    // or empty: nothing started mired as a service that waits for it.
    std::optional<std::string> notify_socket = {};
    // $SYSTEMD_EXEC_PID: the process systemd started for the unit, set
    // since systemd 248. It names this process only if systemd started
    // mired itself, not something that mired inherited the variables from.
    std::optional<std::string> exec_pid = {};
    // This process's ID.
    int pid = 0;

    static auto current() -> Environment;
};

// Tells the service manager that mired is ready, if one is listening
// ($NOTIFY_SOCKET is set).
//
// A failed send fails ready() only if systemd started mired's own process
// for a unit, which $SYSTEMD_EXEC_PID shows: the unit waits for the
// message and would time out without it. Otherwise mired inherited
// $NOTIFY_SOCKET from whatever started it, nothing waits for mired, and
// ready() logs a warning and succeeds.
auto ready(const Environment& environment) -> err::Result<void>;

// The same, for this process's environment.
auto ready() -> err::Result<void>;

} // namespace mired::notify
