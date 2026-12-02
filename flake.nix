{
  description = "mired: colour temperature daemon for Wayland compositors";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { nixpkgs, ... }:
    let
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = nixpkgs.lib.genAttrs systems;
    in
    {
      devShells = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};

          # Only clang-format from clang-tools. The package also ships clangd,
          # which editors would start, and clangd can't read this project:
          # it doesn't support C++26 reflection or contracts.
          clang-format = pkgs.runCommand "clang-format-${pkgs.llvmPackages_23.clang-tools.version}" { } ''
            mkdir -p $out/bin
            ln -s ${pkgs.llvmPackages_23.clang-tools}/bin/clang-format $out/bin/clang-format
          '';
        in
        {
          default = (pkgs.mkShell.override { stdenv = pkgs.gcc16Stdenv; }) {
            # xmake.lua owns hardening (`-fhardened` in release builds), so
            # builds inside and outside this shell use the same flags. Nix's
            # fortify flags would also warn at -O0, which --werror rejects.
            hardeningDisable = [ "all" ];

            # xmake puts GCC's module mapper files under its temporary
            # directory, which defaults to the shell's own $TMPDIR. A new
            # path on every `nix develop` changes the compile commands and
            # rebuilds everything, so pin it inside the project.
            shellHook = ''
              export XMAKE_TMPDIR="$(git rev-parse --show-toplevel 2>/dev/null || pwd)/.xmake/tmp"
            '';

            nativeBuildInputs = with pkgs; [
              xmake
              pkg-config
              wayland-scanner
              git

              clang-format # the let binding above, not pkgs.clang-format
              stylua
              nixfmt

              gdb

              # dbus-daemon, which tests start as a private bus.
              dbus
            ];

            buildInputs = with pkgs; [
              gtest
              wayland

              # sd-bus, from any of these (xmake's `sd-bus-provider` option);
              # all three so each can be built against.
              systemd
              elogind
              basu
            ];
          };
        }
      );
    };
}
