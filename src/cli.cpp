module mired.cli;

import std;
import mired.err;

namespace mired::cli {

namespace {

auto find_long(std::span<const Spec> specs, std::string_view name) -> const Spec* {
    const auto found = std::ranges::find(specs, name, &Spec::long_name);
    return found == specs.end() ? nullptr : &*found;
}

auto find_short(std::span<const Spec> specs, char name) -> const Spec* {
    const auto found = std::ranges::find(specs, name, &Spec::short_name);
    return found == specs.end() ? nullptr : &*found;
}

auto index_of(std::span<const Spec> specs, const Spec* spec) -> std::size_t {
    return static_cast<std::size_t>(spec - specs.data());
}

auto is_digit(char c) -> bool {
    return '0' <= c && c <= '9';
}

// Reads the flag `args[i]` for `level`, and its value, moving `i` past what
// it took. Completes with help or version if the flag asks for them.
auto read_flag(
    std::span<const std::string_view> args,
    std::size_t& i,
    const Level& level
) -> err::Result<std::optional<Action>> {
    const auto arg = args[i];
    if (arg.starts_with("--")) {
        const auto body = arg.substr(2);
        const auto equals = body.find('=');
        const auto name = body.substr(0, equals);
        const auto flag = std::string(arg.substr(0, 2 + name.size()));
        const auto attached = equals == std::string_view::npos
                                  ? std::nullopt
                                  : std::optional(body.substr(equals + 1));
        if (name == "help" || name == "version") {
            if (attached) {
                return err::fail(UnexpectedValue{.flag = flag});
            }
            return name == "help" ? Action::help : Action::version;
        }
        const auto* spec = find_long(level.specs, name);
        if (spec == nullptr) {
            return err::fail(UnknownFlag{.flag = flag});
        }
        std::string_view value;
        if (!spec->takes_value) {
            if (attached) {
                return err::fail(UnexpectedValue{.flag = flag});
            }
        } else if (attached) {
            value = *attached;
        } else if (i + 1 < args.size()) {
            value = args[++i];
        } else {
            return err::fail(MissingValue{.flag = flag});
        }
        if (auto assigned = level.assign(level.options, index_of(level.specs, spec), flag, value);
            !assigned)
        {
            return std::unexpected(std::move(assigned).error());
        }
        return std::nullopt;
    }

    // Switches, possibly bundled; a flag that takes a value takes the rest
    // of the argument, or else the next one.
    for (std::size_t j = 1; j < arg.size(); ++j) {
        const char name = arg[j];
        if (name == 'h') {
            return Action::help;
        }
        if (name == 'V') {
            return Action::version;
        }
        const auto flag = std::string{'-', name};
        const auto* spec = find_short(level.specs, name);
        if (spec == nullptr) {
            return err::fail(UnknownFlag{.flag = flag});
        }
        std::string_view value;
        const bool rest = spec->takes_value && j + 1 < arg.size();
        if (rest) {
            value = arg.substr(j + 1);
        } else if (spec->takes_value) {
            if (i + 1 == args.size()) {
                return err::fail(MissingValue{.flag = flag});
            }
            value = args[++i];
        }
        if (auto assigned = level.assign(level.options, index_of(level.specs, spec), flag, value);
            !assigned)
        {
            return std::unexpected(std::move(assigned).error());
        }
        if (spec->takes_value) {
            break;
        }
    }
    return std::nullopt;
}

} // namespace

auto scan(
    std::span<const std::string_view> args,
    const Level& level,
    Report& report
) -> err::Result<Action> {
    const auto misuse = [&](err::Error error) -> err::Result<Action> {
        const auto wrap =
            err::context(Misuse{.command = report.command, .usage = level.usage(report.command)});
        return std::unexpected(wrap(std::move(error)));
    };
    std::size_t positional = 0;
    // The first of this level's flags, as typed: `--name` or `-n`.
    std::string first_flag;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto arg = args[i];
        if (!report.flags_ended && arg == "--") {
            report.flags_ended = true;
            continue;
        }
        // `-500` is a value: no short name is a digit.
        if (!report.flags_ended && arg.size() > 1 && arg.starts_with('-') && !is_digit(arg[1])) {
            if (first_flag.empty()) {
                first_flag =
                    arg.starts_with("--") ? arg.substr(0, arg.find('=')) : arg.substr(0, 2);
            }
            auto action = read_flag(args, i, level);
            if (!action) {
                return misuse(std::move(action).error());
            }
            if (*action == Action::help) {
                report.help = level.help(report.command);
            }
            if (*action) {
                return **action;
            }
            continue;
        }

        if (positional < level.positionals) {
            if (auto assigned = level.assign_positional(level.options, positional, arg); !assigned)
            {
                return misuse(std::move(assigned).error());
            }
            ++positional;
            continue;
        }
        if (!level.commands.empty()) {
            const auto found = std::ranges::find(level.commands, arg);
            if (found == level.commands.end()) {
                return misuse(
                    err::Error(
                        UnknownCommand{
                            .command = std::string(arg),
                            .commands = list_choices(level.commands),
                        }
                    )
                );
            }
            if (level.exclusive && !first_flag.empty()) {
                return misuse(err::Error(FlagWithCommand{.flag = first_flag}));
            }
            report.command = std::format("{} {}", report.command, arg);
            const auto index = static_cast<std::size_t>(found - level.commands.begin());
            return level.enter(level.options, index, args.subspan(i + 1), report);
        }
        return misuse(err::Error(UnexpectedArgument{.argument = std::string(arg)}));
    }
    if (level.command_required) {
        return misuse(err::Error(MissingCommand{.commands = list_choices(level.commands)}));
    }
    return Action::run;
}

auto render_help(
    std::string_view about,
    std::string_view usage,
    std::span<const Row> arguments,
    std::span<const Row> commands,
    std::span<const Row> options
) -> std::string {
    std::vector<Row> all_options(options.begin(), options.end());
    all_options.push_back({.flags = "-h, --help", .help = "Print this help"});
    all_options.push_back({.flags = "-V, --version", .help = "Print the version"});
    std::size_t width = 0;
    for (const auto rows : {arguments, commands, std::span<const Row>(all_options)}) {
        for (const auto& row : rows) {
            width = std::max(width, row.flags.size());
        }
    }

    std::string out;
    if (!about.empty()) {
        std::format_to(std::back_inserter(out), "{}\n\n", about);
    }
    std::format_to(std::back_inserter(out), "{}\n", usage);
    const auto section = [&](std::string_view title, std::span<const Row> rows) {
        if (rows.empty()) {
            return;
        }
        std::format_to(std::back_inserter(out), "\n{}:\n", title);
        for (const auto& row : rows) {
            std::format_to(std::back_inserter(out), "  {:<{}}  {}\n", row.flags, width, row.help);
        }
    };
    section("Arguments", arguments);
    section("Commands", commands);
    section("Options", all_options);
    return out;
}

auto list_choices(std::span<const std::string_view> names) -> std::string {
    std::string out;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i != 0) {
            out += i + 1 == names.size() ? " or " : ", ";
        }
        out += names[i];
    }
    return out;
}

auto parse_duration(std::string_view text) -> err::Result<std::chrono::milliseconds> {
    constexpr std::int64_t longest = std::numeric_limits<std::int32_t>::max();
    const auto invalid = [] {
        return err::fail(ExpectedDuration{.max_ms = std::numeric_limits<std::int32_t>::max()});
    };
    const auto digits = [&](std::size_t from) {
        auto to = from;
        while (to < text.size() && '0' <= text[to] && text[to] <= '9') {
            ++to;
        }
        return text.substr(from, to - from);
    };

    const auto whole = digits(0);
    if (whole.empty()) {
        return invalid();
    }
    auto rest = text.substr(whole.size());
    std::string_view fraction;
    if (rest.starts_with('.')) {
        fraction = digits(whole.size() + 1);
        if (fraction.empty()) {
            return invalid();
        }
        rest = rest.substr(1 + fraction.size());
    }
    const auto zero = [](std::string_view part) {
        return std::ranges::all_of(part, [](char c) { return c == '0'; });
    };

    // How many milliseconds the unit is, and how many decimal places that
    // leaves room for.
    std::int64_t scale = 0;
    std::size_t places = 0;
    if (rest == "ms") {
        scale = 1;
    } else if (rest == "s") {
        scale = 1000;
        places = 3;
    } else if (rest.empty() && zero(whole) && zero(fraction)) {
        return std::chrono::milliseconds(0);
    } else {
        return invalid();
    }

    while (fraction.ends_with('0')) {
        fraction.remove_suffix(1);
    }
    if (fraction.size() > places) {
        return invalid();
    }
    std::int64_t units = 0;
    if (const auto [end, error] = std::from_chars(whole.data(), whole.data() + whole.size(), units);
        error != std::errc{} || units > longest / scale)
    {
        return invalid();
    }
    std::int64_t thousandths = 0;
    for (std::size_t i = 0; i < places; ++i) {
        thousandths = thousandths * 10 + (i < fraction.size() ? fraction[i] - '0' : 0);
    }
    const auto total = units * scale + thousandths;
    if (total > longest) {
        return invalid();
    }
    return std::chrono::milliseconds(total);
}

auto parse_number(std::string_view text) -> err::Result<double> {
    const auto is_digits = [](std::string_view part) {
        return !part.empty()
               && std::ranges::all_of(part, [](char c) { return '0' <= c && c <= '9'; });
    };
    // from_chars would also take `.5`, `1.`, `inf` and `nan`.
    const auto magnitude = text.starts_with('-') ? text.substr(1) : text;
    const auto point = magnitude.find('.');
    const bool well_formed =
        point == std::string_view::npos
            ? is_digits(magnitude)
            : is_digits(magnitude.substr(0, point)) && is_digits(magnitude.substr(point + 1));
    if (!well_formed) {
        return err::fail(ExpectedNumber{});
    }
    double value = 0;
    const auto end = text.data() + text.size();
    if (std::from_chars(text.data(), end, value, std::chars_format::fixed).ec != std::errc{}) {
        return err::fail(ExpectedNumber{});
    }
    return value;
}

} // namespace mired::cli
