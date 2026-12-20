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
    return cli::parse<Options>("mired", std::span(args.begin(), args.size()));
}

// What a Misuse says went wrong; any other error as it is.
auto cause(err::Error error) -> err::Error {
    if (const auto* misuse = error.as<cli::Misuse>(); misuse != nullptr && misuse->source) {
        return *misuse->source;
    }
    return error;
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
    return cause(std::move(parsed).error());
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
    auto parsed = cli::parse<Timing>("mired", args);
    if (!parsed) {
        return std::unexpected(cause(std::move(parsed).error()));
    }
    return parsed->options.wait;
}

struct Scaling {
    [[=cli::help("Scale by this")]]
    std::optional<double> ratio;
};

auto ratio_of(std::string_view value) -> err::Result<std::optional<double>> {
    const std::array<std::string_view, 2> args{"--ratio", value};
    auto parsed = cli::parse<Scaling>("mired", args);
    if (!parsed) {
        return std::unexpected(cause(std::move(parsed).error()));
    }
    return parsed->options.ratio;
}

TEST(Parse, NumbersAreDigitsWithAnOptionalPoint) {
    const std::array<std::pair<std::string_view, double>, 4> cases{{
        {"1.5", 1.5},
        {"2", 2},
        {"-0.25", -0.25},
        {"007.10", 7.1},
    }};
    for (const auto& [text, expected] : cases) {
        const auto parsed = ratio_of(text);
        ASSERT_TRUE(parsed.has_value()) << text << ": " << std::format("{}", parsed.error());
        EXPECT_EQ(*parsed, std::optional(expected)) << text;
    }
    // Only plain decimals: no exponents, names, or digits missing on either
    // side of a point; a sign only as an integer takes it; and nothing past
    // what a double holds.
    const auto too_large = std::string(400, '9');
    for (const std::string_view text : std::initializer_list<std::string_view>{".5",
             "1.",
             "1e1",
             "+1",
             "nan",
             "inf",
             "1.2.3",
             "",
             "-",
             "1,5",
             "0x1p3",
             "--1",
             std::string_view(too_large)})
    {
        const auto parsed = ratio_of(text);
        ASSERT_FALSE(parsed.has_value()) << text;
        const auto* invalid = parsed.error().as<cli::InvalidValue>();
        ASSERT_NE(invalid, nullptr) << text << ": " << std::format("{}", parsed.error());
        ASSERT_TRUE(invalid->source.has_value()) << text;
        EXPECT_TRUE(invalid->source->is<cli::ExpectedNumber>()) << text;
    }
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
    == "temperature needs cli::parse_with: its value isn't an integer, a double, a string, a "
       "duration or an enum"
);
static_assert(
    cli::check_options<ParseWithWrongResult>()
    == "temperature: cli::parse_with's function must return err::Result of the value"
);
static_assert(
    cli::check_options<ParseWithWrongArgument>()
    == "temperature: cli::parse_with's function must take an integer, a double, a string, a "
       "duration or an enum"
);
static_assert(
    cli::check_options<SwitchWithValueName>() == "verbose is a switch, so it takes no value"
);
static_assert(cli::check_options<ReservedShortName>() == "hush: -h is a built-in flag");
static_assert(cli::check_options<SameShortName>() == "vivid: -v is taken");
static_assert(cli::check_options<PunctuationShortName>() == "dash: a short name must be a letter");

// A digit can't name a flag: `-5` is a value.
struct DigitShortName {
    [[=cli::help("a"), =cli::short_name('5')]]
    bool fifth = false;
};

static_assert(cli::check_options<DigitShortName>() == "fifth: a short name must be a letter");

// Commands and positional fields.

enum class Mode {
    on,
    off,
    toggle,
};

struct [[=cli::about("Shows the level.")]]
Show {
    [[=cli::short_name('a'), =cli::help("Show everything")]]
    bool all = false;
};

struct [[=cli::about("Sets the level.")]]
SetLevel {
    [[=cli::positional, =cli::help("The level")]]
    std::optional<std::int32_t> level;

    [[=cli::positional, =cli::help("The mode")]]
    std::optional<Mode> mode;

    [[=cli::help("Take this long")]]
    std::optional<std::chrono::milliseconds> wait;
};

struct [[=cli::about("Runs tools.")]]
Tool {
    [[=cli::short_name('v'), =cli::help("Log more")]]
    bool verbose = false;

    [[=cli::commands]]
    std::optional<std::variant<Show, SetLevel>> command;
};

// Its command can't be left out.
struct Control {
    [[=cli::commands]]
    std::variant<Show, SetLevel> command;
};

// Its flags are for running without a command.
struct Server {
    [[=cli::short_name('v'), =cli::help("Log more")]]
    bool verbose = false;

    [[=cli::help("Listen here"), =cli::value_name("address")]]
    std::optional<std::string> listen;

    [[=cli::commands, =cli::exclusive]]
    std::optional<std::variant<Show, SetLevel>> command;
};

template <typename T>
auto parse_as(
    std::string_view program,
    std::initializer_list<std::string_view> args
) -> err::Result<cli::Parsed<T>> {
    return cli::parse<T>(program, std::span(args.begin(), args.size()));
}

auto tool(std::initializer_list<std::string_view> args) -> Tool {
    const auto parsed = parse_as<Tool>("tool", args);
    if (!parsed) {
        ADD_FAILURE() << std::format("{}", parsed.error());
        return {};
    }
    EXPECT_EQ(parsed->action, cli::Action::run);
    return parsed->options;
}

TEST(Commands, ACommandTakesTheArgumentsAfterItsName) {
    EXPECT_EQ(tool({}).command, std::nullopt);

    const auto shown = tool({"-v", "show", "--all"});
    EXPECT_TRUE(shown.verbose);
    ASSERT_TRUE(shown.command.has_value());
    ASSERT_TRUE(std::holds_alternative<Show>(*shown.command));
    EXPECT_TRUE(std::get<Show>(*shown.command).all);

    // Named in kebab-case; a value starting with `-` and a digit is a value.
    const auto set = tool({"set-level", "-500", "--wait", "1s", "toggle"});
    ASSERT_TRUE(set.command.has_value());
    ASSERT_TRUE(std::holds_alternative<SetLevel>(*set.command));
    const auto& level = std::get<SetLevel>(*set.command);
    EXPECT_EQ(level.level, std::optional(-500));
    EXPECT_EQ(level.mode, std::optional(Mode::toggle));
    EXPECT_EQ(level.wait, std::optional(std::chrono::milliseconds(1000)));

    // After `--`, what looks like a flag is a value too.
    const auto dashed = tool({"set-level", "--", "-1"});
    EXPECT_EQ(std::get<SetLevel>(*dashed.command).level, std::optional(-1));
}

// The error from `args` for T, which must fail to parse with a Misuse.
template <typename T>
auto misuse(
    std::string_view program,
    std::initializer_list<std::string_view> args
) -> std::optional<cli::Misuse> {
    auto parsed = parse_as<T>(program, args);
    if (parsed) {
        ADD_FAILURE() << "parsed without an error";
        return std::nullopt;
    }
    const auto* found = parsed.error().template as<cli::Misuse>();
    if (found == nullptr) {
        ADD_FAILURE() << std::format("not a Misuse: {}", parsed.error());
        return std::nullopt;
    }
    return *found;
}

TEST(Commands, ErrorsNameTheCommandTheyHappenedIn) {
    struct Case {
        std::initializer_list<std::string_view> args;
        std::string command;
        std::string usage;
        std::string message;
    };
    const std::array<Case, 7> cases{{
        {{"bogus"},
            "tool",
            "Usage: tool [options] [<command>]",
            "unknown command \"bogus\"; expected show or set-level"},
        // Flags go with the command they follow.
        {{"show", "-v"}, "tool show", "Usage: tool show [options]", "unknown flag -v"},
        {{"set-level", "1", "on", "2"},
            "tool set-level",
            "Usage: tool set-level [options] [<level>] [<on|off|toggle>]",
            "unexpected argument \"2\""},
        {{"set-level", "high"},
            "tool set-level",
            "Usage: tool set-level [options] [<level>] [<on|off|toggle>]",
            "invalid value \"high\" for <level>: expected an integer from -2147483648 to "
            "2147483647"},
        {{"set-level", "1", "maybe"},
            "tool set-level",
            "Usage: tool set-level [options] [<level>] [<on|off|toggle>]",
            "invalid value \"maybe\" for <on|off|toggle>: expected on, off or toggle"},
        {{"show", "--all=yes"},
            "tool show",
            "Usage: tool show [options]",
            "--all doesn't take a value"},
        // `--` ends the flags in the commands after it too.
        {{"--", "show", "--all"},
            "tool show",
            "Usage: tool show [options]",
            "unexpected argument \"--all\""},
    }};
    for (const auto& [args, command, usage, message] : cases) {
        const auto found = misuse<Tool>("tool", args);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(found->command, command);
        EXPECT_EQ(found->usage, usage);
        ASSERT_TRUE(found->source.has_value());
        EXPECT_EQ(std::format("{}", *found->source), message);
    }
}

TEST(Commands, ARequiredCommandCantBeLeftOut) {
    const auto found = misuse<Control>("control", {});
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->usage, "Usage: control [options] <command>");
    ASSERT_TRUE(found->source.has_value());
    EXPECT_EQ(std::format("{}", *found->source), "expected a command: show or set-level");
}

TEST(Commands, AnExclusiveCommandCantBeGivenWithItsParentsFlags) {
    // The first flag given, as typed.
    for (const auto& [args, flag] :
        std::initializer_list<std::pair<std::initializer_list<std::string_view>, std::string>>{
            {{"-v", "show"}, "-v"},
            {{"--listen=here", "-v", "show"}, "--listen"},
        })
    {
        const auto found = misuse<Server>("server", args);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(found->command, "server");
        ASSERT_TRUE(found->source.has_value());
        EXPECT_EQ(std::format("{}", *found->source), flag + " doesn't go with a command");
    }
    for (const auto& args :
        std::initializer_list<std::initializer_list<std::string_view>>{
            {"-v", "--listen", "here"},
            {"show", "--all"},
        })
    {
        const auto parsed = parse_as<Server>("server", args);
        EXPECT_TRUE(parsed.has_value()) << std::format("{}", parsed.error());
    }
}

TEST(Commands, HelpIsTheHelpOfTheCommandItFollows) {
    const auto help = [](std::initializer_list<std::string_view> args) {
        const auto parsed = parse_as<Tool>("tool", args);
        EXPECT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed ? parsed->action : cli::Action::run, cli::Action::help);
        return parsed ? parsed->help : std::string();
    };
    EXPECT_EQ(
        help({"--help"}),
        "Runs tools.\n"
        "\n"
        "Usage: tool [options] [<command>]\n"
        "\n"
        "Commands:\n"
        "  show           Shows the level\n"
        "  set-level      Sets the level\n"
        "\n"
        "Options:\n"
        "  -v, --verbose  Log more\n"
        "  -h, --help     Print this help\n"
        "  -V, --version  Print the version\n"
    );
    EXPECT_EQ(
        help({"set-level", "5", "-h"}),
        "Sets the level.\n"
        "\n"
        "Usage: tool set-level [options] [<level>] [<on|off|toggle>]\n"
        "\n"
        "Arguments:\n"
        "  <level>            The level\n"
        "  <on|off|toggle>    The mode\n"
        "\n"
        "Options:\n"
        "      --wait <wait>  Take this long\n"
        "  -h, --help         Print this help\n"
        "  -V, --version      Print the version\n"
    );
}

struct CommandsAndPositionals {
    [[=cli::positional, =cli::help("a")]]
    std::optional<std::int32_t> level;
    [[=cli::commands]]
    std::variant<Show> command;
};
struct HelpOnCommands {
    [[=cli::commands, =cli::help("a")]]
    std::variant<Show> command;
};
struct ExclusiveFlag {
    [[=cli::help("a"), =cli::exclusive]]
    bool verbose = false;
};
struct CommandsOfNothing {
    [[=cli::commands]]
    std::optional<Show> command;
};
struct TwoCommands {
    [[=cli::commands]]
    std::variant<Show> first;
    [[=cli::commands]]
    std::variant<SetLevel> second;
};
struct RequiredPositional {
    [[=cli::positional, =cli::help("a")]]
    std::int32_t level = 0;
};
struct NamedPositional {
    [[=cli::positional, =cli::help("a"), =cli::short_name('l')]]
    std::optional<std::int32_t> level;
};

static_assert(cli::check_options<Tool>().empty());
static_assert(cli::check_options<SetLevel>().empty());
static_assert(
    cli::check_options<CommandsAndPositionals>()
    == "CommandsAndPositionals has both commands and positional fields"
);
static_assert(
    cli::check_options<HelpOnCommands>() == "command: cli::commands takes no other annotation"
);
static_assert(
    cli::check_options<ExclusiveFlag>() == "verbose: cli::exclusive goes only with cli::commands"
);
static_assert(
    cli::check_options<CommandsOfNothing>()
    == "command: cli::commands goes on a std::variant of command structs, or a std::optional of "
       "one"
);
static_assert(cli::check_options<TwoCommands>() == "TwoCommands has more than one cli::commands");
static_assert(
    cli::check_options<RequiredPositional>() == "level: a positional field must be a std::optional"
);
static_assert(
    cli::check_options<NamedPositional>() == "level is positional, so it takes no short name"
);

} // namespace
