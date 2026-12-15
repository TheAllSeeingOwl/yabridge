{
  description = "yabridge: Windows VST2, VST3 and CLAP plugins on Linux through Wine, with ARA 2";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system}.extend self.overlays.default;
    in
    {
      # `yabridge` and `yabridgectl` for a NixOS or home-manager configuration.
      # To use another Wine:
      #   yabridge.override { wine = <a Wine package>; }
      # Setting `WINELOADER` at run time works as well.
      overlays.default = final: prev: {
        yabridge = final.callPackage ./nix/yabridge.nix {
          wine = final.wineWow64Packages.yabridge;
        };
        yabridgectl = final.callPackage ./nix/yabridgectl.nix { };
      };

      packages.${system} = {
        inherit (pkgs) yabridge yabridgectl;
        default = pkgs.yabridge;
      };

      checks.${system} = {
        inherit (pkgs) yabridge yabridgectl;
      };

      # Everything both builds need, plus the Rust tools. Meson clones the
      # subprojects from their `.wrap` files on the first configure.
      devShells.${system}.default = pkgs.mkShell {
        inputsFrom = [
          pkgs.yabridge
          pkgs.yabridgectl
        ];
        packages = [
          pkgs.clippy
          pkgs.rustfmt
        ];
      };
    };
}
