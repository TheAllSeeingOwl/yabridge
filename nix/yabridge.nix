# yabridge from this repository. Based on the nixpkgs recipe, but with the
# version from `meson.build`, the dependencies at the revisions the `.wrap`
# files pin, and ARA support.
{
  lib,
  stdenv,
  fetchFromGitHub,
  replaceVars,
  dbus,
  meson,
  ninja,
  pkg-config,
  libxcb,
  # The Wine that builds `yabridge-host.exe` and that yabridge falls back to
  # when `WINELOADER` is not set. Passed in explicitly, since `pkgs.wine` is a
  # different Wine.
  wine,
  # ARA 2 support for VST3 plugins (Melodyne, RePitch, VocAlign and others)
  withAra ? true,
}:

let
  # The meson subprojects, at the revisions in `subprojects/*.wrap`. The Nix
  # build cannot let meson clone them.
  asio = fetchFromGitHub {
    owner = "chriskohlhoff";
    repo = "asio";
    rev = "8806a6803cde7054c3049d3666d3ec36786568c5"; # 1.38.2
    hash = "sha256-ZPPdADK+ivwAk0gqBzyFjpRsMoZyGCq/qiKN8rMrHUk=";
  };
  bitsery = fetchFromGitHub {
    owner = "fraillt";
    repo = "bitsery";
    rev = "d1a47e06e2104b195a19c73b61f1d5c1dceaa228"; # 5.2.3
    hash = "sha256-rmfcIYCrANycFuLtibQ5wOPwpMVhpTMpdGsUfpR3YsM=";
  };
  clap = fetchFromGitHub {
    owner = "free-audio";
    repo = "clap";
    rev = "e0657772aac32bb40ab383d9bc2e342ee77aab6a"; # 1.2.11
    hash = "sha256-4XiVsPBRBphUtHA6CGmUcut7x0L9f2uLDtdQpbXGUNg=";
  };
  function2 = fetchFromGitHub {
    owner = "Naios";
    repo = "function2";
    rev = "9e303865d14f1204f09379e37bbeb30c4375139a"; # 4.2.3
    hash = "sha256-+fzntJn1fRifOgJhh5yiv+sWR9pyaeeEi2c1+lqX3X8=";
  };
  ghc_filesystem = fetchFromGitHub {
    owner = "gulrak";
    repo = "filesystem";
    rev = "8a2edd6d92ed820521d42c94d179462bf06b5ed3"; # 1.5.14
    hash = "sha256-XZ0IxyNIAs2tegktOGQevkLPbWHam/AOFT+M6wAWPFg=";
  };
  tomlplusplus = fetchFromGitHub {
    owner = "marzer";
    repo = "tomlplusplus";
    rev = "30172438cee64926dc41fdd9c11fb3ba5b2ba9de"; # 3.4.0
    hash = "sha256-h5tbO0Rv2tZezY58yUbyRVpsfRjY3i+5TPkkxr6La8M=";
  };
  # The VST3 SDK 3.8.1 (tag v3.8.1_build_84) without the submodules yabridge
  # does not use (VSTGUI, documentation, tutorials, CMake modules); the three
  # it does use are at the commits that tag pins
  vst3-sdk = fetchFromGitHub {
    owner = "steinbergmedia";
    repo = "vst3sdk";
    rev = "3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96";
    hash = "sha256-T6bT9AQBINafBdXNPGMQe0FBTQqRa8H1LWNKmdopNFM=";
  };
  vst3-base = fetchFromGitHub {
    owner = "steinbergmedia";
    repo = "vst3_base";
    rev = "fcf9da0bd27a16f7f03773a3a39822f28f5c8477";
    hash = "sha256-yLb94fx1YdM2v4F6tTkkXvyopKHosj4Fblm7q1/OlQc=";
  };
  vst3-pluginterfaces = fetchFromGitHub {
    owner = "steinbergmedia";
    repo = "vst3_pluginterfaces";
    rev = "4f547e8e102b47de4a8b8aaf343c73b700786372";
    hash = "sha256-Ey9+zHhsVuj9bqmBqCOQ/Ls6uwYcOzfgxxWefZJHIm0=";
  };
  vst3-public-sdk = fetchFromGitHub {
    owner = "steinbergmedia";
    repo = "vst3_public_sdk";
    rev = "586dc5e6c8012c3e4b01c79389375cbe96bdb1da";
    hash = "sha256-2ma79LNOMBu98EHT++eqbOR9fjaWrQnVm0qwAEs3XL4=";
  };
  ara = fetchFromGitHub {
    owner = "Celemony";
    repo = "ARA_API";
    rev = "65ec5c43b943a48cb5446f448a0492db6af8534b";
    hash = "sha256-oyKfVUMHB4GVqbZi8YblhgQfrfmVKQJ4LeffON793ns=";
  };

  version =
    let
      lines = lib.splitString "\n" (builtins.readFile ../meson.build);
      matches = map (builtins.match "  version : '([^']+)',") lines;
    in
    lib.head (lib.findFirst (match: match != null) (throw "No version in meson.build") matches);
in
stdenv.mkDerivation {
  pname = "yabridge";
  inherit version;

  # Only what the meson build reads, so changes to yabridgectl, the
  # documentation or the Nix files do not rebuild this
  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions [
      ../meson.build
      ../meson_options.txt
      ../cross-wine.conf
      ../src
      ../subprojects
      # Patches the VST3 SDK during configuration
      ../tools/patch-vst3-sdk.sh
      ../tools/vst3-sdk-patches
    ];
  };

  postUnpack = ''
    (
      cd "$sourceRoot/subprojects"
      cp -R --no-preserve=mode,ownership ${asio} asio
      cp -R --no-preserve=mode,ownership ${bitsery} bitsery
      cp -R --no-preserve=mode,ownership ${clap} clap
      cp -R --no-preserve=mode,ownership ${function2} function2
      cp -R --no-preserve=mode,ownership ${ghc_filesystem} ghc_filesystem
      cp -R --no-preserve=mode,ownership ${tomlplusplus} tomlplusplus
      cp -R --no-preserve=mode,ownership ${vst3-sdk} vst3
      rm -rf vst3/base vst3/pluginterfaces vst3/public.sdk
      cp -R --no-preserve=mode,ownership ${vst3-base} vst3/base
      cp -R --no-preserve=mode,ownership ${vst3-pluginterfaces} vst3/pluginterfaces
      cp -R --no-preserve=mode,ownership ${vst3-public-sdk} vst3/public.sdk
      ${lib.optionalString withAra "cp -R --no-preserve=mode,ownership ${ara} ara"}
    )
  '';

  # From nixpkgs: hard code libdbus and Wine, and look for the yabridge
  # libraries through `NIX_PROFILES` instead of the FHS library directories
  patches = [
    (replaceVars ./patches/hardcode-dependencies.patch {
      libdbus = dbus.lib;
      inherit wine;
    })
    ./patches/libyabridge-from-nix-profiles.patch
  ];

  postPatch = ''
    patchShebangs .
    (
      cd subprojects
      cp packagefiles/asio/* asio
      cp packagefiles/bitsery/* bitsery
      cp packagefiles/clap/* clap
      cp packagefiles/function2/* function2
      cp packagefiles/ghc_filesystem/* ghc_filesystem
      cp packagefiles/vst3/* vst3
      ${lib.optionalString withAra "cp packagefiles/ara/* ara"}
    )
  '';

  nativeBuildInputs = [
    meson
    ninja
    pkg-config
    wine
  ];

  buildInputs = [
    libxcb
    dbus
  ];

  # Upstream builds its releases with `--buildtype=release`, which is `-O3`.
  # Without this the build would use nixpkgs' `plain` build type and the
  # compiler wrapper's `-O2`.
  mesonBuildType = "release";

  mesonFlags = [
    "--cross-file"
    "cross-wine.conf"
    "-Dbitbridge=false"
    # Requires CMake and is unnecessary
    "-Dtomlplusplus:generate_cmake_config=false"
    (lib.mesonBool "ara" withAra)
  ];

  installPhase = ''
    runHook preInstall
    mkdir -p "$out/bin" "$out/lib"
    cp yabridge-host.exe{,.so} "$out/bin"
    cp libyabridge{,-chainloader}-{vst2,vst3,clap}.so "$out/lib"
    runHook postInstall
  '';

  # The scripts winegcc generates use `wine` from the search path unless
  # `WINELOADER` is set. This makes that fallback the Wine yabridge was built
  # with; `WINELOADER` still overrides it.
  postFixup = ''
    for exe in "$out"/bin/*.exe; do
      substituteInPlace "$exe" \
        --replace-fail 'WINELOADER="wine"' 'WINELOADER="${wine}/bin/wine"'
    done
  '';

  passthru = { inherit wine; };

  meta = {
    description = "Use Windows VST2, VST3 and CLAP plugins on Linux, with ARA 2 support";
    homepage = "https://github.com/robbert-vdh/yabridge";
    license = lib.licenses.gpl3Plus;
    platforms = [ "x86_64-linux" ];
  };
}
