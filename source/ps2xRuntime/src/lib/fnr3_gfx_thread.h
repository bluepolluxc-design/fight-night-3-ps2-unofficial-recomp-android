#pragma once
// FNR3-GFX: the graphics preparation (VIF1 data, VU1 programs, GIF packets, the GS front end) on its own thread.
//
// The game's thread keeps everything the game can see: it walks each VIF1 stream once (command headers only) for
// interrupt bits, so stalls and interrupts happen at the same places as before, and hands the data over in order.
// The game can be about one vblank ahead. Reading VU1 memory or GS memory back first waits for the thread (sync).
// PS2X_GFX_THREAD=0 turns it off. Everything here is implemented in ps2_vif1_interpreter.cpp.
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
struct GSRegisters;
class PS2Memory;

namespace fnr3gfx
{
    // What the display showed at the current place in the stream.
    struct StreamRegs
    {
        uint64_t pmode, smode2, dispfb1, display1, dispfb2, display2, bgcolor, vsyncTick;
    };

    // Inline, because the GS cache tests are built from the drawing files alone.
    inline std::atomic<bool> g_enabled{false};
    inline thread_local bool t_worker = false;
    inline StreamRegs g_stream{}; // graphics thread only
    inline bool onWorker() { return t_worker; }
    inline bool onGame() { return g_enabled.load(std::memory_order_relaxed) && !onWorker(); }

    void start(const GSRegisters *regs);
    void stop();
    void post(std::function<void()> work); // game's thread only
    void sync();                           // game's thread: wait until everything posted is done; otherwise nothing

    template <class Regs>
    StreamRegs capture(const Regs &r)
    {
        return {r.pmode, r.smode2, r.dispfb1, r.display1, r.dispfb2, r.display2, r.bgcolor, r.vsyncTick.load(std::memory_order_acquire)};
    }
    template <class Regs>
    StreamRegs regsFor(const Regs &r) { return t_worker ? g_stream : capture(r); }
    template <class Regs>
    uint64_t tickFor(const Regs &r) { return t_worker ? g_stream.vsyncTick : r.vsyncTick.load(std::memory_order_acquire); }

    // VIF1 on the game's thread
    void vif1Data(PS2Memory &memory, std::vector<uint8_t> &&data);
    void vif1Data(PS2Memory &memory, const uint8_t *data, uint32_t size);
    bool vif1Resume(PS2Memory &memory);  // after the game cleared a stall; false when there was none
    void vif1RegisterWrite(uint32_t address, uint32_t value);
    bool path3Masked();
    bool vif1Stalled(); // game's thread: VIF1 waits at an interrupt

    // FNR3-LATE: the game starts a texture upload (PATH3) and the next stretch of VIF1 data together, and lets them run
    // side by side: the uploaded textures are for the stretch after it. On the PS2 the drawing wins the race, so the upload
    // waits here until the stretch reaches its FLUSHA. (Done first, it overwrote a palette still in use: white speckles.)
    void releaseLatePath3();     // graphics thread
    void postReleaseLatePath3(); // game's thread, before anything that goes around the stream

    struct Stats
    {
        std::atomic<uint64_t> busyNs{0}, waitNs{0}, waits{0}, syncs{0}, jobs{0}, scanNs{0};
    };
    extern Stats g_stats;
}
