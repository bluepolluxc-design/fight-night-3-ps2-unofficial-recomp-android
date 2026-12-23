#pragma once
// FNR3-ANDROID: what the phone needs besides the shared code: touch controls, pausing, a GL context for the
// drawing thread and a report when something goes wrong. Touch and pausing are in ps2_pad.cpp, the rest is here.
#include <cstdint>
#if defined(__ANDROID__)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <algorithm>
#include <atomic>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

class PS2Runtime;
namespace fnr3android
{
    // Main loop, once per picture: reads the fingers and draws the buttons (between BeginDrawing and EndDrawing).
    void touchFrame(uint64_t vsyncTick);
    // Pressed buttons (PS2 bits, 1 = pressed) and the sticks: lx | ly << 8 | rx << 16 | ry << 24.
    uint16_t touchButtons();
    uint32_t touchSticks();
    // A controller is connected and in use: the buttons on the screen are gone.
    bool controller();
    void setController(bool connected);
    void testArrange(bool on);
    // Game thread: waits while the app is in the background (the main loop stands still then).
    void waitWhilePaused();
#if defined(__ANDROID__)
    // FNR3-CORES: a phone has a few fast cores and several slow ones (ours: 2 fast, 6 slow), and the system kept moving our
    // three busy threads between them: whenever the game's thread sat on a slow core the game ran slow for a moment.
    // Plan, from the cores' top speeds: GAME alone on the fastest core, GFX on the second fastest, GL anywhere but the
    // game's core, UI (little work) on the others. PS2X_PIN=0 turns the plan off; PS2X_CORES_<name> (hexadecimal) replaces it.
    struct CorePlan
    {
        unsigned long game = 0, gfx = 0, gl = 0, ui = 0;
        int first = -1, second = -1;
    };
    inline const CorePlan &corePlan()
    {
        static const CorePlan plan = []
        {
            CorePlan p;
            const char *pin = std::getenv("PS2X_PIN");
            long speed[32] = {};
            int order[32], count = 0;
            unsigned long all = 0;
            for (int i = 0; i < 32; ++i)
            {
                char path[96];
                std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
                if (FILE *f = std::fopen(path, "r"))
                {
                    if (std::fscanf(f, "%ld", &speed[i]) == 1 && speed[i] > 0)
                    {
                        order[count++] = i;
                        all |= 1ul << i;
                    }
                    std::fclose(f);
                }
            }
            for (int a = 0; a < count; ++a) // fastest first; of equals the higher number
                for (int b = a + 1; b < count; ++b)
                    if (speed[order[b]] > speed[order[a]] || (speed[order[b]] == speed[order[a]] && order[b] > order[a]))
                        std::swap(order[a], order[b]);
            if (count >= 2)
            {
                p.first = order[0];
                p.second = order[1];
            }
            if (count >= 4 && speed[order[0]] != speed[order[count - 1]] && !(pin && pin[0] == '0'))
            {
                p.game = 1ul << order[0];
                p.gfx = 1ul << order[1];
                p.gl = all & ~p.game;
                p.ui = all & ~(p.game | p.gfx);
            }
            std::fprintf(stderr, "[fnr3:android] cores: %d, fastest %d (%ld MHz) and %d (%ld MHz), slowest %ld MHz, plan game %lx gfx %lx gl %lx ui %lx\n", count,
                         p.first, p.first >= 0 ? speed[p.first] / 1000 : 0, p.second, p.second >= 0 ? speed[p.second] / 1000 : 0,
                         count ? speed[order[count - 1]] / 1000 : 0, p.game, p.gfx, p.gl, p.ui);
            return p;
        }();
        return plan;
    }
    struct Worker
    {
        char name[8];
        pid_t tid;
        pthread_t thread;
        double cpu;
    };
    inline Worker g_workers[6] = {};
    inline std::atomic<int> g_workerCount{0};

    // First thing on each of the busy threads (GAME, GFX, GL, UI): more priority and its cores.
    inline void startWorker(const char *name)
    {
        if (std::strcmp(name, "UI") != 0)
            setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), -10);
        const CorePlan &plan = corePlan();
        const char *cores = std::getenv((std::string("PS2X_CORES_") + name).c_str());
        const unsigned long mask = cores ? std::strtoul(cores, nullptr, 16)
                                         : !std::strcmp(name, "GAME") ? plan.game : !std::strcmp(name, "GFX") ? plan.gfx : !std::strcmp(name, "GL") ? plan.gl : plan.ui;
        if (mask)
        {
            cpu_set_t set;
            CPU_ZERO(&set);
            for (int i = 0; i < 32; ++i)
                if (mask >> i & 1ul)
                    CPU_SET(i, &set);
            if (sched_setaffinity(0, sizeof(set), &set) != 0)
                std::perror("[fnr3:android] cores");
        }
        if (const int slot = g_workerCount.fetch_add(1); slot < 6)
        {
            std::snprintf(g_workers[slot].name, sizeof(g_workers[slot].name), "%s", name);
            g_workers[slot].tid = gettid();
            g_workers[slot].thread = pthread_self();
        }
        std::fprintf(stderr, "[fnr3:android] thread %s = %d, cores %lx, priority %d\n", name, gettid(), mask, getpriority(PRIO_PROCESS, static_cast<id_t>(gettid())));
    }

    // For the speed log: what each busy thread used of the last `seconds`, the core it is on, and how fast the fast cores
    // may run right now (a hot phone lowers that).
    inline std::string threadReport(double seconds)
    {
        std::string text;
        char part[128];
        const int n = std::min(g_workerCount.load(), 6);
        for (int i = 0; i < n; ++i)
        {
            Worker &w = g_workers[i];
            clockid_t clock;
            timespec t{};
            double cpu = w.cpu;
            if (pthread_getcpuclockid(w.thread, &clock) == 0 && clock_gettime(clock, &t) == 0)
                cpu = static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9;
            int core = -1;
            std::snprintf(part, sizeof(part), "/proc/self/task/%d/stat", static_cast<int>(w.tid));
            if (FILE *f = std::fopen(part, "r"))
            {
                char line[512] = {};
                if (std::fgets(line, sizeof(line), f))
                    if (const char *at = std::strrchr(line, ')'))
                    {
                        int field = 2; // the name was field 2; the core is field 39
                        for (++at; *at && field < 39; ++at)
                            if (*at == ' ' && at[1] != ' ' && ++field == 39)
                                core = std::atoi(at + 1);
                    }
                std::fclose(f);
            }
            std::snprintf(part, sizeof(part), "%s%s %.0f%% on %d", i ? ", " : "", w.name, seconds > 0.0 ? (cpu - w.cpu) * 100.0 / seconds : 0.0, core);
            w.cpu = cpu;
            text += part;
        }
        const CorePlan &plan = corePlan();
        for (const int core : {plan.first, plan.second, 0})
        {
            if (core < 0)
                continue;
            long now = 0, limit = 0;
            for (int k = 0; k < 2; ++k)
            {
                std::snprintf(part, sizeof(part), "/sys/devices/system/cpu/cpu%d/cpufreq/%s", core, k ? "scaling_max_freq" : "scaling_cur_freq");
                if (FILE *f = std::fopen(part, "r"))
                {
                    if (std::fscanf(f, "%ld", k ? &limit : &now) != 1)
                        (k ? limit : now) = 0;
                    std::fclose(f);
                }
            }
            std::snprintf(part, sizeof(part), " | core %d: %ld MHz, limit %ld", core, now / 1000, limit / 1000);
            text += part;
        }
        if (FILE *f = std::fopen("/sys/class/power_supply/battery/temp", "r"))
        {
            long tenths = 0;
            if (std::fscanf(f, "%ld", &tenths) == 1)
            {
                std::snprintf(part, sizeof(part), " | battery %.1f C", static_cast<double>(tenths) / 10.0);
                text += part;
            }
            std::fclose(f);
        }
        return text;
    }
#endif
}
