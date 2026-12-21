//! lifter.py's _func_ident and Lifter._call_target_name: how a guest
//! function's name becomes a C identifier.

use crate::lifter::Lifter;
use std::collections::HashSet;
use std::sync::OnceLock;

/// _FUNC_RESERVED_IDENT without the Win32 names: C keywords and the C
/// library names the generated code must not redefine.
const RESERVED: &[&str] = &[
    "asm", "auto", "break", "case", "char", "const", "continue", "default", "do", "double",
    "else", "enum", "extern", "float", "for", "goto", "if", "inline", "int", "long", "register",
    "restrict", "return", "short", "signed", "sizeof", "static", "struct", "switch", "typedef",
    "union", "unsigned", "void", "volatile", "while",
    "memchr", "memcmp", "memcpy", "memmove", "memset", "strcat", "strchr", "strcmp", "strcoll",
    "strcpy", "strcspn", "strerror", "strlen", "strncat", "strncmp", "strncpy", "strpbrk",
    "strrchr", "strspn", "strstr", "strtok", "strxfrm", "strdup", "strnlen",
    "acos", "asin", "atan", "atan2", "ceil", "cos", "cosh", "exp", "fabs", "floor", "fmod",
    "frexp", "ldexp", "log", "log10", "modf", "pow", "sin", "sinh", "sqrt", "tan", "tanh",
    "fpclassify", "isfinite", "isgreater", "isgreaterequal", "isinf", "isless", "islessequal",
    "islessgreater", "isnan", "isnormal", "isunordered", "signbit",
    "acosh", "asinh", "atanh", "cbrt", "copysign", "erf", "erfc", "exp2", "expm1", "fdim",
    "fma", "fmax", "fmin", "hypot", "ilogb", "lgamma", "llrint", "llround", "log1p", "log2",
    "logb", "lrint", "lround", "nan", "nearbyint", "nextafter", "nexttoward", "remainder",
    "remquo", "rint", "round", "scalbln", "scalbn", "tgamma", "trunc",
    "abort", "abs", "atexit", "atof", "atoi", "atol", "bsearch", "calloc", "div", "exit",
    "free", "getenv", "labs", "ldiv", "malloc", "mblen", "mbstowcs", "mbtowc", "onexit",
    "qsort", "rand", "realloc", "srand", "strtod", "strtol", "strtoul", "system", "wctomb",
    "wcstombs",
    "atoll", "llabs", "lldiv", "strtof", "strtold", "strtoll", "strtoull",
    "longjmp", "setjmp",
    "isatty",
];

/// data/win32_api_names.txt, the host's Win32 export names.
const WIN32_EXPORTS: &str = include_str!("../../recomp/data/win32_api_names.txt");

fn reserved() -> &'static HashSet<&'static str> {
    static SET: OnceLock<HashSet<&'static str>> = OnceLock::new();
    SET.get_or_init(|| {
        RESERVED
            .iter()
            .copied()
            .chain(WIN32_EXPORTS.lines().map(str::trim).filter(|l| !l.is_empty()))
            .collect()
    })
}

/// _func_ident: the C identifier for the recompiled function at addr.
pub fn func_ident(addr: u32, name: Option<&str>) -> String {
    let base = match name {
        Some(n) if !n.is_empty() => n.to_string(),
        _ => format!("sub_{addr:08X}"),
    };
    if reserved().contains(base.as_str()) {
        return format!("{base}_{addr:08X}");
    }
    base
}

impl Lifter {
    /// _call_target_name: func_db wins over label_db; recorded in
    /// referenced_calls.
    pub fn call_target_name(&mut self, addr: u32) -> String {
        let name: Option<String> = if let Some((name, wrapper)) = self.ctx.func_db.get(&addr) {
            // A wrapped body is named sub_X_gen; calls go to the wrapper.
            match wrapper.as_deref().filter(|w| !w.is_empty()) {
                Some(w) => Some(w.to_string()),
                None => name.clone(),
            }
        } else {
            self.ctx.label_db.get(&addr).cloned()
        };
        let ident = func_ident(addr, name.as_deref());
        self.referenced_calls.insert(addr, ident.clone());
        ident
    }
}
