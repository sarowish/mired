# mired

`mired` is a colour-temperature, brightness, and gamma daemon for Wayland compositors. It smoothly transitions your outputs to a colour temperature (1000 to 25000 K), brightness (5 to 100), and gamma (0.1 to 10) you choose, and holds that look across hotplugged outputs until you change it or turn the filter off.

Brightness is how light white looks as a whole-number percentage of the current temperature's full white. It uses the CIE 1976 L* (perceived lightness) scale, so equal steps look equally large. At 100, colours are unchanged; because brightness is relative to the temperature's white, warm temperatures are dimmer to begin with.

Gamma sets how light the mid-tones are, using one value for all channels. Each channel's input level `x` (from 0 for black to 1 for white) becomes `x^(1/gamma)` before the white point and brightness scale it, so black, white, and white's colour stay unchanged. Values above 1 lighten the mid-tones, values below 1 darken them, and 1 leaves them unchanged.

You control `mired` with `mired ctl` or over D-Bus, from keybindings, scripts, or a status bar. It has no built-in scheduler or config file.

## Compositors

`mired` runs on Linux and requires a Wayland compositor implementing `wlr-gamma-control-unstable-v1`.

- **Supported:** Sway, niri, Hyprland, river, labwc, Wayfire, and other compositors implementing the protocol.
- **Not supported:** GNOME (Mutter), KDE Plasma (KWin), COSMIC, and Weston.

See [wayland.app](https://wayland.app/protocols/wlr-gamma-control-unstable-v1#compositor-support) for the full compositor support table.

So far `mired` has been tested on **niri**. If a compositor does not support `wlr-gamma-control-unstable-v1`, `mired` exits with status `3`.

## Limits

- **No schedule, location, or config file.** `mired` changes the look only when given startup flags or told via `mired ctl` or D-Bus.
- **One look for all outputs.** Per-output settings are not supported.
- **Display model.** Gamma ramps assume sRGB (BT.709) primaries and a 2.2 power-law transfer function, so wide-gamut or differently calibrated monitors will come out slightly off.
- **One gamma client per output.** `wlr-gamma-control-unstable-v1` grants exclusive control of each output to one client at a time. While the filter is off, `mired` releases its controls so the compositor restores its own ramps. If another program holds an output's gamma control, `mired` leaves that output alone and tries to reacquire it on the next change that turns or keeps the filter on.

## Installing

### Nix

[flake.nix](flake.nix) provides packages for `x86_64-linux` and `aarch64-linux`. There is no binary cache, so `nix run` and `nix profile add` build `mired` from source and run its test suite.

Try `mired` without installing it:

```sh
nix run github:sarowish/mired -- -t 4000
```

Install into your profile:

```sh
nix profile add github:sarowish/mired
```

(Use `nix profile install` on older Nix versions. On distributions other than NixOS, systemd and the session bus only see the installed unit and D-Bus activation file if your Nix profile's `share` directory — usually `~/.nix-profile/share` — is in their `XDG_DATA_DIRS`.)

On NixOS, add the flake input:

```nix
inputs.mired.url = "github:sarowish/mired";
```

Then add the package to `environment.systemPackages`, which also exposes its systemd user unit and D-Bus activation file. There is no NixOS or Home Manager module, and the snippets below assume `inputs` is passed to NixOS modules via `specialArgs`:

```nix
{ inputs, pkgs, ... }:
{
  environment.systemPackages = [
    inputs.mired.packages.${pkgs.stdenv.hostPlatform.system}.default
  ];
}
```

To enable the user service declaratively instead of running `systemctl --user enable`:

```nix
{ inputs, pkgs, ... }:
let
  mired = inputs.mired.packages.${pkgs.stdenv.hostPlatform.system}.default;
in
{
  environment.systemPackages = [ mired ];
  # Required so wantedBy generates a drop-in rather than shadowing the unit.
  systemd.packages = [ mired ];
  systemd.user.services.mired.wantedBy = [ "graphical-session.target" ];
}
```

To build against `libelogind` or `basu` instead of `libsystemd`:

```nix
inputs.mired.packages.${pkgs.stdenv.hostPlatform.system}.default.override { sdBusProvider = "basu"; }
```

### From source

Building requires:

- **GCC 16.2 or later** (currently the only compiler with C++26 reflection and contracts)
- **xmake 3.1.0 or later**
- **pkg-config**, **wayland-scanner**, and **git** (`xmake` fetches `beman.execution` at a pinned commit during configure)
- **wayland-client** development files
- One **sd-bus** library: `libsystemd`, `libelogind`, or `basu`

If GCC 16 is installed alongside an older default compiler, pass `--toolchain=gcc-16` (when `gcc-16`/`g++-16` are on `PATH`) or `--cxx=<path to g++> --cc=<path to gcc> --ld=<path to g++>` to `xmake config`.

Build and install into `~/.local`:

```sh
git clone https://github.com/sarowish/mired.git
cd mired
xmake config --mode=release --tests=n --systemd-user-unit-dir=share/systemd/user
xmake build
xmake install -o ~/.local
```

`--tests=n` avoids needing GoogleTest and `wayland-server`. `--systemd-user-unit-dir=share/systemd/user` places the unit where systemd looks for per-user units (it does not search `~/.local/lib/systemd/user`). `xmake config` prompts before fetching `beman.execution` unless given `-y`. Make sure `~/.local/bin` is on your `PATH`.

For a system-wide install into `/usr/local`:

```sh
xmake config --mode=release --tests=n
xmake build
xmake install --admin -o /usr/local
```

(`xmake` refuses to run directly under `sudo`; `--admin` requests privileges only for the install step.)

Verify the installation:

```sh
mired --version
```

<details>
<summary>Build, install, and packaging options</summary>

| Option / variable | Default | Purpose |
|---|---|---|
| `--toolchain=gcc-16` or `--cxx=<g++> --cc=<gcc> --ld=<g++>` | system compiler | Point `xmake` at GCC 16.2+ if the default compiler is older |
| `--sd-bus-provider=<name>` | `detect` | Choose `libsystemd`, `libelogind`, `basu`, or `detect` (first found) |
| `--tests=y\|n` | `y` | Set `n` to skip the test target and its dependencies (GoogleTest and `wayland-server`) |
| `--systemd-unit=y\|n` | `y` | Set `n` only on non-systemd systems to skip installing `mired.service` (see [D-Bus activation](#d-bus-activation)) |
| `--systemd-user-unit-dir=<dir>` | `lib/systemd/user` | Override where `mired.service` is installed (relative to the install directory, or absolute) |
| `--prefix=<dir>` | install dir | Final install prefix when staging with `xmake install -o <stagedir>`, so installed service files embed `<dir>/bin/mired` |
| `MIRED_BEMAN_EXECUTION_SOURCE` & `MIRED_BEMAN_EXECUTION_REVISION` | unset | Supply a local checkout of `beman.execution` for offline builds; the revision must match the commit pinned in [xmake.lua](xmake.lua), and pass `--policies=network.mode:private` to `xmake config` so `xmake` does not fetch its package index |
| `MIRED_REVISION` | git `HEAD` | Git revision for `mired --version` in `-dev` builds without `.git` (append `-dirty` for modified trees) |
| `XMAKE_ROOT=y` | unset | Allow `xmake` to run as root in a build sandbox |

</details>

## Running

### In a terminal

```sh
mired -t 4000 -b 80 -g 1.2
```

Pass any of `-t` / `--temperature` (1000 to 25000 K), `-b` / `--brightness` (5 to 100), or `-g` / `--gamma` (0.1 to 10) to start with the filter on; omitted settings use their defaults (6500 K, 100, and 1). Starting `mired` with none of them leaves the outputs untouched until a client changes the look. Gamma values are written as digits with an optional decimal point and more digits (`1.5` and `2` work; `.5`, `1.`, and `1e1` do not). Changes take 1 second by default; pass `--transition 500ms`, `1.5s`, or `0` for immediate changes, and `-v` / `--verbose` for debug logs. Daemon options cannot be combined with `mired ctl`; run `mired --help` for full usage.

`mired` can start without a D-Bus session bus and connects once one becomes available. Pressing Ctrl-C (or sending `SIGTERM`) fades the outputs back to the compositor's original gamma unless the graphical session is ending; a second signal exits immediately.

### With systemd

```sh
systemctl --user enable --now mired
```

The unit starts and stops with `graphical-session.target` and launches `mired` with no starting look. To set a starting look (with any of `-t`, `-b`, or `-g`), override `ExecStart=` with `systemctl --user edit mired`:

```ini
[Service]
ExecStart=
ExecStart=/path/to/mired -t 4000
```

`ExecStart=` requires an absolute path (check `command -v mired`), and the blank `ExecStart=` clears the unit's default.

The unit requires `graphical-session.target` and `WAYLAND_DISPLAY` in the systemd user environment. Session wrappers such as `niri-session` and `uwsm` set these up; if you start a bare compositor without a systemd graphical session, launch `mired` from your compositor instead.

### From your compositor

Start `mired` from your compositor's startup config. When the compositor closes the Wayland connection, `mired` exits cleanly. For example, in niri (`config.kdl`):

```kdl
spawn-at-startup "mired"
// or with a starting look:
// spawn-at-startup "mired" "-t" "4000"
```

Do not run both compositor autostart and the systemd user unit, as only one instance can own the bus name.

### D-Bus activation

`mired` installs `io.github.sarowish.Mired1.service` on the session bus. Commands that change the look (such as `mired ctl temperature 4000`, `mired ctl brightness 70`, or `mired ctl gamma 1.2`) start `mired` automatically if it is not running; read-only commands (`status`, `watch`, and bare `temperature`, `brightness`, `gamma`, or `filter`) never start it. If activation fails right after installing, log out and back in so the session bus sees the new service file.

- **With systemd:** D-Bus starts `mired` through `mired.service` (`SystemdService=mired.service`), which requires an active `graphical-session.target` and `WAYLAND_DISPLAY` in the systemd user environment. Both `dbus-broker` and `dbus-daemon --systemd-activation` fail if that unit is missing instead of falling back to `Exec=`, which is why `--systemd-unit=n` is only for non-systemd systems.
- **Without systemd:** the session bus runs `Exec=` directly, which requires `WAYLAND_DISPLAY` in the D-Bus activation environment (for example, `dbus-update-activation-environment WAYLAND_DISPLAY` during session startup).
- **Starting look:** because the default service files start `mired` without `-t`, `-b`, or `-g`, it starts with the filter off, temperature at 6500 K, brightness at 100, and gamma at 1 (neutral). Activating it with `mired ctl filter on` or `mired ctl filter toggle` turns the filter on at 6500 K, 100% brightness, and gamma 1 with no visible change until you change the temperature, brightness, or gamma with `mired ctl`, or add `-t`, `-b`, or `-g` to `ExecStart=`.

## Using `mired ctl`

Commands that change the look print the resulting value:

```sh
mired ctl temperature 4000                     # 4000 (turns the filter on)
mired ctl temperature -500                     # 3500 (clamped to 1000–25000 K)
mired ctl temperature +500 --transition 500ms  # 4000
mired ctl brightness 70                        # 70 (turns the filter on)
mired ctl brightness -10                       # 60 (clamped to 5–100)
mired ctl brightness +10 --transition 500ms    # 70
mired ctl gamma 1.2                            # 1.2 (turns the filter on)
mired ctl gamma x1.1                           # 1.32 (clamped to 0.1–10)
mired ctl gamma /1.1 --transition 500ms        # 1.2
mired ctl filter off                           # off
mired ctl filter on                            # on
mired ctl filter toggle                        # off
mired ctl filter toggle --transition 0         # on
```

`temperature` and `brightness` take plain whole numbers (not `4000K` or `70%`). `gamma` takes a decimal number (`1.2`, not `.5`, `1.`, or `1e1`), or a factor above 0 right after `x` or `/`: `x1.1` multiplies the gamma by 1.1 and `/1.1` divides it by 1.1, which undoes `x1.1` unless the 0.1–10 range cut that step short. `gamma` prints the resulting value to 6 significant digits.

Turning the filter off restores the compositor's own gamma for temperature, brightness, and gamma while keeping all three values for when the filter comes back on. Rapid relative steps combine against the target value rather than waiting for an in-flight transition.

Commands that read the look print bare values (`temperature`, `brightness`, `gamma`, `filter`), a summary (`status`), or JSON (`status --json`):

```sh
mired ctl temperature             # 4000
mired ctl brightness              # 70
mired ctl gamma                   # 1.2
mired ctl filter                  # on
mired ctl status
```

```text
filter       on
temperature  4000 K
brightness   70 %
gamma        1.2
```

```sh
mired ctl status --json
```

```json
{"running":true,"filter":true,"temperature":4000,"brightness":70,"gamma":1.2}
```

When `mired` is not running, `status --json` prints `{"running":false}` and exits `0`; plain `status` and bare reads exit `1`.

To follow changes in a status bar or script:

```sh
mired ctl watch
```

`watch` prints one unbuffered JSON line immediately and another whenever the look or running status changes (`changed` lists every field present on the first line and whenever `mired` starts again; `gamma` is formatted to 6 significant digits in both `status --json` and `watch`):

```json
{"running":true,"filter":false,"temperature":4000,"brightness":100,"gamma":1,"changed":["running","filter","temperature","brightness","gamma"]}
{"running":true,"filter":true,"temperature":3800,"brightness":100,"gamma":1,"changed":["filter","temperature"]}
{"running":true,"filter":true,"temperature":3800,"brightness":70,"gamma":1,"changed":["brightness"]}
{"running":true,"filter":true,"temperature":3800,"brightness":70,"gamma":1.2,"changed":["gamma"]}
{"running":false,"changed":["running"]}
```

If the daemon reports a gamma that is not a finite number (NaN or infinity), `mired ctl` fails with an error instead of printing it.

**Exit statuses (`mired` and `mired ctl`):**

- `0` — success (including `status --json` when `mired` is not running)
- `1` — runtime or D-Bus error (including `mired` not running on reads other than `status --json` and `watch`, or a gamma reported over D-Bus that is not a finite number)
- `2` — invalid arguments (for example, an out-of-range value, a malformed value such as `brightness 70%`, `gamma +0.1`, `gamma .5`, or `gamma 1e1`, or `--transition` given without a change)
- `3` *(daemon only)* — compositor does not support `wlr-gamma-control-unstable-v1`

Run `mired --help`, `mired ctl --help`, or `mired ctl <command> --help` for full usage.

## D-Bus interface

- **Bus:** session bus
- **Bus name and interface:** `io.github.sarowish.Mired1`
- **Object path:** `/io/github/sarowish/Mired1`

| Member | Kind | Signature | Description |
|---|---|---|---|
| `Temperature` | Property (r/w) | `u` | Target temperature in kelvins (1000–25000); writing applies over the default transition and sets `Identity` to `false` |
| `Brightness` | Property (r/w) | `u` | Target brightness as perceived lightness (5–100); writing applies over the default transition and sets `Identity` to `false` |
| `Gamma` | Property (r/w) | `d` | Target gamma (0.1–10, stored as given without rounding); writing applies over the default transition and sets `Identity` to `false` |
| `Identity` | Property (r/w) | `b` | `true` when the filter is off (outputs have or are returning to the compositor's gamma); writing applies over the default transition |
| `ApplyTemperature` | Method | `(u, i) -> ()` | `(kelvin, duration_ms)` — sets temperature and turns `Identity` off |
| `AdjustTemperature` | Method | `(i, i) -> (u)` | `(delta, duration_ms)` — moves temperature by `delta` (clamped), turns `Identity` off, and returns the new temperature |
| `ApplyBrightness` | Method | `(u, i) -> ()` | `(percent, duration_ms)` — sets brightness and turns `Identity` off |
| `AdjustBrightness` | Method | `(i, i) -> (u)` | `(delta, duration_ms)` — moves brightness by `delta` (clamped), turns `Identity` off, and returns the new brightness |
| `ApplyGamma` | Method | `(d, i) -> ()` | `(value, duration_ms)` — sets gamma and turns `Identity` off |
| `AdjustGamma` | Method | `(d, i) -> (d)` | `(factor, duration_ms)` — multiplies gamma by `factor` (clamped to 0.1–10, without rounding), turns `Identity` off, and returns the new gamma |
| `ApplyIdentity` | Method | `(b, i) -> ()` | `(identity, duration_ms)` — turns `Identity` on or off |
| `ToggleIdentity` | Method | `(i) -> (b)` | `(duration_ms)` — toggles `Identity` atomically and returns the new value |

- `duration_ms` takes `-1` for the daemon's default transition, `0` for an immediate change, or positive milliseconds.
- All properties emit `org.freedesktop.DBus.Properties.PropertiesChanged` and report the target look rather than intermediate transition frames.
- Invalid arguments fail with `io.github.sarowish.Mired1.Error.TemperatureOutOfRange`, `io.github.sarowish.Mired1.Error.BrightnessOutOfRange`, `io.github.sarowish.Mired1.Error.GammaOutOfRange`, `io.github.sarowish.Mired1.Error.InvalidGammaFactor` (for a factor that is not finite or not above `0`), or `io.github.sarowish.Mired1.Error.InvalidDuration` without changing state.

See [src/control.cppm](src/control.cppm) for the interface definition, or inspect and call it with `busctl` (`--` stops `busctl` from treating `-1` as an option):

```sh
busctl --user introspect io.github.sarowish.Mired1 /io/github/sarowish/Mired1
busctl --user call io.github.sarowish.Mired1 /io/github/sarowish/Mired1 \
  io.github.sarowish.Mired1 ApplyTemperature ui 4000 -- -1
```

## Development

Enter the development shell with `nix develop` (or `direnv allow` using [.envrc](.envrc)). It provides GCC 16, `xmake`, all three sd-bus libraries (`libsystemd`, `libelogind`, `basu`), GoogleTest, `wayland-server`, `dbus-daemon`, `clang-format` 23, `stylua`, `nixfmt`, `gdb`, and `systemd-analyze`/`systemd-run`.

Common commands:

- `xmake` — debug build with AddressSanitizer and UndefinedBehaviorSanitizer
- `xmake test` — build and run the test suite
- `xmake fmt` — format C++, Lua, and Nix files (use this instead of running `clang-format` directly, which mangles C++26 annotations)
- `xmake verify` — pre-commit check: format check, `nix flake check --no-build --all-systems`, debug and release builds with `-Werror`, tests, `systemd-analyze --user verify`, and tests re-run under the unit's sandbox via `systemd-run`

Outside Nix, `xmake test` additionally requires GoogleTest (`gtest_main`), `wayland-server`, and `dbus-daemon`, and `xmake fmt` requires `clang-format` 23+, `stylua`, and `nixfmt`. `xmake verify` requires all of those tools and skips only the flake evaluation, `systemd-analyze`, and `systemd-run` when unavailable.

`clangd` does not work on this codebase yet because it lacks C++26 reflection and contracts support (the dev shell omits `clangd` intentionally).

`mired` is written in C++26 using modules, reflection, contracts, and `beman.execution` for `std::execution`. Modules and co-located `*.test.cpp` tests live in `src/`, test fakes and helpers in `tests/`, service templates in `dist/`, the Nix package and checks in `nix/`, and vendored protocol and colour data in `third_party/`.

### Flake checks

[nix/checks.nix](nix/checks.nix) defines flake checks for `x86_64-linux` and `aarch64-linux`:

- `mired` — release build with `-Werror`, tests, version check, and `systemd-analyze --user verify` on the installed user unit
- `debug-libsystemd`, `debug-libelogind`, `debug-basu` — debug builds with AddressSanitizer, UndefinedBehaviorSanitizer, `-Werror`, and tests, each with only its own sd-bus provider in the build environment
- `formatting` — `xmake fmt --check`
- `sandbox` *(`x86_64-linux` only)* — NixOS VM running the release tests under the user unit's sandboxing settings (requires KVM)

To run or reproduce a check locally:

- `nix build -L .#checks.<system>.<name>` — build a single check
- `nix develop .#checks.<system>.<name>` — open that check's exact build environment (for example, with only `basu`) to build and debug by hand
- `nix flake check -L` — build every check for your system (slow, since each check is a cold build; requires KVM on `x86_64-linux` for `sandbox`)

`xmake verify` builds only the sd-bus provider it detects (`libsystemd` in the dev shell). CI ([GitHub Actions](.github/workflows/ci.yml)) builds each check on every system that has it, for each push to `main` and each pull request. The exception is `formatting`, whose result is the same on every system: CI builds it on `x86_64-linux` alone.

## Licence

`mired` is licensed under the GNU General Public License, version 3 or (at your option) any later version. See [LICENSE](LICENSE).

### Third-party material

The built binary incorporates three third-party components:

- **CIE 1931 2-degree colour-matching functions** ([third_party/cie/NOTICE](third_party/cie/NOTICE)) — International Commission on Illumination (CIE), 2019 ([DOI 10.25039/CIE.DS.xvudnb9b](https://doi.org/10.25039/CIE.DS.xvudnb9b)), embedded unmodified under [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/).
- **Code generated from `wlr-gamma-control-unstable-v1.xml`** ([third_party/wlr-protocols/NOTICE](third_party/wlr-protocols/NOTICE)) — from wlroots' `wlr-protocols`, under its permissive HPND-style licence (`HPND-sell-variant`).
- **[beman.execution](https://github.com/bemanproject/execution)** — fetched at build time and compiled in under `Apache-2.0 WITH LLVM-exception`.

Combined SPDX licence expression for the built binary (matching [nix/package.nix](nix/package.nix)):

```text
GPL-3.0-or-later AND CC-BY-SA-4.0 AND HPND-sell-variant AND (Apache-2.0 WITH LLVM-exception)
```
