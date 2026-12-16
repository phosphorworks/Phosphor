# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later

{
  description = "Phosphor, a Wayland compositor with a Qt-free core, Vulkan QRhi renderer, and in-process placement";

  # Shared nixpkgs input with PlasmaZones, Lambent, and Afterglow so all suite
  # apps build against one Qt release.
  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs =
    { self, nixpkgs }:
    let
      inherit (nixpkgs) lib;
      supportedSystems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = f: lib.genAttrs supportedSystems (system: f nixpkgs.legacyPackages.${system});

      # project(Phosphor VERSION x.y.z) in CMakeLists.txt is the single source
      # of the version.
      version =
        let
          m = builtins.match ".*project\\(Phosphor VERSION ([0-9.]+).*" (builtins.readFile ./CMakeLists.txt);
        in
        if m == null then throw "no project(Phosphor VERSION ...) in CMakeLists.txt" else builtins.head m;

      package =
        pkgs:
        pkgs.callPackage ./nix/package.nix {
          inherit version;
          src = self;
        };
    in
    {
      packages = forAllSystems (pkgs: {
        phosphor = package pkgs;
        default = package pkgs;
      });

      # `nix flake check` builds Phosphor and runs its test suite in the
      # sandbox. `nix build` reuses the same derivation so CI builds it once.
      checks = forAllSystems (pkgs: {
        tests = package pkgs;
      });

      devShells = forAllSystems (pkgs: {
        default = pkgs.mkShell {
          inputsFrom = [
            (package pkgs)
            (package pkgs).passthru.phosphorLibs
          ];
          packages = [
            pkgs.ccache
            pkgs.clang-tools
          ];
        };
      });

      formatter = forAllSystems (pkgs: pkgs.nixfmt);
    };
}
