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

use anyhow::{Context, Result, anyhow, bail};
use std::fs::File;
use std::io::{BufRead, Read, Seek, SeekFrom};
use std::{path::Path, process::Command};

use crate::util;

/// Some information parsed from a PE32(+) binary. This is needed for setting up yabridge for
/// Windows plugin libraries.
pub struct Pe32Info {
    /// Names of the symbols exported from the binary.
    pub exports: Vec<String>,
    /// Whether the binary is 64-bit (in technically, whether it's a PE32+ binary instead of PE32).
    pub is_64_bit: bool,
}

/// Check whether a PE32(+) binary exports the specified symbol. Used to detect the plugin formats
/// supported by a plugin library. Returns an error if the binary cuuld not be read, either because
/// it's not a PE32+ binary or because goblin could not read it and winedump is not installed. This
/// function will also parse non-native binaries.
pub fn parse_pe32_binary<P: AsRef<Path>>(binary: P) -> Result<Pe32Info> {
    // A file without the DOS header's signature is not a Windows binary at all, so it is a
    // non-plugin file like any other. It used to go through goblin and winedump as well, which
    // printed a warning about winedump missing and left it out of the skipped files count.
    let mut signature = [0u8; 2];
    let is_pe = match File::open(binary.as_ref()) {
        Ok(mut file) => file.read_exact(&mut signature).is_ok() && &signature == b"MZ",
        // The parsers below report why the file cannot be read
        Err(_) => true,
    };
    if !is_pe {
        return Ok(Pe32Info {
            exports: Vec::new(),
            is_64_bit: true,
        });
    }

    parse_pe32_exports_only(&binary)
        .or_else(|_| parse_pe32_goblin(&binary))
        .or_else(|err| {
            parse_pe32_winedump(&binary)
                .with_context(|| format!("Failed to parse with both winedump and goblin: {err}"))
        })
}

/// Read only the parts of a PE32(+) binary needed to list its exports: the headers, the section
/// table and the export directory. Plugin libraries are often hundreds of megabytes large, and the
/// other parsers read the whole file into memory to find a few hundred bytes. Anything this doesn't
/// understand is an error, after which the caller falls back to goblin.
fn parse_pe32_exports_only<P: AsRef<Path>>(binary: P) -> Result<Pe32Info> {
    let mut file = File::open(binary.as_ref())?;
    let file_size = file.metadata()?.len();

    let mut read_at = |offset: u64, len: usize| -> Result<Vec<u8>> {
        if offset.saturating_add(len as u64) > file_size {
            bail!("PE structure points past the end of the file");
        }
        let mut buffer = vec![0u8; len];
        file.seek(SeekFrom::Start(offset))?;
        file.read_exact(&mut buffer)?;
        Ok(buffer)
    };
    let u16_at = |bytes: &[u8], offset: usize| -> Result<u16> {
        bytes
            .get(offset..offset + 2)
            .map(|b| u16::from_le_bytes([b[0], b[1]]))
            .ok_or_else(|| anyhow!("Truncated PE structure"))
    };
    let u32_at = |bytes: &[u8], offset: usize| -> Result<u32> {
        bytes
            .get(offset..offset + 4)
            .map(|b| u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
            .ok_or_else(|| anyhow!("Truncated PE structure"))
    };

    let dos_header = read_at(0, 64)?;
    if &dos_header[0..2] != b"MZ" {
        bail!("Not a PE32(+) binary");
    }
    let pe_offset = u64::from(u32_at(&dos_header, 0x3c)?);

    // The PE signature followed by the COFF file header
    let coff_header = read_at(pe_offset, 24)?;
    if &coff_header[0..4] != b"PE\0\0" {
        bail!("Not a PE32(+) binary");
    }
    let num_sections = usize::from(u16_at(&coff_header, 4 + 2)?);
    let optional_header_size = usize::from(u16_at(&coff_header, 4 + 16)?);

    let optional_header = read_at(pe_offset + 24, optional_header_size)?;
    let (is_64_bit, num_directories_offset) = match u16_at(&optional_header, 0)? {
        0x10b => (false, 92),
        0x20b => (true, 108),
        magic => bail!("Unknown PE optional header magic {magic:#x}"),
    };
    let no_exports = || Pe32Info {
        exports: Vec::new(),
        is_64_bit,
    };
    if u32_at(&optional_header, num_directories_offset)? == 0 {
        return Ok(no_exports());
    }
    // The export table is the first data directory
    let export_rva = u32_at(&optional_header, num_directories_offset + 4)?;
    let export_size = u32_at(&optional_header, num_directories_offset + 8)?;
    if export_rva == 0 || export_size == 0 {
        return Ok(no_exports());
    }

    let sections = read_at(
        pe_offset + 24 + optional_header_size as u64,
        num_sections * 40,
    )?;
    let rva_to_offset = |rva: u32| -> Result<u64> {
        for section in sections.as_chunks::<40>().0 {
            let virtual_size = u32::from_le_bytes(section[8..12].try_into()?);
            let virtual_address = u32::from_le_bytes(section[12..16].try_into()?);
            let raw_size = u32::from_le_bytes(section[16..20].try_into()?);
            let raw_offset = u32::from_le_bytes(section[20..24].try_into()?);
            let size = virtual_size.max(raw_size);
            if rva >= virtual_address && u64::from(rva) < u64::from(virtual_address) + u64::from(size)
            {
                return Ok(u64::from(raw_offset) + u64::from(rva - virtual_address));
            }
        }

        bail!("RVA {rva:#x} is not in any section")
    };

    // The export directory's data usually contains the name pointer table and the names
    // themselves, so that's read in one go
    let export_offset = rva_to_offset(export_rva)?;
    // Capped, since only the headers can be trusted to be small. Anything outside of this is
    // read separately below.
    let export_data_size = (export_size as usize)
        .min(16 << 20)
        .min(file_size.saturating_sub(export_offset) as usize);
    let export_data = read_at(export_offset, export_data_size.max(40))?;
    let num_names = u32_at(&export_data, 24)? as usize;
    let names_rva = u32_at(&export_data, 32)?;
    if num_names == 0 {
        return Ok(no_exports());
    }
    if num_names > 1 << 20 {
        bail!("Implausible number of exports: {num_names}");
    }

    let in_export_data = |rva: u32, len: usize| -> Option<usize> {
        let start = rva.checked_sub(export_rva)? as usize;
        (start + len <= export_data.len()).then_some(start)
    };
    let name_rvas = match in_export_data(names_rva, num_names * 4) {
        Some(start) => export_data[start..start + num_names * 4].to_vec(),
        None => read_at(rva_to_offset(names_rva)?, num_names * 4)?,
    };

    let c_string = |bytes: &[u8]| -> Result<String> {
        let end = bytes
            .iter()
            .position(|&b| b == 0)
            .ok_or_else(|| anyhow!("Unterminated export name"))?;
        Ok(String::from_utf8_lossy(&bytes[..end]).into_owned())
    };

    let mut exports = Vec::with_capacity(num_names);
    for index in 0..num_names {
        let name_rva = u32_at(&name_rvas, index * 4)?;
        // A name that runs past the end of the block read above is read on its own
        let name = match in_export_data(name_rva, 0)
            .and_then(|start| c_string(&export_data[start..]).ok())
        {
            Some(name) => name,
            None => {
                let offset = rva_to_offset(name_rva)?;
                let len = 512.min((file_size.saturating_sub(offset)) as usize);
                c_string(&read_at(offset, len)?)?
            }
        };
        exports.push(name);
    }

    Ok(Pe32Info { exports, is_64_bit })
}

/// Parse using goblin. For the 700 plugin libraries I tested this only didn't work with one of
/// them: https://github.com/m4b/goblin/issues/307
fn parse_pe32_goblin<P: AsRef<Path>>(binary: P) -> Result<Pe32Info> {
    // The original version of this function also supports ELF and Mach architectures, but we don't
    // need those things here
    let bytes = util::read(&binary)?;
    let obj = goblin::pe::PE::parse(&bytes).with_context(|| {
        format!(
            "Could not parse '{}' as a PE32(+) binary",
            binary.as_ref().display()
        )
    })?;

    Ok(Pe32Info {
        exports: obj
            .exports
            .into_iter()
            .filter_map(|export| export.name.map(String::from))
            .collect(),
        is_64_bit: obj.is_64,
    })
}

/// A fallback for if goblin can't parse a file. This is kind of a bruteforce approach and it will
/// be a lot slower, but it should also be very rare that this gets invoked at all.
fn parse_pe32_winedump<P: AsRef<Path>>(binary: P) -> Result<Pe32Info> {
    let winedump = |args: &[&str], path: &Path| {
        Command::new("winedump")
            .args(args)
            .arg(path)
            .output()
            .context(
                "Could not find 'winedump'. In some distributions this is part of a seperate Wine \
                 tools package.",
            )
            .map(|output| output.stdout)
    };

    // The previous version where we only used winedump used Aho-Corsaick automatons for more
    // efficient searching, but since this function should in theory never be called we don't even
    // try
    let basic_info = winedump(&[], binary.as_ref())?;
    let is_64_bit = basic_info
        .lines()
        .find_map(|line| match line {
            Ok(line) => {
                // NOTE: This always assumes x86 = 32-bit, and everything else = 64-bit
                let machine_type = line.trim_start().strip_prefix("Machine:")?.trim();
                if machine_type.starts_with("014C") {
                    Some(false)
                } else {
                    Some(true)
                }
            }
            Err(_) => None,
        })
        .ok_or_else(|| {
            anyhow!("Winedump output did not contain a 'Machine:' line. Is this a text file?")
        })?;

    // And we'll just parse _all_ exported functions. Previously we would only check whether this
    // contrained certain entries, but efficiency isn't too important here anyways since this is
    // only a fallback.
    let exported_functions = winedump(&["-j", "export"], binary.as_ref())?;
    let mut found_exports_table = false;
    let mut exports = Vec::new();
    for line in exported_functions.lines() {
        let line = line?;
        let line = line.trim();

        // The exports table starts after a header line and ends when reacing an empty line
        if found_exports_table {
            if line.is_empty() {
                break;
            }

            // Each line is in the format ` d34db33f 1 symbol_name`
            match line.split_ascii_whitespace().nth(2) {
                Some(export) => exports.push(String::from(export)),
                None => bail!("Malforced winedump export list line: '{line}'"),
            }
        } else if line.starts_with("Entry Pt") {
            found_exports_table = true;
        }
    }

    Ok(Pe32Info { exports, is_64_bit })
}
