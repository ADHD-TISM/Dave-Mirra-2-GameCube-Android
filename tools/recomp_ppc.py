"""Static recompiler: GameCube DOL (Gekko PowerPC) -> C.

usage: python -I recomp_ppc.py main.dol OUTDIR [--extra extra.txt] [--per-file N]

Writes OUTDIR/ppc_NNN.c (one C function per guest function), OUTDIR/functable.c
(sorted guest address -> host function, for indirect calls) and OUTDIR/report.txt.
extra.txt: one hex address per line, forced function starts (fed by runtime misses).
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ppcdis import decode, load_dol, fmt  # noqa: E402

HOOKS = {}  # guest addr -> C name called instead, at direct call sites only
# Game-specific OS functions (GBXE51). REPLACE: the whole function body becomes the HLE call.
REPLACE = {0x800fc6a8: "hle_OSLoadContext", 0x800fcb10: "hle_OSSwitchFPUContext", 0x800fcbdc: "hle_OSReport",
           0x800ff6f8: "hle_OSResetSystem", 0x800ff9d8: "hle_OSGetResetButtonState",
           0x8010548c: "hle_AI_SRC_INIT"}
# NATIVE: C helper tried first (returns 1 when it did the job); else the original, kept as f_X_orig.
NATIVE = {0x800e115c: "native_div2u", 0x800e1248: "native_div2i"}
# Loops that only wait: look for interrupts every turn (and sleep a moment on Android, thread.c).
# 801021cc: SelectThread with nothing runnable. 800c8350: the movie player polling OSGetTime until the
# next frame is due (menus and movies spun a core at 100%).
IDLE_LOOPS = {0x801021cc, 0x800c8350}
PRE = {0x800fc7ac: "hle_pre_OSInitContext"}   # HLE call, then the original body
SAVE_CTX = 0x800fc628                          # OSSaveContext: call sites become resume points


class Image:
    def __init__(self, path):
        self.secs, self.bss, self.entry = load_dol(path)
        self.text = [(b, d) for t, b, d in self.secs if t]
        self.data = [(b, d) for t, b, d in self.secs if not t]
        self.ins = {}
        for b, d in self.text:
            for k in range(0, len(d), 4):
                a = b + k
                self.ins[a] = decode(struct.unpack(">I", d[k:k + 4])[0], a)

    def is_text(self, a):
        return a in self.ins

    def word(self, a):
        for b, d in self.secs_all():
            if b <= a < b + len(d) - 3:
                return struct.unpack(">I", d[a - b:a - b + 4])[0]
        return None

    def secs_all(self):
        return [(b, d) for _, b, d in self.secs]


def jump_table(img, a):
    """Targets of the bctr at a: lwzx from a table whose base register is built by
    addis/addi (possibly hoisted far above a loop); bound from the cmpli before it."""
    lwzx = idx = None
    bound = None
    for k in range(1, 12):
        x = img.ins.get(a - 4 * k)
        if x is None:
            break
        if x.op == "lwzx" and lwzx is None:
            lwzx = x
        elif x.op == "rlwinm" and lwzx is not None and idx is None and x.ra in (lwzx.ra, lwzx.rb):
            idx = x.ra
        elif x.op == "cmpli" and bound is None:
            bound = x.uimm + 1
    if lwzx is None:
        return None
    bases = [r for r in (lwzx.ra, lwzx.rb) if r != idx and r != 0]
    if len(bases) != 1:
        return None
    base_reg = bases[0]
    def dest(x):
        if x.op in ("ori", "oris", "or", "rlwinm", "and", "xor", "andi_"):
            return x.ra
        if x.op in ("addi", "addis", "lwz", "lwzx", "mfspr", "add", "subf", "lbz", "lhz"):
            return x.rd
        return None

    def defn(reg, start):   # nearest earlier instruction writing reg (linear scan; base may be hoisted)
        for k in range(1, 512):
            x = img.ins.get(start - 4 * k)
            if x is None or x.op in ("bclr",) and x.bo & 0x14 == 0x14:
                return None
            if dest(x) == reg:
                return x
        return None

    hi = lo = None
    x = defn(base_reg, lwzx.addr)
    if x is not None and x.op in ("addi", "ori") and x.ra != 0:
        lo = x.simm if x.op == "addi" else x.uimm
        y = defn(x.ra, x.addr)
        if y is not None and y.op == "addis" and y.ra == 0:
            hi = y.simm
    if hi is None or lo is None:
        return None
    base = ((hi << 16) + lo) & 0xFFFFFFFF
    out = []
    for n in range(bound or 4096):
        w = img.word(base + 4 * n)
        if w is None or not img.is_text(w):
            break
        out.append(w)
    return out or None


def find_functions(img, extra):
    starts = {img.entry} | set(extra)
    for x in img.ins.values():
        if x.op == "b" and x.lk:
            starts.add(x.target)
    # function pointers in data: words pointing at text, 4-aligned
    dptrs = set()
    for b, d in img.data:
        for k in range(0, len(d) - 3, 4):
            w = struct.unpack(">I", d[k:k + 4])[0]
            if img.is_text(w):
                dptrs.add(w)
    # also lis/addi pairs in code that build a text address (callbacks passed in registers)
    lis = {}
    for a in sorted(img.ins):
        x = img.ins[a]
        if x.op == "addis" and x.ra == 0:
            lis[x.rd] = (a, x.simm << 16)
        elif x.op in ("addi", "ori") and x.ra in lis and a - lis[x.ra][0] < 64:
            v = (lis[x.ra][1] + (x.simm if x.op == "addi" else x.uimm)) & 0xFFFFFFFF
            if img.is_text(v):
                dptrs.add(v)
    starts = {s for s in starts if img.is_text(s)}
    tables = {}
    for a, x in img.ins.items():
        if x.op == "bcctr" and not x.lk and x.bo & 0x14 == 0x14:
            t = jump_table(img, a)
            if t:
                tables[a] = t
    targets = set().union(*tables.values()) if tables else set()
    dptrs -= targets
    for _ in range(8):
        bodies = {}
        owner = {}
        for s in sorted(starts):
            body, work = set(), [s]
            while work:
                a = work.pop()
                if a in body or not img.is_text(a) or (a != s and a in starts):
                    continue
                body.add(a)
                x = img.ins[a]
                if x.op is None:
                    continue
                if x.op == "b" and not x.lk:
                    if x.target not in starts:
                        work.append(x.target)
                    continue
                if x.op == "bc":
                    work.append(x.target)
                if x.op == "bcctr" and not x.lk and x.bo & 0x14 == 0x14:
                    work.extend(tables.get(a, ()))
                    continue
                if x.op == "rfi" or (x.op == "bclr" and not x.lk and x.bo & 0x14 == 0x14):
                    continue
                if x.op == "bcctr" and not x.lk:
                    continue
                work.append(a + 4)
            bodies[s] = body
            for a in body:
                owner.setdefault(a, s)
        new = {p for p in dptrs if p not in owner and p not in starts}
        # an address right after a function's last instruction that nothing reached
        if not new:
            break
        starts |= new
    return starts, bodies, tables, dptrs


def r(n):
    return f"P.r[{n}]"


def ra0(x):
    return "0" if x.ra == 0 else r(x.ra)


def emit_ins(x, img, fstart, body, starts, tables, labels):
    """C statements for one instruction (list of lines)."""
    o = x.op
    nxt = x.addr + 4
    rd, ra, rb = x.rd, x.ra, x.rb
    L = []
    cr0 = lambda reg: f"CR_S(0, (int32_t){r(reg)}, 0);"  # noqa: E731

    def goto_or_call(t):
        if t in body and t in labels:
            return [f"goto L_{t:08x};"]
        if t in starts:
            return [f"f_{t:08x}(); return;"]
        return [f"ppc_bad_branch(0x{x.addr:08x}u, 0x{t:08x}u); return;"]

    # ---- integer immediate
    if o == "addi":
        L.append(f"{r(rd)} = {ra0(x)} + (uint32_t){x.simm};")
    elif o == "addis":
        L.append(f"{r(rd)} = {ra0(x)} + 0x{(x.simm << 16) & 0xFFFFFFFF:x}u;")
    elif o in ("addic", "addic_"):
        L.append(f"{{ uint64_t t = (uint64_t){r(ra)} + (uint32_t){x.simm}; {r(rd)} = (uint32_t)t; P.ca = (uint32_t)(t >> 32); }}")
        if o == "addic_":
            L.append(cr0(rd))
    elif o == "subfic":
        L.append(f"{{ uint64_t t = (uint64_t)(uint32_t)~{r(ra)} + (uint32_t){x.simm} + 1; {r(rd)} = (uint32_t)t; P.ca = (uint32_t)(t >> 32); }}")
    elif o == "mulli":
        L.append(f"{r(rd)} = (uint32_t)((int32_t){r(ra)} * {x.simm});")
    elif o == "cmpi":
        L.append(f"CR_S({x.crfd}, (int32_t){r(ra)}, {x.simm});")
    elif o == "cmpli":
        L.append(f"CR_U({x.crfd}, {r(ra)}, {x.uimm}u);")
    elif o == "cmp":
        L.append(f"CR_S({x.crfd}, (int32_t){r(ra)}, (int32_t){r(rb)});")
    elif o == "cmpl":
        L.append(f"CR_U({x.crfd}, {r(ra)}, {r(rb)});")
    elif o in ("ori", "oris", "xori", "xoris", "andi_", "andis_"):
        imm = x.uimm << 16 if o.startswith(("oris", "xoris", "andis")) else x.uimm
        op = {"o": "|", "x": "^", "a": "&"}[o[0]]
        L.append(f"{r(ra)} = {r(rd)} {op} 0x{imm:x}u;")
        if o.endswith("_"):
            L.append(cr0(ra))
    elif o == "rlwinm":
        L.append(f"{r(ra)} = ROTL({r(rd)}, {x.sh}) & 0x{mask(x.mb, x.me):x}u;")
        if x.rc:
            L.append(cr0(ra))
    elif o == "rlwnm":
        L.append(f"{r(ra)} = ROTL({r(rd)}, {r(rb)} & 31) & 0x{mask(x.mb, x.me):x}u;")
        if x.rc:
            L.append(cr0(ra))
    elif o == "rlwimi":
        m = mask(x.mb, x.me)
        L.append(f"{r(ra)} = (ROTL({r(rd)}, {x.sh}) & 0x{m:x}u) | ({r(ra)} & 0x{(~m) & 0xFFFFFFFF:x}u);")
        if x.rc:
            L.append(cr0(ra))
    # ---- integer register
    elif o in ("add", "subf", "mullw", "mulhw", "mulhwu", "divw", "divwu", "neg", "addc", "adde",
               "addze", "addme", "subfc", "subfe", "subfze", "subfme"):
        A, B, Dd = r(ra), r(rb), r(rd)
        e = {
            "add": f"{Dd} = {A} + {B};",
            "subf": f"{Dd} = {B} - {A};",
            "mullw": f"{Dd} = (uint32_t)((int32_t){A} * (int32_t){B});",
            "mulhw": f"{Dd} = (uint32_t)(((int64_t)(int32_t){A} * (int32_t){B}) >> 32);",
            "mulhwu": f"{Dd} = (uint32_t)(((uint64_t){A} * {B}) >> 32);",
            "divw": f"{{ int32_t a = (int32_t){A}, b = (int32_t){B}; {Dd} = (b == 0 || (a == INT32_MIN && b == -1)) ? (a < 0 && b == 0 ? 0xFFFFFFFFu : 0) : (uint32_t)(a / b); }}",
            "divwu": f"{{ uint32_t b = {B}; {Dd} = b ? {A} / b : 0; }}",
            "neg": f"{Dd} = (uint32_t)-(int32_t){A};",
            "addc": f"{{ uint64_t t = (uint64_t){A} + {B}; {Dd} = (uint32_t)t; P.ca = (uint32_t)(t >> 32); }}",
            "adde": f"{{ uint64_t t = (uint64_t){A} + {B} + P.ca; {Dd} = (uint32_t)t; P.ca = (uint32_t)(t >> 32); }}",
            "addze": f"{{ uint64_t t = (uint64_t){A} + P.ca; {Dd} = (uint32_t)t; P.ca = (uint32_t)(t >> 32); }}",
            "addme": f"{{ uint64_t t = (uint64_t){A} + P.ca + 0xFFFFFFFFu; {Dd} = (uint32_t)t; P.ca = (uint32_t)(t >> 32); }}",
            "subfc": f"{{ uint64_t t = (uint64_t)(uint32_t)~{A} + {B} + 1; {Dd} = (uint32_t)t; P.ca = (uint32_t)(t >> 32); }}",
            "subfe": f"{{ uint64_t t = (uint64_t)(uint32_t)~{A} + {B} + P.ca; {Dd} = (uint32_t)t; P.ca = (uint32_t)(t >> 32); }}",
            "subfze": f"{{ uint64_t t = (uint64_t)(uint32_t)~{A} + P.ca; {Dd} = (uint32_t)t; P.ca = (uint32_t)(t >> 32); }}",
            "subfme": f"{{ uint64_t t = (uint64_t)(uint32_t)~{A} + P.ca + 0xFFFFFFFFu; {Dd} = (uint32_t)t; P.ca = (uint32_t)(t >> 32); }}",
        }[o]
        if x.oe:
            L.append(f"/* {o}o: XER[OV] not modelled */")
        L.append(e)
        if x.rc:
            L.append(cr0(rd))
    elif o in ("and", "or", "xor", "nand", "nor", "andc", "orc", "eqv", "slw", "srw", "sraw",
               "srawi", "cntlzw", "extsh", "extsb"):
        S, B, A = r(rd), r(rb), r(ra)
        e = {
            "and": f"{A} = {S} & {B};", "or": f"{A} = {S} | {B};", "xor": f"{A} = {S} ^ {B};",
            "nand": f"{A} = ~({S} & {B});", "nor": f"{A} = ~({S} | {B});",
            "andc": f"{A} = {S} & ~{B};", "orc": f"{A} = {S} | ~{B};", "eqv": f"{A} = ~({S} ^ {B});",
            "slw": f"{{ uint32_t n = {B} & 63; {A} = n > 31 ? 0 : {S} << n; }}",
            "srw": f"{{ uint32_t n = {B} & 63; {A} = n > 31 ? 0 : {S} >> n; }}",
            "sraw": f"{{ uint32_t n = {B} & 63, s = {S}; if (n > 31) {{ {A} = (uint32_t)((int32_t)s >> 31); P.ca = s >> 31; }} else {{ {A} = (uint32_t)((int32_t)s >> n); P.ca = (s >> 31) && n && (s & ((1u << n) - 1)); }} }}",
            "srawi": f"{{ uint32_t s = {S}; {A} = (uint32_t)((int32_t)s >> {x.sh}); P.ca = (s >> 31) && ({x.sh} && (s & ((1u << {x.sh}) - 1))); }}",
            "cntlzw": f"{A} = {S} ? (uint32_t)__builtin_clz({S}) : 32;",
            "extsh": f"{A} = (uint32_t)(int32_t)(int16_t){S};",
            "extsb": f"{A} = (uint32_t)(int32_t)(int8_t){S};",
        }[o]
        L.append(e)
        if x.rc:
            L.append(cr0(ra))
    # ---- condition register / special
    elif o == "mfcr":
        L.append(f"{r(rd)} = cr_get();")
    elif o == "mtcrf":
        m = 0
        for k in range(8):
            if x.crm & (0x80 >> k):
                m |= 0xF0000000 >> (4 * k)
        L.append(f"cr_put({r(rd)}, 0x{m:x}u);")
    elif o == "mcrf":
        L.append(f"P.crf[{x.crfd}] = P.crf[{x.crfs}];")
    elif o == "mcrxr":
        L.append(f"P.crf[{x.crfd}] = (P.so << 3) | (P.ov << 2) | (P.ca << 1); P.so = P.ov = P.ca = 0;")
    elif o in ("crand", "cror", "crxor", "crnand", "crnor", "creqv", "crandc", "crorc"):
        a, b = f"CRBIT({ra})", f"CRBIT({rb})"
        e = {"crand": f"{a} & {b}", "cror": f"{a} | {b}", "crxor": f"{a} ^ {b}",
             "crnand": f"!({a} & {b})", "crnor": f"!({a} | {b})", "creqv": f"!({a} ^ {b})",
             "crandc": f"{a} & !{b}", "crorc": f"{a} | !{b}"}[o]
        L.append(f"CRSET({rd}, {e});")
    elif o == "mfspr":
        n = x.spr
        src = {8: "P.lr", 9: "P.ctr", 1: "xer_get()"}.get(n, f"P.gqr[{n - 912}]" if 912 <= n <= 919 else f"spr_read({n})")
        L.append(f"{r(rd)} = {src};")
    elif o == "mtspr":
        n = x.spr
        if n == 8:
            L.append(f"P.lr = {r(rd)};")
        elif n == 9:
            L.append(f"P.ctr = {r(rd)};")
        elif n == 1:
            L.append(f"xer_put({r(rd)});")
        elif 912 <= n <= 919:
            L.append(f"P.gqr[{n - 912}] = {r(rd)};")
        else:
            L.append(f"spr_write({n}, {r(rd)});")
    elif o == "mftb":
        L.append(f"{r(rd)} = {'tb_upper()' if x.spr == 269 else 'tb_lower()'};")
    elif o == "mfmsr":
        L.append(f"{r(rd)} = P.msr;")
    elif o == "mtmsr":
        L.append(f"P.msr = {r(rd)}; P.irq = 1; IRQ_CHECK(0x{nxt:08x}u);")
    elif o in ("mfsr", "mfsrin"):
        L.append(f"{r(rd)} = 0;")
    elif o in ("mtsr", "mtsrin", "sync", "isync", "eieio", "dcbf", "dcbst", "dcbi", "dcbt",
               "dcbtst", "icbi", "tlbie", "tlbsync", "eciwx", "ecowx"):
        L.append(f"/* {o} */")
    elif o == "dcbz":
        L.append(f"dcbz({ra0(x)} + {r(rb)});")
    elif o == "dcbz_l":
        L.append(f"dcbz_l({ra0(x)} + {r(rb)});")
    elif o == "tw":
        L.append(f"ppc_trap(0x{x.addr:08x}u);")
    elif o == "sc":
        L.append("ppc_sc();")
    elif o == "rfi":
        L.append("ppc_rfi(); return;")
    # ---- loads / stores
    elif o in LDST:
        kind, upd, idx = LDST[o]
        ea = f"{ra0(x) if not upd else r(ra)} + {r(rb) if idx else f'(uint32_t){x.simm}'}"
        L.append(f"{{ uint32_t ea = {ea}; {ldst_body(kind, rd)}{f' {r(ra)} = ea;' if upd else ''} }}")
    elif o in ("lmw", "stmw"):
        L.append(f"{{ uint32_t ea = {ra0(x)} + (uint32_t){x.simm};")
        for k in range(rd, 32):
            L.append(f"  {r(k)} = R32(ea + {4 * (k - rd)});" if o == "lmw" else f"  W32(ea + {4 * (k - rd)}, {r(k)});")
        L.append("}")
    elif o in ("lswi", "stswi"):
        n = rb or 32
        body_ = ("if (!(k & 3)) P.r[reg] = 0; P.r[reg] |= R8(ea + k) << sh;" if o == "lswi"
                 else "W8(ea + k, P.r[reg] >> sh);")
        L.append(f"{{ uint32_t ea = {ra0(x)}; int reg = {rd}; for (int k = 0; k < {n}; k++) "
                 f"{{ int sh = 24 - 8 * (k & 3); if (k && !(k & 3)) reg = (reg + 1) & 31; {body_} }} }}")
    elif o == "lwarx":
        L.append(f"{r(rd)} = R32({ra0(x)} + {r(rb)});")
    elif o == "stwcx":
        L.append(f"W32({ra0(x)} + {r(rb)}, {r(rd)}); P.crf[0] = 2 | (P.so & 1);")
    # ---- floating point
    elif o in ("fadd", "fsub", "fmul", "fdiv", "fadds", "fsubs", "fmuls", "fdivs", "fmadd", "fmsub",
               "fnmadd", "fnmsub", "fmadds", "fmsubs", "fnmadds", "fnmsubs", "fsel", "fres",
               "frsqrte", "fsqrt", "fsqrts"):
        a, b, c = f"P.ps0[{ra}]", f"P.ps0[{rb}]", f"P.ps0[{x.rc_}]"
        base = o[:-1] if o.endswith("s") and o not in ("fres",) else o
        e = {"fadd": f"{a} + {b}", "fsub": f"{a} - {b}", "fmul": f"{a} * {c}", "fdiv": f"{a} / {b}",
             "fmadd": f"fma({a}, {c}, {b})", "fmsub": f"fma({a}, {c}, -{b})",
             "fnmadd": f"-fma({a}, {c}, {b})", "fnmsub": f"-fma({a}, {c}, -{b})",
             "fsel": f"{a} >= 0.0 ? {c} : {b}", "fres": f"1.0 / {b}", "frsqrte": f"1.0 / sqrt({b})",
             "fsqrt": f"sqrt({b})"}[base]
        single = (x.word >> 26) == 59
        if single:
            L.append(f"P.ps0[{rd}] = P.ps1[{rd}] = RS({e});")
        else:
            L.append(f"P.ps0[{rd}] = {e};")
        if x.rc:
            L.append("/* fp Rc: CR1 not modelled */")
    elif o in ("fmr", "fneg", "fabs", "fnabs"):
        b = f"P.ps0[{rb}]"
        e = {"fmr": b, "fneg": f"-{b}", "fabs": f"fabs({b})", "fnabs": f"-fabs({b})"}[o]
        L.append(f"P.ps0[{rd}] = {e};")
    elif o == "frsp":
        L.append(f"P.ps0[{rd}] = P.ps1[{rd}] = RS(P.ps0[{rb}]);")
    elif o in ("fctiw", "fctiwz"):
        conv = "(int32_t)d" if o == "fctiwz" else "(int32_t)nearbyint(d)"
        L.append(f"{{ double d = P.ps0[{rb}]; int32_t v = d != d ? INT32_MIN : d >= 2147483647.0 ? INT32_MAX : d <= -2147483648.0 ? INT32_MIN : {conv}; P.ps0[{rd}] = BITSF(0xFFF8000000000000ull | (uint32_t)v); }}")
    elif o in ("fcmpu", "fcmpo"):
        L.append(f"CR_F({x.crfd}, P.ps0[{ra}], P.ps0[{rb}]);")
    elif o == "mffs":
        L.append(f"P.ps0[{rd}] = BITSF(0xFFF8000000000000ull | P.fpscr);")
    elif o == "mtfsf":
        m = 0
        for k in range(8):
            if x.fm & (0x80 >> k):
                m |= 0xF0000000 >> (4 * k)
        L.append(f"P.fpscr = (P.fpscr & ~0x{m:x}u) | ((uint32_t)FBITS(P.ps0[{rb}]) & 0x{m:x}u);")
    elif o in ("mtfsb0", "mtfsb1"):
        bit = 0x80000000 >> rd
        L.append(f"P.fpscr {'&= ~' if o == 'mtfsb0' else '|= '}0x{bit:x}u;")
    elif o == "mtfsfi":
        L.append(f"P.fpscr = (P.fpscr & ~(0xFu << {28 - 4 * x.crfd})) | ({(x.word >> 12) & 15}u << {28 - 4 * x.crfd});")
    elif o == "mcrfs":
        L.append(f"P.crf[{x.crfd}] = (P.fpscr >> {28 - 4 * x.crfs}) & 15;")
    # ---- paired singles
    elif o.startswith("ps_"):
        L.append(ps_body(x))
    elif o in ("psq_l", "psq_lu", "psq_st", "psq_stu", "psq_lx", "psq_lux", "psq_stx", "psq_stux"):
        upd = o.endswith("u") or o.endswith("ux")
        idx = o.endswith("x")
        ea = f"{r(ra) if upd else ra0(x)} + {r(rb) if idx else f'(uint32_t){x.simm}'}"
        fn = "psq_load" if "_l" in o else "psq_store"
        L.append(f"{{ uint32_t ea = {ea}; {fn}({rd}, ea, {x.w}, {x.i});{f' {r(ra)} = ea;' if upd else ''} }}")
    # ---- branches
    elif o == "b":
        if x.lk:
            if x.target in HOOKS:
                L.append(f"P.lr = 0x{nxt:08x}u; {HOOKS[x.target]}();")
            elif x.target == SAVE_CTX:
                L.append(f"P.lr = 0x{nxt:08x}u; if (!setjmp(jb_save)) {{ resume_point(P.r[3], &jb_save); f_{x.target:08x}(); }}")
            elif x.target not in starts:
                L.append(f"P.lr = 0x{nxt:08x}u; call_indirect(0x{x.target:08x}u);")
            else:
                L.append(f"P.lr = 0x{nxt:08x}u; f_{x.target:08x}();")
        else:
            if x.target < x.addr and x.target in body:
                L.append(("P.irq = 1; " if x.target in IDLE_LOOPS else "") + f"IRQ_CHECK(0x{x.target:08x}u);")
            L += goto_or_call(x.target)
    elif o in ("bc", "bclr", "bcctr"):
        conds = []
        bo, bi = x.bo, x.bi
        pre = []
        if not bo & 4:
            pre.append("P.ctr--;")
            conds.append("P.ctr == 0" if bo & 2 else "P.ctr != 0")
        if not bo & 16:
            conds.append(f"CRBIT({bi})" if bo & 8 else f"!CRBIT({bi})")
        cond = " && ".join(conds) if conds else "1"
        L += pre
        if o == "bc":
            act = []
            if x.lk:
                act = [f"P.lr = 0x{nxt:08x}u; f_{x.target:08x}();"]
            else:
                if x.target <= x.addr and x.target in body:
                    act.append(("P.irq = 1; " if x.target in IDLE_LOOPS else "") + f"IRQ_CHECK(0x{x.target:08x}u);")
                act += goto_or_call(x.target)
            L.append(f"if ({cond}) {{ {' '.join(act)} }}")
        elif o == "bclr":
            if x.lk:
                L.append(f"if ({cond}) {{ uint32_t t = P.lr; P.lr = 0x{nxt:08x}u; call_indirect(t); }}")
            else:
                L.append(f"if ({cond}) return;")
        else:  # bcctr
            if x.lk:
                L.append(f"if ({cond}) {{ P.lr = 0x{nxt:08x}u; call_indirect(P.ctr); }}")
            elif x.addr in tables:
                cases = " ".join(f"case 0x{t:08x}u: goto L_{t:08x};" for t in sorted(set(tables[x.addr])))
                L.append(f"if ({cond}) switch (P.ctr) {{ {cases} default: call_indirect(P.ctr); return; }}")
            else:
                L.append(f"if ({cond}) {{ call_indirect(P.ctr); return; }}")
    else:
        L.append(f"ppc_bad_branch(0x{x.addr:08x}u, 0); /* unhandled {fmt(x)} */ return;")
    return L


LDST = {}
for nm, kind in (("lwz", "lw"), ("lbz", "lb"), ("lhz", "lh"), ("lha", "lha"), ("stw", "sw"),
                 ("stb", "sb"), ("sth", "sh"), ("lfs", "lfs"), ("lfd", "lfd"), ("stfs", "sfs"),
                 ("stfd", "sfd")):
    LDST[nm] = (kind, False, False)
    LDST[nm + "u"] = (kind, True, False)
    LDST[nm + "x"] = (kind, False, True)
    LDST[nm + "ux"] = (kind, True, True)
for nm, kind in (("lwbrx", "lwbr"), ("lhbrx", "lhbr"), ("stwbrx", "swbr"), ("sthbrx", "shbr"),
                 ("stfiwx", "sfiw")):
    LDST[nm] = (kind, False, True)


def ldst_body(kind, rd):
    return {
        "lw": f"P.r[{rd}] = R32(ea);", "lb": f"P.r[{rd}] = R8(ea);", "lh": f"P.r[{rd}] = R16(ea);",
        "lha": f"P.r[{rd}] = (uint32_t)(int32_t)(int16_t)R16(ea);",
        "sw": f"W32(ea, P.r[{rd}]);", "sb": f"W8(ea, P.r[{rd}]);", "sh": f"W16(ea, P.r[{rd}]);",
        "lfs": f"P.ps0[{rd}] = P.ps1[{rd}] = RF32(ea);", "lfd": f"P.ps0[{rd}] = RF64(ea);",
        "sfs": f"WF32(ea, P.ps0[{rd}]);", "sfd": f"WF64(ea, P.ps0[{rd}]);",
        "lwbr": f"P.r[{rd}] = __builtin_bswap32(R32(ea));",
        "lhbr": f"P.r[{rd}] = __builtin_bswap16((uint16_t)R16(ea));",
        "swbr": f"W32(ea, __builtin_bswap32(P.r[{rd}]));",
        "shbr": f"W16(ea, __builtin_bswap16((uint16_t)P.r[{rd}]));",
        "sfiw": f"W32(ea, (uint32_t)FBITS(P.ps0[{rd}]));",
    }[kind]


def ps_body(x):
    d, a, b, c = x.rd, x.ra, x.rb, x.rc_
    A0, A1, B0, B1, C0, C1 = (f"P.ps0[{a}]", f"P.ps1[{a}]", f"P.ps0[{b}]", f"P.ps1[{b}]",
                              f"P.ps0[{c}]", f"P.ps1[{c}]")
    o = x.op
    two = {
        "ps_add": (f"{A0} + {B0}", f"{A1} + {B1}"), "ps_sub": (f"{A0} - {B0}", f"{A1} - {B1}"),
        "ps_mul": (f"{A0} * {C0}", f"{A1} * {C1}"), "ps_div": (f"{A0} / {B0}", f"{A1} / {B1}"),
        "ps_madd": (f"fma({A0}, {C0}, {B0})", f"fma({A1}, {C1}, {B1})"),
        "ps_msub": (f"fma({A0}, {C0}, -{B0})", f"fma({A1}, {C1}, -{B1})"),
        "ps_nmadd": (f"-fma({A0}, {C0}, {B0})", f"-fma({A1}, {C1}, {B1})"),
        "ps_nmsub": (f"-fma({A0}, {C0}, -{B0})", f"-fma({A1}, {C1}, -{B1})"),
        "ps_sel": (f"{A0} >= 0.0 ? {C0} : {B0}", f"{A1} >= 0.0 ? {C1} : {B1}"),
        "ps_res": (f"1.0 / {B0}", f"1.0 / {B1}"), "ps_rsqrte": (f"1.0 / sqrt({B0})", f"1.0 / sqrt({B1})"),
        "ps_neg": (f"-{B0}", f"-{B1}"), "ps_abs": (f"fabs({B0})", f"fabs({B1})"),
        "ps_nabs": (f"-fabs({B0})", f"-fabs({B1})"), "ps_mr": (B0, B1),
        "ps_sum0": (f"{A0} + {B1}", C1), "ps_sum1": (C0, f"{A0} + {B1}"),
        "ps_muls0": (f"{A0} * {C0}", f"{A1} * {C0}"), "ps_muls1": (f"{A0} * {C1}", f"{A1} * {C1}"),
        "ps_madds0": (f"fma({A0}, {C0}, {B0})", f"fma({A1}, {C0}, {B1})"),
        "ps_madds1": (f"fma({A0}, {C1}, {B0})", f"fma({A1}, {C1}, {B1})"),
        "ps_merge00": (A0, B0), "ps_merge01": (A0, B1), "ps_merge10": (A1, B0), "ps_merge11": (A1, B1),
    }
    if o in two:
        e0, e1 = two[o]
        exact = o in ("ps_mr", "ps_neg", "ps_abs", "ps_nabs") or o.startswith("ps_merge")
        w = (lambda e: e) if exact else (lambda e: f"RS({e})")
        return f"{{ double t0 = {w(e0)}, t1 = {w(e1)}; P.ps0[{d}] = t0; P.ps1[{d}] = t1; }}"
    if o in ("ps_cmpu0", "ps_cmpo0"):
        return f"CR_F({x.crfd}, {A0}, {B0});"
    if o in ("ps_cmpu1", "ps_cmpo1"):
        return f"CR_F({x.crfd}, {A1}, {B1});"
    return f"ppc_bad_branch(0x{x.addr:08x}u, 0); /* unhandled {o} */"


def mask(mb, me):
    a = 0xFFFFFFFF >> mb
    b = 0xFFFFFFFF if me == 31 else (~(0xFFFFFFFF >> (me + 1))) & 0xFFFFFFFF
    return (a & b) if mb <= me else (a | b)


def emit_function(img, s, body, starts, tables):
    addrs = sorted(body)
    labels = set()
    for a in addrs:
        x = img.ins[a]
        if x.op in ("b", "bc") and not x.lk and x.target in body:
            labels.add(x.target)
        if a in tables:
            labels |= set(tables[a])
    if s in REPLACE:
        return f"void f_{s:08x}(void) {{ FN_ENTER(0x{s:08x}u); {REPLACE[s]}(); }}"
    out = [f"void f_{s:08x}(void) {{", f"  FN_ENTER(0x{s:08x}u);"]
    if s in NATIVE:
        out = [f"void f_{s:08x}_orig(void);", f"void f_{s:08x}(void) {{ FN_ENTER(0x{s:08x}u); if (!{NATIVE[s]}()) f_{s:08x}_orig(); }}", f"void f_{s:08x}_orig(void) {{"]
    if s in PRE:
        out.append(f"  {PRE[s]}();")
    if any(img.ins[a].op == "b" and img.ins[a].lk and img.ins[a].target == SAVE_CTX for a in addrs):
        out.append("  jmp_buf jb_save;")
    prev = None
    for a in addrs:
        if prev is not None and a != prev + 4:
            # gap in a non-contiguous body: previous ins fell through to prev+4, which is not ours
            pass
        x = img.ins[a]
        if a in labels:
            out.append(f"L_{a:08x}:;")
        if x.op is None:
            out.append(f"  ppc_bad_branch(0x{a:08x}u, 0); /* data word 0x{x.word:08x} */ return;")
        else:
            out.append(f"  /* {a:08x} {fmt(x)} */")
            for ln in emit_ins(x, img, s, body, starts, tables, labels):
                out.append("  " + ln)
        # fall-through out of this body (into the next function, or a hole)
        nxt = a + 4
        ends = x.op in ("b", "rfi") and not x.lk or (x.op in ("bclr", "bcctr") and not x.lk and x.bo & 0x14 == 0x14)
        if not ends and x.op is not None and nxt not in body:
            if nxt in starts:
                out.append(f"  f_{nxt:08x}(); return;")
            else:
                out.append(f"  ppc_bad_branch(0x{a:08x}u, 0x{nxt:08x}u); return;")
        elif not ends and x.op is not None and nxt in body and addrs.index(a) + 1 < len(addrs) and addrs[addrs.index(a) + 1] != nxt:
            out.append(f"  goto L_{nxt:08x};")
            labels.add(nxt)
        prev = a
    out.append("}")
    # labels added late (fall-through gotos) need declaring: re-emit cheaply
    text = "\n".join(out)
    for a in labels:
        if f"L_{a:08x}:;" not in text:
            text = text.replace(f"  /* {a:08x} ", f"L_{a:08x}:;\n  /* {a:08x} ", 1)
    return text


def main():
    args = sys.argv[1:]
    extra = []
    per = 400
    if "--extra" in args:
        i = args.index("--extra")
        p = args[i + 1]
        del args[i:i + 2]
        if os.path.exists(p):
            extra = [int(ln.split()[0], 16) for ln in open(p) if ln.strip() and not ln.startswith("#")]
    if "--per-file" in args:
        i = args.index("--per-file")
        per = int(args[i + 1])
        del args[i:i + 2]
    dol, out = args
    img = Image(dol)
    starts, bodies, tables, dptrs = find_functions(img, extra)
    os.makedirs(out, exist_ok=True)
    for f in os.listdir(out):
        if f.startswith("ppc_") and f.endswith(".c"):
            os.remove(os.path.join(out, f))
    funcs = sorted(starts)
    decl = "".join(f"void f_{s:08x}(void);\n" for s in funcs)
    # hidden: calls between guest functions in libgame.so are direct (no PLT) and may be inlined; only
    # functable.c's tables are looked up from outside
    open(os.path.join(out, "funcs.h"), "w").write('#pragma once\n#include "ppc.h"\n#pragma GCC visibility push(hidden)\n'
                                                  + decl + '#pragma GCC visibility pop\n')
    for n in range(0, len(funcs), per):
        with open(os.path.join(out, f"ppc_{n // per:03d}.c"), "w") as f:
            f.write('#include "funcs.h"\n\n')
            for s in funcs[n:n + per]:
                f.write(emit_function(img, s, bodies[s], starts, tables) + "\n\n")
    with open(os.path.join(out, "functable.c"), "w") as f:
        dolbytes = open(dol, "rb").read()
        h = 0xcbf29ce484222325
        for b in dolbytes:
            h = ((h ^ b) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
        f.write('#include "funcs.h"\nconst unsigned ppc_func_count = %d;\n' % len(funcs))
        f.write("const unsigned ppc_dol_size = %du;\nconst unsigned long long ppc_dol_fnv = 0x%016xull;\n" % (len(dolbytes), h))
        f.write("const unsigned ppc_func_addr[] = {\n" + "".join(f"0x{s:08x}u,\n" for s in funcs) + "};\n")
        f.write("const ppcfn ppc_func_ptr[] = {\n" + "".join(f"f_{s:08x},\n" for s in funcs) + "};\n")
    covered = set().union(*bodies.values())
    nonzero = [a for a, x in img.ins.items() if x.word]
    with open(os.path.join(out, "report.txt"), "w") as f:
        f.write(f"functions {len(funcs)}\njump tables {len(tables)}\n")
        f.write(f"text words {len(img.ins)} nonzero {len(nonzero)} covered {len(covered)}\n")
        miss = sorted(a for a in nonzero if a not in covered)
        f.write(f"uncovered nonzero words {len(miss)}\n")
        run = None
        for a in miss:
            if run and a == run[1] + 4:
                run[1] = a
            else:
                if run:
                    f.write(f"  {run[0]:08x}-{run[1]:08x}\n")
                run = [a, a]
        if run:
            f.write(f"  {run[0]:08x}-{run[1]:08x}\n")
    print(open(os.path.join(out, "report.txt")).read().split("uncovered")[0] + f"uncovered {len([a for a in nonzero if a not in covered])}")


if __name__ == "__main__":
    main()
