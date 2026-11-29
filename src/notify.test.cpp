// GoogleTest's and the POSIX headers have to come before `import std;` in
// the same file.
#include <gtest/gtest.h>

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

import std;
import mired.err;
import mired.log;
import mired.notify;

namespace {

namespace err = mired::err;
namespace log = mired::log;
namespace notify = mired::notify;

// A service manager's notification socket, bound at `address` (a path, or
// an abstract name starting with "@"). It never blocks: everything sent to
// it has arrived by the time send() returns.
class Listener {
public:
    explicit Listener(std::string address)
            : address_(std::move(address)),
              fd_(socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) {
        EXPECT_GE(fd_, 0);
        sockaddr_un socket_address{};
        socket_address.sun_family = AF_UNIX;
        std::ranges::copy(address_, socket_address.sun_path);
        if (address_.front() == '@') {
            socket_address.sun_path[0] = '\0';
        }
        const auto length =
            static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + address_.size());
        EXPECT_EQ(bind(fd_, reinterpret_cast<const sockaddr*>(&socket_address), length), 0)
            << std::strerror(errno);
    }

    ~Listener() {
        close(fd_);
        if (address_.front() == '/') {
            unlink(address_.c_str());
        }
    }

    Listener(const Listener&) = delete;
    auto operator=(const Listener&) -> Listener& = delete;

    auto address() const -> const std::string& {
        return address_;
    }

    // The next message, or nothing if none has arrived.
    auto receive() -> std::optional<std::string> {
        std::array<char, 256> buffer{};
        const auto count = recv(fd_, buffer.data(), buffer.size(), 0);
        if (count < 0) {
            return std::nullopt;
        }
        return std::string(buffer.data(), static_cast<std::size_t>(count));
    }

private:
    std::string address_;
    int fd_;
};

// A directory of its own for the socket paths, removed afterwards.
class NotifyTest : public testing::Test {
protected:
    NotifyTest() {
        std::string pattern =
            (std::filesystem::temp_directory_path() / "mired-notify-XXXXXX").string();
        EXPECT_NE(mkdtemp(pattern.data()), nullptr);
        directory_ = pattern;
    }

    ~NotifyTest() override {
        std::filesystem::remove_all(directory_);
    }

    auto path(std::string_view name) const -> std::string {
        return (directory_ / name).string();
    }

    // An abstract name no other test run uses.
    static auto abstract_name() -> std::string {
        return std::format("@mired-notify-test-{}", getpid());
    }

private:
    std::filesystem::path directory_;
};

TEST_F(NotifyTest, SendsToASocketPath) {
    Listener listener(path("notify"));
    const auto sent = notify::send(listener.address(), "READY=1");
    ASSERT_TRUE(sent.has_value()) << std::format("{}", sent.error());
    EXPECT_EQ(listener.receive(), "READY=1");
}

TEST_F(NotifyTest, SendsToAnAbstractName) {
    Listener listener(abstract_name());
    const auto sent = notify::send(listener.address(), "READY=1");
    ASSERT_TRUE(sent.has_value()) << std::format("{}", sent.error());
    EXPECT_EQ(listener.receive(), "READY=1");
}

TEST_F(NotifyTest, RefusesOtherKindsOfAddress) {
    const auto sent = notify::send("vsock:2:1234", "READY=1");
    ASSERT_FALSE(sent.has_value());
    EXPECT_TRUE(sent.error().is<notify::UnsupportedAddress>()) << std::format("{}", sent.error());
}

TEST_F(NotifyTest, RefusesAnAddressTooLongForASocket) {
    // sockaddr_un holds 108 bytes of path on Linux.
    const auto sent = notify::send("/" + std::string(200, 'x'), "READY=1");
    ASSERT_FALSE(sent.has_value());
    EXPECT_TRUE(sent.error().is<notify::AddressTooLong>()) << std::format("{}", sent.error());
}

TEST_F(NotifyTest, FailsWhenNothingListens) {
    const auto sent = notify::send(path("gone"), "READY=1");
    ASSERT_FALSE(sent.has_value());
    EXPECT_TRUE(sent.error().is<notify::SendFailed>()) << std::format("{}", sent.error());
}

TEST_F(NotifyTest, ReadySendsReady) {
    Listener listener(path("notify"));
    const auto ready = notify::ready({.notify_socket = listener.address(), .pid = 42});
    ASSERT_TRUE(ready.has_value()) << std::format("{}", ready.error());
    EXPECT_EQ(listener.receive(), "READY=1");
}

TEST_F(NotifyTest, ReadyDoesNothingWithoutAServiceManager) {
    const log::Capture capture;
    EXPECT_TRUE(notify::ready({.pid = 42}).has_value());
    EXPECT_TRUE(capture.records().empty());
}

// The variables lead to a socket nobody listens on any more.

TEST_F(NotifyTest, ReadyFailsWhenSystemdStartedThisProcess) {
    const auto ready = notify::ready({.notify_socket = path("gone"), .exec_pid = "42", .pid = 42});
    ASSERT_FALSE(ready.has_value());
    EXPECT_TRUE(ready.error().is<notify::SendFailed>()) << std::format("{}", ready.error());
}

TEST_F(NotifyTest, ReadyOnlyWarnsWhenTheVariablesWereInherited) {
    for (const auto& exec_pid : {std::optional<std::string>("41"), std::optional<std::string>()}) {
        const log::Capture capture;
        const auto ready =
            notify::ready({.notify_socket = path("gone"), .exec_pid = exec_pid, .pid = 42});
        EXPECT_TRUE(ready.has_value()) << std::format("{}", ready.error());
        ASSERT_EQ(capture.records().size(), 1u);
        EXPECT_EQ(capture.records()[0].level, log::Level::warning);
    }
}

} // namespace
