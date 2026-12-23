// FNR3 lifted VU1 micro code: helpers + dispatcher. Included INSIDE a local class of
// VU1Interpreter::run() (ps2_vu1_core.cpp), so it can use the interpreter's private members without
// touching ps2_vu1.h. Local classes cannot have templates or static data, so tables live at namespace
// scope (ps2_vu1_fnr3_tables.inc, namespace fnr3lift) and everything here is plain static functions.
// Adapted from Gitaroo Man's ps2_vu1_lifted.cpp (MIT, Erin O'Connell).

enum : int
{
    kNotLifted = 0,
    kEnd = 1,     // E bit: program finished
    kHandoff = 2, // continue in the interpreter at m_state.pc
    kYield = 3    // cycle budget used up
};

struct Run
{
    uint8_t *mem;
    uint32_t dataSize;
    uint32_t dataMask;
    uint8_t *code;
    uint64_t budgetEnd;
    GS *gs;
    PS2Memory *memory;
    uint32_t delta = 0; // FNR3-RELOC: where the program is minus where it was converted (0..0x3FF8)
};

enum : uint32_t { kFlushBits = 0x8040u }; // MXCSR FTZ | DAZ: the VU has no denormals

// ---- pipelines: lifted code looks at them only where a pair needs them ------------------------------

static inline void commitQ(VU1Interpreter &vu)
{
    vu.m_state.q = vu.m_fdiv.value;
    const uint32_t di = vu.m_fdiv.statusDi & 0x30u;
    vu.m_state.status = (vu.m_state.status & 0xFCFu) | di | (di << 6);
    vu.m_fdiv = {};
}

static inline void syncQ(VU1Interpreter &vu, uint64_t cyc)
{
    if (vu.m_fdiv.valid && vu.m_fdiv.readyCycle <= cyc)
        commitQ(vu);
}

static inline void waitQ(VU1Interpreter &vu, uint64_t &cyc)
{
    if (vu.m_fdiv.valid)
    {
        if (cyc < vu.m_fdiv.readyCycle)
            cyc = vu.m_fdiv.readyCycle;
        commitQ(vu);
    }
}

// A register stall of st cycles, less what a wait since the write already took.
static inline void stallLeft(uint64_t &cyc, uint64_t &slack, uint32_t st)
{
    if (slack >= st)
        slack -= st;
    else
    {
        cyc += st - slack;
        slack = 0;
    }
}

static inline void syncP(VU1Interpreter &vu, uint64_t cyc)
{
    auto &a = vu.m_efu[0];
    auto &b = vu.m_efu[1];
    const bool ra = a.valid && a.readyCycle <= cyc, rb = b.valid && b.readyCycle <= cyc;
    if (ra && (!rb || a.readyCycle >= b.readyCycle))
        vu.m_state.p = a.value;
    else if (rb)
        vu.m_state.p = b.value;
    if (ra)
        a = {};
    if (rb)
        b = {};
}

static inline void waitEfu(VU1Interpreter &vu, uint64_t &cyc)
{
    if (cyc < vu.m_efuResourceReady)
        cyc = vu.m_efuResourceReady;
    syncP(vu, cyc);
}

static inline void waitPv(VU1Interpreter &vu, uint64_t &cyc)
{
    for (const auto &entry : vu.m_efu)
        if (entry.valid && entry.readyCycle > cyc)
            cyc = entry.readyCycle;
    syncP(vu, cyc);
}

// MAC/status/clip results due by cycle cyc, in cycle order.
static void syncFlags(VU1Interpreter &vu, uint64_t cyc)
{
    for (;;)
    {
        VU1Interpreter::FlagPipelineEntry *first = nullptr;
        for (auto &e : vu.m_flagPipeline)
            if (e.valid && e.readyCycle <= cyc && (!first || e.readyCycle < first->readyCycle))
                first = &e;
        if (!first)
            return;
        const auto &e = *first;
        if (e.writesMac)
            vu.m_state.mac = e.mac;
        if (e.writesStatus)
        {
            const uint32_t current = e.status & 0xFu;
            vu.m_state.status = (vu.m_state.status & 0xFF0u) | current | ((current | e.extraSticky) << 6);
        }
        if (e.writesSticky)
            vu.m_state.status = (vu.m_state.status & 0x03Fu) | (e.status & 0xFC0u);
        if (e.writesClip)
            vu.m_state.clip = e.clip;
        *first = {};
    }
}

static inline void syncAll(VU1Interpreter &vu, uint64_t cyc)
{
    syncFlags(vu, cyc);
    syncQ(vu, cyc);
    syncP(vu, cyc);
}

// End of the program: everything still in flight lands.
static inline void drainAll(VU1Interpreter &vu, uint64_t &cyc)
{
    for (const auto &e : vu.m_flagPipeline)
        if (e.valid && e.readyCycle > cyc)
            cyc = e.readyCycle;
    if (vu.m_fdiv.valid && vu.m_fdiv.readyCycle > cyc)
        cyc = vu.m_fdiv.readyCycle;
    for (const auto &e : vu.m_efu)
        if (e.valid && e.readyCycle > cyc)
            cyc = e.readyCycle;
    syncAll(vu, cyc);
}

// ---- XGKICK ----------------------------------------------------------------------------------------
// The whole packet leaves at the XGKICK (the census found no store into a kicked packet before the
// interpreter's PATH1 transfer had copied it), straight from VU memory when it does not wrap.
// Returns the cycles until the transfer is over (the next XGKICK waits for that: 2 cycles per qword).
static uint32_t xgkickFast(VU1Interpreter &vu, uint32_t qwordAddress)
{
    ++fnr3lift::g_kicks;
    const uint32_t csr = _mm_getcsr();
    _mm_setcsr(csr & ~kFlushBits);
    const uint32_t size = vu.m_activeVuDataSize;
    const uint32_t source = (qwordAddress * 16u) & (size - 1u);
    uint32_t pos = source;
    bool ok = false;
    for (;;)
    {
        if (pos + 16u > size)
            break;
        uint64_t tag = 0;
        std::memcpy(&tag, vu.m_activeVuData + pos, 8);
        const uint32_t nloop = static_cast<uint32_t>(tag & 0x7FFFu);
        const uint32_t format = static_cast<uint32_t>(tag >> 58) & 3u;
        uint32_t nreg = static_cast<uint32_t>(tag >> 60) & 15u;
        if (nreg == 0u)
            nreg = 16u;
        uint32_t bytes = 16u;
        if (format == 0u)
            bytes += nloop * nreg * 16u;
        else if (format == 1u)
            bytes += ((nloop * nreg + 1u) & ~1u) * 8u;
        else
            bytes += nloop * 16u;
        if (bytes > size - pos)
            break;
        pos += bytes;
        if ((tag >> 15) & 1u)
        {
            ok = true;
            break;
        }
    }
    if (!ok)
    {
        vu.startXgkick(qwordAddress);
        vu.m_xgkick.cycleCredit = 0xFFFFFFF0u;
        vu.progressXgkick();
        _mm_setcsr(csr);
        return 1u;
    }
    const uint8_t *packet = vu.m_activeVuData + source;
    const uint32_t bytes = pos - source;
    bool send = true;
    if (fnr3lift::g_capture)
    {
        fnr3lift::g_capture->insert(fnr3lift::g_capture->end(), packet, packet + bytes);
        send = !fnr3lift::g_captureOnly;
    }
    if (send)
    {
        if (vu.m_activeMemory)
            vu.m_activeMemory->submitGifPacket(GifPathId::Path1, packet, bytes);
        else if (vu.m_activeGs)
            vu.m_activeGs->processGIFPacket(packet, bytes);
    }
    _mm_setcsr(csr);
    return bytes / 8u - 1u;
}

static inline uint32_t lowBits(float value)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static inline float nrm(float value)
{
    uint32_t bits = lowBits(value);
    const uint32_t exponent = bits & 0x7F800000u;
    if (exponent == 0u)
        bits &= 0x80000000u;
    else if (exponent == 0x7F800000u)
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

#define kAbs _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF))

static inline __m128 clampv(__m128 v)
{
    __m128i x = _mm_castps_si128(v);
    x = _mm_min_epi32(x, _mm_set1_epi32(0x7F7FFFFF));
    x = _mm_min_epu32(x, _mm_set1_epi32(static_cast<int>(0xFF7FFFFFu)));
    return _mm_castsi128_ps(x);
}

// Adding -0 leaves every number alone and (DAZ) turns denormals into zeros of their sign.
static inline __m128 nrmv(__m128 v) { return _mm_add_ps(clampv(v), _mm_set1_ps(-0.0f)); }

static inline __m128 ftoiv(__m128 v, float scale)
{
    const __m128 x = _mm_mul_ps(v, _mm_set1_ps(scale));
    const __m128i big = _mm_castps_si128(_mm_cmpge_ps(x, _mm_set1_ps(2147483648.0f)));
    return _mm_castsi128_ps(_mm_xor_si128(_mm_cvttps_epi32(x), big)); // 0x80000000 -> 0x7FFFFFFF
}

static inline float lane0(__m128 v) { return _mm_cvtss_f32(v); }
static inline float lane1(__m128 v) { return _mm_cvtss_f32(_mm_shuffle_ps(v, v, 0x55)); }
static inline float lane2(__m128 v) { return _mm_cvtss_f32(_mm_shuffle_ps(v, v, 0xAA)); }
static inline float lane3(__m128 v) { return _mm_cvtss_f32(_mm_shuffle_ps(v, v, 0xFF)); }

// Rounding is toward zero, so ADD/SUB/MUL need no fixing: overflow gives +-max, FTZ gives signed zeros,
// as the interpreter's exact path does. MADD/MSUB differ only when the product alone underflows or
// saturates: the interpreter then works from the exact sum.
struct MaddLane
{
    // plain IEEE arithmetic (no FTZ/DAZ); called through a volatile pointer so nothing is moved across setcsr
    static float run(const VU1Interpreter &vu, float acc, float a, float b, bool sub)
    {
        acc = nrm(acc);
        a = nrm(a);
        b = nrm(b);
        const float p = a * b;
        float r = sub ? acc - p : acc + p;
        const long double exact = sub ? static_cast<long double>(acc) - static_cast<long double>(a) * static_cast<long double>(b)
                                      : static_cast<long double>(acc) + static_cast<long double>(a) * static_cast<long double>(b);
        vu.normalizeFmacExactResult(r, exact);
        return r;
    }
};

static __m128 maddFix(const VU1Interpreter &vu, __m128 r, __m128 acc, __m128 a, __m128 b, int lanes, bool sub)
{
    alignas(16) float fr[4], fc[4], fa[4], fb[4];
    _mm_store_ps(fr, r);
    _mm_store_ps(fc, acc);
    _mm_store_ps(fa, a);
    _mm_store_ps(fb, b);
    float (*volatile fn)(const VU1Interpreter &, float, float, float, bool) = &MaddLane::run;
    const uint32_t csr = _mm_getcsr();
    _mm_setcsr(csr & ~kFlushBits);
    for (int c = 0; c < 4; ++c)
        if (lanes & (1 << c))
            fr[c] = fn(vu, fc[c], fa[c], fb[c], sub);
    _mm_setcsr(csr);
    return _mm_load_ps(fr);
}

static inline int maddOdd(__m128 a, __m128 b, __m128 p)
{
#if FNR3LIFT_RELAXED
    (void)a; (void)b; (void)p;
    return 0;
#else
    const __m128i t = _mm_castps_si128(_mm_and_ps(p, kAbs));
    const __m128 odd = _mm_castsi128_ps(_mm_or_si128(_mm_cmplt_epi32(t, _mm_set1_epi32(0x0D000000)),
                                                     _mm_cmpgt_epi32(t, _mm_set1_epi32(0x7F7FFFFE))));
    const __m128 zero = _mm_setzero_ps();
    return _mm_movemask_ps(_mm_and_ps(odd, _mm_and_ps(_mm_cmpneq_ps(a, zero), _mm_cmpneq_ps(b, zero))));
#endif
}

static inline __m128 maddv(const VU1Interpreter &vu, __m128 acc, __m128 a, __m128 b, int lanes)
{
    const __m128 p = _mm_mul_ps(a, b);
    const __m128 r = _mm_add_ps(acc, p);
    const int odd = maddOdd(a, b, p) & lanes;
    return odd ? maddFix(vu, r, acc, a, b, odd, false) : r;
}

static inline __m128 msubv(const VU1Interpreter &vu, __m128 acc, __m128 a, __m128 b, int lanes)
{
    const __m128 p = _mm_mul_ps(a, b);
    const __m128 r = _mm_sub_ps(acc, p);
    const int odd = maddOdd(a, b, p) & lanes;
    return odd ? maddFix(vu, r, acc, a, b, odd, true) : r;
}

static inline void opClipV(VU1Interpreter &vu, __m128 fs, __m128 ft)
{
    static const uint8_t spread[8] = {0, 1, 4, 5, 16, 17, 20, 21};
    const uint32_t w = static_cast<uint32_t>(_mm_extract_epi32(_mm_castps_si128(ft), 3));
    const __m128i limit = _mm_set1_epi32((w & 0x7F800000u) != 0u ? static_cast<int>(w & 0x7FFFFFFFu) : 0x007FFFFF);
    const __m128i v = _mm_castps_si128(fs);
    const int pos = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(v, limit)));
    const int neg = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(
        _mm_xor_si128(v, _mm_set1_epi32(static_cast<int>(0x80000000u))), limit)));
    vu.queueClip(static_cast<uint32_t>(spread[pos & 7]) | (static_cast<uint32_t>(spread[neg & 7]) << 1));
}

static inline float kI(uint32_t bits)
{
    float f = 0.0f;
    std::memcpy(&f, &bits, 4);
    return nrm(f);
}

static inline void opDiv(VU1Interpreter &vu, float numRaw, float denRaw)
{
    const float num = vu.normalizeOperand(numRaw);
    const float den = vu.normalizeOperand(denRaw);
    uint32_t statusDi = 0u;
    float result = 0.0f;
    if (den == 0.0f)
    {
        statusDi = num == 0.0f ? 0x10u : 0x20u;
        result = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max()
                                                        : std::numeric_limits<float>::max();
    }
    else
        result = num / den;
    uint32_t ignoredFlags = 0u;
    result = vu.normalizeResult(result, ignoredFlags);
    vu.queueQ(result, 7u, statusDi);
}

static inline void opSqrt(VU1Interpreter &vu, float valueRaw)
{
    const float val = vu.normalizeOperand(valueRaw);
    vu.queueQ(std::sqrt(std::fabs(val)), 7u, val < 0.0f ? 0x10u : 0u);
}

static inline void opRsqrt(VU1Interpreter &vu, float numRaw, float radicandRaw)
{
    const float num = vu.normalizeOperand(numRaw);
    const float radicand = vu.normalizeOperand(radicandRaw);
    const float den = std::sqrt(std::fabs(radicand));
    uint32_t statusDi = radicand < 0.0f ? 0x10u : 0u;
    float result = 0.0f;
    if (den != 0.0f)
        result = num / den;
    else
    {
        statusDi = num == 0.0f ? 0x10u : 0x20u;
        result = std::signbit(num) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
    }
    uint32_t ignoredFlags = 0u;
    result = vu.normalizeResult(result, ignoredFlags);
    vu.queueQ(result, 13u, statusDi);
}

static inline void opErleng(VU1Interpreter &vu, const float *v)
{
    const float x = vu.normalizeOperand(v[0]);
    const float y = vu.normalizeOperand(v[1]);
    const float z = vu.normalizeOperand(v[2]);
    const float len = std::sqrt(x * x + y * y + z * z);
    vu.queueP(len != 0.0f ? 1.0f / len : len, 24u);
}

static inline void opEsqrt(VU1Interpreter &vu, float valueRaw)
{
    const float value = vu.normalizeOperand(valueRaw);
    vu.queueP(value >= 0.0f ? std::sqrt(value) : value, 12u);
}

// Ops the lifter does not inline: the interpreter's own code on the spilled state.
static inline void upperGenericV(VU1Interpreter &vu, uint32_t word)
{
    const uint32_t csr = _mm_getcsr();
    _mm_setcsr(csr & ~kFlushBits);
    vu.execUpper(word);
    _mm_setcsr(csr);
    vu.m_state.vf[0][0] = 0.0f;
    vu.m_state.vf[0][1] = 0.0f;
    vu.m_state.vf[0][2] = 0.0f;
    vu.m_state.vf[0][3] = 1.0f;
}

static inline void lowerGenericV(VU1Interpreter &vu, Run &run, uint32_t lower, uint32_t upper)
{
    const uint32_t csr = _mm_getcsr();
    _mm_setcsr(csr & ~kFlushBits);
    vu.execLower(lower, run.mem, run.dataSize, *run.gs, run.memory, upper);
    _mm_setcsr(csr);
    vu.m_state.vi[0] = 0;
    vu.m_state.vf[0][0] = 0.0f;
    vu.m_state.vf[0][1] = 0.0f;
    vu.m_state.vf[0][2] = 0.0f;
    vu.m_state.vf[0][3] = 1.0f;
}

#define LDQ(a) _mm_loadu_ps(reinterpret_cast<const float *>(mem + (a)))
#define STQ(a, v) _mm_storeu_ps(reinterpret_cast<float *>(mem + (a)), v)
static inline uint32_t ldw(const uint8_t *p) { uint32_t v = 0; std::memcpy(&v, p, 4); return v; }
static inline void stw(uint8_t *p, uint32_t v) { std::memcpy(p, &v, 4); }
#define LDW(a) ldw(mem + (a))
#define STW(a, v) stw(mem + (a), v)
#define SPILL_VI vu.m_state.vi[1] = i1; vu.m_state.vi[2] = i2; vu.m_state.vi[3] = i3; vu.m_state.vi[4] = i4; vu.m_state.vi[5] = i5; vu.m_state.vi[6] = i6; vu.m_state.vi[7] = i7; vu.m_state.vi[8] = i8; vu.m_state.vi[9] = i9; vu.m_state.vi[10] = i10; vu.m_state.vi[11] = i11; vu.m_state.vi[12] = i12; vu.m_state.vi[13] = i13; vu.m_state.vi[14] = i14; vu.m_state.vi[15] = i15;
#define RELOAD_VI i1 = vu.m_state.vi[1]; i2 = vu.m_state.vi[2]; i3 = vu.m_state.vi[3]; i4 = vu.m_state.vi[4]; i5 = vu.m_state.vi[5]; i6 = vu.m_state.vi[6]; i7 = vu.m_state.vi[7]; i8 = vu.m_state.vi[8]; i9 = vu.m_state.vi[9]; i10 = vu.m_state.vi[10]; i11 = vu.m_state.vi[11]; i12 = vu.m_state.vi[12]; i13 = vu.m_state.vi[13]; i14 = vu.m_state.vi[14]; i15 = vu.m_state.vi[15];
#define UNIT_PROLOGUE \
    float (*const vf)[4] = vu.m_state.vf; \
    uint8_t *const mem = run.mem; \
    const uint32_t dm = run.dataMask; \
    const uint64_t budgetEnd = run.budgetEnd; \
    const __m128 vf0 = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f); \
    uint64_t cyc = vu.m_cycle, kickEnd = 0, slack = 0; \
    (void)kickEnd; (void)slack; \
    int32_t i1 = vu.m_state.vi[1], i2 = vu.m_state.vi[2], i3 = vu.m_state.vi[3], i4 = vu.m_state.vi[4], i5 = vu.m_state.vi[5], i6 = vu.m_state.vi[6], i7 = vu.m_state.vi[7], i8 = vu.m_state.vi[8], i9 = vu.m_state.vi[9], i10 = vu.m_state.vi[10], i11 = vu.m_state.vi[11], i12 = vu.m_state.vi[12], i13 = vu.m_state.vi[13], i14 = vu.m_state.vi[14], i15 = vu.m_state.vi[15]; \
    int32_t bkc = vu.m_viBranchBackupValid ? vu.m_viBranchBackupReg : 0, bkv = vu.m_viBranchBackupValue; \
    uint32_t xpc = 0; \
    int xk = kEnd; \
    (void)mem; (void)dm; (void)vf0; (void)vf;
#define UNIT_EPILOGUE \
X_leave: \
    SPILL_VI \
    return leave(vu, cyc, xk, (xpc + run.delta) & 0x3FFFu, bkc, bkv);

static int leave(VU1Interpreter &vu, uint64_t cyc, int kind, uint32_t pc, int32_t bkc, int32_t bkv)
{
    if (kind == kEnd)
        drainAll(vu, cyc);
    else
        syncAll(vu, cyc);
    vu.m_cycle = cyc;
    vu.m_state.pc = pc;
    if (kind == kEnd)
    {
        vu.m_viBranchBackupValid = false;
        return kEnd;
    }
    vu.m_state.branchPending = false;
    vu.m_viBranchBackupValid = bkc != 0;
    vu.m_viBranchBackupReg = static_cast<uint8_t>(bkc);
    vu.m_viBranchBackupValue = bkv;
    return kind;
}

#include "ps2_vu1_fnr3_units.inc"
#undef LDQ
#undef STQ
#undef LDW
#undef STW
#undef SPILL_VI
#undef RELOAD_VI
#undef UNIT_PROLOGUE
#undef UNIT_EPILOGUE

// ---- choosing a unit --------------------------------------------------------------------------------

// FNR3-RELOC: the game has a few VU1 programs and loads them at changing addresses, so a program is recognized by its
// instructions, at any address.
struct Found
{
    int unit = -1;
    uint32_t delta = 0;
};

static bool unitMatches(uint32_t id, uint32_t delta, const uint8_t *code)
{
    using namespace fnr3lift;
    const UnitDesc &u = kUnits[id];
    const int32_t shift = static_cast<int32_t>(delta << 18) >> 18; // -0x2000..0x1FF8 or the same plus 0x4000
    int32_t move = shift;
    if (static_cast<int32_t>(u.begin) + move < 0)
        move += 0x4000;
    if (static_cast<int32_t>(u.end) + move > 0x4000)
        move -= 0x4000;
    if (static_cast<int32_t>(u.begin) + move < 0 || static_cast<int32_t>(u.end) + move > 0x4000)
        return false;
    for (uint32_t r = 0; r < u.rangeCount; ++r)
    {
        const CodeRange &range = kRanges[u.rangeFirst + r];
        if (std::memcmp(code + static_cast<int32_t>(range.begin) + move, &kWords[range.wordFirst], range.end - range.begin) != 0)
            return false;
    }
    return true;
}

// The unit to run from pc with the live micro code.
static Found findUnit(uint32_t pc, const uint8_t *code, PS2Memory *memory)
{
    using namespace fnr3lift;
    struct Cached
    {
        uint64_t generation = 0; // + 1
        Found found;
    };
    static Cached s_cache[0x4000u / 8u]; // only the graphics thread runs VU1
    pc &= 0x3FF8u;
    Cached local;
    Cached &entry = memory ? s_cache[pc >> 3] : local;
    const uint64_t generation = memory ? memory->getVU1CodeGeneration() + 1u : 1u;
    if (memory && entry.generation == generation)
        return entry.found;
    // Other micro code was loaded somewhere: mostly the same program is still (or again) here.
    if (entry.generation == 0u || entry.found.unit < 0 || !unitMatches(static_cast<uint32_t>(entry.found.unit), entry.found.delta, code))
    {
        entry.found = {};
        uint64_t pair = 0;
        std::memcpy(&pair, code + pc, 8);
        constexpr size_t kCount = sizeof(kStarts) / sizeof(kStarts[0]);
        size_t lo = 0, hi = kCount;
        while (lo < hi)
        {
            const size_t mid = (lo + hi) / 2u;
            if (kStarts[mid].pair < pair)
                lo = mid + 1u;
            else
                hi = mid;
        }
        for (size_t i = lo; i < kCount && kStarts[i].pair == pair; ++i)
        {
            const uint32_t delta = (pc - kStarts[i].pc) & 0x3FFFu;
            if (unitMatches(kStarts[i].unit, delta, code))
            {
                entry.found = {static_cast<int>(kStarts[i].unit), delta};
                break;
            }
        }
    }
    entry.generation = generation;
    return entry.found;
}

// Register writes still in the interpreter's pipelines (only after an interpreted stretch): commit them
// before the lifted code reads the registers directly.
static void drainRegisterWrites(VU1Interpreter &vu)
{
    auto pending = [&]()
    {
        for (const auto &w : vu.m_vfWritePipeline)
            if (w.valid)
                return true;
        for (const auto &w : vu.m_viWritePipeline)
            if (w.valid)
                return true;
        for (const auto &w : vu.m_accWritePipeline)
            if (w.valid)
                return true;
        for (const auto &s : vu.m_storePipeline)
            if (s.valid)
                return true;
        return vu.m_xgkick.active;
    };
    while (pending())
        vu.advanceOneCycle();
}

// FNR3-FPS: in a picture that is not drawn, a program that only ever sends packets need not run. Known from the runs
// of drawn pictures: it kicked every time and always stopped at the same place (where the next MSCNT continues).
// Addresses in SkipInfo are those of the converted program, so what is known holds wherever it is loaded.
static fnr3lift::SkipInfo &skipInfo(const Found &found, uint32_t pc)
{
    return fnr3lift::g_skipInfo[(static_cast<uint32_t>(found.unit) << 14) | ((pc - found.delta) & 0x3FFFu)];
}

static bool trySkip(VU1Interpreter &vu, uint8_t *vuCode, uint32_t codeSize, uint32_t dataSize, PS2Memory *memory)
{
    if (!memory || codeSize < 0x4000u || dataSize < 16u || vu.m_state.branchPending || vu.m_state.ebit ||
        vu.m_state.haltAfterDelaySlot || vu.m_stopRequested)
        return false;
    const Found unit = findUnit(vu.m_state.pc, vuCode, memory);
    if (unit.unit < 0)
        return false;
    const fnr3lift::SkipInfo &info = skipInfo(unit, vu.m_state.pc);
    if (info.runs < 8u || info.other)
        return false;
    vu.m_state.pc = (info.endPc + unit.delta) & 0x3FFFu;
    vu.m_viBranchBackupValid = false;
    return true;
}

static void noteRun(const Found &unit, uint32_t startPc, uint32_t endPc, bool kicked)
{
    endPc = (endPc - unit.delta) & 0x3FFFu;
    fnr3lift::SkipInfo &info = skipInfo(unit, startPc);
    if (info.runs == 0u)
        info.endPc = endPc;
    if (!kicked || info.endPc != endPc)
        info.other = true;
    ++info.runs;
}

// Runs the lifted code from m_state.pc. Returns kNotLifted (nothing changed) or the outcome; after
// kHandoff the caller continues in the interpreter loop with the budget left.
static int runLifted(VU1Interpreter &vu, uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize,
                     GS &gs, PS2Memory *memory, uint64_t budgetEnd)
{
    if (codeSize < 0x4000u || dataSize < 16u || (dataSize & (dataSize - 1u)) != 0u)
        return kNotLifted;
    if (vu.m_state.branchPending || vu.m_state.ebit || vu.m_state.haltAfterDelaySlot || vu.m_stopRequested)
        return kNotLifted;
    Found unit = findUnit(vu.m_state.pc, vuCode, memory);
    if (unit.unit < 0)
    {
        fnr3lift::recordMiss(vu.m_state, vuCode, vuData, dataSize, memory ? memory->getVU1CodeGeneration() : 0u, "start");
        return kNotLifted;
    }
    drainRegisterWrites(vu);
    Run run{vuData, dataSize, dataSize - 1u, vuCode, budgetEnd, &gs, memory};
    const uint32_t csr = _mm_getcsr();
    _mm_setcsr(csr | kFlushBits);
    const Found firstUnit = unit;
    const uint32_t startPc = vu.m_state.pc;
    const uint64_t kicksBefore = fnr3lift::g_kicks;
    int result = kNotLifted;
    for (int hops = 0; hops < 4096; ++hops)
    {
        run.delta = unit.delta;
        result = runUnit(static_cast<uint32_t>(unit.unit), vu, run, (vu.m_state.pc - unit.delta) & 0x3FFFu);
        if (result != kHandoff || vu.m_stopRequested)
            break;
        // a jump this unit does not know: another unit may start there
        unit = findUnit(vu.m_state.pc, vuCode, memory);
        if (unit.unit < 0)
        {
            fnr3lift::recordMiss(vu.m_state, vuCode, vuData, dataSize, memory ? memory->getVU1CodeGeneration() : 0u, "jump");
            break;
        }
    }
    _mm_setcsr(csr);
    if (result == kEnd)
        noteRun(firstUnit, startPc, vu.m_state.pc, fnr3lift::g_kicks != kicksBefore);
    vu.m_state.vf[0][0] = 0.0f;
    vu.m_state.vf[0][1] = 0.0f;
    vu.m_state.vf[0][2] = 0.0f;
    vu.m_state.vf[0][3] = 1.0f;
    vu.m_state.vi[0] = 0;
    return result;
}
