# The flake's checks for one system: what `nix flake check` and CI build.
# flake.nix calls this with the system's nixpkgs, its `mired` package, and
# the clang-format the development shell has.
{
  pkgs,
  mired,
  clang-format,
}:
let
  inherit (pkgs) lib;

  # One debug build per sd-bus provider, each with only its provider in its
  # environment, so a build can't pick up another provider's headers.
  # Debug builds run the tests under AddressSanitizer and
  # UndefinedBehaviorSanitizer.
  debugChecks = lib.listToAttrs (
    map
      (provider: {
        name = "debug-${provider}";
        value = mired.override {
          buildMode = "debug";
          werror = true;
          sdBusProvider = provider;
        };
      })
      [
        "libsystemd"
        "libelogind"
        "basu"
      ]
  );

  # `xmake fmt --check` over the files it formats, with the settings files
  # the formatters read.
  formatting =
    pkgs.runCommand "mired-formatting"
      {
        src = lib.fileset.toSource {
          root = ../.;
          fileset = lib.fileset.unions [
            ../.clang-format
            ../stylua.toml
            ../xmake.lua
            ../flake.nix
            ../nix
            ../src
            ../tests
          ];
        };
        nativeBuildInputs = [
          pkgs.xmake
          clang-format
          pkgs.stylua
          pkgs.nixfmt
        ];
        # As in nix/package.nix: xmake refuses to run as root unless told
        # otherwise, and colours its output even when it isn't a terminal.
        env = {
          XMAKE_ROOT = "y";
          XMAKE_THEME = "plain";
        };
      }
      ''
        export XMAKE_GLOBALDIR="$TMPDIR/xmake-global"
        cd "$src"
        xmake fmt --check
        touch "$out"
      '';

  # Only x86_64-linux has the sandbox check. `xmake verify` runs
  # `nix flake check --all-systems`, which evaluates the checks of every
  # system, and the VM test adds a couple of seconds to that per system.
  # CI couldn't build it on aarch64 anyway: GitHub's arm64 runners don't
  # expose KVM.
  hasSandbox = pkgs.stdenv.hostPlatform.isx86_64;

  # The release package as users build it, but with warnings as errors and
  # with systemd's check of the user unit as installed. For a key it
  # doesn't know, such as a misspelled sandboxing setting, systemd-analyze
  # only prints a warning and exits with status 0, so any output fails.
  # Where there's a sandbox check, it keeps its test binary for it.
  release =
    (mired.override {
      werror = true;
      installTests = hasSandbox;
    }).overrideAttrs
      (old: {
        # systemd-analyze comes with all of systemd, which the package itself
        # doesn't need.
        nativeInstallCheckInputs = old.nativeInstallCheckInputs ++ [ (lib.getBin pkgs.systemd) ];
        postInstallCheck = (old.postInstallCheck or "") + ''
          # systemd's own user units, such as graphical-session.target, which
          # the unit refers to, and a runtime directory, which --user needs.
          # With no empty entry at the end of the path, systemd leaves out the
          # host's unit directories, whose drop-ins could add warnings of their
          # own.
          export SYSTEMD_UNIT_PATH="${pkgs.systemd}/example/systemd/user"
          export XDG_RUNTIME_DIR="$TMPDIR/xdg-runtime"
          mkdir -p "$XDG_RUNTIME_DIR"
          if ! problems=$(systemd-analyze --user verify "$out/share/systemd/user/mired.service" 2>&1) \
            || [[ -n $problems ]]; then
            echo "systemd-analyze found problems in the unit:" >&2
            echo "$problems" >&2
            exit 1
          fi
        '';
      });
in
debugChecks
// {
  mired = release;
  inherit formatting;
}
// lib.optionalAttrs hasSandbox {
  # The release tests under the unit's sandbox, in a VM. It needs KVM.
  sandbox = import ./sandbox-test.nix {
    inherit pkgs;
    mired = release;
  };
}
