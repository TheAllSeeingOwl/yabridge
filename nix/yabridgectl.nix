# yabridgectl from this repository, with the same version as yabridge.
{
  lib,
  rustPlatform,
  makeWrapper,
  yabridge,
}:

rustPlatform.buildRustPackage {
  pname = "yabridgectl";
  inherit (yabridge) version;

  # The Cargo workspace is at the repository root
  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions [
      ../Cargo.toml
      ../Cargo.lock
      ../tools/yabridgectl
    ];
  };
  cargoLock.lockFile = ../Cargo.lock;
  buildAndTestSubdir = "tools/yabridgectl";

  # From nixpkgs: look for yabridge's libraries through `NIX_PROFILES`, and
  # skip the post-sync Wine and libdbus checks, since yabridge hard codes both
  patches = [
    ./patches/chainloader-from-nix-profiles.patch
    ./patches/remove-dependency-verification.patch
  ];

  nativeBuildInputs = [ makeWrapper ];

  # For `winedump`, which reads the exports of plugins `goblin` cannot parse
  postFixup = ''
    wrapProgram "$out/bin/yabridgectl" \
      --prefix PATH : ${lib.makeBinPath [ yabridge.wine ]}
  '';

  meta = {
    description = "Set up and update yabridge for several plugin directories at once";
    homepage = "https://github.com/robbert-vdh/yabridge";
    license = lib.licenses.gpl3Plus;
    platforms = [ "x86_64-linux" ];
    mainProgram = "yabridgectl";
  };
}
