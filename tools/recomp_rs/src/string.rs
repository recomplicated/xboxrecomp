//! String instructions: lifter.py's _lift_rep_string (with _lift_rep_movs and _rep_compare) and _lift_string_op.

#[allow(unused_imports)]
use crate::insn::{Insn, Operand};
use crate::lifter::Lifter;

fn s(v: &[&str]) -> Vec<String> {
    v.iter().map(|x| x.to_string()).collect()
}

/// _lift_rep_movs.
fn lift_rep_movs(size: u32, m: &str) -> Vec<String> {
    let mem = format!("MEM{}", size * 8);
    vec![
        format!("{{ uint64_t _n = (uint64_t)ecx * {}u;", size),
        "if (!g_df && esi < 0xFD000000u && edi < 0xFD000000u && (uint64_t)esi + _n <= 0xFD000000u && (uint64_t)edi + _n <= 0xFD000000u) {".to_string(),
        "  uint8_t *_d = (uint8_t*)XBOX_PTR(edi), *_s = (uint8_t*)XBOX_PTR(esi);".to_string(),
        "  if ((uint64_t)edi + _n <= esi || (uint64_t)esi + _n <= edi) memcpy(_d, _s, (size_t)_n);".to_string(),
        format!("  else {{ uint32_t _i; for (_i = 0; _i < ecx; _i++) {mem}(edi + _i*{size}u) = {mem}(esi + _i*{size}u); }}"),
        format!("  esi += ecx * {size}u; edi += ecx * {size}u; }}"),
        format!("else {{ uint32_t _i; int32_t _st = RECOMP_DF_STEP({size});"),
        format!("  for (_i = 0; _i < ecx; _i++) {mem}(edi + _i*_st) = {mem}(esi + _i*_st);"),
        "  esi += ecx * _st; edi += ecx * _st; }".to_string(),
        format!("ecx = 0; }} /* {m} */"),
    ]
}

impl Lifter {
    /// _lift_rep_string.
    pub(crate) fn lift_rep_string(&mut self, _insn: &Insn, m: &str) -> Option<Vec<String>> {
        let has = |p: &str| m.contains(p);
        if has("movsb") {
            return Some(lift_rep_movs(1, m));
        }
        if has("movsd") {
            return Some(lift_rep_movs(4, m));
        }
        if has("movsw") {
            return Some(lift_rep_movs(2, m));
        }
        if has("stosb") {
            return Some(s(&[
                "if (!g_df) { memset((void*)XBOX_PTR(edi), (uint8_t)eax, ecx); edi += ecx; }",
                "else { uint32_t _i; for (_i = 0; _i < ecx; _i++) MEM8(edi - _i) = LO8(eax); edi -= ecx; }",
                "ecx = 0; /* rep stosb */",
            ]));
        }
        if has("stosd") {
            return Some(s(&[
                "{ uint32_t _i; int32_t _st = RECOMP_DF_STEP(4); for (_i = 0; _i < ecx; _i++) MEM32(edi + _i*_st) = eax; edi += ecx * _st; }",
                "ecx = 0; /* rep stosd */",
            ]));
        }
        if has("stosw") {
            return Some(s(&[
                "{ uint32_t _i; int32_t _st = RECOMP_DF_STEP(2); for (_i = 0; _i < ecx; _i++) MEM16(edi + _i*_st) = LO16(eax); edi += ecx * _st; }",
                "ecx = 0; /* rep stosw */",
            ]));
        }
        if has("cmpsb") {
            return Some(self.rep_compare(m, "MEM8(esi)", "MEM8(edi)", 1, true));
        }
        if has("scasb") {
            return Some(self.rep_compare(m, "LO8(eax)", "MEM8(edi)", 1, false));
        }
        if has("cmpsw") || has("cmpsd") {
            let wide = has("cmpsd");
            let (step, acc) = if wide { (4, "MEM32") } else { (2, "MEM16") };
            return Some(self.rep_compare(m, &format!("{acc}(esi)"), &format!("{acc}(edi)"), step, true));
        }
        if has("scasw") || has("scasd") {
            let wide = has("scasd");
            let (step, acc) = if wide { (4, "MEM32") } else { (2, "MEM16") };
            let value = if wide { "eax" } else { "LO16(eax)" };
            return Some(self.rep_compare(m, value, &format!("{acc}(edi)"), step, false));
        }
        Some(vec![format!("/* {m} */")])
    }

    /// _rep_compare.
    fn rep_compare(&self, m: &str, first: &str, second: &str, step: u32, uses_esi: bool) -> Vec<String> {
        let continue_on_equal = !m.contains("repne") && !m.contains("repnz");
        let stop = if continue_on_equal { "!_flags" } else { "_flags" };
        let advance = if uses_esi { "esi += _st; edi += _st; ecx--;" } else { "edi += _st; ecx--;" };
        let mut lines = vec![
            format!("{{ int32_t _st = RECOMP_DF_STEP({step});"),
            "while (ecx != 0) {".to_string(),
            format!("    _flags = ({first} == {second});"),
        ];
        if self.needs_cf {
            lines.push(format!("    _cf = ({first} < {second});"));
        }
        lines.push(format!("    {advance}"));
        lines.push(format!("    if ({stop}) break;"));
        lines.push(format!("}} }} /* {m} */"));
        lines
    }

    /// _lift_string_op.
    pub(crate) fn lift_string_op(&mut self, _insn: &Insn, m: &str) -> Option<Vec<String>> {
        let l = match m {
            "movsb" => "MEM8(edi) = MEM8(esi); esi += RECOMP_DF_STEP(1); edi += RECOMP_DF_STEP(1); /* movsb */",
            "movsd" => "MEM32(edi) = MEM32(esi); esi += RECOMP_DF_STEP(4); edi += RECOMP_DF_STEP(4); /* movsd */",
            "stosb" => "MEM8(edi) = LO8(eax); edi += RECOMP_DF_STEP(1); /* stosb */",
            "stosd" => "MEM32(edi) = eax; edi += RECOMP_DF_STEP(4); /* stosd */",
            "lodsb" => "SET_LO8(eax, MEM8(esi)); esi += RECOMP_DF_STEP(1); /* lodsb */",
            "lodsd" => "eax = MEM32(esi); esi += RECOMP_DF_STEP(4); /* lodsd */",
            "movsw" => "MEM16(edi) = MEM16(esi); esi += RECOMP_DF_STEP(2); edi += RECOMP_DF_STEP(2); /* movsw */",
            "stosw" => "MEM16(edi) = LO16(eax); edi += RECOMP_DF_STEP(2); /* stosw */",
            "lodsw" => "SET_LO16(eax, MEM16(esi)); esi += RECOMP_DF_STEP(2); /* lodsw */",
            _ => return Some(vec![format!("/* {m} */")]),
        };
        Some(vec![l.to_string()])
    }
}
