//! tools/recomp/config.py (the section layout, set from the XBE) and the part
//! of tools/xbe_parser/xbe_parser.py that `configure_from_xbe` reads.

use crate::ctx::Section;

/// SECTION_EXECUTABLE.
const SECTION_EXECUTABLE: u32 = 0x4;
const ENTRY_RETAIL_XOR: u32 = 0xA8FC57AB;
const ENTRY_DEBUG_XOR: u32 = 0x94859D4B;
const THUNK_RETAIL_XOR: u32 = 0x5B6D40B6;
const THUNK_DEBUG_XOR: u32 = 0xEFB1F152;
/// FORCE_CODE_SECTIONS.
const FORCE_CODE_SECTIONS: &[&str] = &["XIPS"];
/// FORCE_DATA_SECTIONS.
const FORCE_DATA_SECTIONS: &[&str] = &[
    ".data", ".data1", ".rdata", "EnglishXlate", "JapaneseXlate", "GermanXlate", "FrenchXlate",
    "SpanishXlate", "ItalianXlate",
];
/// MAX_INSN_LEN.
pub const MAX_INSN_LEN: u32 = 15;

/// config.py's module state: the section table and the ranges derived from it.
#[derive(Debug, Clone)]
pub struct Config {
    /// `_SECTIONS`, sorted by va.
    pub sections: Vec<Section>,
    pub text_va_start: u32,
    pub text_va_end: u32,
    pub rdata_va_start: u32,
    pub rdata_va_end: u32,
    pub data_va_start: u32,
    pub data_va_end: u32,
    pub kernel_thunk_addr: u32,
    pub entry_point: u32,
    pub configured_from: Option<String>,
    pub game_name: String,
    game_name_explicit: bool,
}

fn sec(name: &str, va: u32, va_size: u32, raw_addr: u32, raw_size: u32, is_code: bool) -> Section {
    Section { name: name.to_string(), va, va_size, raw_addr, raw_size, is_code }
}

impl Default for Config {
    /// The fallback layout (Xbox Dashboard build 3944).
    fn default() -> Self {
        Config {
            sections: vec![
                sec(".text", 0x00012000, 636684, 0x00002000, 636684, true),
                sec("D3D", 0x000AD720, 72432, 0x0009E000, 72432, true),
                sec("D3DX", 0x000BF220, 153536, 0x000AD000, 153536, true),
                sec("XGRPH", 0x000E49E0, 7624, 0x000D3000, 7624, true),
                sec("DSOUND", 0x000E67C0, 31344, 0x000D5000, 31344, true),
                sec("WMADECXM", 0x000EE240, 4912, 0x000DD000, 4912, true),
                sec("WMADEC", 0x000EF580, 101720, 0x000DF000, 101720, true),
                sec("DVDTHUNK", 0x001082E0, 1116, 0x000F8000, 1116, true),
                sec("XPP", 0x00108740, 31436, 0x000F9000, 31436, true),
                sec(".data", 0x00110220, 140392, 0x00101000, 140392, false),
                sec("DOLBY", 0x001326A0, 28056, 0x00113000, 28056, true),
                sec(".data1", 0x00139440, 7536, 0x0011A000, 7536, false),
                sec("XIPS", 0x0013B1C0, 20760, 0x0011C000, 20760, true),
            ],
            text_va_start: 0x00012000,
            text_va_end: 0x000AD720,
            rdata_va_start: 0x00110220,
            rdata_va_end: 0x00170000,
            data_va_start: 0x00110220,
            data_va_end: 0x00170000,
            kernel_thunk_addr: 0x00012000,
            entry_point: 0x00052A81,
            configured_from: None,
            game_name: "Xbox Game".to_string(),
            game_name_explicit: false,
        }
    }
}

/// `_classify`: whether a section holds code.
pub fn classify(name: &str, flags: u32) -> bool {
    if FORCE_DATA_SECTIONS.contains(&name) {
        return false;
    }
    if FORCE_CODE_SECTIONS.contains(&name) {
        return true;
    }
    flags & SECTION_EXECUTABLE != 0
}

fn u32_at(data: &[u8], off: usize) -> Result<u32, String> {
    data.get(off..off + 4)
        .map(|b| u32::from_le_bytes(b.try_into().unwrap()))
        .ok_or_else(|| format!("unpack_from requires a buffer of at least {} bytes", off + 4))
}

impl Config {
    /// `configure_from_xbe`: read the section table (and entry point, kernel
    /// thunk) out of the XBE (XBEParser.parse, header and sections only).
    pub fn configure_from_xbe(&mut self, xbe_path: &str, data: &[u8]) -> Result<(), String> {
        if data.get(0..4) != Some(b"XBEH") {
            return Err(format!("Invalid XBE magic: {:?} (expected b'XBEH')", data.get(0..4)));
        }
        let base = u32_at(data, 0x104)?;
        let image_size = u32_at(data, 0x10C)?;
        let num_sections = u32_at(data, 0x11C)?;
        let sec_hdr_addr = u32_at(data, 0x120)?;
        let entry_raw = u32_at(data, 0x128)?;
        let thunk_raw = u32_at(data, 0x158)?;
        // The rest of _parse_header's fields must be readable too.
        u32_at(data, 0x174)?;
        let entry_retail = entry_raw ^ ENTRY_RETAIL_XOR;
        let entry_debug = entry_raw ^ ENTRY_DEBUG_XOR;
        let in_image = |v: u32| (base as u64) <= v as u64 && (v as u64) < base as u64 + image_size as u64;
        let (entry_point, is_debug) = if in_image(entry_retail) {
            (entry_retail, false)
        } else if in_image(entry_debug) {
            (entry_debug, true)
        } else {
            (entry_retail, false)
        };
        let thunk = if is_debug { thunk_raw ^ THUNK_DEBUG_XOR } else { thunk_raw ^ THUNK_RETAIL_XOR };

        let sec_hdr_offset = sec_hdr_addr as i64 - base as i64;
        let mut sections = Vec::new();
        for i in 0..num_sections as i64 {
            let off = sec_hdr_offset + i * 56;
            if off < 0 {
                return Err("section header before the file".into());
            }
            let off = off as usize;
            let flags = u32_at(data, off)?;
            let va = u32_at(data, off + 4)?;
            let va_size = u32_at(data, off + 8)?;
            let raw_addr = u32_at(data, off + 12)?;
            let raw_size = u32_at(data, off + 16)?;
            let name_addr = u32_at(data, off + 20)?;
            // 20 bytes of digest at +36.
            u32_at(data, off + 52)?;
            let mut name = String::new();
            if name_addr != 0 {
                let name_off = name_addr as i64 - base as i64;
                if 0 <= name_off && (name_off as usize) < data.len() {
                    let o = name_off as usize;
                    let window_end = (o + 32).min(data.len());
                    let end = data[o..window_end].iter().position(|&b| b == 0).map_or(o + 32, |p| o + p);
                    let end = end.min(data.len());
                    // decode('ascii', errors='replace')
                    name = data[o..end]
                        .iter()
                        .map(|&b| if b < 0x80 { b as char } else { '\u{FFFD}' })
                        .collect();
                }
            }
            sections.push(Section { is_code: classify(&name, flags), name, va, va_size, raw_addr, raw_size });
        }
        if sections.is_empty() {
            return Err(format!("XBE has no sections: {xbe_path}"));
        }
        self.install(sections, entry_point, thunk, xbe_path);
        Ok(())
    }

    /// `_install`.
    pub fn install(&mut self, mut sections: Vec<Section>, entry_point: u32, kernel_thunk_addr: u32, origin: &str) {
        sections.sort_by_key(|s| s.va);
        self.sections = sections;
        self.configured_from = Some(origin.to_string());
        // `{s.name: s for s in _SECTIONS}`: the last of equal names wins.
        let by_name = |n: &str| self.sections.iter().rev().find(|s| s.name == n).cloned();
        let text = by_name(".text")
            .or_else(|| self.sections.iter().find(|s| s.is_code).cloned())
            .unwrap_or_else(|| self.sections[0].clone());
        self.text_va_start = text.va;
        self.text_va_end = text.va.wrapping_add(text.va_size);
        let rdata = by_name(".rdata");
        let data = by_name(".data");
        let rdata = rdata.or_else(|| data.clone());
        let data = data.or_else(|| rdata.clone());
        if let Some(r) = rdata {
            self.rdata_va_start = r.va;
            self.rdata_va_end = r.va.wrapping_add(r.va_size);
        }
        if let Some(d) = data {
            self.data_va_start = d.va;
            self.data_va_end = d.va.wrapping_add(d.va_size);
        }
        if entry_point != 0 {
            self.entry_point = entry_point;
        }
        if kernel_thunk_addr != 0 {
            self.kernel_thunk_addr = kernel_thunk_addr;
        }
    }

    /// `set_game_name`.
    pub fn set_game_name(&mut self, name: &str) {
        if !name.is_empty() {
            self.game_name = name.to_string();
            self.game_name_explicit = true;
        }
    }

    /// `banner_name`.
    pub fn banner_name(&self, title: Option<&str>) -> String {
        if self.game_name_explicit {
            return self.game_name.clone();
        }
        match title {
            Some(t) if !t.is_empty() => t.to_string(),
            _ => self.game_name.clone(),
        }
    }

    /// `va_to_file_offset`.
    pub fn va_to_file_offset(&self, va: i64) -> Option<i64> {
        let s = self.section_at(va)?;
        if va - s.va as i64 >= s.raw_size as i64 {
            return None;
        }
        Some(va - s.va as i64 + s.raw_addr as i64)
    }

    /// `section_at`.
    pub fn section_at(&self, va: i64) -> Option<&Section> {
        self.sections.iter().find(|s| s.va as i64 <= va && va < s.va as i64 + s.va_size as i64)
    }

    /// `readable_end`.
    pub fn readable_end(s: &Section) -> i64 {
        let raw_end = s.va as i64 + s.raw_size as i64;
        if !s.is_code || s.va_size <= s.raw_size {
            return raw_end;
        }
        raw_end + ((s.va_size - s.raw_size).min(MAX_INSN_LEN - 1)) as i64
    }

    /// `is_code_address`.
    pub fn is_code_address(&self, va: i64) -> bool {
        self.section_at(va).is_some_and(|s| s.is_code)
    }

    /// `is_data_address`.
    pub fn is_data_address(&self, va: i64) -> bool {
        self.section_at(va).is_some_and(|s| !s.is_code)
    }
}
