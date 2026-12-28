"""Gekko (PowerPC 750CXe + paired singles) decoder and disassembler.

decode(word, addr) -> Ins with .op (mnemonic without '.'), .rc, .oe and operand fields.
python -I ppcdis.py main.dol 0x80003100 [count]   prints a listing.
"""
import struct
import sys

X31 = {0: "cmp", 4: "tw", 19: "mfcr", 20: "lwarx", 23: "lwzx", 24: "slw", 26: "cntlzw", 28: "and",
       32: "cmpl", 54: "dcbst", 55: "lwzux", 60: "andc", 83: "mfmsr", 86: "dcbf", 87: "lbzx",
       119: "lbzux", 124: "nor", 144: "mtcrf", 146: "mtmsr", 150: "stwcx", 151: "stwx", 183: "stwux",
       210: "mtsr", 215: "stbx", 242: "mtsrin", 246: "dcbtst", 247: "stbux", 278: "dcbt", 279: "lhzx",
       284: "eqv", 306: "tlbie", 310: "eciwx", 311: "lhzux", 316: "xor", 339: "mfspr", 343: "lhax",
       371: "mftb", 375: "lhaux", 407: "sthx", 412: "orc", 438: "ecowx", 439: "sthux", 444: "or",
       467: "mtspr", 470: "dcbi", 476: "nand", 512: "mcrxr", 534: "lwbrx", 535: "lfsx", 536: "srw",
       566: "tlbsync", 567: "lfsux", 595: "mfsr", 597: "lswi", 598: "sync", 599: "lfdx", 631: "lfdux",
       659: "mfsrin", 662: "stwbrx", 663: "stfsx", 695: "stfsux", 725: "stswi", 727: "stfdx",
       759: "stfdux", 790: "lhbrx", 792: "sraw", 824: "srawi", 854: "eieio", 918: "sthbrx",
       922: "extsh", 954: "extsb", 982: "icbi", 983: "stfiwx", 1014: "dcbz"}
# XO-form (9-bit xo, OE in bit 21)
XO31 = {8: "subfc", 10: "addc", 11: "mulhwu", 40: "subf", 75: "mulhw", 104: "neg", 136: "subfe",
        138: "adde", 200: "subfze", 202: "addze", 232: "subfme", 234: "addme", 235: "mullw",
        266: "add", 459: "divwu", 491: "divw"}
X19 = {0: "mcrf", 16: "bclr", 33: "crnor", 50: "rfi", 129: "crandc", 150: "isync", 193: "crxor",
       225: "crnand", 257: "crand", 289: "creqv", 417: "crorc", 449: "cror", 528: "bcctr"}
A59 = {18: "fdivs", 20: "fsubs", 21: "fadds", 22: "fsqrts", 24: "fres", 25: "fmuls", 28: "fmsubs",
       29: "fmadds", 30: "fnmsubs", 31: "fnmadds"}
A63 = {18: "fdiv", 20: "fsub", 21: "fadd", 22: "fsqrt", 23: "fsel", 25: "fmul", 26: "frsqrte",
       28: "fmsub", 29: "fmadd", 30: "fnmsub", 31: "fnmadd"}
X63 = {0: "fcmpu", 12: "frsp", 14: "fctiw", 15: "fctiwz", 32: "fcmpo", 38: "mtfsb1", 40: "fneg",
       64: "mcrfs", 70: "mtfsb0", 72: "fmr", 134: "mtfsfi", 136: "fnabs", 264: "fabs", 583: "mffs",
       711: "mtfsf"}
X4 = {0: "ps_cmpu0", 32: "ps_cmpo0", 40: "ps_neg", 64: "ps_cmpu1", 72: "ps_mr", 96: "ps_cmpo1",
      136: "ps_nabs", 264: "ps_abs", 528: "ps_merge00", 560: "ps_merge01", 592: "ps_merge10",
      624: "ps_merge11", 1014: "dcbz_l"}
A4 = {10: "ps_sum0", 11: "ps_sum1", 12: "ps_muls0", 13: "ps_muls1", 14: "ps_madds0", 15: "ps_madds1",
      18: "ps_div", 20: "ps_sub", 21: "ps_add", 23: "ps_sel", 24: "ps_res", 25: "ps_mul",
      26: "ps_rsqrte", 28: "ps_msub", 29: "ps_madd", 30: "ps_nmsub", 31: "ps_nmadd"}
Q4 = {6: "psq_lx", 7: "psq_stx", 38: "psq_lux", 39: "psq_stux"}
D = {7: "mulli", 8: "subfic", 10: "cmpli", 11: "cmpi", 12: "addic", 13: "addic_", 14: "addi",
     15: "addis", 16: "bc", 17: "sc", 18: "b", 20: "rlwimi", 21: "rlwinm", 23: "rlwnm", 24: "ori",
     25: "oris", 26: "xori", 27: "xoris", 28: "andi_", 29: "andis_", 32: "lwz", 33: "lwzu",
     34: "lbz", 35: "lbzu", 36: "stw", 37: "stwu", 38: "stb", 39: "stbu", 40: "lhz", 41: "lhzu",
     42: "lha", 43: "lhau", 44: "sth", 45: "sthu", 46: "lmw", 47: "stmw", 48: "lfs", 49: "lfsu",
     50: "lfd", 51: "lfdu", 52: "stfs", 53: "stfsu", 54: "stfd", 55: "stfdu", 56: "psq_l",
     57: "psq_lu", 60: "psq_st", 61: "psq_stu"}


def sext(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


class Ins:
    __slots__ = ("addr", "word", "op", "rc", "oe", "rd", "ra", "rb", "rc_", "simm", "uimm",
                 "sh", "mb", "me", "bo", "bi", "target", "lk", "aa", "crfd", "crfs", "spr",
                 "crm", "w", "i", "fm")

    def __init__(self, addr, word):
        self.addr, self.word = addr, word
        self.op, self.rc, self.oe, self.lk, self.aa = None, 0, 0, 0, 0
        self.rd = (word >> 21) & 31   # also rs, frd, frs, crbd, bo, TO
        self.ra = (word >> 16) & 31   # also fra, crba, bi
        self.rb = (word >> 11) & 31   # also frb, crbb, sh
        self.rc_ = (word >> 6) & 31   # frc, mb
        self.simm = sext(word & 0xFFFF, 16)
        self.uimm = word & 0xFFFF
        self.sh, self.mb, self.me = self.rb, self.rc_, (word >> 1) & 31
        self.bo, self.bi = self.rd, self.ra
        self.crfd, self.crfs = self.rd >> 2, self.ra >> 2
        self.spr = ((word >> 16) & 31) | (((word >> 11) & 31) << 5)
        self.crm = (word >> 12) & 0xFF
        self.fm = (word >> 17) & 0xFF
        self.target = None
        self.w = self.i = 0


def decode(word, addr=0):
    x = Ins(addr, word)
    p = word >> 26
    xo10 = (word >> 1) & 0x3FF
    xo5 = (word >> 1) & 31
    rc = word & 1
    if p == 31:
        if xo10 in X31:
            x.op, x.rc = X31[xo10], rc
        elif (xo10 & 0x1FF) in XO31:
            x.op, x.rc, x.oe = XO31[xo10 & 0x1FF], rc, (word >> 10) & 1
    elif p == 19:
        if xo10 in X19:
            x.op, x.lk = X19[xo10], word & 1
    elif p == 59:
        if xo5 in A59:
            x.op, x.rc = A59[xo5], rc
    elif p == 63:
        if xo5 in A63 and xo5 >= 18:
            x.op, x.rc = A63[xo5], rc
        elif xo10 in X63:
            x.op, x.rc = X63[xo10], rc
    elif p == 4:
        xo6 = (word >> 1) & 63
        if xo6 in Q4:
            x.op = Q4[xo6]
            x.w, x.i = (word >> 10) & 1, (word >> 7) & 7
        elif xo10 in X4:
            x.op, x.rc = X4[xo10], rc
        elif xo5 in A4:
            x.op, x.rc = A4[xo5], rc
    elif p in D:
        x.op = D[p]
        if p in (20, 21, 23):
            x.rc = rc
        if p == 18:
            x.lk, x.aa = word & 1, (word >> 1) & 1
            off = sext(word & 0x03FFFFFC, 26)
            x.target = (off if x.aa else addr + off) & 0xFFFFFFFF
        elif p == 16:
            x.lk, x.aa = word & 1, (word >> 1) & 1
            off = sext(word & 0xFFFC, 16)
            x.target = (off if x.aa else addr + off) & 0xFFFFFFFF
        elif p in (56, 57, 60, 61):
            x.w, x.i = (word >> 15) & 1, (word >> 12) & 7
            x.simm = sext(word & 0xFFF, 12)
    return x


def fmt(x):
    if x.op is None:
        return f".word 0x{x.word:08x}"
    n = x.op.rstrip("_") + ("o" if x.oe else "") + ("." if x.rc or x.op.endswith("_") else "")
    if x.op in ("b", "bc"):
        n += ("l" if x.lk else "") + ("a" if x.aa else "")
        if x.op == "b":
            return f"{n} 0x{x.target:08x}"
        return f"{n} {x.bo},{x.bi},0x{x.target:08x}"
    if x.op in ("bclr", "bcctr"):
        return f"{n}{'l' if x.lk else ''} {x.bo},{x.bi}"
    p = x.word >> 26
    if p in D and p >= 32:
        return f"{n} r{x.rd},{x.simm}(r{x.ra})"
    if x.op in ("rlwinm", "rlwimi"):
        return f"{n} r{x.ra},r{x.rd},{x.sh},{x.mb},{x.me}"
    if x.op in ("ori", "oris", "xori", "xoris", "andi_", "andis_"):
        return f"{n} r{x.ra},r{x.rd},0x{x.uimm:x}"
    if x.op in ("addi", "addis", "addic", "addic_", "mulli", "subfic"):
        return f"{n} r{x.rd},r{x.ra},{x.simm}"
    if x.op in ("cmpi", "cmpli"):
        return f"{n} cr{x.crfd},r{x.ra},{x.simm if x.op == 'cmpi' else x.uimm}"
    if x.op in ("mfspr", "mtspr"):
        return f"{n} r{x.rd},spr{x.spr}"
    return f"{n} {x.rd},{x.ra},{x.rb},{x.rc_}"


def load_dol(path):
    d = open(path, "rb").read()
    offs = struct.unpack(">18I", d[0:72])
    addrs = struct.unpack(">18I", d[72:144])
    sizes = struct.unpack(">18I", d[144:216])
    secs = [(i < 7, addrs[i], d[offs[i]:offs[i] + sizes[i]]) for i in range(18) if sizes[i]]
    bss = struct.unpack(">II", d[0xD8:0xE0])
    entry = struct.unpack(">I", d[0xE0:0xE4])[0]
    return secs, bss, entry


if __name__ == "__main__":
    secs, _, _ = load_dol(sys.argv[1])
    a0 = int(sys.argv[2], 16)
    n = int(sys.argv[3]) if len(sys.argv) > 3 else 32
    for text, base, data in secs:
        if base <= a0 < base + len(data):
            for k in range(n):
                a = a0 + 4 * k
                if a >= base + len(data):
                    break
                w = struct.unpack(">I", data[a - base:a - base + 4])[0]
                print(f"{a:08x}: {w:08x}  {fmt(decode(w, a))}")
