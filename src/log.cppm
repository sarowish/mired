// Logging to stderr. A record has a level, a message checked like
// std::format's, the caller's location and optional key/value fields:
//
//     log::info("mired {} started", version);
//     log::info({{"output", output.name}, {"kelvin", kelvin}}, "applied colour temperature");
//     log::error({{"error", error}}, "can't apply colour temperature");
//
// Under journald, each line starts with a `<N>` syslog priority, which the
// journal uses as the entry's priority; the journal adds its own timestamp.
// Anywhere else a line starts with a local RFC 3339 timestamp and the level,
// coloured on a terminal unless NO_COLOR is set.
export module mired.log;

import std;
import mired.err;

export namespace mired::log {

// From most to least severe. A threshold lets through its own level and
// every level above it.
enum class Level {
    error,
    warning,
    notice,
    info,
    debug,
};

} // namespace mired::log

namespace mired::log {

// Not constexpr, so calling it while checking a key at compile time makes
// the check fail, naming the problem.
[[noreturn]] inline auto field_key_must_be_lowercase_letters_digits_or_underscores() -> void {
    std::abort();
}

} // namespace mired::log

export namespace mired::log {

// A field's key, checked at compile time. Keys will become journal field
// names (`MIRED_<KEY>=`), so they are limited to `[a-z0-9_]`.
class Key {
public:
    consteval Key(const char* name) : name_(name) {
        if (name_.empty()) {
            field_key_must_be_lowercase_letters_digits_or_underscores();
        }
        for (const char c : name_) {
            if (!(('a' <= c && c <= 'z') || ('0' <= c && c <= '9') || c == '_')) {
                field_key_must_be_lowercase_letters_digits_or_underscores();
            }
        }
    }

    constexpr auto name() const -> std::string_view {
        return name_;
    }

private:
    std::string_view name_;
};

// A key and a reference to a value. The value is formatted only if its
// record is logged, so a field must not outlive the logging call.
//
// The value's type is erased by hand: its address, and a function
// instantiated for its type that casts the address back. (C++26's
// `std::function_ref(std::cw<&f>, value)` would do the same, but GCC 16
// rejects it under UBSan's null checks: they make the `&f != nullptr` in
// libstdc++'s static_assert non-constant.)
class Field {
public:
    template <std::formattable<char> T>
    Field(Key key, const T& value) : key_(key), value_(&value), format_(&format_value<T>) {}

    auto key() const -> std::string_view {
        return key_.name();
    }

    // With `detailed` (at the debug threshold), errors include their
    // locations.
    auto format_to(std::string& out, bool detailed) const -> void {
        format_(out, value_, detailed);
    }

private:
    template <typename T>
    static auto format_value(std::string& out, const void* value, bool detailed) -> void {
        const auto& typed = *static_cast<const T*>(value);
        if constexpr (std::same_as<T, err::Error>) {
            if (detailed) {
                std::format_to(std::back_inserter(out), "{:#}", typed);
                return;
            }
        }
        std::format_to(std::back_inserter(out), "{}", typed);
    }

    Key key_;
    const void* value_;
    void (*format_)(std::string&, const void*, bool);
};

// A format string checked against its arguments, with the place it was
// written. The location is taken here, as a default argument of the
// constructor, because a logging call's argument pack leaves no room for
// one after it.
template <typename... Args>
struct Message {
    std::format_string<Args...> text;
    std::source_location where;

    template <typename Text>
        requires std::convertible_to<const Text&, std::string_view>
    consteval Message(
        const Text& format,
        std::source_location location = std::source_location::current()
    )
            : text(format), where(location) {}
};

// A record as logged, before it becomes a line.
struct Record {
    Level level;
    // The first path component under `src/` of the caller's file:
    // "backend" for src/backend/wlr.cpp.
    std::string_view module;
    std::string message;
    std::vector<std::pair<std::string_view, std::string>> fields;
    std::source_location where;
};

} // namespace mired::log

namespace mired::log {

auto enabled(Level level) -> bool;
auto emit(
    Level level,
    std::span<const Field> fields,
    std::string_view format,
    std::format_args args,
    std::source_location where
) -> void;

template <Level L>
struct Logger {
    template <typename... Args>
    auto operator()(Message<std::type_identity_t<Args>...> message, Args&&... args) const -> void {
        (*this)({}, message, std::forward<Args>(args)...);
    }

    template <typename... Args>
    auto operator()(
        std::initializer_list<Field> fields,
        Message<std::type_identity_t<Args>...> message,
        Args&&... args
    ) const -> void {
        if (enabled(L)) {
            emit(
                L,
                std::span(fields.begin(), fields.size()),
                message.text.get(),
                std::make_format_args(args...),
                message.where
            );
        }
    }
};

} // namespace mired::log

export namespace mired::log {

inline constexpr Logger<Level::error> error;
inline constexpr Logger<Level::warning> warning;
inline constexpr Logger<Level::notice> notice;
inline constexpr Logger<Level::info> info;
inline constexpr Logger<Level::debug> debug;

// Sets the threshold and works out how stderr is read. Call once, at
// startup; until then records at info and above go to stderr as plain
// lines.
auto init(Level threshold) -> void;

// Where lines go.
enum class Output {
    // The journal: `<N>` priority prefixes, no timestamp or colour.
    journal,
    // A terminal: timestamps and colour.
    colour,
    // Anything else: timestamps, no colour.
    plain,
};

// Output::journal if `fd` is the stream `journal_stream` (the value of
// $JOURNAL_STREAM, "<device>:<inode>") names; otherwise Output::colour on a
// terminal, unless `no_color` (the value of $NO_COLOR) is non-empty; and
// Output::plain otherwise.
auto detect_output(
    int fd,
    std::optional<std::string_view> journal_stream,
    std::optional<std::string_view> no_color
) -> Output;

struct Style {
    Output output = Output::plain;
    // Whether lines end with the caller's location.
    bool locations = false;
};

// A point in time and the local UTC offset there.
struct Timestamp {
    std::chrono::sys_time<std::chrono::milliseconds> time;
    std::chrono::seconds utc_offset;
};

// The line for `record`, ending in a newline.
auto render(const Record& record, Style style, Timestamp timestamp) -> std::string;

// For tests: while it exists, records go to it instead of stderr, and the
// threshold is `threshold`. Destroying it restores both.
class Capture {
public:
    explicit Capture(Level threshold = Level::info);
    ~Capture();
    Capture(const Capture&) = delete;
    auto operator=(const Capture&) -> Capture& = delete;

    auto records() const -> const std::vector<Record>& {
        return records_;
    }

private:
    std::vector<Record> records_;
    Level previous_threshold_;
    std::vector<Record>* previous_records_;
};

} // namespace mired::log
