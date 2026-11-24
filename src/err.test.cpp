// GoogleTest's and the POSIX headers have to come before `import std;` in
// the same file.
#include <gtest/gtest.h>

#include <errno.h>
#include <unistd.h>

import std;
import mired.err;

namespace err = mired::err;

namespace {

struct [[=err::display("writing {path} failed after {attempts} attempts")]]
WriteFailed {
    std::string path;
    int attempts;
};

struct [[=err::display("uploading gamma ramp for {output}")]]
UploadRamp {
    std::string output;
    std::optional<err::Error> source = {};
};

struct [[=err::display("applying {kelvin} K")]]
ApplyTemperature {
    int kelvin;
    std::optional<err::Error> source = {};
};

struct [[=err::display("bad {nope}")]]
UnknownField {
    int value;
};

struct [[=err::display("writing {path")]]
Unterminated {
    std::string path;
};

struct [[=err::display("wrapped {source}")]]
UnformattableField {
    std::optional<err::Error> source = {};
};

struct [[=err::display("wrapped")]]
SourceOfWrongType {
    int source = 0;
};

struct [[=err::display("wrapped")]]
SourceWithoutInitializer {
    std::optional<err::Error> source;
};

struct [[=err::display("failed")]]
Failed {};

struct NoDisplay {
    int value;
};

static_assert(err::check_variant<WriteFailed>().empty());
static_assert(err::check_variant<UploadRamp>().empty());
static_assert(
    err::check_variant<UnknownField>() == "UnknownField: display text names unknown field {nope}"
);
static_assert(
    err::check_variant<Unterminated>()
    == "Unterminated: display text has an unterminated placeholder"
);
static_assert(
    err::check_variant<UnformattableField>()
    == "UnformattableField: field {source} can't be formatted"
);
static_assert(
    err::check_variant<SourceOfWrongType>()
    == "SourceOfWrongType: field `source` must be a std::optional<err::Error>"
);
static_assert(
    err::check_variant<SourceWithoutInitializer>()
    == "SourceWithoutInitializer: field `source` needs a default member initializer (`= {}`)"
);
static_assert(
    err::check_variant<NoDisplay>() == "NoDisplay needs exactly one err::display annotation"
);

// Only annotated variants make an Error, and only explicitly: an implicit
// conversion inside std::expected would record a location in <expected>.
static_assert(std::is_constructible_v<err::Error, WriteFailed>);
static_assert(!std::is_convertible_v<WriteFailed, err::Error>);
static_assert(!std::is_constructible_v<err::Error, NoDisplay>);
static_assert(!std::is_constructible_v<err::Error, int>);

auto write() -> err::Result<void> {
    return err::fail(WriteFailed{.path = "/dev/gamma", .attempts = 3});
}

auto upload() -> err::Result<void> {
    return write().transform_error(err::context(UploadRamp{.output = "DP-1"}));
}

auto apply() -> err::Result<void> {
    return upload().transform_error(err::context(ApplyTemperature{.kelvin = 3400}));
}

auto here(std::source_location where = std::source_location::current()) -> std::source_location {
    return where;
}

auto is_this_file(const std::source_location& where) -> bool {
    return std::string_view(where.file_name()).ends_with("err.test.cpp");
}

} // namespace

TEST(Error, DisplayReplacesPlaceholdersWithFields) {
    const err::Error error(WriteFailed{.path = "/dev/gamma", .attempts = 3});
    EXPECT_EQ(error.message(), "writing /dev/gamma failed after 3 attempts");
}

TEST(Error, FormatListsMessagesFromOutermostToInnermost) {
    EXPECT_EQ(
        std::format("{}", apply().error()),
        "applying 3400 K: uploading gamma ramp for DP-1: "
        "writing /dev/gamma failed after 3 attempts"
    );
}

TEST(Error, AlternateFormatAddsEachLocation) {
    const auto inner = std::source_location::current();
    const auto outer = std::source_location::current();
    const auto error = err::context(UploadRamp{.output = "DP-1"}, outer)(
        err::Error(WriteFailed{.path = "/dev/gamma", .attempts = 3}, inner)
    );
    EXPECT_EQ(
        std::format("{:#}", error),
        std::format(
            "uploading gamma ramp for DP-1 ({}:{}): "
            "writing /dev/gamma failed after 3 attempts ({}:{})",
            outer.file_name(),
            outer.line(),
            inner.file_name(),
            inner.line()
        )
    );
}

TEST(Error, FailRecordsTheCallersLocation) {
    // The failure converts into an err::Result, as in `return err::fail(…)`.
    // `at` is taken in the same expression, so it names the same line.
    const auto [result, at] = [] -> std::pair<err::Result<void>, std::source_location> {
        return {err::fail(Failed{}), here()};
    }();
    EXPECT_EQ(result.error().where().line(), at.line());
    EXPECT_TRUE(is_this_file(result.error().where()));
}

TEST(Error, ContextRecordsWhereItWasAdded) {
    // `at` is taken in the same expression as the context, so it names the
    // same line.
    const auto [wrap, at] = std::pair(err::context(UploadRamp{.output = "DP-1"}), here());
    const auto result = write().transform_error(wrap);
    EXPECT_EQ(result.error().where().line(), at.line());
    EXPECT_TRUE(is_this_file(result.error().where()));
}

TEST(Error, IsAndAsMatchOnlyTheHeldVariant) {
    const auto error = upload().error();
    EXPECT_TRUE(error.is<UploadRamp>());
    EXPECT_FALSE(error.is<WriteFailed>());
    const auto* ramp = error.as<UploadRamp>();
    ASSERT_NE(ramp, nullptr);
    EXPECT_EQ(ramp->output, "DP-1");
    EXPECT_EQ(error.as<WriteFailed>(), nullptr);
}

TEST(Error, SourceIsTheWrappedError) {
    const auto error = upload().error();
    const auto* source = error.source();
    ASSERT_NE(source, nullptr);
    EXPECT_TRUE(source->is<WriteFailed>());
    EXPECT_EQ(source->source(), nullptr);
}

TEST(Error, NameIsTheUnqualifiedVariantTypeName) {
    EXPECT_EQ(upload().error().name(), "UploadRamp");
}

TEST(Error, CopyOutlivesTheOriginal) {
    std::optional<err::Error> copy;
    {
        const auto original = apply().error();
        copy = original;
    }
    EXPECT_EQ(
        std::format("{}", *copy),
        "applying 3400 K: uploading gamma ramp for DP-1: "
        "writing /dev/gamma failed after 3 attempts"
    );
}

TEST(SystemCallFailed, NamesTheCallAndTheErrno) {
#ifndef __GLIBC__
    GTEST_SKIP() << "errno names come from glibc";
#endif
    const err::Error error(err::SystemCallFailed{.call = "close", .code = {EBADF}});
    // glibc's strerror text for EBADF.
    EXPECT_EQ(error.message(), "close failed: Bad file descriptor (EBADF)");
}

TEST(Errno, LastIsWhatTheFailedCallSet) {
    ASSERT_EQ(close(-1), -1);
    EXPECT_EQ(err::Errno::last(), err::Errno{EBADF});
}
