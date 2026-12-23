// FNR3 lifted VU1 micro code: settings, statistics and verification hooks (namespace scope, included
// near the top of ps2_vu1_core.cpp). See ps2_vu1_fnr3_lift.inc.
//   PS2X_VU1_LIFT=0    interpreter only (default: lifted code on)
//   PS2X_VU1_VERIFY=1  lockstep: run the lifted code and the interpreter from the same state, compare
//                      registers, flags, VU1 data memory and XGKICK packets, keep the interpreter's result
#include <chrono>
#if defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <smmintrin.h>
#endif
#include <atomic>
#include <string>
#include <unordered_map>
#include <vector>

extern std::atomic<bool> g_fnr3SkipPicture; // FNR3-FPS, gs_frontend.cpp
extern std::atomic<bool> g_fnr3VuWorkSkipped; // FNR3-FPS, gs_frontend.cpp

namespace fnr3lift
{
    struct Settings
    {
        bool lift = true;
        bool verify = false;
        Settings()
        {
            const char *liftEnv = std::getenv("PS2X_VU1_LIFT");
            const char *verifyEnv = std::getenv("PS2X_VU1_VERIFY");
            lift = !(liftEnv && std::strcmp(liftEnv, "0") == 0);
            verify = verifyEnv && *verifyEnv && std::strcmp(verifyEnv, "0") != 0;
            std::fprintf(stderr, "[vu1-lift] FNR3 lifted VU1 code: %s%s\n", lift || verify ? "on" : "off",
                         verify ? " (lockstep verification, PS2X_VU1_VERIFY)" : "");
        }
    };

    inline const Settings &settings()
    {
        static const Settings s;
        return s;
    }

    // Set while the interpreter must run without the lifted code (verification, handoffs).
    static bool g_bypass = false;
    // XGKICK packet capture for verification; captureOnly = do not send to the GIF.
    static std::vector<uint8_t> *g_capture = nullptr;
    static bool g_captureOnly = false;
    // FNR3-FPS: what the runs of each program did (see trySkip).
    struct SkipInfo
    {
        uint32_t runs = 0, endPc = 0;
        bool other = false; // sometimes sent nothing, or stopped elsewhere
    };
    static std::unordered_map<uint32_t, SkipInfo> g_skipInfo;
    static uint64_t g_kicks = 0, g_skippedRuns = 0;
    // Whether the last VU1Interpreter::run() reached the end of the program.
    static bool g_lastRunEnded = false;

    struct Stats
    {
        uint64_t runs = 0, lifted = 0, ended = 0, handoffs = 0, yields = 0;
        uint64_t verified = 0, mismatches = 0, budgetSkips = 0;
        uint64_t mismatchLogged = 0;
        std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();

        void report(bool force)
        {
            const auto now = std::chrono::steady_clock::now();
            if (!force && std::chrono::duration<double>(now - last).count() < 5.0)
                return;
            last = now;
            std::fprintf(stderr,
                         "[vu1-lift] runs=%llu lifted=%llu ended=%llu handoffs=%llu yields=%llu verified=%llu "
                         "mismatches=%llu budget_skips=%llu skipped=%llu\n",
                         static_cast<unsigned long long>(runs), static_cast<unsigned long long>(lifted),
                         static_cast<unsigned long long>(ended), static_cast<unsigned long long>(handoffs),
                         static_cast<unsigned long long>(yields), static_cast<unsigned long long>(verified),
                         static_cast<unsigned long long>(mismatches), static_cast<unsigned long long>(budgetSkips),
                         static_cast<unsigned long long>(g_skippedRuns));
        }
        ~Stats()
        {
            if (runs)
                report(true);
        }
    };
    static Stats g_stats;

    // PS2X_VU1_SNAP=<dir>: save a sample of VU1 run starts (state + micro code + data memory) for the
    // offline lockstep harness, all in <dir>/snaps.bin. Starts when <dir>/go.txt appears, so the sample can be
    // taken in a chosen scene. Only clean starts (no pipeline work pending).
    inline void maybeSnapshot(const VU1State &state, const uint8_t *code, const uint8_t *data)
    {
        static const char *dir = std::getenv("PS2X_VU1_SNAP");
        static uint64_t seen = 0, written = 0;
        static bool armed = false;
        if (!dir || !*dir || written >= 1200u)
            return;
        ++seen;
        if (!armed)
        {
            if ((seen % 2000u) != 0u)
                return;
            FILE *go = std::fopen((std::string(dir) + "/go.txt").c_str(), "rb");
            if (!go)
                return;
            std::fclose(go);
            armed = true;
        }
        if ((seen % 23u) != 0u)
            return;
        FILE *f = std::fopen((std::string(dir) + "/snaps.bin").c_str(), written == 0u ? "wb" : "ab");
        if (!f)
            return;
        const uint32_t header[4] = {0x31555646u /* FVU1 */, static_cast<uint32_t>(sizeof(VU1State)), 0x4000u, 0x4000u};
        std::fwrite(header, sizeof(header), 1, f);
        std::fwrite(&state, sizeof(VU1State), 1, f);
        std::fwrite(code, 1, 0x4000u, f);
        std::fwrite(data, 1, 0x4000u, f);
        std::fclose(f);
        ++written;
    }

    // PS2X_VU1_MISS=<dir>: micro code that is not converted yet (it runs in the slow interpreter) is saved to
    // <dir>/miss.bin in the snapshot format, a few samples per (code, start), so the lifter can add it.
    inline void recordMiss(const VU1State &state, const uint8_t *code, const uint8_t *data, uint32_t dataSize,
                           uint64_t generation, const char *why)
    {
        static const char *dir = std::getenv("PS2X_VU1_MISS");
        struct Seen { uint64_t hash; uint32_t pc; uint32_t count; };
        static std::vector<Seen> seen;
        static uint64_t lastGeneration = ~0ull, lastHash = 0;
        static uint32_t written = 0;
        if (!dir || !*dir || written >= 1500u || dataSize < 0x4000u || g_captureOnly)
            return;
        // a program that ends at once needs no conversion
        uint32_t upper = 0;
        std::memcpy(&upper, code + (state.pc & 0x3FF8u) + 4u, 4);
        if (upper & 0x40000000u)
            return;
        if (generation != lastGeneration || generation == 0u)
        {
            uint64_t h = 0xcbf29ce484222325ull;
            for (uint32_t a = 0; a < 0x4000u; a += 8u)
            {
                uint64_t w = 0;
                std::memcpy(&w, code + a, 8);
                h = (h ^ w) * 0x100000001b3ull;
                h ^= h >> 29;
            }
            lastHash = h;
            lastGeneration = generation;
        }
        Seen *entry = nullptr;
        for (Seen &s : seen)
            if (s.hash == lastHash && s.pc == state.pc)
                entry = &s;
        if (!entry)
        {
            seen.push_back({lastHash, state.pc, 0u});
            entry = &seen.back();
            std::fprintf(stderr, "[vu1-lift] not converted: %s=0x%04X code=%016llx\n", why, state.pc,
                         static_cast<unsigned long long>(lastHash));
        }
        // samples 1, 2, 4, 8, ...: different work each time
        ++entry->count;
        if ((entry->count & (entry->count - 1u)) != 0u || entry->count > 4096u)
            return;
        FILE *f = std::fopen((std::string(dir) + "/miss.bin").c_str(), "ab");
        if (!f)
            return;
        const uint32_t header[4] = {0x31555646u /* FVU1 */, static_cast<uint32_t>(sizeof(VU1State)), 0x4000u, 0x4000u};
        std::fwrite(header, sizeof(header), 1, f);
        std::fwrite(&state, sizeof(VU1State), 1, f);
        std::fwrite(code, 1, 0x4000u, f);
        std::fwrite(data, 1, 0x4000u, f);
        std::fclose(f);
        ++written;
    }
}

#include "ps2_vu1_fnr3_tables.inc"
