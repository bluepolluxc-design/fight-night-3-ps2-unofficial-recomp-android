// FNR3 lifted VU1 code: lockstep verification (inside the local class, after ps2_vu1_fnr3_lift.inc).

static void logMismatch(const char *what, uint32_t startPc, uint32_t index, uint32_t a, uint32_t b)
{
    if (fnr3lift::g_stats.mismatchLogged >= 40u)
        return;
    ++fnr3lift::g_stats.mismatchLogged;
    std::fprintf(stderr, "[vu1-lift] MISMATCH start=0x%04X %s[%u]: lifted=0x%08X interp=0x%08X\n", startPc, what,
                 index, a, b);
}

static bool compareRuns(uint32_t startPc, const VU1State &l, const VU1State &i, const std::vector<uint8_t> &dataL,
                        const uint8_t *dataI, const std::vector<uint8_t> &pktL, const std::vector<uint8_t> &pktI)
{
    bool same = true;
    auto cmp = [&](const char *what, uint32_t index, uint32_t a, uint32_t b)
    {
        if (a != b)
        {
            same = false;
            logMismatch(what, startPc, index, a, b);
        }
    };
    auto bits = [](float f)
    {
        uint32_t b = 0;
        std::memcpy(&b, &f, 4);
        return b;
    };
    for (uint32_t r = 0; r < 32u; ++r)
        for (uint32_t c = 0; c < 4u; ++c)
            cmp("vf", r * 4u + c, bits(l.vf[r][c]), bits(i.vf[r][c]));
    for (uint32_t r = 0; r < 16u; ++r)
        cmp("vi", r, static_cast<uint16_t>(l.vi[r]), static_cast<uint16_t>(i.vi[r]));
    for (uint32_t c = 0; c < 4u; ++c)
        cmp("acc", c, bits(l.acc[c]), bits(i.acc[c]));
    cmp("q", 0, bits(l.q), bits(i.q));
    cmp("p", 0, bits(l.p), bits(i.p));
    cmp("i", 0, bits(l.i), bits(i.i));
    cmp("r", 0, l.r, i.r);
    cmp("pc", 0, l.pc, i.pc);
    cmp("clip", 0, l.clip, i.clip);
    if (fnr3lift::kVerifyFlags)
    {
        cmp("mac", 0, l.mac, i.mac);
        cmp("status", 0, l.status, i.status);
    }
    for (uint32_t a = 0; a < dataL.size(); a += 4u)
    {
        uint32_t x = 0, y = 0;
        std::memcpy(&x, dataL.data() + a, 4);
        std::memcpy(&y, dataI + a, 4);
        cmp("data", a, x, y);
    }
    cmp("packet_bytes", 0, static_cast<uint32_t>(pktL.size()), static_cast<uint32_t>(pktI.size()));
    if (pktL.size() == pktI.size())
    {
        for (size_t a = 0; a < pktL.size(); a += 4u)
        {
            uint32_t x = 0, y = 0;
            std::memcpy(&x, pktL.data() + a, std::min<size_t>(4u, pktL.size() - a));
            std::memcpy(&y, pktI.data() + a, std::min<size_t>(4u, pktI.size() - a));
            if (x != y)
            {
                cmp("packet", static_cast<uint32_t>(a), x, y);
                break;
            }
        }
    }
    return same;
}

// Returns false when nothing was lifted (the caller interprets as usual). Otherwise the run is complete:
// the interpreter's result is kept.
static bool verifyRun(VU1Interpreter &vu, uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize,
                      GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    using namespace fnr3lift;
    const uint32_t startPc = vu.m_state.pc;
    if (vu.m_state.branchPending || vu.m_state.ebit || vu.m_state.haltAfterDelaySlot || vu.m_stopRequested)
        return false;
    if (findUnit(startPc, vuCode, memory).unit < 0)
        return false;

    auto saved = std::make_unique<VU1Interpreter>(vu);
    std::vector<uint8_t> data0(vuData, vuData + dataSize);
    const uint64_t budgetEnd = vu.m_cycle + maxCycles;

    // lifted pass (packets captured, not sent)
    std::vector<uint8_t> pktL, pktI;
    g_capture = &pktL;
    g_captureOnly = true;
    const int r = runLifted(vu, vuCode, codeSize, vuData, dataSize, gs, memory, budgetEnd);
    bool endedL = false;
    if (r == kHandoff)
    {
        ++g_stats.handoffs;
        g_bypass = true;
        if (vu.m_cycle < budgetEnd)
            vu.run(vuCode, codeSize, vuData, dataSize, gs, memory, static_cast<uint32_t>(budgetEnd - vu.m_cycle));
        g_bypass = false;
        endedL = g_lastRunEnded;
    }
    else if (r == kEnd)
    {
        vu.flushPipelines();
        vu.m_state.ebit = false;
        vu.m_state.haltAfterDelaySlot = false;
        vu.m_pendingHaltD = false;
        vu.m_pendingHaltT = false;
        endedL = true;
    }
    else if (r == kYield)
        ++g_stats.yields;
    g_capture = nullptr;
    g_captureOnly = false;
    const VU1State stateL = vu.m_state;
    std::vector<uint8_t> dataL(vuData, vuData + dataSize);

    // interpreter pass from the same state (its packets are sent, and captured for the comparison)
    vu = *saved;
    std::memcpy(vuData, data0.data(), dataSize);
    g_capture = &pktI;
    g_bypass = true;
    vu.run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
    g_bypass = false;
    g_capture = nullptr;
    const bool endedI = g_lastRunEnded;

    ++g_stats.lifted;
    if (endedL && endedI)
    {
        ++g_stats.verified;
        if (!compareRuns(startPc, stateL, vu.m_state, dataL, vuData, pktL, pktI))
            ++g_stats.mismatches;
    }
    else
        ++g_stats.budgetSkips;
    return true;
}
