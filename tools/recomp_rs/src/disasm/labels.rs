//! tools/disasm/labels.py: every named address.

use super::image::Image;
use std::collections::BTreeMap;

pub struct Label {
    pub name: String,
    pub kind: &'static str,
    pub section: String,
    pub confidence: f64,
}

/// LabelManager, by address.
#[derive(Default)]
pub struct Labels(pub BTreeMap<u32, Label>);

/// A string `.rdata` holds: (address, text).
pub type Text = (u32, String);

impl Labels {
    /// `add`: the higher confidence stays; at the same one a real name
    /// replaces an automatic `sub_`.
    fn add(&mut self, address: u32, label: Label) {
        if let Some(old) = self.0.get(&address) {
            let named = !label.name.starts_with("sub_") && old.name.starts_with("sub_");
            if !(label.confidence > old.confidence || label.confidence == old.confidence && named) {
                return;
            }
        }
        self.0.insert(address, label);
    }

    pub fn name(&self, a: u32) -> Option<&str> {
        self.0.get(&a).map(|l| l.name.as_str())
    }

    /// The name at `address`, made and added (`auto_name_function`) if none.
    pub fn function_name(&mut self, address: u32, section: &str, confidence: f64) -> String {
        if let Some(l) = self.0.get(&address) {
            return l.name.clone();
        }
        let name = format!("sub_{address:08X}");
        let label = Label { name: name.clone(), kind: "function", section: section.to_string(), confidence };
        self.0.insert(address, label);
        name
    }

    /// `populate_entry_point` and `populate_kernel_labels`.
    pub fn populate(&mut self, image: &Image) {
        self.add(image.entry_point, Label {
            name: "xbe_entry_point".to_string(),
            kind: "entry_point",
            section: ".text".to_string(),
            confidence: 1.0,
        });
        for (name, thunk) in &image.kernel_imports {
            self.add(*thunk, Label {
                name: format!("xbox_{name}"),
                kind: "kernel_import",
                section: ".rdata".to_string(),
                confidence: 1.0,
            });
        }
    }

    /// `populate_string_labels`.
    pub fn add_strings(&mut self, strings: &[Text]) {
        for (address, text) in strings {
            let name: String = text
                .chars()
                .take(32)
                .map(|c| if matches!(c, ' ' | '/') { '_' } else { c })
                .filter(|c| c.is_ascii_alphanumeric() || *c == '_')
                .collect();
            let name = if name.is_empty() { format!("str_{address:08X}") } else { format!("str_{name}") };
            self.add(*address, Label { name, kind: "string_ref", section: ".rdata".to_string(), confidence: 0.8 });
        }
    }
}

/// `extract_strings`: 4 to 256 printable characters with a zero after them.
pub fn extract_strings(image: &Image) -> Vec<Text> {
    let Some(rdata) = image.section(".rdata") else { return Vec::new() };
    let data = &rdata.data;
    let mut out = Vec::new();
    let mut i = 0;
    while i < data.len() {
        let start = i;
        while i < data.len() && i - start < 256 && matches!(data[i], 0x20..0x7F | 0x09 | 0x0A | 0x0D) {
            i += 1;
        }
        if i - start >= 4 && data.get(i) == Some(&0) {
            let text = data[start..i].iter().map(|&b| b as char).collect();
            out.push((rdata.virtual_addr + start as u32, text));
        }
        i += 1; // the zero, or the byte that ended the run
    }
    out
}
