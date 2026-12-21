//! lifter.py's _make_condition: the C condition a jcc reads after a given
//! flag setter.

use crate::control::cond_map;
use crate::fmt::*;
use crate::insn::{OpType, Operand};

/// _RESULT_SNAPSHOT_SETTERS.
fn is_result_snapshot_setter(s: &str) -> bool {
    matches!(
        s,
        "and" | "or" | "xor" | "adc" | "sbb" | "neg" | "shl" | "sal" | "shr" | "sar" | "shld"
            | "shrd" | "add" | "sub" | "xadd"
    )
}

/// _RESULT_SRC_SETTERS.
fn is_result_src_setter(s: &str) -> bool {
    matches!(s, "add" | "sub")
}

/// CF_TRACKED.
fn is_cf_tracked(s: &str) -> bool {
    matches!(s, "add" | "sub" | "adc" | "sbb" | "shl" | "shr" | "sar")
}

/// BT_MODIFY.
fn is_bt_modify(s: &str) -> bool {
    matches!(s, "bts" | "btr" | "btc")
}

/// The `fpu_cmp_map` of _make_condition (EFLAGS image in `_fa`).
fn fpu_cmp_expr(jcc: &str) -> Option<String> {
    let cf = "(_fa & 1u)";
    let zf = "(_fa & 0x40u)";
    let pf = "(_fa & 4u)";
    let sf = "((_fa >> 7) & 1u)";
    let of = "((_fa >> 11) & 1u)";
    Some(match jcc {
        "ja" | "jnbe" => format!("(!{cf} && !{zf})"),
        "jae" | "jnb" | "jnc" => format!("!{cf}"),
        "jb" | "jnae" | "jc" => cf.to_string(),
        "jbe" | "jna" => format!("({cf} || {zf})"),
        "je" | "jz" => zf.to_string(),
        "jne" | "jnz" => format!("!{zf}"),
        "jp" | "jpe" => pf.to_string(),
        "jnp" | "jpo" => format!("!{pf}"),
        "js" => sf.to_string(),
        "jns" => format!("!{sf}"),
        "jo" => of.to_string(),
        "jno" => format!("!{of}"),
        "jl" => format!("({sf} != {of})"),
        "jge" => format!("({sf} == {of})"),
        "jle" => format!("({zf} || {sf} != {of})"),
        "jg" => format!("(!{zf} && {sf} == {of})"),
        _ => return None,
    })
}

/// _sse_op, the nested helper of _make_condition (description text only).
fn sse_op(op: &Operand) -> String {
    let reg = op.reg.as_deref().unwrap_or("");
    match op.ty {
        OpType::Reg if reg.starts_with("xmm") => format!("{reg}.f[0]"),
        OpType::Reg => op.reg.clone().unwrap_or_else(|| "None".to_string()),
        OpType::Mem => {
            if op.mem_size == 8 {
                format!("MEMD({})", fmt_mem(op))
            } else {
                format!("MEMF({})", fmt_mem(op))
            }
        }
        OpType::Imm => fmt_operand_read(op),
    }
}

/// _make_condition: (cond_expr, description), or None when the setter has
/// no rule for this jcc.
pub fn make_condition(jcc: &str, flag_setter: &str, flag_ops: &[Operand]) -> Option<(String, String)> {
    let jcc = match jcc {
        "jpe" => "jp",
        "jpo" => "jnp",
        j => j,
    };
    let (cmp_macro, test_macro, desc) = cond_map(jcc)?;
    let mut desc: String = desc.to_string();

    macro_rules! ret {
        ($e:expr) => {
            return Some((($e).to_string(), desc.clone()))
        };
    }
    let is = |set: &[&str]| set.contains(&jcc);

    // A join whose predecessors agree only on ZF's destination register.
    if flag_setter == "__zf_from_dest" && !flag_ops.is_empty() {
        let dest = fmt_operand_read(&flag_ops[0]);
        if is(&["je", "jz"]) {
            ret!(format!("({dest} == 0)"));
        }
        if is(&["jne", "jnz"]) {
            ret!(format!("({dest} != 0)"));
        }
        return None;
    }

    // After stc/clc/cmc, CF is _cf and nothing else is known.
    if flag_setter == "__cf_only" {
        if is(&["jb", "jnae", "jc"]) {
            ret!("_cf");
        }
        if is(&["jae", "jnb", "jnc"]) {
            ret!("!_cf");
        }
        return None;
    }

    let signed_macro = |m: Option<&str>| {
        matches!(m, Some("CMP_L" | "CMP_LE" | "CMP_G" | "CMP_GE" | "TEST_S"))
    };
    let n = flag_ops.len();
    let lhs: Option<String>;
    let rhs: Option<String>;
    if matches!(flag_setter, "cmp" | "test" | "bsf" | "bsr") && n >= 2 {
        let signed = signed_macro(cmp_macro) || signed_macro(test_macro);
        if signed {
            lhs = Some("_fas".to_string());
            rhs = Some("_fbs".to_string());
        } else {
            lhs = Some("_fa".to_string());
            rhs = Some("_fb".to_string());
        }
    } else if is_result_snapshot_setter(flag_setter) && n > 0 {
        lhs = Some("_fa".to_string());
        if is_result_src_setter(flag_setter) && n >= 2 {
            rhs = Some("_fb".to_string());
        } else if n >= 2 {
            rhs = Some(fmt_operand_read(&flag_ops[1]));
        } else {
            rhs = None;
        }
    } else if n >= 2 {
        lhs = Some(fmt_operand_read(&flag_ops[0]));
        rhs = Some(fmt_operand_read(&flag_ops[1]));
    } else if n == 1 {
        lhs = Some(fmt_operand_read(&flag_ops[0]));
        rhs = None;
    } else {
        lhs = None;
        rhs = None;
    }
    // Python formats a None rhs as "None".
    let rs: String = rhs.clone().unwrap_or_else(|| "None".to_string());
    // Truthiness of rhs.
    let rhs_truthy = rhs.as_deref().map_or(false, |s| !s.is_empty());

    // FPU compare-to-EFLAGS and sahf.
    if matches!(
        flag_setter,
        "fcompi" | "fcomip" | "fucomi" | "fucompi" | "fucomip" | "fcomi" | "sahf" | "eflags"
    ) {
        if let Some(mut expr) = fpu_cmp_expr(jcc) {
            if flag_setter == "eflags" {
                expr = expr.replace("_fa", "g_eflags");
            }
            ret!(format!("{expr} /* {flag_setter} */"));
        }
        return None;
    }

    let lhs_s: String = match &lhs {
        Some(l) => l.clone(),
        None => return None,
    };
    let slhs = if lhs_s == "_fa" { "_fas".to_string() } else { format!("(int32_t){lhs_s}") };

    // comiss/ucomiss.
    if matches!(flag_setter, "comiss" | "comisd" | "ucomiss" | "ucomisd") {
        let void_a = if n >= 1 { sse_op(&flag_ops[0]) } else { "0.0f".to_string() };
        let void_b = if n >= 2 { sse_op(&flag_ops[1]) } else { "0.0f".to_string() };
        if !desc.is_empty() {
            desc = format!("{desc} ({void_a} vs {void_b})");
        }
        let (a, b) = ("_fca", "_fcb");
        let u = format!("({a} != {a} || {b} != {b})");
        if is(&["ja", "jnbe"]) {
            ret!(format!("({a} > {b})"));
        }
        if is(&["jae", "jnb", "jnc"]) {
            ret!(format!("({a} >= {b})"));
        }
        if is(&["jb", "jnae", "jc"]) {
            ret!(format!("({a} < {b} || {u})"));
        }
        if is(&["jbe", "jna"]) {
            ret!(format!("({a} <= {b} || {u})"));
        }
        if is(&["je", "jz"]) {
            ret!(format!("({a} == {b} || {u})"));
        }
        if is(&["jne", "jnz"]) {
            ret!(format!("({a} != {b} && !{u})"));
        }
        if is(&["jp", "jpe"]) {
            ret!(u);
        }
        if is(&["jnp", "jpo"]) {
            ret!(format!("!{u}"));
        }
        if is(&["js", "jo", "jl"]) {
            ret!("0");
        }
        if is(&["jns", "jno", "jge"]) {
            ret!("1");
        }
        if jcc == "jle" {
            ret!(format!("({a} == {b} || {u})"));
        }
        if jcc == "jg" {
            ret!(format!("({a} != {b} && !{u})"));
        }
        return None;
    }

    // SF's width.
    let mut sf_width: Option<i64> = if n > 0 { operand_width(&flag_ops[0]) } else { None };
    if sf_width.is_none() && n > 1 {
        sf_width = operand_width(&flag_ops[1]);
    }
    let sf_utype = match sf_width {
        Some(1) => "uint8_t",
        Some(2) => "uint16_t",
        _ => "uint32_t",
    };
    let sf_cast = match sf_width {
        Some(1) => "(int8_t)",
        Some(2) => "(int16_t)",
        _ => "(int32_t)",
    };
    let sf_top: i64 = match sf_width {
        Some(1) => 7,
        Some(2) => 15,
        _ => 31,
    };
    let sf_of_difference = |a: &str, b: &str| -> String {
        format!("(({sf_utype})(({sf_utype})({a}) - ({sf_utype})({b})) >> {sf_top})")
    };
    let top_bit = |expr: &str| -> String { format!("(({sf_utype})({expr}) >> {sf_top})") };

    // _overflow_flag, the nested helper.
    let overflow_flag = || -> Option<String> {
        let t = sf_utype;
        let (a, b, rr, same_sign): (String, String, String, bool);
        if flag_setter == "cmp" {
            a = lhs_s.clone();
            b = rs.clone();
            rr = format!("({lhs_s}) - ({rs})");
            same_sign = false;
        } else if flag_setter == "sub" && rhs.as_deref() == Some("_fb") {
            a = "(_fa + _fb)".into();
            b = "_fb".into();
            rr = "_fa".into();
            same_sign = false;
        } else if flag_setter == "add" && rhs.as_deref() == Some("_fb") {
            a = "(_fa - _fb)".into();
            b = "_fb".into();
            rr = "_fa".into();
            same_sign = true;
        } else if matches!(flag_setter, "and" | "or" | "xor" | "test") {
            return Some("0".to_string());
        } else if lhs_s != "_fa" {
            return None;
        } else if flag_setter == "neg" {
            return Some(format!("(_fa == 0x{:X}u)", 1i64 << sf_top));
        } else if matches!(flag_setter, "adc" | "sbb") {
            return Some("_fb".to_string());
        } else if flag_setter == "shr" {
            return Some(top_bit("_fa << 1"));
        } else if matches!(flag_setter, "shl" | "sal") {
            return Some(format!("({} ^ (uint32_t)(_cf != 0))", top_bit("_fa")));
        } else if flag_setter == "sar" {
            return Some("0".to_string());
        } else {
            return None;
        }
        let mut signs = format!("(({t})({a}) ^ ({t})({b}))");
        if same_sign {
            signs = format!("(({t})~{signs})");
        }
        Some(format!("((({t})({signs} & (({t})({a}) ^ ({t})({rr})))) >> {sf_top})"))
    };

    if is(&["jo", "jno"]) {
        if let Some(of) = overflow_flag() {
            if jcc == "jo" {
                ret!(format!("({of} != 0)"));
            } else {
                ret!(format!("({of} == 0)"));
            }
        }
    }
    if matches!(flag_setter, "sub" | "add" | "and" | "or" | "xor")
        && lhs_s == "_fa"
        && is(&["jp", "jpe", "jnp", "jpo"])
    {
        if is(&["jp", "jpe"]) {
            ret!("RECOMP_PARITY8(_fa)");
        } else {
            ret!("(!RECOMP_PARITY8(_fa))");
        }
    }

    // bsf/bsr: ZF only.
    if matches!(flag_setter, "bsf" | "bsr") {
        if is(&["je", "jz", "sete", "setz"]) {
            ret!(format!("({lhs_s} == 0)"));
        }
        if is(&["jne", "jnz", "setne", "setnz"]) {
            ret!(format!("({lhs_s} != 0)"));
        }
        return None;
    }

    // cmp.
    if flag_setter == "cmp" {
        if let Some(m) = cmp_macro {
            ret!(format!("{m}({lhs_s}, {rs})"));
        }
        if jcc == "js" {
            ret!(format!("({} != 0)", sf_of_difference(&lhs_s, &rs)));
        }
        if jcc == "jns" {
            ret!(format!("({} == 0)", sf_of_difference(&lhs_s, &rs)));
        }
        if jcc == "jp" {
            ret!(format!("RECOMP_PARITY8(({lhs_s}) - ({rs}))"));
        }
        if jcc == "jnp" {
            ret!(format!("(!RECOMP_PARITY8(({lhs_s}) - ({rs})))"));
        }
        return None;
    }

    // test.
    if flag_setter == "test" {
        if let Some(m) = test_macro {
            ret!(format!("{m}({lhs_s}, {rs})"));
        }
        if let Some(m) = cmp_macro {
            ret!(format!("{m}({lhs_s} & {rs}, 0)"));
        }
        if jcc == "js" {
            ret!(format!("({sf_cast}(({lhs_s}) & ({rs})) < 0)"));
        }
        if jcc == "jns" {
            ret!(format!("({sf_cast}(({lhs_s}) & ({rs})) >= 0)"));
        }
        if jcc == "jo" {
            ret!("0");
        }
        if jcc == "jno" {
            ret!("1");
        }
        if jcc == "jp" {
            ret!(format!("RECOMP_PARITY8(({lhs_s}) & ({rs}))"));
        }
        if jcc == "jnp" {
            ret!(format!("(!RECOMP_PARITY8(({lhs_s}) & ({rs})))"));
        }
        return None;
    }

    // mul/imul.
    if matches!(flag_setter, "imul" | "mul") {
        if is(&["jo", "jb", "jnae", "jc"]) {
            ret!("(_fa != 0)");
        }
        if is(&["jno", "jae", "jnb", "jnc"]) {
            ret!("(_fa == 0)");
        }
        return None;
    }

    // PF, OF and the signed conditions of the result snapshot setters.
    if is_result_snapshot_setter(flag_setter) && lhs_s == "_fa" {
        if is(&["jp", "jpe"]) {
            ret!("RECOMP_PARITY8(_fa)");
        }
        if is(&["jnp", "jpo"]) {
            ret!("!RECOMP_PARITY8(_fa)");
        }
        if let Some(of) = overflow_flag() {
            let less = format!("((_fas < 0) != ({of} != 0))");
            let v = match jcc {
                "jo" => Some(format!("({of} != 0)")),
                "jno" => Some(format!("({of} == 0)")),
                "jl" | "jnge" => Some(less.clone()),
                "jge" | "jnl" => Some(format!("!{less}")),
                "jle" | "jng" => Some(format!("(_fa == 0 || {less})")),
                "jg" | "jnle" => Some(format!("(_fa != 0 && !{less})")),
                _ => None,
            };
            if let Some(v) = v {
                ret!(v);
            }
        }
    }

    // Carry conditions from _cf.
    if is_cf_tracked(flag_setter) {
        if is(&["jb", "jnae", "jc"]) {
            ret!("_cf");
        }
        if is(&["jae", "jnb", "jnc"]) {
            ret!("!_cf");
        }
        if is(&["jbe", "jna"]) {
            ret!(format!("(_cf || {lhs_s} == 0)"));
        }
        if is(&["ja", "jnbe"]) {
            ret!(format!("(!_cf && {lhs_s} != 0)"));
        }
    }

    // sub.
    if flag_setter == "sub" {
        if is(&["je", "jz"]) {
            ret!(format!("({lhs_s} == 0)"));
        }
        if is(&["jne", "jnz"]) {
            ret!(format!("({lhs_s} != 0)"));
        }
        if jcc == "js" {
            ret!(format!("({slhs} < 0)"));
        }
        if jcc == "jns" {
            ret!(format!("({slhs} >= 0)"));
        }
        if let (Some(m), true) = (cmp_macro, rhs_truthy) {
            ret!(format!("{m}((uint32_t){lhs_s} + (uint32_t){rs}, (uint32_t){rs})"));
        }
        if is(&["jb", "jnae"]) {
            ret!(format!("((uint32_t){lhs_s} + (uint32_t){rs} < (uint32_t){rs})"));
        }
        if is(&["jae", "jnb"]) {
            ret!(format!("((uint32_t){lhs_s} + (uint32_t){rs} >= (uint32_t){rs})"));
        }
        if is(&["jl", "jnge"]) {
            ret!(format!("({slhs} < 0)"));
        }
        if is(&["jge", "jnl"]) {
            ret!(format!("({slhs} >= 0)"));
        }
        if is(&["jle", "jng"]) {
            ret!(format!("({slhs} <= 0)"));
        }
        if is(&["jg", "jnle"]) {
            ret!(format!("({slhs} > 0)"));
        }
        return None;
    }

    // add.
    if flag_setter == "add" {
        if is(&["je", "jz"]) {
            ret!(format!("({lhs_s} == 0)"));
        }
        if is(&["jne", "jnz"]) {
            ret!(format!("({lhs_s} != 0)"));
        }
        if jcc == "js" {
            ret!(format!("({slhs} < 0)"));
        }
        if jcc == "jns" {
            ret!(format!("({slhs} >= 0)"));
        }
        if is(&["jb", "jnae", "jc"]) {
            ret!(format!("({lhs_s} < (uint32_t){rs})"));
        }
        if is(&["jae", "jnb", "jnc"]) {
            ret!(format!("({lhs_s} >= (uint32_t){rs})"));
        }
        if is(&["jl", "jnge"]) {
            ret!(format!("({slhs} < 0)"));
        }
        if is(&["jge", "jnl"]) {
            ret!(format!("({slhs} >= 0)"));
        }
        if is(&["jle", "jng"]) {
            ret!(format!("({slhs} <= 0)"));
        }
        if is(&["jg", "jnle"]) {
            ret!(format!("({slhs} > 0)"));
        }
        return None;
    }

    // adc/sbb.
    if matches!(flag_setter, "adc" | "sbb") {
        if is(&["je", "jz"]) {
            ret!(format!("({lhs_s} == 0)"));
        }
        if is(&["jne", "jnz"]) {
            ret!(format!("({lhs_s} != 0)"));
        }
        if jcc == "js" {
            ret!(format!("({slhs} < 0)"));
        }
        if jcc == "jns" {
            ret!(format!("({slhs} >= 0)"));
        }
        return None;
    }

    // and/or/xor.
    if matches!(flag_setter, "and" | "or" | "xor") {
        if is(&["je", "jz"]) {
            ret!(format!("({lhs_s} == 0)"));
        }
        if is(&["jne", "jnz"]) {
            ret!(format!("({lhs_s} != 0)"));
        }
        if is(&["js", "jl"]) {
            ret!(format!("({slhs} < 0)"));
        }
        if is(&["jns", "jge"]) {
            ret!(format!("({slhs} >= 0)"));
        }
        if jcc == "jle" {
            ret!(format!("({slhs} <= 0)"));
        }
        if jcc == "jg" {
            ret!(format!("({slhs} > 0)"));
        }
        if is(&["jb", "jnae"]) {
            ret!("0");
        }
        if is(&["jae", "jnb"]) {
            ret!("1");
        }
        if is(&["jbe", "jna"]) {
            ret!(format!("({lhs_s} == 0)"));
        }
        if is(&["ja", "jnbe"]) {
            ret!(format!("({lhs_s} != 0)"));
        }
        return None;
    }

    // dec/inc.
    if matches!(flag_setter, "dec" | "inc") {
        let lhs = "_fa";
        if is(&["jb", "jnae", "jc"]) {
            ret!("_cf");
        }
        if is(&["jae", "jnb", "jnc"]) {
            ret!("!_cf");
        }
        if is(&["ja", "jnbe"]) {
            ret!(format!("(!_cf && {lhs} != 0)"));
        }
        if is(&["jbe", "jna"]) {
            ret!(format!("(_cf || {lhs} == 0)"));
        }
        if is(&["je", "jz"]) {
            ret!(format!("({lhs} == 0)"));
        }
        if is(&["jne", "jnz"]) {
            ret!(format!("({lhs} != 0)"));
        }
        if jcc == "js" {
            ret!("(_fas < 0)");
        }
        if jcc == "jns" {
            ret!("(_fas >= 0)");
        }
        if is(&["jl", "jle", "jg", "jge"]) {
            let less = "((_fas < 0) != (_fb != 0))";
            match jcc {
                "jl" => ret!(less),
                "jle" => ret!(format!("({less} || _fa == 0)")),
                "jg" => ret!(format!("(!{less} && _fa != 0)")),
                _ => ret!(format!("!{less}")),
            }
        }
        if is(&["jo", "jno"]) {
            if jcc == "jo" {
                ret!("(_fb != 0)");
            } else {
                ret!("(_fb == 0)");
            }
        }
        if is(&["jp", "jpe", "jnp", "jpo"]) {
            if is(&["jp", "jpe"]) {
                ret!("RECOMP_PARITY8(_fa)");
            } else {
                ret!("!RECOMP_PARITY8(_fa)");
            }
        }
        return None;
    }
    // neg.
    if flag_setter == "neg" {
        if is(&["je", "jz"]) {
            ret!(format!("({lhs_s} == 0)"));
        }
        if is(&["jne", "jnz"]) {
            ret!(format!("({lhs_s} != 0)"));
        }
        if is(&["jbe", "jna"]) {
            ret!("1");
        }
        if is(&["ja", "jnbe"]) {
            ret!("0");
        }
        if is(&["jb", "jnae", "jc"]) {
            ret!(format!("({lhs_s} != 0)"));
        }
        if is(&["jae", "jnb", "jnc"]) {
            ret!(format!("({lhs_s} == 0)"));
        }
        if jcc == "js" {
            ret!(format!("({slhs} < 0)"));
        }
        if jcc == "jns" {
            ret!(format!("({slhs} >= 0)"));
        }
        if is(&["jg", "jnle"]) {
            ret!(format!("({slhs} > 0)"));
        }
        if is(&["jge", "jnl"]) {
            ret!(format!("({slhs} >= 0)"));
        }
        if is(&["jl", "jnge"]) {
            ret!(format!("({slhs} < 0)"));
        }
        if is(&["jle", "jng"]) {
            ret!(format!("({slhs} <= 0)"));
        }
        return None;
    }

    // shl/shr/sar and shld/shrd.
    if matches!(flag_setter, "shl" | "shr" | "sar" | "shld" | "shrd") {
        if is(&["je", "jz"]) {
            ret!(format!("({lhs_s} == 0)"));
        }
        if is(&["jne", "jnz"]) {
            ret!(format!("({lhs_s} != 0)"));
        }
        if jcc == "js" {
            ret!(format!("({slhs} < 0)"));
        }
        if jcc == "jns" {
            ret!(format!("({slhs} >= 0)"));
        }
        return None;
    }

    // rol/ror/rcl/rcr.
    if matches!(flag_setter, "rol" | "ror" | "rcl" | "rcr") {
        if is(&["jb", "jnae", "jc"]) {
            ret!("_cf");
        }
        if is(&["jae", "jnb", "jnc"]) {
            ret!("!_cf");
        }
        return None;
    }

    // bt/bts/btr/btc.
    if matches!(flag_setter, "bt" | "bts" | "btr" | "btc") {
        if is_bt_modify(flag_setter) {
            if is(&["jb", "jnae", "jc"]) {
                ret!("_cf");
            }
            if is(&["jae", "jnb", "jnc"]) {
                ret!("!_cf");
            }
            return None;
        }
        if rhs.is_none() {
            return None;
        }
        if n >= 2 && flag_ops[0].ty == OpType::Mem && flag_ops[1].ty != OpType::Imm {
            let base = fmt_mem(&flag_ops[0]);
            let off = fmt_operand_read(&flag_ops[1]);
            let bit = format!("((MEM32(({base}) + (((int32_t)({off}) >> 5) * 4)) >> (({off}) & 31)) & 1)");
            if is(&["jb", "jnae", "jc"]) {
                ret!(bit);
            }
            if is(&["jae", "jnb", "jnc"]) {
                ret!(format!("!{bit}"));
            }
            return None;
        }
        if is(&["jb", "jnae", "jc"]) {
            ret!(format!("(({lhs_s} >> ({rs} & 31)) & 1)"));
        }
        if is(&["jae", "jnb", "jnc"]) {
            ret!(format!("!(({lhs_s} >> ({rs} & 31)) & 1)"));
        }
        return None;
    }

    // cmpxchg.
    if matches!(flag_setter, "cmpxchg" | "cmpxchg8b") {
        if is(&["je", "jz"]) {
            ret!("(_fa == _fb)");
        }
        if is(&["jne", "jnz"]) {
            ret!("(_fa != _fb)");
        }
        return None;
    }

    // xadd.
    if flag_setter == "xadd" {
        if is(&["je", "jz"]) {
            ret!(format!("({lhs_s} == 0)"));
        }
        if is(&["jne", "jnz"]) {
            ret!(format!("({lhs_s} != 0)"));
        }
        if is(&["js", "jl", "jnge"]) {
            ret!(format!("({slhs} < 0)"));
        }
        if is(&["jns", "jge", "jnl"]) {
            ret!(format!("({slhs} >= 0)"));
        }
        if is(&["jle", "jng"]) {
            ret!(format!("({slhs} <= 0)"));
        }
        if is(&["jg", "jnle"]) {
            ret!(format!("({slhs} > 0)"));
        }
        return None;
    }

    // repe cmps / repne scas.
    if flag_setter.contains("cmps") || flag_setter.contains("scas") {
        if is(&["je", "jz"]) {
            ret!("(_flags != 0)");
        }
        if is(&["jne", "jnz"]) {
            ret!("(_flags == 0)");
        }
        if is(&["jb", "jnae", "jc"]) {
            ret!("_cf");
        }
        if is(&["jae", "jnb", "jnc"]) {
            ret!("!_cf");
        }
        if is(&["jbe", "jna"]) {
            ret!("(_cf || _flags != 0)");
        }
        if is(&["ja", "jnbe"]) {
            ret!("(!_cf && _flags == 0)");
        }
        return None;
    }

    None
}
