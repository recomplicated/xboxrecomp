//! tools/disasm/loader.py: the XBE's bytes with the sections and kernel
//! imports `tools.xbe_parser --json` wrote.

use serde_json::Value;
use std::collections::HashMap;
use std::path::{Path, PathBuf};

/// DATA_SECTION_NAMES.
pub const DATA_SECTION_NAMES: &[&str] =
    &[".data", ".data1", ".rdata", ".idata", ".edata", ".reloc", ".tls"];
/// MAX_INSN_LEN.
pub const MAX_INSN_LEN: u32 = 15;

/// SectionInfo, with `get_section_data`'s bytes.
pub struct Section {
    pub name: String,
    pub virtual_addr: u32,
    pub virtual_size: u32,
    pub raw_addr: u32,
    pub raw_size: u32,
    pub executable: bool,
    /// The file's bytes; for a code section also up to 14 zeros of the
    /// loader's fill, enough to finish an instruction cut at raw_size.
    pub data: Vec<u8>,
}

impl Section {
    pub fn end(&self) -> u32 {
        self.virtual_addr + self.virtual_size
    }
    pub fn contains(&self, va: u32) -> bool {
        self.virtual_addr <= va && va < self.end()
    }
    /// engine.py's `_file_end`: where the file's bytes end. No instruction
    /// starts past it.
    pub fn file_end(&self) -> u32 {
        self.virtual_addr + self.raw_size.min(self.data.len() as u32)
    }
}

pub struct Image {
    /// As `str(Path(...))` spells it.
    pub filepath: String,
    raw: Vec<u8>,
    pub base_address: u32,
    pub image_size: u32,
    pub entry_point: u32,
    pub sections: Vec<Section>,
    /// (name, thunk address), in the analysis JSON's order.
    pub kernel_imports: Vec<(String, u32)>,
    by_thunk: HashMap<u32, usize>,
}

/// `str(pathlib.Path(p))`.
pub fn path_str(p: &str) -> String {
    Path::new(p).components().collect::<PathBuf>().to_string_lossy().into_owned()
}

fn hex(v: &Value) -> Option<u32> {
    u32::from_str_radix(v.as_str()?.trim_start_matches("0x"), 16).ok()
}

fn num(v: &Value) -> Option<u32> {
    v.as_u64().and_then(|n| u32::try_from(n).ok())
}

impl Image {
    pub fn load(xbe_path: &str, analysis_json: &str) -> Result<Image, String> {
        let raw = std::fs::read(xbe_path).map_err(|e| format!("XBE file not found: {xbe_path} ({e})"))?;
        if raw.get(..4) != Some(b"XBEH") {
            return Err(format!("Invalid XBE magic: {xbe_path}"));
        }
        let text = std::fs::read(analysis_json).map_err(|e| {
            format!("Analysis JSON not found: {analysis_json} ({e})\n  Write it with:  \
                     python -m tools.xbe_parser {xbe_path} --json {analysis_json}")
        })?;
        let a: Value = serde_json::from_slice(&text).map_err(|e| format!("{analysis_json}: {e}"))?;
        Image::from_parts(path_str(xbe_path), raw, &a).ok_or(format!("{analysis_json}: a field is missing or bad"))
    }

    fn from_parts(filepath: String, raw: Vec<u8>, a: &Value) -> Option<Image> {
        let mut sections = Vec::new();
        for s in a["sections"].as_array()? {
            let (raw_addr, raw_size) = (hex(&s["raw_addr"])?, num(&s["raw_size"])?);
            let virtual_size = num(&s["virtual_size"])?;
            let executable = s["executable"].as_bool()?;
            let lo = (raw_addr as usize).min(raw.len());
            let hi = (raw_addr as usize + raw_size as usize).min(raw.len());
            let mut data = raw[lo..hi].to_vec();
            if executable && raw_size > 0 && virtual_size > raw_size {
                let fill = (virtual_size - raw_size).min(MAX_INSN_LEN - 1);
                data.resize(data.len() + fill as usize, 0);
            }
            sections.push(Section {
                name: s["name"].as_str()?.to_string(),
                virtual_addr: hex(&s["virtual_addr"])?,
                virtual_size, raw_addr, raw_size, executable, data,
            });
        }
        let mut kernel_imports = Vec::new();
        for i in a["kernel_imports"].as_array()? {
            kernel_imports.push((i["name"].as_str()?.to_string(), hex(&i["thunk_addr"])?));
        }
        let by_thunk = kernel_imports.iter().enumerate().map(|(i, k)| (k.1, i)).collect();
        Some(Image {
            filepath, raw,
            base_address: hex(&a["base_address"])?,
            image_size: num(&a["image_size"])?,
            entry_point: hex(&a["entry_point"])?,
            sections, kernel_imports, by_thunk,
        })
    }

    /// Within [base_address, base_address + image_size).
    pub fn in_image(&self, va: u32) -> bool {
        self.base_address <= va && (va as u64) < self.base_address as u64 + self.image_size as u64
    }

    /// `get_section`: of equal names, the last.
    pub fn section(&self, name: &str) -> Option<&Section> {
        self.sections.iter().rev().find(|s| s.name == name)
    }

    /// `get_section_at_va`: the first that holds it.
    pub fn section_at(&self, va: u32) -> Option<&Section> {
        self.sections.iter().find(|s| s.contains(va))
    }

    /// `section_at`, when it is executable.
    pub fn code_at(&self, va: u32) -> Option<&Section> {
        self.section_at(va).filter(|s| s.executable)
    }

    fn file_offset(&self, va: u32) -> Option<usize> {
        if (va as u64) < self.base_address as u64 + 0x1000 {
            let off = va.checked_sub(self.base_address)? as usize;
            return (off < self.raw.len()).then_some(off);
        }
        let s = self.section_at(va)?;
        let off = va - s.virtual_addr;
        (off < s.raw_size).then(|| s.raw_addr as usize + off as usize)
    }

    /// `read_bytes_at_va`: None unless the file holds all `size` bytes.
    pub fn read(&self, va: u32, size: usize) -> Option<&[u8]> {
        let off = self.file_offset(va)?;
        self.raw.get(off..off + size)
    }

    pub fn read_u32(&self, va: u32) -> Option<u32> {
        self.read(va, 4).map(|b| u32::from_le_bytes(b.try_into().unwrap()))
    }

    /// The name of the kernel import whose thunk is at `va`.
    pub fn kernel_import(&self, va: u32) -> Option<&str> {
        self.by_thunk.get(&va).map(|&i| self.kernel_imports[i].0.as_str())
    }

    /// `get_code_sections`.
    pub fn code_sections(&self) -> Vec<&Section> {
        self.sections
            .iter()
            .filter(|s| s.executable && s.raw_size > 0 && !DATA_SECTION_NAMES.contains(&s.name.as_str()))
            .collect()
    }
}
