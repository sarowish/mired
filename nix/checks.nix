# The flake's checks for one system: what `nix flake check` builds.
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
in
debugChecks
// {
  # The package as users build it, with warnings as errors: the release
  # build, its tests, and the version check.
  mired = mired.override { werror = true; };

  inherit formatting;
}
