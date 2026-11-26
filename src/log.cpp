module;

#include <errno.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

module mired.log;

import std;

namespace mired::log {

namespace {

struct State {
    Level threshold = Level::info;
    Output output = Output::plain;
    // Set while a Capture exists.
    std::vector<Record>* records = nullptr;
};

constinit State state;

auto module_of(std::string_view file) -> std::string_view {
    if (const auto src = file.rfind("src/");
        src != std::string_view::npos && (src == 0 || file[src - 1] == '/'))
    {
        file.remove_prefix(src + 4);
    } else if (const auto slash = file.rfind('/'); slash != std::string_view::npos) {
        file.remove_prefix(slash + 1);
    }
    return file.substr(0, file.find_first_of("/."));
}

auto now() -> Timestamp {
    const auto time =
        std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
    // localtime_r rather than std::chrono::current_zone(): libstdc++'s
    // current_zone() ignores $TZ.
    const auto seconds = std::chrono::system_clock::to_time_t(time);
    tm local{};
    if (localtime_r(&seconds, &local) == nullptr) {
        return {time, std::chrono::seconds(0)};
    }
    return {time, std::chrono::seconds(local.tm_gmtoff)};
}

auto write_all(int fd, std::string_view text) -> void {
    while (!text.empty()) {
        const auto written = write(fd, text.data(), text.size());
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            // Nowhere left to report it.
            return;
        }
        text.remove_prefix(static_cast<std::size_t>(written));
    }
}

auto is_stream(int fd, std::string_view journal_stream) -> bool {
    const auto colon = journal_stream.find(':');
    if (colon == std::string_view::npos) {
        return false;
    }
    const auto parse = [](std::string_view text, std::uint64_t& value) {
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        return error == std::errc{} && end == text.data() + text.size();
    };
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    if (!parse(journal_stream.substr(0, colon), device)
        || !parse(journal_stream.substr(colon + 1), inode))
    {
        return false;
    }
    struct stat status{};
    if (fstat(fd, &status) != 0) {
        return false;
    }
    return status.st_dev == device && status.st_ino == inode;
}

// Escapes control characters, plus `"` and `\` when `quoted`.
auto append_escaped(std::string& out, std::string_view text, bool quoted) -> void {
    for (const char c : text) {
        if (quoted && (c == '"' || c == '\\')) {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\t') {
            out += "\\t";
        } else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
            std::format_to(std::back_inserter(out), "\\x{:02x}", static_cast<unsigned char>(c));
        } else {
            out += c;
        }
    }
}

auto needs_quotes(std::string_view value) -> bool {
    return value.empty() || std::ranges::any_of(value, [](char c) {
        return c == ' ' || c == '"' || c == '=' || c == '\\' || static_cast<unsigned char>(c) < 0x20
               || c == 0x7f;
    });
}

// ECMA-48 SGR sequences.
constexpr std::string_view reset = "\x1b[0m";
constexpr std::string_view dim = "\x1b[2m";

auto level_colour(Level level) -> std::string_view {
    switch (level) {
    case Level::error:
        return "\x1b[31m";
    case Level::warning:
        return "\x1b[33m";
    case Level::notice:
        return "\x1b[1m";
    case Level::info:
        return "\x1b[32m";
    case Level::debug:
        return dim;
    }
    std::unreachable();
}

// Padded to the same width, so messages line up.
auto level_label(Level level) -> std::string_view {
    switch (level) {
    case Level::error:
        return "ERROR";
    case Level::warning:
        return "WARN ";
    case Level::notice:
        return "NOTE ";
    case Level::info:
        return "INFO ";
    case Level::debug:
        return "DEBUG";
    }
    std::unreachable();
}

// syslog(3) priorities, which journald reads from a `<N>` prefix.
auto priority(Level level) -> int {
    switch (level) {
    case Level::error:
        return 3;
    case Level::warning:
        return 4;
    case Level::notice:
        return 5;
    case Level::info:
        return 6;
    case Level::debug:
        return 7;
    }
    std::unreachable();
}

auto append_timestamp(std::string& out, Timestamp timestamp) -> void {
    const auto local = timestamp.time + timestamp.utc_offset;
    const auto offset = std::chrono::abs(timestamp.utc_offset);
    std::format_to(
        std::back_inserter(out),
        "{:%FT%T}{}{:%H:%M}",
        local,
        timestamp.utc_offset < std::chrono::seconds(0) ? '-' : '+',
        std::chrono::hh_mm_ss(offset)
    );
}

} // namespace

auto enabled(Level level) -> bool {
    return level <= state.threshold;
}

auto emit(
    Level level,
    std::span<const Field> fields,
    std::string_view format,
    std::format_args args,
    std::source_location where
) -> void {
    const bool detailed = state.threshold == Level::debug;
    Record record{
        .level = level,
        .module = module_of(where.file_name()),
        .message = std::vformat(format, args),
        .fields = {},
        .where = where,
    };
    for (const auto& field : fields) {
        std::string value;
        field.format_to(value, detailed);
        record.fields.emplace_back(field.key(), std::move(value));
    }

    if (state.records != nullptr) {
        state.records->push_back(std::move(record));
        return;
    }
    const Style style{.output = state.output, .locations = detailed};
    write_all(STDERR_FILENO, render(record, style, now()));
}

auto init(Level threshold) -> void {
    // localtime_r, unlike localtime, needn't read $TZ itself.
    tzset();
    const auto env = [](const char* name) -> std::optional<std::string_view> {
        if (const char* value = std::getenv(name)) {
            return value;
        }
        return std::nullopt;
    };
    state.threshold = threshold;
    state.output = detect_output(STDERR_FILENO, env("JOURNAL_STREAM"), env("NO_COLOR"));
}

auto detect_output(
    int fd,
    std::optional<std::string_view> journal_stream,
    std::optional<std::string_view> no_color
) -> Output {
    if (journal_stream && is_stream(fd, *journal_stream)) {
        return Output::journal;
    }
    // https://no-color.org: set and not empty.
    const bool colour_disabled = no_color && !no_color->empty();
    if (isatty(fd) == 1 && !colour_disabled) {
        return Output::colour;
    }
    return Output::plain;
}

auto render(const Record& record, Style style, Timestamp timestamp) -> std::string {
    const bool colour = style.output == Output::colour;
    std::string line;
    if (style.output == Output::journal) {
        std::format_to(std::back_inserter(line), "<{}>", priority(record.level));
    } else {
        if (colour) {
            line += dim;
        }
        append_timestamp(line, timestamp);
        if (colour) {
            line += reset;
        }
        line += ' ';
        if (colour) {
            std::format_to(
                std::back_inserter(line),
                "{}{}{}",
                level_colour(record.level),
                level_label(record.level),
                reset
            );
        } else {
            line += level_label(record.level);
        }
        line += ' ';
    }

    std::format_to(std::back_inserter(line), "{}: ", record.module);
    append_escaped(line, record.message, false);
    for (const auto& [key, value] : record.fields) {
        line += ' ';
        if (colour) {
            std::format_to(std::back_inserter(line), "{}{}={}", dim, key, reset);
        } else {
            std::format_to(std::back_inserter(line), "{}=", key);
        }
        if (needs_quotes(value)) {
            line += '"';
            append_escaped(line, value, true);
            line += '"';
        } else {
            line += value;
        }
    }
    if (style.locations) {
        const auto location = std::format("({}:{})", record.where.file_name(), record.where.line());
        if (colour) {
            std::format_to(std::back_inserter(line), " {}{}{}", dim, location, reset);
        } else {
            std::format_to(std::back_inserter(line), " {}", location);
        }
    }
    line += '\n';
    return line;
}

Capture::Capture(Level threshold)
        : previous_threshold_(state.threshold), previous_records_(state.records) {
    state.threshold = threshold;
    state.records = &records_;
}

Capture::~Capture() {
    state.threshold = previous_threshold_;
    state.records = previous_records_;
}

} // namespace mired::log
