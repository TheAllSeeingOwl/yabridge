# yabridge (fork)

This is a fork of [robbert-vdh/yabridge](https://github.com/robbert-vdh/yabridge),
which runs Windows VST2, VST3 and CLAP plugins in Linux plugin hosts through
Wine. It is at version 7.0.3 and is based on upstream's `master` branch. The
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
  well. Setting `YABRIDGE_NO_SHM_CHANNEL` goes back to the socket. The side that
  listens on an audio socket reads it and the other side follows. For VST2 and
  CLAP that is the plugin side, so the host's environment decides, also for
  each host sharing a plugin group. For VST3 the Wine plugin host listens, so
  its environment decides: an individually hosted plugin inherits the host's,
  and in a plugin group the environment of the host that started the group host
  counts for every member. Either way, mixed settings work.
- VST2 MIDI no longer costs a round trip of its own before every block. It
  reaches the plugin on its audio thread together with the audio, as it would on
  Windows. MIDI that a plugin sends while it processes comes back with the
  processed block: with a test plugin that sends one event per 64 sample block,
  the median time per block went from 45 to 18 µs.
- Offline rendering no longer hands every block to the Wine GUI thread, and
  offline blocks get flush-to-zero like realtime ones. The bridge overhead per
  512 sample block went from 15 to about 7 µs, plugins in a group no longer
  render one after another, and a test workload that produces denormals went
  from 193 to 109 µs per block. See `offline_processing_on_gui_thread` below for
  plugins that need the old behaviour.
- Calls that the host makes while another call is still in progress reuse a few
  extra connections instead of opening a new one and starting a thread on the
  other side each time: from about 300 to 15 µs per call. This happens whenever
  two host threads talk to the same plugin, or to any instance of the same VST3
  plugin.
- Instances in a plugin group load in about 22 ms instead of 85 to 110 ms after
  the first one, because the Wine version shown in the log is looked up once per
  process.
- Audio threads also set denormals-are-zero, not only flush-to-zero.
- Large plugin states are no longer copied while they are passed on, and the
  buffers they go through no longer grow twice. Against the previous release
  built the same way, saving or loading a 16 MB VST3 state takes about 12 to
  14 ms instead of about 60, 64 MB about 190 and 237 ms instead of 300 and 380,
  and loading a 64 MB CLAP state about 260 instead of 288 ms. This happens on
  the host's GUI thread, for instance at every autosave.
- Loading plugin state copies the data once less: loading 256 MB went from about
  1.25 to 1.1 s.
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
- VST2 plugins that write names or parameter texts longer than 63 characters no
  longer take down the Wine plugin host. The text is cut to fit instead.
- VST2 hosts that ask for a plugin's speaker arrangements get the plugin's
  answer. They used to get success with null pointers.
- VST3 plugins that add points to several output parameters in one block no
  longer write to freed memory once they pass 16 parameters, and asking for a
  parameter's queue twice returns the same queue, as with the VST3 SDK.
- A CLAP host whose stream reports an error while saving state no longer
  crashes. The save is reported as failed.
- A plugin group host no longer crashes when a host that uses VST2 plugins in it
  dies.
- CLAP plugins that call `request_restart()` or `request_process()` from their
  audio thread no longer wait for the host's GUI thread.
- Removing one instance of a VST3 or CLAP plugin while another instance in the
  same Wine plugin host was being set up, activated or given its editor could
  freeze the host for good, when the host's GUI thread was busy at the same
  time. This is most likely in plugin groups shared by several hosts.
- Host callbacks from VST3 and CLAP plugins no longer call the host while
  holding a lock that creating or removing another instance of the same plugin
  needs, which could freeze both.
- VST3 plugins that offer `INoteExpressionPhysicalUIMapping` (mapping MPE
  controllers to note expressions) were never shown to have it, and the mapping
  list lost its contents in both directions.
- A VST3 plugin that asks for a component restart while yabridge fetches its
  parameter list no longer appears to have no parameters.
- VST3 plugins that ask the host whether it supports an interface get the
  host's real answer. yabridge used to send the host the address of the
  interface ID instead of the ID, so the answer was always no.
- Many assertions on data from hosts and plugins, which took the host down in
  release builds, are now checks that fail only the call.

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
- `yabridgectl sync --prune` only removes empty directories inside yabridge's
  own plugin directories, not empty directories above them or in the plugin
  folders.
- A sync no longer deletes and recreates every link to a Windows plugin file
  that already points to the right file, unless `--force` is given.
- A `moduleinfo.json` with an invalid class ID no longer makes it panic.
- `yabridgectl sync --prune` no longer deletes folders inside a VST3 plugin's
  own `Resources` folder whose names end in `.vst3`. It used to follow the
  bridged bundle's link into the Wine prefix.
- A plugin directory that does not exist, for instance on a drive that is not
  mounted, is reported by `sync` and `status`. Its plugins are no longer counted
  as leftovers that `--prune` removes.
- Wine's links from `drive_c/users/<user>` to the home directory (`Desktop`,
  `Downloads`, `Music` and so on) are skipped, so adding a whole prefix no
  longer scans the home directory or sets up plugin files found there.
- `yabridge-host.exe` is found next to the libraries in a custom yabridge
  directory, as yabridge itself finds it, instead of being reported missing and
  failing the sync.
- VST3 bundles whose module is named differently from the bundle are set up.
- The config file is replaced in one step, so a crash while saving it cannot
  leave it empty, and an empty config file is warned about.
- `moduleinfo.json` is only rewritten when it changed, and copies of the
  chainloaders are compared directly instead of by hash, which makes a sync
  with nothing to do about 10 to 20% faster.
- A directory inside, or around, an existing plugin directory is refused,
  since its plugins would be set up twice.
- A config file that cannot be parsed no longer breaks `--help` and
  `--version`, a `.dll` that is not a Windows binary counts as a skipped file
  instead of printing a warning about `winedump`, and an unset `$HOME` no
  longer makes it panic.

### New `yabridge.toml` option

- `offline_processing_on_gui_thread = true` runs `process()` on the Wine GUI
  thread while the host renders offline, as yabridge used to do for every
  plugin. IK Multimedia's **T-RackS 5** hangs during offline rendering without
  it. It costs a thread hop per block and makes the plugins in a group render
  one after another, so it is best set only for the plugins that need it.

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

- The shared memory audio channel has been tested with VST2, VST3 and CLAP test
  plugins and test hosts, but not yet with a real VST3 plugin in a host.
- The plugin libraries and the Wine plugin host only work together when they
  speak the same protocol version. When that changes, a plugin group host from
  the previous version has to exit first, which happens once every host that
  uses it is closed. 7.0.1 to 7.0.4 speak the same protocol: an older group
  host that is still running keeps serving newer plugins, without the Wine
  plugin host side of the newer fixes, until it exits.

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
