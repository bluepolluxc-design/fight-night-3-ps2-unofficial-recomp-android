import struct

def sext(value, bits):
    return value - (1 << bits) if value & (1 << (bits - 1)) else value

PC_MASK = 0x3FF8

BRANCHES = {0x20: "B", 0x21: "BAL", 0x28: "IBEQ", 0x29: "IBNE", 0x2C: "IBLTZ", 0x2D: "IBGTZ",
            0x2E: "IBLEZ", 0x2F: "IBGEZ"}
JUMPS = {0x24: "JR", 0x25: "JALR"}
EFU_SPECIALS = set(range(0x70, 0x7E)) - {0x7B}
LANES = "xyzw"


class Pair:
    def __init__(self, pc, lo, up):
        self.pc, self.lo, self.up = pc, lo, up
        self.ibit = bool(up & 0x80000000)
        self.ebit = bool(up & 0x40000000)
        self.mbit = bool(up & 0x20000000)
        self.dbit = bool(up & 0x10000000)
        self.tbit = bool(up & 0x08000000)
        self.uw = up & 0x07FFFFFF
        self.op = None if self.ibit else (lo >> 25) & 0x7F
        self.special = None
        if self.op == 0x40 and (lo & 0x3F) >= 0x3C:
            self.special = (lo & 3) | ((lo >> 4) & 0x7C)

    # ---- lower classification -------------------------------------------------------------
    @property
    def is_branch(self):
        return self.op in BRANCHES

    @property
    def is_jump(self):
        return self.op in JUMPS

    @property
    def branch_target(self):
        return (self.pc + 8 + sext(self.lo & 0x7FF, 11) * 8) & PC_MASK

    def lower_nop(self):
        if self.ibit:
            return True
        if self.lo in (0x00000000, 0x8000033C):
            return True
        return self.special == 0x30 and ((self.lo >> 21) & 0xF) == 0  # MOVE with an empty mask

    # ---- upper classification -------------------------------------------------------------
    def upper_nop(self):
        f = self.uw & 0x3F
        return (f & 0x3C) == 0x3C and ((self.uw & 3) | ((self.uw >> 4) & 0x7C)) in (0x2F, 0x30)

    def upper_vf_write(self):
        """VF register the upper op writes (0 = none), as decodeUpperUsage sees it."""
        if self.upper_nop():
            return 0
        dest = (self.uw >> 21) & 0xF
        if not dest:
            return 0
        f = self.uw & 0x3F
        if (f & 0x3C) == 0x3C:
            sub = (self.uw & 3) | ((self.uw >> 4) & 0x7C)
            if 0x10 <= sub <= 0x17 or sub == 0x1D:  # ITOF/FTOI/ABS write ft
                return (self.uw >> 16) & 0x1F
            return 0                                # ACC ops, CLIP
        return (self.uw >> 6) & 0x1F

    def upper_op(self):
        """(name, kind, operand, to_acc) for the FMAC ops the lifter inlines, else None.
        kind: add sub mul madd msub max mini opmsub itofN ftoiN abs; operand: bc0-3, q, i, vec."""
        f = self.uw & 0x3F
        bcs = ("bc0", "bc1", "bc2", "bc3")
        main = {0x1C: ("mul", "q"), 0x1D: ("max", "i"), 0x1E: ("mul", "i"), 0x1F: ("mini", "i"),
                0x20: ("add", "q"), 0x21: ("madd", "q"), 0x22: ("add", "i"), 0x23: ("madd", "i"),
                0x24: ("sub", "q"), 0x25: ("msub", "q"), 0x26: ("sub", "i"), 0x27: ("msub", "i"),
                0x28: ("add", "vec"), 0x29: ("madd", "vec"), 0x2A: ("mul", "vec"), 0x2B: ("max", "vec"),
                0x2C: ("sub", "vec"), 0x2D: ("msub", "vec"), 0x2E: ("opmsub", "vec"), 0x2F: ("mini", "vec")}
        if (f & 0x3C) != 0x3C:
            if f < 0x1C:
                kind = ("add", "sub", "madd", "msub", "max", "mini", "mul")[f >> 2]
                return (kind, bcs[f & 3], False)
            if f in main:
                return main[f] + (False,)
            return None
        sub = (self.uw & 3) | ((self.uw >> 4) & 0x7C)
        if sub < 0x10:
            return (("add", "sub", "madd", "msub")[sub >> 2], bcs[sub & 3], True)
        if sub < 0x14:
            return ("itof%d" % (0, 4, 12, 15)[sub & 3], "vec", False)
        if sub < 0x18:
            return ("ftoi%d" % (0, 4, 12, 15)[sub & 3], "vec", False)
        if sub < 0x1C:
            return ("mul", bcs[sub & 3], True)
        acc = {0x1C: ("mul", "q"), 0x1E: ("mul", "i"), 0x20: ("add", "q"), 0x21: ("madd", "q"),
               0x22: ("add", "i"), 0x23: ("madd", "i"), 0x24: ("sub", "q"), 0x25: ("msub", "q"),
               0x26: ("sub", "i"), 0x27: ("msub", "i"), 0x28: ("add", "vec"), 0x29: ("madd", "vec"),
               0x2A: ("mul", "vec"), 0x2C: ("sub", "vec"), 0x2D: ("msub", "vec"), 0x2E: ("opmul", "vec")}
        if sub == 0x1D:
            return ("abs", "vec", False)
        if sub in acc:
            return acc[sub] + (True,)
        return None  # CLIP, NOP

    def writes_mac(self):
        """The interpreter queues MAC/status for this upper op (applyFmacDest with a non-empty mask)."""
        op = self.upper_op()
        return bool(op) and op[0] in ("add", "sub", "mul", "madd", "msub", "opmsub", "opmul") \
            and ((self.uw >> 21) & 0xF) != 0

    def reads_mac(self):
        return not self.ibit and self.op in (0x14, 0x16, 0x17, 0x18, 0x1A, 0x1B)

    def lower_vf_regs(self):
        """VF registers the lower op reads or writes (for the same-register pair rule)."""
        if self.lower_nop():
            return set()
        ft, fs = (self.lo >> 16) & 0x1F, (self.lo >> 11) & 0x1F
        if self.op in (0x00,):           # LQ
            return {ft}
        if self.op in (0x01,):           # SQ
            return {fs}
        if self.special is None:
            return set()
        if self.special in (0x30, 0x31, 0x34, 0x35, 0x36, 0x37):  # MOVE MR32 LQI SQI LQD SQD
            return {ft, fs} if self.special in (0x30, 0x31) else ({ft} if self.special in (0x34, 0x36) else {fs})
        if self.special in (0x38, 0x3A):  # DIV RSQRT
            return {fs, ft}
        if self.special in (0x39,):       # SQRT
            return {ft}
        if self.special in (0x3C, 0x42, 0x43) or self.special in EFU_SPECIALS:
            return {fs}
        if self.special in (0x3D, 0x40, 0x41, 0x64):  # MFIR RNEXT RGET MFP
            return {ft}
        return set()


