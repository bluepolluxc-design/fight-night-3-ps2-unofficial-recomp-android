#include "iop_spu2.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

std::atomic<uint32_t> g_fnr3Hits{0u}; // FNR3-HIT: loud moments so far (with PS2X_AUDIO_LOG=1)

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kRamMask = IopSpu2::kRamWords - 1u;

        // Core-relative register offsets (bytes).
        constexpr uint32_t kRegPmon = 0x180u;
        constexpr uint32_t kRegVmixL = 0x188u;
        constexpr uint32_t kRegVmixR = 0x190u;
        constexpr uint32_t kRegMmix = 0x198u;
        constexpr uint32_t kRegAttr = 0x19Au;
        constexpr uint32_t kRegIrqaHi = 0x19Cu;
        constexpr uint32_t kRegIrqaLo = 0x19Eu;
        constexpr uint32_t kRegKonLo = 0x1A0u;
        constexpr uint32_t kRegKonHi = 0x1A2u;
        constexpr uint32_t kRegKoffLo = 0x1A4u;
        constexpr uint32_t kRegKoffHi = 0x1A6u;
        constexpr uint32_t kRegTsaHi = 0x1A8u;
        constexpr uint32_t kRegTsaLo = 0x1AAu;
        constexpr uint32_t kRegStd = 0x1ACu;
        constexpr uint32_t kRegAdmas = 0x1B0u;
        constexpr uint32_t kRegVoiceAddr = 0x1C0u;
        constexpr uint32_t kRegVoiceAddrEnd = kRegVoiceAddr + IopSpu2::kVoicesPerCore * 12u;
        constexpr uint32_t kRegEndxLo = 0x340u;
        constexpr uint32_t kRegEndxHi = 0x342u;
        constexpr uint32_t kRegStatx = 0x344u;

        // Global block at 0x760: per-core volumes 0x28 bytes apart, then SPDIF/IRQ info.
        constexpr uint32_t kGlobalBase = 0x760u;
        constexpr uint32_t kCoreVolumeStride = 0x28u;
        constexpr uint32_t kRegMvolL = 0x00u;
        constexpr uint32_t kRegMvolR = 0x02u;
        constexpr uint32_t kRegAvolL = 0x08u;
        constexpr uint32_t kRegAvolR = 0x0Au;
        constexpr uint32_t kRegBvolL = 0x0Cu;
        constexpr uint32_t kRegBvolR = 0x0Eu;
        constexpr uint32_t kRegIrqInfo = 0x7C2u;

        constexpr uint16_t kAttrIrqEnable = 0x0040u;
        constexpr uint16_t kAttrCoreEnable = 0x8000u;
        constexpr uint16_t kStatxDmaReady = 0x0080u;

        constexpr uint8_t kFlagLoopEnd = 0x01u;
        constexpr uint8_t kFlagLoopRepeat = 0x02u;
        constexpr uint8_t kFlagLoopStart = 0x04u;

        constexpr int32_t kFilterPositive[5] = {0, 60, 115, 98, 122};
        constexpr int32_t kFilterNegative[5] = {0, 0, -52, -55, -60};

        int32_t clamp16(int32_t value)
        {
            return std::clamp(value, -0x8000, 0x7FFF);
        }

        // Fixed volumes are 15-bit signed halves; sweeps are approximated by where they settle.
        int32_t decodeVolume(uint16_t value)
        {
            if ((value & 0x8000u) == 0u)
                return static_cast<int16_t>(static_cast<uint16_t>(value << 1u));
            if ((value & 0x2000u) != 0u)
                return 0;
            return (value & 0x1000u) != 0u ? -0x7FFF : 0x7FFF;
        }

        // FNR3-ECHO: the sound chip's echo unit, one per core. It works at 24000 samples a second in a ring of sound memory:
        // reflections from the walls (same side and across), four early echoes, then two all-pass filters that spread them.
        // Formulas as documented for the PS1 (psx-spx, "SPU Reverb Formula"), which the PS2 keeps.
        struct Echo
        {
            uint32_t esa = ~0u, at = 0u;
            int32_t inLeft = 0, inRight = 0; // the first of the two samples that make one here
            int32_t outLeft = 0, outRight = 0, lastLeft = 0, lastRight = 0;
            bool second = false;
        };
        Echo g_echo[2];
        bool echoWanted()
        {
            static const bool on = []() { const char *e = std::getenv("PS2X_ECHO"); return !e || e[0] != '0'; }();
            return on;
        }

        // FNR3-LIMIT: at a heavy hit the game plays so many loud sounds at once that their sum does not fit into 16 bits. The
        // sound chip cuts the tops off, which cracks. With PS2X_LIMIT (on unless 0) the sum is kept whole and the volume is
        // turned down for a moment instead: 2 ms ahead of the peak, and back up within about a fifth of a second.
        bool limitWanted()
        {
            static const bool on = []() { const char *e = std::getenv("PS2X_LIMIT"); return !e || e[0] != '0'; }();
            return on;
        }
        struct Limiter
        {
            static constexpr uint32_t kAhead = 96u;
            static constexpr float kTop = 32000.0f;
            float left[kAhead] = {}, right[kAhead] = {}, gain[kAhead + 1u] = {}, need[kAhead + 1u] = {};
            float slow = 1.0f;
            uint32_t at = 0u, atNeed = 0u, busy = 0u;
            Limiter()
            {
                std::fill(std::begin(gain), std::end(gain), 1.0f);
                std::fill(std::begin(need), std::end(need), 1.0f);
            }
            void step(int32_t &l, int32_t &r)
            {
                const float inL = static_cast<float>(l), inR = static_cast<float>(r);
                const float peak = std::max(std::fabs(inL), std::fabs(inR));
                const float wanted = peak > kTop ? kTop / peak : 1.0f;
                if (wanted < 1.0f)
                    busy = 48000u;
                need[atNeed] = wanted;
                const float outL = left[at], outR = right[at];
                left[at] = inL;
                right[at] = inR;
                at = (at + 1u) % kAhead;
                if (busy == 0u)
                {
                    gain[atNeed] = 1.0f;
                    slow = 1.0f;
                    l = static_cast<int32_t>(outL);
                    r = static_cast<int32_t>(outR);
                }
                else
                {
                    --busy;
                    const float lowest = *std::min_element(std::begin(need), std::end(need));
                    slow = std::min(lowest, slow + (1.0f - slow) * 0.0003f);
                    gain[atNeed] = slow;
                    float sum = 0.0f;
                    for (const float g : gain)
                        sum += g;
                    sum /= static_cast<float>(kAhead + 1u);
                    l = std::clamp(static_cast<int32_t>(std::lrint(outL * sum)), -0x8000, 0x7FFF);
                    r = std::clamp(static_cast<int32_t>(std::lrint(outR * sum)), -0x8000, 0x7FFF);
                }
                atNeed = (atNeed + 1u) % (kAhead + 1u);
            }
        };
        Limiter g_limiter;

        // FNR3-GAUSS: the sound chip does not draw straight lines between two samples of a voice, it lays a soft bell curve
        // through four. Straight lines leave a hiss/grit on low sounds such as body blows. The curve here is our own formula:
        // a Gaussian (width 0.58 samples) cut off at 1.7 samples, its four parts always adding up to the same sum.
        // PS2X_GAUSS=0 = the old straight lines.
        struct GaussCurve
        {
            int32_t part[256][4]; // for the oldest to the newest of the four samples
            GaussCurve()
            {
                const auto bell = [](double x) { return std::exp(-x * x / (2.0 * 0.58 * 0.58)); };
                for (int i = 0; i < 256; ++i)
                {
                    const double f = i / 256.0, away[4] = {1.0 + f, f, 1.0 - f, 2.0 - f};
                    double g[4], sum = 0.0;
                    for (int k = 0; k < 4; ++k)
                        sum += g[k] = std::max(0.0, bell(away[k]) - bell(1.7));
                    for (int k = 0; k < 4; ++k)
                        part[i][k] = static_cast<int32_t>(std::lrint(g[k] / sum * 32640.0));
                }
            }
        };
        const GaussCurve g_gauss;
        bool gaussWanted()
        {
            static const bool on = []() { const char *e = std::getenv("PS2X_GAUSS"); return !e || e[0] != '0'; }();
            return on;
        }
        int32_t g_older[2][24][2] = {}; // the two samples before "previous", per voice

        // FNR3-SWEEP: a voice volume with bit 15 set is not a volume but an order to the chip: "slide up" or "slide down" at a
        // given speed, from where the volume is now. The game's sound driver steers every voice like that, 94 times a second:
        // it reads the volume back and orders up or down. Jumping straight to full or to silence (what was done before) made
        // each voice flip between the two, which cracks and is far too loud. Now the volume slides as on the chip (the same
        // steps as the envelope). PS2X_SWEEP=0 = the old jumps.
        bool sweepWanted()
        {
            static const bool on = []() { const char *e = std::getenv("PS2X_SWEEP"); return !e || e[0] != '0'; }();
            return on;
        }
        struct Sweep
        {
            uint16_t reg = 0u;
            uint32_t counter = 0u;
        };
        Sweep g_sweep[2][24][2];
        uint32_t g_sweepMask[2][2] = {}; // per core and side: the voices whose volume is sliding
        void sweepStep(Sweep &s, int32_t &volume, uint32_t &mask, uint32_t bit)
        {
            const int32_t rate = s.reg & 0x7F;
            const bool decrease = (s.reg & 0x2000u) != 0u, exponential = (s.reg & 0x4000u) != 0u;
            int32_t level = std::abs(volume);
            const int32_t shift = rate >> 2, bits = rate & 3;
            int32_t step = (decrease ? (-8 + bits) : (7 - bits)) * (1 << std::max(0, 11 - shift));
            uint32_t cycles = 1u << std::min(std::max(0, shift - 11), 30);
            if (exponential && !decrease && level > 0x6000)
                cycles *= 4u;
            if (exponential && decrease)
                step = (step * level) >> 15;
            if (++s.counter < cycles)
                return;
            s.counter = 0u;
            level = std::clamp(level + step, 0, 0x7FFF);
            volume = (s.reg & 0x1000u) != 0u ? -level : level;
            if (level == (decrease ? 0 : 0x7FFF))
                mask &= ~bit; // arrived
        }

        // FNR3-CUT: with PS2X_AUDIO_LOG=1, say when something makes the sound jump within one sample.
        bool cutLog()
        {
            static const bool on = []() { const char *e = std::getenv("PS2X_AUDIO_LOG"); return e && e[0] == '1'; }();
            return on;
        }
        uint64_t g_now = 0u;              // samples made so far
        // FNR3-SPLIT: PS2X_AUDIO_SPLIT=<file> keeps the parts of the mix apart (from PS2X_AUDIO_SPLIT_FROM seconds on):
        // 6 x int16 per sample: stream core 0, voices core 0, voices core 1, finished left, stream core 1, voices core 1 right.
        std::FILE *splitFile()
        {
            static std::FILE *const f = []() -> std::FILE * { const char *p = std::getenv("PS2X_AUDIO_SPLIT"); return p && *p ? std::fopen(p, "wb") : nullptr; }();
            return f;
        }
        uint64_t splitFrom()
        {
            static const uint64_t from = []() { const char *p = std::getenv("PS2X_AUDIO_SPLIT_FROM"); return static_cast<uint64_t>(p ? std::atoi(p) : 0) * 48000u; }();
            return from;
        }
        int32_t g_level[2][24] = {};      // how loud each voice was in the last sample
        uint32_t g_cutLines = 0u, g_cutKeyOn = 0u, g_cutEnd = 0u, g_admaStarved = 0u, g_admaReplaced = 0u, g_admaEdge = 0u, g_admaInside = 0u, g_admaBlocks = 0u;
        int32_t g_admaLast[2][2] = {};    // the last two left samples of the block before, per core
        void cutSay(const char *what, uint32_t core, uint32_t index, int32_t level)
        {
            if (cutLog() && g_cutLines++ < 600u)
                std::fprintf(stderr, "[fnr3:cut] %.3f s %s, core %u voice/place %u, level %d\n", g_now / 48000.0, what, core, index, level);
        }

        // regs: the core's registers from 0x2E0 on, volumes: its IIR_VOL..IN_COEF_R block, both as 16 bit words.
        void echoStep(Echo &e, const uint16_t *regs, const int16_t *volumes, uint16_t *ram, uint32_t end, int32_t left, int32_t right)
        {
            const uint32_t size = end - e.esa + 1u;
            const auto offset = [&](uint32_t index) { return ((static_cast<uint32_t>(regs[index * 2u]) << 16u) | regs[index * 2u + 1u]) & kRamMask; };
            const auto place = [&](uint32_t off)
            {
                uint32_t v = e.at + off;
                if (v >= size && (v -= size) >= size)
                    v %= size;
                return e.esa + v;
            };
            const auto load = [&](uint32_t off) -> int32_t { return static_cast<int16_t>(ram[place(off)]); };
            const auto store = [&](uint32_t off, int32_t v) { ram[place(off)] = static_cast<uint16_t>(static_cast<int16_t>(clamp16(v))); };
            const auto mul = [](int32_t a, int32_t b) { return static_cast<int32_t>((static_cast<int64_t>(a) * b) >> 15); };
            enum { Iir, Comb1, Comb2, Comb3, Comb4, Wall, Apf1, Apf2, InL, InR };
            // 0 start, 1 2 all-pass sizes, 3 4 same side, 5 6 7 8 echoes 1 2, 9 10 same side source, 11 12 other side,
            // 13 14 15 16 echoes 3 4, 17 18 other side source (left, right), 19 20 21 22 all-pass places
            const auto wall = [&](int32_t in, uint32_t source, uint32_t target)
            {
                const uint32_t to = offset(target);
                const int32_t before = load(to + size - 1u);
                store(to, mul(clamp16(in + mul(load(offset(source)), volumes[Wall]) - before), volumes[Iir]) + before);
            };
            const int32_t inL = mul(left, volumes[InL]), inR = mul(right, volumes[InR]);
            wall(inL, 9u, 3u);
            wall(inR, 10u, 4u);
            wall(inL, 18u, 11u);
            wall(inR, 17u, 12u);
            const auto side = [&](uint32_t c1, uint32_t c2, uint32_t c3, uint32_t c4, uint32_t a1, uint32_t a2)
            {
                int32_t v = mul(load(offset(c1)), volumes[Comb1]) + mul(load(offset(c2)), volumes[Comb2]) +
                            mul(load(offset(c3)), volumes[Comb3]) + mul(load(offset(c4)), volumes[Comb4]);
                const uint32_t places[2] = {offset(a1), offset(a2)}, sizes[2] = {offset(1u) % size, offset(2u) % size};
                for (int i = 0; i < 2; ++i)
                {
                    const int32_t old = load(places[i] + size - sizes[i]);
                    v = clamp16(v - mul(old, volumes[Apf1 + i]));
                    store(places[i], v);
                    v = clamp16(mul(v, volumes[Apf1 + i]) + old);
                }
                return v;
            };
            e.lastLeft = e.outLeft;
            e.lastRight = e.outRight;
            e.outLeft = side(5u, 7u, 13u, 15u, 19u, 21u);
            e.outRight = side(6u, 8u, 14u, 16u, 20u, 22u);
            e.at = (e.at + 1u) % size;
        }

        uint32_t combineAddress(uint16_t hi, uint16_t lo)
        {
            return ((static_cast<uint32_t>(hi) << 16u) | lo) & kRamMask;
        }
    }

    void decodeAdpcmBlock(const uint16_t *block, int16_t *out, AdpcmHistory &history)
    {
        const uint8_t header = static_cast<uint8_t>(block[0] & 0xFFu);
        uint32_t shift = header & 0x0Fu;
        if (shift > 12u)
            shift = 9u; // reserved shifts behave like 9 on hardware
        const uint32_t filter = std::min<uint32_t>((header >> 4u) & 0x07u, 4u);
        const int32_t positive = kFilterPositive[filter];
        const int32_t negative = kFilterNegative[filter];

        for (uint32_t i = 0; i < 28u; ++i)
        {
            const uint16_t word = block[1u + i / 4u];
            const uint16_t nibble = static_cast<uint16_t>((word >> ((i & 3u) * 4u)) & 0x0Fu);
            int32_t sample = static_cast<int16_t>(static_cast<uint16_t>(nibble << 12u)) >> shift;
            sample += (history.prev1 * positive + history.prev2 * negative + 32) >> 6;
            sample = clamp16(sample);
            history.prev2 = history.prev1;
            history.prev1 = sample;
            out[i] = static_cast<int16_t>(sample);
        }
    }

    IopSpu2::IopSpu2(std::span<uint8_t> iopRam)
        : m_iopRam(iopRam), m_ram(kRamWords)
    {
        reset();
    }

    void IopSpu2::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint16_t{0});
        m_cores = {};
        m_globals = {};
        m_irqInfo = 0u;
        m_admaFrame = 0u;
        m_events = 0u;
        g_echo[0] = g_echo[1] = {}; // FNR3-ECHO
        g_sweepMask[0][0] = g_sweepMask[0][1] = g_sweepMask[1][0] = g_sweepMask[1][1] = 0u; // FNR3-SWEEP
    }

    uint32_t IopSpu2::takeEvents() noexcept
    {
        const uint32_t events = m_events;
        m_events = 0u;
        return events;
    }

    int32_t IopSpu2::globalVolume(uint32_t reg) const
    {
        return decodeVolume(m_globals[reg / 2u]);
    }

    int32_t IopSpu2::plainVolume(uint32_t reg) const
    {
        return static_cast<int16_t>(m_globals[reg / 2u]);
    }

    uint16_t IopSpu2::read16(uint32_t phys)
    {
        const uint32_t offset = (phys - kBase) & ~1u;
        if (offset < kGlobalBase)
            return readCore(offset >> 10u, offset & 0x3FFu);
        if (offset == kRegIrqInfo)
        {
            // libsd's handler reads which core fired; the bits clear once read.
            const uint16_t info = m_irqInfo;
            m_irqInfo = 0u;
            return info;
        }
        return m_globals[(offset - kGlobalBase) / 2u];
    }

    void IopSpu2::write16(uint32_t phys, uint16_t value)
    {
        const uint32_t offset = (phys - kBase) & ~1u;
        if (offset < kGlobalBase)
        {
            writeCore(offset >> 10u, offset & 0x3FFu, value);
            return;
        }
        m_globals[(offset - kGlobalBase) / 2u] = value;
    }

    uint16_t IopSpu2::readCore(uint32_t coreIndex, uint32_t reg)
    {
        Core &core = m_cores[coreIndex];
        if (reg < kRegPmon)
        {
            const Voice &voice = core.voices[reg >> 4u];
            switch (reg & 0x0Fu)
            {
            case 0x0A:
                return static_cast<uint16_t>(voice.envelope);
            case 0x0C:
                return static_cast<uint16_t>(voice.volumeLeft >> 1);
            case 0x0E:
                return static_cast<uint16_t>(voice.volumeRight >> 1);
            default:
                return core.regs[reg / 2u];
            }
        }
        if (reg >= kRegVoiceAddr && reg < kRegVoiceAddrEnd)
        {
            const Voice &voice = core.voices[(reg - kRegVoiceAddr) / 12u];
            uint32_t address = 0u;
            switch ((reg - kRegVoiceAddr) % 12u)
            {
            case 0:
            case 2:
                address = voice.startAddress;
                break;
            case 4:
            case 6:
                address = voice.loopAddress;
                break;
            default:
                address = voice.blockAddress;
                break;
            }
            return ((reg - kRegVoiceAddr) % 4u) == 0u ? static_cast<uint16_t>(address >> 16u)
                                                     : static_cast<uint16_t>(address);
        }
        switch (reg)
        {
        case kRegAttr:
            return core.attr;
        case kRegIrqaHi:
            return static_cast<uint16_t>(core.irqAddress >> 16u);
        case kRegIrqaLo:
            return static_cast<uint16_t>(core.irqAddress);
        case kRegTsaHi:
            return static_cast<uint16_t>(core.transferAddress >> 16u);
        case kRegTsaLo:
            return static_cast<uint16_t>(core.transferAddress);
        case kRegStd:
        {
            const uint16_t value = m_ram[core.transferAddress];
            core.transferAddress = (core.transferAddress + 1u) & kRamMask;
            return value;
        }
        case kRegAdmas:
            return core.admas;
        case kRegEndxLo:
            return static_cast<uint16_t>(core.endFlags);
        case kRegEndxHi:
            return static_cast<uint16_t>(core.endFlags >> 16u);
        case kRegStatx:
            return core.statx;
        default:
            return core.regs[reg / 2u];
        }
    }

    void IopSpu2::writeCore(uint32_t coreIndex, uint32_t reg, uint16_t value)
    {
        Core &core = m_cores[coreIndex];
        core.regs[reg / 2u] = value;
        if (reg < kRegPmon)
        {
            Voice &voice = core.voices[reg >> 4u];
            if (splitFile() && g_now >= splitFrom()) // FNR3-SPLIT: what the game's sound driver changes on a voice
            {
                static uint32_t s_lines = 0u;
                const uint32_t r = reg & 0x0Fu;
                const uint16_t old = r == 0x00u ? voice.volumeLeftReg : r == 0x02u ? voice.volumeRightReg : r == 0x04u ? voice.pitch : r == 0x06u ? voice.adsr1 : r == 0x08u ? voice.adsr2 : static_cast<uint16_t>(voice.envelope);
                if (r != 0x04u && old != value && s_lines++ < 60000u)
                    std::fprintf(stderr, "[fnr3:reg] %llu core %u voice %u reg %x %04x -> %04x env %04x phase %d\n", static_cast<unsigned long long>(g_now), coreIndex, reg >> 4u, r, old, value, voice.envelope, static_cast<int>(voice.phase));
            }
            switch (reg & 0x0Fu)
            {
            case 0x00:
                voice.volumeLeftReg = value;
                if ((value & 0x8000u) != 0u && sweepWanted())
                {
                    g_sweep[coreIndex][reg >> 4u][0] = {value, 0u};
                    g_sweepMask[coreIndex][0] |= 1u << (reg >> 4u);
                    break;
                }
                g_sweepMask[coreIndex][0] &= ~(1u << (reg >> 4u));
                voice.volumeLeft = decodeVolume(value);
                break;
            case 0x02:
                voice.volumeRightReg = value;
                if ((value & 0x8000u) != 0u && sweepWanted())
                {
                    g_sweep[coreIndex][reg >> 4u][1] = {value, 0u};
                    g_sweepMask[coreIndex][1] |= 1u << (reg >> 4u);
                    break;
                }
                g_sweepMask[coreIndex][1] &= ~(1u << (reg >> 4u));
                voice.volumeRight = decodeVolume(value);
                break;
            case 0x04:
                voice.pitch = std::min<uint16_t>(value, 0x3FFFu);
                break;
            case 0x06:
                voice.adsr1 = value;
                break;
            case 0x08:
                voice.adsr2 = value;
                break;
            case 0x0A:
                voice.envelope = value & 0x7FFF;
                break;
            default:
                break;
            }
            return;
        }
        if (reg >= kRegVoiceAddr && reg < kRegVoiceAddrEnd)
        {
            Voice &voice = core.voices[(reg - kRegVoiceAddr) / 12u];
            const uint32_t field = (reg - kRegVoiceAddr) % 12u;
            const bool high = (field % 4u) == 0u;
            const auto merge = [&](uint32_t current)
            {
                return high ? combineAddress(value, static_cast<uint16_t>(current))
                            : combineAddress(static_cast<uint16_t>(current >> 16u), value);
            };
            if (field < 4u)
            {
                voice.startAddress = merge(voice.startAddress);
            }
            else if (field < 8u)
            {
                // A loop address set by the driver wins over loop-start flags in the sample data.
                voice.loopAddress = merge(voice.loopAddress);
                voice.customLoop = true;
            }
            else
            {
                voice.nextAddress = merge(voice.nextAddress);
                voice.blockAddress = voice.nextAddress;
                voice.fresh = true;
            }
            return;
        }

        switch (reg)
        {
        case kRegAttr:
            core.attr = value;
            // libsd resets a core by clearing ATTR and then waits for STATX to read idle.
            if ((value & kAttrCoreEnable) == 0u)
                core.statx = 0u;
            if ((value & kAttrIrqEnable) == 0u)
                m_irqInfo = static_cast<uint16_t>(m_irqInfo & ~(4u << coreIndex));
            break;
        case kRegIrqaHi:
            core.irqAddress = combineAddress(value, static_cast<uint16_t>(core.irqAddress));
            break;
        case kRegIrqaLo:
            core.irqAddress = combineAddress(static_cast<uint16_t>(core.irqAddress >> 16u), value);
            break;
        case kRegKonLo:
            keyOn(core, value);
            break;
        case kRegKonHi:
            keyOn(core, static_cast<uint32_t>(value & 0xFFu) << 16u);
            break;
        case kRegKoffLo:
            keyOff(core, value);
            break;
        case kRegKoffHi:
            keyOff(core, static_cast<uint32_t>(value & 0xFFu) << 16u);
            break;
        case kRegTsaHi:
            core.transferAddress = combineAddress(value, static_cast<uint16_t>(core.transferAddress));
            break;
        case kRegTsaLo:
            core.transferAddress = combineAddress(static_cast<uint16_t>(core.transferAddress >> 16u), value);
            break;
        case kRegStd:
            m_ram[core.transferAddress] = value;
            checkIrqAll(core.transferAddress, 1u);
            core.transferAddress = (core.transferAddress + 1u) & kRamMask;
            break;
        case kRegAdmas:
            core.admas = value;
            if ((value & (1u << coreIndex)) == 0u)
                core.adma.active = false;
            break;
        case kRegEndxLo:
        case kRegEndxHi:
            core.endFlags = 0u;
            break;
        default:
            break;
        }
    }

    void IopSpu2::keyOn(Core &core, uint32_t mask)
    {
        for (uint32_t i = 0; i < kVoicesPerCore; ++i)
        {
            if ((mask & (1u << i)) == 0u)
                continue;
            Voice &voice = core.voices[i];
            {
                const uint32_t c = &core == &m_cores[1] ? 1u : 0u;
                if (voice.phase != Phase::Off && g_level[c][i] > 1500)
                {
                    ++g_cutKeyOn;
                    cutSay("voice started again while it was sounding", c, i, g_level[c][i]);
                }
                g_level[c][i] = 0;
                g_older[c][i][0] = g_older[c][i][1] = 0;
            }
            if (splitFile() && g_now >= splitFrom())
                std::fprintf(stderr, "[fnr3:kon] %llu core %u voice %u pitch %04x adsr %04x %04x vol %d %d start %06x was %d\n", static_cast<unsigned long long>(g_now),
                             &core == &m_cores[1] ? 1u : 0u, i, voice.pitch, voice.adsr1, voice.adsr2, voice.volumeLeft, voice.volumeRight, voice.startAddress, static_cast<int>(voice.phase));
            voice.phase = Phase::Attack;
            voice.envelope = 0;
            voice.envelopeCounter = 0u;
            voice.nextAddress = voice.startAddress;
            voice.blockAddress = voice.startAddress;
            voice.customLoop = false;
            voice.fresh = true;
            voice.blockFlags = 0u;
            voice.pitchCounter = 0u;
            voice.sampleIndex = 28u;
            voice.history = {};
            voice.previous = 0;
            voice.current = 0;
            core.endFlags &= ~(1u << i);
        }
    }

    void IopSpu2::keyOff(Core &core, uint32_t mask)
    {
        for (uint32_t i = 0; i < kVoicesPerCore; ++i)
        {
            if ((mask & (1u << i)) != 0u && core.voices[i].phase != Phase::Off)
            {
                if (splitFile() && g_now >= splitFrom())
                    std::fprintf(stderr, "[fnr3:koff] %llu core %u voice %u env %04x adsr2 %04x\n", static_cast<unsigned long long>(g_now), &core == &m_cores[1] ? 1u : 0u, i, core.voices[i].envelope, core.voices[i].adsr2);
                core.voices[i].phase = Phase::Release;
                core.voices[i].envelopeCounter = 0u;
            }
        }
    }

    void IopSpu2::checkIrq(uint32_t coreIndex, uint32_t start, uint32_t count)
    {
        Core &core = m_cores[coreIndex];
        if ((core.attr & kAttrIrqEnable) == 0u || (m_irqInfo & (4u << coreIndex)) != 0u)
            return;
        const uint32_t distance = (core.irqAddress - start) & kRamMask;
        if (distance >= count)
            return;
        m_irqInfo = static_cast<uint16_t>(m_irqInfo | (4u << coreIndex));
        m_events |= EventIrq;
    }

    void IopSpu2::checkIrqAll(uint32_t start, uint32_t count)
    {
        // Either core's IRQ address matches accesses made on behalf of both cores.
        checkIrq(0u, start, count);
        checkIrq(1u, start, count);
    }

    void IopSpu2::loadBlock(uint32_t coreIndex, Voice &voice, uint32_t voiceIndex)
    {
        Core &core = m_cores[coreIndex];
        if (!voice.fresh)
        {
            if ((voice.blockFlags & kFlagLoopEnd) != 0u)
            {
                core.endFlags |= 1u << voiceIndex;
                voice.nextAddress = voice.loopAddress;
                if ((voice.blockFlags & kFlagLoopRepeat) == 0u)
                {
                    // End without repeat: the voice is silenced at once, not released.
                    if (g_level[coreIndex][voiceIndex] > 1500)
                    {
                        ++g_cutEnd;
                        cutSay("voice ended while it was sounding", coreIndex, voiceIndex, g_level[coreIndex][voiceIndex]);
                    }
                    g_level[coreIndex][voiceIndex] = 0;
                    voice.phase = Phase::Off;
                    voice.envelope = 0;
                }
            }
            else
            {
                voice.nextAddress = (voice.blockAddress + 8u) & kRamMask;
            }
        }
        voice.fresh = false;
        voice.blockAddress = voice.nextAddress & kRamMask & ~7u;

        uint16_t block[8];
        for (uint32_t i = 0; i < 8u; ++i)
            block[i] = m_ram[(voice.blockAddress + i) & kRamMask];
        voice.blockFlags = static_cast<uint8_t>(block[0] >> 8u);
        if ((voice.blockFlags & kFlagLoopStart) != 0u && !voice.customLoop)
            voice.loopAddress = voice.blockAddress;
        checkIrqAll(voice.blockAddress, 8u);
        decodeAdpcmBlock(block, voice.samples.data(), voice.history);
        voice.sampleIndex = 0u;
    }

    int32_t IopSpu2::nextSample(uint32_t coreIndex, Voice &voice, uint32_t voiceIndex)
    {
        if (voice.sampleIndex >= 28u)
            loadBlock(coreIndex, voice, voiceIndex);
        return voice.samples[voice.sampleIndex++];
    }

    void IopSpu2::tickEnvelope(Voice &voice)
    {
        const int32_t sustainLevel = static_cast<int32_t>(((voice.adsr1 & 0x0Fu) + 1u) * 0x800u);
        if (voice.phase == Phase::Decay && voice.envelope <= sustainLevel)
        {
            voice.phase = Phase::Sustain;
            voice.envelopeCounter = 0u;
        }

        uint32_t rate = 0u;
        bool decrease = false;
        bool exponential = false;
        switch (voice.phase)
        {
        case Phase::Attack:
            rate = (voice.adsr1 >> 8u) & 0x7Fu;
            exponential = (voice.adsr1 & 0x8000u) != 0u;
            break;
        case Phase::Decay:
            rate = ((voice.adsr1 >> 4u) & 0x0Fu) << 2u;
            decrease = true;
            exponential = true;
            break;
        case Phase::Sustain:
            rate = (voice.adsr2 >> 6u) & 0x7Fu;
            decrease = (voice.adsr2 & 0x4000u) != 0u;
            exponential = (voice.adsr2 & 0x8000u) != 0u;
            break;
        case Phase::Release:
            rate = (voice.adsr2 & 0x1Fu) << 2u;
            decrease = true;
            exponential = (voice.adsr2 & 0x0020u) != 0u;
            break;
        case Phase::Off:
            return;
        }

        // Envelope timing as documented for the PS1 SPU, which the SPU2 voices keep.
        const int32_t shift = static_cast<int32_t>(rate >> 2u);
        const int32_t stepBits = static_cast<int32_t>(rate & 3u);
        int32_t step = decrease ? (-8 + stepBits) : (7 - stepBits);
        uint32_t cycles = 1u << std::min(std::max(0, shift - 11), 30);
        step = static_cast<int32_t>(static_cast<uint32_t>(step) << std::max(0, 11 - shift));
        if (exponential && !decrease && voice.envelope > 0x6000)
            cycles *= 4u;
        if (exponential && decrease)
            step = (step * voice.envelope) >> 15;

        if (++voice.envelopeCounter < cycles)
            return;
        voice.envelopeCounter = 0u;
        voice.envelope = std::clamp(voice.envelope + step, 0, 0x7FFF);

        switch (voice.phase)
        {
        case Phase::Attack:
            if (voice.envelope >= 0x7FFF)
            {
                voice.phase = Phase::Decay;
                voice.envelopeCounter = 0u;
            }
            break;
        case Phase::Decay:
            if (voice.envelope <= sustainLevel)
            {
                voice.phase = Phase::Sustain;
                voice.envelopeCounter = 0u;
            }
            break;
        case Phase::Release:
            if (voice.envelope == 0)
                voice.phase = Phase::Off;
            break;
        default:
            break;
        }
    }

    bool IopSpu2::startDma(uint32_t coreIndex, uint32_t madr, uint32_t bytes, bool toSpu)
    {
        Core &core = m_cores[coreIndex & 1u];
        madr &= 0x1FFFFFu;
        if (toSpu && (core.admas & (1u << coreIndex)) != 0u)
        {
            if (core.adma.active && core.adma.remaining != 0u)
            {
                ++g_admaReplaced;
                cutSay("stream piece replaced before it was played out (bytes left)", coreIndex & 1u, 0u, static_cast<int32_t>(core.adma.remaining));
            }
            core.adma = {true, madr, bytes};
            return false;
        }

        const uint32_t available = madr < m_iopRam.size() ? static_cast<uint32_t>(m_iopRam.size()) - madr : 0u;
        const uint32_t words = std::min(bytes, available) / 2u;
        uint8_t *iop = m_iopRam.data() + madr;
        for (uint32_t i = 0; i < words; ++i)
        {
            const uint32_t address = (core.transferAddress + i) & kRamMask;
            if (toSpu)
                std::memcpy(&m_ram[address], iop + i * 2u, 2u);
            else
                std::memcpy(iop + i * 2u, &m_ram[address], 2u);
        }
        checkIrqAll(core.transferAddress, words);
        core.transferAddress = (core.transferAddress + words) & kRamMask;
        // libsd's DMA handler spins until the core reports the transfer drained.
        core.statx |= kStatxDmaReady;
        return true;
    }

    void IopSpu2::pullAdmaBlock(uint32_t coreIndex)
    {
        Core &core = m_cores[coreIndex];
        core.inputLeft.fill(0);
        core.inputRight.fill(0);
        if ((core.admas & (1u << coreIndex)) != 0u && !core.adma.active)
        {
            ++g_admaStarved;
            cutSay("stream had no piece ready (256 samples of silence)", coreIndex, 0u, g_admaLast[coreIndex][0]);
            g_admaLast[coreIndex][0] = g_admaLast[coreIndex][1] = 0;
        }
        if ((core.admas & (1u << coreIndex)) == 0u || !core.adma.active)
            return;

        // Each block is 256 left samples followed by 256 right samples.
        constexpr uint32_t kBlockBytes = kAdmaBlockFrames * 4u;
        const uint32_t bytes = std::min(core.adma.remaining, kBlockBytes);
        const uint32_t address = core.adma.address;
        const auto copy = [&](uint32_t offset, std::array<int16_t, kAdmaBlockFrames> &target)
        {
            const uint32_t length = std::min<uint32_t>(bytes > offset ? bytes - offset : 0u, kBlockBytes / 2u);
            if (address + offset + length <= m_iopRam.size())
                std::memcpy(target.data(), m_iopRam.data() + address + offset, length);
        };
        copy(0u, core.inputLeft);
        copy(kBlockBytes / 2u, core.inputRight);
        if (cutLog()) // FNR3-CUT: does the stream itself jump, at the seam between two pieces or inside one?
        {
            ++g_admaBlocks;
            const auto jump = [](int32_t a, int32_t b, int32_t c, int32_t d) // a b | c d
            { return std::abs(c - b) > 3000 && std::abs(c - b) > 5 * std::max(std::abs(b - a), std::abs(d - c)); };
            const int16_t *x = core.inputLeft.data();
            if (jump(g_admaLast[coreIndex][1], g_admaLast[coreIndex][0], x[0], x[1]))
            {
                ++g_admaEdge;
                cutSay("stream jumps at the seam between two pieces", coreIndex, static_cast<uint32_t>(address & 0xFFFFFu), x[0] - g_admaLast[coreIndex][0]);
            }
            for (uint32_t k = 1u; k + 2u < kAdmaBlockFrames; ++k)
                if (jump(x[k - 1u], x[k], x[k + 1u], x[k + 2u]))
                {
                    ++g_admaInside;
                    cutSay("stream jumps inside a piece", coreIndex, k + 1u, x[k + 1u] - x[k]);
                    break;
                }
            g_admaLast[coreIndex][1] = x[kAdmaBlockFrames - 2u];
            g_admaLast[coreIndex][0] = x[kAdmaBlockFrames - 1u];
        }

        // Mirror the block into the core's input area so IRQ addresses there fire like on hardware.
        const uint32_t base = 0x2000u + coreIndex * 0x400u + core.admaHalf * 0x100u;
        std::memcpy(&m_ram[base], core.inputLeft.data(), kBlockBytes / 2u);
        std::memcpy(&m_ram[base + 0x200u], core.inputRight.data(), kBlockBytes / 2u);
        checkIrqAll(base, 0x100u);
        checkIrqAll(base + 0x200u, 0x100u);
        core.admaHalf ^= 1u;

        core.adma.address += bytes;
        core.adma.remaining -= bytes;
        if (core.adma.remaining == 0u)
        {
            core.adma.active = false;
            core.statx |= kStatxDmaReady;
            m_events |= coreIndex == 0u ? EventDmaDone0 : EventDmaDone1;
        }
    }

    void IopSpu2::generate(uint32_t frames, std::vector<int16_t> &out)
    {
        out.reserve(out.size() + frames * 2u);
        // FNR3-AUDIO: PS2X_AUDIO_LOG=1 says every 10 seconds which parts of the sound chip the game uses (echo, noise, pitch
        // modulation are not made here).
        static const bool s_log = []() { const char *e = std::getenv("PS2X_AUDIO_LOG"); return e && e[0] == '1'; }();
        static uint32_t s_logFrames = 0u;
        if (s_log && (s_logFrames += frames) >= 480000u)
        {
            s_logFrames = 0u;
            std::fprintf(stderr, "[fnr3:cut] sums at %.0f s: voices started again while sounding %u, ended while sounding %u; stream pieces %u, none ready %u, replaced early %u, jumps at a seam %u, jumps inside %u\n",
                         g_now / 48000.0, g_cutKeyOn, g_cutEnd, g_admaBlocks, g_admaStarved, g_admaReplaced, g_admaEdge, g_admaInside);
            for (uint32_t c = 0; c < 2u; ++c)
            {
                const Core &core = m_cores[c];
                const auto pair = [&](uint32_t reg) { return core.regs[reg / 2u] | (static_cast<uint32_t>(core.regs[reg / 2u + 1u]) << 16u); };
                uint32_t voices = 0u;
                for (const Voice &voice : core.voices)
                    voices += voice.phase != Phase::Off ? 1u : 0u;
                const uint32_t volumes = kCoreVolumeStride * c;
                std::fprintf(stderr, "[fnr3:spu2] core %u: voices %u, attr %04x mmix %04x, echo sends %06x %06x echo volume %04x %04x area %08x..%04x, noise %06x, modulation %06x, dry %06x %06x, music volume %04x %04x\n",
                             c, voices, core.attr, core.regs[kRegMmix / 2u], pair(0x18Cu), pair(0x194u),
                             m_globals[(volumes + 4u) / 2u], m_globals[(volumes + 6u) / 2u],
                             (static_cast<uint32_t>(core.regs[0x2E0u / 2u]) << 16u) | core.regs[0x2E2u / 2u], core.regs[0x33Cu / 2u],
                             pair(0x184u), pair(kRegPmon), pair(kRegVmixL), pair(kRegVmixR),
                             m_globals[(volumes + kRegBvolL) / 2u], m_globals[(volumes + kRegBvolR) / 2u]);
            }
        }
        for (uint32_t frame = 0; frame < frames; ++frame)
        {
            if (m_admaFrame == 0u)
            {
                pullAdmaBlock(0u);
                pullAdmaBlock(1u);
            }

            const bool limit = limitWanted(); // FNR3-LIMIT
            const bool gauss = gaussWanted();
            ++g_now;
            const auto fit = [limit](int32_t value) { return limit ? value : clamp16(value); };
            const auto scale = [](int32_t value, int32_t volume) { return static_cast<int32_t>((static_cast<int64_t>(value) * volume) >> 15); };
            int32_t external[2] = {0, 0};
            int32_t result[2] = {0, 0};
            int32_t part[6] = {0, 0, 0, 0, 0, 0}; // FNR3-SPLIT
            for (uint32_t coreIndex = 0; coreIndex < 2u; ++coreIndex)
            {
                Core &core = m_cores[coreIndex];
                const uint32_t vmixL = core.regs[kRegVmixL / 2u] | (static_cast<uint32_t>(core.regs[kRegVmixL / 2u + 1u]) << 16u);
                const uint32_t vmixR = core.regs[kRegVmixR / 2u] | (static_cast<uint32_t>(core.regs[kRegVmixR / 2u + 1u]) << 16u);
                int32_t dryL = 0;
                int32_t dryR = 0;
                // FNR3-ECHO
                const uint32_t base = kCoreVolumeStride * coreIndex;
                const int32_t echoL = plainVolume(base + 0x04u), echoR = plainVolume(base + 0x06u);
                const bool echo = echoWanted() && (core.attr & 0x0080u) != 0u && (echoL | echoR) != 0;
                const uint32_t emixL = echo ? core.regs[0x18Cu / 2u] | (static_cast<uint32_t>(core.regs[0x18Eu / 2u]) << 16u) : 0u;
                const uint32_t emixR = echo ? core.regs[0x194u / 2u] | (static_cast<uint32_t>(core.regs[0x196u / 2u]) << 16u) : 0u;
                int32_t wetL = 0;
                int32_t wetR = 0;
                for (uint32_t side = 0; side < 2u; ++side) // FNR3-SWEEP
                    for (uint32_t todo = g_sweepMask[coreIndex][side], i = 0; todo != 0u; ++i, todo >>= 1u)
                        if ((todo & 1u) != 0u)
                            sweepStep(g_sweep[coreIndex][i][side], side == 0u ? core.voices[i].volumeLeft : core.voices[i].volumeRight, g_sweepMask[coreIndex][side], 1u << i);
                for (uint32_t i = 0; i < kVoicesPerCore; ++i)
                {
                    Voice &voice = core.voices[i];
                    if (voice.phase == Phase::Off)
                        continue;

                    voice.pitchCounter += voice.pitch;
                    while (voice.pitchCounter >= 0x1000u && voice.phase != Phase::Off)
                    {
                        voice.pitchCounter -= 0x1000u;
                        g_older[coreIndex][i][1] = g_older[coreIndex][i][0];
                        g_older[coreIndex][i][0] = voice.previous;
                        voice.previous = voice.current;
                        voice.current = nextSample(coreIndex, voice, i);
                    }
                    if (voice.phase == Phase::Off)
                        continue;

                    const int32_t fraction = static_cast<int32_t>(voice.pitchCounter);
                    int32_t sample;
                    if (gauss) // FNR3-GAUSS
                    {
                        const int32_t at = (fraction >> 4) & 0xFF;
                        const int32_t *const part = g_gauss.part[at];
                        sample = (part[0] * g_older[coreIndex][i][1] + part[1] * g_older[coreIndex][i][0] +
                                  part[2] * voice.previous + part[3] * voice.current) >> 15;
                    }
                    else
                        sample = voice.previous + (((voice.current - voice.previous) * fraction) >> 12);
                    const int32_t value = (sample * voice.envelope) >> 15;
                    g_level[coreIndex][i] = (std::abs(value) * std::max(std::abs(voice.volumeLeft), std::abs(voice.volumeRight))) >> 15;
                    tickEnvelope(voice);
                    if ((vmixL & (1u << i)) != 0u)
                        dryL += (value * voice.volumeLeft) >> 15;
                    if ((vmixR & (1u << i)) != 0u)
                        dryR += (value * voice.volumeRight) >> 15;
                    if ((emixL & (1u << i)) != 0u)
                        wetL += (value * voice.volumeLeft) >> 15;
                    if ((emixR & (1u << i)) != 0u)
                        wetR += (value * voice.volumeRight) >> 15;
                }

                const uint32_t volumes = kCoreVolumeStride * coreIndex;
                const uint16_t mmix = core.regs[kRegMmix / 2u];
                const int32_t inputL = (core.inputLeft[m_admaFrame] * plainVolume(volumes + kRegBvolL)) >> 15;
                const int32_t inputR = (core.inputRight[m_admaFrame] * plainVolume(volumes + kRegBvolR)) >> 15;
                const int32_t extL = scale(external[0], plainVolume(volumes + kRegAvolL));
                const int32_t extR = scale(external[1], plainVolume(volumes + kRegAvolR));

                part[coreIndex == 0u ? 0 : 4] = inputL;
                part[coreIndex == 0u ? 1 : 2] = dryL;
                if (coreIndex == 1u)
                    part[5] = dryR;
                int32_t left = 0;
                int32_t right = 0;
                if (mmix & 0x0800u)
                    left += fit(dryL);
                if (mmix & 0x0400u)
                    right += fit(dryR);
                if (mmix & 0x0080u)
                    left += inputL;
                if (mmix & 0x0040u)
                    right += inputR;
                if (mmix & 0x0008u)
                    left += extL;
                if (mmix & 0x0004u)
                    right += extR;

                if (echo) // FNR3-ECHO
                {
                    Echo &e = g_echo[coreIndex];
                    const uint32_t esa = ((static_cast<uint32_t>(core.regs[0x2E0u / 2u]) << 16u) | core.regs[0x2E2u / 2u]) & kRamMask;
                    const uint32_t end = ((static_cast<uint32_t>(core.regs[0x33Cu / 2u]) << 16u) | 0xFFFFu) & kRamMask;
                    if (esa != e.esa)
                    {
                        e = {};
                        e.esa = esa;
                    }
                    if (end > esa + 16u)
                    {
                        const int32_t inL = clamp16(((mmix & 0x0200u) ? clamp16(wetL) : 0) + ((mmix & 0x0020u) ? inputL : 0) + ((mmix & 0x0002u) ? extL : 0));
                        const int32_t inR = clamp16(((mmix & 0x0100u) ? clamp16(wetR) : 0) + ((mmix & 0x0010u) ? inputR : 0) + ((mmix & 0x0001u) ? extR : 0));
                        if (e.second)
                            echoStep(e, &core.regs[0x2E0u / 2u], reinterpret_cast<const int16_t *>(&m_globals[(base + 0x14u) / 2u]), m_ram.data(), end,
                                     (e.inLeft + inL) / 2, (e.inRight + inR) / 2);
                        e.inLeft = inL;
                        e.inRight = inR;
                        // 24000 to 48000: every other sample lies between two.
                        const int32_t outL = e.second ? (e.lastLeft + e.outLeft) / 2 : e.outLeft;
                        const int32_t outR = e.second ? (e.lastRight + e.outRight) / 2 : e.outRight;
                        e.second = !e.second;
                        left += (outL * echoL) >> 15;
                        right += (outR * echoR) >> 15;
                    }
                }

                // Core 0's output feeds core 1's external input; core 1's output is the DAC.
                const int32_t masteredL = fit(scale(fit(left), globalVolume(volumes + kRegMvolL)));
                const int32_t masteredR = fit(scale(fit(right), globalVolume(volumes + kRegMvolR)));
                external[0] = masteredL;
                external[1] = masteredR;
                result[0] = masteredL;
                result[1] = masteredR;
            }

            if (s_log) // FNR3-HIT: say when the sum was too loud, how much, and which voices made it
            {
                static uint64_t s_now = 0u, s_begin = 0u, s_lastOver = 0u;
                static int32_t s_peak = 0;
                static uint32_t s_over = 0u;
                static bool s_open = false;
                ++s_now;
                const int32_t peak = std::max(std::abs(result[0]), std::abs(result[1]));
                if (peak > 0x7FFF || (!limit && peak >= 0x7FFE))
                {
                    if (!s_open)
                    {
                        s_open = true;
                        s_begin = s_now;
                        s_peak = 0;
                        s_over = 0u;
                        g_fnr3Hits.fetch_add(1u, std::memory_order_relaxed);
                        uint32_t voices = 0u;
                        for (const Core &core : m_cores)
                            for (const Voice &voice : core.voices)
                                voices += voice.phase != Phase::Off ? 1u : 0u;
                        std::fprintf(stderr, "[fnr3:hit] begin %.3f s, voices %u\n", s_now / 48000.0, voices);
                    }
                    s_lastOver = s_now;
                    s_peak = std::max(s_peak, peak);
                    ++s_over;
                }
                else if (s_open && s_now - s_lastOver > 14400u)
                {
                    s_open = false;
                    std::fprintf(stderr, "[fnr3:hit] loud %.3f..%.3f s, peak %d%% of the most that fits, %u samples too loud\n",
                                 s_begin / 48000.0, s_lastOver / 48000.0, static_cast<int>(s_peak * 100ll / 0x7FFF), s_over);
                }
            }
            if (std::FILE *const split = splitFile(); split && g_now >= splitFrom())
            {
                part[3] = result[0];
                int16_t row[6];
                for (int k = 0; k < 6; ++k)
                    row[k] = static_cast<int16_t>(clamp16(part[k]));
                std::fwrite(row, sizeof(row), 1u, split);
            }
            if (limit)
                g_limiter.step(result[0], result[1]);
            out.push_back(static_cast<int16_t>(result[0]));
            out.push_back(static_cast<int16_t>(result[1]));
            m_admaFrame = (m_admaFrame + 1u) % kAdmaBlockFrames;
        }
    }
}
