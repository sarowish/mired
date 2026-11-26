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

} // namespace

auto usage(std::string_view program) -> std::string {
    return std::format("Usage: {} [options]", program);
}

auto scan(
    std::span<const std::string_view> args,
    std::span<const Spec> specs,
    Assign assign
) -> err::Result<Action> {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto arg = args[i];

        if (arg == "--") {
            if (i + 1 < args.size()) {
                return err::fail(UnexpectedArgument{.argument = std::string(args[i + 1])});
            }
            break;
        }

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
            const auto* spec = find_long(specs, name);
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
            if (auto assigned = assign.call(assign.options, index_of(specs, spec), flag, value);
                !assigned)
            {
                return std::unexpected(std::move(assigned).error());
            }
            continue;
        }

        if (arg.size() > 1 && arg.starts_with('-')) {
            // Switches, possibly bundled; a flag that takes a value takes
            // the rest of the argument, or else the next one.
            for (std::size_t j = 1; j < arg.size(); ++j) {
                const char name = arg[j];
                if (name == 'h') {
                    return Action::help;
                }
                if (name == 'V') {
                    return Action::version;
                }
                const auto flag = std::string{'-', name};
                const auto* spec = find_short(specs, name);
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
                if (auto assigned = assign.call(assign.options, index_of(specs, spec), flag, value);
                    !assigned)
                {
                    return std::unexpected(std::move(assigned).error());
                }
                if (spec->takes_value) {
                    break;
                }
            }
            continue;
        }

        return err::fail(UnexpectedArgument{.argument = std::string(arg)});
    }
    return Action::run;
}

auto render_help(
    std::string_view about,
    std::string_view program,
    std::span<const Row> rows
) -> std::string {
    std::vector<Row> all(rows.begin(), rows.end());
    all.push_back({.flags = "-h, --help", .help = "Print this help"});
    all.push_back({.flags = "-V, --version", .help = "Print the version"});
    const auto width = std::ranges::max(all | std::views::transform([](const Row& row) {
        return row.flags.size();
    }));

    std::string out;
    if (!about.empty()) {
        std::format_to(std::back_inserter(out), "{}\n\n", about);
    }
    std::format_to(std::back_inserter(out), "{}\n\nOptions:\n", usage(program));
    for (const auto& row : all) {
        std::format_to(std::back_inserter(out), "  {:<{}}  {}\n", row.flags, width, row.help);
    }
    return out;
}

} // namespace mired::cli
