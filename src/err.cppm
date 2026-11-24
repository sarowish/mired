// Error values: each error is a plain struct with typed fields and a
// display annotation, wrapped with context on its way up and carrying its
// cause as `source`.
//
//     struct [[=err::display("uploading gamma ramp for {output}")]]
//     UploadRamp {
//         std::string output;
//         std::optional<err::Error> source = {};
//     };
//
//     return err::fail(WriteFailed{.path = path});
//     write_ramp().transform_error(err::context(UploadRamp{.output = "DP-1"}));
export module mired.err;

import std;

export namespace mired::err {

// The display text of an error variant, given as an annotation. Each `{name}`
// placeholder is replaced by the variant's field of that name; literal braces
// aren't supported.
struct Display {
    // Annotation values must be structural, so this is a fixed-capacity
    // string. (`std::define_static_string` would also work, but GCC 16 fails
    // to constant-evaluate reads of its data under UBSan's null checks.)
    char text[256]{};
    std::size_t size = 0;

    consteval explicit Display(const char* source) {
        while (source[size] != '\0') {
            text[size] = source[size];
            ++size;
        }
    }

    constexpr auto view() const -> std::string_view {
        return {text, size};
    }
};

consteval auto display(const char* text) -> Display {
    return Display(text);
}

class Error;

} // namespace mired::err

namespace mired::err {

template <typename T>
consteval auto display_count() -> std::size_t {
    return std::meta::annotations_of_with_type(^^T, ^^Display).size();
}

// The non-static data member of T called `name`, or a null reflection.
template <typename T>
consteval auto member_named(std::string_view name) -> std::meta::info {
    for (auto member :
        std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked()))
    {
        if (std::meta::identifier_of(member) == name) {
            return member;
        }
    }
    return {};
}

} // namespace mired::err

export namespace mired::err {

// A type usable as an error variant: a class with exactly one display
// annotation.
template <typename T>
concept Variant = std::is_class_v<T> && display_count<T>() == 1;

// Problems with an error variant, or an empty string if there are none.
// Error checks this with a static_assert, so the message becomes the compile
// error.
template <typename T>
consteval auto check_variant() -> std::string {
    const std::string name(std::meta::identifier_of(^^T));
    if (display_count<T>() != 1) {
        return name + " needs exactly one err::display annotation";
    }

    const auto display =
        std::meta::extract<Display>(std::meta::annotations_of_with_type(^^T, ^^Display).front());
    const auto text = display.view();
    for (std::size_t open = text.find('{'); open != text.npos; open = text.find('{', open)) {
        const auto close = text.find('}', open);
        if (close == text.npos) {
            return name + ": display text has an unterminated placeholder";
        }
        const auto field_name = text.substr(open + 1, close - open - 1);
        const auto member = member_named<T>(field_name);
        if (member == std::meta::info{}) {
            return name + ": display text names unknown field {" + std::string(field_name) + "}";
        }
        const auto type = std::meta::remove_cvref(std::meta::type_of(member));
        constexpr auto formattable = ^^std::formattable;
        if (!std::meta::extract<bool>(std::meta::substitute(formattable, {type, ^^char}))) {
            return name + ": field {" + std::string(field_name) + "} can't be formatted";
        }
        open = close + 1;
    }

    // `source` holds the wrapped error. It must default to empty, so a
    // variant can be built with designated initializers before err::context
    // fills it in.
    if (const auto source = member_named<T>("source"); source != std::meta::info{}) {
        if (std::meta::remove_cvref(std::meta::type_of(source)) != ^^std::optional<Error>) {
            return name + ": field `source` must be a std::optional<err::Error>";
        }
        if (!std::meta::has_default_member_initializer(source)) {
            return name + ": field `source` needs a default member initializer (`= {}`)";
        }
    }
    return {};
}

} // namespace mired::err

namespace mired::err {

template <typename T>
inline constexpr char type_tag{};

template <typename T>
auto format_display(const T& value) -> std::string {
    static constexpr Display display =
        std::meta::extract<Display>(std::meta::annotations_of_with_type(^^T, ^^Display).front());
    constexpr auto ctx = std::meta::access_context::unchecked();
    const auto text = display.view();
    std::string out;
    std::size_t done = 0;
    for (std::size_t open = text.find('{'); open != text.npos; open = text.find('{', done)) {
        const auto close = text.find('}', open);
        out += text.substr(done, open - done);
        const auto field = text.substr(open + 1, close - open - 1);
        template for (constexpr auto member :
            std::define_static_array(std::meta::nonstatic_data_members_of(^^T, ctx))) {
            using Field = std::remove_cvref_t<typename[:std::meta::type_of(member):]>;
            if constexpr (std::formattable<Field, char>) {
                if (std::meta::identifier_of(member) == field) {
                    out += std::format("{}", value.[:member:]);
                }
            }
        }
        done = close + 1;
    }
    out += text.substr(done);
    return out;
}

struct Node {
    virtual ~Node() = default;
    virtual auto message() const -> std::string = 0;
    virtual auto name() const -> std::string_view = 0;
    virtual auto source() const -> const Error* = 0;
    virtual auto type() const -> const void* = 0;
};

template <Variant T>
struct Model;

} // namespace mired::err

export namespace mired::err {

// Any error variant, with the place it was created. Copies are deep.
//
// Formatting an Error with `{}` gives every message from it down to the
// innermost source, joined with ": "; `{:#}` also gives each one's location:
// "uploading gamma ramp for DP-1 (src/backend.cpp:120): writing … (…)".
class Error {
public:
    // Explicit, so library code (such as std::expected's converting
    // constructors) can't create an Error and record its own location; use
    // err::fail or err::context.
    template <Variant T>
    explicit Error(T value, std::source_location where = std::source_location::current());

    // The variant's display text.
    auto message() const -> std::string;
    // The variant's type name, e.g. "UploadRamp".
    auto name() const -> std::string_view;
    // The error this one wraps, if any.
    auto source() const -> const Error*;
    auto where() const -> std::source_location {
        return where_;
    }

    template <Variant T>
    auto is() const -> bool {
        return node_->type() == &type_tag<T>;
    }
    template <Variant T>
    auto as() const -> const T*;

private:
    std::polymorphic<Node> node_;
    std::source_location where_;
};

template <typename T>
using Result = std::expected<T, Error>;

// Fails with `variant`, recording the caller's location:
// `return err::fail(TemperatureOutOfRange{.kelvin = kelvin});`
template <Variant T>
auto fail(
    T variant,
    std::source_location where = std::source_location::current()
) -> std::unexpected<Error> {
    return std::unexpected(Error(std::move(variant), where));
}

// A variant that can wrap another error: its `source` field holds it.
template <typename T>
concept Wrapping = Variant<T> && requires(T value) {
    { value.source } -> std::same_as<std::optional<Error>&>;
};

// For `transform_error`: makes the failing error the `source` of `wrapping`,
// recording where context was added.
template <Wrapping T>
auto context(T wrapping, std::source_location where = std::source_location::current()) {
    return [wrapping = std::move(wrapping), where](Error error) -> Error {
        auto wrapped = wrapping;
        wrapped.source = std::move(error);
        return Error(std::move(wrapped), where);
    };
}

// The error number a failed C library call leaves in `errno`, such as
// ENOENT. Printed, it shows the C library's description and, where glibc
// provides it, the number's name; for example, ENOENT prints as
// "No such file or directory (ENOENT)".
struct Errno {
    int value;

    // The calling thread's current errno.
    static auto last() -> Errno;

    constexpr auto operator==(const Errno&) const -> bool = default;
};

// A system call that failed and set errno:
// `return err::fail(SystemCallFailed{.call = "epoll_ctl", .code = Errno::last()});`
struct [[=display("{call} failed: {code}")]]
SystemCallFailed {
    // The call's name, as a string literal.
    std::string_view call;
    Errno code;
};

} // namespace mired::err

namespace mired::err {

template <Variant T>
struct Model final : Node {
    static_assert(check_variant<T>().empty(), check_variant<T>());

    T value;

    explicit Model(T v) : value(std::move(v)) {}

    auto message() const -> std::string override {
        return format_display(value);
    }
    auto name() const -> std::string_view override {
        return std::meta::identifier_of(^^T);
    }
    auto source() const -> const Error* override {
        if constexpr (Wrapping<T>) {
            return value.source ? &*value.source : nullptr;
        } else {
            return nullptr;
        }
    }
    auto type() const -> const void* override {
        return &type_tag<T>;
    }
};

template <Variant T>
Error::Error(T value, std::source_location where)
        : node_(std::in_place_type<Model<T>>, std::move(value)), where_(where) {}

template <Variant T>
auto Error::as() const -> const T* {
    if (!is<T>()) {
        return nullptr;
    }
    return &static_cast<const Model<T>&>(*node_).value;
}

// Not constexpr, so calling it while checking a format string at compile
// time makes the check fail, naming the problem.
[[noreturn]] inline auto error_format_spec_must_be_empty_or_hash() -> void {
    std::abort();
}

// The same, for Errno, which takes no format spec.
[[noreturn]] inline auto errno_format_spec_must_be_empty() -> void {
    std::abort();
}

// Errno's message and name, as it formats.
auto describe(Errno code) -> std::string;

} // namespace mired::err

template <>
struct std::formatter<mired::err::Error> {
    bool with_locations = false;

    constexpr auto parse(std::format_parse_context& context) {
        auto it = context.begin();
        if (it != context.end() && *it == '#') {
            with_locations = true;
            ++it;
        }
        if (it != context.end() && *it != '}') {
            mired::err::error_format_spec_must_be_empty_or_hash();
        }
        return it;
    }

    template <typename Context>
    auto format(const mired::err::Error& error, Context& context) const {
        auto out = context.out();
        for (const auto* link = &error; link != nullptr; link = link->source()) {
            if (link != &error) {
                out = std::format_to(out, ": ");
            }
            out = std::format_to(out, "{}", link->message());
            if (with_locations) {
                const auto where = link->where();
                out = std::format_to(out, " ({}:{})", where.file_name(), where.line());
            }
        }
        return out;
    }
};

template <>
struct std::formatter<mired::err::Errno> {
    constexpr auto parse(std::format_parse_context& context) {
        if (context.begin() != context.end() && *context.begin() != '}') {
            mired::err::errno_format_spec_must_be_empty();
        }
        return context.begin();
    }

    template <typename Context>
    auto format(mired::err::Errno code, Context& context) const {
        return std::format_to(context.out(), "{}", mired::err::describe(code));
    }
};
