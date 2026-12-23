"""FNR3 lifter, second generation of the emitted code: whole registers in SSE (__m128) values that live
inside a basic block, no per-pair bookkeeping (cycles are added up statically, pipelines are only looked at
by the pairs that need them)."""
from pairs import Pair, sext, PC_MASK, EFU_SPECIALS
import fnr3lift as v1

next_pc, Unsupported = v1.next_pc, v1.Unsupported
XYZW = 0xF


def blendmask(dest):
    return sum(1 << c for c in range(4) if dest & (8 >> c))


FREE = frozenset()


def lanemask(c):
    return 8 >> c


def usage(p):
    """(vf reads [(reg, lanes)], vi reads, vf writes [(reg, lanes, latency)], vi writes with latency 4) of a pair,
    as decodeUpperUsage/decodeLowerUsage see it"""
    uw, dest = p.uw, (p.uw >> 21) & 0xF
    fd, fs, ft = (uw >> 6) & 0x1F, (uw >> 11) & 0x1F, (uw >> 16) & 0x1F
    op = uw & 0x3F
    rd, vird, wr, viwr = [], [], [], []
    if op <= 0x2F:
        rd.append((fs, dest))
        wr.append((fd, dest, 4))
        if op <= 0x1B:
            rd.append((ft, lanemask(op & 3)))
        elif op >= 0x28:
            rd.append((ft, 0xE if op == 0x2E else dest))
    elif op >= 0x3C:
        sp = (uw & 3) | ((uw >> 4) & 0x7C)
        if sp <= 0xF or 0x18 <= sp <= 0x1C or sp == 0x1E or 0x20 <= sp <= 0x2A or 0x2C <= sp <= 0x2E:
            rd.append((fs, dest))
            if sp <= 0x1B:
                rd.append((ft, lanemask(sp & 3)))
            elif sp >= 0x28:
                rd.append((ft, 0xE if sp == 0x2E else dest))
        elif 0x10 <= sp <= 0x17 or sp == 0x1D:
            rd.append((fs, dest))
            wr.append((ft, dest, 4))
        elif sp == 0x1F:
            rd += [(fs, 0xE), (ft, 1)]
    upw = wr[0][0] if wr and wr[0][0] and wr[0][1] else 0
    lo = p.lo
    if not p.ibit and lo not in (0, 0x8000033C):
        dest = (lo >> 21) & 0xF
        ft, fs, fd = (lo >> 16) & 0x1F, (lo >> 11) & 0x1F, (lo >> 6) & 0x1F
        it, is_ = ft & 15, fs & 15
        o, sp = p.op, p.special
        lw = None
        if o == 0x00:
            vird.append(is_); lw = (ft, dest, 4)
        elif o == 0x01:
            vird.append(it); rd.append((fs, dest))
        elif o == 0x04:
            vird.append(is_); viwr.append((it, 4))
        elif o == 0x05:
            vird += [is_, it]
        elif o in (0x08, 0x09, 0x18, 0x1A, 0x1B):
            vird.append(is_); viwr.append((it, 1))
        elif o in (0x10, 0x12, 0x13):
            viwr.append((1, 1))
        elif o in (0x14, 0x16, 0x17, 0x1C, 0x21):
            viwr.append((it, 1))
        elif o in (0x24, 0x25, 0x2C, 0x2D, 0x2E, 0x2F):
            vird.append(is_)
            if o == 0x25:
                viwr.append((it, 1))
        elif o in (0x28, 0x29):
            vird += [is_, it]
        elif o == 0x40:
            d = lo & 0x3F
            if d in (0x30, 0x31, 0x34, 0x35):
                vird += [is_, it]; viwr.append((fd & 15, 1))
            elif d == 0x32:
                vird.append(is_); viwr.append((it, 1))
            elif sp in (0x30, 0x31):
                rd.append((fs, 0xF if sp == 0x31 else dest)); lw = (ft, dest, 4)
            elif sp in (0x34, 0x36):
                vird.append(is_); viwr.append((is_, 1)); lw = (ft, dest, 4)
            elif sp in (0x35, 0x37):
                vird.append(it); viwr.append((it, 1)); rd.append((fs, dest))
            elif sp in (0x38, 0x39, 0x3A):
                rd.append((ft, lanemask((lo >> 23) & 3)))
                if sp != 0x39:
                    rd.append((fs, lanemask((lo >> 21) & 3)))
            elif sp == 0x3C:
                rd.append((fs, lanemask((lo >> 21) & 3))); viwr.append((it, 1))
            elif sp == 0x3D:
                vird.append(is_); lw = (ft, dest, 4)
            elif sp == 0x3E:
                vird.append(is_); viwr.append((it, 4))
            elif sp == 0x3F:
                vird += [is_, it]
            elif sp in (0x40, 0x41, 0x64):
                lw = (ft, dest, 4)
            elif sp in (0x42, 0x43):
                rd.append((fs, lanemask((lo >> 21) & 3)))
            elif sp in (0x68, 0x69):
                viwr.append((it, 1))
            elif sp == 0x6C:
                vird.append(is_)
            elif sp is not None and 0x70 <= sp <= 0x7E and sp != 0x7B:
                lanes = {0x70: 0xE, 0x71: 0xE, 0x72: 0xE, 0x73: 0xE, 0x74: 0xC, 0x75: 0xA, 0x76: 0xF}.get(sp)
                rd.append((fs, lanes if lanes is not None else lanemask((lo >> 21) & 3)))
        if lw and lw[0] and lw[1] and lw[0] != upw:
            wr.insert(0, lw)
    return rd, vird, [w for w in wr if w[0] and w[1]], [w for w in viwr if w[0]]


def dynamic_wait(p):
    return not p.ibit and (p.special in (0x38, 0x39, 0x3A, 0x3B, 0x7B, 0x6C) or p.special in EFU_SPECIALS)


class Timing:
    """register stalls of a block, given what is still in flight at its start (residue: {(kind, reg, lane): cycles})"""
    def __init__(self, code, pairs, residue):
        ready = dict(residue)
        t = 0
        self.stall = []
        writer = {}
        for n, pc in enumerate(pairs):
            rd, vird, wr, viwr = usage(code[pc])
            at, by = t, -1
            for key in [("f", r, c) for r, lanes in rd for c in range(4) if lanes & (8 >> c)] + [("i", r, 0) for r in vird]:
                if ready.get(key, 0) > at:
                    at, by = ready[key], writer.get(key, -1)
            self.stall.append((at - t, by))
            t = at
            for r, lanes, lat in wr:
                for c in range(4):
                    if lanes & (8 >> c):
                        ready[("f", r, c)] = t + lat
                        writer[("f", r, c)] = n
            for r, lat in viwr:
                ready[("i", r, 0)] = t + lat
                writer[("i", r, 0)] = n
            t += 1
        self.exit = frozenset((k, v - t) for k, v in ready.items() if v > t)
        self.key = (tuple(self.stall), self.exit)


class Emitter2(v1.Emitter):
    MAXCLONES = 6

    def plan(self):
        """clones[(block, k)] = Timing; variants of a block that stall differently depending on how it is reached"""
        self.clones, self.byres = {}, {}
        self.count = {}
        work = [(b, FREE) for b in self.blocks]
        while work:
            b, res = work.pop()
            if (b, res) in self.byres:
                continue
            t = Timing(self.code, self.blocks[b][0], dict(res))
            n = self.count.get(b, 0)
            found = None
            for k in range(n):
                if self.clones[(b, k)].key == t.key:
                    found = k
            if found is None and n >= self.MAXCLONES:
                found = 0
                self.capped += 1
            if found is None:
                found = n
                self.clones[(b, n)] = t
                self.count[b] = n + 1
                pairs, succ, kind = self.blocks[b]
                for s in (succ if kind != "end" else []):
                    if s in self.blocks:
                        work.append((s, t.exit))
            self.byres[(b, res)] = found
        # exits lead to (block, exit residue); capped or merged clones already resolved through byres

    def target(self, b, res):
        k = self.byres[(b, res)]
        return "B_%04X" % b if k == 0 else "B_%04X_%d" % (b, k)

    capped = 0

    def emit(self, w):
        self.plan()
        w("static int unit_%d(VU1Interpreter &vu, Run &run, uint32_t startPc)" % self.uid)
        w("{")
        w("    UNIT_PROLOGUE")
        w("    switch (startPc)")
        w("    {")
        for b in sorted(self.blocks):
            w("    case 0x%04X: goto B_%04X;" % (b, b))
        w("    default: return kNotLifted;")
        w("    }")
        self.nclones = sum(self.count.values())
        for start in sorted(self.blocks):
            for k in range(self.count[start]):
                self.emit_block(start, k, w)
        w("    UNIT_EPILOGUE")
        w("}")

    # ---- block-local state ---------------------------------------------------------------------------
    def tmp(self, expr, typ="__m128"):
        self.n += 1
        name = "t%d" % self.n
        self.L("const %s %s = %s;" % (typ, name, expr))
        return name

    def get(self, r):
        """current value of VF r (0..31) or ACC (32)"""
        if r == 0:
            return "vf0"
        if r not in self.cur:
            self.cur[r] = self.tmp("_mm_loadu_ps(%s)" % ("vu.m_state.acc" if r == 32 else "vf[%d]" % r))
            self.clean[r] = 0
        return self.cur[r]

    def cleanlanes(self, r):
        return XYZW if r == 0 else self.clean.get(r, 0)

    def clamped(self, r, lanes):
        """value usable as an FMAC operand: exponent-255 lanes replaced by +-max (denormals: DAZ)"""
        v = self.get(r)
        if (self.cleanlanes(r) & lanes) == lanes:
            return v
        key = (v, "c")
        if key not in self.cache:
            self.cache[key] = self.tmp("clampv(%s)" % v)
        return self.cache[key]

    def normal(self, r, lanes):
        """fully normalised (denormals flushed too), for the ops that move bits"""
        v = self.get(r)
        if (self.cleanlanes(r) & lanes) == lanes:
            return v
        key = (v, "n")
        if key not in self.cache:
            self.cache[key] = self.tmp("nrmv(%s)" % v)
        return self.cache[key]

    def bcast(self, v, c):
        key = (v, "b", c)
        if key not in self.cache:
            self.cache[key] = self.tmp("_mm_shuffle_ps(%s, %s, 0x%02X)" % (v, v, c * 0x55))
        return self.cache[key]

    def put(self, r, value, dest, clean, old=None):
        """VF r / ACC <- value in the dest lanes (old = value the untouched lanes keep)"""
        if r == 0 or not dest:
            return
        cm = XYZW if clean is True else int(clean)
        if dest == XYZW:
            self.cur[r] = value
            self.clean[r] = cm
        else:
            o = old if old is not None else self.get(r)
            oc = self.cleanlanes(r)
            self.cur[r] = self.tmp("_mm_blend_ps(%s, %s, 0x%X)" % (o, value, blendmask(dest)))
            self.clean[r] = (oc & ~dest) | (cm & dest)
        self.dirty.add(r)

    def flush(self):
        for r in sorted(self.dirty):
            self.L("_mm_storeu_ps(%s, %s);" % ("vu.m_state.acc" if r == 32 else "vf[%d]" % r, self.cur[r]))
        self.dirty.clear()

    def forget(self):
        self.cur, self.clean, self.cache = {}, {}, {}

    def cycles(self):
        if self.k:
            self.L("cyc += %du;" % self.k)
            self.k = 0

    def sync(self):
        self.cycles()
        self.L("syncAll(vu, cyc);")

    # ---- blocks --------------------------------------------------------------------------------------
    def go(self, target, indent=""):
        if target in self.blocks:
            return "goto %s;" % self.target(target, self.timing.exit)
        return "{ xpc = 0x%04Xu; xk = kHandoff; goto X_leave; }" % target

    def emit_block(self, start, clone, w):
        pairs, succ, kind = self.blocks[start]
        self.timing = self.clones[(start, clone)]
        self.stalls = dict(zip(pairs, self.timing.stall))
        self.index, self.lastwait = 0, -99
        self.cur, self.clean, self.cache, self.dirty = {}, {}, {}, set()
        self.k, self.n = 0, 0
        self.iconst = None
        self.prev_rec = "dyn"
        self.L = lambda line: w("        " + line)
        L = self.L
        w("B_%04X%s:" % (start, "_%d" % clone if clone else ""))
        w("    if (cyc >= budgetEnd) { xpc = 0x%04Xu; xk = kYield; goto X_leave; }" % start)
        w("    {")
        if kind == "fall":
            for pc in pairs:
                self.emit_pair(pc)
            self.end_block()
            L(self.go(next_pc(pairs[-1])))
        elif kind == "end":
            for pc in pairs[:-2]:
                self.emit_pair(pc)
            for pc in pairs[-2:]:
                self.emit_pair(pc, delay_slot=True)
            self.end_block()
            L("xpc = 0x%04Xu; xk = kEnd; goto X_leave;" % next_pc(pairs[-1]))
        else:
            for pc in pairs[:-2]:
                self.emit_pair(pc)
            bpc, slot = pairs[-2], pairs[-1]
            p = self.code[bpc]
            self.emit_pair(bpc, branch=True)
            self.emit_pair(slot, delay_slot=True)
            self.end_block()
            if p.is_jump:
                L("switch (jt)")
                L("{")
                for b in sorted(self.blocks):
                    known = (b, self.timing.exit) in self.byres
                    L("case 0x%04Xu: %s" % (b, self.go(b) if known else "goto B_%04X;" % b))
                L("default: xpc = jt; xk = kHandoff; goto X_leave;")
                L("}")
            elif p.op in (0x20, 0x21):
                L(self.go(p.branch_target))
            else:
                L("if (taken) %s" % self.go(p.branch_target))
                L(self.go((bpc + 16) & PC_MASK))
        w("    }")

    def end_block(self):
        self.flush()
        self.cycles()
        if self.prev_rec:
            self.L("bkc = %d; bkv = %s;" % self.prev_rec)
        else:
            self.L("bkc = 0;")

    # ---- upper ---------------------------------------------------------------------------------------
    def upper(self, p):
        """emits the upper op, returns a list of register updates to apply after the lower op has read"""
        op = p.upper_op()
        uw, dest = p.uw, (p.uw >> 21) & 0xF
        f = uw & 0x3F
        fd, fs, ft = (uw >> 6) & 0x1F, (uw >> 11) & 0x1F, (uw >> 16) & 0x1F
        if op is None:
            if (f & 0x3C) == 0x3C and ((uw & 3) | ((uw >> 4) & 0x7C)) == 0x1F:  # CLIP
                a, b = self.get(fs), self.get(ft)
                self.sync()
                self.L("vu.m_cycle = cyc; opClipV(vu, %s, %s);" % (a, b))
                return []
            if p.upper_nop():
                return []
            raise Unsupported("upper op %08X at %04X" % (uw, p.pc))
        if not dest:
            return []
        kind, operand, to_acc = op
        if p.pc in self.mac_live:
            return "generic"
        minmax = kind in ("max", "mini")
        val = self.normal if minmax else self.clamped
        opm = kind in ("opmsub", "opmul")
        if opm:
            if dest & 1:
                raise Unsupported("%s with w at %04X" % (kind, p.pc))
            va, vb = self.clamped(fs, 0xE), self.clamped(ft, 0xE)
            a = self.tmp("_mm_shuffle_ps(%s, %s, _MM_SHUFFLE(3, 0, 2, 1))" % (va, va))
            b = self.tmp("_mm_shuffle_ps(%s, %s, _MM_SHUFFLE(3, 1, 0, 2))" % (vb, vb))
        elif kind.startswith("itof"):
            sh = int(kind[4:])
            e = "_mm_cvtepi32_ps(_mm_castps_si128(%s))" % self.get(fs)
            if sh:
                e = "_mm_mul_ps(%s, _mm_set1_ps(1.0f / %d.0f))" % (e, 1 << sh)
            return [(ft, self.tmp(e), dest, True)]
        elif kind.startswith("ftoi"):
            return [(ft, self.tmp("ftoiv(%s, %d.0f)" % (self.clamped(fs, dest), 1 << int(kind[4:]))), dest, False)]
        elif kind == "abs":
            return [(ft, self.tmp("_mm_and_ps(%s, kAbs)" % self.normal(fs, dest)), dest, True)]
        else:
            a = val(fs, dest)
            if operand.startswith("bc"):
                c = int(operand[2])
                b = self.bcast(val(ft, 8 >> c), c)
            elif operand == "q":
                self.L("syncQ(vu, cyc + %du);" % self.k)
                b = self.tmp("_mm_set1_ps(vu.m_state.q)")  # always normalised by queueQ
                b = self.tmp("nrmv(%s)" % b)
            elif operand == "i":
                if self.iconst is None:
                    b = self.tmp("nrmv(_mm_set1_ps(vu.m_state.i))")
                else:
                    b = self.tmp("_mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0x%08Xu)))" % self.iconst)
            else:
                b = val(ft, dest)
        lanes = blendmask(dest)
        if kind == "add":
            e = "_mm_add_ps(%s, %s)" % (a, b)
        elif kind == "sub":
            e = "_mm_sub_ps(%s, %s)" % (a, b)
        elif kind in ("mul", "opmul"):
            e = "_mm_mul_ps(%s, %s)" % (a, b)
        elif kind == "madd":
            e = "maddv(vu, %s, %s, %s, 0x%X)" % (self.clamped(32, dest), a, b, lanes)
        elif kind in ("msub", "opmsub"):
            e = "msubv(vu, %s, %s, %s, 0x%X)" % (self.clamped(32, dest), a, b, lanes)
        elif kind == "max":
            e = "_mm_max_ps(%s, %s)" % (a, b)
        elif kind == "mini":
            e = "_mm_min_ps(%s, %s)" % (a, b)
        if not to_acc and fd == 0 and not minmax:
            raise Unsupported("FMAC op writes VF0 at %04X" % p.pc)
        return [(32 if to_acc else fd, self.tmp(e), dest, True)]

    # ---- pairs ---------------------------------------------------------------------------------------
    def vi(self, r):
        return "i%d" % r if r else "0"

    def bvi(self, r):
        """a branch reads the VI value from before the previous pair's IADDIU & co."""
        if r == 0:
            return "0"
        if self.prev_rec == "dyn":
            return "static_cast<int16_t>(bkc == %d ? bkv : i%d)" % (r, r)
        if self.prev_rec and self.prev_rec[0] == r:
            return "static_cast<int16_t>(%s)" % self.prev_rec[1]
        return "static_cast<int16_t>(i%d)" % r

    def lane(self, r, c):
        v = self.get(r)
        return "lane%d(%s)" % (c, v)

    def emit_pair(self, pc, branch=False, delay_slot=False):
        p, L = self.code[pc], self.L
        lo = p.lo
        ft, fs, fd = (lo >> 16) & 0x1F, (lo >> 11) & 0x1F, (lo >> 6) & 0x1F
        it, is_, id_ = ft & 0xF, fs & 0xF, fd & 0xF
        dest = (lo >> 21) & 0xF
        imm11 = sext(lo & 0x7FF, 11)
        L("// %04X  %08X %08X" % (pc, p.lo, p.up))
        rec = None

        # register stalls: known statically, except that a wait for Q/P/XGKICK since the write may already have
        # covered them (slack = cycles gained that way)
        st, writer = self.stalls[pc]
        if st and writer < self.lastwait and self.index - self.lastwait <= 4:
            self.cycles()
            L("stallLeft(cyc, slack, %du);" % st)
        else:
            self.k += st
        if dynamic_wait(p):
            self.cycles()
            L("slack = 0u - cyc;" if self.index - self.lastwait > 4 else "slack -= cyc;")

        # waits come before the pair issues
        if not p.ibit:
            if p.special in (0x38, 0x39, 0x3A, 0x3B):
                self.cycles()
                L("waitQ(vu, cyc);")
            elif p.special in EFU_SPECIALS:
                self.cycles()
                L("waitEfu(vu, cyc);")
            elif p.special in (0x7B, 0x64):
                self.cycles()
                L("waitPv(vu, cyc);")

            elif p.special == 0x6C:
                L("if (cyc < kickEnd) cyc = kickEnd;")
        if dynamic_wait(p):
            L("slack += cyc;")
            self.lastwait = self.index
        self.index += 1

        # upper
        stale = 0
        ups = [] if p.upper_nop() else self.upper(p)
        lower_nop = branch or p.ibit or p.lower_nop()
        if ups == "generic":
            if self.generic_lower(p):
                raise Unsupported("flag upper next to a generic lower at %04X" % p.pc)
            # the lower op must see the registers from before the pair
            old = {} if lower_nop else {r: self.get(r) for r in p.lower_vf_regs()}
            self.flush()
            self.sync()
            L("vu.m_cycle = cyc; upperGenericV(vu, 0x%08Xu);" % p.uw)
            self.forget()
            self.cur.update(old)
            ups, stale = [], p.upper_vf_write()
        uwr = p.upper_vf_write()

        # lower: vf results are collected, the pair's upper result wins on the same register
        res = []

        def addr(reg, imm):
            return self.tmp("(static_cast<uint32_t>(%s + (%d)) * 16u) & dm" % (self.vi(reg), imm), "uint32_t")

        def uaddr(reg):
            return self.tmp("(static_cast<uint32_t>(static_cast<uint16_t>(%s)) * 16u) & dm" % self.vi(reg), "uint32_t")

        def store(a, r):
            if not dest:
                return
            v = self.get(r)
            if dest != XYZW:
                v = "_mm_blend_ps(LDQ(%s), %s, 0x%X)" % (a, v, blendmask(dest))
            L("STQ(%s, %s);" % (a, v))

        def vi_write(reg, expr, delays):
            nonlocal rec
            if reg == 0:
                return
            if delays:
                self.n += 1
                L("const int32_t o%d = i%d;" % (self.n, reg))
                rec = (reg, "o%d" % self.n)
            L("i%d = static_cast<int16_t>(%s);" % (reg, expr))

        if lower_nop:
            pass
        elif p.op == 0x00:  # LQ
            if ft and dest:
                res.append((ft, self.tmp("LDQ(%s)" % addr(is_, imm11)), dest, False))
        elif p.op == 0x01:  # SQ
            store(addr(it, imm11), fs)
        elif p.op == 0x04:  # ILW
            comp = 0 if dest & 8 else 1 if dest & 4 else 2 if dest & 2 else 3
            if it:
                L("i%d = static_cast<int16_t>(LDW(%s + %du) & 0xFFFFu);" % (it, addr(is_, imm11), comp * 4))
        elif p.op == 0x05:  # ISW
            a = addr(is_, imm11)
            for c in range(4):
                if dest & (8 >> c):
                    L("STW(%s + %du, static_cast<uint16_t>(%s));" % (a, c * 4, self.vi(it)))
        elif p.op in (0x08, 0x09):  # IADDIU / ISUBIU
            imm15 = (lo & 0x7FF) | ((lo >> 10) & 0x7800)
            vi_write(it, "%s %s %d" % (self.vi(is_), "+" if p.op == 0x08 else "-", imm15), True)
        elif p.op in (0x10, 0x12, 0x13, 0x1C):  # FCEQ FCAND FCOR FCGET
            self.sync()
            imm = lo & 0xFFFFFF
            if p.op == 0x10:
                L("i1 = (vu.m_state.clip & 0xFFFFFFu) == 0x%06Xu ? 1 : 0;" % imm)
            elif p.op == 0x12:
                L("i1 = (vu.m_state.clip & 0x%06Xu) != 0u ? 1 : 0;" % imm)
            elif p.op == 0x13:
                L("i1 = ((vu.m_state.clip | 0x%06Xu) & 0xFFFFFFu) == 0xFFFFFFu ? 1 : 0;" % imm)
            else:
                vi_write(it, "vu.m_state.clip & 0x0FFFu", False)
        elif p.op == 0x11:  # FCSET
            self.sync()
            L("vu.m_cycle = cyc; vu.queueFcset(0x%06Xu);" % (lo & 0xFFFFFF))
        elif p.op == 0x1A:  # FMAND
            self.sync()
            vi_write(it, "vu.m_state.mac & static_cast<uint16_t>(%s)" % self.vi(is_), False)
        elif p.op == 0x40 and (lo & 0x3F) in (0x30, 0x31, 0x34, 0x35):
            sym = {0x30: "+", 0x31: "-", 0x34: "&", 0x35: "|"}[lo & 0x3F]
            vi_write(id_, "%s %s %s" % (self.vi(is_), sym, self.vi(it)), True)
        elif p.op == 0x40 and (lo & 0x3F) == 0x32:  # IADDI
            vi_write(it, "%s + (%d)" % (self.vi(is_), sext((lo >> 6) & 0x1F, 5)), True)
        elif p.special == 0x30:  # MOVE
            if ft and dest and ft != fs:
                res.append((ft, self.get(fs), dest, self.cleanlanes(fs) if self.cleanlanes(fs) != XYZW else True))
        elif p.special == 0x31:  # MR32
            if ft and dest:
                v = self.get(fs)
                res.append((ft, self.tmp("_mm_shuffle_ps(%s, %s, _MM_SHUFFLE(0, 3, 2, 1))" % (v, v)), dest,
                            self.cleanlanes(fs) == XYZW))
        elif p.special in (0x34, 0x36):  # LQI / LQD
            if p.special == 0x36:
                vi_write(is_, "%s - 1" % self.vi(is_), True)
            if ft and dest:
                res.append((ft, self.tmp("LDQ(%s)" % uaddr(is_)), dest, False))
            if p.special == 0x34:
                vi_write(is_, "%s + 1" % self.vi(is_), True)
        elif p.special in (0x35, 0x37):  # SQI / SQD
            if p.special == 0x37:
                vi_write(it, "%s - 1" % self.vi(it), True)
            store(uaddr(it), fs)
            if p.special == 0x35:
                vi_write(it, "%s + 1" % self.vi(it), True)
        elif p.special in (0x3B, 0x7B):  # WAITQ / WAITP
            pass
        elif p.special == 0x3C:  # MTIR
            v = self.get(fs)
            c = (lo >> 21) & 3
            e = "_mm_cvtsi128_si32(_mm_castps_si128(%s))" % v if c == 0 else \
                "_mm_extract_epi16(_mm_castps_si128(%s), %d)" % (v, c * 2)
            vi_write(it, e, True)
        elif p.special == 0x3D:  # MFIR
            if ft and dest:
                res.append((ft, self.tmp("_mm_castsi128_ps(_mm_set1_epi32(static_cast<int16_t>(%s)))" % self.vi(is_)), dest, False))
        elif p.special == 0x64:  # MFP
            if ft and dest:
                res.append((ft, self.tmp("_mm_set1_ps(vu.m_state.p)"), dest, False))
        elif p.special in (0x68, 0x69):  # XTOP / XITOP
            vi_write(it, "vu.m_state.%s & 0x3FFu" % ("top" if p.special == 0x68 else "itop"), False)
        elif p.special == 0x6C:  # XGKICK
            self.cycles()
            L("vu.m_cycle = cyc; kickEnd = cyc + xgkickFast(vu, static_cast<uint16_t>(%s));" % self.vi(is_))
        elif p.special == 0x38:
            L("vu.m_cycle = cyc; opDiv(vu, %s, %s);" % (self.lane(fs, (lo >> 21) & 3), self.lane(ft, (lo >> 23) & 3)))
        elif p.special == 0x39:
            L("vu.m_cycle = cyc; opSqrt(vu, %s);" % self.lane(ft, (lo >> 23) & 3))
        elif p.special == 0x3A:
            L("vu.m_cycle = cyc; opRsqrt(vu, %s, %s);" % (self.lane(fs, (lo >> 21) & 3), self.lane(ft, (lo >> 23) & 3)))
        elif p.special == 0x73:
            L("vu.m_cycle = cyc; { alignas(16) float v[4]; _mm_store_ps(v, %s); opErleng(vu, v); }" % self.get(fs))
        elif p.special == 0x78:
            L("vu.m_cycle = cyc; opEsqrt(vu, %s);" % self.lane(fs, (lo >> 21) & 3))
        else:
            if uwr and uwr in p.lower_vf_regs():
                raise Unsupported("generic lower op shares VF%d with the upper at %04X" % (uwr, pc))
            for r, v, d, c in ups:
                self.put(r, v, d, c)
            ups = []
            self.flush()
            self.sync()
            L("vu.m_cycle = cyc; SPILL_VI lowerGenericV(vu, run, 0x%08Xu, 0x%08Xu); RELOAD_VI" % (lo, p.up))
            self.forget()

        if branch:
            if p.is_jump:
                L("const uint32_t jt = (static_cast<uint32_t>(static_cast<uint16_t>(%s)) * 8u - run.delta) & 0x3FFFu;" % self.bvi(is_))
            elif p.op not in (0x20, 0x21):
                cmpop = {0x28: "==", 0x29: "!=", 0x2C: "<", 0x2D: ">", 0x2E: "<=", 0x2F: ">="}[p.op]
                rhs = self.bvi(it) if p.op in (0x28, 0x29) else "0"
                L("const bool taken = %s %s %s;" % (self.bvi(is_), cmpop, rhs))

        if stale:
            self.cur.pop(stale, None)  # memory holds the upper's result
            self.clean.pop(stale, None)
        for r, v, d, c in ups:
            self.put(r, v, d, c)
        for r, v, d, c in res:
            if r != uwr:
                self.put(r, v, d, c)
        if p.ibit:
            bits, ex = p.lo, p.lo & 0x7F800000
            if ex == 0:
                bits &= 0x80000000
            elif ex == 0x7F800000:
                bits = (bits & 0x80000000) | 0x7F7FFFFF
            self.iconst = bits
            L("vu.m_state.i = kI(0x%08Xu);" % bits)
        if branch and p.op in (0x21, 0x25) and it:
            L("i%d = static_cast<int32_t>(((%du + run.delta) & 0x3FFFu) >> 3);" % (it, pc + 16))
        self.prev_rec = rec
        self.k += 1
        if p.special == 0x6C and not p.ibit and not delay_slot:
            L("if (vu.m_stopRequested) {")
            dirty, k = set(self.dirty), self.k
            self.flush()
            L("cyc += %du; bkc = 0; xpc = 0x%04Xu; xk = kHandoff; goto X_leave; }" % (k, next_pc(pc)))
            self.dirty = dirty
