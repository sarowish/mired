// GoogleTest's header has to come before `import std;` in the same file.
#include <gtest/gtest.h>

import std;
import mired.err;
import mired.cli;

namespace {

namespace cli = mired::cli;
namespace err = mired::err;

struct [[=err::display("{kelvin} K is too warm")]]
TooWarm {
    std::uint32_t kelvin;
};

struct Kelvin {
    std::uint32_t value;

    constexpr auto operator==(const Kelvin&) const -> bool = default;
};

auto to_kelvin(std::uint32_t value) -> err::Result<Kelvin> {
    if (value > 10'000) {
        return err::fail(TooWarm{.kelvin = value});
    }
    return Kelvin{value};
}

struct [[=cli::about("Adjusts things.")]]
Options {
    [[=cli::short_name('t'),
      =cli::help("Start at this temperature"),
      =cli::value_name("kelvin"),
      =cli::parse_with(&to_kelvin)]]
    std::optional<Kelvin> temperature;

    [[=cli::short_name('v'), =cli::help("Log more")]]
    bool verbose = false;

    [[=cli::short_name('q'), =cli::help("Log less")]]
    bool quiet = false;

    [[=cli::short_name('n'), =cli::help("How many")]]
    std::optional<std::int8_t> count;

    [[=cli::help("Only this output")]]
    std::optional<std::string> output_name;
};

auto parse(std::initializer_list<std::string_view> args) -> err::Result<cli::Parsed<Options>> {
    return cli::parse<Options>(std::span(args.begin(), args.size()));
}

// The options from `args`, which must parse and ask to run.
auto options(std::initializer_list<std::string_view> args) -> Options {
    const auto parsed = parse(args);
    if (!parsed) {
        ADD_FAILURE() << std::format("{}", parsed.error());
        return {};
    }
    EXPECT_EQ(parsed->action, cli::Action::run);
    return parsed->options;
}

struct [[=err::display("parsed without an error")]]
NoError {};

// The error from `args`, which must fail to parse.
auto error(std::initializer_list<std::string_view> args) -> err::Error {
    auto parsed = parse(args);
    if (parsed) {
        return err::Error(NoError{});
    }
    return std::move(parsed).error();
}

TEST(Parse, NoArgumentsLeaveEveryFlagUnset) {
    const auto parsed = options({});
    EXPECT_EQ(parsed.temperature, std::nullopt);
    EXPECT_FALSE(parsed.verbose);
    EXPECT_FALSE(parsed.quiet);
    EXPECT_EQ(parsed.count, std::nullopt);
    EXPECT_EQ(parsed.output_name, std::nullopt);
}

TEST(Parse, AcceptsEachWayOfGivingAValue) {
    const auto expected = std::optional(Kelvin{4000});
    EXPECT_EQ(options({"--temperature", "4000"}).temperature, expected);
    EXPECT_EQ(options({"--temperature=4000"}).temperature, expected);
    EXPECT_EQ(options({"-t", "4000"}).temperature, expected);
    EXPECT_EQ(options({"-t4000"}).temperature, expected);
}

TEST(Parse, BundledSwitchesCanEndWithAValuedFlag) {
    const auto attached = options({"-vqt4000"});
    EXPECT_TRUE(attached.verbose);
    EXPECT_TRUE(attached.quiet);
    EXPECT_EQ(attached.temperature, std::optional(Kelvin{4000}));

    const auto separate = options({"-vt", "4000"});
    EXPECT_TRUE(separate.verbose);
    EXPECT_EQ(separate.temperature, std::optional(Kelvin{4000}));
}

TEST(Parse, TheArgumentAfterAValuedFlagIsItsValueEvenWithADash) {
    EXPECT_EQ(options({"-n", "-5"}).count, std::optional<std::int8_t>(-5));
    EXPECT_EQ(
        options({"--output-name", "--verbose"}).output_name,
        std::optional<std::string>("--verbose")
    );
}

TEST(Parse, LongNamesUseDashesForUnderscores) {
    EXPECT_EQ(options({"--output-name", "DP-1"}).output_name, std::optional<std::string>("DP-1"));
    EXPECT_EQ(std::format("{}", error({"--output_name", "DP-1"})), "unknown flag --output_name");
}

TEST(Parse, TheLastOfARepeatedFlagWins) {
    EXPECT_EQ(
        options({"-t", "3000", "--temperature", "4000"}).temperature,
        std::optional(Kelvin{4000})
    );
}

TEST(Parse, HelpAndVersionEndParsingWhereTheyAppear) {
    const auto action = [](std::initializer_list<std::string_view> args) {
        const auto parsed = parse(args);
        EXPECT_TRUE(parsed.has_value());
        return parsed ? parsed->action : cli::Action::run;
    };
    EXPECT_EQ(action({"--help"}), cli::Action::help);
    EXPECT_EQ(action({"-h", "--bogus"}), cli::Action::help);
    EXPECT_EQ(action({"-vh"}), cli::Action::help);
    EXPECT_EQ(action({"--version"}), cli::Action::version);
    EXPECT_EQ(action({"-V", "--help"}), cli::Action::version);
    EXPECT_FALSE(parse({"--bogus", "--help"}).has_value());
}

TEST(Parse, ErrorsNameTheFlagAsTyped) {
    struct Case {
        std::initializer_list<std::string_view> args;
        std::string message;
    };
    const std::array<Case, 10> cases{{
        {{"--bogus"}, "unknown flag --bogus"},
        {{"--bogus=1"}, "unknown flag --bogus"},
        {{"-vx"}, "unknown flag -x"},
        // Shortened long names would turn ambiguous as flags are added.
        {{"--temp", "4000"}, "unknown flag --temp"},
        {{"--temperature"}, "--temperature needs a value"},
        {{"-vt"}, "-t needs a value"},
        {{"--verbose=yes"}, "--verbose doesn't take a value"},
        {{"--help=yes"}, "--help doesn't take a value"},
        {{"DP-1"}, "unexpected argument \"DP-1\""},
        {{"--", "-v"}, "unexpected argument \"-v\""},
    }};
    for (const auto& [args, message] : cases) {
        EXPECT_EQ(std::format("{}", error(args)), message);
    }
}

TEST(Parse, InvalidValuesKeepTheConversionsError) {
    EXPECT_EQ(
        std::format("{}", error({"-t", "20000"})),
        "invalid value \"20000\" for -t: 20000 K is too warm"
    );
    // parse_with's function takes a std::uint32_t, which "4000K" isn't.
    EXPECT_EQ(
        std::format("{}", error({"--temperature=4000K"})),
        "invalid value \"4000K\" for --temperature: expected an integer from 0 to 4294967295"
    );
    EXPECT_EQ(
        std::format("{}", error({"-n", "128"})),
        "invalid value \"128\" for -n: expected an integer from -128 to 127"
    );
}

struct Timing {
    [[=cli::help("Wait this long")]]
    std::optional<std::chrono::milliseconds> wait;
};

auto wait_for(std::string_view value) -> err::Result<std::optional<std::chrono::milliseconds>> {
    const std::array<std::string_view, 2> args{"--wait", value};
    auto parsed = cli::parse<Timing>(args);
    if (!parsed) {
        return std::unexpected(std::move(parsed).error());
    }
    return parsed->options.wait;
}

TEST(Parse, DurationsTakeMillisecondsOrSeconds) {
    using std::chrono::milliseconds;
    const std::array<std::pair<std::string_view, milliseconds>, 8> cases{{
        {"500ms", milliseconds(500)},
        {"2s", milliseconds(2000)},
        {"1.5s", milliseconds(1500)},
        {"0.25s", milliseconds(250)},
        // Zeros past the last millisecond say nothing finer.
        {"1.500s", milliseconds(1500)},
        {"3.0ms", milliseconds(3)},
        {"0", milliseconds(0)},
        // The longest a D-Bus duration can be.
        {"2147483.647s", milliseconds(2'147'483'647)},
    }};
    for (const auto& [text, expected] : cases) {
        const auto parsed = wait_for(text);
        ASSERT_TRUE(parsed.has_value()) << text << ": " << std::format("{}", parsed.error());
        EXPECT_EQ(*parsed, std::optional(expected)) << text;
    }
}

TEST(Parse, DurationsNeedAUnitAndWholeMilliseconds) {
    // A bare number could mean either unit; finer than a millisecond can't
    // be kept; anything longer than INT32_MAX ms can't go over D-Bus.
    for (const auto text :
        {
            "500",
            "1.5",
            ".5s",
            "1.s",
            "1.2345s",
            "0.5ms",
            "-1s",
            "+1s",
            "1 s",
            "1min",
            "1S",
            "ms",
            "",
            "2147483648ms",
            "2147484s",
            "99999999999999999999s",
        })
    {
        const auto parsed = wait_for(text);
        ASSERT_FALSE(parsed.has_value()) << text;
        EXPECT_EQ(
            std::format("{}", parsed.error()),
            std::format(
                "invalid value \"{}\" for --wait: expected a duration such as 500ms, 1.5s or 0, up "
                "to 2147483647ms",
                text
            )
        );
    }
}

TEST(Help, ListsEveryFlagInAlignedColumns) {
    EXPECT_EQ(
        cli::help_text<Options>("mired"),
        "Adjusts things.\n"
        "\n"
        "Usage: mired [options]\n"
        "\n"
        "Options:\n"
        "  -t, --temperature <kelvin>       Start at this temperature\n"
        "  -v, --verbose                    Log more\n"
        "  -q, --quiet                      Log less\n"
        "  -n, --count <count>              How many\n"
        "      --output-name <output-name>  Only this output\n"
        "  -h, --help                       Print this help\n"
        "  -V, --version                    Print the version\n"
    );
}

struct WithoutAbout {
    [[=cli::help("Log more")]]
    bool verbose = false;
};

TEST(Help, StartsWithTheUsageWithoutAnAbout) {
    EXPECT_EQ(
        cli::help_text<WithoutAbout>("mired"),
        "Usage: mired [options]\n"
        "\n"
        "Options:\n"
        "      --verbose  Log more\n"
        "  -h, --help     Print this help\n"
        "  -V, --version  Print the version\n"
    );
}

struct NoHelp {
    bool verbose = false;
};
struct TwoHelps {
    [[=cli::help("a"), =cli::help("b")]]
    bool verbose = false;
};
struct BuiltIn {
    [[=cli::help("a")]]
    bool version = false;
};
struct WrongType {
    [[=cli::help("a")]]
    int count = 0;
};
struct NeedsParseWith {
    [[=cli::help("a")]]
    std::optional<Kelvin> temperature;
};
auto to_int(std::uint32_t value) -> err::Result<int> {
    return static_cast<int>(value);
}
struct ParseWithWrongResult {
    [[=cli::help("a"), =cli::parse_with(&to_int)]]
    std::optional<Kelvin> temperature;
};
auto from_kelvin(Kelvin kelvin) -> err::Result<Kelvin> {
    return kelvin;
}
struct ParseWithWrongArgument {
    [[=cli::help("a"), =cli::parse_with(&from_kelvin)]]
    std::optional<Kelvin> temperature;
};
struct SwitchWithValueName {
    [[=cli::help("a"), =cli::value_name("x")]]
    bool verbose = false;
};
struct ReservedShortName {
    [[=cli::help("a"), =cli::short_name('h')]]
    bool hush = false;
};
struct SameShortName {
    [[=cli::help("a"), =cli::short_name('v')]]
    bool verbose = false;
    [[=cli::help("b"), =cli::short_name('v')]]
    bool vivid = false;
};
struct PunctuationShortName {
    [[=cli::help("a"), =cli::short_name('-')]]
    bool dash = false;
};

static_assert(cli::check_options<Options>().empty());
static_assert(cli::check_options<NoHelp>() == "verbose needs exactly one cli::help");
static_assert(cli::check_options<TwoHelps>() == "verbose needs exactly one cli::help");
static_assert(cli::check_options<BuiltIn>() == "version is a built-in flag");
static_assert(cli::check_options<WrongType>() == "count must be a bool or a std::optional");
static_assert(
    cli::check_options<NeedsParseWith>()
    == "temperature needs cli::parse_with: its value isn't an integer, a string or a duration"
);
static_assert(
    cli::check_options<ParseWithWrongResult>()
    == "temperature: cli::parse_with's function must return err::Result of the value"
);
static_assert(
    cli::check_options<ParseWithWrongArgument>()
    == "temperature: cli::parse_with's function must take an integer, a string or a duration"
);
static_assert(
    cli::check_options<SwitchWithValueName>() == "verbose is a switch, so it takes no value"
);
static_assert(cli::check_options<ReservedShortName>() == "hush: -h is a built-in flag");
static_assert(cli::check_options<SameShortName>() == "vivid: -v is taken");
static_assert(
    cli::check_options<PunctuationShortName>() == "dash: a short name must be a letter or a digit"
);

} // namespace
