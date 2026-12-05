module;

#include <errno.h>
#include <unistd.h>

module mired.io;

import std;
import mired.err;

namespace mired::io {

auto write_all(int fd, std::string_view text) -> err::Result<void> {
    while (!text.empty()) {
        const auto written = write(fd, text.data(), text.size());
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return err::fail(err::SystemCallFailed{.call = "write", .code = err::Errno::last()});
        }
        text.remove_prefix(static_cast<std::size_t>(written));
    }
    return {};
}

auto print(std::string_view text) -> err::Result<void> {
    return write_all(STDOUT_FILENO, text).transform_error(err::context(OutputFailed{}));
}

auto print_error(std::string_view text) -> void {
    if (!write_all(STDERR_FILENO, text)) {
        // Nowhere left to report it.
    }
}

} // namespace mired::io
