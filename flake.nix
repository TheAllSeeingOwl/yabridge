{
  description = "yabridge built from this branch with the nixpkgs recipe";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  # The ARA SDK headers, at the revision `subprojects/ara.wrap` pins. The Nix
  # build cannot let meson download them.
  inputs.ara-api = {
    url = "github:Celemony/ARA_API/65ec5c43b943a48cb5446f448a0492db6af8534b";
    flake = false;
  };

  outputs =
    {
      self,
      nixpkgs,
      ara-api,
    }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};
      inherit (pkgs) lib;

      # nixpkgs carries this upstream commit as a patch for 5.1.1. The branch
      # already contains it, so applying it again fails.
      withoutUpstreamedPatches = builtins.filter (
        patch: !(lib.hasSuffix "drop-32-bit-support.patch" (toString patch))
      );

      yabridge = pkgs.yabridge.overrideAttrs (old: {
        version = "${old.version}-fixes";
        src = self;
        patches = withoutUpstreamedPatches old.patches;

        # nixpkgs configures meson with `--buildtype=plain`, which leaves the
        # optimization level to the compiler wrapper's `-O2`. Upstream builds
        # and ships yabridge with `--buildtype=release`, which is `-O3`. The
        # flag is passed on the command line, so a default in `meson.build`
        # would not change it.
        mesonBuildType = "release";

        # ARA support (upstream PR #500) is behind a build option. Its SDK is
        # a meson subproject like the other bundled dependencies, so it is
        # put in place the same way the nixpkgs recipe does it for those.
        postUnpack = (old.postUnpack or "") + ''
          cp -R --no-preserve=mode,ownership ${ara-api} "$sourceRoot/subprojects/ara"
        '';
        postPatch = (old.postPatch or "") + ''
          cp subprojects/packagefiles/ara/* subprojects/ara
        '';
        mesonFlags = (old.mesonFlags or [ ]) ++ [ "-Dara=true" ];
      });

      # The nixpkgs recipe expects the 5.1.1 layout, where yabridgectl had its
      # own Cargo.lock. Since then the lock file moved to a workspace at the
      # repository root, so this builds from the root instead.
      yabridgectl = pkgs.rustPlatform.buildRustPackage {
        pname = "yabridgectl";
        inherit (yabridge) version;

        src = self;
        cargoLock = {
          lockFile = ./Cargo.lock;
          # The `reflink` dependency is pinned to a git revision
          allowBuiltinFetchGit = true;
        };
        buildAndTestSubdir = "tools/yabridgectl";

        patches = [
          "${nixpkgs}/pkgs/by-name/ya/yabridgectl/chainloader-from-nix-profiles.patch"
          "${nixpkgs}/pkgs/by-name/ya/yabridgectl/remove-dependency-verification.patch"
        ];

        nativeBuildInputs = [ pkgs.makeWrapper ];

        postFixup = ''
          wrapProgram "$out/bin/yabridgectl" \
            --prefix PATH : ${lib.makeBinPath [ pkgs.wineWow64Packages.yabridge ]}
        '';

        meta = {
          description = "Utility to set up and update yabridge for several directories at once";
          license = lib.licenses.gpl3Plus;
          platforms = [ system ];
          mainProgram = "yabridgectl";
        };
      };
    in
    {
      packages.${system} = {
        inherit yabridge yabridgectl;
        default = yabridge;
      };
    };
}
