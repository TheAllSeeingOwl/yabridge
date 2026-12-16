# yabridge (fork)

This is a fork of [robbert-vdh/yabridge](https://github.com/robbert-vdh/yabridge),
which runs Windows VST2, VST3 and CLAP plugins in Linux plugin hosts through
Wine. It is at version 7.0.0 and is based on upstream's `master` branch. The
last upstream release is 5.1.1.

This README only describes what is different from upstream. Setting up plugins,
yabridgectl, the `yabridge.toml` options and troubleshooting work as described
in the [upstream README](https://github.com/robbert-vdh/yabridge#readme), except
where noted below. Issue and pull request numbers refer to the upstream
repository. Every change is listed in the [changelog](CHANGELOG.md).

## What is better than upstream

### ARA 2

VST3 plugins that use ARA, such as **Melodyne**, **RePitch** and **VocAlign**,
work. This started from upstream pull request #500 and its follow-up patches,
which were merged and then finished here:

- The whole document model, content reading in both directions, audio reading
  through shared memory, archives of any size, and hosts that use ARA 2.3.
- Two ARA plugins in one project, or one plugin in two hosts, no longer share
  the same shared memory.
- Model calls are fast enough for projects with thousands of regions. Measured
  with a test plugin: reading the content of 2,000 notes went from 66 ms to
  0.5 ms, creating 1,000 regions from about 50 to 30 ms, updating 1,000 from
  about 28 to 10 ms, removing 1,000 from 19 ms to under 1 ms, and calls made
  while a plugin shows a modal dialog from 162 to about 10 ms.

### Lower latency and CPU use

- **Audio processing goes through shared memory.** Calls from the host's audio
  thread reach the Wine plugin host through a ring buffer in shared memory, with
  a futex to wake the other side, instead of a Unix domain socket. With a plugin
  that only copies its input, the time yabridge adds to a 64 sample block went
  from about 19 to 11 µs for VST2 and from about 21 to 13 µs for CLAP (median
  over repeated alternating runs), and the rare slow blocks became shorter as
  well. Setting `YABRIDGE_NO_SHM_CHANNEL` goes back to the socket.
- VST2 MIDI no longer costs a round trip of its own before every block. It
  reaches the plugin on its audio thread together with the audio, as it would on
  Windows.
- Audio messages no longer wake the plugin's GUI thread.
- Mouse and keyboard input reaches plugins as soon as it arrives instead of on
  the next 60 Hz tick, and holding a drag costs about a third of the CPU it used
  to.
- Calls that the plugin and the host make back and forth reuse pooled threads
  instead of starting a thread each (#523).
- All MIDI controller assignments of a bus are fetched in one round trip
  (#483).

### Fixes made in this fork

- The mouse pointer is no longer offset in plugin editors until the host window
  is moved, which happened with recent Wine versions in **REAPER** and other
  hosts (#512).
- SysEx messages are no longer thrown away for CLAP plugins, or cut off and
  written past the end of the event buffer for VST2 plugins.
- Saving or loading plugin state larger than 50 MiB no longer takes down the
  Wine plugin host.
- The host no longer crashes when a Wine plugin host dies. yabridge shows a
  notification, and the plugin outputs silence until it is removed.
- Drag-and-drop from plugins no longer keeps going until some window accepts
  the drop.
- The plugin libraries and the Wine plugin host check that they come from the
  same build, instead of silently misreading each other's messages.
- The plugin libraries no longer export about 90 of Asio's symbols, which can
  clash with another copy of Asio in the host. This is the likely cause of every
  VST3 plugin crashing in **Carla** (#409), found by reading the code.
- CLAP calls that a host makes from inside a callback, such as activation and
  state saving, run on the waiting GUI thread. Found by reading the code, it
  fits reports of **REAPER** freezing with audio still running (#364).
- Socket paths are shortened so they fit (#387), the Wine prefix is found along
  the whole symlink chain from the plugin file (#454), and an empty
  `wine --version` result is handled (#495).

### Merged upstream pull requests

These are open in upstream and were merged here:

- **#534**, which also contains #513, #527, #528 and #529: buffers, bus and
  channel counts and strings from the host are checked before use, socket
  errors no longer escape into the host, unloading a plugin can no longer hang
  the host, several races between the audio, GUI and socket threads are fixed,
  hosts that ignore `SIGCHLD` like **Element** work, and REAPER's per-block
  gain reduction query no longer waits for the plugin's GUI thread.
- **#535**: **REAPER** no longer hangs when editors are opened and closed
  quickly.
- **#538**: host calls reach a plugin while it shows a modal dialog or menu.
- **#544**: popup menus in JUCE plugins such as **Superior Drummer 3** no longer
  close right after opening.
- **#532**, **#533**, **#526**: timers run before input, mouse moves are limited
  to one per 16 ms, and editors are repainted after they are shown, resized or
  mapped.
- **#509**: `YABRIDGE_FALLBACK_RT_PRIORITY` sets the priority yabridge's
  realtime threads start at.

### From upstream `master`, not in any upstream release

- Mouse clicks in plugin editors work with **Wine 9.22** and later, through a
  minimal window manager by Rémi Bernon.
- More VST3 functions are called from the GUI thread, which should help plugins
  with modern VSTGUI versions such as **Serum 2**.
- yabridgectl reads `LXVST_PATH`, `VST_PATH` and `VST3_PATH`.

### yabridgectl

- `yabridgectl sync --prune` no longer deletes `.so` files that are not
  yabridge's.
- Scanning is about three times faster and uses a sixth of the memory, since
  only the export table of each plugin is read.
- Plugin files with uppercase extensions or names that are not valid UTF-8 are
  handled, and several situations that made it panic or hang no longer do.
- It refuses its own output directories as plugin directories and skips a Wine
  prefix's `dosdevices` directory while scanning (#369, #466, #420).
- When yabridge's libraries are not in the usual places, it also looks next to
  its own executable.
- The Wine check after a sync runs in a prefix that holds plugins instead of
  creating `~/.wine`, and gives up after two minutes instead of waiting forever.

### Newer dependencies

The VST3 SDK 3.8.1 (now from Steinberg's own MIT licensed repository), the CLAP
1.2.11 headers and Asio 1.38.2. Plugins built against CLAP 1.1 and 1.2 both
work.

### Removed

- **32-bit Windows plugins are not supported.** The 32-bit plugin host, the
  `bitbridge` build option and the `vst3_prefer_32bit` option are gone. Loading
  a 32-bit plugin fails with an error that says so, `yabridgectl sync` skips and
  lists 32-bit plugins, and `yabridgectl status` marks them as not supported.
- The `editor_xembed` and `editor_coordinate_hack` options, which upstream
  `master` removed as well.

## Known gaps

- The shared memory audio channel has been tested with VST2 and CLAP test
  plugins, but not yet with a real VST3 plugin in a host.
- The plugin libraries and the Wine plugin host of a build only work as a pair.
  After upgrading, a plugin group host from the previous version has to exit
  first, which happens once every host that uses it is closed.

## Installing

### Nix flake

This repository is a Nix flake with `yabridge` and `yabridgectl` packages, built
with ARA support, an overlay, and a development shell:

```nix
# flake.nix
inputs.yabridge.url = "github:TheAllSeeingOwl/yabridge";

# a NixOS or home-manager module
nixpkgs.overlays = [ inputs.yabridge.overlays.default ];
environment.systemPackages = [ pkgs.yabridge pkgs.yabridgectl ];
```

The packages are also available as `packages.x86_64-linux.yabridge` and
`packages.x86_64-linux.yabridgectl`. yabridge finds its libraries through
`NIX_PROFILES`, so install both into a profile. The Wine that builds
`yabridge-host.exe`, and that yabridge uses when `WINELOADER` is not set, is
nixpkgs' `wineWow64Packages.yabridge`. To use another one, set `WINELOADER` or
override the package: `pkgs.yabridge.override { wine = ...; }`.

### Building from source

You need [Meson](https://mesonbuild.com), GCC 11 or later, a Wine installation
with `winegcc` and its development headers, and libxcb. The other dependencies
are Meson wraps that are downloaded during the first configure, including the
VST3 SDK (about 250 MB) and, with `-Dara=true`, the ARA SDK.

```shell
meson setup build --buildtype=release --cross-file=cross-wine.conf -Dara=true
ninja -C build
```

yabridgectl is built with `cargo build --release` in `tools/yabridgectl`.

## License

yabridge is written by Robbert van der Helm and contributors, and is licensed
under the GPLv3, see [COPYING](COPYING). This fork keeps that license.
