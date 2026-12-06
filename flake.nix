{
  description = "Ptyxis, rebuilt from source with wezterm-like key handling and inline images";

  inputs.nixpkgs.url = "github:nixos/nixpkgs/nixos-unstable";

  outputs =
    { self, nixpkgs }:
    let
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];

      forAllSystems = f: nixpkgs.lib.genAttrs systems (system: f system);

      # The fork keeps its source tree identical to upstream GNOME Ptyxis and
      # carries its own changes as patches applied here, so that pulling a new
      # upstream revision stays a clean fast-forward. See FORK.md.
      commonOverlays = [
        # Upstream Ptyxis main targets libdex 1.3, which is still an alpha and
        # not yet in nixpkgs. Build it from source so the flake is
        # self-contained and does not depend on a bleeding-edge nixpkgs.
        (final: prev: {
          libdex = prev.libdex.overrideAttrs (old: {
            version = "1.3.alpha";
            src = prev.fetchurl {
              url = "https://download.gnome.org/sources/libdex/1.3/libdex-1.3.alpha.tar.xz";
              hash = "sha256-6XTcFtJkUl/gCHhY1lbGdQ/W6AhJ779/daqkuy5Uc1Q=";
            };
            mesonFlags = (old.mesonFlags or [ ]) ++ [ "-Dgdbus=enabled" ];
          });
        })

        # VTE does not implement OSC 52 (clipboard) or inline images, so build
        # it with a patch that adds them and link ptyxis against that VTE.
        (final: prev: {
          vte-gtk4 = prev.vte-gtk4.overrideAttrs (old: {
            patches = (old.patches or [ ]) ++ [ ./nix/vte.patch ];
          });
        })
      ];

      pkgsFor = system: import nixpkgs { inherit system; overlays = commonOverlays; };
    in
    {
      packages = forAllSystems (
        system:
        let
          pkgs = pkgsFor system;
          ptyxis = pkgs.ptyxis.overrideAttrs (old: {
            pname = "ptyxis";
            version = "52.alpha";
            src = self;
            patches = (old.patches or [ ]) ++ [ ./nix/ptyxis.patch ];
            buildInputs = (old.buildInputs or [ ]) ++ [ pkgs.libdex ];
          });
        in
        {
          inherit ptyxis;
          default = ptyxis;
        }
      );

      devShells = forAllSystems (
        system:
        let
          pkgs = pkgsFor system;
        in
        {
          default = pkgs.mkShell {
            inputsFrom = [ self.packages.${system}.ptyxis ];
          };
        }
      );

      formatter = forAllSystems (system: nixpkgs.legacyPackages.${system}.nixfmt-tree);
    };
}
