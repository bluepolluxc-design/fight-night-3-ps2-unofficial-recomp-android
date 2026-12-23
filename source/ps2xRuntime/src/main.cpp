#include "ps2_runtime.h"
#include "games_database.h"
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#endif

#ifdef _DEBUG
#include "ps2_log.h"
#endif

#include <iostream>
#include <string>
#include <filesystem>
#include <exception>
#include <algorithm>
#include <cstdlib>

#if defined(__ANDROID__)
#include <android/log.h>
#include <unistd.h>
#include <thread>
#include <cstdio>
#include <cstring>
#include <csignal> // FNR3-ANDROID
#include <cinttypes>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ucontext.h>
#include <unwind.h>
#endif

namespace
{
#if defined(__ANDROID__)
    int g_logcatPipeFds[2]{-1, -1};
    std::thread g_logcatThread;

    // FNR3-ANDROID: a crash writes where it happened into the report file (PS2X_LOG_FILE).
    int g_reportFile = -1;

    void crashLine(const char *text, uintptr_t address)
    {
        char line[256];
        Dl_info info{};
        int n = 0;
        if (address && dladdr(reinterpret_cast<void *>(address), &info) && info.dli_fname)
        {
            const char *name = std::strrchr(info.dli_fname, '/');
            n = std::snprintf(line, sizeof(line), "%s %s+0x%" PRIxPTR " %s\n", text, name ? name + 1 : info.dli_fname,
                              address - reinterpret_cast<uintptr_t>(info.dli_fbase), info.dli_sname ? info.dli_sname : "");
        }
        else
            n = std::snprintf(line, sizeof(line), "%s 0x%" PRIxPTR "\n", text, address);
        n = n < static_cast<int>(sizeof(line)) ? n : static_cast<int>(sizeof(line)) - 1;
        if (g_reportFile >= 0)
            (void)!write(g_reportFile, line, static_cast<size_t>(n));
        __android_log_write(ANDROID_LOG_ERROR, "ps2x", line);
    }

    void crashHandler(int number, siginfo_t *info, void *context)
    {
        std::signal(number, SIG_DFL);
        char text[64];
        std::snprintf(text, sizeof(text), "[crash] signal %d at address", number);
        crashLine(text, reinterpret_cast<uintptr_t>(info ? info->si_addr : nullptr));
#if defined(__aarch64__)
        const auto *u = static_cast<ucontext_t *>(context);
        crashLine("[crash] pc", u->uc_mcontext.pc);
        crashLine("[crash] lr", u->uc_mcontext.regs[30]);
#endif
        int depth = 0;
        _Unwind_Backtrace([](_Unwind_Context *frame, void *count) -> _Unwind_Reason_Code
                          {
                              crashLine("[crash] from", _Unwind_GetIP(frame));
                              return ++*static_cast<int *>(count) < 40 ? _URC_NO_REASON : _URC_END_OF_STACK; }, &depth);
        raise(number);
    }

    void startReport()
    {
        if (const char *path = std::getenv("PS2X_LOG_FILE"); path && path[0])
            g_reportFile = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
        static char s_stack[64 << 10];
        stack_t stack{};
        stack.ss_sp = s_stack;
        stack.ss_size = sizeof(s_stack);
        sigaltstack(&stack, nullptr);
        for (const int number : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT})
        {
            struct sigaction action{};
            action.sa_sigaction = crashHandler;
            action.sa_flags = SA_SIGINFO | SA_ONSTACK;
            sigaction(number, &action, nullptr);
        }
    }

    void stopLogcatRedirect()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        if (g_logcatPipeFds[1] >= 0)
        {
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
        }
        if (g_logcatThread.joinable())
        {
            g_logcatThread.join();
        }
    }

    void redirectStdioToLogcat()
    {
        if (pipe(g_logcatPipeFds) != 0)
        {
            return;
        }

        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        dup2(g_logcatPipeFds[1], STDOUT_FILENO);
        dup2(g_logcatPipeFds[1], STDERR_FILENO);

        g_logcatThread = std::thread([]()
                                     {
                                         FILE *reader = fdopen(g_logcatPipeFds[0], "r");
                                         if (!reader)
                                         {
                                             return;
                                         }
                                         char line[1024];
                                         size_t written = 0; // FNR3-ANDROID
                                         while (fgets(line, sizeof(line), reader))
                                         {
                                             if (g_reportFile >= 0 && written < (24u << 20))
                                             {
                                                 written += std::strlen(line);
                                                 (void)!write(g_reportFile, line, std::strlen(line));
                                             }
                                             size_t len = std::strlen(line);
                                             if (len > 0 && line[len - 1] == '\n')
                                             {
                                                 line[len - 1] = '\0';
                                             }
                                             __android_log_write(ANDROID_LOG_INFO, "ps2x", line);
                                         }
                                         fclose(reader);
                                         g_logcatPipeFds[0] = -1;
                                     });
        if (std::atexit(stopLogcatRedirect) != 0)
        {
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
            if (g_logcatThread.joinable())
            {
                g_logcatThread.join();
            }
        }
    }
#endif

    void setupTerminateLogger() // to help on release build crashs
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
                               std::abort(); });
    }

    std::string normalizeGameId(const std::string &folderName)
    {
        std::string result = folderName;

        size_t underscore = result.find('_');
        if (underscore != std::string::npos)
            result[underscore] = '-';

        size_t dot = result.find('.');
        if (dot != std::string::npos)
            result.erase(dot, 1);

        std::ranges::transform(result, result.begin(), [](unsigned char character)
                               { return static_cast<char>(std::toupper(character)); });

        return result;
    }

    std::filesystem::path getExecutablePath(int argc, char *argv[])
    {
        if (argc >= 2 && argv[1] && argv[1][0] != '\0')
        {
            std::cout << "Using argv boot path" << std::endl;
            return std::filesystem::path(argv[1]);
        }
#if defined(__ANDROID__)
        if (const char *elf = std::getenv("PS2X_BOOT_ELF"); elf && elf[0]) // FNR3-ANDROID
            return std::filesystem::path(elf);
#endif
#if defined(PS2X_DEFAULT_BOOT_ELF)
        std::cout << "Using default boot file" << std::endl;
        const std::filesystem::path configuredPath = std::filesystem::path(PS2X_DEFAULT_BOOT_ELF);
#if defined(PLATFORM_VITA)
        return configuredPath;
#endif
        if (configuredPath.is_absolute())
        {
            return configuredPath;
        }
        return (std::filesystem::current_path() / configuredPath).lexically_normal();
#else
        throw std::runtime_error("Unable to determine executable path. Pass the guest ELF as argv[1] or define PS2X_DEFAULT_BOOT_ELF.");
#endif
    }
}

int main(int argc, char *argv[])
{
#if defined(__ANDROID__)
    startReport(); // FNR3-ANDROID
    redirectStdioToLogcat();
#endif
    setupTerminateLogger();

    try
    {
        std::filesystem::path pathObj = getExecutablePath(argc, argv);

        std::string filePathStr = pathObj.string();
        std::string elfName = pathObj.filename().string();
        std::string normalizedId = normalizeGameId(elfName);

        std::string windowTitle = "PS2-Recomp | ";
        const char *gameName = getGameName(normalizedId);
        if (elfName == "SLUS_213.83") // FNR3
            windowTitle = "Fight Night 3";
        else

#if !defined(PLATFORM_VITA)
        if (gameName)
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
#endif
        {
            windowTitle += elfName;
        }

        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        // This hook is to prevent leak rlimgui deps to recompiler etc
        PS2DebugPanel debugPanel;
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->initialize();
            },
            [](PS2Runtime &rt, void *userData)
            {
                static_cast<PS2DebugPanel *>(userData)->draw(rt);
            },
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->shutdown();
            },
            &debugPanel);
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }

        runtime.run();

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        std::cout.flush();
        std::cerr.flush();
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
