"""Run tools.recomp with Lifter.lift_instruction recorded.

usage: record.py <corpus.jsonl> <recomp args...>   (run from the toolkit, PYTHONPATH=it)
       record.py <corpus.jsonl> --pytest <pytest args...>   (the toolkit's own tests)

Three kinds of JSON line:

{"insn": ..., "state": ..., "out": [...]}
    One per distinct call: the instruction (its address kept, but not part
    of the key), the lifter's needs_cf and publishes_ebp, and the returned
    statements. A call whose output differs from an earlier call with the
    same key is written again, marked "conflict": the handler read
    something the key does not hold.
{"ctx": {...}}
    The lifter's whole-title tables (names, ABI, SEH and setjmp helpers,
    icall sites, the section table, the XBE), written before the first
    control-flow call of a Lifter and again when they change size.
{"fn": {...}}
    The per-function state the translator sets, written before the first
    control-flow call of each function.

Control-flow calls (call, ret, jmp, the conditional jumps and loops) read
both, so they are written every time, marked "ctl", and never deduplicated.
The recorded calls come from game code: keep them off any repository.
"""
import sys, json, atexit, collections, hashlib, os
out_path = sys.argv[1]
sys.argv = ["tools.recomp"] + sys.argv[2:]
PYTEST = sys.argv[1:2] == ["--pytest"]
from tools.recomp import lifter as L, config as C
from tools.recomp.disasm import COND_JUMPS

seen = {}
conflicts = collections.Counter()
calls = collections.Counter()
out = open(out_path, "w", encoding="utf-8", newline="\n")
CONTROL = {"call", "ret", "retn", "retf", "jmp"} | set(COND_JUMPS)

# The XBE named on the command line, if any: a lifter holding its bytes
# is recorded by path, not by content.
xbe_path = next((a for a in sys.argv[1:] if a.lower().endswith(".xbe")), None)
xbe_sha = None
if xbe_path and os.path.isfile(xbe_path):
    xbe_sha = hashlib.sha256(open(xbe_path, "rb").read()).hexdigest()


def ops_of(insn):
    g = lambda o, k, d=None: getattr(o, k, d)
    return [[o.type, g(o, "reg"), g(o, "imm"), g(o, "mem_base"), g(o, "mem_index"),
             g(o, "mem_scale", 1), g(o, "mem_disp", 0), g(o, "mem_size", 0), g(o, "mem_seg")]
            for o in insn.operands]


def addrs(s):
    return sorted(s or ())


def ctx_of(lf):
    xd = lf.xbe_data
    xbe = None
    if xd:
        if xbe_sha and hashlib.sha256(xd).hexdigest() == xbe_sha:
            xbe = {"path": os.path.abspath(xbe_path)}
        else:
            xbe = {"hex": bytes(xd).hex()}
    def name_pair(info):
        return [info.get("name"), info.get("wrapper_name")] if isinstance(info, dict) else [None, None]
    return {
        "func_db": {str(a): name_pair(i) for a, i in lf.func_db.items()},
        "label_db": {str(a): n for a, n in lf.label_db.items()},
        "abi_db": {str(a): [i.get("calling_convention", "cdecl"), i.get("estimated_params", 0)]
                   for a, i in lf.abi_db.items() if isinstance(i, dict)},
        "seh_prologs": addrs(lf.SEH_PROLOGS), "seh_epilog": lf.SEH_EPILOG,
        "seh_helpers": addrs(lf.SEH_HELPERS),
        "setjmp": lf.SETJMP_FN, "longjmp": lf.LONGJMP_FN,
        "manual_functions": addrs(lf.manual_functions),
        "icall_site_targets": {str(a): list(t) for a, t in (lf.icall_site_targets or {}).items()},
        "sections": [[s.name, s.va, s.va_size, s.raw_addr, s.raw_size, bool(s.is_code)]
                     for s in C._SECTIONS],
        "xbe": xbe,
    }


def fn_of(lf):
    return {
        "func_start": lf.func_start, "func_end": lf.func_end,
        "needs_cf": bool(lf.needs_cf), "publishes_ebp": bool(lf.publishes_ebp),
        "trace_exit_name": lf.trace_exit_name, "force_return_value": lf.force_return_value,
        "caller_cleanup_sites": addrs(lf.caller_cleanup_sites),
        "imm_code_refs": addrs(lf.imm_code_refs),
        "jump_table_targets": {str(a): list(t) for a, t in (lf.jump_table_targets or {}).items()},
        "flag_publish_sites": addrs(lf.flag_publish_sites),
        "flag_live_returns": addrs(lf.flag_live_returns),
    }


last_ctx = [None]
last_fn = [None]


def ctx_key(lf):
    # Tests build small images as bytearrays, edit them in place and free
    # them (ids get reused), so there the whole context is the key.
    if PYTEST:
        return json.dumps(ctx_of(lf), sort_keys=True)
    return (id(lf), len(lf.func_db), len(lf.label_db), len(lf.abi_db),
            len(lf.manual_functions), id(lf.icall_site_targets),
            len(lf.icall_site_targets or ()), id(C._SECTIONS), id(lf.xbe_data),
            lf.SETJMP_FN, lf.LONGJMP_FN, lf.SEH_EPILOG, len(lf.SEH_HELPERS))


def fn_key(lf):
    if PYTEST:
        return json.dumps(fn_of(lf), sort_keys=True)
    return (id(lf), lf.func_start, lf.func_end, lf.needs_cf, lf.publishes_ebp,
            lf.trace_exit_name, lf.force_return_value,
            id(lf.caller_cleanup_sites), len(lf.caller_cleanup_sites),
            id(lf.imm_code_refs), len(lf.imm_code_refs),
            id(lf.jump_table_targets), len(lf.jump_table_targets),
            id(lf.flag_publish_sites), id(lf.flag_live_returns))


orig = L.Lifter.lift_instruction
depth = [0]
# Some tests replace a lifter module function (test_fpu_branch stubs
# _fmt_mem) or a Lifter method on the instance; what the lifter returns
# then is not reproducible, so those calls are not recorded. Checked only
# under --pytest.
MODULE_FNS = {k: v for k, v in vars(L).items() if callable(v)}
patched = [0]


def stubbed(lifter):
    if PYTEST and (any(vars(L).get(k) is not v for k, v in MODULE_FNS.items())
                   or (lifter is not None
                       and any(callable(getattr(L.Lifter, k, None)) for k in vars(lifter)))):
        patched[0] += 1
        return True
    return False


def rec(self, insn):
    g = lambda k, d=None: getattr(insn, k, d)
    ctl = insn.mnemonic in CONTROL
    if ctl:
        # Before the call: the state it reads is the state going in.
        k = ctx_key(self)
        if k != last_ctx[0]:
            last_ctx[0] = k
            last_fn[0] = None
            out.write(json.dumps({"ctx": ctx_of(self)}) + "\n")
        k = fn_key(self)
        if k != last_fn[0]:
            last_fn[0] = k
            out.write(json.dumps({"fn": fn_of(self)}) + "\n")
    depth[0] += 1
    try:
        res = orig(self, insn)
    finally:
        depth[0] -= 1
    if stubbed(self):
        return res
    i = {"m": insn.mnemonic, "op_str": g("op_str", "") or "", "size": g("size", 0) or 0,
         "bytes": g("bytes_hex", "") or "", "lock": bool(g("lock", False)),
         "call_target": g("call_target"), "jump_target": g("jump_target"),
         "ops": ops_of(insn)}
    key_st = {"needs_cf": bool(self.needs_cf), "publishes_ebp": bool(self.publishes_ebp)}
    calls[insn.mnemonic] += 1
    if ctl:
        out.write(json.dumps({"insn": dict(i, address=g("address", 0) or 0), "state": key_st,
                              "nested": depth[0] > 0, "out": res, "ctl": True}) + "\n")
        return res
    key = json.dumps([i, key_st, depth[0]], sort_keys=True)
    prev = seen.get(key)
    if prev is None:
        seen[key] = res
        out.write(json.dumps({"insn": dict(i, address=g("address", 0) or 0), "state": key_st,
                              "nested": depth[0] > 0, "out": res}) + "\n")
    elif prev != res:
        conflicts[insn.mnemonic] += 1
        out.write(json.dumps({"insn": dict(i, address=g("address", 0) or 0), "state": key_st,
                              "nested": depth[0] > 0, "out": res, "conflict": True}) + "\n")
    return res


def flag_state_of(st):
    """lift_basic_block's flag state: None or (setter, [operands])."""
    if st is None:
        return None
    setter, ops = st
    class _I:  # ops_of reads .operands
        operands = ops
    return [setter, ops_of(_I)]


def insn_of(insn):
    g = lambda k, d=None: getattr(insn, k, d)
    return {"m": insn.mnemonic, "op_str": g("op_str", "") or "", "size": g("size", 0) or 0,
            "bytes": g("bytes_hex", "") or "", "lock": bool(g("lock", False)),
            "call_target": g("call_target"), "jump_target": g("jump_target"),
            "ops": ops_of(insn), "address": g("address", 0) or 0}


blocks_seen = set()


def rec_block(lifter, bb, flag_state=None):
    """RECORD_BLOCKS=1: one line per distinct lift_basic_block call."""
    k = ctx_key(lifter)
    if k != last_ctx[0]:
        last_ctx[0] = k
        last_fn[0] = None
        blocks_seen.clear()
        out.write(json.dumps({"ctx": ctx_of(lifter)}) + "\n")
    k = fn_key(lifter)
    if k != last_fn[0]:
        last_fn[0] = k
        blocks_seen.clear()
        out.write(json.dumps({"fn": fn_of(lifter)}) + "\n")
    stmts, out_state = orig_block(lifter, bb, flag_state)
    if stubbed(lifter):
        return stmts, out_state
    line = json.dumps({"block": {"start": bb.start, "insns": [insn_of(i) for i in bb.instructions],
                                 "flag_in": flag_state_of(flag_state)},
                       "out": stmts, "flag_out": flag_state_of(out_state)})
    # The translator's fixpoint lifts a block several times with the same
    # input; keep one.
    if line not in blocks_seen:
        blocks_seen.add(line)
        calls["block"] += 1
        out.write(line + "\n")
    return stmts, out_state


conds_seen = set()


def rec_cond(jcc, flag_setter, flag_ops):
    """RECORD_BLOCKS=1: one line per distinct _make_condition call."""
    res = orig_cond(jcc, flag_setter, flag_ops)
    if stubbed(None):
        return res
    line = json.dumps({"cond": [jcc, flag_setter, flag_state_of((flag_setter, flag_ops))[1]],
                       "out": list(res) if res else None})
    if line not in conds_seen:
        conds_seen.add(line)
        calls["cond"] += 1
        out.write(line + "\n")
    return res


def insn_full(i):
    """Every field of a disasm.Instruction."""
    d = insn_of(i)
    d.update(groups=list(getattr(i, "groups", ()) or ()), memory_refs=list(i.memory_refs),
             imm_values=list(i.imm_values), regs_written=list(i.regs_written))
    return d


dis_seen = set()


def rec_dis(name, orig_fn):
    """RECORD_DISASM=1: one line per distinct call of a Disassembler method:
    its arguments (the bytes it may read) and its result."""
    def wrapper(self, raw_or_insns, start_va, end_va, *rest, **kw):
        res = orig_fn(self, raw_or_insns, start_va, end_va, *rest, **kw)
        if name == "build_basic_blocks":
            extra, stop = (list(rest) + [None, ()])[:2]
            extra = kw.get("extra_leaders", extra)
            stop = kw.get("stop_mnemonics", stop)
            args = {"insns": [insn_full(i) for i in raw_or_insns], "start": start_va, "end": end_va,
                    "extra_leaders": sorted(extra or ()), "stop_mnemonics": sorted(stop or ())}
            outv = [[b.start, [i.address for i in b.instructions], list(b.successors)] for b in res]
        else:
            raw = bytes(raw_or_insns)
            size = end_va - start_va
            args = {"bytes": raw[:max(0, min(len(raw), size + 15))].hex(), "len": len(raw),
                    "start": start_va, "end": end_va}
            if name == "disassemble_function":
                resync = rest[0] if rest else kw.get("resync")
                args["resync"] = sorted(resync or ())
            elif name == "disassemble_cfg":
                entry = rest[0] if rest else kw.get("entry_points")
                stops = rest[1] if len(rest) > 1 else kw.get("stop_addresses")
                stop_m = rest[2] if len(rest) > 2 else kw.get("stop_mnemonics", ())
                args.update(entry_points=list(entry), stop_addresses=sorted(stops or ()),
                            stop_mnemonics=sorted(stop_m or ()))
            outv = [insn_full(i) for i in res]
        key = json.dumps([name, args], sort_keys=True)
        h = hashlib.blake2b(key.encode(), digest_size=16).digest()
        if h not in dis_seen:
            dis_seen.add(h)
            calls[name] += 1
            out.write(json.dumps({"dis": name, "args": args, "out": outv}) + "\n")
        return res
    return wrapper


def jsonable(v):
    """The translator's state as JSON: sets sorted, Instructions in full,
    int keys as strings (json does that), anything else by repr."""
    from tools.recomp import disasm as D
    if isinstance(v, D.Instruction):
        return insn_full(v)
    if isinstance(v, D.BasicBlock):
        return {"start": v.start, "insns": [i.address for i in v.instructions],
                "successors": list(v.successors)}
    if isinstance(v, (set, frozenset)):
        return sorted((jsonable(x) for x in v), key=lambda x: json.dumps(x, sort_keys=True))
    if isinstance(v, dict):
        return {str(k): jsonable(x) for k, x in v.items()}
    if isinstance(v, (list, tuple)):
        return [jsonable(x) for x in v]
    if v is None or isinstance(v, (bool, int, float, str)):
        return v
    if isinstance(v, (bytes, bytearray)):
        return {"sha256": hashlib.sha256(v).hexdigest(), "len": len(v)}
    return repr(v)


SKIP_STATE = {"disasm", "lifter", "xbe_data"}


def translator_state(ft):
    st = {k: jsonable(v) for k, v in vars(ft).items() if k not in SKIP_STATE}
    st["lifter"] = {k: jsonable(v) for k, v in vars(ft.lifter).items() if k != "xbe_data"}
    # What translate_function reads outside the object: config's section
    # table (from the XBE), the manual file's entry hooks, and the XBE.
    from tools.recomp import translator as T
    st["config"] = {"sections": [[x.name, x.va, x.va_size, x.raw_addr, x.raw_size, x.is_code]
                                 for x in C._SECTIONS],
                    "entry_hooks": sorted(T.ENTRY_HOOKS),
                    "xbe_path": os.path.abspath(xbe_path) if xbe_path else None,
                    "xbe_matches": bool(xbe_sha and hashlib.sha256(ft.xbe_data).hexdigest() == xbe_sha)}
    return st


first_tf = [True]


def rec_translate(orig_tf):
    """RECORD_TRANSLATE=1: the FunctionTranslator's state before and after
    the first translate_function call (discovery is done by then), and the
    C text of every call."""
    def wrapper(self, func_addr, func_info):
        if first_tf[0]:
            out.write(json.dumps({"state_pre": translator_state(self)}, sort_keys=True) + "\n")
        code = orig_tf(self, func_addr, func_info)
        if first_tf[0]:
            first_tf[0] = False
            out.write(json.dumps({"state_post": translator_state(self)}, sort_keys=True) + "\n")
        calls["translate_function"] += 1
        out.write(json.dumps({"tf": func_addr, "info": jsonable(func_info), "code": code}) + "\n")
        return code
    return wrapper


def rec_split(orig_split):
    """RECORD_SPLIT=1: every split_function call, (code, max_lines) ->
    (code, outcome)."""
    def wrapper(code, max_lines):
        res = orig_split(code, max_lines)
        calls["split_function"] += 1
        out.write(json.dumps({"split": [code, max_lines], "out": list(res)}) + "\n")
        return res
    return wrapper


if os.environ.get("RECORD_SPLIT") == "1":
    # The tests import it from function_split, the translator by name.
    from tools.recomp import function_split as FS
    FS.split_function = rec_split(FS.split_function)
    from tools.recomp import translator as T
    T.split_function = FS.split_function
elif os.environ.get("RECORD_TRANSLATE") == "1":
    from tools.recomp import translator as T
    T.FunctionTranslator.translate_function = rec_translate(T.FunctionTranslator.translate_function)
    # The state discovery leaves, at the end of BatchTranslator.__init__
    # (before __main__ pins names and the batch hands over the manual set).
    _orig_bt_init = T.BatchTranslator.__init__

    def _bt_init(self, *a, **k):
        _orig_bt_init(self, *a, **k)
        st = translator_state(self.translator)
        st["batch"] = {"title": self.title, "seh_prolog": self.seh_prolog,
                       "seh_epilog": self.seh_epilog, "icall_sites": jsonable(self.icall_sites)}
        out.write(json.dumps({"state_init": st}, sort_keys=True) + "\n")
    T.BatchTranslator.__init__ = _bt_init
    # The batch's own inputs, for the gen/ writer.
    _orig_split_batch = T.BatchTranslator.translate_batch_split

    def _bt_split(self, func_list, output_dir, chunk_size=1000, header_name="recomp_funcs.h",
                  prefix="recomp", verbose=False, manual=None):
        out.write(json.dumps({"batch_split": {
            "funcs": [[a, jsonable(i)] for a, i in func_list], "chunk_size": chunk_size,
            "header_name": header_name, "prefix": prefix, "manual": sorted(manual or ()),
            "entry_stubs": self.entry_stubs, "title": self.title,
            "output_dir": os.path.abspath(output_dir)}}) + "\n")
        return _orig_split_batch(self, func_list, output_dir, chunk_size, header_name,
                                 prefix, verbose, manual)
    T.BatchTranslator.translate_batch_split = _bt_split
elif os.environ.get("RECORD_DISASM") == "1":
    from tools.recomp import disasm as D
    for _n in ("disassemble_function", "scan_function", "disassemble_cfg", "build_basic_blocks"):
        setattr(D.Disassembler, _n, rec_dis(_n, getattr(D.Disassembler, _n)))
elif os.environ.get("RECORD_BLOCKS") == "1":
    from tools.recomp import translator as T
    orig_block = L.lift_basic_block
    L.lift_basic_block = T.lift_basic_block = rec_block
    orig_cond = L._make_condition
    L._make_condition = rec_cond
    MODULE_FNS.update(lift_basic_block=rec_block, _make_condition=rec_cond)
else:
    L.Lifter.lift_instruction = rec


def done():
    out.close()
    with open(out_path + ".stats.json", "w") as f:
        json.dump({"calls": calls, "distinct": len(seen), "conflicts": conflicts, "patched_skipped": patched[0]}, f, indent=1)


atexit.register(done)

if PYTEST:
    import pytest
    pytest.main(["-q", "-p", "no:cacheprovider"] + sys.argv[2:])
else:
    from tools.recomp.__main__ import main
    main()
