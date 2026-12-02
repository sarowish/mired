// A private dbus-daemon for tests: a real bus, for what a fake would only
// guess at, such as senders and name owners. It listens in a new temporary
// directory, and stops when it goes.
//
//     auto bus = test::PrivateBus::start();
//     if (!bus) {
//         GTEST_SKIP() << bus.error();
//     }
//     auto client = dbus::Bus::connect(bus->address());
export module mired.test.private_bus;

import std;

export namespace mired::test {

class PrivateBus {
public:
    // Starts dbus-daemon from $PATH; fails, saying why, if it can't, as
    // when there's no dbus-daemon.
    static auto start() -> std::expected<PrivateBus, std::string>;

    PrivateBus(PrivateBus&& other) noexcept;
    auto operator=(PrivateBus&&) -> PrivateBus& = delete;
    ~PrivateBus();

    // Its D-Bus address, for dbus::Bus::connect.
    auto address() const -> const std::string& {
        return address_;
    }

private:
    PrivateBus(int pid, std::string directory, std::string address);

    int pid_;
    std::string directory_;
    std::string address_;
};

} // namespace mired::test
