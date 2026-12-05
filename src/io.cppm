// Writing to file descriptors directly, without stdio: what's written leaves
// at once, and a failure comes back as an error, where stdio would keep it in
// the stream's error flag, or std::print would throw.
//
//     if (auto printed = io::print(line); !printed) {
//         io::print_error(std::format("error: {}\n", printed.error()));
//     }
export module mired.io;

import std;
import mired.err;

export namespace mired::io {

// Writing to standard output failed: `source` says why.
struct [[=err::display("can't write to standard output")]]
OutputFailed {
    std::optional<err::Error> source = {};
};

// Writes all of `text` to `fd`, going on where a signal interrupted it. Fails
// with err::SystemCallFailed if a write fails, as with EPIPE once a pipe's
// reader has gone, where SIGPIPE is ignored.
auto write_all(int fd, std::string_view text) -> err::Result<void>;

// Writes `text` to standard output. Fails with OutputFailed.
auto print(std::string_view text) -> err::Result<void>;

// Writes `text` to standard error, ignoring failure: there's nowhere left
// to report it.
auto print_error(std::string_view text) -> void;

} // namespace mired::io
