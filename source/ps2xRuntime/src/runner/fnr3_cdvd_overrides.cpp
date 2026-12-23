// FNR3-CDVD  Fight Night Round 3 (SLUS_213.83) - disc library bindings
//
// The game's disc library (libcdvd) is built into the ELF without names, so
// PS2Recomp could not swap in its own ready-made disc functions. The game's
// copies try to talk to the BIOS disc service (SIF RPC 0x80000592..0x8000059C),
// which does not exist here, and loop forever. This file tells the runtime
// which address is which disc function.
//
// Addresses were identified from the game code (debug strings and the RPC
// command numbers each function sends).

#include "game_overrides.h"
#include "ps2_runtime.h"
#include "runtime/ps2_memory.h"
#include "runtime/ee_scheduler.h"
#include "ps2_runtime_macros.h"
#include "ps2_stubs.h"
#include "../lib/fnr3_disc.h" // FNR3-DISC

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>
#include <iterator>
#include <unordered_map>

namespace
{
    void fnr3WriteU32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        if (!addr)
            return;
        const uint32_t off = addr & 0x1FFFFFFFu;
        if (off + 4u > PS2_RAM_SIZE)
            return;
        std::memcpy(rdram + off, &value, sizeof(value));
    }

    // 0x5bbb70: S-command 0x27, two outputs (*a0, *a1). Looks like
    // sceCdReadDvdDualInfo(int *on_dual, u32 *layer1_start). Report a
    // single-layer disc and success.
    void fnr3CdReadDvdDualInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        fnr3WriteU32(rdram, getRegU32(ctx, 4), 0u);
        fnr3WriteU32(rdram, getRegU32(ctx, 5), 0u);
        setReturnS32(ctx, 1);
    }

    // Safety net for the library's internal "connect to S/N command service"
    // helpers: report failure instead of looping forever, so any disc
    // function we did not bind returns an error rather than hanging.
    void fnr3CdCheckCmdFail(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        static int reported = 0;
        if (reported < 20)
        {
            ++reported;
            std::cerr << "[fnr3:cdvd] unbound disc command blocked, caller ra=0x" << std::hex
                      << getRegU32(ctx, 31) << " cmd=" << std::dec << getRegU32(ctx, 4) << std::endl;
        }
        setReturnS32(ctx, 0);
    }


    // The game's own file system reads raw disc sectors (starting at the
    // ISO9660 volume descriptor, sector 16). Those can only come from a disc
    // image, so point the runtime at the user's .iso.
    // Order: environment variable FNR3_ISO, then the largest .iso (100 MB+) next to
    // the ELF or one folder up.
    void fnr3ConfigureCdImage()
    {
        namespace fs = std::filesystem;
        PS2Runtime::IoPaths paths = PS2Runtime::getIoPaths();
        fs::path chosen;

        // FNR3-DISC: Android hands over the file the player picked as a descriptor.
        const char *discFd = std::getenv("PS2X_DISC_FD");
        if (discFd && discFd[0])
        {
            const fs::path image = paths.elfDirectory / "disc.iso";
            const std::string problem = fnr3disc::open(image, std::atoi(discFd));
            if (problem.empty())
            {
                paths.cdImage = paths.cdRoot = image;
                PS2Runtime::setIoPaths(paths);
                std::cerr << "[fnr3:cdvd] reading everything from the chosen disc image" << std::endl;
                return;
            }
            std::cerr << "[fnr3:cdvd] the chosen file does not work: " << problem << std::endl;
        }

        if (const char *env = std::getenv("FNR3_ISO"); env && env[0])
        {
            std::error_code ec;
            if (fs::is_regular_file(env, ec))
                chosen = env;
            else
                std::cerr << "[fnr3:cdvd] FNR3_ISO is set but not a file: " << env << std::endl;
        }

        if (chosen.empty())
        {
            std::vector<fs::path> dirs;
            if (!paths.elfDirectory.empty())
            {
                dirs.push_back(paths.elfDirectory);
                if (paths.elfDirectory.has_parent_path())
                    dirs.push_back(paths.elfDirectory.parent_path());
            }
            // Pick the largest .iso (a full PS2 DVD image is hundreds of MB);
            // ignore small files such as DNAS300.IMG that live on the disc.
            const uintmax_t kMinImageBytes = 100ull * 1024ull * 1024ull;
            uintmax_t bestSize = 0;
            for (const fs::path &dir : dirs)
            {
                std::error_code ec;
                for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
                {
                    std::error_code fec;
                    if (!it->is_regular_file(fec))
                        continue;
                    std::string ext = it->path().extension().string();
                    std::transform(ext.begin(), ext.end(), ext.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (ext != ".iso")
                        continue;
                    const uintmax_t size = it->file_size(fec);
                    if (!fec && size >= kMinImageBytes && size > bestSize)
                    {
                        bestSize = size;
                        chosen = it->path();
                    }
                }
            }
        }

        if (chosen.empty())
        {
            std::cerr << "[fnr3:cdvd] NO disc image found. Put the game's .iso next to the ELF or one folder up,"
                         " or set FNR3_ISO=<full path to .iso>" << std::endl;
            return;
        }

        paths.cdImage = chosen;
        if (const char *only = std::getenv("PS2X_DISC_ONLY"); only && only[0] == '1') // FNR3-DISC: as on Android, for tests
        {
            const std::string problem = fnr3disc::open(chosen, -1);
            std::cerr << "[fnr3:cdvd] reading everything from the disc image: " << (problem.empty() ? "yes" : problem) << std::endl;
            if (problem.empty())
                paths.cdRoot = chosen;
        }
        PS2Runtime::setIoPaths(paths);
        std::cerr << "[fnr3:cdvd] using disc image: " << chosen.string() << std::endl;
    }


    uint32_t fnr3ReadU32(const uint8_t *rdram, uint32_t addr)
    {
        const uint32_t off = addr & 0x1FFFFFFFu;
        if (off + 4u > PS2_RAM_SIZE)
            return 0u;
        uint32_t v = 0;
        std::memcpy(&v, rdram + off, sizeof(v));
        return v;
    }

    // Game's libcdvd state (set by the game's own sceCdCallback at 0x5ba158):
    constexpr uint32_t kCdCallbackFuncAddr = 0x0079C7C0u; // registered "read finished" function
    constexpr uint32_t kCdCallbackGpAddr = 0x0079C7C4u;   // its $gp
    // File Sys worker's callback (0x583c80) is just SignalSema(*(0x78ab8c)).
    constexpr uint32_t kFileSysCallback = 0x00583C80u;
    constexpr uint32_t kFileSysSemaAddr = 0x0078AB8Cu;
    constexpr uint32_t kSceCdFuncRead = 1u;
    // Return address of the File Sys worker's background sceCdRead call.
    constexpr uint32_t kFileSysAsyncReadRa = 0x00583D74u;

    // 0x5ba158 sceCdCallback(func): store the "read finished" function and the
    // caller's $gp, return the old function. The game's own copy depends on
    // the disc callback thread (sceCdInitEeCB), which never starts here, so it
    // never stored 0x583c80 and the File Sys worker slept forever.
    void fnr3CdCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t func = getRegU32(ctx, 4);
        const uint32_t old = fnr3ReadU32(rdram, kCdCallbackFuncAddr);
        fnr3WriteU32(rdram, kCdCallbackFuncAddr, func);
        fnr3WriteU32(rdram, kCdCallbackGpAddr, getRegU32(ctx, 28));
        static int traced = 0;
        if (traced < 8)
        {
            ++traced;
            std::cerr << "[fnr3:cdvd] sceCdCallback 0x" << std::hex << func << " (was 0x" << old
                      << ") from ra=0x" << getRegU32(ctx, 31) << std::dec << std::endl;
        }
        setReturnS32(ctx, static_cast<int32_t>(old));
    }

    // 0x5bb6a8 sceCdRead. On a real PS2 the read runs in the background and,
    // when it finishes, the disc library calls the function registered with
    // sceCdCallback. The File Sys worker thread sleeps until that call.
    // PS2Recomp's sceCdRead finishes the read immediately but never makes that
    // call, so the worker slept forever. Do the read, then make the call.
    void fnr3CdRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_stubs::sceCdRead(rdram, ctx, runtime);
        if (static_cast<int32_t>(getRegU32(ctx, 2)) == 0)
            return; // read refused; the game retries on its own

        const uint32_t cb = fnr3ReadU32(rdram, kCdCallbackFuncAddr);
        const uint32_t ra = getRegU32(ctx, 31);

        // The File Sys worker's background read (called from 0x583d6c, so
        // ra = 0x583d74) always waits for the "read finished" wake-up, even if
        // the callback slot is empty. Wake it either way.
        if (cb == kFileSysCallback || (cb == 0u && ra == kFileSysAsyncReadRa))
        {
            static int tracedFs = 0;
            if (tracedFs < 8)
            {
                ++tracedFs;
                std::cerr << "[fnr3:cdvd] file sys read done -> wake worker (cb=0x" << std::hex << cb
                          << " lsn=0x" << getRegU32(ctx, 4) << ")" << std::dec << std::endl;
            }
            const int sema = static_cast<int>(fnr3ReadU32(rdram, kFileSysSemaAddr));
            runtime->eeScheduler().signalSemaphore(sema, true);
            return;
        }

        if (cb == 0u)
            return;

        static int traced = 0;
        if (traced < 8)
        {
            ++traced;
            std::cerr << "[fnr3:cdvd] read done -> callback 0x" << std::hex << cb << std::dec << std::endl;
        }

        // Any other registered callback: run it like the PS2 would.
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::HleCall;
        invocation.tag = 0xCD000001u;
        invocation.context = *ctx;
        invocation.context.pc = cb;
        SET_GPR_U32(&invocation.context, 4, kSceCdFuncRead);
        SET_GPR_U32(&invocation.context, 28, fnr3ReadU32(rdram, kCdCallbackGpAddr));
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        runtime->eeScheduler().queueInvocation(std::move(invocation));
    }

    // ---- IOP module helpers (libkernel "loadfile") ----------------------
    // The game's sceSifStopModule / sceSifUnloadModule /
    // sceSifSearchModuleByName first bind the BIOS "loadfile" RPC service
    // (0x80000006) and loop until it answers. That service does not exist
    // here, so the main thread hung in sceSifLoadFileInit (0x5ab928).
    // Answer them directly instead.
    //
    // SearchModuleByName: report the modules the game really needs as
    // loaded; report everything else (dev9, hdd, network, multitap) as not
    // loaded, which keeps the network / hard-disk code switched off.
    std::string fnr3ReadCString(const uint8_t *rdram, uint32_t addr, size_t maxLen = 64)
    {
        std::string out;
        for (size_t i = 0; i < maxLen; ++i)
        {
            const uint32_t off = (addr + static_cast<uint32_t>(i)) & 0x1FFFFFFFu;
            if (off >= PS2_RAM_SIZE)
                break;
            const char c = static_cast<char>(rdram[off]);
            if (c == '\0')
                break;
            out.push_back(c);
        }
        return out;
    }

    void fnr3SifSearchModuleByName(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        std::string name = fnr3ReadCString(rdram, getRegU32(ctx, 4));
        std::string lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        static const char *const kLoaded[] = {"sio2man", "padman", "mcman", "mcserv",
                                              "libsd", "sdrdrv", "lgaud"};
        int32_t result = -1;
        for (size_t i = 0; i < sizeof(kLoaded) / sizeof(kLoaded[0]); ++i)
        {
            if (lower == kLoaded[i])
            {
                result = static_cast<int32_t>(i + 1);
                break;
            }
        }
        static int traced = 0;
        if (traced < 40)
        {
            ++traced;
            std::cerr << "[fnr3:sif] SearchModuleByName \"" << name << "\" -> " << result
                      << " (ra=0x" << std::hex << getRegU32(ctx, 31) << std::dec << ")" << std::endl;
        }
        setReturnS32(ctx, result);
    }

    // sceSifStopModule(modid, argLen, args, int *result): pretend it stopped.
    void fnr3SifStopModule(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const int32_t modid = static_cast<int32_t>(getRegU32(ctx, 4));
        const uint32_t resultAddr = getRegU32(ctx, 7);
        if (resultAddr)
            fnr3WriteU32(rdram, resultAddr, 0u);
        std::cerr << "[fnr3:sif] StopModule id=" << modid << " (ra=0x" << std::hex
                  << getRegU32(ctx, 31) << std::dec << ")" << std::endl;
        setReturnS32(ctx, modid);
    }

    // sceSifUnloadModule(modid): pretend it unloaded.
    void fnr3SifUnloadModule(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const int32_t modid = static_cast<int32_t>(getRegU32(ctx, 4));
        std::cerr << "[fnr3:sif] UnloadModule id=" << modid << " (ra=0x" << std::hex
                  << getRegU32(ctx, 31) << std::dec << ")" << std::endl;
        setReturnS32(ctx, modid);
    }

    // libusbkb sceUsbKbInit (0x5B8BF8): binds SIF RPC 0x80000211 and busy-waits
    // until the usbkeybd IRX answers. The emulated USB host can't register
    // that driver, so the wait never ends. Report "no USB keyboard" instead;
    // the game's keyboard wrapper (0x4522D0) then skips keyboard support.
    void fnr3UsbKbInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::cerr << "[fnr3:usbkb] sceUsbKbInit -> -1 (no USB keyboard) (ra=0x" << std::hex
                  << getRegU32(ctx, 31) << std::dec << ")" << std::endl;
        setReturnS32(ctx, -1);
    }

    // ---- Callback list at 0x77CA08 (walked by FUN_00501e30 on the timer/sound thread) ----
    // Runs 23/24 crashed there: one node's callback (fn @ node+8) pointed at 0xF745D4,
    // which is not recompiled code. Before the walker runs, log every new node, and take
    // nodes whose callback isn't a known function out of the list so the game survives.
    PS2Runtime::RecompiledFunction g_fnr3OrigTickWalker = nullptr;

    uint32_t fnr3Read32(const uint8_t *rdram, uint32_t addr)
    {
        const uint32_t off = addr & 0x01FFFFFFu;
        if (off + 4u > 0x02000000u)
            return 0u;
        uint32_t v;
        std::memcpy(&v, rdram + off, 4);
        return v;
    }

    void fnr3Write32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        const uint32_t off = addr & 0x01FFFFFFu;
        if (off + 4u <= 0x02000000u)
            std::memcpy(rdram + off, &value, 4);
    }

    // FNR3-HLERET: replacement (host) functions must leave the guest pc at the return address, like the
    // recompiler's own stubs do. When a thread switch landed exactly on the call, the EE scheduler later
    // started the replacement directly; pc stayed on its entry, so it ran again and again (FNR3 froze in a
    // fight re-reading the same disc sectors in sceCdRead). Every replacement goes through this wrapper.
    std::unordered_map<uint32_t, PS2Runtime::RecompiledFunction> g_fnr3HostFunctions;

    void fnr3HostEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const auto it = g_fnr3HostFunctions.find(ctx->pc);
        if (it == g_fnr3HostFunctions.end())
        {
            std::cerr << "[fnr3:cdvd] host function entered with pc=0x" << std::hex << ctx->pc << std::dec << std::endl;
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        ctx->pc = getRegU32(ctx, 31);
        it->second(rdram, ctx, runtime);
    }

    // Puts the wrapper in front of the replacement installed at `address`.
    void fnr3WrapHost(PS2Runtime &runtime, uint32_t address)
    {
        PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(address);
        if (fn == nullptr || fn == &fnr3HostEntry)
            return;
        g_fnr3HostFunctions[address] = fn;
        runtime.replaceFunction(address, &fnr3HostEntry);
    }

    void fnr3TickWalker(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kHead = 0x0077CA08u;
        if (ctx->pc == 0x00501E30u && fnr3Read32(rdram, kHead + 12u) == 0u)
        {
            static std::vector<std::pair<uint32_t, uint32_t>> seen; // (node, fn)
            static int logs = 0;
            uint32_t link = kHead; // address of the "next" word pointing at the current node
            uint32_t node = fnr3Read32(rdram, kHead);
            for (int guard = 0; node != 0u && guard < 256; ++guard)
            {
                const uint32_t next = fnr3Read32(rdram, node + 0u);
                const uint32_t fn = fnr3Read32(rdram, node + 8u);
                const uint32_t arg = fnr3Read32(rdram, node + 12u);
                const bool known = runtime->hasFunction(fn);
                const auto key = std::make_pair(node, fn);
                if (std::find(seen.begin(), seen.end(), key) == seen.end() && logs < 80)
                {
                    seen.push_back(key);
                    ++logs;
                    std::cerr << "[fnr3:ticklist] node=0x" << std::hex << node << " fn=0x" << fn
                              << " arg=0x" << arg << " next=0x" << next
                              << (known ? " (known code)" : " (NOT CODE)") << " obj:";
                    for (int i = -8; i < 8; ++i)
                        std::cerr << " " << fnr3Read32(rdram, node + static_cast<uint32_t>(i * 4));
                    std::cerr << " fnwords:";
                    for (int i = 0; i < 4; ++i)
                        std::cerr << " " << fnr3Read32(rdram, fn + static_cast<uint32_t>(i * 4));
                    std::cerr << std::dec << std::endl;
                }
                if (!known)
                {
                    fnr3Write32(rdram, link, next); // unlink the bad node
                    node = next;
                    continue;
                }
                link = node;
                node = next;
            }
        }
        g_fnr3OrigTickWalker(rdram, ctx, runtime);
    }

    struct Bind
    {
        uint32_t address;
        const char *handler;
    };

    // The recompiler registers a separate small "entry_" slice function at every resume point
    // inside a function (loop heads, return addresses). A slice runs to its boundary and hands
    // back to the dispatcher, so once a hot loop has been interrupted a single time (every
    // vblank does that) it keeps running through the dispatcher: the game's vblank wait loop
    // went through 2.6 million dispatches a second and the game ran at about a tenth of full
    // speed. A generated function can resume at any of its own instructions, so slice slots
    // that lie inside a function are pointed back at that function.
    //
    // A slice is recognised as a function that owns exactly one table slot and has slots of
    // one and the same multi-slot function on both sides. The switch-case and default blocks
    // listed below match that shape too but are separate functions, so they are left alone.
    // (List generated from register_functions.cpp; regenerate it after re-running ps2_recomp.)
    const uint32_t kFnr3NotResumeSlices[] = {
        0x00103D04u, 0x00103D14u, 0x00103D24u, 0x00103D34u, 0x00103D44u, 0x00103D54u, 0x00103D64u, 0x00103D74u, 0x00103DD8u, 0x00103DE8u,
        0x00103DF8u, 0x00103E08u, 0x00103E18u, 0x00103E20u, 0x00104294u, 0x001043B0u, 0x00104498u, 0x001045F4u, 0x00106788u, 0x00106790u,
        0x00106798u, 0x001067A0u, 0x001067A8u, 0x001067B0u, 0x001169A4u, 0x001169B4u, 0x001169C4u, 0x001169D4u, 0x001170C4u, 0x001170E4u,
        0x00117104u, 0x00117124u, 0x00117144u, 0x0011715Cu, 0x00123B3Cu, 0x00123B70u, 0x0012EDD8u, 0x0012EDE8u, 0x0012EDF8u, 0x0012EE08u,
        0x0012F704u, 0x0012F714u, 0x0012F724u, 0x0012F734u, 0x0012F74Cu, 0x0012FACCu, 0x0012FAF8u, 0x0012FB2Cu, 0x0012FB5Cu, 0x0012FB64u,
        0x001305ACu, 0x00130620u, 0x001306ACu, 0x001309F8u, 0x00131678u, 0x00131680u, 0x00131688u, 0x00131690u, 0x00131698u, 0x00132E78u,
        0x00132EA8u, 0x00132ED8u, 0x00132F08u, 0x00139400u, 0x001394D0u, 0x00139504u, 0x00139538u, 0x0013963Cu, 0x00139670u, 0x001396A4u,
        0x001396D8u, 0x001397ECu, 0x00139820u, 0x00139940u, 0x001432E8u, 0x00143338u, 0x00143344u, 0x00143AA4u, 0x00143B84u, 0x00143BD0u,
        0x00143BE8u, 0x00143C1Cu, 0x0014650Cu, 0x00146DF0u, 0x001490D8u, 0x00149168u, 0x001491FCu, 0x001492C8u, 0x001493D4u, 0x001493E4u,
        0x00149458u, 0x001494D4u, 0x0014B96Cu, 0x0014B990u, 0x0014B9A0u, 0x0014B9B0u, 0x0014B9C0u, 0x0014B9D0u, 0x0014B9ECu, 0x0014B9F4u,
        0x0014B9FCu, 0x0014EACCu, 0x0014EAFCu, 0x0014EB64u, 0x0014EB74u, 0x0014EBE4u, 0x0014EC74u, 0x0014FA5Cu, 0x0014FAB4u, 0x0014FAD8u,
        0x0014FAE8u, 0x0014FAF0u, 0x00151D70u, 0x001542DCu, 0x001542ECu, 0x00154370u, 0x00154380u, 0x001543B0u, 0x001719C4u, 0x001719E4u,
        0x001719F8u, 0x00185F18u, 0x00185F20u, 0x00185F28u, 0x00185F30u, 0x00185F38u, 0x00185F40u, 0x00185F48u, 0x00185F50u, 0x00185F58u,
        0x00185F5Cu, 0x00188934u, 0x00188950u, 0x0018895Cu, 0x00188994u, 0x001889A0u, 0x001889E4u, 0x001889F0u, 0x00188A2Cu, 0x00188B3Cu,
        0x00188B80u, 0x00188BB8u, 0x00188C0Cu, 0x00188C4Cu, 0x0018F098u, 0x0018F0A0u, 0x0018F0A8u, 0x0018F0B0u, 0x0018F0B8u, 0x0018F0C0u,
        0x0018F0C8u, 0x0018F0D0u, 0x0018F0D8u, 0x0018F0DCu, 0x001A13A8u, 0x001A13B0u, 0x001A13B8u, 0x001A13C0u, 0x001A13C8u, 0x001A13D0u,
        0x001A13D8u, 0x001A13E0u, 0x001A13E8u, 0x001A13ECu, 0x001A4F94u, 0x001A4FD4u, 0x001A5004u, 0x001B6FA4u, 0x001B7178u, 0x001B7214u,
        0x001B73B4u, 0x001B73E8u, 0x001B741Cu, 0x001B7450u, 0x001B7484u, 0x001B7624u, 0x001B7658u, 0x001B768Cu, 0x001B76C0u, 0x001B782Cu,
        0x001B7860u, 0x001BDDBCu, 0x001BFFA0u, 0x001BFFB0u, 0x001CB9E8u, 0x001CBDC4u, 0x001CBF34u, 0x001D5050u, 0x001F17E0u, 0x001F17E8u,
        0x001F1800u, 0x001F1820u, 0x001F1864u, 0x001FBEA8u, 0x001FBEC8u, 0x001FBEE8u, 0x001FCFD0u, 0x001FCFF0u, 0x001FD010u, 0x001FD030u,
        0x001FD050u, 0x001FD074u, 0x001FD0D4u, 0x001FD0F4u, 0x001FD114u, 0x001FD134u, 0x001FD154u, 0x001FD174u, 0x001FD19Cu, 0x001FD1C4u,
        0x0020B0ECu, 0x0020B120u, 0x0020B154u, 0x0020B274u, 0x0020B368u, 0x0020B3C8u, 0x00224854u, 0x002248B4u, 0x00224914u, 0x00224A4Cu,
        0x00224B44u, 0x00224BA4u, 0x00224C04u, 0x0022502Cu, 0x002251E4u, 0x00225244u, 0x002252A4u, 0x0022531Cu, 0x0022DE50u, 0x0022DE54u,
        0x0022DE78u, 0x0022DE7Cu, 0x0022DEB8u, 0x0023C730u, 0x0023C754u, 0x0023C778u, 0x0023C79Cu, 0x0023C7C0u, 0x0023C7E4u, 0x0023C808u,
        0x0023C850u, 0x0023C874u, 0x0023C898u, 0x0023C8BCu, 0x0023CAFCu, 0x0023CB20u, 0x0023CB44u, 0x0023CB68u, 0x0023CB8Cu, 0x0023CBB0u,
        0x0023CBD4u, 0x0023CC1Cu, 0x0023CC40u, 0x0023CC64u, 0x0023CC88u, 0x0023CF1Cu, 0x0023CF40u, 0x0023CF64u, 0x0023CF88u, 0x0023CFACu,
        0x0023CFD0u, 0x0023CFF4u, 0x0023D03Cu, 0x0023D060u, 0x0023D084u, 0x0023D0A8u, 0x0023D25Cu, 0x0023D280u, 0x0023D2A4u, 0x0023D2C8u,
        0x0023D2ECu, 0x0023D310u, 0x0023D334u, 0x0023D484u, 0x0023D4A8u, 0x0023D4CCu, 0x0023D4F0u, 0x0023D514u, 0x0023D538u, 0x0023D55Cu,
        0x0023D580u, 0x0023D5A4u, 0x0023D5C8u, 0x0023D7E8u, 0x0023D7F4u, 0x0023D800u, 0x0023D80Cu, 0x0023D818u, 0x0023D824u, 0x0023D830u,
        0x0023FDD0u, 0x0023FE7Cu, 0x0023FF2Cu, 0x0023FFDCu, 0x0024008Cu, 0x002406BCu, 0x0024081Cu, 0x0024097Cu, 0x00240A2Cu, 0x00240B8Cu,
        0x00240E4Cu, 0x00240EFCu, 0x0024105Cu, 0x002411BCu, 0x0024126Cu, 0x00241738u, 0x0024181Cu, 0x00241868u, 0x002418B4u, 0x00241A08u,
        0x00241A48u, 0x00241AE4u, 0x00241B84u, 0x00241BD4u, 0x00241C24u, 0x00241C74u, 0x00241E54u, 0x00241EA4u, 0x00241F94u, 0x00241FE4u,
        0x002420D4u, 0x00242124u, 0x00242174u, 0x002421C4u, 0x002422B4u, 0x00242304u, 0x002423F4u, 0x00242444u, 0x00242494u, 0x002425D4u,
        0x00242714u, 0x00242764u, 0x002427B4u, 0x00242810u, 0x0024B678u, 0x0024B680u, 0x0024B688u, 0x0024B690u, 0x0024B698u, 0x0024B6A0u,
        0x0024B6A8u, 0x0024B6B0u, 0x0024B6B4u, 0x0024BC54u, 0x0024BC68u, 0x0024BCCCu, 0x0024BCE0u, 0x0024BF08u, 0x0024BF1Cu, 0x0024BF44u,
        0x0024BF6Cu, 0x0024BF80u, 0x0024BFBCu, 0x00259BF0u, 0x00259BF8u, 0x00259C00u, 0x00259C08u, 0x00259C10u, 0x00259C18u, 0x00259C6Cu,
        0x00259C74u, 0x00259C7Cu, 0x00259C84u, 0x00259C8Cu, 0x00259C94u, 0x00259C9Cu, 0x0025CCD8u, 0x0025CCF0u, 0x0025CD08u, 0x0025CD18u,
        0x0025DBF0u, 0x0025DC9Cu, 0x0025DCC0u, 0x0025DDA4u, 0x0025E4A8u, 0x0025E4DCu, 0x0025F478u, 0x0025F480u, 0x0025F488u, 0x0025F490u,
        0x0025F498u, 0x0025F4A0u, 0x0025F4A8u, 0x0025F4B0u, 0x0025F4B8u, 0x0025F4C0u, 0x0025F4C8u, 0x0025F4D0u, 0x0025F4D8u, 0x0025F4E0u,
        0x0025F4E8u, 0x0025F4F0u, 0x0025F4F4u, 0x0025FE18u, 0x0025FE2Cu, 0x0025FE40u, 0x0025FE54u, 0x0025FE68u, 0x0025FE7Cu, 0x0025FE90u,
        0x0025FEA4u, 0x0025FEE0u, 0x0025FEF4u, 0x0025FF08u, 0x0025FF1Cu, 0x0025FF30u, 0x0025FF44u, 0x0025FF58u, 0x0025FF6Cu, 0x0025FFA8u,
        0x0025FFBCu, 0x0025FFD0u, 0x0025FFE4u, 0x00260020u, 0x0026002Cu, 0x00264194u, 0x0026429Cu, 0x00264338u, 0x002643D0u, 0x002643D8u,
        0x002643E0u, 0x002643E8u, 0x002643F0u, 0x002643F8u, 0x00264400u, 0x00264408u, 0x00264410u, 0x00264418u, 0x00264420u, 0x00264428u,
        0x0026442Cu, 0x002644CCu, 0x002644D8u, 0x002644E0u, 0x002644ECu, 0x002644F4u, 0x002644FCu, 0x00264504u, 0x0026450Cu, 0x00264514u,
        0x0026451Cu, 0x00264524u, 0x0026452Cu, 0x00264534u, 0x00264538u, 0x00264604u, 0x0026472Cu, 0x00264748u, 0x00264764u, 0x00267F64u,
        0x00267FA8u, 0x00267FE4u, 0x00268008u, 0x0026A3A0u, 0x0026A3ACu, 0x0026A3B8u, 0x0026A3C4u, 0x0026A3D0u, 0x0026A3DCu, 0x0026BC4Cu,
        0x0026BC54u, 0x0026C978u, 0x0026C9C0u, 0x0026DB2Cu, 0x0026DB58u, 0x0026DB74u, 0x0026DB90u, 0x0026DBACu, 0x0026DBC8u, 0x0026DBE4u,
        0x0026DC00u, 0x0026F1E8u, 0x0026F1F4u, 0x002702D4u, 0x002703B4u, 0x002703E4u, 0x002704A0u, 0x00270780u, 0x002707A8u, 0x002707B8u,
        0x00270844u, 0x00270848u, 0x00272774u, 0x00272790u, 0x0027290Cu, 0x00272A0Cu, 0x00272AA4u, 0x00272B3Cu, 0x00272BDCu, 0x00272C8Cu,
        0x00272CF0u, 0x00276618u, 0x0027662Cu, 0x00276640u, 0x00276654u, 0x00276668u, 0x0027667Cu, 0x00276690u, 0x002766A4u, 0x002766B8u,
        0x002766CCu, 0x002766E0u, 0x002766F4u, 0x00276708u, 0x0027671Cu, 0x0027672Cu, 0x0027673Cu, 0x0027674Cu, 0x0027675Cu, 0x0027678Cu,
        0x0027679Cu, 0x002767ACu, 0x002767BCu, 0x00281984u, 0x00282418u, 0x00282420u, 0x00282428u, 0x00282430u, 0x00282438u, 0x00282440u,
        0x00282448u, 0x002824D4u, 0x002824E8u, 0x0028254Cu, 0x00283F80u, 0x00283FC0u, 0x0028671Cu, 0x00286918u, 0x00286B2Cu, 0x00287B9Cu,
        0x00287C3Cu, 0x00287CB4u, 0x00287D2Cu, 0x00287D54u, 0x0028A89Cu, 0x0028A8A4u, 0x0028A8B0u, 0x0028A8BCu, 0x0028E9D0u, 0x002AB508u,
        0x002AB5D4u, 0x002AB67Cu, 0x002AB74Cu, 0x002C2D4Cu, 0x002C2D54u, 0x002C2D5Cu, 0x002C2D64u, 0x002C2D6Cu, 0x002CC3B0u, 0x002CC4A0u,
        0x002CFAE8u, 0x002CFB24u, 0x002CFC24u, 0x002CFDC8u, 0x002CFE98u, 0x002CFF88u, 0x002CFFC4u, 0x002CFFFCu, 0x002D0104u, 0x002D0204u,
        0x002D02A8u, 0x002D0394u, 0x002D04CCu, 0x002D0544u, 0x002D0614u, 0x002D07ECu, 0x002D097Cu, 0x002D0A28u, 0x002D0C84u, 0x002D0D4Cu,
        0x002D0DB4u, 0x002D0DE8u, 0x002D0E10u, 0x002D0E38u, 0x002D0E6Cu, 0x002D1050u, 0x002D1074u, 0x002D10A8u, 0x002D10B8u, 0x002FBE48u,
        0x002FBEF0u, 0x002FBF7Cu, 0x002FBFCCu, 0x002FC060u, 0x002FC068u, 0x003086ACu, 0x003086FCu, 0x00308710u, 0x00308724u, 0x00308738u,
        0x0030874Cu, 0x003087B0u, 0x00311D0Cu, 0x00311D2Cu, 0x00311D40u, 0x00311D58u, 0x00311DB0u, 0x00311EACu, 0x00311ED0u, 0x00311F50u,
        0x00311F94u, 0x00311FD0u, 0x00311FDCu, 0x00312038u, 0x00312050u, 0x00312054u, 0x0031FF94u, 0x0031FFA4u, 0x0031FFACu, 0x0032022Cu,
        0x00320234u, 0x00320238u, 0x00324CF4u, 0x00328D94u, 0x00328E64u, 0x00328E7Cu, 0x00328EECu, 0x0032D9F0u, 0x0032DC3Cu, 0x00332414u,
        0x0033243Cu, 0x00332464u, 0x0033248Cu, 0x003324B4u, 0x00332654u, 0x0033266Cu, 0x00332684u, 0x0033269Cu, 0x003326B4u, 0x00332818u,
        0x00332834u, 0x00332880u, 0x00332990u, 0x003329D4u, 0x00332DB0u, 0x00332DBCu, 0x00332DC4u, 0x00332DD0u, 0x00332DD8u, 0x00332DE0u,
        0x00332DE8u, 0x00332DF0u, 0x00332DF8u, 0x00332E0Cu, 0x00332E20u, 0x00332E28u, 0x00332E30u, 0x00332E38u, 0x00333064u, 0x00333078u,
        0x00333084u, 0x00333098u, 0x003330A4u, 0x003330B0u, 0x003330BCu, 0x003330C8u, 0x003330D4u, 0x003330E0u, 0x003330F4u, 0x00333100u,
        0x0033310Cu, 0x00333114u, 0x00333284u, 0x00333294u, 0x003332A4u, 0x003332CCu, 0x003332F0u, 0x00333670u, 0x00333740u, 0x003337B4u,
        0x00333810u, 0x00333898u, 0x003338DCu, 0x00333960u, 0x00333B30u, 0x00333B4Cu, 0x00333BA0u, 0x00333BBCu, 0x00333C10u, 0x00333C80u,
        0x00333C9Cu, 0x00334EACu, 0x00334EC4u, 0x00334F3Cu, 0x00334F54u, 0x00334F6Cu, 0x00334FE4u, 0x003389E4u, 0x003389F0u, 0x00338A1Cu,
        0x00338A44u, 0x00338A6Cu, 0x00338A94u, 0x00338ABCu, 0x00338ADCu, 0x0034C338u, 0x0034C364u, 0x0034C390u, 0x0034C3BCu, 0x0034C3E8u,
        0x0034C418u, 0x0034E668u, 0x0034E68Cu, 0x0034E700u, 0x0034E748u, 0x0034E768u, 0x0035A64Cu, 0x0035A72Cu, 0x0035A79Cu, 0x0035CBA0u,
        0x0035CBB4u, 0x0035CBD0u, 0x0035D8E0u, 0x0035D8ECu, 0x0035D8F8u, 0x0035D904u, 0x0035D910u, 0x0035D91Cu, 0x0035D928u, 0x0035D934u,
        0x0035EDC4u, 0x0035EDD8u, 0x0035EDECu, 0x0035EDF8u, 0x0035EE00u, 0x0035EE0Cu, 0x0035EE20u, 0x0035EE40u, 0x0035EFA4u, 0x003610FCu,
        0x00361104u, 0x0036111Cu, 0x0036112Cu, 0x00365708u, 0x00365714u, 0x00365720u, 0x0036572Cu, 0x00365738u, 0x00365744u, 0x00365750u,
        0x0036575Cu, 0x00365768u, 0x0036577Cu, 0x0036583Cu, 0x00365848u, 0x00365854u, 0x0036586Cu, 0x00365878u, 0x0036589Cu, 0x003659E8u,
        0x003659F4u, 0x00365A00u, 0x00365A0Cu, 0x00365A18u, 0x00365A24u, 0x00365A30u, 0x00365A80u, 0x00365AD0u, 0x00365AE4u, 0x00365C10u,
        0x00365C1Cu, 0x00365C28u, 0x00365C34u, 0x00365C40u, 0x00365C4Cu, 0x00365C58u, 0x00365C68u, 0x00365C78u, 0x00365CACu, 0x00365D6Cu,
        0x00365D80u, 0x00365D98u, 0x00365DACu, 0x00365E10u, 0x00365E24u, 0x00365E34u, 0x00369EA8u, 0x00369EB0u, 0x00369EC0u, 0x00369F34u,
        0x00369F68u, 0x00369FA4u, 0x0036A694u, 0x0036A6BCu, 0x0036A6CCu, 0x0036A744u, 0x0036A760u, 0x0036D088u, 0x00374D60u, 0x00374D68u,
        0x00374D70u, 0x00374D78u, 0x00374D80u, 0x00374D88u, 0x00374D8Cu, 0x00376AC0u, 0x00376ADCu, 0x00376B10u, 0x003775ECu, 0x0037762Cu,
        0x0037763Cu, 0x00379C54u, 0x00379C60u, 0x00379C6Cu, 0x00379C78u, 0x00379C84u, 0x00379C90u, 0x00379C9Cu, 0x00379CA8u, 0x00379CD4u,
        0x00379CF8u, 0x0037BA0Cu, 0x0037BA30u, 0x0037BA70u, 0x0037BB9Cu, 0x0037BD78u, 0x0037BD94u, 0x0037BDB0u, 0x0037BE04u, 0x0037BE20u,
        0x0037BE3Cu, 0x0037C084u, 0x0037C0A0u, 0x0037C124u, 0x0037C140u, 0x0037C15Cu, 0x0037C178u, 0x0037C194u, 0x0037C1B0u, 0x0037C238u,
        0x0037C254u, 0x0037C28Cu, 0x0037C2BCu, 0x0037D684u, 0x0037D694u, 0x0037D6B0u, 0x0037D6CCu, 0x0037D6E8u, 0x0037D710u, 0x0037FB5Cu,
        0x0037FB6Cu, 0x0037FB7Cu, 0x0037FB8Cu, 0x0037FC20u, 0x0037FC38u, 0x0037FC50u, 0x0037FC68u, 0x00387478u, 0x00387488u, 0x00387498u,
        0x003874A8u, 0x003874B8u, 0x003874C8u, 0x003874D8u, 0x003874E8u, 0x003874F8u, 0x00387500u, 0x00387508u, 0x00387510u, 0x00387518u,
        0x00387520u, 0x00387528u, 0x00387530u, 0x00387538u, 0x00387540u, 0x00387548u, 0x00387550u, 0x00387558u, 0x00387560u, 0x00387568u,
        0x00387570u, 0x00387578u, 0x00387588u, 0x00387590u, 0x00387598u, 0x003875A0u, 0x003875A8u, 0x003875B8u, 0x0038760Cu, 0x0038761Cu,
        0x00387624u, 0x0038762Cu, 0x0038763Cu, 0x00387644u, 0x00387654u, 0x00387664u, 0x0038766Cu, 0x0038767Cu, 0x0038768Cu, 0x0038769Cu,
        0x003876ACu, 0x003876BCu, 0x003876C4u, 0x003876CCu, 0x003876DCu, 0x003876ECu, 0x003876FCu, 0x0038770Cu, 0x0038771Cu, 0x0038772Cu,
        0x0038773Cu, 0x00387744u, 0x0038774Cu, 0x0038775Cu, 0x0038776Cu, 0x0038777Cu, 0x0038778Cu, 0x0038779Cu, 0x003877A4u, 0x003877B4u,
        0x003877C4u, 0x003877CCu, 0x003877DCu, 0x003877E4u, 0x003877F4u, 0x00387804u, 0x00387814u, 0x0038781Cu, 0x0038782Cu, 0x0038783Cu,
        0x0038784Cu, 0x0038785Cu, 0x0038786Cu, 0x0038787Cu, 0x0038788Cu, 0x0038789Cu, 0x003878ACu, 0x003878BCu, 0x003878C4u, 0x003883D4u,
        0x00388400u, 0x0038842Cu, 0x00388458u, 0x00388484u, 0x003884B8u, 0x003884ECu, 0x00388520u, 0x0038855Cu, 0x00388588u, 0x003885BCu,
        0x003885E8u, 0x0038861Cu, 0x00388650u, 0x00388684u, 0x003886B8u, 0x003886ECu, 0x00388728u, 0x00388754u, 0x00388788u, 0x003887BCu,
        0x003887E8u, 0x00388814u, 0x00388840u, 0x0038886Cu, 0x003888A0u, 0x003888CCu, 0x00388900u, 0x0038892Cu, 0x00388958u, 0x00388984u,
        0x003889B8u, 0x003889ECu, 0x00388A20u, 0x00388A44u, 0x0038A848u, 0x0038A8E4u, 0x0038B44Cu, 0x0038B460u, 0x0038B46Cu, 0x0038B574u,
        0x0038B620u, 0x0038B7BCu, 0x0038B7E0u, 0x0038B884u, 0x00394568u, 0x0039526Cu, 0x00395350u, 0x003953C8u, 0x00395488u, 0x0039552Cu,
        0x003955C8u, 0x00396788u, 0x00396790u, 0x00396798u, 0x00399D4Cu, 0x00399D64u, 0x00399D7Cu, 0x00399D94u, 0x00399DACu, 0x00399DC4u,
        0x00399DDCu, 0x00399DF4u, 0x00399E0Cu, 0x00399E24u, 0x00399E3Cu, 0x00399E64u, 0x00399E80u, 0x0039A170u, 0x0039A188u, 0x0039A1A0u,
        0x0039A1B8u, 0x0039A1D0u, 0x0039A1E8u, 0x0039A200u, 0x0039A218u, 0x0039A230u, 0x0039A248u, 0x0039A404u, 0x0039A424u, 0x0039A574u,
        0x0039B7E0u, 0x0039B82Cu, 0x0039B910u, 0x0039B93Cu, 0x0039B968u, 0x0039B9B4u, 0x0039BA00u, 0x0039BA68u, 0x0039CF5Cu, 0x0039CF84u,
        0x0039CFACu, 0x0039CFD4u, 0x0039D030u, 0x0039D524u, 0x0039D530u, 0x0039D53Cu, 0x0039D548u, 0x0039D554u, 0x0039ED8Cu, 0x0039ED98u,
        0x0039EDA4u, 0x0039EDB0u, 0x003A1E44u, 0x003A1FC0u, 0x003A2050u, 0x003A21A0u, 0x003A21F4u, 0x003A221Cu, 0x003A2404u, 0x003A2410u,
        0x003A241Cu, 0x003A2428u, 0x003A2434u, 0x003A2440u, 0x003A2454u, 0x003A2B8Cu, 0x003A2B98u, 0x003A2BA8u, 0x003A2BB8u, 0x003A2BC8u,
        0x003A2BD8u, 0x003A2BE8u, 0x003A2BF4u, 0x003A2C00u, 0x003A2DE0u, 0x003A2E10u, 0x003A2E3Cu, 0x003A2E54u, 0x003A2E80u, 0x003A2EA4u,
        0x003A2EDCu, 0x003A303Cu, 0x003A3070u, 0x003A3110u, 0x003A31D8u, 0x003A3270u, 0x003A32A4u, 0x003A3354u, 0x003A33ECu, 0x003A3524u,
        0x003A353Cu, 0x003A355Cu, 0x003A37ECu, 0x003A3890u, 0x003A3914u, 0x003A392Cu, 0x003A3958u, 0x003A3968u, 0x003A3E30u, 0x003A3E48u,
        0x003A3E60u, 0x003A3F04u, 0x003A3F0Cu, 0x003A3F14u, 0x003A3F1Cu, 0x003A3F24u, 0x003A3F2Cu, 0x003A3F34u, 0x003A3F3Cu, 0x003A3F44u,
        0x003A3F4Cu, 0x003A3F54u, 0x003A3F5Cu, 0x003A3F64u, 0x003A3F6Cu, 0x003A3F74u, 0x003A3F7Cu, 0x003A3F84u, 0x003A3F8Cu, 0x003A3F94u,
        0x003A3F9Cu, 0x003A3FA4u, 0x003A3FACu, 0x003A3FB4u, 0x003A3FBCu, 0x003A3FC4u, 0x003A3FCCu, 0x003A3FD4u, 0x003A3FDCu, 0x003A3FE4u,
        0x003A3FECu, 0x003A3FF4u, 0x003A3FFCu, 0x003A4004u, 0x003A400Cu, 0x003A4014u, 0x003A401Cu, 0x003A4024u, 0x003A402Cu, 0x003A4034u,
        0x003A403Cu, 0x003A4044u, 0x003A404Cu, 0x003A4054u, 0x003A405Cu, 0x003A4064u, 0x003A406Cu, 0x003A4074u, 0x003A407Cu, 0x003A4084u,
        0x003A408Cu, 0x003A4094u, 0x003A409Cu, 0x003A40A4u, 0x003A40ACu, 0x003A40B4u, 0x003A40BCu, 0x003A40C4u, 0x003A40CCu, 0x003A40D4u,
        0x003A40DCu, 0x003A40E4u, 0x003A40ECu, 0x003A40F4u, 0x003A40FCu, 0x003A4138u, 0x003A4140u, 0x003A4148u, 0x003A4150u, 0x003A4158u,
        0x003A4160u, 0x003A4168u, 0x003A4478u, 0x003A44C0u, 0x003A4830u, 0x003A4838u, 0x003A4840u, 0x003A4848u, 0x003A4850u, 0x003A4858u,
        0x003A4860u, 0x003A488Cu, 0x003A48BCu, 0x003A490Cu, 0x003A4914u, 0x003A491Cu, 0x003A4924u, 0x003A492Cu, 0x003A497Cu, 0x003A49A8u,
        0x003A49D4u, 0x003A4A00u, 0x003A4A50u, 0x003A4A58u, 0x003A4AA8u, 0x003A4AB0u, 0x003A4AD8u, 0x003A4AE0u, 0x003A4B10u, 0x003A4B3Cu,
        0x003A5C18u, 0x003A5C20u, 0x003A5C28u, 0x003A5C30u, 0x003A5C38u, 0x003A5C40u, 0x003A5D70u, 0x003A5D78u, 0x003A5D94u, 0x003A5DB0u,
        0x003A5DCCu, 0x003A5E0Cu, 0x003A5E40u, 0x003A5E48u, 0x003A5E50u, 0x003A5E58u, 0x003A5E60u, 0x003A5E68u, 0x003A5E70u, 0x003A5E78u,
        0x003A5E80u, 0x003A5E88u, 0x003A5E90u, 0x003A5E98u, 0x003A5EA0u, 0x003A5EA8u, 0x003A5EB0u, 0x003A62B4u, 0x003A62BCu, 0x003A62C4u,
        0x003A62CCu, 0x003A62D4u, 0x003A62DCu, 0x003A62E4u, 0x003A711Cu, 0x003A7128u, 0x003A7134u, 0x003A7140u, 0x003A7158u, 0x003A7700u,
        0x003A786Cu, 0x003A79A0u, 0x003A7B14u, 0x003A7C48u, 0x003A7D54u, 0x003A7E48u, 0x003A7F44u, 0x003A8030u, 0x003A8124u, 0x003A8AF0u,
        0x003A8AF8u, 0x003A8B00u, 0x003A8B08u, 0x003A8B10u, 0x003A8B18u, 0x003A8B20u, 0x003A8B28u, 0x003A8B30u, 0x003A8B38u, 0x003A8B40u,
        0x003A8B48u, 0x003A9EF4u, 0x003A9F04u, 0x003A9F14u, 0x003A9F24u, 0x003AB170u, 0x003AB178u, 0x003AB180u, 0x003AB188u, 0x003AB190u,
        0x003AB198u, 0x003AB1A0u, 0x003AD4B4u, 0x003AD640u, 0x003AD6B4u, 0x003AEBA8u, 0x003AEE28u, 0x003AEE40u, 0x003AEEA0u, 0x003AEF94u,
        0x003AF2E4u, 0x003AF380u, 0x003AF41Cu, 0x003AF4B0u, 0x003AF544u, 0x003B17A0u, 0x003B1808u, 0x003B1838u, 0x003B1908u, 0x003B196Cu,
        0x003B199Cu, 0x003B2930u, 0x003B29D4u, 0x003B2A78u, 0x003B2B34u, 0x003B3020u, 0x003B3028u, 0x003B3030u, 0x003B3034u, 0x003B37BCu,
        0x003B3AA4u, 0x003B3C18u, 0x003B3F28u, 0x003B409Cu, 0x003B4384u, 0x003B4504u, 0x003B47F8u, 0x003B496Cu, 0x003B4C54u, 0x003B53C4u,
        0x003B56CCu, 0x003B584Cu, 0x003B6398u, 0x003B63D0u, 0x003B6408u, 0x003B6420u, 0x003B7218u, 0x003B721Cu, 0x003B72A8u, 0x003B7398u,
        0x003BD710u, 0x003BD740u, 0x003BD774u, 0x003BD78Cu, 0x003C8EBCu, 0x003C8ED0u, 0x003C8EE4u, 0x003C8EF8u, 0x003C8F0Cu, 0x003C8F20u,
        0x003C9164u, 0x003D3BD4u, 0x003D3BECu, 0x003D3C04u, 0x003D3C1Cu, 0x003D3C34u, 0x003D3C48u, 0x003F9DF8u, 0x003F9E0Cu, 0x003F9E20u,
        0x003F9E34u, 0x003F9E58u, 0x003F9E70u, 0x003FCBA0u, 0x003FCBB4u, 0x003FCBC8u, 0x003FCBDCu, 0x003FCBFCu, 0x003FCC14u, 0x00414500u,
        0x00416D48u, 0x00416D6Cu, 0x00416D80u, 0x00416D94u, 0x00416DA8u, 0x00416E00u, 0x00416EF4u, 0x00416F3Cu, 0x00416F74u, 0x00416FBCu,
        0x00416FF4u, 0x00417028u, 0x0041704Cu, 0x00417070u, 0x00417094u, 0x004172D0u, 0x00418760u, 0x004188A0u, 0x00418934u, 0x00418950u,
        0x00418A00u, 0x0041A7A0u, 0x0041A7E8u, 0x0041A83Cu, 0x0041A894u, 0x0041A8A4u, 0x004210E0u, 0x004210ECu, 0x004210F8u, 0x00421104u,
        0x00421110u, 0x0042111Cu, 0x00421128u, 0x00421134u, 0x0042113Cu, 0x0042AB08u, 0x0042AB1Cu, 0x0042AB30u, 0x0042AB44u, 0x0042AB64u,
        0x0042E0C0u, 0x0042E0C8u, 0x0042E0D0u, 0x0042E0D8u, 0x0042E0DCu, 0x0042E198u, 0x0042E1D8u, 0x0042E200u, 0x0042E248u, 0x0043060Cu,
        0x00430620u, 0x0043B0E8u, 0x0043B0F0u, 0x0043B0F8u, 0x0043F7E0u, 0x0043F820u, 0x0043F82Cu, 0x0043F878u, 0x0043F960u, 0x0043F9D4u,
        0x0043FA38u, 0x0043FA4Cu, 0x0043FA58u, 0x0043FA74u, 0x0043FA80u, 0x0043FAA0u, 0x0043FB44u, 0x0043FCD8u, 0x0043FE44u, 0x0044091Cu,
        0x00440928u, 0x00440930u, 0x00440938u, 0x00440940u, 0x0044094Cu, 0x00440954u, 0x0044095Cu, 0x00440968u, 0x00440970u, 0x00440978u,
        0x00440980u, 0x0044098Cu, 0x00440994u, 0x0044099Cu, 0x004409B0u, 0x004430F0u, 0x00443120u, 0x00443130u, 0x00443170u, 0x00443180u,
        0x004431B0u, 0x004431C0u, 0x004431D0u, 0x004431E0u, 0x00443210u, 0x00443220u, 0x00443230u, 0x00443240u, 0x004440E4u, 0x0044416Cu,
        0x00444278u, 0x004443A0u, 0x00444964u, 0x00444AE0u, 0x0044808Cu, 0x0044815Cu, 0x00448310u, 0x00448458u, 0x00448868u, 0x004489D8u,
        0x00448AA4u, 0x00448C10u, 0x00448C90u, 0x00448CB8u, 0x00448CC0u, 0x00448D50u, 0x00448D78u, 0x00448E20u, 0x00448E48u, 0x00448EF0u,
        0x00448F18u, 0x00448FC8u, 0x00448FF0u, 0x00449110u, 0x004491A8u, 0x00449264u, 0x00449298u, 0x0044943Cu, 0x0044949Cu, 0x00449504u,
        0x00449694u, 0x004499A4u, 0x00449A14u, 0x00449A80u, 0x00449B7Cu, 0x00449C1Cu, 0x00449C70u, 0x00449D10u, 0x00449D28u, 0x00449D6Cu,
        0x00449D9Cu, 0x00449DE8u, 0x00449E18u, 0x00449E64u, 0x00449E94u, 0x00449F3Cu, 0x0044A3F8u, 0x0044A4A8u, 0x0044A538u, 0x0044A6B8u,
        0x0044A814u, 0x0044A820u, 0x0044B008u, 0x0044B258u, 0x0044B9A8u, 0x0044B9F4u, 0x0044BA30u, 0x0044BC58u, 0x0044BCFCu, 0x0044BF2Cu,
        0x0044BF3Cu, 0x0044BF78u, 0x0044BFB0u, 0x0044C0A0u, 0x0044C148u, 0x0045F1F0u, 0x0045F23Cu, 0x00467818u, 0x00467824u, 0x00467830u,
        0x004678FCu, 0x00467908u, 0x00467938u, 0x00472B94u, 0x00472C50u, 0x00472DF0u, 0x00472E0Cu, 0x00472E28u, 0x00472E68u, 0x0047D94Cu,
        0x0047DA3Cu, 0x0047DB60u, 0x0047DC10u, 0x0047DCC0u, 0x0047DD74u, 0x0047DE24u, 0x0047DEB0u, 0x0047DF60u, 0x0047DFD8u, 0x0047EA00u,
        0x0047EAB0u, 0x0047EC64u, 0x0047EDE4u, 0x0047EF60u, 0x0047EF7Cu, 0x0047F168u, 0x0047F28Cu, 0x0048D5D8u, 0x0048D5E0u, 0x0048D5E8u,
        0x0048D60Cu, 0x0048DAC4u, 0x0048DB2Cu, 0x0048DB70u, 0x0048DC5Cu, 0x0048DC6Cu, 0x0048DC74u, 0x0048DCB0u, 0x0048DD9Cu, 0x0048DDE8u,
        0x0049E11Cu, 0x0049E184u, 0x0049E20Cu, 0x0049E288u, 0x004A3144u, 0x004A3170u, 0x004A31B0u, 0x004A31F0u, 0x004A3308u, 0x004A335Cu,
        0x004A3388u, 0x004A33B4u, 0x004A3438u, 0x004A386Cu, 0x004A38A0u, 0x004A39FCu, 0x004A3AB4u, 0x004A3AC4u, 0x004A3B04u, 0x004A3B60u,
        0x004A3BE0u, 0x004A7544u, 0x004A75ECu, 0x004A7C40u, 0x004AC8B0u, 0x004ACB5Cu, 0x004ACBC4u, 0x004ACC2Cu, 0x004ACCACu, 0x004ACF80u,
        0x004AD07Cu, 0x004AD10Cu, 0x004AD16Cu, 0x004AD170u, 0x004AD994u, 0x004ADAF4u, 0x004ADB9Cu, 0x004ADC20u, 0x004ADC84u, 0x004ADD38u,
        0x004ADD9Cu, 0x004ADE0Cu, 0x004ADF64u, 0x004ADFBCu, 0x004AE040u, 0x004AE0A0u, 0x004AE178u, 0x004AE270u, 0x004AE27Cu, 0x004AE2ECu,
        0x004AE334u, 0x004AE37Cu, 0x004AE3E0u, 0x004AE4C8u, 0x004AE4D4u, 0x004AE4E0u, 0x004AE5F8u, 0x004AE610u, 0x004AE61Cu, 0x004AE628u,
        0x004AE634u, 0x004AE640u, 0x004AE64Cu, 0x004AE658u, 0x004AE798u, 0x004AE7A4u, 0x004AE7B0u, 0x004AE7BCu, 0x004AE7C8u, 0x004AE7E0u,
        0x004AE7F4u, 0x004AE89Cu, 0x004AE93Cu, 0x004AE9ECu, 0x004AEA9Cu, 0x004AEB4Cu, 0x004AF0CCu, 0x004AF2DCu, 0x004AF4ECu, 0x004AF59Cu,
        0x004AF7ACu, 0x004AF85Cu, 0x004AF90Cu, 0x004AF9BCu, 0x004AFAACu, 0x004AFE40u, 0x004B4F00u, 0x004B4F10u, 0x004B4F20u, 0x004B4F4Cu,
        0x004B4F5Cu, 0x004B4F6Cu, 0x004B4F7Cu, 0x004B4F8Cu, 0x004B86C8u, 0x004B88D8u, 0x004B8988u, 0x004B8A38u, 0x004B8AE8u, 0x004B8F08u,
        0x004B8FB8u, 0x004B9538u, 0x004B9958u, 0x004B9A08u, 0x004B9AB8u, 0x004B9B68u, 0x004C4384u, 0x004C4394u, 0x004C43A4u, 0x004C4AC0u,
        0x004C4B70u, 0x004C4EE0u, 0x004C4F90u, 0x004C53B0u, 0x004C6CFCu, 0x004C6D6Cu, 0x004C6DB4u, 0x004C6DC0u, 0x004C6DCCu, 0x004C6DD8u,
        0x004C6DE4u, 0x004C6DF0u, 0x004C6DFCu, 0x004C6E08u, 0x004C6E14u, 0x004C6E20u, 0x004C6E2Cu, 0x004C6E38u, 0x004C6E44u, 0x004C6E50u,
        0x004C6E5Cu, 0x004C6E68u, 0x004C700Cu, 0x004C70BCu, 0x004C716Cu, 0x004C721Cu, 0x004C72CCu, 0x004C737Cu, 0x004C742Cu, 0x004C8504u,
        0x004C85B4u, 0x004C8664u, 0x004C8714u, 0x004C87C4u, 0x004C8874u, 0x004C8AA8u, 0x004CB1E4u, 0x004CB300u, 0x004CB5A0u, 0x004CB5D4u,
        0x004D0470u, 0x004D11FCu, 0x004D120Cu, 0x004D121Cu, 0x004D12F8u, 0x004D1428u, 0x004D14A8u, 0x004D1534u, 0x004D161Cu, 0x004D1824u,
        0x004D1934u, 0x004D1A40u, 0x004D1A58u, 0x004D1A60u, 0x004D1A74u, 0x004D1B38u, 0x004D1C34u, 0x004D1D04u, 0x004D254Cu, 0x004D255Cu,
        0x004D256Cu, 0x004D26C8u, 0x004D27DCu, 0x004D28A0u, 0x004D2AE4u, 0x004D2B44u, 0x004D2BE8u, 0x004D2C08u, 0x004D2C80u, 0x004D2C9Cu,
        0x004D2CACu, 0x004D2CCCu, 0x004D2CDCu, 0x004D2CECu, 0x004D2CFCu, 0x004D2D0Cu, 0x004D2D20u, 0x004D2D30u, 0x004D2D40u, 0x004D2D50u,
        0x004D2D60u, 0x004D2D70u, 0x004D2D80u, 0x004D2E08u, 0x004D2E50u, 0x004D57FCu, 0x004D5918u, 0x004D5A0Cu, 0x004D5A18u, 0x004D5A24u,
        0x004D5A30u, 0x004D5A3Cu, 0x004D5A48u, 0x004D5A54u, 0x004D5C5Cu, 0x004D5C68u, 0x004D5C98u, 0x004D5CC8u, 0x004D7804u, 0x004D7814u,
        0x004D7824u, 0x004EDA34u, 0x004EDA44u, 0x004EDA54u, 0x004EDA64u, 0x004EDA74u, 0x004EDA84u, 0x004EDA9Cu, 0x004EDAB8u, 0x004EDAD4u,
        0x004EDAE0u, 0x004EDAECu, 0x004EDBA0u, 0x004F1908u, 0x004F1910u, 0x004F191Cu, 0x004F1928u, 0x004F1988u, 0x004F1A00u, 0x004F1A08u,
        0x004F1A58u, 0x004F1A78u, 0x004F1A9Cu, 0x004F1ACCu, 0x004F1B0Cu, 0x004F1B44u, 0x004F1B90u, 0x004F1BD8u, 0x004F1F44u, 0x004F1FA4u,
        0x004F1FF4u, 0x004F2034u, 0x004F2044u, 0x004F2160u, 0x004F4AC8u, 0x004F4CA4u, 0x004F764Cu, 0x004F7654u, 0x004F765Cu, 0x004F7664u,
        0x004F766Cu, 0x004F7674u, 0x004F767Cu, 0x004F7684u, 0x004F768Cu, 0x004F7694u, 0x004F769Cu, 0x004F76A4u, 0x004F76ACu, 0x004F76B0u,
        0x004F8F98u, 0x004F8FA4u, 0x004F8FBCu, 0x004F900Cu, 0x004F9018u, 0x004F9030u, 0x004F905Cu, 0x004FC070u, 0x004FC0C4u, 0x004FC0D4u,
        0x004FC104u, 0x004FC114u, 0x0050A9B0u, 0x0050A9B8u, 0x0050A9C0u, 0x0050A9C8u, 0x0050A9D0u, 0x0050A9D8u, 0x0050A9E0u, 0x0050A9E8u,
        0x0050A9F0u, 0x0050A9F8u, 0x0050D30Cu, 0x0050D458u, 0x0050D4C0u, 0x0050D4F8u, 0x0050D54Cu, 0x0050D564u, 0x0050D574u, 0x00510500u,
        0x00510508u, 0x00510510u, 0x00510518u, 0x00510520u, 0x00510528u, 0x00510530u, 0x00510538u, 0x0052B624u, 0x0052B638u, 0x0052B650u,
        0x0052B664u, 0x0052B680u, 0x0052D23Cu, 0x0052D248u, 0x0052D254u, 0x0052D260u, 0x0052D268u, 0x0052D2E0u, 0x0052D2ECu, 0x0052D2F8u,
        0x0052D304u, 0x0052D30Cu, 0x0052D56Cu, 0x0052D578u, 0x0052D588u, 0x0052D594u, 0x0052D5A0u, 0x0052D5A8u, 0x0052DA90u, 0x0052DA98u,
        0x0052DAA0u, 0x0052DAA8u, 0x0052DAB0u, 0x0052DAB4u, 0x0052DC00u, 0x0052DC08u, 0x0052DC10u, 0x0052DC18u, 0x0052DC20u, 0x0052DC24u,
        0x0052F2E4u, 0x0052F2F0u, 0x0052F2FCu, 0x0052F308u, 0x0052F310u, 0x0052FB5Cu, 0x0052FB6Cu, 0x0052FB7Cu, 0x0052FB8Cu, 0x0052FB94u,
        0x0052FBA0u, 0x00532B04u, 0x00532B18u, 0x00532B2Cu, 0x00532B40u, 0x00532B68u, 0x00532DDCu, 0x00532DF0u, 0x00532E04u, 0x00532E2Cu,
        0x00532E40u, 0x00532E54u, 0x00532E68u, 0x0053CBC8u, 0x0053CBE0u, 0x0053CBF8u, 0x0053CC10u, 0x0053CF38u, 0x0053CF40u, 0x0053CF48u,
        0x0053CF4Cu, 0x0054B100u, 0x0054B108u, 0x0054B110u, 0x0054B118u, 0x0054B508u, 0x0054B510u, 0x0054B518u, 0x0054B520u, 0x0054B870u,
        0x0054B878u, 0x0054B880u, 0x0054B888u, 0x0054BC78u, 0x0054BC80u, 0x0054BC88u, 0x0054BC90u, 0x0054C008u, 0x0054C010u, 0x0054C018u,
        0x0054C020u, 0x0054C4E8u, 0x0054C4F0u, 0x0054C4F8u, 0x0054C500u, 0x0054CA28u, 0x0054CA30u, 0x0054CA38u, 0x0054CA40u, 0x0054CF08u,
        0x0054CF10u, 0x0054CF18u, 0x0054CF20u, 0x0054EB48u, 0x0054EB5Cu, 0x0054EB70u, 0x0054EB84u, 0x0054EB98u, 0x0054EBACu, 0x0054EBC0u,
        0x0054EBD4u, 0x0054EBE8u, 0x0054EBFCu, 0x0054EC10u, 0x0054EC24u, 0x0054EC38u, 0x0054EC4Cu, 0x0054F0A0u, 0x0054F0F8u, 0x0054F170u,
        0x0054F218u, 0x0054F2C8u, 0x0054F398u, 0x00557E74u, 0x00557E88u, 0x00557EA4u, 0x00557EC0u, 0x00557EDCu, 0x005585F8u, 0x00558608u,
        0x00558664u, 0x00558674u, 0x00558688u, 0x005586B8u, 0x005586D0u, 0x005586E4u, 0x0055AB00u, 0x0055AB40u, 0x0055ADDCu, 0x0055B0C4u,
        0x0055B394u, 0x0055B4E8u, 0x0055B500u, 0x0055B520u, 0x0055B538u, 0x0055B594u, 0x0055B5CCu, 0x0055B704u, 0x0055B844u, 0x0055B8ECu,
        0x0055BAFCu, 0x0055BDDCu, 0x0055C0F8u, 0x0055C1E4u, 0x0055C318u, 0x0055C424u, 0x0055C548u, 0x0055C5F8u, 0x0055C6E0u, 0x0055C8C4u,
        0x0055CB74u, 0x0055D764u, 0x0055D770u, 0x0055D788u, 0x0055D79Cu, 0x0055D7B8u, 0x0055D8E4u, 0x0055D8ECu, 0x0055D8FCu, 0x0055D944u,
        0x0055D958u, 0x0055DA84u, 0x0055DAFCu, 0x0055DB18u, 0x0055DB64u, 0x0055DB70u, 0x0055DC40u, 0x0055DD38u, 0x0055DE4Cu, 0x0055DE5Cu,
        0x00560538u, 0x00560578u, 0x00560588u, 0x00560598u, 0x005605B4u, 0x005605ECu, 0x0056061Cu, 0x0056062Cu, 0x0056063Cu, 0x00560654u,
        0x00560690u, 0x00560744u, 0x00560764u, 0x00560784u, 0x005607B8u, 0x0057BE80u, 0x0057C19Cu, 0x0057C1B8u, 0x0057C1D4u, 0x0057C1F0u,
        0x0057C600u, 0x0057C61Cu, 0x0057CCC0u, 0x0057CCD0u, 0x0057CCE0u, 0x0057CCF0u, 0x0057CD00u, 0x0057E810u, 0x0057E814u, 0x0057ED94u,
        0x0057ED98u, 0x00582F2Cu, 0x00582FF0u, 0x0058307Cu, 0x00583134u, 0x00583238u, 0x0058334Cu, 0x00583450u, 0x00585384u, 0x0058538Cu,
        0x00585398u, 0x005853A0u, 0x005853A8u, 0x005853F4u, 0x00586350u, 0x005863FCu, 0x0058641Cu, 0x00591244u, 0x00591300u, 0x00591320u,
        0x00591378u, 0x005913D8u, 0x005913FCu, 0x00591464u, 0x00591478u, 0x00593824u, 0x0059382Cu, 0x00593834u, 0x0059383Cu, 0x00593844u,
        0x0059384Cu, 0x005948B8u, 0x005948C0u, 0x005948C8u, 0x005948D0u, 0x005948D8u, 0x005948E0u, 0x005948E8u, 0x005C4B30u, 0x005C4B9Cu,
        0x005C4BA4u, 0x005C4BACu, 0x005C4BB4u, 0x005C4BBCu, 0x005C4BD0u, 0x005C4BD4u, 0x005C4BE4u, 0x005C4BFCu, 0x005C4C00u, 0x005C4C18u,
        0x005C4C30u, 0x005C4C3Cu, 0x005C4C44u, 0x005C4C68u, 0x005C4C74u, 0x005C4C90u, 0x005C4CD8u, 0x005C4CE0u, 0x005C531Cu, 0x005C5328u,
        0x005C533Cu, 0x005C5350u, 0x005C53ACu, 0x005C5A60u, 0x005C6828u, 0x005C6830u, 0x005C6848u, 0x005C6850u, 0x005C6854u, 0x005C6A6Cu,
        0x005C8884u, 0x005C889Cu, 0x005C88A4u, 0x005C88ACu, 0x005C88C4u, 0x005C88CCu, 0x005C88D8u, 0x005C894Cu, 0x005C8954u, 0x005C8988u,
        0x005C8990u, 0x005C8998u, 0x005C89ACu, 0x005C89B4u, 0x005C89E0u, 0x005C89E4u, 0x005C8A34u, 0x005C8B60u, 0x005C8BC8u, 0x005C8BCCu,
        0x005C8C0Cu, 0x005C8C30u, 0x005C8C94u, 0x005C8C98u, 0x005C8CD8u, 0x005C8CE4u, 0x005C8ED8u, 0x005C9BACu, 0x005C9BC4u, 0x005C9BCCu,
        0x005C9BD4u, 0x005C9BECu, 0x005C9BF4u, 0x005C9C00u, 0x005C9C74u, 0x005C9C7Cu, 0x005C9CB0u, 0x005C9CB8u, 0x005C9CCCu, 0x005C9CD4u,
        0x005C9D00u, 0x005C9D04u, 0x005C9D54u, 0x005C9DBCu, 0x005C9DC0u, 0x005C9E00u, 0x005C9E24u, 0x005C9E84u, 0x005C9E88u, 0x005C9EC8u,
        0x005C9ED4u, 0x005CA0CCu, 0x005D4C5Cu, 0x005D4C70u, 0x005D4C80u, 0x005D4CA8u, 0x005D4CC4u, 0x005D4D14u, 0x005D4D34u, 0x005D4D7Cu,
        0x005D4DACu, 0x005D4DC8u, 0x005D4DE4u, 0x005D4E4Cu, 0x005D4EB4u, 0x005D4F18u, 0x0060EB9Cu, 0x0060EBD8u, 0x0060EBE0u, 0x0060EBF4u,
        0x0060F4B4u, 0x0060F4C0u, 0x0060F4CCu, 0x0060F4D8u, 0x0060F4E4u, 0x0060F500u,
    };

    uint32_t fnr3PreferEnclosingFunctions()
    {
        const uint32_t count = g_ps2RecompiledFunctionTableSlotCount;
        std::unordered_map<PS2Runtime::RecompiledFunction, uint32_t> slotsPerFunction;
        slotsPerFunction.reserve(200000u);
        for (uint32_t i = 0u; i < count; ++i)
        {
            if (g_ps2RecompiledFunctionTable[i] != nullptr)
            {
                ++slotsPerFunction[g_ps2RecompiledFunctionTable[i]];
            }
        }

        const uint32_t *const excludedBegin = std::begin(kFnr3NotResumeSlices);
        const uint32_t *const excludedEnd = std::end(kFnr3NotResumeSlices);
        uint32_t fixed = 0u;
        PS2Runtime::RecompiledFunction enclosing = nullptr;
        uint32_t enclosingLastSlot = 0u;
        std::vector<uint32_t> pending; // single-slot functions seen since `enclosing`
        for (uint32_t i = 0u; i < count; ++i)
        {
            const PS2Runtime::RecompiledFunction current = g_ps2RecompiledFunctionTable[i];
            if (current == nullptr)
            {
                continue;
            }
            if (slotsPerFunction[current] >= 2u)
            {
                // FNR3-SLICE: only a function registered at every instruction around the slices
                // (no empty slots in between) has a resume case for each of them. A sparsely
                // registered function (e.g. FUN_00225068, whose switch skips 0x225300) would start
                // over from its first instruction instead, and FNR3 looped forever in a fight.
                const bool dense = (i - enclosingLastSlot - 1u) == pending.size();
                if (current == enclosing && dense)
                {
                    for (const uint32_t slot : pending)
                    {
                        const uint32_t address = g_ps2RecompiledFunctionTableBase + slot * 4u;
                        if (!std::binary_search(excludedBegin, excludedEnd, address))
                        {
                            g_ps2RecompiledFunctionTable[slot] = current;
                            ++fixed;
                        }
                    }
                }
                pending.clear();
                enclosing = current;
                enclosingLastSlot = i;
            }
            else if (enclosing != nullptr)
            {
                pending.push_back(i);
            }
        }
        return fixed;
    }

    void applyFnr3CdvdOverrides(PS2Runtime &runtime)
    {
        {
            const uint32_t fixed = fnr3PreferEnclosingFunctions();
            std::cerr << "[fnr3:table] resume slices redirected to their enclosing function: " << fixed << std::endl;
        }
        fnr3ConfigureCdImage();

        static const Bind binds[] = {
            {0x005BAF88u, "sceCdInit"},
            {0x005BBCF8u, "sceCdMmode"},
            {0x005BAC70u, "sceCdSync"},
            {0x005BAD10u, "sceCdSyncS"},
            {0x005BAA60u, "sceCdSearchFile"},
            {0x005BA760u, "sceCdLayerSearchFile"},
            {0x005BB488u, "sceCdDiskReady"},
            {0x005BB270u, "sceCdDiskReady"},
            {0x005BB948u, "sceCdGetError"},
            {0x005BB9E0u, "sceCdStatus"},
            {0x005BBDF0u, "sceCdReadClock"},
            {0x005BBEB0u, "sceCdTrayReq"},
            {0x005BB920u, "sceCdGetDiskType"},
            {0x005BB888u, "sceCdGetDiskType"},
        };

        int ok = 0;
        for (const Bind &b : binds)
        {
            if (ps2_game_overrides::bindAddressHandler(runtime, b.address, b.handler))
            {
                ++ok;
                fnr3WrapHost(runtime, b.address);
            }
            else
                std::cerr << "[fnr3:cdvd] FAILED to bind " << b.handler << " at 0x" << std::hex
                          << b.address << std::dec << std::endl;
        }

        if (runtime.replaceFunction(0x005BB6A8u, &fnr3CdRead)) // sceCdRead + "read finished" callback
            ++ok;
        if (runtime.replaceFunction(0x005BBB70u, &fnr3CdReadDvdDualInfo))
            ++ok;
        if (runtime.replaceFunction(0x005BA158u, &fnr3CdCallback)) // sceCdCallback
            ++ok;
        if (runtime.replaceFunction(0x005ABCF8u, &fnr3SifStopModule))         // sceSifStopModule
            ++ok;
        if (runtime.replaceFunction(0x005ABF00u, &fnr3SifUnloadModule))       // sceSifUnloadModule
            ++ok;
        if (runtime.replaceFunction(0x005ABF90u, &fnr3SifSearchModuleByName)) // sceSifSearchModuleByName
            ++ok;
        if (runtime.replaceFunction(0x005B8BF8u, &fnr3UsbKbInit))             // sceUsbKbInit
            ++ok;
        g_fnr3OrigTickWalker = runtime.lookupFunction(0x00501E30u);
        if (g_fnr3OrigTickWalker && runtime.replaceFunction(0x00501E30u, &fnr3TickWalker)) // callback-list walker
            ++ok;
        if (runtime.replaceFunction(0x005BAD80u, &fnr3CdCheckCmdFail)) // S-command connect
            ++ok;
        if (runtime.replaceFunction(0x005BAA80u, &fnr3CdCheckCmdFail)) // N-command connect
            ++ok;

        for (uint32_t address : {0x005BB6A8u, 0x005BBB70u, 0x005BA158u, 0x005ABCF8u, 0x005ABF00u, 0x005ABF90u,
                                 0x005B8BF8u, 0x005BAD80u, 0x005BAA80u})
            fnr3WrapHost(runtime, address); // not 0x501E30: that one runs the recompiled function
        std::cerr << "[fnr3:cdvd] host functions with return wrapper: " << g_fnr3HostFunctions.size() << std::endl;

        std::cerr << "[fnr3:cdvd] disc library bindings applied: " << ok << " of "
                  << (sizeof(binds) / sizeof(binds[0]) + 10) << std::endl;
    }
}

PS2_REGISTER_GAME_OVERRIDE("Fight Night Round 3 (USA) disc library",
                           "SLUS_213.83",
                           0x00100008u,
                           0u,
                           &applyFnr3CdvdOverrides);
