//! tools/recomp/function_split.py in Rust: splits one generated C function that
//! is too long into chunk functions behind a dispatcher (--split-functions).
//!
//! Python `\s` also matches \x1c-\x1f (str.isspace), which Rust's does not:
//! every pattern spells its whitespace class `WS`, and str.strip is `py_*`.

use regex::{Captures, Regex};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::sync::LazyLock;

const WS: &str = r"[\s\x1c-\x1f]";
const TYPES: &str = r"(?:u?int(?:8|16|32|64)_t|int|unsigned|double|float)";
const EH_MARK_PREFIX: &str = "__recomp_eh_arm_";
/// A chunk ID is (chunk index + 1) << 16 | entry index within the chunk.
const CHUNK_SHIFT: u32 = 16;

static LABEL: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"^([A-Za-z_]\w*):").unwrap());
static GOTO: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(&format!(r"\bgoto{WS}+([A-Za-z_]\w*){WS}*;")).unwrap());
static HEAD: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(r"^void ([A-Za-z_]\w*)\(void\)$").unwrap());
static DECL: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(&format!(r"^{WS}*({TYPES}){WS}+(.*);{WS}*$")).unwrap());
static BODY_DECL: LazyLock<Regex> = LazyLock::new(|| {
    Regex::new(&format!(
        r"^{WS}*(?:static{WS}+|const{WS}+|volatile{WS}+)*{TYPES}\b[\s\x1c-\x1f*]+[A-Za-z_]"
    ))
    .unwrap()
});
static CODE_PARTS: LazyLock<Regex> = LazyLock::new(|| {
    Regex::new(r#"(/\*.*?\*/|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')"#).unwrap()
});
static ELSE: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"^else\b").unwrap());
static EH_ARM: LazyLock<Regex> = LazyLock::new(|| {
    Regex::new(&format!(
        r"^{WS}*if \(setjmp\(\*recomp_cxx_eh_arm\(([^()]*)\)\)\) \{{ (.*) \}}{WS}*(?:/\*.*\*/)?{WS}*$"
    ))
    .unwrap()
});
static IDENT: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"\A[A-Za-z_]\w*\z").unwrap());
static ENTRY_GOTO: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(&format!(r"\A{WS}*goto{WS}+([A-Za-z_]\w*){WS}*;{WS}*\z")).unwrap());
static EH_MARKED: LazyLock<Regex> = LazyLock::new(|| {
    Regex::new(&format!(r"\A{WS}*{EH_MARK_PREFIX}([0-9]+)__;\z")).unwrap()
});

type R<T> = Result<T, String>;

fn py_space(c: char) -> bool {
    c.is_whitespace() || ('\x1c'..='\x1f').contains(&c)
}
/// Python `str.strip()`.
fn py_strip(s: &str) -> &str {
    s.trim_matches(py_space)
}
/// Python `str.lstrip()`.
fn py_lstrip(s: &str) -> &str {
    s.trim_start_matches(py_space)
}
/// Python `str.rstrip()`.
fn py_rstrip(s: &str) -> &str {
    s.trim_end_matches(py_space)
}

/// `LABEL.match(line)` group 1: the regex's `(?!:)` checked by hand.
fn label_of(line: &str) -> Option<&str> {
    let c = LABEL.captures(line)?;
    if line[c.get(0)?.end()..].starts_with(':') {
        return None;
    }
    Some(c.get(1)?.as_str())
}

/// `_group1(LABEL, ...)`.
fn label_group1(line: &str, why: &str) -> R<String> {
    label_of(line).map(str::to_string).ok_or_else(|| why.to_string())
}

/// `_code_only`: comments and string literals blanked out.
fn code_only(line: &str) -> String {
    let mut out = String::with_capacity(line.len());
    let mut pos = 0;
    for m in CODE_PARTS.find_iter(line) {
        out.push_str(&line[pos..m.start()]);
        out.extend(std::iter::repeat_n(' ', m.as_str().chars().count()));
        pos = m.end();
    }
    out.push_str(&line[pos..]);
    out
}

/// `_sub_code`: re.sub over the code of a line, comments and strings alone.
fn sub_code(pattern: &Regex, repl: &dyn Fn(&Captures) -> String, line: &str) -> String {
    let mut out = String::new();
    let mut pos = 0;
    for m in CODE_PARTS.find_iter(line) {
        out.push_str(&pattern.replace_all(&line[pos..m.start()], |c: &Captures| repl(c)));
        out.push_str(m.as_str());
        pos = m.end();
    }
    out.push_str(&pattern.replace_all(&line[pos..], |c: &Captures| repl(c)));
    out
}

/// `_split_top`: split at `sep` outside parentheses.
fn split_top(text: &str, sep: char) -> Vec<String> {
    let mut depth = 0i64;
    let mut part = String::new();
    let mut parts = Vec::new();
    for ch in text.chars() {
        depth += (ch == '(') as i64 - (ch == ')') as i64;
        if ch == sep && depth == 0 {
            parts.push(std::mem::take(&mut part));
        } else {
            part.push(ch);
        }
    }
    parts.push(part);
    parts
}

/// `_locals`: (type, name) of every prologue variable; None when a
/// declaration has a form this pass does not understand.
fn locals(prologue: &[String]) -> Option<Vec<(String, String)>> {
    let mut out = Vec::new();
    for line in prologue {
        let co = code_only(line);
        let code = py_strip(&co);
        if code.is_empty() || code.starts_with('#') || code.starts_with("extern ") {
            continue;
        }
        let Some(m) = DECL.captures(code) else {
            if BODY_DECL.is_match(code) {
                return None;
            }
            continue;
        };
        for part in split_top(&m[2], ',') {
            let name = py_strip(part.split('=').next().unwrap());
            if !IDENT.is_match(name) {
                return None;
            }
            out.push((m[1].to_string(), name.to_string()));
        }
    }
    Some(out)
}

type Parsed = (Vec<String>, Vec<String>, Vec<String>, Vec<String>, Vec<String>, String);

/// `_parse`: (header, prologue, body, epilogue, tail, name).
fn parse(code: &str) -> R<Parsed> {
    let lines: Vec<String> = code.split('\n').map(str::to_string).collect();
    let nohead = || "no function head".to_string();
    let head = lines.iter().position(|l| HEAD.is_match(l)).ok_or_else(nohead)?;
    if head + 1 >= lines.len() || lines[head + 1] != "{" {
        return Err(nohead());
    }
    let name = HEAD.captures(&lines[head]).ok_or_else(nohead)?[1].to_string();
    // Python's max() of an empty sequence raises ValueError (not caught).
    let close = lines.iter().rposition(|l| l == "}").expect("max() arg is an empty sequence");
    let inner: &[String] = if head + 2 <= close { &lines[head + 2..close] } else { &[] };
    let first = inner
        .iter()
        .position(|l| label_of(l).is_some())
        .ok_or_else(|| "no label".to_string())?;
    let (prologue, body) = (&inner[..first], &inner[first..]);
    let mut end = body.len();
    while end > 0 && (py_strip(&body[end - 1]).is_empty() || py_strip(&body[end - 1]).starts_with("#undef")) {
        end -= 1;
    }
    Ok((
        lines[..head].to_vec(),
        prologue.to_vec(),
        body[..end].to_vec(),
        body[end..].to_vec(),
        lines[close..].to_vec(),
        name,
    ))
}

/// `_cut_points`: body line indices before which a cut is allowed, each
/// marked true when the line is a label.
fn cut_points(body: &[String]) -> R<BTreeMap<usize, bool>> {
    let mut cuts = BTreeMap::new();
    let (mut depth, mut prev_done) = (0i64, false);
    for (i, line) in body.iter().enumerate() {
        let co = code_only(line);
        let code = py_strip(&co);
        if code.starts_with('#') {
            return Err("preprocessor line in body".into());
        }
        if depth == 0 && BODY_DECL.is_match(code) {
            return Err("declaration in body".into());
        }
        if depth == 0 && prev_done && !code.is_empty() && !ELSE.is_match(code) {
            cuts.insert(i, label_of(line).is_some());
        }
        depth += code.matches('{').count() as i64 - code.matches('}').count() as i64;
        if depth < 0 {
            return Err("unbalanced braces".into());
        }
        if !code.is_empty() {
            prev_done = depth == 0 && (code.ends_with(';') || code.ends_with('}'));
        }
    }
    if depth != 0 {
        return Err("unbalanced braces".into());
    }
    Ok(cuts)
}

/// `_choose_cuts`: cut positions, each chunk aiming at `chunk` lines.
fn choose_cuts(
    body: &[String],
    cuts: &BTreeMap<usize, bool>,
    labels: &HashMap<String, usize>,
    chunk: i64,
) -> Vec<usize> {
    let n = body.len();
    let mut back = vec![0i64; n + 2];
    let mut fwd = vec![0i64; n + 2];
    for (g, line) in body.iter().enumerate() {
        for c in GOTO.captures_iter(&code_only(line)) {
            let Some(&t) = labels.get(&c[1]) else { continue };
            let (lo, hi) = (g.min(t), g.max(t));
            let arr = if t <= g { &mut back } else { &mut fwd };
            arr[lo + 1] += 1;
            arr[hi + 1] -= 1;
        }
    }
    for arr in [&mut back, &mut fwd] {
        for i in 1..=n {
            arr[i] += arr[i - 1];
        }
    }
    let n = n as i64;
    let mut chosen = Vec::new();
    let mut start = 0i64;
    while n - start > chunk * 3 / 2 {
        let target = start + chunk;
        let lo = start + (chunk / 2).max(1);
        let hi = (start + chunk * 3 / 2).min(n - chunk / 2);
        let mut window: Vec<usize> = cuts
            .keys()
            .copied()
            .filter(|&c| lo <= c as i64 && c as i64 <= hi)
            .collect();
        if window.is_empty() {
            let later = cuts
                .keys()
                .copied()
                .find(|&c| c as i64 > start && n - c as i64 >= chunk / 2);
            let Some(c) = later else { break };
            window = vec![c];
        }
        let best = *window
            .iter()
            .min_by_key(|&&c| {
                let score = back[c] * 1000
                    + fwd[c] * 4
                    + if cuts[&c] { 0 } else { 2 }
                    + (c as i64 - target).abs() * 8 / chunk;
                (score, c)
            })
            .unwrap();
        chosen.push(best);
        start = best as i64;
    }
    chosen
}

/// `split_function`: (code, outcome); outcome is "small", "split:<chunks>:<cross>"
/// or "whole:<reason>".
pub fn split_function(code: &str, max_lines: usize) -> (String, String) {
    if max_lines == 0 || code.matches('\n').count() <= max_lines {
        return (code.to_string(), "small".to_string());
    }
    match split(code, max_lines) {
        Ok(r) => r,
        Err(e) => (code.to_string(), format!("whole:{e}")),
    }
}

/// `_split`.
fn split(code: &str, max_lines: usize) -> R<(String, String)> {
    let (header, mut prologue, body, epilogue, tail, name) = parse(code)?;
    // C++ EH arms: a marker statement, then the label the arm resumes at.
    let mut arms: Vec<(String, String)> = Vec::new();
    let mut marked: Vec<String> = Vec::new();
    for line in &body {
        match EH_ARM.captures(line) {
            Some(m) if !m[2].contains("setjmp") => {
                marked.push(format!("    {EH_MARK_PREFIX}{}__;", arms.len()));
                marked.push(format!("{name}_eh{}: ;", arms.len()));
                arms.push((m[1].to_string(), m[2].to_string()));
            }
            _ => marked.push(line.clone()),
        }
    }
    let mut body = marked;
    if prologue.iter().chain(body.iter()).any(|l| l.contains("setjmp")) {
        return Err("setjmp".into());
    }
    let vars = locals(&prologue).ok_or_else(|| "prologue declaration".to_string())?;
    let names: Vec<&str> = vars.iter().map(|(_, v)| v.as_str()).collect();
    let addr_res: Vec<Regex> = names
        .iter()
        .map(|v| Regex::new(&format!(r"&{WS}*{}\b", regex::escape(v))).unwrap())
        .collect();
    for line in &body {
        let text = code_only(line);
        if !text.contains('&') {
            continue;
        }
        for (v, rx) in names.iter().zip(&addr_res) {
            for m in rx.find_iter(&text) {
                // Only a call argument (RC_ROT's &_cf) is safe.
                let prev = py_rstrip(&text[..m.start()]).chars().last();
                let next = text[m.start() + 1..].chars().next();
                if prev == Some('&') || next == Some('&') {
                    continue; // &&
                }
                match prev {
                    None => continue, // "" in "_]" is true in Python
                    Some(p) if p.is_alphanumeric() || p == '_' || p == ']' => continue,
                    Some('(') | Some(',') => {}
                    Some(_) => return Err(format!("address of {v}")),
                }
            }
        }
    }

    // Entry variants (entry_stub) start with a jump to their entry label.
    let mut entry_label: Option<String> = None;
    while prologue.last().is_some_and(|l| py_strip(l).is_empty()) {
        prologue.pop();
    }
    if let Some(last) = prologue.last() {
        if let Some(m) = ENTRY_GOTO.captures(last) {
            entry_label = Some(m[1].to_string());
            prologue.pop();
        }
    }

    let cuts = cut_points(&body)?;
    let mut labels: HashMap<String, usize> = HashMap::new();
    for (i, line) in body.iter().enumerate() {
        if let Some(l) = label_of(line) {
            labels.insert(l.to_string(), i);
        }
    }
    // The chunk's entry switch jumps to the resume label: it must be at
    // function level.
    let mut catch_targets: Vec<String> = Vec::new();
    for (a, (_, catch)) in arms.iter().enumerate() {
        if !cuts.contains_key(&labels[&format!("{name}_eh{a}")]) {
            return Err("C++ EH arm in a block".into());
        }
        for c in GOTO.captures_iter(&code_only(catch)) {
            if !labels.contains_key(&c[1]) {
                return Err("catch target missing".into());
            }
            catch_targets.push(c[1].to_string());
        }
    }
    let chunk = (max_lines / 2).max(1);
    let chosen = choose_cuts(&body, &cuts, &labels, chunk as i64);
    if chosen.is_empty() {
        return Err("no cut point".into());
    }

    // A cut that is not at a label gets one.
    let mut placed = Vec::new();
    let mut shift = 0usize;
    for (k, &c0) in chosen.iter().enumerate() {
        let at_label = cuts[&c0];
        let c = c0 + shift;
        if !at_label {
            let lab = format!("{name}_split{}", k + 1);
            body.insert(c, format!("{lab}: ;"));
            for v in labels.values_mut() {
                if *v >= c {
                    *v += 1;
                }
            }
            labels.insert(lab, c);
            shift += 1;
        }
        placed.push(c);
    }
    let mut bounds = vec![0usize];
    bounds.extend(&placed);
    bounds.push(body.len());
    let chunks: Vec<&[String]> = (0..bounds.len() - 1).map(|k| &body[bounds[k]..bounds[k + 1]]).collect();
    let chunk_of: HashMap<&str, usize> = labels
        .iter()
        .map(|(lab, &i)| {
            let k = (0..chunks.len()).find(|&k| bounds[k] <= i && i < bounds[k + 1]).unwrap();
            (lab.as_str(), k)
        })
        .collect();

    let mut entries: Vec<BTreeSet<String>> = vec![BTreeSet::new(); chunks.len()];
    for (k, ch) in chunks.iter().enumerate() {
        entries[k].insert(label_group1(&ch[0], "chunk without a label")?);
    }
    if let Some(el) = &entry_label {
        let Some(&k) = chunk_of.get(el.as_str()) else {
            return Err("entry label missing".into());
        };
        entries[k].insert(el.clone());
    }
    let eh_labels: Vec<String> = (0..arms.len()).map(|a| format!("{name}_eh{a}")).collect();
    for t in catch_targets.iter().chain(eh_labels.iter()) {
        entries[chunk_of[t.as_str()]].insert(t.clone());
    }
    let mut cross = 0;
    for (k, ch) in chunks.iter().enumerate() {
        for line in ch.iter() {
            for c in GOTO.captures_iter(&code_only(line)) {
                if let Some(&ck) = chunk_of.get(&c[1]) {
                    if ck != k {
                        entries[ck].insert(c[1].to_string());
                        cross += 1;
                    }
                }
            }
        }
    }
    let mut ids: HashMap<&str, u64> = HashMap::new();
    for (k, labs) in entries.iter().enumerate() {
        if labs.len() >= 1 << CHUNK_SHIFT {
            return Err("too many entries".into());
        }
        let mut sorted: Vec<&String> = labs.iter().collect();
        sorted.sort_by_key(|x| labels[x.as_str()]);
        for (j, lab) in sorted.into_iter().enumerate() {
            ids.insert(lab.as_str(), (((k + 1) as u64) << CHUNK_SHIFT) | j as u64);
        }
    }
    let eid = |lab: &str| format!("0x{:X}u", ids[lab]);

    let st = format!("{name}_st");
    let store: String = names.iter().map(|v| format!("_s->{v} = {v}; ")).collect();
    let mut defines: Vec<&String> = Vec::new();
    let mut keep: Vec<&String> = Vec::new();
    let mut cont = false;
    for line in &prologue {
        if cont || py_lstrip(line).starts_with('#') {
            defines.push(line);
            cont = py_rstrip(line).ends_with('\\');
        } else {
            keep.push(line);
        }
    }
    let undefs: Vec<&String> = epilogue.iter().filter(|l| py_strip(l).starts_with("#undef")).collect();
    let rest: Vec<&String> = epilogue.iter().filter(|l| !py_strip(l).starts_with("#undef")).collect();

    let mut out: Vec<String> = header;
    let note = format!(" * Split into {} chunks (--split-functions)", chunks.len());
    if let Some(close) = out.iter().rposition(|l| py_strip(l) == "*/") {
        out.insert(close, note);
    }
    out.push(format!(
        "struct {st} {{ uint32_t next; {}}};",
        vars.iter().map(|(t, v)| format!("{t} {v}; ")).collect::<String>()
    ));
    for k in 0..chunks.len() {
        out.push(format!("static RECOMP_NOINLINE void {name}_c{k}(struct {st} *_s);"));
    }
    out.extend(defines.into_iter().cloned());
    out.push(format!("void {name}(void)"));
    out.push("{".into());
    out.extend(keep.into_iter().cloned());
    let first = match &entry_label {
        Some(l) => l.clone(),
        None => label_group1(&chunks[0][0], "chunk without a label")?,
    };
    out.push(format!(
        "    struct {st} _st = {{ {}{} }};",
        eid(&first),
        names.iter().map(|v| format!(", {v}")).collect::<String>()
    ));
    out.push("    while (_st.next) {".into());
    out.push(format!("        switch (_st.next >> {CHUNK_SHIFT}) {{"));
    for k in 0..chunks.len() {
        out.push(format!("        case {}u: {name}_c{k}(&_st); break;", k + 1));
    }
    // The dispatcher's catch reads and writes the locals in _st.
    let in_st: Option<Regex> = if names.is_empty() {
        None
    } else {
        let alt: Vec<String> = names.iter().map(|v| regex::escape(v)).collect();
        Some(Regex::new(&format!(r"\b({})\b", alt.join("|"))).unwrap())
    };
    let catch_goto = |m: &Captures| format!("{{ _st.next = {}; break; }}", eid(&m[1]));
    let in_st_repl = |m: &Captures| format!("_st.{}", &m[1]);
    for (a, (arg, catch)) in arms.iter().enumerate() {
        let (mut arg, mut catch) = (arg.clone(), catch.clone());
        if let Some(rx) = &in_st {
            arg = sub_code(rx, &in_st_repl, &arg);
            catch = sub_code(rx, &in_st_repl, &catch);
        }
        catch = sub_code(&GOTO, &catch_goto, &catch);
        out.push(format!(
            "        case {}u:  /* C++ EH frame: catch resumes here */",
            chunks.len() + 1 + a
        ));
        out.push(format!("            if (setjmp(*recomp_cxx_eh_arm({arg}))) {{ {catch} }}"));
        out.push(format!("            _st.next = {}; break;", eid(&format!("{name}_eh{a}"))));
    }
    out.push("        default: return;".into());
    out.push("        }".into());
    out.push("    }".into());
    out.push("}".into());
    out.push(String::new());

    for (k, ch) in chunks.iter().enumerate() {
        out.push(format!("static RECOMP_NOINLINE void {name}_c{k}(struct {st} *_s)"));
        out.push("{".into());
        if !vars.is_empty() {
            out.push(format!(
                "    {}",
                vars.iter().map(|(t, v)| format!("{t} {v} = _s->{v};")).collect::<Vec<_>>().join(" ")
            ));
        }
        out.push("    uint32_t _entry = _s->next;".into());
        out.push("    _s->next = 0;".into());
        out.push("    switch (_entry) {".into());
        let mut labs: Vec<&String> = entries[k].iter().collect();
        labs.sort_by_key(|x| labels[x.as_str()]);
        for lab in labs {
            out.push(format!("    case {}: goto {lab};", eid(lab)));
        }
        out.push("    default: return;".into());
        out.push("    }".into());

        let jump = |m: &Captures| {
            let t = &m[1];
            match chunk_of.get(t) {
                Some(&ck) if ck != k => format!("{{ {store}_s->next = {}; return; }}", eid(t)),
                _ => m[0].to_string(),
            }
        };
        for line in ch.iter() {
            if let Some(m) = EH_MARKED.captures(line) {
                let arm_id = ((chunks.len() + 1 + m[1].parse::<usize>().unwrap()) as u64) << CHUNK_SHIFT;
                out.push(format!("    {{ {store}_s->next = 0x{arm_id:X}u; return; }}"));
                continue;
            }
            out.push(sub_code(&GOTO, &jump, line));
        }
        if k + 1 < chunks.len() {
            let nxt = label_group1(&chunks[k + 1][0], "chunk without a label")?;
            out.push(format!("    {store}_s->next = {}; return;", eid(&nxt)));
        }
        out.push("}".into());
        out.push(String::new());
    }
    out.extend(rest.into_iter().cloned());
    out.extend(undefs.into_iter().cloned());
    // The original closing brace is replaced by the chunks; keep what follows.
    out.extend(tail.into_iter().skip(1));
    Ok((out.join("\n"), format!("split:{}:{}", chunks.len(), cross)))
}
