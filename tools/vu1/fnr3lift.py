#!/usr/bin/env python3
"""Fight Night Round 3: lift the VU1 micro code the game really runs (from a PS2X_VU1_CENSUS run) to C++.

Based on Gitaroo Man's tools/vu1lift (MIT, Erin O'Connell): same decoder and the same per-pair emission,
adapted to FNR3, which swaps micro code every frame:
  - one "unit" per (census image, MSCAL entry): the code reachable from the entry, its JR targets and BAL
    returns; units with the same addresses and words are merged, so a routine shared by many images is
    compiled once;
  - at run time a unit is used only when the live micro memory holds exactly its words (checked once per
    code generation);
  - emitted as static functions of a local class inside VU1Interpreter::run(), so the code can use the
    interpreter's private state without changing ps2_vu1.h (no full rebuild);
  - unhandled lower/upper ops fall back to execLower/execUpper (spill, call, reload);
  - MFP waits for the EFU (the census saw P ready at every MFP under our cycle model);
  - the VI branch backup follows the interpreter (valid for the next pair only).

usage: fnr3lift.py <census dir> -o <out dir> [--cover 0.999]
writes ps2_vu1_fnr3_tables.inc (namespace scope) and ps2_vu1_fnr3_units.inc (inside the local class).
"""
import argparse, hashlib, json, os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.modules.setdefault("fnr3lift", sys.modules[__name__])
from pairs import Pair, sext, PC_MASK, BRANCHES, JUMPS, EFU_SPECIALS

CODE_BYTES = 0x4000


class Unsupported(Exception):
    pass


def next_pc(pc):
    return (pc + 8) & PC_MASK


class Unit:
    def __init__(self, code_bytes, entry, jr_targets):
        self.image = code_bytes
        self.entry = entry
        self.jr_all = jr_targets  # {src: set(targets)} global from census
        self.code = {}
        self.discover()

    def pair(self, pc):
        p = self.code.get(pc)
        if p is None:
            lo, up = struct.unpack_from("<II", self.image, pc)
            p = Pair(pc, lo, up)
            self.code[pc] = p
        return p

    def successors(self, pc):
        p = self.pair(pc)
        if p.is_jump:
            return sorted(self.jr_all.get(pc, ()))
        if p.is_branch:
            out = [p.branch_target]
            if p.op not in (0x20, 0x21):
                out.append((pc + 16) & PC_MASK)
            return out
        return []

    def discover(self):
        # reachable pairs (with delay slots), roots = entry + JR targets + BAL/JALR returns
        roots = {self.entry}
        reach = set()
        work = [self.entry]
        while work:
            pc = work.pop()
            while pc not in reach:
                reach.add(pc)
                p = self.pair(pc)
                if p.dbit or p.tbit:
                    raise Unsupported("D/T bit at %04X" % pc)
                if p.ebit:
                    reach.add(next_pc(pc))
                    s = self.pair(next_pc(pc))
                    if s.is_branch or s.is_jump or s.ebit:
                        raise Unsupported("branch/E in E-bit delay slot at %04X" % next_pc(pc))
                    break
                if p.is_branch or p.is_jump:
                    slot = next_pc(pc)
                    s = self.pair(slot)
                    if s.is_branch or s.is_jump:
                        raise Unsupported("branch in a delay slot at %04X" % slot)
                    if s.ebit:
                        raise Unsupported("E bit in a delay slot at %04X" % slot)
                    reach.add(slot)
                    if p.op in (0x21, 0x25):
                        ret = (pc + 16) & PC_MASK
                        roots.add(ret)
                        work.append(ret)
                    for t in self.successors(pc):
                        if p.is_jump:
                            roots.add(t)
                        work.append(t)
                    break
                pc = next_pc(pc)
        self.reach = reach
        self.roots = roots
        leaders = set(roots)
        for pc in reach:
            p = self.pair(pc)
            if p.is_branch or p.is_jump:
                leaders.update(self.successors(pc))
                leaders.add((pc + 16) & PC_MASK)
            if p.ebit:
                leaders.add((pc + 16) & PC_MASK)
        self.leaders = {l for l in leaders if l in reach}
        # blocks
        self.blocks = {}
        work = sorted(roots)
        while work:
            start = work.pop()
            if start in self.blocks:
                continue
            pairs, succ, kind = [], [], "fall"
            pc = start
            while True:
                p = self.pair(pc)
                pairs.append(pc)
                if p.ebit:
                    pairs.append(next_pc(pc))
                    kind = "end"
                    break
                if p.is_branch or p.is_jump:
                    pairs.append(next_pc(pc))
                    kind = "jump" if p.is_jump else "branch"
                    succ = self.successors(pc)
                    break
                if next_pc(pc) in self.leaders:
                    succ = [next_pc(pc)]
                    break
                pc = next_pc(pc)
            self.blocks[start] = (pairs, succ, kind)
            for s in succ:
                if s not in self.blocks:
                    work.append(s)
        for start, (pairs, succ, kind) in self.blocks.items():
            for pc in pairs:
                p = self.pair(pc)
                if (p.uw >> 21) & 0xF and not p.upper_nop() and p.upper_vf_write() == 0 and writes_vf0(p):
                    raise Unsupported("upper op at %04X writes VF0" % pc)

    def key(self):
        h = hashlib.sha1()
        for pc in sorted(self.reach):
            h.update(struct.pack("<III", pc, self.code[pc].lo, self.code[pc].up))
        for r in sorted(self.roots):
            h.update(struct.pack("<I", r))
        return h.hexdigest()[:16]

    def ranges(self):
        pcs = sorted(self.reach)
        out = []
        s = p0 = pcs[0]
        for pc in pcs[1:]:
            if pc != p0 + 8:
                out.append((s, p0 + 8))
                s = pc
            p0 = pc
        out.append((s, p0 + 8))
        return out


def writes_vf0(p):
    f = p.uw & 0x3F
    if (f & 0x3C) == 0x3C:
        sub = (p.uw & 3) | ((p.uw >> 4) & 0x7C)
        return (0x10 <= sub <= 0x17 or sub == 0x1D) and ((p.uw >> 16) & 0x1F) == 0
    return ((p.uw >> 6) & 0x1F) == 0


# ---- emission ---------------------------------------------------------------------------------------

class Emitter:
    def __init__(self, unit, uid, exact_flags=True):
        self.u = unit
        self.uid = uid
        self.code = unit.code
        self.blocks = unit.blocks
        self.mac_live = self.mac_liveness() if not exact_flags else {pc for pc in unit.reach if self.code[pc].writes_mac()}

    def mac_liveness(self):
        code = self.code
        reach = self.u.reach
        producers = {pc for pc in reach if code[pc].writes_mac()}
        readers = [pc for pc in reach if code[pc].reads_mac() or self.generic_lower(code[pc])]
        preds = {pc: set() for pc in reach}
        for pc in reach:
            p = code[pc]
            prev_pc = (pc - 8) & PC_MASK
            prev2 = code.get((pc - 16) & PC_MASK) if ((pc - 16) & PC_MASK) in reach else None
            if prev_pc in reach and not (prev2 and (prev2.op in (0x20, 0x21) or prev2.is_jump or prev2.ebit)):
                preds[pc].add(prev_pc)
            if p.is_branch:
                for t in self.u.successors(pc):
                    if t in preds:
                        preds[t].add(next_pc(pc))
            if p.is_jump:
                for t in self.u.successors(pc):
                    if t in preds:
                        preds[t].add(next_pc(pc))
        unknown = set(self.u.roots)
        live = set()
        for r in readers:
            if r in unknown:
                return producers
            work, seen = [(q, 1) for q in preds[r]], set()
            while work:
                pc, d = work.pop()
                if (pc, d) in seen:
                    continue
                seen.add((pc, d))
                if d > 64 or (pc in unknown and not (pc in producers and d >= 4)):
                    return producers
                if pc in producers:
                    live.add(pc)
                    if d >= 4:
                        continue
                work.extend((q, d + 1) for q in preds[pc])
        return live

    @staticmethod
    def generic_lower(p):
        """Lower ops left to execLower (they may read MAC/status: treat as flag readers)."""
        return not p.ibit and p.op not in (0x00, 0x01, 0x04, 0x05, 0x08, 0x09, 0x10, 0x11, 0x12, 0x13, 0x1A, 0x1C,
                                           0x20, 0x21, 0x24, 0x25, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F) \
            and not (p.op == 0x40 and (p.lo & 0x3F) in (0x30, 0x31, 0x32, 0x34, 0x35)) \
            and p.special not in (0x30, 0x31, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x64,
                                  0x68, 0x69, 0x6C, 0x73, 0x78) and not p.lower_nop()

    def go(self, target, indent):
        if target in self.blocks:
            return "%sgoto B_%04X;" % (indent, target)
        return "%s{ writeBack(); return handoff(vu, bk, 0x%04Xu); }" % (indent, target)

    def emit(self, w):
        w("static int unit_%d(VU1Interpreter &vu, Run &run, uint32_t startPc)" % self.uid)
        w("{")
        w("    Backup bk{};")
        w("    if (vu.m_viBranchBackupValid) { bk.cur = vu.m_viBranchBackupReg; bk.curValue = vu.m_viBranchBackupValue; }")
        w("    alignas(16) float lvf[32][4];")
        w("    int32_t lvi[16];")
        w("    alignas(16) float lacc[4];")
        w("    std::memcpy(lvf, vu.m_state.vf, sizeof(lvf));")
        w("    std::memcpy(lvi, vu.m_state.vi, sizeof(lvi));")
        w("    std::memcpy(lacc, vu.m_state.acc, sizeof(lacc));")
        w("    auto spillVf = [&]() { std::memcpy(vu.m_state.vf, lvf, sizeof(lvf)); std::memcpy(vu.m_state.acc, lacc, sizeof(lacc)); };")
        w("    auto writeBack = [&]() { spillVf(); std::memcpy(vu.m_state.vi, lvi, sizeof(lvi)); };")
        w("    auto reloadAll = [&]() { std::memcpy(lvf, vu.m_state.vf, sizeof(lvf)); std::memcpy(lvi, vu.m_state.vi, sizeof(lvi)); std::memcpy(lacc, vu.m_state.acc, sizeof(lacc)); };")
        w("    uint8_t *const mem = run.mem;")
        w("    const uint32_t dm = run.dataMask;")
        w("    (void)mem; (void)dm; (void)reloadAll;")
        w("    switch (startPc)")
        w("    {")
        for b in sorted(self.blocks):
            w("    case 0x%04X: goto B_%04X;" % (b, b))
        w("    default: return kNotLifted;")
        w("    }")
        for start in sorted(self.blocks):
            self.emit_block(start, w)
        w("}")

    def emit_block(self, start, w):
        pairs, succ, kind = self.blocks[start]
        w("B_%04X:" % start)
        w("    if (vu.m_cycle >= run.budgetEnd) { writeBack(); return yieldAt(vu, bk, 0x%04Xu); }" % start)
        if kind == "fall":
            for pc in pairs:
                self.emit_pair(pc, w)
            w(self.go(next_pc(pairs[-1]), "    "))
            return
        if kind == "end":
            for pc in pairs[:-2]:
                self.emit_pair(pc, w)
            for pc in pairs[-2:]:
                self.emit_pair(pc, w, delay_slot=True)
            w("    vu.m_state.pc = 0x%04Xu;" % next_pc(pairs[-1]))
            w("    writeBack();")
            w("    return finish(vu, bk);")
            return
        for pc in pairs[:-2]:
            self.emit_pair(pc, w)
        bpc, slot = pairs[-2], pairs[-1]
        p = self.code[bpc]
        w("    {")
        self.emit_pair(bpc, w, branch=True, indent="        ")
        self.emit_pair(slot, w, indent="        ", delay_slot=True)
        if p.is_jump:
            w("        switch (jt)")
            w("        {")
            for b in sorted(self.blocks):
                w("        case 0x%04Xu: goto B_%04X;" % (b, b))
            w("        default: writeBack(); return handoff(vu, bk, jt);")
            w("        }")
        elif p.op in (0x20, 0x21):
            w(self.go(p.branch_target, "        "))
        else:
            w("        if (taken)")
            w(self.go(p.branch_target, "            "))
            w(self.go((bpc + 16) & PC_MASK, "        "))
        w("    }")

    def emit_upper(self, p):
        op = p.upper_op()
        uw, dest = p.uw, (p.uw >> 21) & 0xF
        f = uw & 0x3F
        if op is None and (f & 0x3C) == 0x3C and ((uw & 3) | ((uw >> 4) & 0x7C)) == 0x1F:  # CLIP
            return ["opClip(vu, VF(%d), VF(%d)[3]); run.nextDue = 0;" % ((uw >> 11) & 0x1F, (uw >> 16) & 0x1F)]
        if op is None:
            if p.upper_nop():
                return []
            return ["writeBack(); upperGeneric(vu, 0x%08Xu); reloadAll(); run.nextDue = 0;" % uw]
        if not dest:
            return []
        kind, operand, to_acc = op
        fd, fs, ft = (uw >> 6) & 0x1F, (uw >> 11) & 0x1F, (uw >> 16) & 0x1F
        lanes = [c for c in range(4) if dest & (8 >> c)]
        out = ["{ float r[4];"]
        a = lambda c: "nrm(VF(%d)[%d])" % (fs, c)
        acc = lambda c: "nrm(lacc[%d])" % c
        if operand.startswith("bc"):
            out.append("  const float b = nrm(VF(%d)[%s]);" % (ft, operand[2]))
            b = lambda c: "b"
        elif operand == "q":
            out.append("  const float b = nrm(vu.m_state.q);")
            b = lambda c: "b"
        elif operand == "i":
            out.append("  const float b = nrm(vu.m_state.i);")
            b = lambda c: "b"
        else:
            b = lambda c: "nrm(VF(%d)[%d])" % (ft, c)
        for c in lanes:
            if kind == "add":
                e = "%s + %s" % (a(c), b(c))
            elif kind == "sub":
                e = "%s - %s" % (a(c), b(c))
            elif kind == "mul":
                e = "%s * %s" % (a(c), b(c))
            elif kind == "madd":
                e = "%s + %s * %s" % (acc(c), a(c), b(c))
            elif kind == "msub":
                e = "%s - %s * %s" % (acc(c), a(c), b(c))
            elif kind in ("max", "mini"):
                e = "%s(%s, %s)" % ("fmaxv" if kind == "max" else "fminv", a(c), b(c))
            elif kind in ("opmsub", "opmul"):
                l, rr = (1, 2, 0, 3)[c], (2, 0, 1, 3)[c]
                prod = "nrm(VF(%d)[%d]) * nrm(VF(%d)[%d])" % (fs, l, ft, rr)
                e = "0.0f" if c == 3 else ("%s - %s" % (acc(c), prod) if kind == "opmsub" else prod)
            elif kind.startswith("itof"):
                sh = int(kind[4:])
                conv = "static_cast<float>(static_cast<int32_t>(lowBits(VF(%d)[%d])))" % (fs, c)
                e = conv if sh == 0 else "%s / %d.0f" % (conv, 1 << sh)
            elif kind.startswith("ftoi"):
                e = "ftoi(%s, %d.0f)" % (a(c), 1 << int(kind[4:]))
            elif kind == "abs":
                e = "std::fabs(%s)" % a(c)
            out.append("  r[%d] = %s;" % (c, e))
        if kind in ("max", "mini") or kind.startswith(("itof", "ftoi")) or kind == "abs":
            dst = ft if kind.startswith(("itof", "ftoi")) or kind == "abs" else fd
            if dst:
                for c in lanes:
                    out.append("  VF(%d)[%d] = r[%d];" % (dst, c, c))
        else:
            dst = "lacc" if to_acc else "VF(%d)" % fd
            if not to_acc and fd == 0:
                raise Unsupported("FMAC op writes VF0 at %04X" % p.pc)
            live = p.pc in self.mac_live
            out.append("  fmacStore(vu, 0x%08Xu, r, %s, lvf, lacc, 0x%X, %s);%s"
                       % (uw, dst, dest, "true" if live else "false", " run.nextDue = 0;" if live else ""))
        out.append("}")
        return out

    def emit_pair(self, pc, w, branch=False, indent="    ", delay_slot=False):
        p = self.code[pc]
        lines = []
        L = lines.append
        lo = p.lo
        ft, fs, fd = (lo >> 16) & 0x1F, (lo >> 11) & 0x1F, (lo >> 6) & 0x1F
        it, is_, id_ = ft & 0xF, fs & 0xF, fd & 0xF
        dest = (lo >> 21) & 0xF
        imm11 = sext(lo & 0x7FF, 11)

        L("// %04X  %08X %08X" % (pc, p.lo, p.up))
        L("step(vu, run);")
        if not p.ibit:
            if p.special in (0x38, 0x39, 0x3A, 0x3B):
                L("waitFdiv(vu);")
            elif p.special in EFU_SPECIALS:
                L("waitEfuResource(vu);")
            elif p.special == 0x7B:
                L("waitP(vu);")
            elif p.special == 0x64:
                L("waitP(vu);")  # MFP: census saw P ready at every read under the cycle model
        lower = []
        LO = lower.append
        recorded = [False]

        def store_lanes(addr_expr, src_expr):
            for c in range(4):
                if dest & (8 >> c):
                    LO("std::memcpy(mem + %s + %du, &%s[%d], 4);" % (addr_expr, c * 4, src_expr, c))

        def load_lanes(reg, addr_expr):
            if reg == 0:
                return
            for c in range(4):
                if dest & (8 >> c):
                    LO("std::memcpy(&VF(%d)[%d], mem + %s + %du, 4);" % (reg, c, addr_expr, c * 4))

        def vi_write(reg, expr, delays_branch):
            if reg == 0:
                return
            if delays_branch:
                LO("bk.next = %d; bk.nextValue = VI(%d);" % (reg, reg))
                recorded[0] = True
            LO("VI(%d) = static_cast<int16_t>(%s);" % (reg, expr))

        generic = False
        if branch:
            pass
        elif p.ibit or p.lower_nop():
            pass
        elif p.op == 0x00:  # LQ
            if ft:
                LO("{ const uint32_t a = (static_cast<uint32_t>(VI(%d) + (%d)) * 16u) & dm;" % (is_, imm11))
                load_lanes(ft, "a")
                LO("}")
        elif p.op == 0x01:  # SQ
            LO("{ const uint32_t a = (static_cast<uint32_t>(VI(%d) + (%d)) * 16u) & dm;" % (it, imm11))
            store_lanes("a", "VF(%d)" % fs)
            LO("}")
        elif p.op == 0x04:  # ILW
            comp = 0 if dest & 8 else 1 if dest & 4 else 2 if dest & 2 else 3
            if it:
                LO("{ const uint32_t a = (static_cast<uint32_t>(VI(%d) + (%d)) * 16u) & dm; uint32_t v; "
                   "std::memcpy(&v, mem + a + %du, 4);" % (is_, imm11, comp * 4))
                LO("  VI(%d) = static_cast<int16_t>(v & 0xFFFFu); }" % it)
        elif p.op == 0x05:  # ISW
            LO("{ const uint32_t a = (static_cast<uint32_t>(VI(%d) + (%d)) * 16u) & dm; "
               "const uint32_t v = static_cast<uint16_t>(VI(%d));" % (is_, imm11, it))
            for c in range(4):
                if dest & (8 >> c):
                    LO("  std::memcpy(mem + a + %du, &v, 4);" % (c * 4))
            LO("}")
        elif p.op in (0x08, 0x09):  # IADDIU / ISUBIU
            imm15 = (lo & 0x7FF) | ((lo >> 10) & 0x7800)
            vi_write(it, "VI(%d) %s %d" % (is_, "+" if p.op == 0x08 else "-", imm15), True)
        elif p.op == 0x10:  # FCEQ
            LO("VI(1) = (vu.m_state.clip & 0xFFFFFFu) == 0x%06Xu ? 1 : 0;" % (lo & 0xFFFFFF))
        elif p.op == 0x11:  # FCSET
            LO("vu.queueFcset(0x%06Xu);" % (lo & 0xFFFFFF))
            LO("run.nextDue = 0;")
        elif p.op == 0x12:  # FCAND
            LO("VI(1) = (vu.m_state.clip & 0x%06Xu) != 0u ? 1 : 0;" % (lo & 0xFFFFFF))
        elif p.op == 0x13:  # FCOR
            LO("VI(1) = ((vu.m_state.clip | 0x%06Xu) & 0xFFFFFFu) == 0xFFFFFFu ? 1 : 0;" % (lo & 0xFFFFFF))
        elif p.op == 0x1A:  # FMAND
            vi_write(it, "vu.m_state.mac & static_cast<uint16_t>(VI(%d))" % is_, False)
        elif p.op == 0x1C:  # FCGET
            vi_write(it, "vu.m_state.clip & 0x0FFFu", False)
        elif p.op == 0x40 and (lo & 0x3F) in (0x30, 0x31, 0x34, 0x35):
            sym = {0x30: "+", 0x31: "-", 0x34: "&", 0x35: "|"}[lo & 0x3F]
            vi_write(id_, "VI(%d) %s VI(%d)" % (is_, sym, it), True)
        elif p.op == 0x40 and (lo & 0x3F) == 0x32:  # IADDI
            vi_write(it, "VI(%d) + (%d)" % (is_, sext((lo >> 6) & 0x1F, 5)), True)
        elif p.special == 0x30:  # MOVE
            if ft and dest and ft != fs:
                for c in range(4):
                    if dest & (8 >> c):
                        LO("VF(%d)[%d] = VF(%d)[%d];" % (ft, c, fs, c))
        elif p.special == 0x31:  # MR32
            if ft and dest:
                LO("{ const float t[4] = {VF(%d)[1], VF(%d)[2], VF(%d)[3], VF(%d)[0]};" % (fs, fs, fs, fs))
                for c in range(4):
                    if dest & (8 >> c):
                        LO("  VF(%d)[%d] = t[%d];" % (ft, c, c))
                LO("}")
        elif p.special in (0x34, 0x36):  # LQI / LQD
            if p.special == 0x36:
                vi_write(is_, "VI(%d) - 1" % is_, True)
            LO("{ const uint32_t a = (static_cast<uint32_t>(static_cast<uint16_t>(VI(%d))) * 16u) & dm;" % is_)
            load_lanes(ft, "a")
            LO("}")
            if p.special == 0x34:
                vi_write(is_, "VI(%d) + 1" % is_, True)
        elif p.special in (0x35, 0x37):  # SQI / SQD
            if p.special == 0x37:
                vi_write(it, "VI(%d) - 1" % it, True)
            LO("{ const uint32_t a = (static_cast<uint32_t>(static_cast<uint16_t>(VI(%d))) * 16u) & dm;" % it)
            store_lanes("a", "VF(%d)" % fs)
            LO("}")
            if p.special == 0x35:
                vi_write(it, "VI(%d) + 1" % it, True)
        elif p.special in (0x3B, 0x7B):  # WAITQ / WAITP
            pass
        elif p.special == 0x3C:  # MTIR
            vi_write(it, "lowBits(VF(%d)[%d]) & 0xFFFFu" % (fs, (lo >> 21) & 3), True)
        elif p.special == 0x3D:  # MFIR
            if ft and dest:
                LO("{ const int32_t v = static_cast<int16_t>(VI(%d)); float f; std::memcpy(&f, &v, 4);" % is_)
                for c in range(4):
                    if dest & (8 >> c):
                        LO("  VF(%d)[%d] = f;" % (ft, c))
                LO("}")
        elif p.special == 0x64:  # MFP
            if ft and dest:
                for c in range(4):
                    if dest & (8 >> c):
                        LO("VF(%d)[%d] = vu.m_state.p;" % (ft, c))
        elif p.special in (0x68, 0x69):  # XTOP / XITOP
            vi_write(it, "vu.m_state.%s & 0x3FFu" % ("top" if p.special == 0x68 else "itop"), False)
        elif p.special == 0x6C:  # XGKICK
            LO("xgkick(vu, static_cast<uint16_t>(VI(%d)));" % is_)
        elif p.special == 0x38:
            LO("opDiv(vu, VF(%d)[%d], VF(%d)[%d]);" % (fs, (lo >> 21) & 3, ft, (lo >> 23) & 3))
            LO("run.nextDue = 0;")
        elif p.special == 0x39:
            LO("opSqrt(vu, VF(%d)[%d]);" % (ft, (lo >> 23) & 3))
            LO("run.nextDue = 0;")
        elif p.special == 0x3A:
            LO("opRsqrt(vu, VF(%d)[%d], VF(%d)[%d]);" % (fs, (lo >> 21) & 3, ft, (lo >> 23) & 3))
            LO("run.nextDue = 0;")
        elif p.special == 0x73:
            LO("opErleng(vu, VF(%d));" % fs)
            LO("run.nextDue = 0;")
        elif p.special == 0x78:
            LO("opEsqrt(vu, VF(%d)[%d]);" % (fs, (lo >> 21) & 3))
            LO("run.nextDue = 0;")
        else:
            generic = True
            LO("writeBack(); lowerGeneric(vu, run, 0x%08Xu, 0x%08Xu); reloadAll();" % (lo, p.up))
            LO("run.nextDue = 0;")

        if branch:
            if p.is_jump:
                L("const uint32_t jt = (static_cast<uint32_t>(static_cast<uint16_t>(bv(lvi, bk, %d))) * 8u) & 0x3FFFu;" % is_)
            elif p.op not in (0x20, 0x21):
                cond = {0x28: "bv(lvi, bk, %d) == bv(lvi, bk, %d)" % (is_, it),
                        0x29: "bv(lvi, bk, %d) != bv(lvi, bk, %d)" % (is_, it),
                        0x2C: "bv(lvi, bk, %d) < 0" % is_, 0x2D: "bv(lvi, bk, %d) > 0" % is_,
                        0x2E: "bv(lvi, bk, %d) <= 0" % is_, 0x2F: "bv(lvi, bk, %d) >= 0" % is_}[p.op]
                L("const bool taken = %s;" % cond)

        uwr = p.upper_vf_write()
        shadow = uwr and (uwr in p.lower_vf_regs()) and lower and not generic
        if generic and uwr and uwr in p.lower_vf_regs():
            raise Unsupported("generic lower op shares VF%d with the upper at %04X" % (uwr, pc))
        if shadow:
            L("{ float o[4], u[4]; std::memcpy(o, VF(%d), 16);" % uwr)
        if not p.upper_nop():
            lines.extend(self.emit_upper(p))
        if p.ibit:
            L("{ float f; const uint32_t bits = 0x%08Xu; std::memcpy(&f, &bits, 4); vu.m_state.i = vu.normalizeOperand(f); }" % p.lo)
        if shadow:
            L("  std::memcpy(u, VF(%d), 16); std::memcpy(VF(%d), o, 16);" % (uwr, uwr))
        lines.extend(lower)
        if shadow:
            L("  std::memcpy(VF(%d), u, 16); }" % uwr)
        if branch and p.op in (0x21, 0x25) and it:
            L("VI(%d) = %d;" % (it, (pc + 16) // 8))
        # the branch backup is valid for the next pair only
        L("bk.cur = bk.next; bk.curValue = bk.nextValue; bk.next = 0;" if recorded[0] else "bk.cur = 0;")
        L("tick(vu);")
        if p.special == 0x6C and not p.ibit and not delay_slot:
            # a broken GIF packet stops the interpreter after this pair
            L("if (vu.m_stopRequested) { writeBack(); return handoff(vu, bk, 0x%04Xu); }" % next_pc(pc))
        for line in lines:
            w(indent + line)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("census", nargs="+")
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("--cover", type=float, default=9.0, help="emit units until this share of census pairs is covered")
    ap.add_argument("--exact-flags", action="store_true")
    ap.add_argument("--v1", action="store_true", help="first generation of the emitted code")
    args = ap.parse_args()
    images = []
    jr = {}
    for cdir in args.census:
        gg = json.load(open(os.path.join(cdir, "gitaroo_census.json")))
        for src, tgt, cnt in gg["jumps"]:
            jr.setdefault(src, set()).add(tgt)
        for im in gg["images"]:
            images.append((cdir, im))
    g = {"images": [im for _, im in images]}
    units = {}
    skipped = []
    for cdir, im in images:
        code = open(os.path.join(cdir, "vu1_%s.bin" % im["crc"]), "rb").read()
        assert len(code) == CODE_BYTES
        pcc = {int(k): v for k, v in im["pc_count"].items()}
        starts = {int(e) for e in im["entries"]}
        # MSCNT continues after an E bit: the pair after an E-bit delay slot is a start too
        for pc in pcc:
            lo, up = struct.unpack_from("<II", code, (pc - 16) & PC_MASK)
            if up & 0x40000000 and not up & 0x80000000 or (up & 0x40000000 and up & 0x80000000):
                starts.add(pc)
        for entry in sorted(starts):
            try:
                u = Unit(code, entry, jr)
            except Unsupported as e:
                skipped.append((im["crc"], entry, str(e), 0))
                continue
            instrs = sum(pcc.get(pc, 0) for pc in u.reach)
            k = u.key()
            if k in units:
                units[k][1] += instrs
            else:
                units[k] = [u, instrs]
    total = sum(sum(im["pc_count"].values()) for im in g["images"])
    order = sorted(units.values(), key=lambda v: -v[1])
    chosen, acc = [], 0
    for u, n in order:
        if acc >= args.cover * total and chosen:
            break
        chosen.append(u)
        acc += n
    print("units: %d distinct, %d chosen (%.2f%% of %d census pairs); skipped %d (%d pairs)"
          % (len(units), len(chosen), 100.0 * acc / max(total, 1), total, len(skipped), sum(s[3] for s in skipped)))
    for s in skipped:
        print("  skipped %s entry %04X: %s (%d pairs)" % s)

    os.makedirs(args.out, exist_ok=True)
    tab, fn = [], []
    tab.append("// Generated by fnr3lift.py -- do not edit. Namespace-scope tables for the lifted FNR3 VU1 units.")
    tab.append("namespace fnr3lift {")
    tab.append("struct UnitDesc { uint32_t entry; uint16_t rangeFirst, rangeCount; };")
    tab.append("struct CodeRange { uint16_t begin, end; uint32_t wordFirst; };")
    words, ranges, descs, starts = [], [], [], []
    for uid, u in enumerate(chosen):
        rs = u.ranges()
        descs.append((u.entry, len(ranges), len(rs)))
        for b, e in rs:
            ranges.append((b, e, len(words)))
            for pc in range(b, e, 8):
                words.append(u.code[pc].lo)
                words.append(u.code[pc].up)
        for b in u.blocks:
            starts.append((b, uid))
    tab.append("constexpr uint32_t kUnitCount = %d;" % len(chosen))
    tab.append("constexpr bool kVerifyFlags = %s; // MAC/status exact in every unit (--exact-flags)" % ("true" if args.exact_flags else "false"))
    tab.append("static const UnitDesc kUnits[] = {")
    tab.extend("    {0x%04Xu, %du, %du}," % d for d in descs)
    tab.append("};")
    tab.append("static const CodeRange kRanges[] = {")
    tab.extend("    {0x%04Xu, 0x%04Xu, %du}," % r for r in ranges)
    tab.append("};")
    tab.append("static const uint32_t kWords[] = {")
    for i in range(0, len(words), 8):
        tab.append("    " + " ".join("0x%08Xu," % x for x in words[i:i + 8]))
    tab.append("};")
    starts.sort()
    tab.append("// (block start pc, unit): every place a lifted run can begin")
    tab.append("static const uint32_t kStarts[][2] = {")
    tab.extend("    {0x%04Xu, %du}," % s for s in starts)
    tab.append("};")
    tab.append("static uint64_t g_unitGen[kUnitCount]; // generation + 1 of the cached match")
    tab.append("static bool g_unitMatch[kUnitCount];")
    tab.append("static uint64_t g_lastGen = ~0ull;")
    tab.append("static uint32_t g_lastPc = ~0u;")
    tab.append("static int g_lastUnit = -1;")
    tab.append("} // namespace fnr3lift")
    fn.append("// Generated by fnr3lift.py -- do not edit. Static functions of the local class in VU1Interpreter::run().")
    clones = [0, 0, 0]
    for uid, u in enumerate(chosen):
        buf = []
        if args.v1:
            Emitter(u, uid, args.exact_flags).emit(buf.append)
        else:
            from emit2 import Emitter2
            try:
                em = Emitter2(u, uid, args.exact_flags)
                em.emit(buf.append)
                clones = [clones[0] + len(em.blocks), clones[1] + em.nclones, clones[2] + em.capped]
            except Unsupported as e:
                print("  unit %d entry %04X not emitted: %s" % (uid, u.entry, e))
                buf = ["static int unit_%d(VU1Interpreter &, Run &, uint32_t) { return kNotLifted; }" % uid]
        fn.extend(buf)
    print("blocks %d, with timing variants %d, capped %d" % tuple(clones))
    fn.append("static int runUnit(uint32_t id, VU1Interpreter &vu, Run &run, uint32_t pc)")
    fn.append("{")
    fn.append("    switch (id)")
    fn.append("    {")
    for uid in range(len(chosen)):
        fn.append("    case %d: return unit_%d(vu, run, pc);" % (uid, uid))
    fn.append("    default: return kNotLifted;")
    fn.append("    }")
    fn.append("}")
    open(os.path.join(args.out, "ps2_vu1_fnr3_tables.inc"), "w", newline="\n").write("\n".join(tab) + "\n")
    open(os.path.join(args.out, "ps2_vu1_fnr3_units.inc"), "w", newline="\n").write("\n".join(fn) + "\n")
    print("lines: tables %d, units %d; words %d" % (len(tab), len(fn), len(words)))


if __name__ == "__main__":
    main()
