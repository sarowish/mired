module;

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

module mired.test.private_bus;

import std;

extern "C" char** environ;

namespace mired::test {

namespace {

// Anyone may connect, own any name and send anything: the bus is the
// test's alone.
constexpr std::string_view config = R"(<!DOCTYPE busconfig PUBLIC
  "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
  "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:dir={}</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
)";

auto describe(int code) -> std::string {
    return std::error_code(code, std::system_category()).message();
}

} // namespace

PrivateBus::PrivateBus(int pid, std::string directory, std::string address)
        : pid_(pid), directory_(std::move(directory)), address_(std::move(address)) {}

PrivateBus::PrivateBus(PrivateBus&& other) noexcept
        : pid_(std::exchange(other.pid_, -1)), directory_(std::move(other.directory_)),
          address_(std::move(other.address_)) {}

PrivateBus::~PrivateBus() {
    if (pid_ > 0) {
        kill(pid_, SIGTERM);
        int status = 0;
        waitpid(pid_, &status, 0);
    }
    if (!directory_.empty()) {
        std::error_code ignored;
        std::filesystem::remove_all(directory_, ignored);
    }
}

auto PrivateBus::start() -> std::expected<PrivateBus, std::string> {
    const char* tmp = std::getenv("TMPDIR");
    auto pattern =
        std::format("{}/mired-bus-XXXXXX", tmp != nullptr && *tmp != '\0' ? tmp : "/tmp");
    if (mkdtemp(pattern.data()) == nullptr) {
        return std::unexpected(std::format("can't make a directory: {}", describe(errno)));
    }
    const auto directory = pattern;
    const auto file = std::format("{}/bus.conf", directory);
    {
        std::ofstream out(file);
        out << std::format(config, directory);
        if (!out) {
            std::filesystem::remove_all(directory);
            return std::unexpected("can't write the bus's configuration");
        }
    }

    // dbus-daemon writes its address to a pipe to us, whose write end alone
    // it inherits.
    std::array<int, 2> pipe_fds{};
    if (pipe2(pipe_fds.data(), O_CLOEXEC) != 0 || fcntl(pipe_fds[1], F_SETFD, 0) != 0) {
        std::filesystem::remove_all(directory);
        return std::unexpected(std::format("can't make a pipe: {}", describe(errno)));
    }
    auto config_flag = std::format("--config-file={}", file);
    auto address_flag = std::format("--print-address={}", pipe_fds[1]);
    std::array<char*, 5> argv{
        const_cast<char*>("dbus-daemon"),
        config_flag.data(),
        const_cast<char*>("--nofork"),
        address_flag.data(),
        nullptr,
    };
    pid_t pid = 0;
    const int spawned = posix_spawnp(&pid, "dbus-daemon", nullptr, nullptr, argv.data(), environ);
    close(pipe_fds[1]);
    if (spawned != 0) {
        close(pipe_fds[0]);
        std::filesystem::remove_all(directory);
        return std::unexpected(std::format("can't start dbus-daemon: {}", describe(spawned)));
    }
    // From here on, the PrivateBus stops it, however this ends.
    PrivateBus bus(pid, directory, {});

    std::string address;
    char c = 0;
    while (read(pipe_fds[0], &c, 1) == 1 && c != '\n') {
        address += c;
    }
    close(pipe_fds[0]);
    if (address.empty()) {
        return std::unexpected("dbus-daemon exited without saying its address");
    }
    bus.address_ = std::move(address);
    return bus;
}

} // namespace mired::test
