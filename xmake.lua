set_project("mired")
set_xmakever("3.1.0")

add_rules("mode.debug", "mode.release")
set_defaultmode("debug")

option("werror", function()
    set_default(false)
    set_showmenu(true)
    set_description("Treat compiler warnings as errors (used by `xmake verify`)")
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
add_requires("pkgconfig::gtest_main", { system = true })

set_policy("package.requires_lock", true)

-- C++26 std::execution (P2300) and its task (P3552), until libstdc++ has
-- them.
package("beman-execution", function()
    set_kind("library", { moduleonly = true })
    set_homepage("https://github.com/bemanproject/execution")
    set_license("Apache-2.0 WITH LLVM-exception")
    add_urls("https://github.com/bemanproject/execution.git")
    add_versions("2026.11.23", "29d5e13492ac3d7a3a8e39976e227cc264da4bdd")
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

-- Every module of mired; the executable and the tests link against it.
target("mired-lib", function()
    set_kind("static")
    set_basename("mired")
    add_files("src/*.cppm", { public = true })
    add_files("src/**.cpp|**.test.cpp")
    -- Lets `#embed` find third-party data: `#embed "cie/…"`.
    add_cxxflags("--embed-dir=$(projectdir)/third_party", { force = true })
    add_packages("beman-execution", { public = true })
end)

-- Unit tests live next to their module as `src/<name>.test.cpp`.
target("mired-test", function()
    set_kind("binary")
    set_default(false)
    add_deps("mired-lib")
    add_files("src/**.test.cpp")
    add_packages("pkgconfig::gtest_main")
    -- A test that never finishes fails the run instead of stalling it.
    add_tests("default", { run_timeout = 60000 })
end)

-- Formats every file: C++ with clang-format, Lua with StyLua, Nix with
-- nixfmt. Use this instead of running clang-format directly: the C++ output
-- gets three fix-ups that clang-format 23 can't do itself.
--
-- 1. clang-format wraps a signature at its trailing `->` when only the
--    return type overflows. Our layout breaks the parameters instead, one
--    per line like any other wrapped list, keeping `) -> T {` together;
--    such signatures are formatted again with the parameter break forced.
-- 2. clang-format doesn't know C++26 annotations and writes
--    `struct [[=x]] S` as `struct[[= x]] S`.
-- 3. An annotated class's name goes on the line after its annotation, at
--    the same indent, so the annotation reads as a heading:
--        struct [[=err::display("writing {path} failed")]]
--        WriteFailed {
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

        local function split_annotated_heads(formatted)
            local lines = {}
            -- The indent of a head whose name clang-format wrapped onto the
            -- next line.
            local wrapped_indent
            for line in formatted:gmatch("([^\n]*)\n") do
                local indent, key, annotation, rest =
                    line:match("^(%s*)(%a+) (%[%[=.-%]%]) ([%a_].*)$")
                if wrapped_indent then
                    table.insert(lines, wrapped_indent .. line:match("^%s*(.*)$"))
                    wrapped_indent = nil
                elseif indent and class_keys[key] then
                    table.insert(lines, indent .. key .. " " .. annotation)
                    table.insert(lines, indent .. rest)
                else
                    local head_indent, head_key = line:match("^(%s*)(%a+) %[%[=.*%]%]$")
                    if head_indent and class_keys[head_key] then
                        wrapped_indent = head_indent
                    end
                    table.insert(lines, line)
                end
            end
            return table.concat(lines, "\n") .. "\n"
        end

        local unformatted = {}
        for _, pattern in ipairs({ "src/**.cppm", "src/**.cpp", "tests/**.cppm", "tests/**.cpp" }) do
            for _, file in ipairs(os.files(path.join(projectdir, pattern))) do
                local formatted = os.iorunv("clang-format", { file })
                formatted = break_wrapped_signatures(file, formatted)
                for _, key in ipairs({ "struct", "class", "union" }) do
                    formatted = formatted:gsub("%f[%w_]" .. key .. "%[%[", key .. " [[")
                end
                formatted = formatted:gsub("%[%[= ", "[[=")
                formatted = split_annotated_heads(formatted)

                if formatted ~= io.readfile(file) then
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
        local nix = path.join(projectdir, "flake.nix")
        os.execv("stylua", check and { "--check", lua } or { lua })
        os.execv("nixfmt", check and { "--check", nix } or { nix })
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
        description = "Check formatting, then build and test every mode with warnings as errors.",
        options = {},
    })
    on_run(function()
        local projectdir = os.projectdir()
        local xmake = os.programfile()

        os.execv(xmake, { "fmt", "--check" }, { curdir = projectdir })

        for _, mode in ipairs({ "debug", "release" }) do
            local dir = path.join(projectdir, "build", "verify", mode)
            local opt = {
                curdir = projectdir,
                envs = { XMAKE_CONFIGDIR = dir, XMAKE_TMPDIR = path.join(dir, "tmp") },
            }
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
    end)
end)
