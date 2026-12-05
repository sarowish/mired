// GoogleTest's and the POSIX headers have to come before `import std;` in
// the same file.
#include <gtest/gtest.h>

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

import std;
import mired.err;
import mired.io;

namespace err = mired::err;
namespace io = mired::io;

namespace {

TEST(WriteAll, FailsWithWhyAWriteFailed) {
    // Every write to /dev/full fails with ENOSPC.
    const int full = open("/dev/full", O_WRONLY | O_CLOEXEC);
    ASSERT_GE(full, 0);
    const auto written = io::write_all(full, "lost\n");
    close(full);
    ASSERT_FALSE(written.has_value());
    const auto* failed = written.error().as<err::SystemCallFailed>();
    ASSERT_NE(failed, nullptr) << std::format("{}", written.error());
    EXPECT_EQ(failed->call, "write");
    EXPECT_EQ(failed->code, err::Errno{ENOSPC});
}

} // namespace
