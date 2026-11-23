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

-- Formats every file: C++ with clang-format, Lua with StyLua, Nix with
-- nixfmt. clang-format 23 doesn't know C++26 annotations and writes
-- `struct [[=x]] S` as `struct[[= x]] S`, so the C++ output is fixed up
-- afterwards. Use this instead of running clang-format directly.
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

        local projectdir = os.projectdir()
        local check = option.get("check")

        local unformatted = {}
        for _, pattern in ipairs({ "src/**.cppm", "src/**.cpp", "tests/**.cppm", "tests/**.cpp" }) do
            for _, file in ipairs(os.files(path.join(projectdir, pattern))) do
                local formatted = os.iorunv("clang-format", { file })
                for _, key in ipairs({ "struct", "class", "union" }) do
                    formatted = formatted:gsub("%f[%w_]" .. key .. "%[%[", key .. " [[")
                end
                formatted = formatted:gsub("%[%[= ", "[[=")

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
