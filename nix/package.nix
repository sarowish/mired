# mired, built with xmake. nixpkgs has no xmake builder, so the phases below
# run it directly. flake.nix calls this with GCC 16 as `stdenv`, the
# beman.execution source as `beman-execution`, and the flake's revision.
{
  lib,
  stdenv,
  xmake,
  gitMinimal,
  pkg-config,
  wayland-scanner,
  wayland,
  systemdLibs,
  elogind,
  basu,
  gtest,
  dbus,
  versionCheckHook,
  # beman.execution at the commit xmake.lua pins: a source with `rev`, such
  # as a flake input or fetchFromGitHub.
  beman-execution,
  # Where sd-bus comes from, as in xmake's `--sd-bus-provider`.
  sdBusProvider ? "libsystemd",
  # xmake's build mode: "release", or "debug" for sanitizers and no
  # optimization.
  buildMode ? "release",
  # Whether compiler warnings fail the build (xmake's `--werror`). Off by
  # default, so a newer compiler's warnings don't break the package.
  werror ? false,
  # Whether to keep the test binary, in the `installedTests` output, for
  # running the tests elsewhere, such as in a NixOS VM. Needs the check
  # phase (`doCheck`), which builds it.
  installTests ? false,
  # The source's git revision, for `mired --version`; "-dirty" at the end
  # marks uncommitted changes.
  revision ? null,
}:

assert lib.assertOneOf "sdBusProvider" sdBusProvider [
  "libsystemd"
  "libelogind"
  "basu"
];

assert lib.assertOneOf "buildMode" buildMode [
  "release"
  "debug"
];

let
  # The version xmake.lua sets, read from its `set_version(…)` line.
  match = builtins.match "(.*\n)?set_version\\(\"([^\"]+)\"\\)\n.*" (builtins.readFile ../xmake.lua);
  baseVersion =
    if match == null then
      throw "nix/package.nix: no `set_version(\"…\")` line in xmake.lua"
    else
      builtins.elemAt match 1;

  # Development versions name their revision, as xmake.lua does for
  # `mired --version`: `0.1.0-dev+<12 characters>[.dirty]`. Releases are
  # their number alone, however the source was fetched.
  isDevelopment = lib.hasInfix "-dev" baseVersion;
  shortRevision = lib.substring 0 12 (lib.removeSuffix "-dirty" revision);
  dirtyMark = lib.optionalString (lib.hasSuffix "-dirty" revision) ".dirty";
  revisionSuffix = lib.optionalString (
    isDevelopment && revision != null
  ) "+${shortRevision}${dirtyMark}";

  bemanExecutionRevision =
    beman-execution.rev
      or (throw "nix/package.nix: the beman-execution source needs a revision (a git or GitHub source)");

  # Parallel unless enableParallelBuilding is turned off.
  setJobs = ''
    if [[ -n "''${enableParallelBuilding-}" ]]; then jobs=$NIX_BUILD_CORES; else jobs=1; fi
  '';
in
stdenv.mkDerivation {
  # Builds other than the default release one name themselves, so their
  # build logs can be told apart: debug builds by mode and provider,
  # release builds by provider unless it's libsystemd.
  pname =
    "mired"
    + lib.optionalString (buildMode != "release") "-${buildMode}"
    + lib.optionalString (buildMode != "release" || sdBusProvider != "libsystemd") "-${sdBusProvider}";
  version = baseVersion + revisionSuffix;

  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions [
      ../xmake.lua
      ../xmake-requires.lock
      ../src
      ../tests
      ../third_party
      ../dist
    ];
  };

  # The `installedTests` name and the libexec/installed-tests/mired
  # directory follow other nixpkgs packages that keep their tests.
  outputs = [ "out" ] ++ lib.optional installTests "installedTests";

  strictDeps = true;
  enableParallelBuilding = true;

  # xmake.lua owns the build flags (`-fhardened` in release builds,
  # sanitizers in debug builds), so this package is built with the same
  # flags as any other xmake build in its mode.
  hardeningDisable = [ "all" ];

  nativeBuildInputs = [
    xmake
    pkg-config
    wayland-scanner
    # xmake insists on git before it resolves any package, even one it
    # won't clone.
    gitMinimal
  ];

  buildInputs = [
    wayland
  ]
  ++ {
    libsystemd = [ systemdLibs ];
    libelogind = [ elogind ];
    basu = [ basu ];
  }
  .${sdBusProvider};

  doCheck = true;
  # dbus-daemon, which tests start as a private bus.
  nativeCheckInputs = [ dbus ];
  checkInputs = [ gtest ];

  doInstallCheck = true;
  nativeInstallCheckInputs = [ versionCheckHook ];

  env = {
    # The build runs as root in some Nix setups, which xmake refuses unless
    # told otherwise. The sandbox makes that safe.
    XMAKE_ROOT = "y";
    # xmake colours its output even when it isn't a terminal.
    XMAKE_THEME = "plain";

    MIRED_BEMAN_EXECUTION_SOURCE = "${beman-execution}";
    MIRED_BEMAN_EXECUTION_REVISION = bemanExecutionRevision;
  }
  // lib.optionalAttrs (isDevelopment && revision != null) {
    MIRED_REVISION = revision;
  };

  # xmake keeps its settings and the packages it installs (beman.execution)
  # in its global directory, by default under $HOME, which the sandbox has
  # no write access to. With the network private, xmake doesn't fetch its
  # package index. The tests are left out of the configuration when stdenv
  # turns checks off, as it does for cross builds; installTests then fails
  # here, before anything is built.
  configurePhase = ''
    runHook preConfigure

    export XMAKE_GLOBALDIR="$TMPDIR/xmake-global"
    xmake global --network=private
    if [[ -n "''${doCheck-}" ]]; then tests=y; else tests=n; fi
  ''
  + lib.optionalString installTests ''
    if [[ $tests == n ]]; then
      echo "nix/package.nix: installTests needs doCheck: the check phase builds the test binary" >&2
      exit 1
    fi
  ''
  + ''
    xmake config --yes --mode=${buildMode} --ccache=n \
      --sd-bus-provider=${sdBusProvider} --tests=$tests${lib.optionalString werror " --werror=y"}

    runHook postConfigure
  '';

  buildPhase = ''
    runHook preBuild

    ${setJobs}
    xmake build --yes -v --jobs=$jobs

    runHook postBuild
  '';

  checkPhase = ''
    runHook preCheck

    ${setJobs}
    xmake build --yes -v --jobs=$jobs mired-test
    xmake test -v

    runHook postCheck
  '';

  # stdenv's fixup then moves the systemd user unit to share/systemd/user,
  # where user managers look in profiles, and leaves lib/systemd/user, which
  # NixOS's `systemd.packages` reads, as a link to it.
  installPhase = ''
    runHook preInstall

    xmake install -v --installdir=$out
  ''
  + lib.optionalString installTests ''
    install -D -m 755 -t "$installedTests/libexec/installed-tests/mired" \
      build/*/*/${buildMode}/mired-test
  ''
  + ''

    runHook postInstall
  '';

  meta = {
    description = "Colour temperature and brightness daemon for Wayland";
    homepage = "https://github.com/sarowish/mired";
    # The binary embeds the CIE colour-matching table, the code generated
    # from the wlr-gamma-control protocol, and beman.execution.
    license =
      with lib.licenses;
      AND [
        gpl3Plus
        cc-by-sa-40
        hpndSellVariant
        (WITH asl20 llvm-exception)
      ];
    mainProgram = "mired";
    platforms = lib.platforms.linux;
  };
}
