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

//! Helper utilities and wrappers around filesystem functions for use with anyhow.

use anyhow::{Context, Result, anyhow};
use colored::Colorize;
use is_executable::IsExecutable;
use std::collections::hash_map::DefaultHasher;
use std::env;
use std::fs;
use std::hash::Hasher;
use std::io::{BufRead, BufReader, Read, Seek, SeekFrom};
use std::os::unix::fs as unix_fs;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, ExitStatus, Stdio};
use std::time::{Duration, Instant};

use crate::config::{self, Config, KnownConfig, YABRIDGE_HOST_32_EXE_NAME, YABRIDGE_HOST_EXE_NAME};
use crate::files::{LibArchitecture, NativeFile};

/// (Part of) the expected output when running `yabridge-host.exe`. Used to verify that everything's
/// working correctly. We'll only match this prefix so we can modify the exact output at a later
/// moment without causing issues.
const YABRIDGE_HOST_EXPECTED_OUTPUT_PREFIX: &str = "Usage: yabridge-";

const LIBDBUS_NAME: &str = "libdbus-1.so.3";
const LIBDBUS_FALLBACK_NAME: &str = "libdbus-1.so";

/// Wrapper around [`reflink_copy::reflink_or_copy()`](reflink_copy::reflink_or_copy) with a human readable
/// error message.
pub fn copy_or_reflink<P: AsRef<Path>, Q: AsRef<Path>>(from: P, to: Q) -> Result<Option<u64>> {
    reflink_copy::reflink_or_copy(&from, &to).with_context(|| {
        format!(
            "Error reflinking '{}' to '{}'",
            from.as_ref().display(),
            to.as_ref().display()
        )
    })
}

/// Wrapper around [`std::fs::create_dir_all()`](std::fs::create_dir_all) with a human readable
/// error message.
pub fn create_dir_all<P: AsRef<Path>>(path: P) -> Result<()> {
    fs::create_dir_all(&path).with_context(|| {
        format!(
            "Error creating directories for '{}'",
            path.as_ref().display(),
        )
    })
}

/// Wrapper around [`std::fs::read()`](std::fs::read) with a human readable error message.
pub fn read<P: AsRef<Path>>(path: P) -> Result<Vec<u8>> {
    fs::read(&path).with_context(|| format!("Could not read file '{}'", path.as_ref().display()))
}

/// Wrapper around [`std::fs::read_to_string()`](std::fs::read_to_string) with a human readable
/// error message.
pub fn read_to_string<P: AsRef<Path>>(path: P) -> Result<String> {
    fs::read_to_string(&path)
        .with_context(|| format!("Could not read file '{}'", path.as_ref().display()))
}

/// Wrapper around [`std::fs::remove_dir_all()`](std::fs::remove_dir_all) with a human readable
/// error message.
pub fn remove_dir_all<P: AsRef<Path>>(path: P) -> Result<()> {
    fs::remove_dir_all(&path)
        .with_context(|| format!("Could not remove directory '{}'", path.as_ref().display()))
}

/// Wrapper around [`std::fs::remove_file()`](std::fs::remove_file) with a human readable error
/// message.
pub fn remove_file<P: AsRef<Path>>(path: P) -> Result<()> {
    fs::remove_file(&path)
        .with_context(|| format!("Could not remove '{}'", path.as_ref().display()))
}

/// Wrapper around [`std::os::unix::fs::symlink()`](std::os::unix::fs::symlink) with a human
/// readable error message.
pub fn symlink<P: AsRef<Path>, Q: AsRef<Path>>(src: P, dst: Q) -> Result<()> {
    unix_fs::symlink(&src, &dst).with_context(|| {
        format!(
            "Error symlinking '{}' to '{}'",
            src.as_ref().display(),
            dst.as_ref().display()
        )
    })
}

/// Wrapper around [`std::fs::write()`](std::fs::write) with a human readable error message.
pub fn write<P: AsRef<Path>, C: AsRef<[u8]>>(path: P, contents: C) -> Result<()> {
    fs::write(&path, contents)
        .with_context(|| format!("Could write to '{}'", path.as_ref().display()))
}

/// Get the architecture of the ELF file at `path`. This detection is a bit naive, but we'd rather
/// not depend on `libmagic` or `libreadelf` just for this, since encountering a 32-bit yabridge
/// library is going to be incredibly rare.
///
/// This is based on this file header specification:
/// https://en.wikipedia.org/wiki/Executable_and_Linkable_Format#File_header
pub fn get_elf_architecture(path: &Path) -> Result<LibArchitecture> {
    // We'll assume `path` points to an ELF file and immediately skip to the good stuff
    let mut file = fs::File::open(path)?;

    // I doubt yabridge will ever run on a Big-Endian machine until audio production on Windows on
    // ARM also becomes big, but we still need to account for this
    let little_endian = {
        let mut endianness_bytes = [0u8; 1];
        file.seek(SeekFrom::Start(0x05))?; // e_ident[EI_DATA], 1 byte
        file.read_exact(&mut endianness_bytes)?;
        endianness_bytes[0] == 1
    };

    let mut machine_arch_bytes = [0u8; 2];
    file.seek(SeekFrom::Start(0x12))?; // e_machine, 2 bytes
    file.read_exact(&mut machine_arch_bytes)?;

    let machine_arch = if little_endian {
        u16::from_le_bytes(machine_arch_bytes)
    } else {
        u16::from_be_bytes(machine_arch_bytes)
    };
    match machine_arch {
        0x03 => Ok(LibArchitecture::Lib32), // x86
        0x3E => Ok(LibArchitecture::Lib64), // AMD x86-64
        _ => Err(anyhow!(
            "'{}' is not a recognized ELF machine ISA",
            machine_arch
        )),
    }
}

/// Check whether a `.so` file is one of yabridge's own libraries: a copy of a chainloader or of an
/// older `libyabridge`, or a symlink to one. Leftover files are only ever removed when this returns
/// true. A plugin directory can also contain native Linux plugins and other libraries, and those
/// must never be touched.
pub fn is_yabridge_library(path: &Path) -> bool {
    // Every yabridge library exports `yabridge_version`, and the versions from before that symbol
    // existed contain the name of the host binary they spawn
    const MARKERS: [&[u8]; 2] = [b"yabridge_version", b"yabridge-host"];
    const ELF_MAGIC: &[u8] = b"\x7fELF";

    // A symlink to a library that has since been removed can no longer be read, but its target
    // still tells us what it was
    if let Ok(target) = fs::read_link(path)
        && target
            .file_name()
            .and_then(|name| name.to_str())
            .is_some_and(|name| name.starts_with("libyabridge"))
    {
        return true;
    }

    match fs::read(path) {
        Ok(bytes) => {
            bytes.starts_with(ELF_MAGIC)
                && MARKERS
                    .iter()
                    .any(|marker| bytes.windows(marker.len()).any(|window| window == *marker))
        }
        Err(_) => false,
    }
}

/// Get the type of a file, if it exists.
pub fn get_file_type(path: PathBuf) -> Option<NativeFile> {
    match path.symlink_metadata() {
        Ok(metadata) if metadata.file_type().is_symlink() => Some(NativeFile::Symlink(path)),
        Ok(metadata) if metadata.file_type().is_dir() => Some(NativeFile::Directory(path)),
        Ok(_) => Some(NativeFile::Regular(path)),
        Err(_) => None,
    }
}

/// The Wine prefix that holds the plugins in `plugin_dirs`, found the same way yabridge finds a
/// plugin's prefix: the closest parent directory with a `dosdevices` directory in it. With plugins
/// in several prefixes this is the first one found. Without any, this is `$WINEPREFIX`, or
/// `~/.wine` if that is not set either. Returns `None` if `$HOME` is not set and nothing else
/// applies.
pub fn plugin_wine_prefix(plugin_dirs: &[PathBuf]) -> Option<PathBuf> {
    plugin_dirs
        .iter()
        .find_map(|directory| {
            directory
                .ancestors()
                .find(|ancestor| ancestor.join("dosdevices").is_dir())
                .map(Path::to_path_buf)
        })
        .or_else(|| env::var_os("WINEPREFIX").map(PathBuf::from))
        .or_else(|| env::var_os("HOME").map(|home| PathBuf::from(home).join(".wine")))
}

/// Whether a Wine prefix was created with `WINEARCH=win32`, read from its `system.reg`. A prefix
/// that does not exist yet will be 64-bit.
pub fn get_wine_prefix_arch(prefix: &Path) -> LibArchitecture {
    let wine_system_reg = match fs::File::open(prefix.join("system.reg")) {
        Ok(file) => file,
        _ => return LibArchitecture::Lib64,
    };

    for line in BufReader::new(wine_system_reg)
        .lines()
        .map_while(Result::ok)
    {
        match line.as_str() {
            "#arch=win32" => return LibArchitecture::Lib32,
            "#arch=win64" => break,
            _ => (),
        };
    }

    LibArchitecture::Lib64
}

/// Run a command with its standard input and output closed and wait for it to exit, for at most
/// `timeout`. Returns its standard error output, or `None` if it was killed for taking too long.
/// Wine can leave a `wineserver` behind that keeps the error output open after the command itself
/// exited, so the output is only waited for until the deadline as well.
fn stderr_with_timeout(command: &mut Command, timeout: Duration) -> std::io::Result<Option<Vec<u8>>> {
    let mut child = command
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::piped())
        .spawn()?;
    let deadline = Instant::now() + timeout;

    let (sender, receiver) = std::sync::mpsc::channel();
    if let Some(mut stderr) = child.stderr.take() {
        std::thread::spawn(move || {
            let mut output = Vec::new();
            let _ = stderr.read_to_end(&mut output);
            let _ = sender.send(output);
        });
    }

    loop {
        if child.try_wait()?.is_some() {
            break;
        }

        if Instant::now() >= deadline {
            // The process may have exited in the meantime, in which case these fail harmlessly
            let _ = child.kill();
            let _ = child.wait();

            return Ok(None);
        }

        std::thread::sleep(Duration::from_millis(10));
    }

    Ok(Some(
        receiver
            .recv_timeout(deadline.saturating_duration_since(Instant::now()))
            .unwrap_or_default(),
    ))
}

/// Hash the conetnts of a file as an `i64` using Rust's built in hasher. Collisions are not a big
/// issue in our situation so we can get away with this.
///
/// # Note
///
/// We convert the hash to an i64 because the TOML library can't deserialize large u64 values since
/// it uses i64s internally.
pub fn hash_file(file: &Path) -> Result<i64> {
    let mut hasher = DefaultHasher::new();
    hasher.write(
        &fs::read(file)
            .with_context(|| format!("Could not read contents of '{}'", file.display()))?,
    );

    Ok(hasher.finish() as i64)
}

/// Resolve symlinks in a path, like the `realpath` coreutil, but don't throw any errors of `path`
/// does not exist, unlike the `realpath` libc function.
///
/// This is used to resolve symlinked directories in the syncing process so the plugin counts are
/// correct even when one plugin directory contains a symlink to another plugin directory.
pub fn normalize_path(path: &Path) -> PathBuf {
    for prefix in path.ancestors() {
        // If part of `path`s prefix exists, then we'll try to resolve symlinks there
        if let Ok(normalized_prefix) = fs::canonicalize(prefix) {
            return normalized_prefix.join(path.strip_prefix(prefix).unwrap());
        }
    }

    path.to_owned()
}

/// Run a command and wait for it to exit, for at most `timeout`. If it takes longer then the process
/// is killed and `None` is returned.
fn status_with_timeout(
    command: &mut Command,
    timeout: Duration,
) -> std::io::Result<Option<ExitStatus>> {
    let mut child = command.spawn()?;
    let deadline = Instant::now() + timeout;
    loop {
        if let Some(status) = child.try_wait()? {
            return Ok(Some(status));
        }

        if Instant::now() >= deadline {
            // The process may have exited in the meantime, in which case these fail harmlessly
            let _ = child.kill();
            let _ = child.wait();

            return Ok(None);
        }

        std::thread::sleep(Duration::from_millis(10));
    }
}

/// Verify that `yabridge-host.exe` can be found when yabridge is run in a host launched from the
/// GUI. We do this by launching a login shell, appending `~/.local/share/yabridge` to the login
/// shell's search path since that's what yabridge also does, and then making the the file can be
/// found. Returns `true` if it can be found, or if we the login shell is set to an unknown shell.
/// In the last case we'll just print a warning since we don't know how to invoke the shell as a
/// login shell. This is needed when using copies to ensure that yabridge can find the host binaries
/// when the VST host is launched from the desktop enviornment.
///
/// This is a bit messy, and with yabridge 2.1 automatically searching in `~/.local/share/yabridge`
/// it's probably not really needed anymore, but it could still be useful in some edge case
/// scenarios.
pub fn verify_path_setup() -> Result<bool> {
    /// How long the login shell gets to start up and look for the host binary.
    const LOGIN_SHELL_TIMEOUT: Duration = Duration::from_secs(10);

    // First we'll check `~/.local/share/yabridge`, since that's a special location where yabridge
    // will always search
    let xdg_data_yabridge = config::yabridge_directories().map(|dirs| dirs.get_data_home());
    let xdg_yabridge_host_exe_path =
        xdg_data_yabridge.map(|data_home| data_home.join(YABRIDGE_HOST_EXE_NAME));
    match xdg_yabridge_host_exe_path {
        Ok(path) if path.is_executable() => return Ok(true),
        // If the file does exist but is not executable, it's almost certainly a mistake. This has
        // happened once or twice before. Some archive extraction programs seem to strip the
        // executable bits.
        Ok(path) if path.exists() => {
            eprintln!(
                "\n{}",
                wrap(&format!(
                    "WARNING: '{}' exists but is not executable. Something probably went wrong \
                     when extracting yabridge's files.",
                    path.display().to_string().bright_white(),
                ))
            );

            return Ok(false);
        }
        _ => (),
    }

    // Then we'll check the login shell, since DAWs launched from the GUI will have the same
    // environment. This check is mostly vestigial since people really shouldn't be installing
    // yabridge to random locations anymore.
    match env::var("SHELL") {
        Ok(shell_path) => {
            // `$SHELL` will often contain a full path, but it doesn't have to
            let shell = Path::new(&shell_path)
                .file_name()
                .and_then(|os_str| os_str.to_str())
                .unwrap_or(shell_path.as_str());

            // We're using the `-l` flag present in most shells to start a login shell, but some
            // shells don't have this option. According the Bash's man page, another method some
            // shells use to determine that they're being run as a login shell is by checking that
            // `argv[0]` starts with a hyphen, so we'll also do that.
            let mut command = Command::new(&shell_path);
            command.arg0(format!("-{}", shell_path));

            let command = match shell {
                // All of these shells support the `-l` flag to start a login shell and have a
                // POSIX-compatible `command` builtin
                "ash" | "bash" | "csh" | "ksh" | "dash" | "fish" | "ion" | "sh" | "tcsh"
                | "zsh" => command
                    .arg("-l")
                    .arg("-c")
                    .arg(format!("command -v {}", YABRIDGE_HOST_EXE_NAME)),
                // These shells either have their own implementation of `which` and don't support
                // `command`, or they don't have a seperate login shell flag
                "elvish" | "oil" => command
                    .arg("-c")
                    .arg(format!("command -v {}", YABRIDGE_HOST_EXE_NAME)),
                // xonsh's which implementation is broken as of writing this, so I left it out
                "pwsh" => command
                    .arg("-l")
                    .arg("-c")
                    .arg(format!("which {}", YABRIDGE_HOST_EXE_NAME)),
                "nu" => command
                    .arg("-c")
                    .arg(format!("which {}", YABRIDGE_HOST_EXE_NAME)),
                shell => {
                    eprintln!(
                        "\n{}",
                        wrap(&format!(
                            "WARNING: Yabridgectl does not know how to handle your login shell \
                             '{}', skipping the PATH environment variable check. Feel free to open a \
                             feature request in order to get yabridgectl to support your shell.\n\
                             \n\
                             https://github.com/robbert-vdh/yabridge/issues",
                            shell.bright_white(),
                        ))
                    );
                    return Ok(true);
                }
            };

            // For the login shell we want to a clean environment, but we still have to set `$HOME`
            // or else most shells won't know which profile to load
            command
                .env_clear()
                .env("HOME", env::var("HOME").unwrap_or_default());

            // The shell runs its startup files for this. Those must not be able to wait for input
            // on our terminal, and if they hang then this check is skipped.
            command
                .stdin(Stdio::null())
                .stdout(Stdio::null())
                .stderr(Stdio::null());
            let status = match status_with_timeout(command, LOGIN_SHELL_TIMEOUT) {
                Ok(Some(status)) => Ok(status),
                Ok(None) => {
                    eprintln!(
                        "\n{}",
                        wrap(&format!(
                            "WARNING: Your login shell '{}' did not finish within {} seconds, \
                             skipping the PATH environment variable check.",
                            shell.bright_white(),
                            LOGIN_SHELL_TIMEOUT.as_secs(),
                        ))
                    );

                    return Ok(true);
                }
                Err(err) => Err(err),
            };

            match status {
                Ok(status) if status.success() => Ok(true),
                Ok(_) => {
                    eprintln!(
                        "\n{}",
                        wrap(&format!(
                            "Warning: '{}' is not present in either '{}' your login shell's \
                             search path. You may not have extracted yabridge's files to the correct location. \
                             See the readme's usage section for more details. Rerun this command to verify \
                             that the variable has been set correctly.\n\
                             \n\
                             https://github.com/robbert-vdh/yabridge#usage",
                            "yabridge-host.exe".bright_white(),
                            // We could grab the actual `$XDG_DATA_HOME` location here but most
                            // people will not have set that environment variable and this looks a
                            // bit clearer
                            "~/.local/share/yabridge".bright_white(),
                        ))
                    );

                    Ok(false)
                }
                Err(err) => {
                    eprintln!(
                        "\n{}",
                        wrap(&format!(
                            "Warning: could not run {} as a login shell, skipping the PATH setup \
                             check: {}",
                            shell.bright_white(),
                            err
                        ))
                    );

                    Ok(true)
                }
            }
        }
        Err(_) => {
            eprintln!("\nWarning: Could not determine login shell, skipping the PATH setup check");

            Ok(true)
        }
    }
}

/// Verify that the installed versions of Wine and yabridge will work together properly. This check
/// is only performed once per combination of Wine and yabridge, and we'll update the config with
/// the versions we just tested if the check succeeds. Will return `Err` values if either Wine or
/// `yabridge-host.exe` can't be run.
pub fn verify_wine_setup(config: &mut Config) -> Result<()> {
    // These winelib scripts respect `$WINELOADER`, so we'll do the same thing
    let wine_binary = env::var("WINELOADER").unwrap_or_else(|_| String::from("wine"));
    let wine_version_output = Command::new(&wine_binary)
        .arg("--version")
        // NOTE: This mimics the setup used in `PluginInfo::create_host_env()`. The X11 window
        //       embedding will break when future Wine versions start defaulting to a native Wayland
        //       driver, so we'll prevent that from happening.
        .env_remove("WAYLAND_DISPLAY")
        .output()
        .with_context(|| {
            format!(
                "Could not run '{}', make sure Wine is installed",
                wine_binary
            )
        })?
        .stdout;
    // Strip the trailing newline just to make the config file a bit neater
    let mut wine_version = String::from_utf8_lossy(&wine_version_output).into_owned();
    wine_version.pop().with_context(|| {
        format!(
            "Running '{} --version' resulted in empty output",
            wine_binary
        )
    })?;

    let files = config
        .files()
        .context(format!("Could not find '{}'", YABRIDGE_HOST_EXE_NAME))?;

    // Hash the contents of `yabridge-host.exe.so` since `yabridge-host.exe` is only a Wine
    // generated shell script. If somehow only the 32-bit verison is installed, we'll just hash that
    // one.
    let yabridge_host_hash = hash_file(
        &files
            .yabridge_host_exe_so
            .or(files.yabridge_host_32_exe_so)
            .with_context(|| format!("Could not locate '{}.so'", YABRIDGE_HOST_EXE_NAME))?,
    )?;

    // Since these checks can take over a second if wineserver isn't already running we'll only
    // perform them when something has changed
    let current_config = KnownConfig {
        wine_version: wine_version.clone(),
        yabridge_host_hash,
    };
    if config.last_known_config.as_ref() == Some(&current_config) {
        return Ok(());
    }

    // The check runs in a prefix that holds plugins, since running it creates or updates the prefix
    // it runs in. Running it in `~/.wine` used to create that prefix even when every plugin lives in
    // another one. If that prefix was created with `WINEARCH=win32`, only the 32-bit
    // `yabridge-host.exe` can run in it.
    let plugin_dirs: Vec<PathBuf> = config.plugin_dirs.iter().cloned().collect();
    let prefix = plugin_wine_prefix(&plugin_dirs);
    let prefix_arch = prefix
        .as_deref()
        .map_or(LibArchitecture::Lib64, get_wine_prefix_arch);
    let host_binary_path = match prefix_arch {
        LibArchitecture::Lib32 => files
            .yabridge_host_32_exe
            .with_context(|| format!("Could not find '{}'", YABRIDGE_HOST_32_EXE_NAME)),
        LibArchitecture::Lib64 => files
            .yabridge_host_exe
            .with_context(|| format!("Could not find '{}'", YABRIDGE_HOST_EXE_NAME)),
    }?;

    // Updating a prefix for a new Wine version can take a while, but not this long
    const WINE_CHECK_TIMEOUT: Duration = Duration::from_secs(120);
    let mut command = Command::new(&host_binary_path);
    if let Some(prefix) = &prefix {
        command.env("WINEPREFIX", prefix);
    }
    let Some(stderr) = stderr_with_timeout(&mut command, WINE_CHECK_TIMEOUT)
        .with_context(|| format!("Could not run '{}'", host_binary_path.display()))?
    else {
        // Not remembered as working, so this is tried again on the next sync
        eprintln!(
            "\n{}",
            wrap(&format!(
                "Warning: '{}' did not finish within {} seconds, so yabridgectl could not check \
                 whether this version of Wine works with yabridge.",
                host_binary_path.display(),
                WINE_CHECK_TIMEOUT.as_secs()
            ))
        );
        return Ok(());
    };
    let stderr = String::from_utf8_lossy(&stderr).into_owned();

    // There are three scenarios here:
    // - Either everything is fine and we'll see the usage string being printed
    // - Or the used version of Wine is too old and we'll see some line starting with
    //   `002b:err:module:__wine_process_init`
    // - Or the used version of Wine is much newer than what was used to compile yabridge with
    //
    // I don't know if it's possible to differentiate between the second and the third case, so
    // we'll always assume it's Wine that's outdated.
    let mut success = false;
    let mut last_error: Option<&str> = None;
    for line in stderr.lines() {
        if line.starts_with(YABRIDGE_HOST_EXPECTED_OUTPUT_PREFIX) {
            success = true;
            break;
        }

        // Ignore fixme messages here, since those can be produced by wineserver even after the
        // application has errored out
        if line.get(5..10) != Some("fixme") {
            last_error = Some(line);
        }
    }

    if success {
        config.last_known_config = Some(current_config);
        config.write()?;
    } else {
        eprintln!(
            "\n{}",
            wrap(&format!(
                "Warning: Could not run '{yabridge_host}'. Wine reported the following error:\n\
                 \n\
                 {error}\n\
                 \n\
                 Make sure that you have downloaded the correct version of yabridge for your distro.\n\
                 This can also happen when using a version of Wine that's not compatible with this \
                 version of yabridge, in which case you'll need to upgrade Wine. Your current Wine \
                 version is '{wine_version}'. \
                 See the link below for instructions on how to upgrade your installation of Wine.\n\
                 \n\
                 https://github.com/robbert-vdh/yabridge#troubleshooting-common-issues",
                yabridge_host = "yabridge-host.exe".bright_white(),
                error = last_error.unwrap_or("<no_output>").bright_white(),
                wine_version = wine_version
                    .strip_prefix("wine-")
                    .unwrap_or(&wine_version)
                    .bright_white(),
            ))
        )
    }

    Ok(())
}

/// Check whether yabridge's (optional) external dependencies are installed. Right now this only
/// checks for libdbus, as this is used to relay important information when something's very wrong.
pub fn verify_external_dependencies() -> Result<()> {
    let libdbus_available = unsafe { libloading::Library::new(LIBDBUS_NAME) }
        .or_else(|_| unsafe { libloading::Library::new(LIBDBUS_FALLBACK_NAME) })
        .is_ok();
    if !libdbus_available {
        eprintln!(
            "\n{}",
            wrap(&format!(
                "Warning: Could not find '{}'. This will not prevent yabridge from working, but \
                 you will also not receive any notifcations when something is wrong. D-Bus should \
                 already be installed on the system, so if you're seeing this warning then \
                 something is probably very wrong.",
                LIBDBUS_NAME.bright_white(),
            ))
        );
    }

    Ok(())
}

/// Wrap a long paragraph of text to terminal width, or 80 characters if the width of the terminal
/// can't be determined. Everything after the first line gets indented with four spaces.
pub fn wrap(text: &str) -> String {
    let options = textwrap::Options::with_termwidth().subsequent_indent("    ");

    textwrap::fill(text, options)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;

    fn scratch_dir(name: &str) -> PathBuf {
        let dir = env::temp_dir().join(format!(
            "yabridgectl-test-{}-{}",
            name,
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();

        dir
    }

    #[test]
    fn only_yabridge_libraries_count_as_leftovers() {
        let dir = scratch_dir("leftovers");
        let write = |name: &str, contents: &[u8]| {
            let path = dir.join(name);
            fs::File::create(&path)
                .unwrap()
                .write_all(contents)
                .unwrap();

            path
        };

        let chainloader = write("chainloader.so", b"\x7fELF\x02\x01\x01 yabridge_version ");
        let old_library = write("old.so", b"\x7fELF\x02\x01\x01 yabridge-host.exe ");
        let native_plugin = write("native-plugin.so", b"\x7fELF\x02\x01\x01 some other plugin");
        let text_file = write("notes.so", b"mentions yabridge_version, is not a library");

        assert!(is_yabridge_library(&chainloader));
        assert!(is_yabridge_library(&old_library));
        assert!(!is_yabridge_library(&native_plugin));
        assert!(!is_yabridge_library(&text_file));
        assert!(!is_yabridge_library(&dir.join("does-not-exist.so")));

        // A symlink to a yabridge library that has been removed is still a leftover, a symlink to
        // anything else is not
        let dangling_link = dir.join("dangling.so");
        unix_fs::symlink(dir.join("removed/libyabridge-vst2.so"), &dangling_link).unwrap();
        assert!(is_yabridge_library(&dangling_link));

        let other_link = dir.join("other-link.so");
        unix_fs::symlink(&native_plugin, &other_link).unwrap();
        assert!(!is_yabridge_library(&other_link));

        fs::remove_dir_all(&dir).unwrap();
    }
}
