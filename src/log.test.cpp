// GoogleTest's and the POSIX headers have to come before `import std;` in
// the same file.
#include <gtest/gtest.h>

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

import std;
import mired.err;
import mired.log;

namespace {

// Counts how often it is formatted.
struct Counted {
    int* count;
};

} // namespace

template <>
struct std::formatter<Counted> : std::formatter<int> {
    template <typename Context>
    auto format(const Counted& counted, Context& context) const {
        ++*counted.count;
        return std::formatter<int>::format(*counted.count, context);
    }
};

// Inside mired, so `log` is mired::log rather than the C library's ::log.
namespace mired {
namespace {

using namespace std::chrono_literals;

struct [[=err::display("writing {path} failed")]]
WriteFailed {
    std::string path;
};

using Fields = std::vector<std::pair<std::string_view, std::string>>;

auto here(std::source_location where = std::source_location::current()) -> std::source_location {
    return where;
}

auto record(log::Level level, std::string message, Fields fields = {}) -> log::Record {
    return {
        .level = level,
        .module = "backend",
        .message = std::move(message),
        .fields = std::move(fields),
        .where = here(),
    };
}

// 2026-11-26 11:02:07.433 UTC, logged at UTC+3.
constexpr log::Timestamp istanbul{
    .time = std::chrono::sys_days{2026y / 11 / 26} + 11h + 2min + 7s + 433ms,
    .utc_offset = 3h,
};

TEST(Log, RecordHasTheFormattedMessageAndFieldsInOrder) {
    log::Capture capture;
    const std::string output = "DP-1";
    log::info({{"output", output}, {"kelvin", 4500}}, "applied {} K", 4500);
    ASSERT_EQ(capture.records().size(), 1u);
    const auto& logged = capture.records().front();
    EXPECT_EQ(logged.level, log::Level::info);
    EXPECT_EQ(logged.message, "applied 4500 K");
    const Fields fields{{"output", "DP-1"}, {"kelvin", "4500"}};
    EXPECT_EQ(logged.fields, fields);
}

TEST(Log, RecordHasTheCallersLocationAndModule) {
    log::Capture capture;
    // `at` is taken in the same expression, so it names the same line.
    const auto at = (log::warning("gamma control failed"), here());
    ASSERT_EQ(capture.records().size(), 1u);
    const auto& logged = capture.records().front();
    EXPECT_EQ(logged.where.line(), at.line());
    EXPECT_STREQ(logged.where.file_name(), at.file_name());
    EXPECT_EQ(logged.module, "log");
}

TEST(Log, RecordsBelowTheThresholdAreDroppedUnformatted) {
    log::Capture capture(log::Level::notice);
    int formatted = 0;
    log::info({{"value", Counted{&formatted}}}, "dropped");
    EXPECT_TRUE(capture.records().empty());
    EXPECT_EQ(formatted, 0);

    log::notice({{"value", Counted{&formatted}}}, "kept");
    EXPECT_EQ(capture.records().size(), 1u);
    EXPECT_EQ(formatted, 1);
}

TEST(Log, ErrorFieldsHaveLocationsOnlyAtTheDebugThreshold) {
    const err::Error error(WriteFailed{.path = "/dev/gamma"});
    {
        log::Capture capture(log::Level::info);
        log::error({{"error", error}}, "can't apply colour temperature");
        ASSERT_EQ(capture.records().size(), 1u);
        const Fields fields{{"error", std::format("{}", error)}};
        EXPECT_EQ(capture.records().front().fields, fields);
    }
    {
        log::Capture capture(log::Level::debug);
        log::error({{"error", error}}, "can't apply colour temperature");
        ASSERT_EQ(capture.records().size(), 1u);
        const Fields fields{{"error", std::format("{:#}", error)}};
        EXPECT_EQ(capture.records().front().fields, fields);
    }
}

TEST(Log, CaptureRestoresTheThresholdItReplaced) {
    log::Capture outer(log::Level::info);
    {
        log::Capture inner(log::Level::debug);
        log::debug("inner");
        EXPECT_EQ(inner.records().size(), 1u);
    }
    log::debug("outer");
    EXPECT_TRUE(outer.records().empty());
}

TEST(Render, PlainLineHasLocalTimestampLevelModuleAndFields) {
    const auto line = log::render(
        record(
            log::Level::info,
            "applied colour temperature",
            {{"output", "DP-1"}, {"kelvin", "4500"}}
        ),
        {.output = log::Output::plain},
        istanbul
    );
    EXPECT_EQ(
        line,
        "2026-11-26T14:02:07.433+03:00 INFO  backend: applied colour temperature "
        "output=DP-1 kelvin=4500\n"
    );
}

TEST(Render, NegativeOffsetMovesTheLocalDateBack) {
    const log::Timestamp timestamp{
        .time = std::chrono::sys_days{2026y / 11 / 26} + 2h + 15min,
        .utc_offset = -(9h + 30min),
    };
    EXPECT_EQ(
        log::render(record(log::Level::warning, "late"), {.output = log::Output::plain}, timestamp),
        "2026-11-25T16:45:00.000-09:30 WARN  backend: late\n"
    );
}

TEST(Render, JournalLineHasThePriorityInsteadOfTimestampAndLevel) {
    // sd-daemon(3): <3> SD_ERR, <4> SD_WARNING, <5> SD_NOTICE, <6> SD_INFO,
    // <7> SD_DEBUG.
    const std::array<std::pair<log::Level, std::string_view>, 5> priorities{{
        {log::Level::error, "<3>"},
        {log::Level::warning, "<4>"},
        {log::Level::notice, "<5>"},
        {log::Level::info, "<6>"},
        {log::Level::debug, "<7>"},
    }};
    for (const auto& [level, prefix] : priorities) {
        EXPECT_EQ(
            log::render(
                record(level, "applied", {{"output", "DP-1"}}),
                {.output = log::Output::journal},
                istanbul
            ),
            std::format("{}backend: applied output=DP-1\n", prefix)
        );
    }
}

TEST(Render, ValuesThatWouldBreakKeyValueParsingAreQuoted) {
    const auto line = log::render(
        record(
            log::Level::info,
            "outputs",
            {
                {"model", "Dell G2724D"},
                {"name", ""},
                {"quote", "a\"b"},
                {"pair", "a=b"},
                {"path", "C:\\x"},
                {"lines", "a\nb"},
                {"plain", "/dev/gamma"},
            }
        ),
        {.output = log::Output::journal},
        istanbul
    );
    EXPECT_EQ(
        line,
        "<6>backend: outputs model=\"Dell G2724D\" name=\"\" quote=\"a\\\"b\" pair=\"a=b\" "
        "path=\"C:\\\\x\" lines=\"a\\nb\" plain=/dev/gamma\n"
    );
}

TEST(Render, MessageControlCharactersAreEscapedSoARecordStaysOneLine) {
    EXPECT_EQ(
        log::render(
            record(log::Level::info, "first\nsecond\x01"),
            {.output = log::Output::journal},
            istanbul
        ),
        "<6>backend: first\\nsecond\\x01\n"
    );
}

TEST(Render, ColourOutputColoursTheLevelAndDimsTheRest) {
    const auto line = log::render(
        record(log::Level::error, "failed", {{"output", "DP-1"}}),
        {.output = log::Output::colour},
        istanbul
    );
    // ECMA-48 SGR: 2 dim, 1;31 bold red, 0 reset.
    EXPECT_EQ(
        line,
        "\x1b[2m2026-11-26T14:02:07.433+03:00\x1b[0m \x1b[1;31mERROR\x1b[0m backend: failed "
        "\x1b[2moutput=\x1b[0mDP-1\n"
    );
}

TEST(Render, LocationsAreAppendedWhenRequested) {
    const auto logged = record(log::Level::debug, "binding output");
    EXPECT_EQ(
        log::render(logged, {.output = log::Output::journal, .locations = true}, istanbul),
        std::format(
            "<7>backend: binding output ({}:{})\n",
            logged.where.file_name(),
            logged.where.line()
        )
    );
}

TEST(DetectOutput, JournalWhenTheStreamNamesThisFd) {
    std::array<int, 2> pipe_fds{};
    ASSERT_EQ(pipe(pipe_fds.data()), 0);
    struct stat status{};
    ASSERT_EQ(fstat(pipe_fds[1], &status), 0);
    const auto stream = std::format("{}:{}", status.st_dev, status.st_ino);
    const auto other = std::format("{}:{}", status.st_dev, status.st_ino + 1);

    EXPECT_EQ(log::detect_output(pipe_fds[1], stream, std::nullopt), log::Output::journal);
    EXPECT_EQ(log::detect_output(pipe_fds[1], other, std::nullopt), log::Output::plain);
    EXPECT_EQ(log::detect_output(pipe_fds[1], "garbage", std::nullopt), log::Output::plain);
    EXPECT_EQ(log::detect_output(pipe_fds[1], std::nullopt, std::nullopt), log::Output::plain);
    close(pipe_fds[0]);
    close(pipe_fds[1]);
}

TEST(DetectOutput, ColourOnATerminalUnlessNoColorIsSet) {
    const int controller = posix_openpt(O_RDWR | O_NOCTTY);
    if (controller < 0) {
        GTEST_SKIP() << "no pseudo-terminals here";
    }
    ASSERT_EQ(grantpt(controller), 0);
    ASSERT_EQ(unlockpt(controller), 0);
    const int terminal = open(ptsname(controller), O_RDWR | O_NOCTTY);
    ASSERT_GE(terminal, 0);

    EXPECT_EQ(log::detect_output(terminal, std::nullopt, std::nullopt), log::Output::colour);
    EXPECT_EQ(log::detect_output(terminal, std::nullopt, "1"), log::Output::plain);
    // no-color.org: an empty value doesn't count.
    EXPECT_EQ(log::detect_output(terminal, std::nullopt, ""), log::Output::colour);
    close(terminal);
    close(controller);
}

} // namespace
} // namespace mired
