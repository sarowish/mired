set_project("mired")
-- Between releases, the next release with `-dev`; in a release commit, the
-- release's own number.
set_version("0.1.0-dev")
set_xmakever("3.1.0")

add_rules("mode.debug", "mode.release")
set_defaultmode("debug")

option("werror", function()
    set_default(false)
    set_showmenu(true)
    set_description("Treat compiler warnings as errors (used by `xmake verify`)")
end)

option("tests", function()
    set_default(true)
    set_showmenu(true)
    set_description("Build the tests (`xmake test`), which need GoogleTest and wayland-server")
end)

-- mired needs GCC 16.2 or later: it is the only compiler with C++26
-- reflection and contracts.
rule("mired.toolchain", function()
    on_config(function(target)
        import("core.base.semver")

        if not target:has_tool("cxx", "gcc", "gxx") then
            raise(
                "mired needs GCC 16.2 or later as the C++ compiler; "
                    .. "point xmake at one with `xmake f --cxx=<path to g++> --cc=<path to gcc>`"
            )
        end
        local version = os.iorunv(target:tool("cxx"), { "-dumpfullversion" }):trim()
        if semver.compare(version, "16.2.0") < 0 then
            raise("mired needs GCC 16.2 or later, found GCC %s", version)
        end
    end)
end)
add_rules("mired.toolchain")

set_languages("c++26")
set_policy("build.c++.modules", true)
set_exceptions("no-cxx")
add_cxxflags(
    "-freflection",
    "-fcontracts",
    "-fcontract-evaluation-semantic=enforce",
    { force = true }
)
-- GCC links its contract violation handler only when it sees -fcontracts.
add_ldflags("-fcontracts", { force = true })

set_warnings("allextra", "pedantic")
add_cxxflags(
    "-Wconversion",
    "-Wsign-conversion",
    "-Wdouble-promotion",
    "-Wold-style-cast",
    "-Wuseless-cast",
    "-Wcast-qual",
    "-Wnon-virtual-dtor",
    "-Woverloaded-virtual",
    "-Wshadow",
    "-Wnull-dereference",
    "-Wduplicated-cond",
    "-Wduplicated-branches",
    "-Wlogical-op",
    "-Wimplicit-fallthrough",
    "-Wformat=2"
)
if has_config("werror") then
    add_cxflags("-Werror")
end

if is_mode("debug") then
    set_policy("build.sanitizer.address", true)
    set_policy("build.sanitizer.undefined", true)
    add_cxflags("-fno-omit-frame-pointer", "-fno-sanitize-recover=all")
    add_defines("_GLIBCXX_ASSERTIONS")
elseif is_mode("release") then
    set_optimize("faster")
    add_cxflags("-fhardened")
    add_ldflags("-fhardened")
end

-- Dependencies come from the system (the Nix dev shell or the distribution)
-- through pkg-config, except beman.execution: no distribution packages it,
-- so xmake fetches it at a pinned commit. Its modules are compiled as part
-- of our targets, with our flags. xmake-requires.lock records what was
-- resolved.
add_requires("pkgconfig::wayland-client", { system = true })
-- Only the tests use these: wayland-server for their fake compositor.
-- Without the tests they're optional rather than left out, so the lockfile
-- stays the same whichever way the project is configured.
add_requires("pkgconfig::gtest_main", { system = true, optional = not has_config("tests") })
add_requires("pkgconfig::wayland-server", { system = true, optional = not has_config("tests") })

-- sd-bus, for D-Bus, comes with libsystemd, with elogind (for systems
-- without systemd) or as basu (on its own); as with sway, the builder picks.
-- The default isn't called `auto`: xmake reads that value as unset.
option("sd-bus-provider", function()
    set_default("detect")
    set_showmenu(true)
    set_values("detect", "libsystemd", "libelogind", "basu")
    set_description(
        "Where sd-bus comes from; detect takes the first found of libsystemd, libelogind, basu"
    )
end)
local sd_bus_providers = { "libsystemd", "libelogind", "basu" }
for _, provider in ipairs(sd_bus_providers) do
    add_requires("pkgconfig::" .. provider, { system = true, optional = true })
end

set_policy("package.requires_lock", true)

-- C++26 std::execution (P2300) and its task (P3552), until libstdc++ has
-- them.
--
-- xmake clones it at the commit below. A build without network access,
-- such as Nix's, can hand it a copy of that commit's source instead:
-- $MIRED_BEMAN_EXECUTION_SOURCE names the directory, and
-- $MIRED_BEMAN_EXECUTION_REVISION the commit it holds, which must be the
-- one below. They're read only when xmake installs the package, not when
-- it's already installed.
package("beman-execution", function()
    set_kind("library", { moduleonly = true })
    set_homepage("https://github.com/bemanproject/execution")
    set_license("Apache-2.0 WITH LLVM-exception")
    add_urls("https://github.com/bemanproject/execution.git")
    add_versions("2026.11.23", "29d5e13492ac3d7a3a8e39976e227cc264da4bdd")
    local source = os.getenv("MIRED_BEMAN_EXECUTION_SOURCE")
    if source and source ~= "" then
        on_download(function(package, opt)
            local directory = os.getenv("MIRED_BEMAN_EXECUTION_SOURCE")
            local revision = os.getenv("MIRED_BEMAN_EXECUTION_REVISION")
            local pinned = package:revision(opt.url_alias)
            if not revision or revision == "" then
                raise(
                    "MIRED_BEMAN_EXECUTION_SOURCE needs MIRED_BEMAN_EXECUTION_REVISION, "
                        .. "the commit of that source"
                )
            end
            if revision ~= pinned then
                raise(
                    "MIRED_BEMAN_EXECUTION_SOURCE holds beman.execution %s, but xmake.lua pins %s",
                    revision,
                    pinned
                )
            end
            if not os.isdir(directory) then
                raise("MIRED_BEMAN_EXECUTION_SOURCE isn't a directory: %s", directory)
            end
            -- A source directory left by an earlier attempt would get the
            -- copy as a subdirectory.
            os.tryrm(opt.sourcedir)
            os.cp(directory, opt.sourcedir)
        end)
    end
    on_install(function(package)
        io.writefile(
            "xmake.lua",
            [[
                target("beman.execution")
                    set_kind("moduleonly")
                    set_languages("c++26")
                    add_headerfiles("include/(beman/**.hpp)")
                    add_includedirs("include")
                    add_defines("BEMAN_HAS_MODULES", "BEMAN_HAS_IMPORT_STD", {public = true})
                    add_files("src/beman/execution/*.cppm|split.cppm", {public = true})
            ]]
        )
        import("package.tools.xmake").install(package)
        package:add("defines", "BEMAN_HAS_MODULES", "BEMAN_HAS_IMPORT_STD")
    end)
end)
add_requires("beman-execution 2026.11.23")

-- Code for Wayland protocols, from their XML with wayland-scanner: client
-- and server headers (`<name>-client-protocol.h`, `<name>-server-protocol.h`)
-- and C code compiled into the target.
-- xmake 3.1 has no rule for this. It runs while the target is configured,
-- because module dependency scanning, which comes before any build step,
-- already needs the header.
rule("wayland-protocol", function()
    set_extensions(".xml")
    on_config(function(target)
        local dir = path.join(target:autogendir(), "wayland")
        -- The generated code uses C casts; as system headers, our warnings
        -- skip it.
        target:add("sysincludedirs", dir, { public = true })
        local batch = target:sourcebatches()["wayland-protocol"]
        for _, xml in ipairs(batch and batch.sourcefiles or {}) do
            local name = path.basename(xml)
            local code = path.join(dir, name .. "-protocol.c")
            local outputs = {
                { "client-header", path.join(dir, name .. "-client-protocol.h") },
                -- For the tests' fake compositor.
                { "server-header", path.join(dir, name .. "-server-protocol.h") },
                { "private-code", code },
            }
            for _, output in ipairs(outputs) do
                if not os.isfile(output[2]) or os.mtime(output[2]) < os.mtime(xml) then
                    os.mkdir(dir)
                    os.vrunv("wayland-scanner", { output[1], xml, output[2] })
                end
            end
            target:add("files", code)
        end
    end)
end)

-- Installing: `xmake install -o <dir>` puts mired in <dir>/bin, its
-- systemd user unit in <dir>/lib/systemd/user and its D-Bus activation file
-- in <dir>/share/dbus-1/services. Both files name the binary by its path.
option("prefix", function()
    set_showmenu(true)
    set_description(
        "Final install prefix, if `xmake install` puts mired in a staging directory first",
        "Its service files name mired under it: `--prefix=/usr` with `xmake install -o $pkgdir/usr`"
    )
end)

option("systemd-unit", function()
    set_default(true)
    set_showmenu(true)
    set_description("Install the systemd user unit")
end)

option("systemd-user-unit-dir", function()
    set_default("lib/systemd/user")
    set_showmenu(true)
    set_description(
        "Where to install the systemd user unit: relative to the install directory, or absolute",
        "systemd doesn't look in ~/.local/lib; for `-o ~/.local`, use share/systemd/user"
    )
end)

-- The service files `xmake install` fills in from dist/: each template
-- and where it goes.
local function service_files(target)
    local files = {
        {
            template = "dist/io.github.sarowish.Mired1.service.in",
            installed = target:installdir(
                "share",
                "dbus-1",
                "services",
                "io.github.sarowish.Mired1.service"
            ),
        },
    }
    if get_config("systemd-unit") then
        local dir = get_config("systemd-user-unit-dir")
        table.insert(files, {
            template = "dist/mired.service.in",
            installed = path.join(
                path.is_absolute(dir) and dir or target:installdir(dir),
                "mired.service"
            ),
        })
    end
    return files
end

-- Every module of mired; the executable and the tests link against it.
-- Only the executable is installed.
target("mired-lib", function()
    set_kind("static")
    set_default(false)
    set_basename("mired")
    add_rules("wayland-protocol")
    add_files("src/*.cppm", { public = true })
    add_files("src/**.cpp|**.test.cpp|main.cpp")
    add_files("third_party/wlr-protocols/*.xml")
    -- Lets `#embed` find third-party data: `#embed "cie/…"`.
    add_cxxflags("--embed-dir=$(projectdir)/third_party", { force = true })
    add_packages("beman-execution", "pkgconfig::wayland-client", { public = true })
    -- The sd-bus provider: the one asked for, or the first found. A define
    -- names it for the code, which includes its header (src/dbus.cppm).
    on_config(function(target)
        import("core.project.project")
        local wanted = get_config("sd-bus-provider")
        for _, provider in ipairs(sd_bus_providers) do
            local package = project.required_package("pkgconfig::" .. provider)
            -- An optional package that wasn't found isn't enabled.
            if (wanted == "detect" or wanted == provider) and package and package:enabled() then
                target:add("packages", "pkgconfig::" .. provider, { public = true })
                target:add("defines", "MIRED_SD_BUS_" .. provider:upper(), { public = true })
                return
            end
        end
        raise(
            wanted == "detect" and "found none of libsystemd, libelogind and basu for sd-bus"
                or ("can't find " .. wanted .. " for sd-bus")
        )
    end)
end)

-- The mired executable.
target("mired", function()
    set_kind("binary")
    add_deps("mired-lib")
    add_files("src/main.cpp")

    -- `mired-version.h`, defining MIRED_VERSION as the version `mired -V`
    -- prints: the version above, and for a development version the source
    -- revision as build metadata, `0.1.0-dev+<revision>[.dirty]`. The
    -- revision comes from $MIRED_REVISION if set (Nix builds have no .git),
    -- or else from git. It's worked out on every build, before modules are
    -- scanned, and the header is rewritten only when it changes, so
    -- main.cpp is recompiled only then.
    on_config(function(target)
        target:add("includedirs", path.join(target:autogendir(), "version"))
    end)
    before_prepare(function(target)
        local version = target:version()
        if version:find("-dev", 1, true) then
            local revision = os.getenv("MIRED_REVISION")
            local dirty = false
            if revision and revision ~= "" then
                dirty = revision:endswith("-dirty")
                revision = revision:gsub("%-dirty$", "")
            else
                local git = function(...)
                    local args = { ... }
                    return try({
                        function()
                            return os.iorunv("git", args, { curdir = os.projectdir() }):trim()
                        end,
                    })
                end
                revision = git("rev-parse", "HEAD")
                dirty = (git("status", "--porcelain") or "") ~= ""
            end
            if revision then
                version = version .. "+" .. revision:sub(1, 12) .. (dirty and ".dirty" or "")
            end
        end

        local header = path.join(target:autogendir(), "version", "mired-version.h")
        local text = '// Generated by xmake.lua.\n#pragma once\n#define MIRED_VERSION "'
            .. version
            .. '"\n'
        if not os.isfile(header) or io.readfile(header) ~= text then
            io.writefile(header, text)
        end
    end)

    -- The service files, with this binary's path in place of @bindir@: where
    -- it's installed, or under $(prefix) if that's set.
    after_install(function(target)
        local bindir = target:bindir()
        local prefix = get_config("prefix")
        if prefix and prefix ~= "" then
            bindir = path.join(prefix, path.relative(bindir, target:installdir()))
        end
        for _, file in ipairs(service_files(target)) do
            local template = path.join(os.projectdir(), file.template)
            -- `%` is special in gsub's replacement.
            local text = io.readfile(template):gsub("@bindir@", (bindir:gsub("%%", "%%%%")))
            os.mkdir(path.directory(file.installed))
            io.writefile(file.installed, text)
            print(
                "installing %s to %s",
                path.filename(file.installed),
                path.directory(file.installed)
            )
        end
    end)
    after_uninstall(function(target)
        for _, file in ipairs(service_files(target)) do
            os.tryrm(file.installed)
        end
    end)
end)

-- Unit tests live next to their module as `src/<name>.test.cpp`. Left out
-- with `--tests=n`.
target("mired-test", function()
    set_kind("binary")
    set_enabled(has_config("tests"))
    set_default(false)
    add_deps("mired-lib")
    add_files("src/**.test.cpp")
    -- Test helpers, such as the fake compositor.
    add_files("tests/*.cppm", "tests/*.cpp")
    -- For `#include "dbus/sd-bus.h"` from tests/.
    add_includedirs("src")
    -- For tests that read the service files' templates. $MIRED_DIST_DIR
    -- overrides it when the tests run away from this tree.
    add_defines('MIRED_DIST_DIR="$(projectdir)/dist"')
    add_packages("pkgconfig::gtest_main", "pkgconfig::wayland-server")
    -- A test that never finishes fails the run instead of stalling it.
    add_tests("default", { run_timeout = 60000 })
end)

-- Formats every file: C++ with clang-format, Lua with StyLua, Nix with
-- nixfmt. Use this instead of running clang-format directly: the C++ output
-- gets two fix-ups that clang-format 23 can't do itself.
--
-- 1. clang-format wraps a signature at its trailing `->` when only the
--    return type overflows. Our layout breaks the parameters instead, one
--    per line like any other wrapped list, keeping `) -> T {` together;
--    such signatures are formatted again with the parameter break forced.
-- 2. clang-format doesn't know C++26 annotations: it takes `[[=a, =b]]`
--    for an attribute holding assignments and writes `[[ = a, = b ]]`, and
--    breaks lines inside and around them. So it never sees them: each
--    annotation that starts a line, or follows `struct`, `class` or
--    `union`, is swapped for a placeholder comment while it runs, then put
--    back as written. Annotations sit on their own lines above what they
--    annotate, a class's name on the line after its annotation:
--        struct [[=err::display("writing {path} failed")]]
--        WriteFailed {
--
--        [[=cli::short_name('t'),
--          =cli::help("Start at this colour temperature")]]
--        std::optional<color::Temperature> temperature;
task("fmt", function()
    set_category("plugin")
    set_menu({
        usage = "xmake fmt [options]",
        description = "Format C++, Lua and Nix files.",
        options = {
            { "c", "check", "k", nil, "Change nothing; fail if a file isn't formatted." },
        },
    })
    on_run(function()
        import("core.base.option")
        import("core.base.semver")

        local projectdir = os.projectdir()
        local check = option.get("check")

        -- .clang-format uses options that are new in clang-format 23.
        local version = os.iorunv("clang-format", { "--version" }):match("version (%d+%.%d+%.%d+)")
        if not version or semver.compare(version, "23.0.0") < 0 then
            raise(
                "`xmake fmt` needs clang-format 23 or later, found %s",
                version or "an unknown version"
            )
        end

        local function break_wrapped_signatures(file, formatted)
            local ranges = {}
            local previous
            local number = 0
            for line in formatted:gmatch("([^\n]*)\n") do
                number = number + 1
                if previous and previous:find("%)$") and line:find("^%s*%-> ") then
                    table.insert(ranges, string.format("--lines=%d:%d", number - 1, number))
                end
                previous = line
            end
            if #ranges == 0 then
                return formatted
            end

            local input = os.tmpfile()
            io.writefile(input, formatted)
            local argv = {
                "--assume-filename=" .. file,
                "--style={BasedOnStyle: InheritParentConfig, "
                    .. "BreakFunctionDefinitionParameters: true, "
                    .. "BreakFunctionDeclarationParameters: true}",
            }
            local output = os.iorunv("clang-format", table.join(argv, ranges), { stdin = input })
            os.rm(input)
            return output
        end

        local class_keys = { struct = true, class = true, union = true }

        local placeholder = "// xmake fmt: annotation "
        local placeholder_pattern = "^(%s*)(.-)" .. placeholder:gsub("%p", "%%%0") .. "(%d+)$"

        -- Swaps each annotation that starts a line or follows a class key,
        -- from its `[[=` to the first `]]`, for a placeholder: a line of its
        -- own, or a comment after the class key. Whatever follows the `]]`
        -- goes on the next line. Returns the source and the annotations,
        -- each a list of lines with its indent and class key.
        local function hide_annotations(source)
            local lines = {}
            local hidden = {}
            local block
            for line in source:gmatch("([^\n]*)\n") do
                local text = line
                if not block then
                    local indent, key, rest = line:match("^(%s*)(%a+) (%[%[=.*)$")
                    if indent and class_keys[key] then
                        block = { indent = indent, key = key }
                        text = indent .. rest
                    elseif line:find("^%s*%[%[=") then
                        block = { indent = line:match("^(%s*)") }
                    end
                end
                if block then
                    local close = text:find("]]", 1, true)
                    if close then
                        table.insert(block, (text:sub(1, close + 1):gsub("%s+$", "")))
                        table.insert(hidden, block)
                        local key = block.key and block.key .. " " or ""
                        table.insert(lines, block.indent .. key .. placeholder .. #hidden)
                        local rest = text:sub(close + 2):match("^%s*(.-)%s*$")
                        if rest ~= "" then
                            table.insert(lines, block.indent .. rest)
                        end
                        block = nil
                    else
                        table.insert(block, (text:gsub("%s+$", "")))
                    end
                else
                    table.insert(lines, line)
                end
            end
            -- Unterminated: not an annotation after all.
            if block then
                table.join2(lines, block)
            end
            return table.concat(lines, "\n") .. "\n", hidden
        end

        -- Puts the annotations back at their placeholders' indent, keeping
        -- each continuation line's indent relative to the first line. A
        -- class's name, which clang-format indents as a continuation of the
        -- head, goes back to the head's indent.
        local function restore_annotations(formatted, hidden)
            local lines = {}
            local name_indent
            for line in formatted:gmatch("([^\n]*)\n") do
                local indent, key, index = line:match(placeholder_pattern)
                if indent then
                    local block = hidden[tonumber(index)]
                    for i, original in ipairs(block) do
                        if original:sub(1, #block.indent) == block.indent then
                            original = original:sub(#block.indent + 1)
                        end
                        table.insert(lines, indent .. (i == 1 and key or "") .. original)
                    end
                    name_indent = block.key and indent
                elseif name_indent then
                    table.insert(lines, name_indent .. line:match("^%s*(.*)$"))
                    name_indent = nil
                else
                    table.insert(lines, line)
                end
            end
            return table.concat(lines, "\n") .. "\n"
        end

        local unformatted = {}
        for _, pattern in ipairs({ "src/**.cppm", "src/**.cpp", "tests/**.cppm", "tests/**.cpp" }) do
            for _, file in ipairs(os.files(path.join(projectdir, pattern))) do
                local original = io.readfile(file)
                -- The fix-ups take the text a line at a time, each ending in
                -- a newline, so a last line without one would be lost.
                local complete = original:endswith("\n") and original or original .. "\n"
                local source, hidden = hide_annotations(complete)
                local input = os.tmpfile()
                io.writefile(input, source)
                local formatted = os.iorunv(
                    "clang-format",
                    { "--assume-filename=" .. file },
                    { stdin = input }
                )
                os.rm(input)
                formatted = break_wrapped_signatures(file, formatted)
                formatted = restore_annotations(formatted, hidden)

                if formatted ~= original then
                    if check then
                        table.insert(unformatted, path.relative(file, projectdir))
                    else
                        io.writefile(file, formatted)
                    end
                end
            end
        end
        if #unformatted > 0 then
            raise("not formatted (run `xmake fmt`):\n  %s", table.concat(unformatted, "\n  "))
        end

        local lua = path.join(projectdir, "xmake.lua")
        local nix = table.join(
            path.join(projectdir, "flake.nix"),
            os.files(path.join(projectdir, "nix", "**.nix"))
        )
        os.execv("stylua", check and { "--check", lua } or { lua })
        os.execv("nixfmt", check and table.join("--check", nix) or nix)
    end)
end)

-- Every check a commit must pass. Builds run in separate configurations
-- under build/verify/, so they don't touch the developer's `xmake f` state.
-- Each also gets its own temporary directory: xmake names the module mapper
-- files there by source file alone, so two configurations building at once
-- would read each other's compiled modules.
task("verify", function()
    set_category("plugin")
    set_menu({
        usage = "xmake verify",
        description = "Check formatting, evaluate the flake, build and test every mode with warnings as errors, and check the systemd unit.",
        options = {},
    })
    on_run(function()
        import("lib.detect.find_program")

        local projectdir = os.projectdir()
        local xmake = os.programfile()

        os.execv(xmake, { "fmt", "--check" }, { curdir = projectdir })

        -- The flake evaluates for every system, which catches mistakes in
        -- the Nix files, and in what they read from this file, without
        -- building anything. Only in a git checkout: Nix would otherwise
        -- copy the whole directory, build output included, into the store.
        local nix = find_program("nix")
        local inside_work_tree = try({
            function()
                return os.iorunv(
                    "git",
                    { "rev-parse", "--is-inside-work-tree" },
                    { curdir = projectdir }
                )
            end,
        })
        local in_git_checkout = inside_work_tree and inside_work_tree:trim() == "true"
        if not nix then
            cprint("${yellow}skipped:${clear} evaluating the flake, without nix")
        elseif not in_git_checkout then
            cprint("${yellow}skipped:${clear} evaluating the flake, outside a git checkout")
        else
            os.execv(nix, {
                "--extra-experimental-features",
                "nix-command flakes",
                "flake",
                "check",
                "--no-build",
                "--all-systems",
                "--no-update-lock-file",
            }, { curdir = projectdir })
        end

        local opts = {}
        for _, mode in ipairs({ "debug", "release" }) do
            local dir = path.join(projectdir, "build", "verify", mode)
            local opt = {
                curdir = projectdir,
                envs = { XMAKE_CONFIGDIR = dir, XMAKE_TMPDIR = path.join(dir, "tmp") },
            }
            opts[mode] = opt
            os.execv(
                xmake,
                { "config", "--yes", "--mode=" .. mode, "--werror=y", "--builddir=" .. dir },
                opt
            )
            os.execv(xmake, { "build", "--yes", "--all" }, opt)
            if mode == "debug" then
                os.execv(xmake, { "test" }, opt)
            end
        end

        -- The systemd unit, as the release build installs it.
        local installdir = path.join(projectdir, "build", "verify", "install")
        os.tryrm(installdir)
        os.execv(xmake, { "install", "--yes", "--installdir=" .. installdir }, opts.release)
        local unit = path.join(installdir, "lib", "systemd", "user", "mired.service")

        -- systemd checks it. A key it doesn't know, such as a misspelled
        -- sandboxing setting, only gets a warning, so any output fails.
        local analyze = find_program("systemd-analyze")
        if analyze then
            local output = os.tmpfile()
            local status = os.execv(
                analyze,
                { "--user", "verify", unit },
                { try = true, stdout = output, stderr = output }
            )
            local text = io.readfile(output):trim()
            os.rm(output)
            if status ~= 0 or text ~= "" then
                raise("systemd-analyze found problems in the unit:\n%s", text)
            end
        else
            cprint("${yellow}skipped:${clear} checking the systemd unit, without systemd-analyze")
        end

        -- The debug tests run again under the unit's sandbox, so a system
        -- call it blocks fails a test here rather than mired on someone's
        -- machine. The settings come from the unit itself, all but those
        -- about running it as a service. LeakSanitizer stops the process
        -- with ptrace, which the sandbox blocks; the run above checked for
        -- leaks.
        local systemd_run = find_program("systemd-run")
        local runtime = os.getenv("XDG_RUNTIME_DIR")
        if systemd_run and runtime and os.exists(path.join(runtime, "systemd", "private")) then
            local service_only = {
                Type = true,
                ExecStart = true,
                Slice = true,
                Restart = true,
                RestartPreventExitStatus = true,
            }
            -- The tests start dbus-daemon from $PATH. The run would otherwise
            -- get the user manager's PATH, which may have none, so it gets
            -- the dbus-daemon the run above used.
            local dbus_daemon = find_program("dbus-daemon")
            if not dbus_daemon then
                raise("the tests need dbus-daemon, and there's none on PATH")
            end
            local args = {
                "--user",
                "--wait",
                "--pipe",
                "--quiet",
                -- As `xmake test` limits a run, so a hang fails instead of
                -- stalling.
                "--property=RuntimeMaxSec=60",
                "--property=WorkingDirectory=" .. projectdir,
                "--setenv=ASAN_OPTIONS=detect_leaks=0",
                "--setenv=PATH=" .. path.directory(dbus_daemon),
            }
            local section
            for line in io.readfile(unit):gmatch("([^\n]*)\n") do
                section = line:match("^%[(.+)%]$") or section
                local key = line:match("^(%w+)=")
                if section == "Service" and key and not service_only[key] then
                    table.insert(args, "--property=" .. line)
                end
            end
            local tests = os.files(
                path.join(projectdir, "build", "verify", "debug", "*", "*", "debug", "mired-test")
            )
            table.insert(args, tests[1])
            table.insert(args, "--gtest_brief=1")
            os.execv(systemd_run, args)
        else
            cprint(
                "${yellow}skipped:${clear} running the tests under the unit's sandbox, without systemd-run and a user manager"
            )
        end
    end)
end)
