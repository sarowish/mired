module;

#include <errno.h>
#include <string.h>

module mired.err;

import std;

namespace mired::err {

auto Error::message() const -> std::string {
    return node_->message();
}

auto Error::name() const -> std::string_view {
    return node_->name();
}

auto Error::source() const -> const Error* {
    return node_->source();
}

auto Errno::last() -> Errno {
    return {errno};
}

auto describe(Errno code) -> std::string {
    // system_category's message is thread-safe, unlike strerror.
    auto text = std::system_category().message(code.value);
#ifdef __GLIBC__
    // A GNU extension (glibc 2.32); null for unknown values.
    if (const char* name = strerrorname_np(code.value)) {
        text += std::format(" ({})", name);
    }
#endif
    return text;
}

} // namespace mired::err
