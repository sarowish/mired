// Helpers for the modules that generate code from annotated structs by
// reflection: text that annotations can hold, and lookups of members and
// annotations.
export module mired.reflect;

import std;

namespace mired::reflect {

// Not constexpr, so calling it while building a FixedString at compile time
// makes the construction fail, naming the problem.
[[noreturn]] inline auto text_is_too_long() -> void {
    std::abort();
}

} // namespace mired::reflect

export namespace mired::reflect {

// Text in a fixed-capacity array. Annotation values must be structural,
// which std::string and std::string_view aren't, so annotations hold their
// text in one of these. (`std::define_static_string` would give a
// structural pointer, but GCC 16 fails to constant-evaluate reads of its data
// under UBSan's null checks.)
template <std::size_t Capacity>
struct FixedString {
    char text[Capacity]{};
    std::size_t size = 0;

    constexpr FixedString() = default;

    consteval explicit FixedString(std::string_view source) : size(source.size()) {
        if (source.size() > Capacity) {
            text_is_too_long();
        }
        std::ranges::copy(source, text);
    }

    constexpr auto view() const -> std::string_view {
        return {text, size};
    }
};

// T's non-static data members, private ones included, as an array
// `template for` can expand.
template <typename T>
consteval auto members() {
    return std::define_static_array(
        std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked())
    );
}

// How many annotations of type Annotation `entity` has.
template <typename Annotation>
consteval auto annotation_count(std::meta::info entity) -> std::size_t {
    return std::meta::annotations_of_with_type(entity, ^^Annotation).size();
}

// `entity`'s first annotation of type Annotation, if it has one.
template <typename Annotation>
consteval auto annotation(std::meta::info entity) -> std::optional<Annotation> {
    const auto found = std::meta::annotations_of_with_type(entity, ^^Annotation);
    if (found.empty()) {
        return std::nullopt;
    }
    return std::meta::extract<Annotation>(found.front());
}

} // namespace mired::reflect
