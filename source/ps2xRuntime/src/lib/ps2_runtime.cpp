#include "ps2_runtime.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/fnr3_gl_backend.h"
#include "fnr3_gfx_thread.h" // FNR3-GFX
#if defined(__ANDROID__) // FNR3-ANDROID
#include "fnr3_android.h"
#include <EGL/egl.h>
#include <raylib.h>
#include <rlgl.h>
#include <dlfcn.h>
#include <pthread.h>
#endif
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2_audio_stream.h"
#include "ps2x/iop/iop_subsystem.h"
#include "ps2_iop_transport.h"

#include <iostream>
#include <stdexcept>
#include <cfenv> // FNR3-FPU
#include <ctime>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unordered_map>
#include <sstream>

#include <deque> // FNR3-VIF1
#if defined(__ANDROID__)
#include <dlfcn.h>
#include <link.h>
#endif
#include <mutex> // FNR3-VIF1
#include <vector> // FNR3-VIF1
#include <atomic> // FNR3-STALL
bool fnr3Vif1IsStalled(); // FNR3-STALL
std::vector<uint8_t> fnr3Vif1TakeStash(); // FNR3-STALL
static std::atomic<bool> g_fnr3Vif1ResumeRequested{false}; // FNR3-STALL
std::vector<uint32_t> fnr3ConsumeVif1IrqCodes(); // FNR3-VIF1
static std::mutex g_fnr3Vif1ServiceMutex; // FNR3-VIF1
static std::deque<uint32_t> g_fnr3Vif1ServiceCodes; // FNR3-VIF1
// FNR3-PROF: where host time goes on the IOP side (printed with PS2X_PERF_LOG=1).
static std::atomic<uint64_t> g_profIopRunNs{0u}, g_profIopRunCalls{0u};
static std::atomic<uint64_t> g_profIopRpcNs{0u}, g_profIopRpcCalls{0u};
static std::atomic<uint64_t> g_profIopCmdNs{0u}, g_profIopCmdCalls{0u};
static std::atomic<uint64_t> g_profIopXferNs{0u}, g_profIopXferCalls{0u};
static std::atomic<uint64_t> g_profIopInstr{0u}, g_profIopCycles{0u};
extern uint64_t g_fnr3ProfEe[10]; // EeScheduler.cpp
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
void fnr3ProfStart(unsigned seconds, const char *path); // FNR3-PROF: ps2_vfs.cpp
#endif
// FNR3-PROF host: 0/1 vu1, 2/3 vu0, 4/5 gif, 6/7 gs backpressure, 8/9 gs wait, 10/11 vif1 (ns/calls)
extern std::atomic<uint64_t> g_fnr3ProfHost[12]; // defined in gs_cpu_backend.cpp
extern std::atomic<bool> g_fnr3TraceHotkeyRequest; // FNR3-TRACE, gs_frontend.cpp
extern std::atomic<int> g_fnr3Fps; // FNR3-FPS, gs_frontend.cpp
extern std::atomic<uint64_t> g_fnr3PicturesDrawn, g_fnr3PicturesSkipped; // FNR3-FPS
extern std::atomic<uint32_t> g_fnr3Hits; // FNR3-HIT, in iop_spu2.cpp
std::atomic<bool> g_fnr3ShotRequest{false};  // FNR3-TRACE: F9 also saves the current picture
FILE *fnr3GsTraceFile();      // FNR3-TRACE, gs_frontend.cpp
const char *fnr3GsTraceDir(); // FNR3-TRACE
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
// FNR3-GL: GLFW is part of raylib's library; only these are needed.
#include <rlgl.h>
extern "C"
{
    struct GLFWwindow;
    struct GLFWmonitor;
    void glfwDefaultWindowHints(void);
    void glfwWindowHint(int hint, int value);
    GLFWwindow *glfwCreateWindow(int width, int height, const char *title, GLFWmonitor *monitor, GLFWwindow *share);
    void glfwMakeContextCurrent(GLFWwindow *window);
    GLFWwindow *glfwGetCurrentContext(void);
    void (*glfwGetProcAddress(const char *name))(void);
}
#endif
static void fnr3TraceVu1(const char *kind, const uint8_t *code, const uint8_t *data, uint32_t startPC, uint32_t top, uint32_t itop, const uint8_t *rdram)
{
    FILE *text = fnr3GsTraceFile();
    if (!text)
        return;
    static std::vector<uint8_t> s_lastCode;
    static uint32_t s_codeIndex = 0, s_callIndex = 0;
    const std::string dir = fnr3GsTraceDir();
    if (s_lastCode.size() != PS2_VU1_CODE_SIZE || std::memcmp(s_lastCode.data(), code, PS2_VU1_CODE_SIZE) != 0)
    {
        s_lastCode.assign(code, code + PS2_VU1_CODE_SIZE);
        ++s_codeIndex;
        if (FILE *f = std::fopen((dir + "/vu1code_" + std::to_string(s_codeIndex) + ".bin").c_str(), "wb"))
        {
            std::fwrite(code, 1, PS2_VU1_CODE_SIZE, f);
            std::fclose(f);
        }
    }
    static FILE *s_data = nullptr;
    if (!s_data)
        s_data = std::fopen((dir + "/vu1data.bin").c_str(), "wb");
    if (s_data && s_callIndex < 400u)
    {
        std::fwrite(data, 1, PS2_VU1_DATA_SIZE, s_data);
        std::fflush(s_data);
    }
    std::fprintf(text, "M %s call=%u code=%u pc=%x top=%x itop=%x\n", kind, s_callIndex, s_codeIndex, startPC, top, itop);
    if (s_callIndex == 60u && rdram)
    {
        if (FILE *f = std::fopen((dir + "/eeram.bin").c_str(), "wb"))
        {
            std::fwrite(rdram, 1, PS2_RAM_SIZE, f);
            std::fclose(f);
        }
    }
    ++s_callIndex;
}
namespace
{
    struct Fnr3ProfScope
    {
        std::atomic<uint64_t> &ns;
        std::atomic<uint64_t> &calls;
        // How many calls this one stands for; 0 = not measured. Reading the clock is slow on phones (it took a tenth of the
        // graphics thread), so the frequent places measure one of 64.
        uint32_t weight = 1u;
        std::chrono::steady_clock::time_point start{};
        Fnr3ProfScope(std::atomic<uint64_t> &nsRef, std::atomic<uint64_t> &callsRef) : ns(nsRef), calls(callsRef), start(std::chrono::steady_clock::now()) {}
        Fnr3ProfScope(std::atomic<uint64_t> &nsRef, std::atomic<uint64_t> &callsRef, uint32_t &counter)
            : ns(nsRef), calls(callsRef), weight((++counter & 63u) == 0u ? 64u : 0u)
        {
            if (weight)
                start = std::chrono::steady_clock::now();
        }
        ~Fnr3ProfScope()
        {
            if (!weight)
                return;
            const auto elapsed = std::chrono::steady_clock::now() - start;
            ns.fetch_add(weight * static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()),
                         std::memory_order_relaxed);
            calls.fetch_add(weight, std::memory_order_relaxed);
        }
    };
}

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    // FNR3-MEMORY: the game's memory ends where its main stack begins (crt0 asks for 0x40000 bytes at the top), as on a PS2.
    // It was 0x01F00000: 768 KB too little, so the ESPN Classic arena did not fit (loading never ended) and a Hard Hits
    // fight between two computer boxers wrote its data to address 0 and stopped.
    constexpr uint32_t kGuestHeapHardLimit = 0x01FC0000u;
    // The stacks of interrupt handlers and callbacks: in the system's own memory below the game (see also State.h).
    constexpr uint32_t kCallbackStackFloor = 0x000C0000u;
    constexpr uint32_t kCallbackStackTop = 0x00100000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    // Only for crash reports, written by the game's thread. Not thread_local: on Android that costs a function call per access.
    DispatchHistory g_dispatchHistory;

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

// FNR3-RATE: the game has one frame rate for all its timing (as a float and as a number) and one for replays; its graphics
// engine waits 60 / rate vblanks per picture. At 30 it runs at normal speed with half the steps.
static std::atomic<bool> g_fnr3Rate30{false};
extern std::atomic<unsigned long long> g_fnr3FilmTick; // MPEG.cpp
extern std::atomic<int> g_fnr3FilmKind;                // MPEG.cpp
extern std::atomic<bool> g_fnr3FilmShown;              // gs_frontend.cpp
bool fnr3FilmOn(uint64_t) { return g_fnr3FilmShown.load(std::memory_order_relaxed); }
static void fnr3SetGameRate(uint8_t *ram, uint32_t rate)
{
    struct Rate
    {
        float value;
        uint32_t game, replay;
    } now{};
    std::memcpy(&now, ram + 0x6F3A00u, sizeof(now));
    if ((now.game != 60u && now.game != 30u) || now.value != static_cast<float>(now.game) || (rate != 30u && rate != 60u))
    {
        std::cerr << "[fnr3:rate] not this game version" << std::endl;
        return;
    }
    now = {static_cast<float>(rate), rate, rate};
    std::memcpy(ram + 0x6F3A00u, &now, sizeof(now));
    g_fnr3Rate30.store(rate == 30u);
    uint32_t screen = 0; // the graphics engine's object, once it exists
    std::memcpy(&screen, ram + 0x677BC4u, 4);
    if (screen >= 0x100000u && screen < PS2_RAM_SIZE - 0x1000u)
    {
        const uint32_t vblanks = 60u / rate;
        std::memcpy(ram + screen + 0x8A0u, &vblanks, 4);
    }
    if (rate == 30u)
        g_fnr3Fps.store(60); // every step is drawn: the game already makes only half of them
    std::cerr << "[fnr3:rate] the game now makes " << rate << " steps per second (screen object " << std::hex << screen << std::dec << ")" << std::endl;
}

std::atomic<bool> g_fnr3Scene{false}; // FNR3-TOUCH: a ring scene is on (count, corner, entrance); for the touch controls
// FNR3-MENU: true in the game's menus. The game keeps note of what it has built in the word at 0x66390C; bit 1 is its world with the
// boxers (set at 0x291EA4, cleared at 0x292450), there from the end of the loading screen until the player is back in the menus.
// During a fight its menu system only lives while a menu is open (pause, fight totals): 0x665248 is the memory that system works in,
// made at 0x2F726C and given back at 0x2F72AC. A ring scene keeps its own buttons: healing and getting up need the right stick.
std::atomic<bool> g_fnr3Menu{true};
static bool g_fnr3SceneRate = false; // the game's thread only: true while a ring scene has the game's own rate
static void fnr3SetSceneRate(uint8_t *ram, bool own)
{
    g_fnr3SceneRate = own;
    const uint32_t value = own ? 60u : 30u;
    const float f = static_cast<float>(value);
    std::memcpy(ram + 0x6F3A00u, &f, 4);
    std::memcpy(ram + 0x6F3A04u, &value, 4);
    std::memcpy(ram + 0x6F3A08u, &value, 4);
}

static bool fnr3KnockdownOn()
{
    static const bool on = []() { const char *e = std::getenv("PS2X_KNOCKDOWN_30"); return !e || e[0] != '0'; }();
    return on && g_fnr3Rate30.load(std::memory_order_relaxed);
}

// A ring scene begins (0x3781D8, before its people start to move). Whoever starts moving with our big steps keeps them for the whole
// scene: the referee counted and walked off at double speed. So the game's own rate has to be there first.
void fnr3SceneStart(uint8_t *ram)
{
    g_fnr3Scene.store(true, std::memory_order_relaxed);
    if (!fnr3KnockdownOn() || g_fnr3SceneRate)
        return;
    fnr3SetSceneRate(ram, true);
    std::fprintf(stderr, "[fnr3:rate] ring scene starts: the game's own rate\n");
}

// FNR3-KNOCKDOWN: in the knockdown scene the game halves its picture rate itself (0x376BC0: half of the game's rate): 30 pictures
// of its usual 60, but only 15 of our 30. While that lasts the game gets its own 60 back, so the scene runs as on the PS2:
// 30 pictures per second. Called from 0x29B248 (set the engine's rate) with the rate and the return address; returns the rate to use.
uint32_t fnr3EngineRate(uint8_t *ram, uint32_t rate, uint32_t from)
{
    if (std::getenv("PS2X_RATE_LOG")) // FNR3-DIAG: every change the game asks for, with the time
    {
        static const auto s_start = std::chrono::steady_clock::now();
        float value = 0.0f;
        std::memcpy(&value, ram + 0x6F3A00u, 4);
        std::fprintf(stderr, "[fnr3:ratelog] %.3f s asked %u from %x, game rate %.0f\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - s_start).count(), rate, from, value);
    }
    g_fnr3Scene.store(from == 0x376BDCu, std::memory_order_relaxed);
    if (!fnr3KnockdownOn())
        return rate;
    // The other part of it (from 0x1FD7F8: the fall, the referee and his count) is slow motion: 20 pictures per second, each with
    // one step of the usual 1/60 second. With our steps of 1/30 it ran twice as fast.
    const bool slow = from == 0x1FD83Cu;
    const bool knockdown = from == 0x376BDCu || slow;
    if (knockdown != g_fnr3SceneRate)
    {
        fnr3SetSceneRate(ram, knockdown);
        std::fprintf(stderr, "[fnr3:rate] knockdown scene %s (asked for %u from %x)\n", knockdown ? "starts: the game's own rate" : "ends: back to 30", rate, from);
    }
    if (slow)
        return rate;
    if (knockdown)
        return 30u;
    return rate == 60u ? 30u : rate;
}

float fnr3PictureScale(); // fnr3_gl_backend.cpp

// FNR3-SMOOTH: soft edges for the finished picture (the FXAA way: where the brightness jumps, look along the edge for its ends and mix
// the two sides by how far away they are). Made once for each new picture of the game, in its own size, before it is stretched to
// the screen; the buttons and the counter are not touched. PS2X_SMOOTH=0 or F3 on the PC: off.
#if !defined(PLATFORM_VITA)
static void fnr3Smooth(Texture2D &picture, uint32_t width, uint32_t height, uint64_t serial)
{
    static bool s_on = []() { const char *e = std::getenv("PS2X_SMOOTH"); return e && e[0] == '1'; }();
#if !defined(__ANDROID__)
    if (IsKeyPressed(KEY_F3))
        s_on = !s_on;
#endif
    static bool s_failed = false;
    if (!s_on || s_failed || width == 0u || height == 0u)
        return;
    static Shader s_shader{};
    static int s_dotAt = -1, s_endAt = -1;
    static RenderTexture2D s_made{};
    static uint64_t s_serial = 0;
    if (s_shader.id == 0u)
    {
        const std::string head =
#if defined(__ANDROID__)
            "#version 100\nprecision highp float;\nvarying vec2 fragTexCoord;\n#define OUT gl_FragColor\n#define TEX texture2D\n";
#else
            "#version 330\nin vec2 fragTexCoord;\nout vec4 OUT;\n#define TEX texture\n";
#endif
        const std::string body = R"(
uniform sampler2D texture0;
uniform vec2 dot1; // one pixel
uniform vec2 end1; // the last pixel's middle
float lum(vec2 p) { return sqrt(dot(TEX(texture0, min(p, end1)).rgb, vec3(0.299, 0.587, 0.114))); }
float far(int i) { return i < 3 ? 1.0 : i == 3 ? 1.5 : i < 7 ? 2.0 : i == 7 ? 4.0 : 8.0; }
void main()
{
    vec2 p = fragTexCoord;
    float M = lum(p), N = lum(p - vec2(0.0, dot1.y)), S = lum(p + vec2(0.0, dot1.y)), W = lum(p - vec2(dot1.x, 0.0)), E = lum(p + vec2(dot1.x, 0.0));
    float most = max(M, max(max(N, S), max(W, E))), least = min(M, min(min(N, S), min(W, E))), range = most - least;
    if (range < max(0.0312, most * 0.125))
    {
        OUT = vec4(TEX(texture0, p).rgb, 1.0);
        return;
    }
    float NW = lum(p - dot1), SE = lum(p + dot1), NE = lum(p + vec2(dot1.x, -dot1.y)), SW = lum(p + vec2(-dot1.x, dot1.y));
    float alongX = abs(NW + SW - 2.0 * W) + 2.0 * abs(N + S - 2.0 * M) + abs(NE + SE - 2.0 * E);
    float alongY = abs(NW + NE - 2.0 * N) + 2.0 * abs(W + E - 2.0 * M) + abs(SW + SE - 2.0 * S);
    bool flat1 = alongX >= alongY;
    float one = flat1 ? N : W, two = flat1 ? S : E;
    float jump1 = abs(one - M), jump2 = abs(two - M);
    float side = jump1 >= jump2 ? -1.0 : 1.0;
    float middle = 0.5 * (M + (jump1 >= jump2 ? one : two)), enough = 0.25 * max(jump1, jump2);
    vec2 across = flat1 ? vec2(0.0, dot1.y) : vec2(dot1.x, 0.0), along = flat1 ? vec2(dot1.x, 0.0) : vec2(0.0, dot1.y);
    vec2 q = p + across * side * 0.5;
    float d1 = 0.0, d2 = 0.0, e1 = 0.0, e2 = 0.0;
    bool k1 = false, k2 = false;
    for (int i = 0; i < 9; ++i)
    {
        if (!k1) { d1 += far(i); e1 = lum(q - along * d1) - middle; k1 = abs(e1) >= enough; }
        if (!k2) { d2 += far(i); e2 = lum(q + along * d2) - middle; k2 = abs(e2) >= enough; }
        if (k1 && k2) break;
    }
    bool first = d1 < d2;
    float offset = ((first ? e1 : e2) < 0.0) != (M < middle) ? 0.5 - min(d1, d2) / (d1 + d2) : 0.0;
    float around = (2.0 * (N + S + W + E) + NW + NE + SW + SE) / 12.0;
    float single = smoothstep(0.0, 1.0, clamp(abs(around - M) / range, 0.0, 1.0));
    offset = max(offset, single * single * 0.6);
    OUT = vec4(TEX(texture0, min(p + across * side * offset, end1)).rgb, 1.0);
}
)";
        s_shader = LoadShaderFromMemory(nullptr, (head + body).c_str());
        s_dotAt = GetShaderLocation(s_shader, "dot1");
        s_endAt = GetShaderLocation(s_shader, "end1");
        if (s_dotAt < 0 || s_endAt < 0)
        {
            s_failed = true;
            std::fprintf(stderr, "[fnr3:smooth] the program for soft edges does not work here\n");
            return;
        }
        std::fprintf(stderr, "[fnr3:smooth] soft edges on\n");
    }
    if (s_made.id == 0u || s_made.texture.width != static_cast<int>(width) || s_made.texture.height != static_cast<int>(height))
    {
        if (s_made.id != 0u)
            UnloadRenderTexture(s_made);
        s_made = LoadRenderTexture(static_cast<int>(width), static_cast<int>(height));
        if (s_made.id == 0u)
        {
            s_failed = true;
            return;
        }
        SetTextureFilter(s_made.texture, TEXTURE_FILTER_BILINEAR);
        SetTextureWrap(s_made.texture, TEXTURE_WRAP_CLAMP);
        s_serial = 0;
    }
    if (serial != s_serial || serial == 0u)
    {
        s_serial = serial;
        const float w = static_cast<float>(width), h = static_cast<float>(height);
        const float one[2] = {1.0f / static_cast<float>(picture.width), 1.0f / static_cast<float>(picture.height)};
        const float end[2] = {(w - 0.5f) * one[0], (h - 0.5f) * one[1]};
        BeginTextureMode(s_made);
        BeginShaderMode(s_shader);
        SetShaderValue(s_shader, s_dotAt, one, SHADER_UNIFORM_VEC2);
        SetShaderValue(s_shader, s_endAt, end, SHADER_UNIFORM_VEC2);
        rlDisableColorBlend();
        DrawTexturePro(picture, Rectangle{0.0f, 0.0f, w, -h}, Rectangle{0.0f, 0.0f, w, h}, Vector2{0.0f, 0.0f}, 0.0f, WHITE); // upside down: such a texture is stored that way
        rlDrawRenderBatchActive();
        rlEnableColorBlend();
        EndShaderMode();
        EndTextureMode();
    }
    picture = s_made.texture;
}
#endif

// FNR3-PACE: when each new picture of the game reached the window (main loop only). The average hides uneven pictures, so the log also
// counts how many refreshes of the screen each picture stayed: always 2 is a perfect 30 per second.
void fnr3RumbleFrame(); // FNR3-RUMBLE: ps2_pad.cpp
static std::atomic<int> g_fnr3ShownFps{0};
int fnr3ShownFps() { return g_fnr3ShownFps.load(std::memory_order_relaxed); }
static void fnr3PictureShown(uint64_t serial)
{
    using Clock = std::chrono::steady_clock;
    static std::array<Clock::time_point, 128> s_times{};
    static size_t s_count = 0;
    static uint64_t s_serial = 0;
    static uint32_t s_stayed = 0, s_histogram[7] = {};
    static float s_worst = 0.0f;
    static Clock::time_point s_report = Clock::now(), s_number = s_report;
    static const bool s_log = std::getenv("PS2X_PERF_LOG") != nullptr;
    const Clock::time_point now = Clock::now();
    ++s_stayed;
    if (serial != s_serial)
    {
        if (s_serial != 0u)
        {
            ++s_histogram[std::min<uint32_t>(s_stayed, 6u)];
            if (s_count != 0u)
                s_worst = std::max(s_worst, std::chrono::duration<float, std::milli>(now - s_times[(s_count - 1u) % s_times.size()]).count());
        }
        s_serial = serial;
        s_stayed = 0;
        s_times[s_count++ % s_times.size()] = now;
    }
    if (now - s_number >= std::chrono::milliseconds(500)) // twice a second: the pictures of the last second
    {
        s_number = now;
        int pictures = 0;
        for (size_t i = 0; i < std::min(s_count, s_times.size()); ++i)
            pictures += now - s_times[i] < std::chrono::milliseconds(1000) ? 1 : 0;
        g_fnr3ShownFps.store(pictures, std::memory_order_relaxed);
    }
    if (s_log && now - s_report >= std::chrono::seconds(5))
    {
        s_report = now;
        std::fprintf(stderr, "[perf:pace] refreshes per picture 1:%u 2:%u 3:%u 4:%u 5:%u more:%u | longest %.0f ms\n", s_histogram[1], s_histogram[2],
                     s_histogram[3], s_histogram[4], s_histogram[5], s_histogram[6], s_worst);
        std::fill(std::begin(s_histogram), std::end(s_histogram), 0u);
        s_worst = 0.0f;
    }
}

#if defined(__ANDROID__)
// FNR3-UNWINDFAST: the scheduler leaves a waiting guest thread with a C++ exception, hundreds of times a second, and for every frame
// the unwinder asked the system to go through all loaded libraries. They are all in this library, so it is offered first.
// (This library is linked with -Bsymbolic: the unwinder inside it finds this function, nobody else does.)
extern "C" int dl_iterate_phdr(int (*callback)(struct dl_phdr_info *, size_t, void *), void *data)
{
    using Real = int (*)(int (*)(struct dl_phdr_info *, size_t, void *), void *);
    static const Real s_real = reinterpret_cast<Real>(dlsym(RTLD_NEXT, "dl_iterate_phdr"));
    struct Own
    {
        dl_phdr_info info{};
        size_t size = 0;
    };
    static const Own s_own = []()
    {
        Own own;
        if (s_real)
            s_real([](dl_phdr_info *info, size_t size, void *to) -> int
                   {
                       const uintptr_t here = reinterpret_cast<uintptr_t>(&fnr3ShownFps);
                       for (int i = 0; i < info->dlpi_phnum; ++i)
                       {
                           const auto &p = info->dlpi_phdr[i];
                           if (p.p_type == PT_LOAD && here >= info->dlpi_addr + p.p_vaddr && here < info->dlpi_addr + p.p_vaddr + p.p_memsz)
                           {
                               *static_cast<Own *>(to) = Own{*info, size};
                               return 1;
                           }
                       }
                       return 0; },
                   &own);
        return own;
    }();
    if (s_own.size != 0)
    {
        dl_phdr_info info = s_own.info;
        if (const int result = callback(&info, s_own.size, data))
            return result;
    }
    return s_real ? s_real(callback, data) : 0;
}

// FNR3-TITLE: the app's start screen shows the game's own title picture. The app does not contain it: the first time the
// title is on the screen (after the opening film, nothing pressed yet) it is kept in the app's own folder on this phone
// (PS2X_TITLE_FILE: width, height, then RGBA from the top), and the start screen reads it from there.
static void fnr3TitlePicture(uint64_t tick, const Rectangle &shown)
{
    static const char *const s_file = std::getenv("PS2X_TITLE_FILE"); // only set while there is no picture yet
    static bool s_done = false;
    if (!s_file || !s_file[0] || s_done)
        return;
    const uint64_t film = g_fnr3FilmTick.load(std::memory_order_relaxed);
    if (film == 0u || (g_fnr3FilmKind.load(std::memory_order_relaxed) & 1) == 0 || fnr3FilmOn(tick) || tick < film + 30u)
        return;
    if (fnr3android::touchButtons() != 0u || GetGamepadButtonPressed() != 0)
        s_done = true; // the player goes on: another time
    if (s_done || tick < film + 180u)
        return;
    s_done = true;
    rlDrawRenderBatchActive();
    const int w = GetRenderWidth(), h = GetRenderHeight();
    unsigned char *pixels = rlReadScreenPixels(w, h);
    if (!pixels)
        return;
    const std::string part = std::string(s_file) + ".part";
    bool ok = false;
    if (FILE *f = std::fopen(part.c_str(), "wb"))
    {
        const int x0 = std::clamp(static_cast<int>(shown.x), 0, w - 1), y0 = std::clamp(static_cast<int>(shown.y), 0, h - 1);
        const int32_t head[2] = {std::min(static_cast<int>(shown.width), w - x0), std::min(static_cast<int>(shown.height), h - y0)};
        const size_t line = static_cast<size_t>(head[0]) * 4u;
        ok = std::fwrite(head, 1, sizeof(head), f) == sizeof(head);
        for (int y = 0; ok && y < head[1]; ++y)
            ok = std::fwrite(pixels + (static_cast<size_t>(y0 + y) * w + x0) * 4u, 1, line, f) == line;
        ok = std::fclose(f) == 0 && ok;
    }
    RL_FREE(pixels);
    ok = ok && std::rename(part.c_str(), s_file) == 0;
    std::fprintf(stderr, "[fnr3:title] title picture %dx%d %s\n", w, h, ok ? "kept" : "could not be kept");
}
#endif

// FNR3-LENS: called by FUN_005467e8 (src/runner, changed by hand), which makes the projection of a camera from its angle of
// view (degrees, across) and its shape. The game always sees the same width, so a wider picture has less height. For cameras
// with the screen's own shape the angle grows by g_fnr3Lens. The game itself goes on seeing the angle it asked for.
static std::atomic<float> g_fnr3Lens{1.0f}, g_fnr3Shape{0.0f};
float fnr3LensAngle(float degrees, float aspect)
{
    const float lens = g_fnr3Lens.load(std::memory_order_relaxed);
    if (lens <= 1.001f || !(degrees > 1.0f && degrees < 120.0f) || std::fabs(aspect - g_fnr3Shape.load(std::memory_order_relaxed)) > 0.002f)
        return degrees;
    constexpr float kHalf = 3.14159265f / 360.0f;
    return std::atan(std::tan(degrees * kHalf) * lens) / kHalf;
}

// FNR3-WIDE: the game's own Widescreen option is bit 4 of 0x666A20 (0x277EE8 reads it whenever the shape matters). With it the fight
// fills the whole picture, squeezed to 4:3 as every PS2 game did, and has to be shown wider. The shape the game's cameras use for it is
// the number at 0x6F5194 (16/9); with the option on they read it again for every picture (0x2B6440), so it can follow the screen.
// PS2X_WIDE: 0 = as the player's profile says, 1 = always 16:9, 2 = always the shape of the screen, so nothing stays black.
// Returns the shape the picture has to be shown in, or 0 for the usual 4:3. Main loop, once per picture.
static float fnr3Wide(uint8_t *ram, uint64_t tick)
{
    static const int s_mode = []() { const char *e = std::getenv("PS2X_WIDE"); return e ? std::atoi(e) : 0; }();
    static const float s_test = []() { const char *e = std::getenv("PS2X_WIDE_SHAPE"); return e ? static_cast<float>(std::atof(e)) : 0.0f; }();
    static float s_was = 0.0f;
    float shape = 16.0f / 9.0f;
    if (s_mode == 2)
    {
        const float screen = s_test > 0.0f ? s_test : static_cast<float>(GetScreenWidth()) / static_cast<float>(std::max(1, GetScreenHeight()));
        shape = std::min(2.4f, std::max(4.0f / 3.0f, screen));
    }
    if (tick < 600u) // still starting: leave the game's memory alone
        return s_mode != 0 ? shape : 0.0f;
    float now = 0.0f;
    std::memcpy(&now, ram + 0x6F5194u, 4);
    if (s_mode != 0 && now != shape)
        std::memcpy(ram + 0x6F5194u, &shape, 4);
    auto &word = *reinterpret_cast<std::atomic<uint32_t> *>(ram + 0x666A20u);
    if (s_mode != 0 && !(word.load(std::memory_order_relaxed) & 4u))
        word.fetch_or(4u, std::memory_order_relaxed);
    // FNR3-LENS: on a 20:9 phone the boxers' heads were cut off (see fnr3LensAngle). The lens gets wider with the screen, so
    // the picture keeps a little more than the height it has in 16:9 (tall boxers stand close to the camera).
    if (s_mode != 0)
    {
        static const char *const s_want = std::getenv("PS2X_WIDE_VIEW"); // tests: a number, or "cycle"
        float view = std::max(1.0f, shape / (16.0f / 9.0f)) * 1.1f;
        if (s_want && s_want[0] == 'c')
        {
            const float steps[3] = {1.0f, 1.25f, 1.45f};
            view = steps[(tick / 840u) % 3u];
        }
        else if (s_want && s_want[0])
            view = std::clamp(static_cast<float>(std::atof(s_want)), 1.0f, 2.0f);
        static float s_view = 0.0f;
        g_fnr3Shape.store(shape, std::memory_order_relaxed);
        g_fnr3Lens.store(view, std::memory_order_relaxed);
        if (view != s_view)
            std::fprintf(stderr, "[fnr3:wide] lens %.2f\n", view);
        s_view = view;
    }
    // Films are 4:3 pictures whatever the option says. With "Picture" set they fill the shape too (see the drawing);
    // with the game's own option alone they are shown 4:3.
    const bool wide = (word.load(std::memory_order_relaxed) & 4u) != 0u && !(s_mode == 0 && fnr3FilmOn(tick));
    const float result = wide ? shape : 0.0f;
    if (result != s_was)
        std::fprintf(stderr, "[fnr3:wide] picture shape %.3f\n", result > 0.0f ? result : 4.0f / 3.0f);
    s_was = result;
    return result;
}

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight, bool onlyStatistics = false)
{
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    // PS2X_PERF_LOG=1 prints guest vblanks/s against host frames/s every 5 s, so a
    // scripted run's log shows where the game drops below full speed. The same line counts
    // all-black frames latched for display (a black flash a player reports is one of these)
    // and the host audio ring's underruns and latency drops (audible as skips or crackle).
    static const bool s_perfLog = std::getenv("PS2X_PERF_LOG") != nullptr;
    static uint32_t s_blackFrames = 0u;
    static uint64_t s_lastBlackTick = 0u;
    static uint32_t s_lastBlackDisplayFbp = 0u;
    static uint32_t s_lastBlackSourceFbp = 0u;
    {
        if (s_perfLog)
        {
            static auto s_lastReport = std::chrono::steady_clock::now();
            static uint64_t s_lastTick = currentTick;
            static uint32_t s_hostFrames = 0u;
            static uint64_t s_lastUnderruns = 0u;
            static uint64_t s_lastAudioDrops = 0u;
            static uint64_t s_lastPushed = 0u;
            ++s_hostFrames;
            const auto now = std::chrono::steady_clock::now();
            const double elapsed = std::chrono::duration<double>(now - s_lastReport).count();
            if (elapsed >= 5.0)
            {
                const uint64_t underruns = spu2AudioUnderruns();
                const uint64_t audioDrops = spu2AudioLatencyDroppedFrames();
                const uint64_t pushed = spu2AudioPushedFrames();
                std::fprintf(stderr,
                             "[perf] vsync=%llu guest_vps=%.1f host_fps=%.1f black_frames=%u last_black(tick=%llu dispfbp=0x%x srcfbp=0x%x) audio_rate=%.0f audio_underruns=+%llu audio_dropped_frames=+%llu\n",
                             static_cast<unsigned long long>(currentTick),
                             static_cast<double>(currentTick - s_lastTick) / elapsed,
                             static_cast<double>(s_hostFrames) / elapsed,
                             s_blackFrames,
                             static_cast<unsigned long long>(s_lastBlackTick),
                             s_lastBlackDisplayFbp,
                             s_lastBlackSourceFbp,
                             static_cast<double>(pushed - s_lastPushed) / elapsed,
                             static_cast<unsigned long long>(underruns - s_lastUnderruns),
                             static_cast<unsigned long long>(audioDrops - s_lastAudioDrops));
                {
                    static uint64_t s_drawn = 0, s_skipped = 0; // FNR3-FPS
                    const uint64_t drawn = g_fnr3PicturesDrawn.load(), skipped = g_fnr3PicturesSkipped.load();
                    std::fprintf(stderr, "[perf:fps] setting=%d drawn=%.1f/s skipped=%.1f/s\n", g_fnr3Fps.load(),
                                 static_cast<double>(drawn - s_drawn) / elapsed, static_cast<double>(skipped - s_skipped) / elapsed);
#if defined(__ANDROID__)
                    {
                        // FNR3-CORES: which thread used how much, where, and the speed log the app keeps of normal play
                        // (PS2X_SPEED_FILE, in the app's own folder; starts again when it gets big).
                        const std::string threads = fnr3android::threadReport(elapsed);
                        std::fprintf(stderr, "[perf:cpu] %s\n", threads.c_str());
                        static FILE *s_speed = []() -> FILE *
                        {
                            const char *path = std::getenv("PS2X_SPEED_FILE");
                            if (!path || !path[0])
                                return nullptr;
                            std::error_code ignored;
                            const bool big = std::filesystem::file_size(path, ignored) > 400000u;
                            FILE *f = std::fopen(path, big ? "w" : "a");
                            if (f)
                            {
                                const std::time_t now = std::time(nullptr);
                                char when[40] = {};
                                std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", std::localtime(&now));
                                std::fprintf(f, "--- game started %s, resolution %s, fps %s, msaa %s, boost %s\n", when,
                                             std::getenv("PS2X_RES") ? std::getenv("PS2X_RES") : "?",
                                             std::getenv("PS2X_GAME_FPS") ? std::getenv("PS2X_GAME_FPS") : "?",
                                             std::getenv("PS2X_MSAA") ? std::getenv("PS2X_MSAA") : "?",
                                             std::getenv("PS2X_AWAKE") ? std::getenv("PS2X_AWAKE") : "?");
                            }
                            return f;
                        }();
                        if (s_speed)
                        {
                            std::fprintf(s_speed, "%llu speed %.0f%% pictures %.1f | %s\n", static_cast<unsigned long long>(currentTick),
                                         static_cast<double>(currentTick - s_lastTick) / elapsed * 100.0 / 60.0, static_cast<double>(drawn - s_drawn) / elapsed, threads.c_str());
                            std::fflush(s_speed);
                        }
                    }
#endif
                    s_drawn = drawn;
                    s_skipped = skipped;
                    static uint64_t s_prev[10] = {};
                    const uint64_t cur[10] = {
                        g_profIopRunNs.load(), g_profIopRunCalls.load(),
                        g_profIopRpcNs.load(), g_profIopRpcCalls.load(),
                        g_profIopCmdNs.load(), g_profIopCmdCalls.load(),
                        g_profIopXferNs.load(), g_profIopXferCalls.load(),
                        g_profIopInstr.load(), g_profIopCycles.load()};
                    std::fprintf(stderr,
                                 "[perf:iop] window=%.1fs run=%.2fs/%llu rpc=%.2fs/%llu cmd=%.2fs/%llu xfer=%.2fs/%llu iop_instr=+%llu iop_cycles=+%llu\n",
                                 elapsed,
                                 static_cast<double>(cur[0] - s_prev[0]) / 1e9, static_cast<unsigned long long>(cur[1] - s_prev[1]),
                                 static_cast<double>(cur[2] - s_prev[2]) / 1e9, static_cast<unsigned long long>(cur[3] - s_prev[3]),
                                 static_cast<double>(cur[4] - s_prev[4]) / 1e9, static_cast<unsigned long long>(cur[5] - s_prev[5]),
                                 static_cast<double>(cur[6] - s_prev[6]) / 1e9, static_cast<unsigned long long>(cur[7] - s_prev[7]),
                                 static_cast<unsigned long long>(cur[8] - s_prev[8]),
                                 static_cast<unsigned long long>(cur[9] - s_prev[9]));
                    for (int i = 0; i < 10; ++i)
                    {
                        s_prev[i] = cur[i];
                    }
                    static uint64_t s_prevEe[10] = {};
                    uint64_t ee[10];
                    for (int i = 0; i < 10; ++i)
                    {
                        ee[i] = g_fnr3ProfEe[i] - s_prevEe[i];
                        s_prevEe[i] += ee[i];
                    }
                    {
                        static uint64_t s_prevHost[12] = {};
                        uint64_t h[12];
                        for (int i = 0; i < 12; ++i)
                        {
                            const uint64_t v = g_fnr3ProfHost[i].load(std::memory_order_relaxed);
                            h[i] = v - s_prevHost[i];
                            s_prevHost[i] = v;
                        }
                        std::fprintf(stderr,
                                     "[perf:host] window=%.1fs vu1=%.2fs/%llu vu0=%.2fs/%llu gif=%.2fs/%llu gs_backpressure=%.2fs/%llu gs_wait=%.2fs/%llu vif1=%.2fs/%llu\n",
                                     elapsed,
                                     h[0] / 1e9, static_cast<unsigned long long>(h[1]),
                                     h[2] / 1e9, static_cast<unsigned long long>(h[3]),
                                     h[4] / 1e9, static_cast<unsigned long long>(h[5]),
                                     h[6] / 1e9, static_cast<unsigned long long>(h[7]),
                                     h[8] / 1e9, static_cast<unsigned long long>(h[9]),
                                     h[10] / 1e9, static_cast<unsigned long long>(h[11]));
                    }
                    {
                        static uint64_t s_prevGfx[6] = {}; // FNR3-GFX
                        const auto &g = fnr3gfx::g_stats;
                        const uint64_t v[6] = {g.busyNs.load(), g.waitNs.load(), g.waits.load(), g.syncs.load(), g.jobs.load(), g.scanNs.load()};
                        std::fprintf(stderr, "[perf:gfx] window=%.1fs thread_busy=%.2fs jobs=%llu | game thread: waited=%.2fs/%llu syncs=%llu scan=%.3fs\n",
                                     elapsed, (v[0] - s_prevGfx[0]) / 1e9, static_cast<unsigned long long>(v[4] - s_prevGfx[4]),
                                     (v[1] - s_prevGfx[1]) / 1e9, static_cast<unsigned long long>(v[2] - s_prevGfx[2]),
                                     static_cast<unsigned long long>(v[3] - s_prevGfx[3]), (v[5] - s_prevGfx[5]) / 1e9);
                        std::copy(v, v + 6, s_prevGfx);
                    }
                    std::fprintf(stderr,
                                 "[perf:ee] chk=%llu pend=%llu dl=%llu slice=%llu disp=%llu tirq=%llu ev=%llu sched=%.2fs guest=%.2fs inv=%llu\n",
                                 static_cast<unsigned long long>(ee[0]), static_cast<unsigned long long>(ee[1]),
                                 static_cast<unsigned long long>(ee[2]), static_cast<unsigned long long>(ee[3]),
                                 static_cast<unsigned long long>(ee[4]), static_cast<unsigned long long>(ee[5]),
                                 static_cast<unsigned long long>(ee[6]),
                                 static_cast<double>(ee[7]) / 1e9, static_cast<double>(ee[8]) / 1e9,
                                 static_cast<unsigned long long>(ee[9]));
                }
                s_lastReport = now;
                s_lastTick = currentTick;
                s_hostFrames = 0u;
                s_blackFrames = 0u;
                s_lastUnderruns = underruns;
                s_lastAudioDrops = audioDrops;
                s_lastPushed = pushed;
            }
        }
    }
    if (onlyStatistics) // FNR3-SHARE: the window shows the graphics chip's own picture
    {
        s_hasUploadedFrame = false;
        return;
    }
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    else if (s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLACK);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    if (s_perfLog && needsLatch && !s_scratch.empty() && width != 0u && height != 0u)
    {
        bool allBlack = true;
        const size_t rowBytes = static_cast<size_t>(width) * 4u;
        for (uint32_t y = 0; y < height && allBlack; ++y)
        {
            const uint8_t *row = s_scratch.data() + static_cast<size_t>(y) * rowBytes;
            if (static_cast<size_t>(y) * rowBytes + rowBytes > s_scratch.size())
                break;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                {
                    allBlack = false;
                    break;
                }
            }
        }
        if (allBlack)
        {
            ++s_blackFrames;
            s_lastBlackTick = currentTick;
            s_lastBlackDisplayFbp = displayFbp;
            s_lastBlackSourceFbp = sourceFbp;
        }
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    {
        // Optional frame dump for unattended test runs: set PS2X_FRAME_DUMP_DIR to a folder and
        // (optionally) PS2X_FRAME_DUMP_EVERY to a vblank count. Saves the game picture as BMP.
        static const char *s_dumpDir = std::getenv("PS2X_FRAME_DUMP_DIR");
        static const uint64_t s_dumpEvery = []() -> uint64_t
        {
            const char *value = std::getenv("PS2X_FRAME_DUMP_EVERY");
            const long parsed = value ? std::atol(value) : 0L;
            return parsed > 0L ? static_cast<uint64_t>(parsed) : 300u;
        }();
        static uint64_t s_nextDumpTick = 0u;
        const bool fnr3ShotNow = g_fnr3ShotRequest.exchange(false);
        if (s_dumpDir && *s_dumpDir && width != 0u && height != 0u && (currentTick >= s_nextDumpTick || fnr3ShotNow))
        {
            if (!fnr3ShotNow)
                s_nextDumpTick = currentTick + s_dumpEvery;
            const uint32_t dumpWidth = std::min<uint32_t>(width, static_cast<uint32_t>(FB_WIDTH));
            const uint32_t dumpHeight = std::min<uint32_t>(height, static_cast<uint32_t>(FB_HEIGHT));
            const uint32_t rowBytes = (dumpWidth * 3u + 3u) & ~3u;
            const uint32_t imageBytes = rowBytes * dumpHeight;
            std::vector<uint8_t> bmp(54u + imageBytes, 0u);
            const auto put32 = [&bmp](size_t offset, uint32_t value)
            {
                std::memcpy(bmp.data() + offset, &value, sizeof(value));
            };
            bmp[0] = 'B';
            bmp[1] = 'M';
            put32(2u, static_cast<uint32_t>(bmp.size()));
            put32(10u, 54u);
            put32(14u, 40u);
            put32(18u, dumpWidth);
            put32(22u, dumpHeight);
            bmp[26] = 1u;
            bmp[28] = 24u;
            put32(34u, imageBytes);
            for (uint32_t y = 0u; y < dumpHeight; ++y)
            {
                const uint8_t *src = s_uploadBuffer.data() + static_cast<size_t>(y) * static_cast<size_t>(FB_WIDTH) * 4u;
                uint8_t *dst = bmp.data() + 54u + static_cast<size_t>(dumpHeight - 1u - y) * rowBytes;
                for (uint32_t x = 0u; x < dumpWidth; ++x)
                {
                    dst[x * 3u + 0u] = src[x * 4u + 2u];
                    dst[x * 3u + 1u] = src[x * 4u + 1u];
                    dst[x * 3u + 2u] = src[x * 4u + 0u];
                }
            }
            char name[64];
            std::snprintf(name, sizeof(name), "shot_%06llu.bmp", static_cast<unsigned long long>(currentTick));
            std::ofstream out(std::filesystem::path(s_dumpDir) / name, std::ios::binary);
            if (out)
            {
                out.write(reinterpret_cast<const char *>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
            }
        }
    }

    UpdateTexture(tex, s_uploadBuffer.data());
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

PS2Runtime::PS2Runtime()
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = kCallbackStackFloor;
    m_asyncCallbackStackTop = kCallbackStackTop;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

int32_t PS2Runtime::findIopModuleByAddress(uint32_t iopAddress) const noexcept
{
    return m_iopSubsystem->findModuleByAddress(iopAddress);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

bool PS2IopTransport::sendCommandToIop(PS2Runtime *runtime,
                                       uint8_t *rdram,
                                       R5900Context *context,
                                       uint32_t commandId,
                                       const void *packet,
                                       uint32_t packetSize)
{
    if (!runtime || !runtime->m_iopSubsystem || !runtime->m_iopHost)
        return false;
    Fnr3ProfScope prof(g_profIopCmdNs, g_profIopCmdCalls);
    auto scope = runtime->m_iopHost->enterCall(context, rdram);
    return runtime->m_iopSubsystem->sendCommandToIop(commandId, packet, packetSize);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    Fnr3ProfScope prof(g_profIopRpcNs, g_profIopRpcCalls);
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    Fnr3ProfScope prof(g_profIopXferNs, g_profIopXferCalls);
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    static uint32_t s_profSample = 0u;
    if ((s_profSample & 0x1Fu) == 0u) // reading the clock takes about as long as an idle IOP: measure one of 32 calls
    {
        const auto start = std::chrono::steady_clock::now();
        m_iopSubsystem->runEeCycles(eeCycles);
        g_profIopRunNs.fetch_add(32u * static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
                                 std::memory_order_relaxed);
        g_profIopRunCalls.fetch_add(32u, std::memory_order_relaxed);
    }
    else
        m_iopSubsystem->runEeCycles(eeCycles);
    if ((++s_profSample & 0x3FFu) == 0u)
    {
        try
        {
            const ps2x::iop::DebugSnapshot snapshot = m_iopSubsystem->debugSnapshot();
            g_profIopInstr.store(snapshot.emulatorInstructions, std::memory_order_relaxed);
            g_profIopCycles.store(snapshot.emulatorCycles, std::memory_order_relaxed);
        }
        catch (...)
        {
        }
    }
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    { static uint32_t s_n = 0; Fnr3ProfScope profGif(g_fnr3ProfHost[4], g_fnr3ProfHost[5], s_n); m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     // FNR3-GFX: the game's registers belong to its own thread (D/T debug stops are not used there).
                                     static R5900Context s_fnr3Context{};
                                     R5900Context *cpuContext = fnr3gfx::onWorker() ? &s_fnr3Context : m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     fnr3TraceVu1("mscal", m_memory.getVU1Code(), m_memory.getVU1Data(), startPC, top, itop, m_memory.getRDRAM());
                                     static uint32_t s_n = 0; Fnr3ProfScope profVu1(g_fnr3ProfHost[0], g_fnr3ProfHost[1], s_n);
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     // FNR3-GFX: the game's registers belong to its own thread (D/T debug stops are not used there).
                                     static R5900Context s_fnr3Context{};
                                     R5900Context *cpuContext = fnr3gfx::onWorker() ? &s_fnr3Context : m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     fnr3TraceVu1("mscnt", m_memory.getVU1Code(), m_memory.getVU1Data(), 0xFFFFFFFFu, top, itop, m_memory.getRDRAM());
                                     static uint32_t s_n = 0; Fnr3ProfScope profVu1(g_fnr3ProfHost[0], g_fnr3ProfHost[1], s_n);
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
#if defined(__ANDROID__)
        InitWindow(0, 0, title); // FNR3-ANDROID: the whole screen
#else
        // FNR3-WINDOW: about four fifths of the screen, 16:9. F11 (or Alt+Enter) switches to the whole screen and back.
        // FNR3-EVEN: the window goes with the screen's own clock. (Before it had a timer of its own, a third clock.) PS2X_VSYNC=0: as before.
        const char *vsync = std::getenv("PS2X_VSYNC");
        SetConfigFlags(FLAG_WINDOW_RESIZABLE | (vsync && vsync[0] == '0' ? 0u : static_cast<unsigned>(FLAG_VSYNC_HINT)));
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
        SetExitKey(KEY_NULL); // Esc is a button of the game (Circle); it used to close the game as well
        {
            const int monitor = GetCurrentMonitor();
            const int monitorWidth = GetMonitorWidth(monitor), monitorHeight = GetMonitorHeight(monitor);
            if (monitorWidth > 800 && monitorHeight > 600)
            {
                const int width = std::min(monitorWidth * 4 / 5, monitorHeight * 4 / 5 * 16 / 9);
                SetWindowSize(width, width * 9 / 16);
                const Vector2 corner = GetMonitorPosition(monitor);
                SetWindowPosition(static_cast<int>(corner.x) + (monitorWidth - width) / 2, static_cast<int>(corner.y) + (monitorHeight - width * 9 / 16) / 2);
            }
            SetWindowMinSize(480, 270);
        }
#endif
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
#endif
        // FNR3-EVEN: only a brake for a window that nobody waits for (minimised). Exactly 60 made it wait beside the screen's clock as well,
        // and then it missed a refresh now and then.
#if defined(PLATFORM_VITA)
        SetTargetFPS(60);
#elif defined(__ANDROID__)
        SetTargetFPS(66);
#else
        {
            const char *noVsync = std::getenv("PS2X_VSYNC");
            const int hz = std::max(60, GetMonitorRefreshRate(GetCurrentMonitor()));
            SetTargetFPS(noVsync && noVsync[0] == '0' ? 60 : hz + hz / 10);
            std::fprintf(stderr, "[fnr3:even] the screen refreshes %d times a second\n", hz);
        }
#endif
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        m_asyncCallbackStackFloor = kCallbackStackFloor;
        m_asyncCallbackStackTop = kCallbackStackTop;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

namespace
{
    // ---- Fallback interpreter for guest code outside the recompiled function table ----
    // Some games load small routines from data files into their heap and relocate them at
    // run time (Fight Night Round 3's AEMS sound banks, *.ABK, are full of them). Static
    // recompilation never sees that code. Those routines are short, straight-line integer
    // code that mostly calls back into the main executable, so the runtime runs them here
    // one instruction at a time. All state lives in the guest context, so a run can stop at
    // any call and be resumed later by dispatching on ctx->pc, like recompiled functions.
    constexpr uint32_t kInterpRamEnd = 0x02000000u;

    inline uint32_t interpFetch(const uint8_t *rdram, uint32_t pc)
    {
        uint32_t word = 0u;
        std::memcpy(&word, rdram + (pc & 0x01FFFFFFu), sizeof(word));
        return word;
    }

    bool interpSupported(uint32_t w)
    {
        switch (w >> 26)
        {
        case 0x00:
            switch (w & 0x3Fu)
            {
            case 0x00: // sll / nop
            case 0x02: // srl
            case 0x03: // sra
            case 0x08: // jr
            case 0x09: // jalr
            case 0x18: // mult
            case 0x21: // addu
            case 0x23: // subu
            case 0x24: // and
            case 0x25: // or
            case 0x26: // xor
            case 0x27: // nor
            case 0x2A: // slt
            case 0x2B: // sltu
            case 0x2D: // daddu / move
            case 0x2F: // dsubu
                return true;
            default:
                return false;
            }
        case 0x02: // j
        case 0x03: // jal
        case 0x04: // beq
        case 0x05: // bne
        case 0x09: // addiu
        case 0x0A: // slti
        case 0x0B: // sltiu
        case 0x0C: // andi
        case 0x0D: // ori
        case 0x0E: // xori
        case 0x0F: // lui
        case 0x19: // daddiu
        case 0x1E: // lq
        case 0x1F: // sq
        case 0x20: // lb
        case 0x21: // lh
        case 0x23: // lw
        case 0x24: // lbu
        case 0x25: // lhu
        case 0x28: // sb
        case 0x29: // sh
        case 0x2B: // sw
        case 0x37: // ld
        case 0x3F: // sd
            return true;
        default:
            return false;
        }
    }

    bool interpCandidate(const uint8_t *rdram, uint32_t address, uint32_t floorAddress)
    {
        if (!rdram || (address & 3u) != 0u || address < floorAddress || address >= kInterpRamEnd - 8u)
        {
            return false;
        }
        const uint32_t word = interpFetch(rdram, address);
        return word != 0u && interpSupported(word);
    }

    // Executes one non-branching instruction. Returns false for anything else.
    bool interpExec(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t w)
    {
        const uint32_t op = w >> 26;
        const int rs = static_cast<int>((w >> 21) & 31u);
        const int rt = static_cast<int>((w >> 16) & 31u);
        const int rd = static_cast<int>((w >> 11) & 31u);
        const uint32_t sa = (w >> 6) & 31u;
        const uint32_t immU = w & 0xFFFFu;
        const int32_t immS = static_cast<int32_t>(static_cast<int16_t>(w & 0xFFFFu));
        const uint32_t ea = ADD32(GPR_U32(ctx, rs), static_cast<uint32_t>(immS));

        switch (op)
        {
        case 0x00:
            switch (w & 0x3Fu)
            {
            case 0x00:
                SET_GPR_S32(ctx, rd, static_cast<int32_t>(GPR_U32(ctx, rt) << sa));
                return true;
            case 0x02:
                SET_GPR_S32(ctx, rd, static_cast<int32_t>(GPR_U32(ctx, rt) >> sa));
                return true;
            case 0x03:
                SET_GPR_S32(ctx, rd, static_cast<int32_t>(GPR_S32(ctx, rt) >> sa));
                return true;
            case 0x18:
            {
                const int64_t product = static_cast<int64_t>(GPR_S32(ctx, rs)) * static_cast<int64_t>(GPR_S32(ctx, rt));
                ctx->lo = Ps2SignExt32ToU64(static_cast<uint32_t>(product));
                ctx->hi = Ps2SignExt32ToU64(static_cast<uint32_t>(product >> 32));
                SET_GPR_S32(ctx, rd, static_cast<int32_t>(product));
                return true;
            }
            case 0x21:
                SET_GPR_S32(ctx, rd, static_cast<int32_t>(ADD32(GPR_U32(ctx, rs), GPR_U32(ctx, rt))));
                return true;
            case 0x23:
                SET_GPR_S32(ctx, rd, static_cast<int32_t>(GPR_U32(ctx, rs) - GPR_U32(ctx, rt)));
                return true;
            case 0x24:
                SET_GPR_U64(ctx, rd, GPR_U64(ctx, rs) & GPR_U64(ctx, rt));
                return true;
            case 0x25:
                SET_GPR_U64(ctx, rd, GPR_U64(ctx, rs) | GPR_U64(ctx, rt));
                return true;
            case 0x26:
                SET_GPR_U64(ctx, rd, GPR_U64(ctx, rs) ^ GPR_U64(ctx, rt));
                return true;
            case 0x27:
                SET_GPR_U64(ctx, rd, ~(GPR_U64(ctx, rs) | GPR_U64(ctx, rt)));
                return true;
            case 0x2A:
                SET_GPR_U64(ctx, rd, (GPR_S64(ctx, rs) < GPR_S64(ctx, rt)) ? 1ull : 0ull);
                return true;
            case 0x2B:
                SET_GPR_U64(ctx, rd, (GPR_U64(ctx, rs) < GPR_U64(ctx, rt)) ? 1ull : 0ull);
                return true;
            case 0x2D:
                SET_GPR_U64(ctx, rd, GPR_U64(ctx, rs) + GPR_U64(ctx, rt));
                return true;
            case 0x2F:
                SET_GPR_U64(ctx, rd, GPR_U64(ctx, rs) - GPR_U64(ctx, rt));
                return true;
            default:
                return false;
            }
        case 0x09:
            SET_GPR_S32(ctx, rt, static_cast<int32_t>(ea));
            return true;
        case 0x0A:
            SET_GPR_U64(ctx, rt, (GPR_S64(ctx, rs) < static_cast<int64_t>(immS)) ? 1ull : 0ull);
            return true;
        case 0x0B:
            SET_GPR_U64(ctx, rt, (GPR_U64(ctx, rs) < static_cast<uint64_t>(static_cast<int64_t>(immS))) ? 1ull : 0ull);
            return true;
        case 0x0C:
            SET_GPR_U64(ctx, rt, GPR_U64(ctx, rs) & static_cast<uint64_t>(immU));
            return true;
        case 0x0D:
            SET_GPR_U64(ctx, rt, GPR_U64(ctx, rs) | static_cast<uint64_t>(immU));
            return true;
        case 0x0E:
            SET_GPR_U64(ctx, rt, GPR_U64(ctx, rs) ^ static_cast<uint64_t>(immU));
            return true;
        case 0x0F:
            SET_GPR_S32(ctx, rt, static_cast<int32_t>(immU << 16));
            return true;
        case 0x19:
            SET_GPR_U64(ctx, rt, GPR_U64(ctx, rs) + static_cast<uint64_t>(static_cast<int64_t>(immS)));
            return true;
        case 0x1E:
            SET_GPR_VEC(ctx, rt, READ128(ea & ~15u));
            return true;
        case 0x1F:
            WRITE128(ea & ~15u, GPR_VEC(ctx, rt));
            return true;
        case 0x20:
            SET_GPR_S32(ctx, rt, static_cast<int32_t>(static_cast<int8_t>(READ8(ea))));
            return true;
        case 0x21:
            SET_GPR_S32(ctx, rt, static_cast<int32_t>(static_cast<int16_t>(READ16(ea))));
            return true;
        case 0x23:
            SET_GPR_S32(ctx, rt, static_cast<int32_t>(READ32(ea)));
            return true;
        case 0x24:
            SET_GPR_U64(ctx, rt, static_cast<uint64_t>(static_cast<uint8_t>(READ8(ea))));
            return true;
        case 0x25:
            SET_GPR_U64(ctx, rt, static_cast<uint64_t>(static_cast<uint16_t>(READ16(ea))));
            return true;
        case 0x28:
            WRITE8(ea, static_cast<uint8_t>(GPR_U32(ctx, rt)));
            return true;
        case 0x29:
            WRITE16(ea, static_cast<uint16_t>(GPR_U32(ctx, rt)));
            return true;
        case 0x2B:
            WRITE32(ea, GPR_U32(ctx, rt));
            return true;
        case 0x37:
            SET_GPR_U64(ctx, rt, READ64(ea));
            return true;
        case 0x3F:
            WRITE64(ea, GPR_U64(ctx, rt));
            return true;
        default:
            return false;
        }
    }

    void interpretGuestCode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static std::atomic<uint32_t> s_runLogs{0u};
        static std::atomic<uint32_t> s_failLogs{0u};
        uint32_t pc = ctx->pc;
        if (s_runLogs.fetch_add(1u, std::memory_order_relaxed) < 24u)
        {
            std::cerr << "[ee-interp] run pc=0x" << std::hex << pc
                      << " ra=0x" << GPR_U32(ctx, 31)
                      << " a0=0x" << GPR_U32(ctx, 4) << std::dec << std::endl;
        }

        uint32_t nopRun = 0u;
        for (uint32_t steps = 0u; steps < 100000u; ++steps)
        {
            if ((pc & 3u) != 0u || pc < g_ps2RecompiledFunctionTableEnd || pc >= kInterpRamEnd - 8u)
            {
                break;
            }

            const uint32_t w = interpFetch(rdram, pc);
            const uint32_t op = w >> 26;
            const uint32_t funct = w & 0x3Fu;
            const int rs = static_cast<int>((w >> 21) & 31u);
            const int rt = static_cast<int>((w >> 16) & 31u);
            const int rd = static_cast<int>((w >> 11) & 31u);
            ctx->pc = pc;

            bool isControl = false;
            bool isCall = false;
            bool isRegisterJump = false;
            bool taken = true;
            uint32_t target = 0u;
            if (op == 0u && funct == 0x08u) // jr
            {
                isControl = true;
                isRegisterJump = true;
                target = GPR_U32(ctx, rs);
            }
            else if (op == 0u && funct == 0x09u) // jalr
            {
                isControl = true;
                isCall = true;
                isRegisterJump = true;
                target = GPR_U32(ctx, rs);
                SET_GPR_U32(ctx, rd, pc + 8u);
            }
            else if (op == 0x02u || op == 0x03u) // j / jal
            {
                isControl = true;
                isCall = (op == 0x03u);
                target = ((pc + 4u) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
                if (isCall)
                {
                    SET_GPR_U32(ctx, 31, pc + 8u);
                }
            }
            else if (op == 0x04u || op == 0x05u) // beq / bne
            {
                isControl = true;
                const bool equal = GPR_U64(ctx, rs) == GPR_U64(ctx, rt);
                taken = (op == 0x04u) ? equal : !equal;
                const int32_t offset = static_cast<int32_t>(static_cast<int16_t>(w & 0xFFFFu)) * 4;
                target = pc + 4u + static_cast<uint32_t>(offset);
            }

            if (!isControl)
            {
                if (!interpExec(rdram, ctx, runtime, w))
                {
                    break;
                }
                if (w == 0u)
                {
                    if (++nopRun > 64u)
                    {
                        break;
                    }
                }
                else
                {
                    nopRun = 0u;
                }
                pc += 4u;
                continue;
            }

            // Delay slot.
            const uint32_t delayWord = interpFetch(rdram, pc + 4u);
            ctx->pc = pc + 4u;
            ctx->in_delay_slot = true;
            ctx->branch_pc = pc;
            const bool delayOk = interpExec(rdram, ctx, runtime, delayWord);
            ctx->in_delay_slot = false;
            if (!delayOk)
            {
                pc += 4u;
                break;
            }
            nopRun = 0u;

            if (!taken)
            {
                pc += 8u;
                continue;
            }

            if (isCall)
            {
                const PS2Runtime::GuestBranchKind kind = isRegisterJump
                                                             ? PS2Runtime::GuestBranchKind::IndirectCall
                                                             : PS2Runtime::GuestBranchKind::DirectCall;
                if (!runtime->dispatchGuestBranch(rdram, ctx, target, pc, pc + 8u, kind, "interpreter call"))
                {
                    return; // the callee yielded or went elsewhere; the dispatcher resumes from ctx->pc
                }
                pc += 8u;
                continue;
            }

            if (!isRegisterJump && target > pc && target >= g_ps2RecompiledFunctionTableEnd)
            {
                pc = target; // forward branch inside interpreted code
                continue;
            }

            ctx->pc = target; // return, tail jump or backward branch: hand back to the dispatcher
            return;
        }

        // Unsupported instruction, runaway padding or step budget: stop here. The dispatcher
        // reports the address as a missing target unless it is resumable.
        ctx->pc = pc;
        if (s_failLogs.fetch_add(1u, std::memory_order_relaxed) < 16u)
        {
            std::cerr << "[ee-interp] stopped at pc=0x" << std::hex << pc
                      << " word=0x" << ((pc < kInterpRamEnd - 4u) ? interpFetch(rdram, pc) : 0u)
                      << std::dec << std::endl;
        }
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr)
    {
        return true;
    }
    // Code the game loaded into its heap at run time is run by the fallback interpreter.
    const uint32_t floorAddress = std::max(g_ps2RecompiledFunctionTableEnd, m_guestHeapBase);
    return interpCandidate(const_cast<PS2Memory &>(m_memory).getRDRAM(), address, floorAddress);
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    if (hasFunction(address))
    {
        return &interpretGuestCode;
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReports.store(0u, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    std::cerr << "[fnr3:missing]" << " targetPc=0x" << std::hex << targetPc << std::dec << " sourcePc=0x" << std::hex << sourcePc << std::dec << std::endl; // FNR3-LOG
    // FNR3-CRASH: on the first missing target, save EE RAM and every GPR so the stack can be walked offline.
    {
        static std::atomic<bool> s_crashDumped{false};
        const char *crashDir = std::getenv("PS2X_FNR3_CRASH_DIR");
        if (crashDir && crashDir[0] && rdram && !s_crashDumped.exchange(true))
        {
            const std::string dir(crashDir);
            if (FILE *f = std::fopen((dir + "/crash_eeram.bin").c_str(), "wb"))
            {
                std::fwrite(rdram, 1, PS2_RAM_SIZE, f);
                std::fclose(f);
            }
            if (FILE *f = std::fopen((dir + "/crash_regs.txt").c_str(), "w"))
            {
                std::fprintf(f, "pc=%08x target=%08x source=%08x\n", ctx->pc, targetPc, sourcePc);
                for (int i = 0; i < 32; ++i)
                {
                    alignas(16) uint32_t w[4];
                    std::memcpy(w, &ctx->r[i], sizeof(w));
                    std::fprintf(f, "r%d=%08x %08x %08x %08x\n", i, w[0], w[1], w[2], w[3]);
                }
                std::fprintf(f, "hi=%llx lo=%llx\n", (unsigned long long)ctx->hi, (unsigned long long)ctx->lo);
                std::fclose(f);
            }
            std::cerr << "[fnr3:crash] dumped EE RAM and registers to " << dir << std::endl;
        }
    }
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    // One line per distinct failure is what a play log needs; a game that keeps hitting missing
    // targets after the first would otherwise hide every later one, so report the first few.
    constexpr uint32_t kMaxMissingFunctionReports = 16u;
    const uint32_t reportIndex = m_missingFunctionReports.fetch_add(1u, std::memory_order_acq_rel);
    const bool firstReport = reportIndex < kMaxMissingFunctionReports;
    const bool breakOnce = reportIndex == 0u;

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (breakOnce && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

// FNR3-UNWIND: counts EE checkpoints that make generated code return early ("unwind") so the
// scheduler can switch threads or service events. The scheduler runs all guest threads on one host
// thread, so one counter is enough.
static uint64_t g_fnr3UnwindSerial = 0u;

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        ++g_fnr3UnwindSerial;
        return false;
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    if (!hasFunction(targetPc))
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    RecompiledFunction targetFn = lookupFunction(targetPc);
    const uint32_t entryPc = ctx->pc;
    const uint64_t unwindSerial = g_fnr3UnwindSerial;
    targetFn(rdram, ctx, this);

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    // FNR3-UNWIND: a callee that stopped at a checkpoint left ctx->pc at its resume point. That can
    // equal entryPc (a recursive call to the same function, or a loop at the function's first
    // instruction); treating it as "returned without setting pc" then skipped the rest of the call
    // and left its stack frames behind (FNR3 crashed in nested object destructors).
    if (g_fnr3UnwindSerial != unwindSerial && ctx->pc != fallthroughPc)
    {
        return false;
    }

    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    fnr3gfx::sync(); // FNR3-GFX: both VU units share the interpreter's tables
    Fnr3ProfScope profVu0(g_fnr3ProfHost[2], g_fnr3ProfHost[3]);
    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

extern std::atomic<bool> g_fnr3DmacCausesWaiting, g_fnr3Vif1CodesWaiting; // FNR3-QUIET: ps2_memory.cpp, ps2_vif1_interpreter.cpp
void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    // FNR3-QUIET: called for every access to a hardware register, and there is almost never something to do.
    if (!g_fnr3DmacCausesWaiting.load(std::memory_order_acquire) && !g_fnr3Vif1CodesWaiting.load(std::memory_order_acquire) &&
        !g_fnr3Vif1ResumeRequested.load(std::memory_order_acquire))
        return;
    if (fnr3gfx::onGame()) // FNR3-GFX
    {
        if (g_fnr3Vif1ResumeRequested.exchange(false))
            fnr3gfx::vif1Resume(m_memory);
    }
    else if (g_fnr3Vif1ResumeRequested.exchange(false) && fnr3Vif1IsStalled()) // FNR3-STALL
    { // FNR3-STALL
        std::vector<uint8_t> fnr3Data = fnr3Vif1TakeStash(); // FNR3-STALL
        { static uint32_t n = 0u; if (n < 200u) { ++n; std::cerr << "[fnr3:vif1] resume " << fnr3Data.size() << " bytes" << std::endl; } } // FNR3-STALL
        if (!fnr3Data.empty()) // FNR3-STALL
            m_memory.processVIF1Data(fnr3Data.data(), static_cast<uint32_t>(fnr3Data.size())); // FNR3-STALL
    } // FNR3-STALL
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        { static uint32_t n = 0u; if (n < 200u) { ++n; std::cerr << "[fnr3:dmac] dispatch cause=" << cause << std::endl; } } // FNR3-PATCH
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
    for (uint32_t fnr3Code : fnr3ConsumeVif1IrqCodes()) // FNR3-VIF1
    { // FNR3-VIF1
        { static uint32_t n = 0u; if (n < 200u) { ++n; std::cerr << "[fnr3:vif1] irq code=0x" << std::hex << fnr3Code << std::dec << std::endl; } } // FNR3-VIF1
        { // FNR3-VIF1
            std::lock_guard<std::mutex> lock(g_fnr3Vif1ServiceMutex); // FNR3-VIF1
            g_fnr3Vif1ServiceCodes.push_back(fnr3Code); // FNR3-VIF1
        } // FNR3-VIF1
        eeScheduler().dispatchIrq(false, 5u); // FNR3-VIF1
    } // FNR3-VIF1
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

void PS2Runtime::excludeAsyncCallbackStackRange(uint32_t base, uint32_t end)
{
    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    if (end <= m_asyncCallbackStackFloor || base >= m_asyncCallbackStackTop)
    {
        return;
    }
    if (base < m_asyncCallbackStackFloor)
    {
        std::cerr << "[runtime] stack range 0x" << std::hex << base << "-0x" << end
                  << " covers the async callback stack area starting at 0x" << m_asyncCallbackStackFloor
                  << std::dec << "; callbacks may corrupt it" << std::endl;
        return;
    }
    m_asyncCallbackStackTop = base & ~(kGuestHeapDefaultAlignment - 1u);
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (vaddr == 0x10003C80u) // FNR3-VIF1
    { // FNR3-VIF1
        std::lock_guard<std::mutex> lock(g_fnr3Vif1ServiceMutex); // FNR3-VIF1
        if (!g_fnr3Vif1ServiceCodes.empty()) // FNR3-VIF1
        { // FNR3-VIF1
            const uint32_t fnr3Code = g_fnr3Vif1ServiceCodes.front(); // FNR3-VIF1
            g_fnr3Vif1ServiceCodes.pop_front(); // FNR3-VIF1
            return fnr3Code; // FNR3-VIF1
        } // FNR3-VIF1
    } // FNR3-VIF1
    if (vaddr >= 0x10008000u && vaddr < 0x1000F000u) drainCompletedDmacHandlers(rdram); // FNR3-PATCH
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read128(vaddr & ~0xFu) /* FNR3-LQ */;
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    if (vaddr == 0x10003C10u && (value & 0x8u) != 0u) g_fnr3Vif1ResumeRequested = true; // FNR3-STALL
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr & ~0xFu, value) /* FNR3-LQ */;
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    const bool due = m_eeScheduler->checkpointDue(cycles);
    if (due)
    {
        ++g_fnr3UnwindSerial; // FNR3-UNWIND: generated code returns to the scheduler next
    }
    return due;
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);

    std::atomic<bool> gameThreadFinished{false};

    // FNR3-GL: PS2X_GS_GPU=1 draws on the graphics chip, in a hidden window's GL context on its own thread.
    bool fnr3Gpu = false;
    [[maybe_unused]] Fnr3GlThread *fnr3Shared = nullptr; // FNR3-SHARE
#if defined(__ANDROID__)
    fnr3android::startWorker("UI");
#endif
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (const char *gpu = std::getenv("PS2X_GS_GPU"); gpu && gpu[0] == '1')
    {
        glfwDefaultWindowHints();
        glfwWindowHint(0x00020004 /* GLFW_VISIBLE */, 0);
        glfwWindowHint(0x00022002 /* GLFW_CONTEXT_VERSION_MAJOR */, 3);
        glfwWindowHint(0x00022003 /* GLFW_CONTEXT_VERSION_MINOR */, 3);
        glfwWindowHint(0x00022008 /* GLFW_OPENGL_PROFILE */, 0x00032001 /* core */);
        glfwWindowHint(0x00022006 /* GLFW_OPENGL_FORWARD_COMPAT */, 1);
        // FNR3-SHARE: with the window's context as partner the window shows the pictures without copying them, in full size.
        const char *shareSetting = std::getenv("PS2X_GL_SHARE");
        const bool wantShare = !shareSetting || shareSetting[0] != '0';
        GLFWwindow *hidden = wantShare ? glfwCreateWindow(16, 16, "FNR3 GL", nullptr, glfwGetCurrentContext()) : nullptr;
        const bool shared = hidden != nullptr;
        if (!hidden)
            hidden = glfwCreateWindow(16, 16, "FNR3 GL", nullptr, nullptr);
        std::cerr << "[fnr3:gl] pictures shared with the window: " << (shared ? "yes" : "no") << std::endl;
        if (hidden)
        {
            auto backend = std::make_unique<Fnr3GlThread>([hidden](bool on) { glfwMakeContextCurrent(on ? hidden : nullptr); },
                                                          [](const char *name) { return reinterpret_cast<void *>(glfwGetProcAddress(name)); },
                                                          false, &m_memory.gs());
            if (backend->Ready())
            {
                backend->SetSharing(shared);
                if (shared)
                    fnr3Shared = backend.get();
                m_gs.setRasterBackend(std::move(backend));
                fnr3Gpu = true;
            }
        }
        std::cerr << "[fnr3:gl] graphics chip drawing " << (fnr3Gpu ? "ON" : "could not start, using the CPU") << std::endl;
        glfwDefaultWindowHints();
    }
#elif defined(__ANDROID__)
    // FNR3-ANDROID: a context of its own on a tiny off-screen surface, so it goes on when the app loses the screen.
    if (const char *gpu = std::getenv("PS2X_GS_GPU"); gpu && gpu[0] == '1')
    {
        const EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        eglInitialize(display, nullptr, nullptr);
        const EGLint want[] = {EGL_RENDERABLE_TYPE, 0x0040 /* ES3 */, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
        const EGLint size[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
        const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        EGLConfig config{};
        EGLint found = 0;
        eglChooseConfig(display, want, &config, 1, &found);
        const EGLSurface surface = found > 0 ? eglCreatePbufferSurface(display, config, size) : EGL_NO_SURFACE;
        // FNR3-SHARE: with the window's context as partner the window can show the pictures without copying them.
        const char *shareSetting = std::getenv("PS2X_GL_SHARE");
        const bool wantShare = !shareSetting || shareSetting[0] != '0';
        EGLContext context = found > 0 && wantShare ? eglCreateContext(display, config, eglGetCurrentContext(), version) : EGL_NO_CONTEXT;
        const bool shared = context != EGL_NO_CONTEXT;
        if (!shared && found > 0)
            context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
        std::cerr << "[fnr3:gl] pictures shared with the window: " << (shared ? "yes" : "no") << std::endl;
        if (surface != EGL_NO_SURFACE && context != EGL_NO_CONTEXT)
        {
            auto backend = std::make_unique<Fnr3GlThread>(
                [=](bool on)
                {
                    eglBindAPI(EGL_OPENGL_ES_API);
                    if (!eglMakeCurrent(display, on ? surface : EGL_NO_SURFACE, on ? surface : EGL_NO_SURFACE, on ? context : EGL_NO_CONTEXT))
                        std::fprintf(stderr, "[fnr3:gl] eglMakeCurrent failed: %x\n", eglGetError());
                },
                [](const char *name)
                {
                    static void *s_library = dlopen("libGLESv3.so", RTLD_NOW);
                    void *f = s_library ? dlsym(s_library, name) : nullptr;
                    return f ? f : reinterpret_cast<void *>(eglGetProcAddress(name));
                },
                true, &m_memory.gs());
            if (backend->Ready())
            {
                backend->SetSharing(shared);
                if (shared)
                    fnr3Shared = backend.get();
                m_gs.setRasterBackend(std::move(backend));
                fnr3Gpu = true;
            }
        }
        std::cerr << "[fnr3:gl] graphics chip drawing " << (fnr3Gpu ? "ON" : "could not start, using the CPU") << " (egl " << std::hex << eglGetError() << std::dec << ")" << std::endl;
    }
#endif

    // Rasterize on a GS thread so the EE keeps running while primitives are drawn; PS2X_GS_ASYNC=0 keeps
    // drawing on the game thread.
    {
        const char *asyncSetting = std::getenv("PS2X_GS_ASYNC");
        if (!fnr3Gpu && (!asyncSetting || asyncSetting[0] != '0'))
        {
            auto backend = std::make_unique<GSCpuBackend>();
            backend->SetAsync(true);
            backend->SetDisplayRegisters(&m_memory.gs());
            m_gs.setRasterBackend(std::move(backend));
        }
    }

    fnr3gfx::start(&m_memory.gs()); // FNR3-GFX
#if defined(__ANDROID__)
    // FNR3-ANDROID: threads get only 1 MB of stack there; the converted code may need more.
    struct Fnr3BigThread
    {
        std::function<void()> body;
        pthread_t id{};
        bool running = false;
        explicit Fnr3BigThread(std::function<void()> f) : body(std::move(f))
        {
            pthread_attr_t attributes;
            pthread_attr_init(&attributes);
            pthread_attr_setstacksize(&attributes, 32u << 20);
            running = pthread_create(&id, &attributes, [](void *self) -> void *
                                     { static_cast<Fnr3BigThread *>(self)->body(); return nullptr; }, this) == 0;
            pthread_attr_destroy(&attributes);
        }
        bool joinable() const { return running; }
        void join()
        {
            pthread_join(id, nullptr);
            running = false;
        }
    };
    Fnr3BigThread gameThread([&]()
#else
    std::thread gameThread([&]()
#endif
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
#if defined(__ANDROID__)
        fnr3android::startWorker("GAME");
#endif
        // FNR3-FPU: the PS2's EE FPU has no rounding modes: arithmetic and CVT.W.S always round toward zero.
        // The generated code converts with nearbyintf(), which follows the thread's rounding mode, so the
        // game thread runs in round-toward-zero like the console (PS2X_FPU_ROUND_NEAREST=1 restores the old
        // behaviour). Seen in FNR3 as (int)log2(511) giving 9 instead of 8, which halved every UI texture.
        if (!std::getenv("PS2X_FPU_ROUND_NEAREST"))
        {
            const int fnr3RoundResult = std::fesetround(FE_TOWARDZERO);
            volatile float fnr3Probe = 8.9972f;
            std::fprintf(stderr, "[fnr3:fpu] game thread rounding set toward zero: result=%d probe nearbyintf(8.9972)=%d\n",
                         fnr3RoundResult, static_cast<int>(nearbyintf(fnr3Probe)));
        }
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t tick = 0;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

                // FNR3-STALL: when nothing has been drawn for about 6 seconds, record what the guest
                // keeps dispatching (and a RAM snapshot once) so a hang can be diagnosed offline.
                {
                    static uint64_t s_lastGif = ~0ull;
                    static uint32_t s_sameGif = 0u;
                    static uint32_t s_stallReports = 0u;
                    s_sameGif = (curGif == s_lastGif) ? (s_sameGif + 1u) : 0u;
                    s_lastGif = curGif;
                    if (s_sameGif >= 3u && s_stallReports < 6u)
                    {
                        ++s_stallReports;
                        std::cerr << "[fnr3:stall] no drawing for " << s_sameGif << " ticks; recent dispatches: "
                                  << formatDispatchHistory() << std::endl;
                        const char *crashDir = std::getenv("PS2X_FNR3_CRASH_DIR");
                        if (s_stallReports == 1u && crashDir && crashDir[0])
                        {
                            if (FILE *sf = std::fopen((std::string(crashDir) + "/stall_eeram.bin").c_str(), "wb"))
                            {
                                std::fwrite(m_memory.getRDRAM(), 1, PS2_RAM_SIZE, sf);
                                std::fclose(sf);
                            }
                        }
                    }
                }

            }
        });
        // FNR3-RATE: PS2X_GAME_FPS=30 changes the rate once the title screen is there. The game's start-up waits forever
        // at 30, and a change during a fight upsets the round clock.
        {
            static bool s_wanted = []() { const char *rate = std::getenv("PS2X_GAME_FPS"); return rate && std::atoi(rate) == 30; }();
            if (s_wanted && m_eeScheduler->currentVSyncTick() >= 600u)
            {
                s_wanted = false;
                fnr3SetGameRate(m_memory.getRDRAM(), 30u);
            }
            // FNR3-FILM: the game draws films at half its own rate: 30 pictures of its usual 60, but only 15 of our 30. So it
            // gets its own rate back while a film plays.
            static bool s_film = false;
            if (!s_film ? g_fnr3Rate30.load(std::memory_order_relaxed) : true)
            {
                const uint64_t asked = g_fnr3FilmTick.load(std::memory_order_relaxed);
                const bool film = asked != 0u && m_eeScheduler->currentVSyncTick() < asked + 15u;
                if (film != s_film)
                {
                    s_film = film;
                    fnr3SetGameRate(m_memory.getRDRAM(), film ? 60u : 30u);
                }
            }
        }
        // FNR3-DEBUG: debug.txt in the remote folder: "seq N", then "poke <hex address> <hex value>", "pcs" (where the
        // game is) or "dump" (its 32 MB of memory to ram.bin). Works while the game does not read the controller.
        {
            static const char *s_dir = std::getenv("PS2X_FNR3_REMOTE_DIR");
            static uint32_t s_frame = 0, s_pcs = 0;
            static long long s_seq = -1;
            if (s_dir && s_dir[0] && ++s_frame % 30u == 0u)
            {
                if (std::ifstream f(std::string(s_dir) + "/debug.txt"); f)
                {
                    std::string line;
                    long long seq = -1;
                    if (std::getline(f, line) && std::sscanf(line.c_str(), "seq %lld", &seq) == 1 && seq > s_seq)
                    {
                        s_seq = seq;
                        while (std::getline(f, line))
                        {
                            unsigned address = 0, value = 0;
#if defined(__ANDROID__)
                            if (std::sscanf(line.c_str(), "arrange %u", &value) == 1) // tests without a finger on the screen
                                fnr3android::testArrange(value != 0u);
                            if (std::sscanf(line.c_str(), "controller %u", &value) == 1)
                                fnr3android::setController(value != 0u);
#endif
                            if (std::sscanf(line.c_str(), "poke %x %x", &address, &value) == 2 && address < PS2_RAM_SIZE - 3u)
                            {
                                uint32_t old = 0;
                                std::memcpy(&old, m_memory.getRDRAM() + address, 4);
                                std::memcpy(m_memory.getRDRAM() + address, &value, 4);
                                std::fprintf(stderr, "[fnr3:debug] poke %x: %x -> %x at vblank %llu\n", address, old, value,
                                             static_cast<unsigned long long>(m_eeScheduler->currentVSyncTick()));
                            }
                            else if (std::sscanf(line.c_str(), "rate %u", &value) == 1)
                                fnr3SetGameRate(m_memory.getRDRAM(), value);
                            else if (line.rfind("pcs", 0) == 0)
                                s_pcs = 40;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
                            else if (std::sscanf(line.c_str(), "prof %u", &value) == 1) // FNR3-PROF (PC test tool, ps2_vfs.cpp)
                                fnr3ProfStart(value, (std::string(s_dir) + "/prof.txt").c_str());
#endif
                            else if (line.rfind("dump", 0) == 0)
                            {
                                if (FILE *out = std::fopen((std::string(s_dir) + "/ram.bin").c_str(), "wb"))
                                {
                                    std::fwrite(m_memory.getRDRAM(), 1, PS2_RAM_SIZE, out);
                                    std::fclose(out);
                                    std::fprintf(stderr, "[fnr3:debug] memory saved\n");
                                }
                            }
                        }
                    }
                }
            }
            if (s_pcs != 0u && s_frame % 7u == 0u)
            {
                --s_pcs;
                std::cerr << "[fnr3:debug] " << formatDispatchHistory() << std::endl;
            }
        }
        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
#if !defined(PLATFORM_VITA)
        Texture2D shownTex = frameTex;
        // FNR3-EVEN: the time between two refreshes, smoothed
        static const auto s_loopStart = std::chrono::steady_clock::now();
        static double s_loopLast = 0.0, s_refresh = 1000.0 / 60.0;
        const double loopNow = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s_loopStart).count();
        if (const double took = loopNow - s_loopLast; took > 2.0 && took < s_refresh * 1.5 + 4.0)
            s_refresh += (took - s_refresh) * 0.05;
        s_loopLast = loopNow;
        const Fnr3GlBackend::SharedPicture shared = fnr3Shared ? fnr3Shared->AcquireShared(loopNow, s_refresh) : Fnr3GlBackend::SharedPicture{};
        UploadFrame(frameTex, this, presentWidth, presentHeight, shared.tex != 0u);
        fnr3PictureShown(shared.tex != 0u ? shared.serial : (1ull << 62) + g_fnr3PicturesDrawn.load(std::memory_order_relaxed));
        if (shared.tex) // FNR3-SHARE: the window's GPU work waits for the picture, this thread does not
        {
#if defined(__ANDROID__)
            static const auto s_waitSync = reinterpret_cast<void (*)(void *, unsigned int, uint64_t)>(eglGetProcAddress("glWaitSync"));
#else
            static const auto s_waitSync = reinterpret_cast<void (*)(void *, unsigned int, uint64_t)>(glfwGetProcAddress("glWaitSync"));
#endif
            if (s_waitSync && shared.ready)
                s_waitSync(shared.ready, 0u, 0xFFFFFFFFFFFFFFFFull);
            const float scale = fnr3PictureScale(); // FNR3-RES
            shownTex = Texture2D{shared.tex, static_cast<int>(640.0f * scale + 0.5f), static_cast<int>(512.0f * scale + 0.5f), 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            presentWidth = shared.w;
            presentHeight = shared.h;
            fnr3Smooth(shownTex, presentWidth, presentHeight, shared.serial);
        }
#else
        Texture2D &shownTex = frameTex;
        UploadFrame(frameTex, this, presentWidth, presentHeight);
#endif

        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        const float screenWidth = static_cast<float>(GetScreenWidth());
        const float screenHeight = static_cast<float>(GetScreenHeight());
        const float wide = fnr3Wide(m_memory.getRDRAM(), m_eeScheduler->currentVSyncTick());
#if defined(__ANDROID__) // FNR3-ANDROID: as on a TV; the touch controls are laid over it
        const float shape = wide > 0.0f ? wide : 4.0f / 3.0f;
#else
        const float shape = wide > 0.0f ? wide : srcWidth / srcHeight;
#endif
        const float dstHeight = std::min(screenHeight, screenWidth / shape);
        const float dstWidth = dstHeight * shape;
        Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
        Rectangle dstRect{
            (screenWidth - dstWidth) * 0.5f,
            (screenHeight - dstHeight) * 0.5f,
            dstWidth,
            dstHeight};
        // FNR3-FILM: the opening films fill the picture as well. The wide films (squeezed into 4:3, the game's Widescreen
        // option is on) are made larger until they are as wide as the screen, so a very wide screen cuts a little of their top
        // and bottom; one that has black bars loses those too. A logo on a plain ground keeps its shape, and the ground goes
        // on at its sides.
        float sides = 0.0f;
        if (wide > 1.34f && fnr3FilmOn(m_eeScheduler->currentVSyncTick()))
        {
            const int kind = g_fnr3FilmKind.load(std::memory_order_relaxed);
            const float trim = srcHeight * 2.0f / 448.0f; // the first line or two are dark
            srcRect.y = trim;
            srcRect.height = srcHeight - 2.0f * trim;
            if (kind == 1 || kind == 3)
            {
                srcRect.height = std::min(srcRect.height, srcHeight * (kind == 1 ? std::min(0.745f, (4.0f / 3.0f) / shape) : (16.0f / 9.0f) / shape));
                srcRect.y = (srcHeight - srcRect.height) * 0.5f;
            }
            else if (kind == 2)
            {
                dstRect.width = dstHeight * 4.0f / 3.0f;
                dstRect.x = (screenWidth - dstRect.width) * 0.5f;
                sides = (dstWidth - dstRect.width) * 0.5f;
            }
        }
        const auto drawPicture = [&](const Texture2D &tex)
        {
            if (sides > 0.0f)
            {
                const float in = srcWidth / 160.0f, one = srcWidth / 640.0f; // 4 pixels in: the very edge can be dark
                DrawTexturePro(tex, Rectangle{in, srcRect.y, one, srcRect.height}, Rectangle{dstRect.x - sides, dstRect.y, sides + 1.0f, dstRect.height}, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
                DrawTexturePro(tex, Rectangle{srcWidth - in - one, srcRect.y, one, srcRect.height}, Rectangle{dstRect.x + dstRect.width - 1.0f, dstRect.y, sides + 1.0f, dstRect.height}, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
                const Rectangle src{in, srcRect.y, srcWidth - 2.0f * in, srcRect.height};
                DrawTexturePro(tex, src, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
                return;
            }
            DrawTexturePro(tex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        };
#if !defined(PLATFORM_VITA)
        rlDrawRenderBatchActive(); // the picture's alpha means something else on a PS2: neither blend with it nor keep it
        rlDisableColorBlend();
        rlColorMask(true, true, true, false);
        drawPicture(shownTex);
        rlDrawRenderBatchActive();
        rlColorMask(true, true, true, true);
        rlEnableColorBlend();
#else
        drawPicture(shownTex);
#endif
#if !defined(__ANDROID__) && !defined(PLATFORM_VITA)
        // FNR3-PACE: the counter of the phone, in the corner of the window. F2 hides it. (White fine, yellow and red: fewer than chosen.)
        {
            static bool s_fps = true;
            if (IsKeyPressed(KEY_F2))
                s_fps = !s_fps;
            if (s_fps)
            {
                static const int s_wanted = []() { const char *e = std::getenv("PS2X_GAME_FPS"); return e && std::atoi(e) == 30 ? 30 : 60; }();
                const int fps = fnr3ShownFps();
                const bool judge = !g_fnr3Scene.load(std::memory_order_relaxed) && !fnr3FilmOn(m_eeScheduler->currentVSyncTick());
                const Color ink = judge && fps * 10 < s_wanted * 7 ? Color{255, 90, 80, 230} : judge && fps * 100 < s_wanted * 92 ? Color{255, 205, 70, 230} : Color{255, 255, 255, 190};
                char text[24];
                std::snprintf(text, sizeof(text), "%d FPS", fps);
                const int size = std::max(16, static_cast<int>(screenHeight * 0.026f)), x = static_cast<int>(screenWidth * 0.012f), y = static_cast<int>(screenHeight * 0.015f);
                DrawText(text, x + 1, y + 1, size, Color{0, 0, 0, 170});
                DrawText(text, x, y, size, ink);
            }
        }
#endif
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        // FNR3-SHARE: the picture is only on the graphics chip, so a "shot" is what the window shows.
        static const char *const s_shots = std::getenv("PS2X_FRAME_DUMP_DIR");
        // FNR3-HIT: PS2X_HIT_SHOTS=n saves the picture of the first n loud hits.
        {
            static int s_hitShots = []() { const char *e = std::getenv("PS2X_HIT_SHOTS"); return e ? std::atoi(e) : 0; }();
            static uint32_t s_hitsSeen = 0u;
            const uint32_t hits = s_hitShots > 0 ? g_fnr3Hits.load(std::memory_order_relaxed) : 0u;
            if (hits != s_hitsSeen)
            {
                s_hitsSeen = hits;
                --s_hitShots;
                g_fnr3ShotRequest.store(true);
                std::fprintf(stderr, "[fnr3:hit] picture at vblank %llu\n", static_cast<unsigned long long>(m_eeScheduler->currentVSyncTick()));
            }
        }
        if (shared.tex && s_shots && s_shots[0] && g_fnr3ShotRequest.exchange(false))
        {
            rlDrawRenderBatchActive();
            const int w = GetRenderWidth(), h = GetRenderHeight();
            if (unsigned char *pixels = rlReadScreenPixels(w, h))
            {
                const uint32_t line = (static_cast<uint32_t>(w) * 3u + 3u) & ~3u, bytes = line * static_cast<uint32_t>(h);
                std::vector<uint8_t> bmp(54u + bytes, 0u);
                const auto put32 = [&bmp](size_t at, uint32_t value) { std::memcpy(bmp.data() + at, &value, 4); };
                bmp[0] = 'B';
                bmp[1] = 'M';
                put32(2u, static_cast<uint32_t>(bmp.size()));
                put32(10u, 54u);
                put32(14u, 40u);
                put32(18u, static_cast<uint32_t>(w));
                put32(22u, static_cast<uint32_t>(h));
                bmp[26] = 1u;
                bmp[28] = 24u;
                put32(34u, bytes);
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x)
                    {
                        const uint8_t *from = pixels + (static_cast<size_t>(y) * w + x) * 4u;
                        uint8_t *to = bmp.data() + 54u + static_cast<size_t>(h - 1 - y) * line + static_cast<size_t>(x) * 3u;
                        to[0] = from[2];
                        to[1] = from[1];
                        to[2] = from[0];
                    }
                RL_FREE(pixels);
                char name[64];
                std::snprintf(name, sizeof(name), "shot_%06llu.bmp", static_cast<unsigned long long>(m_eeScheduler->currentVSyncTick()));
                std::ofstream out(std::filesystem::path(s_shots) / name, std::ios::binary);
                out.write(reinterpret_cast<const char *>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
            }
        }
        if (IsKeyPressed(KEY_F11) || (IsKeyPressed(KEY_ENTER) && (IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT))))
            ToggleBorderlessWindowed();
#endif
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
#if defined(__ANDROID__)
        fnr3TitlePicture(m_eeScheduler->currentVSyncTick(), dstRect);
        if (const uint8_t *ram = m_memory.getRDRAM())
        {
            uint32_t built = 0, menus = 0;
            std::memcpy(&built, ram + 0x66390Cu, 4);
            std::memcpy(&menus, ram + 0x665248u, 4);
            g_fnr3Menu.store((built & 2u) == 0u || menus != 0u, std::memory_order_relaxed);
        }
        fnr3android::touchFrame(m_eeScheduler->currentVSyncTick()); // FNR3-ANDROID
#endif
        // FNR3-PAGES: which of the game's own marks are set, when they change (to know its pages apart)
        if (static const bool s_pages = std::getenv("PS2X_PAGE_LOG") != nullptr; s_pages && m_memory.getRDRAM())
        {
            static uint32_t s_last = ~0u;
            uint32_t built = 0, menus = 0;
            std::memcpy(&built, m_memory.getRDRAM() + 0x66390Cu, 4);
            std::memcpy(&menus, m_memory.getRDRAM() + 0x665248u, 4);
            const uint32_t marks = (built & 15u) | (menus != 0u ? 16u : 0u) | (g_fnr3Scene.load() ? 32u : 0u);
            if (marks != std::exchange(s_last, marks))
                std::fprintf(stderr, "[fnr3:pages] vblank %llu built %x menus %x scene %d\n", static_cast<unsigned long long>(m_eeScheduler->currentVSyncTick()), built, menus, g_fnr3Scene.load() ? 1 : 0);
        }
        fnr3RumbleFrame();
        EndDrawing();

        if (IsKeyPressed(KEY_F10) && !g_fnr3Rate30.load()) // FNR3-FPS: 30 / 60 pictures per second
        {
            const int fps = g_fnr3Fps.load() == 30 ? 60 : 30;
            g_fnr3Fps.store(fps);
            std::fprintf(stderr, "[fnr3:fps] setting is now %d pictures per second\n", fps);
        }

        if (IsKeyPressed(KEY_F9)) // FNR3-TRACE: record the next few frames for offline replay
        {
            g_fnr3TraceHotkeyRequest.store(true);
            g_fnr3ShotRequest.store(true);
            std::fprintf(stderr, "[fnr3:trace] F9 pressed\n");
        }

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
        fnr3gfx::stop(); // FNR3-GFX
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    UnloadTexture(frameTex);
    CloseWindow();

    RUNTIME_LOG("[run] exiting loop");
}
