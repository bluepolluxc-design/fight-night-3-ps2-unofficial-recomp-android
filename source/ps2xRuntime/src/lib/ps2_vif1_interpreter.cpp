// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include <atomic>
#include <chrono>
extern std::atomic<uint64_t> g_fnr3ProfHost[12]; // FNR3-PROF, ps2_runtime.cpp
#include <cstdio>
#include <string>
FILE *fnr3GsTraceFile();      // FNR3-TRACE, gs_frontend.cpp
const char *fnr3GsTraceDir(); // FNR3-TRACE
namespace
{
    struct Fnr3Vif1Scope // FNR3-PROF
    {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~Fnr3Vif1Scope()
        {
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
            g_fnr3ProfHost[10].fetch_add(static_cast<uint64_t>(ns), std::memory_order_relaxed);
            g_fnr3ProfHost[11].fetch_add(1u, std::memory_order_relaxed);
        }
    };
}
#include <algorithm>
#include <cstring>

#include <mutex> // FNR3-VIF1
#include <vector> // FNR3-VIF1
static std::mutex g_fnr3Vif1IrqMutex; // FNR3-VIF1
static std::vector<uint32_t> g_fnr3Vif1IrqCodes; // FNR3-VIF1
std::atomic<bool> g_fnr3Vif1CodesWaiting{false}; // FNR3-QUIET: there are codes; changed under the lock
static bool g_fnr3Vif1Stalled = false; // FNR3-STALL
static std::vector<uint8_t> g_fnr3Vif1Stash; // FNR3-STALL
bool fnr3Vif1IsStalled() { std::lock_guard<std::mutex> l(g_fnr3Vif1IrqMutex); return g_fnr3Vif1Stalled; } // FNR3-STALL
std::vector<uint8_t> fnr3Vif1TakeStash() // FNR3-STALL
{ // FNR3-STALL
    std::lock_guard<std::mutex> l(g_fnr3Vif1IrqMutex); // FNR3-STALL
    std::vector<uint8_t> out; // FNR3-STALL
    out.swap(g_fnr3Vif1Stash); // FNR3-STALL
    g_fnr3Vif1Stalled = false; // FNR3-STALL
    return out; // FNR3-STALL
} // FNR3-STALL
std::vector<uint32_t> fnr3ConsumeVif1IrqCodes() // FNR3-VIF1
{ // FNR3-VIF1
    std::lock_guard<std::mutex> lock(g_fnr3Vif1IrqMutex); // FNR3-VIF1
    std::vector<uint32_t> out; // FNR3-VIF1
    out.swap(g_fnr3Vif1IrqCodes); // FNR3-VIF1
    g_fnr3Vif1CodesWaiting.store(false, std::memory_order_relaxed);
    return out; // FNR3-VIF1
} // FNR3-VIF1

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    constexpr uint8_t kGifFmtImage = 2u;

    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            offset += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            }
            else if (flg == 1u) // REGLIST, padded to a quadword
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 8ull;
                payloadBytes = (payloadBytes + 15ull) & ~15ull;
            }
            else if (flg == kGifFmtImage || flg == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
            {
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
                const uint64_t availableBytes = sizeBytes - offset;
                if (payloadBytes > availableBytes)
                {
                    return static_cast<uint32_t>((payloadBytes - availableBytes) / 16ull);
                }
            }
            else
            {
                return 0u;
            }

            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
                return 0u;
            offset += static_cast<uint32_t>(payloadBytes);
        }

        return 0u;
    }

    void uploadMicroMemory(uint8_t *micro, uint32_t microSize, uint32_t address,
                           const uint8_t *data, uint32_t size)
    {
        const uint32_t firstSize = std::min(size, microSize - address);
        std::memcpy(micro + address, data, firstSize);
        if (firstSize < size)
            std::memcpy(micro, data + firstSize, size - firstSize);
    }
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr =
                (static_cast<uint32_t>(imm) * 8u) & (PS2_VU0_CODE_SIZE - 1u);
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (sizeBytes - pos < mpgBytes)
                break;

            if (m_vu0Code)
            {
                uploadMicroMemory(m_vu0Code, PS2_VU0_CODE_SIZE, destAddr, data + pos, mpgBytes);
                markVU0CodeModified();
            }
            pos += mpgBytes;
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    if (FILE *fnr3Text = fnr3GsTraceFile()) // FNR3-TRACE
        std::fprintf(fnr3Text, "FA %x %u\n", srcPhys, sizeBytes);
    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

// FNR3-GFX: graphics thread, see fnr3_gfx_thread.h
#include "fnr3_gfx_thread.h"
#include "fnr3_android.h" // FNR3-ANDROID
#include "ThreadNaming.h"
#include <cfenv>
#include <condition_variable>
#include <cstdlib>
#include <thread>
void fnr3GiveChain(std::vector<uint8_t> &&buffer); // ps2_memory.cpp
namespace fnr3gfx
{
    Stats g_stats;
    namespace
    {
        using Clock = std::chrono::steady_clock;
        std::mutex g_mutex;
        std::condition_variable g_work, g_done;
        std::vector<std::function<void()>> g_queue;
        uint64_t g_posted = 0, g_finished = 0;      // jobs, under g_mutex
        uint64_t g_framesPosted = 0, g_framesDone = 0; // vblanks in the stream, under g_mutex
        bool g_stop = false, g_sleeping = false;
        std::thread g_thread;
        const GSRegisters *g_regs = nullptr;
        uint64_t g_lastTick = 0; // game's thread

        uint64_t since(Clock::time_point t)
        {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count());
        }

        void push(std::function<void()> &&work, bool frame)
        {
            bool wake = false;
            {
                std::unique_lock<std::mutex> lock(g_mutex);
                if (frame)
                {
                    // The thread must have begun the previous vblank's work, so the game is never more than one ahead.
                    if (g_framesPosted > g_framesDone)
                    {
                        const auto t = Clock::now();
                        g_done.wait(lock, []() { return g_framesPosted <= g_framesDone || g_stop; });
                        g_stats.waitNs.fetch_add(since(t), std::memory_order_relaxed);
                        g_stats.waits.fetch_add(1u, std::memory_order_relaxed);
                    }
                    ++g_framesPosted;
                }
                g_queue.push_back(std::move(work));
                ++g_posted;
                wake = g_sleeping;
            }
            if (wake)
                g_work.notify_one();
        }

        void run()
        {
            t_worker = true;
            ThreadNaming::SetCurrentThreadName("GfxThread");
#if defined(__ANDROID__)
            fnr3android::startWorker("GFX");
#endif
            // the same rounding as the game's thread, which did this work before
            if (!std::getenv("PS2X_FPU_ROUND_NEAREST"))
                std::fesetround(FE_TOWARDZERO);
            std::vector<std::function<void()>> batch;
            for (;;)
            {
                {
                    std::unique_lock<std::mutex> lock(g_mutex);
                    g_finished += batch.size();
                    batch.clear();
                    if (g_finished == g_posted)
                        g_done.notify_all();
                    g_sleeping = true;
                    g_work.wait(lock, []() { return !g_queue.empty() || g_stop; });
                    g_sleeping = false;
                    if (g_queue.empty())
                        return;
                    batch.swap(g_queue);
                }
                const auto t = Clock::now();
                for (auto &job : batch)
                {
                    try
                    {
                        job();
                    }
                    catch (const std::exception &e)
                    {
                        std::fprintf(stderr, "[fnr3:gfx] job failed: %s\n", e.what());
                    }
                    job = nullptr; // free its data now
                }
                g_stats.busyNs.fetch_add(since(t), std::memory_order_relaxed);
                g_stats.jobs.fetch_add(batch.size(), std::memory_order_relaxed);
            }
        }

        // VIF1 as the game's thread sees it
        struct Scan
        {
            uint32_t pendingImageQwc = 0;
            uint32_t cycle = 0;
            bool masked = false;
            bool stalled = false;
            std::shared_ptr<const std::vector<uint8_t>> stash;
            size_t stashPos = 0;
        } g_scan;

        // Walks data[pos, size) as processVIF1Data does and returns where the worker has to stop.
        size_t scan(const uint8_t *data, size_t pos, size_t size, bool &stalls)
        {
            Scan &s = g_scan;
            bool stallAfter = false;
            while (pos + 4u <= size)
            {
                if (stallAfter)
                {
                    stalls = true;
                    return pos;
                }
                if (s.pendingImageQwc != 0u)
                {
                    const uint32_t available = static_cast<uint32_t>((size - pos) / 16u);
                    if (available == 0u)
                        break;
                    const uint32_t chunk = std::min(s.pendingImageQwc, available);
                    pos += static_cast<size_t>(chunk) * 16u;
                    s.pendingImageQwc -= chunk;
                    continue;
                }
                uint32_t cmd;
                std::memcpy(&cmd, data + pos, 4);
                pos += 4u;
                const uint8_t opcode = (cmd >> 24) & 0x7Fu;
                const uint32_t imm = cmd & 0xFFFFu;
                const uint32_t num = (cmd >> 16) & 0xFFu;
                if ((cmd & 0x80000000u) != 0u)
                {
                    std::lock_guard<std::mutex> lock(g_fnr3Vif1IrqMutex);
                    g_fnr3Vif1IrqCodes.push_back(cmd); g_fnr3Vif1CodesWaiting.store(true, std::memory_order_release);
                    stallAfter = true;
                }
                if (opcode == VIF_STCYCL)
                    s.cycle = imm;
                else if (opcode == VIF_MSKPATH3)
                    s.masked = (imm & 0x8000u) != 0u;
                else if (opcode == VIF_STMASK)
                {
                    if (pos + 4u > size)
                        break;
                    pos += 4u;
                }
                else if (opcode == VIF_STROW || opcode == VIF_STCOL)
                {
                    if (pos + 16u > size)
                        break;
                    pos += 16u;
                }
                else if (opcode == VIF_MPG)
                {
                    const uint32_t bytes = (num == 0u ? 256u : num) * 8u;
                    if (size - pos < bytes)
                        break;
                    pos += bytes;
                }
                else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
                {
                    const uint32_t available = static_cast<uint32_t>((size - pos) / 16u);
                    uint32_t qwc = imm == 0u ? 65536u : imm;
                    const bool truncated = qwc > available;
                    qwc = std::min(qwc, available);
                    if (qwc > 0u)
                    {
                        if (const uint32_t pending = pendingGifImageQwc(data + pos, qwc * 16u))
                            s.pendingImageQwc = pending;
                    }
                    pos += static_cast<size_t>(qwc) * 16u;
                    if (truncated)
                        break;
                }
                else if ((opcode & 0x60u) == 0x60u)
                {
                    const uint32_t vn = (opcode >> 2) & 3u, vl = opcode & 3u;
                    static constexpr uint32_t kBits[4] = {32u, 16u, 8u, 16u};
                    const uint32_t bits = (vl == 3u && vn == 3u) ? 16u : (vn + 1u) * kBits[vl];
                    const uint32_t vectors = num == 0u ? 256u : num;
                    uint32_t cl = s.cycle & 0xFFu, wl = (s.cycle >> 8) & 0xFFu;
                    cl = cl == 0u ? 1u : cl;
                    wl = wl == 0u ? 1u : wl;
                    uint32_t sources = vectors;
                    if (cl < wl)
                        sources = vectors / wl * cl + std::min(vectors % wl, cl);
                    pos += (sources * ((bits + 7u) / 8u) + 3u) & ~3u;
                    if (pos > size)
                        break;
                }
            }
            stalls = stallAfter;
            return size;
        }

        void vif1Run(PS2Memory &memory, std::shared_ptr<const std::vector<uint8_t>> data, size_t begin)
        {
            const auto t = Clock::now();
            const size_t size = data->size();
            bool stalls = false;
            const size_t end = scan(data->data(), begin, size, stalls);
            g_stats.scanNs.fetch_add(since(t), std::memory_order_relaxed);
            if (stalls)
            {
                g_scan.stalled = true;
                g_scan.stash = end < size ? data : nullptr;
                g_scan.stashPos = end;
            }
            if (end > begin)
                post([&memory, data = std::move(data), begin, end]()
                     { memory.processVIF1Data(data->data() + begin, static_cast<uint32_t>(end - begin)); });
        }
    }

    void start(const GSRegisters *regs)
    {
        const char *setting = std::getenv("PS2X_GFX_THREAD");
        const bool on = !setting || setting[0] != '0';
        std::fprintf(stderr, "[fnr3:gfx] graphics preparation on its own thread: %s\n", on ? "ON" : "off");
        if (!on || g_thread.joinable())
            return;
        g_regs = regs;
        g_lastTick = regs->vsyncTick.load(std::memory_order_acquire);
        g_stream = capture(*regs);
        g_stop = false;
        g_thread = std::thread(run);
        g_enabled.store(true, std::memory_order_release);
    }

    void stop()
    {
        if (!g_thread.joinable())
            return;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_stop = true;
        }
        g_work.notify_all();
        g_done.notify_all();
        g_thread.join();
        g_enabled.store(false, std::memory_order_release);
    }

    void post(std::function<void()> work)
    {
        // The first job after a vblank carries what the display shows, as the drawing code itself looked at it before.
        const uint64_t tick = g_regs->vsyncTick.load(std::memory_order_acquire);
        if (tick != g_lastTick)
        {
            g_lastTick = tick;
            push([regs = capture(*g_regs)]()
                 {
                     g_stream = regs;
                     {
                         std::lock_guard<std::mutex> lock(g_mutex);
                         ++g_framesDone;
                     }
                     g_done.notify_all(); },
                 true);
        }
        push(std::move(work), false);
    }

    void sync()
    {
        if (!onGame())
            return;
        postReleaseLatePath3(); // FNR3-LATE
        std::unique_lock<std::mutex> lock(g_mutex);
        if (g_finished == g_posted)
            return;
        g_stats.syncs.fetch_add(1u, std::memory_order_relaxed);
        g_done.wait(lock, []() { return g_finished == g_posted || g_stop; });
    }

    void vif1Data(PS2Memory &memory, std::vector<uint8_t> &&data)
    {
        if (data.empty())
            return;
        Scan &s = g_scan;
        if (s.stalled)
        {
            auto joined = std::make_shared<std::vector<uint8_t>>();
            if (s.stash)
                joined->assign(s.stash->begin() + static_cast<std::ptrdiff_t>(s.stashPos), s.stash->end());
            joined->insert(joined->end(), data.begin(), data.end());
            s.stash = std::move(joined);
            s.stashPos = 0;
            return;
        }
        // FNR3-POOL: when the graphics thread is done with the list its buffer goes back for the next one.
        vif1Run(memory, std::shared_ptr<const std::vector<uint8_t>>(new std::vector<uint8_t>(std::move(data)), [](const std::vector<uint8_t> *list)
                                                                    {
                                                                        fnr3GiveChain(std::move(*const_cast<std::vector<uint8_t> *>(list)));
                                                                        delete list; }),
                0u);
    }

    void vif1Data(PS2Memory &memory, const uint8_t *data, uint32_t size)
    {
        vif1Data(memory, std::vector<uint8_t>(data, data + size));
    }

    bool vif1Resume(PS2Memory &memory)
    {
        Scan &s = g_scan;
        if (!s.stalled)
            return false;
        s.stalled = false;
        auto data = std::move(s.stash);
        s.stash = nullptr;
        if (data)
            vif1Run(memory, std::move(data), s.stashPos);
        return true;
    }

    void vif1RegisterWrite(uint32_t address, uint32_t value)
    {
        if (address == 0x10003C10u && (value & 1u) != 0u)
        {
            g_scan.pendingImageQwc = 0u;
            g_scan.cycle = 0u;
            g_scan.masked = false;
        }
        else if (address == 0x10003C40u)
            g_scan.cycle = value & 0xFFFFu;
    }

    bool path3Masked() { return g_scan.masked; }
    bool vif1Stalled() { return g_scan.stalled; }
}

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (fnr3gfx::onGame()) // FNR3-GFX: this thread only looks for stalls, the graphics thread does the rest
    {
        fnr3gfx::vif1Data(*this, data, sizeBytes);
        return;
    }
    const bool fnr3Worker = fnr3gfx::onWorker(); // FNR3-GFX: stalls were handled when the data was handed over
    Fnr3Vif1Scope profVif1; // FNR3-PROF
    if (FILE *fnr3Text = fnr3GsTraceFile()) // FNR3-TRACE: raw VIF1 stream
    {
        static FILE *s_vif = nullptr;
        static unsigned long long s_vifOffset = 0;
        if (!s_vif)
            s_vif = std::fopen((std::string(fnr3GsTraceDir()) + "/vif.bin").c_str(), "wb");
        if (s_vif)
        {
            std::fprintf(fnr3Text, "F %llu %u\n", s_vifOffset, sizeBytes);
            std::fwrite(data, 1, sizeBytes, s_vif);
            std::fflush(s_vif);
            s_vifOffset += sizeBytes;
        }
    }
    if (!fnr3Worker)
    { // FNR3-STALL
        std::lock_guard<std::mutex> fnr3L(g_fnr3Vif1IrqMutex); // FNR3-STALL
        if (g_fnr3Vif1Stalled) // FNR3-STALL
        { // FNR3-STALL
            g_fnr3Vif1Stash.insert(g_fnr3Vif1Stash.end(), data, data + sizeBytes); // FNR3-STALL
            return; // FNR3-STALL
        } // FNR3-STALL
    } // FNR3-STALL
    bool fnr3StallAfter = false; // FNR3-STALL
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;

    while (pos + 4 <= sizeBytes)
    {
        if (fnr3StallAfter) // FNR3-STALL
        { // FNR3-STALL
            std::lock_guard<std::mutex> fnr3L(g_fnr3Vif1IrqMutex); // FNR3-STALL
            g_fnr3Vif1Stalled = true; // FNR3-STALL
            g_fnr3Vif1Stash.assign(data + pos, data + sizeBytes); // FNR3-STALL
            return; // FNR3-STALL
        } // FNR3-STALL
        if (m_vif1PendingPath2ImageQwc != 0u)
        {
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (availableQw == 0u)
            {
                break;
            }

            const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingPath2ImageQwc, availableQw);
            std::vector<uint8_t> imagePacket(16u + static_cast<size_t>(chunkQw) * 16u, 0u);
            const uint64_t imageTag =
                static_cast<uint64_t>(chunkQw & 0x7FFFu) |
                ((m_vif1PendingPath2ImageQwc == chunkQw) ? (1ull << 15) : 0ull) |
                (static_cast<uint64_t>(kGifFmtImage) << 58);
            std::memcpy(imagePacket.data(), &imageTag, sizeof(imageTag));
            std::memcpy(imagePacket.data() + 16u, data + pos, static_cast<size_t>(chunkQw) * 16u);
            submitGifPacket(GifPathId::Path2, imagePacket.data(), static_cast<uint32_t>(imagePacket.size()), true, m_vif1PendingPath2DirectHl);

            pos += chunkQw * 16u;
            m_vif1PendingPath2ImageQwc -= chunkQw;
            if (m_vif1PendingPath2ImageQwc == 0u)
            {
                m_vif1PendingPath2DirectHl = false;
            }
            continue;
        }

        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq)
        { // FNR3-VIF1
            vif1_regs.stat |= (1u << 11); // INT
            if (!fnr3Worker)
            {
            std::lock_guard<std::mutex> fnr3Lock(g_fnr3Vif1IrqMutex); // FNR3-VIF1
            g_fnr3Vif1IrqCodes.push_back(cmd); g_fnr3Vif1CodesWaiting.store(true, std::memory_order_release); // FNR3-VIF1
            fnr3StallAfter = true; // FNR3-STALL
            }
        } // FNR3-VIF1

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            if (opcode == VIF_FLUSHA && fnr3Worker)
                fnr3gfx::releaseLatePath3(); // FNR3-LATE: FLUSHA waits for PATH3
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscalCallback)
                m_vu1MscalCallback(startPC, runTop, runItop);
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscntCallback)
                m_vu1MscntCallback(runTop, runItop);
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            vif1_regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr =
                (static_cast<uint32_t>(imm) * 8u) & (PS2_VU1_CODE_SIZE - 1u);
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (sizeBytes - pos < mpgBytes)
                break;

            if (m_vu1Code)
            {
                uploadMicroMemory(m_vu1Code, PS2_VU1_CODE_SIZE, destAddr, data + pos, mpgBytes);
                markVU1CodeModified();
            }
            pos += mpgBytes;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const bool truncated = qwCount > availableQw;
            if (qwCount > availableQw)
                qwCount = availableQw;

            if (qwCount > 0)
            {
                const bool directHl = (opcode == VIF_DIRECTHL);
                submitGifPacket(GifPathId::Path2, data + pos, qwCount * 16, true, directHl);

                const uint32_t pendingImageQw = pendingGifImageQwc(data + pos, qwCount * 16u);
                if (pendingImageQw != 0u)
                {
                    m_vif1PendingPath2ImageQwc = pendingImageQw;
                    m_vif1PendingPath2DirectHl = directHl;
                }
            }

            pos += qwCount * 16;
            if (truncated)
            {
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
                    uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl == 0u)
                    {
                        if (components == 1)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec, sizeof(scalar));
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint32_t scalar = 0;
                                std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                                decompressed[c] = scalar;
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 1)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec, sizeof(raw));
                            const uint32_t scalar = extend16(raw);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                                decompressed[c] = extend16(raw);
                            }
                        }
                    }
                    else if (vl == 2u)
                    {
                        if (components == 1)
                        {
                            const uint32_t scalar = extend8(srcVec[0]);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                decompressed[c] = extend8(srcVec[c]);
                            }
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5: packed color-like format in a single 16-bit value.
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        decompressed[0] = packed & 0x1Fu;
                        decompressed[1] = (packed >> 5) & 0x1Fu;
                        decompressed[2] = (packed >> 10) & 0x1Fu;
                        decompressed[3] = (packed >> 15) & 0x01u;
                    }
                    else
                    {
                        handledFormat = false;
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (canAdd && (mode == 1u || mode == 2u))
                                {
                                    writeVal = writeVal + vif1_regs.row[field];
                                    if (mode == 2u)
                                        vif1_regs.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
            }
            pos += totalBytes;

            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            continue;
        }
    }
    if (fnr3StallAfter) // FNR3-STALL
    { // FNR3-STALL
        std::lock_guard<std::mutex> fnr3L(g_fnr3Vif1IrqMutex); // FNR3-STALL
        g_fnr3Vif1Stalled = true; // FNR3-STALL
    } // FNR3-STALL
}
