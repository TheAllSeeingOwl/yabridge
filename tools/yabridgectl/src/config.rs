// yabridge: a Wine plugin bridge
// Copyright (C) 2020-2026 Robbert van der Helm
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

//! Utilities for managing yabrigectl's configuration.

use anyhow::{Context, Result, anyhow};
use rayon::prelude::*;
use serde_derive::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet, HashSet};
use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use which::which;
use xdg::BaseDirectories;

use crate::files::{self, SearchResults};

/// The name of the config file, relative to `$XDG_CONFIG_HOME/YABRIDGECTL_PREFIX`.
pub const CONFIG_FILE_NAME: &str = "config.toml";
/// The name of the XDG base directory prefix for yabridgectl, relative to `$XDG_CONFIG_HOME` and
/// `$XDG_DATA_HOME`.
const YABRIDGECTL_PREFIX: &str = "yabridgectl";

/// The name of yabridge's CLAP chainloading library yabridgectl will create copies of.
pub const CLAP_CHAINLOADER_NAME: &str = "libyabridge-chainloader-clap.so";
/// The name of yabridge's VST2 chainloading library yabridgectl will create copies of.
pub const VST2_CHAINLOADER_NAME: &str = "libyabridge-chainloader-vst2.so";
/// The name of yabridge's VST3 chainloading library yabridgectl will create copies of.
pub const VST3_CHAINLOADER_NAME: &str = "libyabridge-chainloader-vst3.so";
/// The name of the script we're going to run to verify that everything's working correctly.
pub const YABRIDGE_HOST_EXE_NAME: &str = "yabridge-host.exe";
/// The name of the XDG base directory prefix for yabridge's own files, relative to
/// `$XDG_CONFIG_HOME` and `$XDG_DATA_HOME`.
const YABRIDGE_PREFIX: &str = "yabridge";

/// The path relative to `$HOME` that CLAP plugins bridged by yabridgectl life in. By putting this
/// in a subdirectory we can easily clean up any orphan files without interfering with other native
/// plugins.
const YABRIDGE_CLAP_HOME: &str = ".clap/yabridge";
/// The path relative to `$HOME` we will set up bridged VST2 plugins in when using the centralized
/// VST2 installation location setting. By putting this in a subdirectory we can easily clean up any
/// orphan files without interfering with other native plugins.
const YABRIDGE_VST2_HOME: &str = ".vst/yabridge";
/// The path relative to `$HOME` that VST3 modules bridged by yabridgectl life in. By putting this
/// in a subdirectory we can easily clean up any orphan files without interfering with other native
/// plugins.
const YABRIDGE_VST3_HOME: &str = ".vst3/yabridge";

/// The configuration used for yabridgectl. This will be serialized to and deserialized from
/// `$XDG_CONFIG_HOME/yabridge/config.toml`.
#[derive(Debug, Default, Deserialize, Serialize)]
#[serde(default)]
pub struct Config {
    /// The path to the directory containing `libyabridge-{chainloader,}-{clap,vst2,vst3}.so`. If not
    /// set, then yabridgectl will look in `/usr/lib` and `$XDG_DATA_HOME/yabridge` since those are
    /// the expected locations for yabridge to be installed in.
    pub yabridge_home: Option<PathBuf>,
    /// Directories to search for Windows VST plugins. These directories can contain VST2 plugin
    /// `.dll` files, VST3 modules (which should be located in `<prefix>/drive_c/Program
    /// Files/Common/VST3`), and CLAP plugins (which should similarly be installed to
    /// `<prefix>/drive_c/Program Files/Common/CLAP`). We're using an ordered set here out of
    /// convenience so we can't get duplicates and the config file is always sorted.
    pub plugin_dirs: BTreeSet<PathBuf>,
    /// Where VST2 plugins are setup. This can be either in `~/.vst/yabridge` or inline with the
    /// plugin's .dll` files.`
    pub vst2_location: Vst2InstallationLocation,
    /// Always skip post-installation setup checks. This can be set temporarily by passing the
    /// `--no-verify` option to `yabridgectl sync`.
    pub no_verify: bool,
    /// Files and directories that should be skipped during the indexing process. If this contains a
    /// directory, then everything under that directory will also be skipped. Like with
    /// `plugin_dirs`, we're using a `BTreeSet` here because it looks nicer in the config file, even
    /// though a hash set would make much more sense.
    pub blacklist: BTreeSet<PathBuf>,
    /// The last known combination of Wine and yabridge versions that would work together properly.
    /// This is mostly to diagnose issues with older Wine versions (such as those in Ubuntu's repos)
    /// early on.
    pub last_known_config: Option<KnownConfig>,
}

/// Determines where VST2 plugins are set up. They can either be set up in `~/.vst/yabridge` by
/// creating `libyabridge-chainloader-vst2.so` copies there and symlinking the Windows VST2 plugin
/// `.dll` files right next to it, or those copies can be made right next to the orignal plugin
/// files.
#[derive(Deserialize, Serialize, Debug, PartialEq, Eq, Clone, Copy)]
#[serde(rename_all = "snake_case")]
#[derive(Default)]
pub enum Vst2InstallationLocation {
    /// Set up the plugins in `~/.vst/yabridge`. The downside of this approach is that you cannot
    /// have multiple plugins with the same name being provided by multiple directories or prefixes.
    /// That might be useful for debugging purposes.
    #[default]
    Centralized,
    /// Create the `.so` files right next to the original VST2 plugins.
    Inline,
}

/// Stores information about a combination of Wine and yabridge that works together properly.
/// Whenever we encounter a new version of Wine or yabridge, we'll check whether `yabridge-host.exe`
/// can run without issues. This is needed because older versions of Wine won't be able to run newer
/// winelibs, and Ubuntu ships with old versions of Wine. To prevent repeating unnecessarily
/// repeating this check we'll keep track of the last combination of Wine and yabridge that would
/// work together properly.
#[derive(Deserialize, Serialize, Debug, PartialEq, Eq)]
pub struct KnownConfig {
    /// The output of `wine --version`, minus the trailing newline.
    pub wine_version: String,
    /// The results from running the contents of `yabridge-host.exe.so` through
    /// [`DefaultHasher`](std::collections::hash_map::DefaultHasher). Hash collisions aren't really
    /// an issue here since we mostly care about the version of Wine.
    ///
    /// This should have been stored as a `u64`, but the TOML library parses all integers as signed
    /// so even though it will be able to serialize all values correctly some values will fail to
    /// parse:
    ///
    /// https://github.com/alexcrichton/toml-rs/issues/256
    pub yabridge_host_hash: i64,
}

/// Paths to all of yabridge's files based on the `yabridge_home` setting. Created by
/// `Config::files`.
#[derive(Debug)]
pub struct YabridgeFiles {
    /// The path to `libyabridge-chainloader-vst2.so` we should use.
    pub vst2_chainloader: PathBuf,
    /// The path to `libyabridge-chainloader-vst3.so` we should use, if yabridge has been compiled
    /// with VST3 support.
    pub vst3_chainloader: Option<PathBuf>,
    /// The path to `libyabridge-chainloader-clap.so` we should use. Yabridge can be configurued
    /// without CLAP support, so this is optional.
    pub clap_chainloader: Option<PathBuf>,
    /// The path to `yabridge-host.exe`. This is the path yabridge will actually use, and it does
    /// not have to be relative to `yabridge_home`.
    pub yabridge_host_exe: Option<PathBuf>,
    /// The actual Winelib binary for `yabridge-host.exe`. Will be hashed to check whether the user
    /// has updated yabridge.
    pub yabridge_host_exe_so: Option<PathBuf>,
}

impl Config {
    /// Try to read the config file, creating a new default file if necessary. This will fail if the
    /// file could not be created or if it could not be parsed.
    pub fn read() -> Result<Config> {
        match yabridgectl_directories()?.find_config_file(CONFIG_FILE_NAME) {
            Some(path) => {
                let toml_str = fs::read_to_string(&path).with_context(|| {
                    format!("Could not read config file at '{}'", path.display())
                })?;
                // An empty file parses as the default configuration, which would silently drop
                // the plugin directories. That is what a crash while writing the file used to
                // leave behind.
                if toml_str.trim().is_empty() {
                    eprintln!(
                        "WARNING: '{}' is empty, so no plugin directories or settings are \
                         configured. If you did not empty it yourself, it may have been cut off \
                         while it was being written.\n",
                        path.display()
                    );
                }

                toml::from_str(&toml_str)
                    .with_context(|| format!("Failed to parse '{}'", path.display()))
            }
            None => {
                let defaults = Config::default();

                // If no existing config file exists, then write a new config file with default
                // values
                defaults.write()?;

                Ok(defaults)
            }
        }
    }

    /// Write the config to disk, creating the file if it does not yet exist.
    pub fn write(&self) -> Result<()> {
        let toml_str = toml::to_string_pretty(&self).context("Could not format TOML")?;
        let config_path = yabridgectl_directories()?
            .place_config_file(CONFIG_FILE_NAME)
            .context("Could not create config file")?;

        write_atomically(&config_path, toml_str.as_bytes())
            .with_context(|| format!("Failed to write config file to '{}'", config_path.display()))
    }

    /// Find all of yabridge's files based on `yabridge_home`. For the binaries we'll search for
    /// them the exact same way as yabridge itself will. Without `yabridge_home`, a copy of yabridge
    /// that is not in any of the usual places is still found when yabridgectl sits in the same
    /// directory as its libraries (as in the release archives) or in a `bin` directory next to
    /// their `lib` directory.
    pub fn files(&self) -> Result<YabridgeFiles> {
        let error = match self.files_in(self.yabridge_home.as_deref()) {
            Ok(files) => return Ok(files),
            Err(error) if self.yabridge_home.is_some() => return Err(error),
            Err(error) => error,
        };

        let executable_directory = env::current_exe()
            .ok()
            .and_then(|executable| executable.parent().map(Path::to_path_buf));
        let candidates: Vec<PathBuf> = executable_directory
            .iter()
            .flat_map(|directory| {
                [
                    Some(directory.clone()),
                    directory.parent().map(|parent| parent.join("lib")),
                ]
            })
            .flatten()
            .collect();
        match candidates
            .iter()
            .find(|directory| directory.join(VST2_CHAINLOADER_NAME).exists())
        {
            Some(directory) => self.files_in(Some(directory)),
            None => Err(anyhow!("{} It is not next to yabridgectl either.", error)),
        }
    }

    fn files_in(&self, yabridge_home: Option<&Path>) -> Result<YabridgeFiles> {
        let xdg_dirs = yabridge_directories()?;

        // First find `libyabridge-chainloader-vst2.so`
        let vst2_chainloader: PathBuf = match yabridge_home {
            Some(directory) => {
                let candidate = directory.join(VST2_CHAINLOADER_NAME);
                if candidate.exists() {
                    candidate
                } else {
                    return Err(anyhow!(
                        "Could not find '{}' in '{}'",
                        VST2_CHAINLOADER_NAME,
                        directory.display()
                    ));
                }
            }
            None => {
                // Search in the system library locations and in `~/.local/share/yabridge` if no
                // path was set explicitely. We'll also search through `/usr/local/lib` just in case
                // but since we advocate against installing yabridge there we won't list this path
                // in the error message when `libyabridge-chainloader-vst2.so` can't be found.
                let system_path = Path::new("/usr/lib");
                let user_path = xdg_dirs.get_data_home();
                let lib_directories = [
                    system_path,
                    // Used on Debian based distros
                    Path::new("/usr/lib/x86_64-linux-gnu"),
                    // Used on Fedora
                    Path::new("/usr/lib64"),
                    Path::new("/usr/local/lib"),
                    Path::new("/usr/local/lib/x86_64-linux-gnu"),
                    Path::new("/usr/local/lib64"),
                    &user_path,
                ];
                let mut candidates = lib_directories
                    .iter()
                    .map(|directory| directory.join(VST2_CHAINLOADER_NAME));
                match candidates.find(|directory| directory.exists()) {
                    Some(candidate) => candidate,
                    _ => {
                        let searched: Vec<String> = lib_directories
                            .iter()
                            .map(|directory| format!("'{}'", directory.display()))
                            .collect();
                        return Err(anyhow!(
                            "Could not find '{}' in any of {}. You can override the default \
                             search path using 'yabridgectl set --path=<path>'.",
                            VST2_CHAINLOADER_NAME,
                            searched.join(", ")
                        ));
                    }
                }
            }
        };

        // Based on that we can check if `libyabridge-chainloader-vst3.so` exists, since yabridge
        // can be compiled without VST3 support
        let vst3_chainloader = Some(vst2_chainloader.with_file_name(VST3_CHAINLOADER_NAME))
            .filter(|path| path.exists());

        // And the same thing for `libyabridge-chainloader-clap.so`
        let clap_chainloader = Some(vst2_chainloader.with_file_name(CLAP_CHAINLOADER_NAME))
            .filter(|path| path.exists());

        // `yabridge-host.exe` should either be in the search path, or it should be in
        // `~/.local/share/yabridge` (which was appended to the `$PATH` at the start of `main()`).
        // `which()` also ensures that the files are executable. Some methods of extracting and
        // copying archive strip the executable bit, in which case they will show up as not found
        // here.
        // yabridge looks for the host next to its own libraries first, and only then in the search
        // path (`find_plugin_host()`). Searching only the search path reported the host as missing,
        // and failed the post-sync check, for a yabridge directory that holds the host as well.
        let yabridge_host_exe = Some(vst2_chainloader.with_file_name(YABRIDGE_HOST_EXE_NAME))
            .filter(|path| path.exists())
            .or_else(|| which(YABRIDGE_HOST_EXE_NAME).ok());
        let yabridge_host_exe_so = yabridge_host_exe
            .as_ref()
            .map(|path| path.with_extension("exe.so"))
            .filter(|path| path.exists());

        Ok(YabridgeFiles {
            vst2_chainloader,
            vst3_chainloader,
            clap_chainloader,
            yabridge_host_exe,
            yabridge_host_exe_so,
        })
    }

    /// Search for VST2, VST3, and CLAP plugins in all of the registered plugins directories.
    pub fn search_directories(&self) -> Result<BTreeMap<&Path, SearchResults>> {
        let blacklist: HashSet<&Path> = self.blacklist.iter().map(|p| p.as_path()).collect();

        self.plugin_dirs
            .par_iter()
            .map(|path| {
                files::index(path, &blacklist)
                    .search()
                    .map(|search_results| (path.as_path(), search_results))
            })
            .collect()
    }
}

/// Fetch the XDG base directories for yabridge's own files, converting any error messages if this
/// somehow fails into a printable string to reduce boiler plate. This is used when searching for
/// `libyabridge-chainloader-{clap,vst2,vst3}.so` when no explicit search path has been set.
pub fn yabridge_directories() -> Result<BaseDirectories> {
    BaseDirectories::with_prefix(YABRIDGE_PREFIX).context("Error while parsing base directories")
}

/// Fetch the XDG base directories used for yabridgectl, converting any error messages if this
/// somehow fails into a printable string to reduce boiler plate.
pub fn yabridgectl_directories() -> Result<BaseDirectories> {
    BaseDirectories::with_prefix(YABRIDGECTL_PREFIX).context("Error while parsing base directories")
}

// TODO: Use `lazy_static` for these things. `$HOME` can technically change at runtime but
//       realistically it won't.

/// Get the path where bridged VST2 plugin files should be placed when using the centralized
/// installation location setting. This is a subdirectory of `~/.vst` so we can easily clean up
/// leftover files without interfering with other native plugins. Unless `$LXVST_PATH` or
/// `$VST_PATH` are set, in which case this is a subdirectory if the first directory from that
/// environment variable.
pub fn yabridge_vst2_home() -> PathBuf {
    let vst2_path = read_path_from_env_var("LXVST_PATH")
        .or_else(|| read_path_from_env_var("VST_PATH"))
        .map(|path| path.join(YABRIDGE_PREFIX));

    // If neither `$LXVST_PATH` nor `$VST_PATH` is not set, we'll fall back to `~/.vst`
    vst2_path.unwrap_or_else(|| home_directory().join(YABRIDGE_VST2_HOME))
}

/// Get the path where VST3 modules bridged by yabridgectl should be placed in. This is a
/// subdirectory of `~/.vst3` so we can easily clean up leftover files without interfering with
/// other native plugins. Unless `$VST3_PATH` is set, in which case this is a subdirectory if the
/// first directory in `$VST3_PATH`.
pub fn yabridge_vst3_home() -> PathBuf {
    let vst3_path = read_path_from_env_var("VST3_PATH").map(|path| path.join(YABRIDGE_PREFIX));

    // If `$VST3_PATH` is not set, then we'll fall back to `~/.vst3`
    vst3_path.unwrap_or_else(|| home_directory().join(YABRIDGE_VST3_HOME))
}

/// Get the path where CLAP modules bridged by yabridgectl should be placed in. This is a
/// subdirectory of `~/.clap` so we can easily clean up leftover files without interfering with
/// other native plugins. Unless `$CLAP_PATH` is set, in which case this is a subdirectory if the
/// first directory in `$CLAP_PATH`.
pub fn yabridge_clap_home() -> PathBuf {
    let clap_path = read_path_from_env_var("CLAP_PATH").map(|path| path.join(YABRIDGE_PREFIX));

    // If `$CLAP_PATH` is not set (which it probably won't be), then we'll fall back to `~/.clap`
    clap_path.unwrap_or_else(|| home_directory().join(YABRIDGE_CLAP_HOME))
}

/// Get the first path from a colon-separated `PATH`-style environment variable. Returns `Nothing`
/// if the resulting path is empty.
fn read_path_from_env_var(var_name: &str) -> Option<PathBuf> {
    // Noone's going to be running yabridgectl on Windows, but this would need to be a semicolon
    // there
    #[cfg(unix)]
    const PATH_SEPARATOR: char = ':';

    let path_var = env::var(var_name).ok()?;
    let first_path = path_var
        .split_once(PATH_SEPARATOR)
        .map(|(first_path, _)| first_path)
        .unwrap_or(&path_var);

    if !first_path.is_empty() {
        Some(PathBuf::from(first_path))
    } else {
        None
    }
}

/// The user's home directory. `$HOME` if it is set, otherwise the home directory from the password
/// database. These functions used to panic when `$HOME` was not set.
fn home_directory() -> PathBuf {
    env::home_dir().unwrap_or_else(|| PathBuf::from("/"))
}

/// Replace `path` with `contents` so that it holds either the old or the new contents, never a part
/// of them. `fs::write()` truncates the file first, so a crash or power loss while writing could
/// leave an empty file behind, which then parsed as the default configuration.
fn write_atomically(path: &Path, contents: &[u8]) -> std::io::Result<()> {
    let mut temporary_name = path.as_os_str().to_owned();
    temporary_name.push(".tmp");
    let temporary_path = PathBuf::from(temporary_name);

    let result = (|| {
        let mut file = fs::File::create(&temporary_path)?;
        std::io::Write::write_all(&mut file, contents)?;
        file.sync_all()?;
        fs::rename(&temporary_path, path)?;
        // The rename itself only lasts once the directory is on disk
        if let Some(directory) = path.parent() {
            fs::File::open(directory)?.sync_all()?;
        }
        Ok(())
    })();
    if result.is_err() {
        let _ = fs::remove_file(&temporary_path);
    }

    result
}

impl YabridgeFiles {
    /// Whether `yabridge-host.exe` was found next to the libraries, where yabridge looks for it
    /// before searching the search path.
    pub fn yabridge_host_exe_is_next_to_libraries(&self) -> bool {
        self.yabridge_host_exe.as_deref()
            == Some(
                self.vst2_chainloader
                    .with_file_name(YABRIDGE_HOST_EXE_NAME)
                    .as_path(),
            )
    }
}
