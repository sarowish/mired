{
  description = "mired: Colour temperature and brightness daemon for Wayland";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

    # The package's copy of beman.execution, which xmake would otherwise
    # clone. Keep the commit the same as in xmake.lua, which refuses any
    # other.
    beman-execution = {
      url = "github:bemanproject/execution/29d5e13492ac3d7a3a8e39976e227cc264da4bdd";
      flake = false;
    };
  };

  outputs =
    {
      self,
      nixpkgs,
      beman-execution,
    }:
    let
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = nixpkgs.lib.genAttrs systems;

      # GCC 16.2 or later (xmake.lua checks), for the package and the
      # development shell alike. Pinned rather than nixpkgs' default, so a
      # nixpkgs update doesn't change the compiler.
      stdenvOf = pkgs: pkgs.gcc16Stdenv;

      # Only clang-format from clang-tools 23, for the development shell and
      # the formatting check alike. The package also ships clangd, which
      # editors would start, and clangd can't read this project: it doesn't
      # support C++26 reflection or contracts.
      clangFormatOf =
        pkgs:
        pkgs.runCommand "clang-format-${pkgs.llvmPackages_23.clang-tools.version}" { } ''
          mkdir -p $out/bin
          ln -s ${pkgs.llvmPackages_23.clang-tools}/bin/clang-format $out/bin/clang-format
        '';
    in
    {
      packages = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
        in
        {
          mired = pkgs.callPackage ./nix/package.nix {
            stdenv = stdenvOf pkgs;
            inherit beman-execution;
            revision = self.rev or self.dirtyRev or null;
          };
          default = self.packages.${system}.mired;
        }
      );

      checks = forAllSystems (
        system:
        import ./nix/checks.nix {
          pkgs = nixpkgs.legacyPackages.${system};
          inherit (self.packages.${system}) mired;
          clang-format = clangFormatOf nixpkgs.legacyPackages.${system};
        }
      );

      devShells = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
        in
        {
          default = (pkgs.mkShell.override { stdenv = stdenvOf pkgs; }) {
            # What the package builds and tests with: xmake, pkg-config,
            # wayland-scanner, libwayland, libsystemd, GoogleTest and
            # dbus-daemon (which tests start as a private bus).
            inputsFrom = [ self.packages.${system}.mired ];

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
              git

              (clangFormatOf pkgs)
              stylua
              nixfmt

              gdb

              # systemd-analyze and systemd-run, which `xmake verify` uses
              # to check the systemd unit.
              (lib.getBin systemd)
            ];

            # The other sd-bus providers, so each can be built against
            # (xmake's `sd-bus-provider` option).
            buildInputs = with pkgs; [
              elogind
              basu
            ];
          };
        }
      );
    };
}
