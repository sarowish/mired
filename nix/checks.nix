# The flake's checks for one system: what `nix flake check` builds.
# flake.nix calls this with the system's `mired` package.
{
  lib,
  mired,
}:
let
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
in
debugChecks
// {
  # The package as users build it, with warnings as errors: the release
  # build, its tests, and the version check.
  mired = mired.override { werror = true; };
}
