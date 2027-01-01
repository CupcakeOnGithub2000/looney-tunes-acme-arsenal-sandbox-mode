// Fatal-signal reporting. Prints the host fault address, the matching guest
// address when it falls inside the 4 GiB guest space, a hint, and a backtrace.
// The executable is linked with ENABLE_EXPORTS, so frames show sub_XXXXXXXX.
#include "runtime/crash.h"
#include "runtime/guest.h"
#include "runtime/thread.h"

#include <csignal>
#include <cstdio>
#include <cstring>
#include <execinfo.h>
#include <unistd.h>

namespace acme
{
    namespace
    {
        void Handler(int sig, siginfo_t* info, void*)
        {
            const uintptr_t fault = reinterpret_cast<uintptr_t>(info->si_addr);
            const uintptr_t base = reinterpret_cast<uintptr_t>(g_base);

            std::fprintf(stderr, "\n==== %s on guest thread %u ====\n", strsignal(sig), CurrentGuestThreadId());
            if (sig == SIGSEGV || sig == SIGBUS)
            {
                std::fprintf(stderr, "host fault address %p\n", info->si_addr);
                if (g_base != nullptr && fault >= base && fault < base + PPC_MEMORY_SIZE)
                {
                    const uint32_t guest = uint32_t(fault - base);
                    std::fprintf(stderr, "guest address      0x%08X\n", guest);
                    if (guest < 0x10000)
                        std::fprintf(stderr, "hint: guest NULL-pointer access. Usually an import stub returned 0 "
                                             "where the game expected an object/pointer; check the last "
                                             "'unimplemented import' lines above.\n");
                    else if (guest >= 0x7FC00000 && guest < 0x80000000)
                        std::fprintf(stderr, "hint: GPU MMIO range (0x7FC8xxxx). The game is talking to the Xenos "
                                             "registers directly; D3D must be replaced for this path.\n");
                    else if (guest >= PPC_IMAGE_BASE + PPC_IMAGE_SIZE && guest < PPC_IMAGE_BASE + PPC_IMAGE_SIZE + PPC_CODE_SIZE * 2)
                        std::fprintf(stderr, "hint: inside the function table. An indirect call to a garbage target.\n");
                }
                else if (g_base != nullptr && fault >= base + PPC_MEMORY_SIZE && fault < base + PPC_MEMORY_SIZE * 2)
                {
                    std::fprintf(stderr, "hint: past the end of guest memory: a PPC_LOOKUP_FUNC on an address below "
                                         "PPC_CODE_BASE or an unsigned wrap in guest pointer math.\n");
                }
            }
            else if (sig == SIGTRAP)
            {
                std::fprintf(stderr, "hint: __builtin_debugtrap in generated code = an instruction XenonRecomp could "
                                     "not translate (see its warnings for the address), or ACME_TRAP_UNIMPLEMENTED.\n");
            }
            else if (sig == SIGILL)
            {
                std::fprintf(stderr, "hint: host CPU lacks an instruction the build targets (-march); rebuild with "
                                     "-DACME_NATIVE_ARCH=ON.\n");
            }

            void* frames[64];
            const int n = backtrace(frames, 64);
            backtrace_symbols_fd(frames, n, STDERR_FILENO);
            std::fflush(stderr);

            signal(sig, SIG_DFL);
            raise(sig);
        }
    }

    void InstallThreadAltStack()
    {
        // The handler runs on its own stack so a host stack overflow (deep
        // guest recursion) is reported too. sigaltstack is per thread.
        constexpr size_t kSize = 256 * 1024;
        stack_t ss{};
        ss.ss_sp = new uint8_t[kSize];
        ss.ss_size = kSize;
        sigaltstack(&ss, nullptr);
    }

    void InstallCrashHandlers()
    {
        InstallThreadAltStack();

        struct sigaction sa{};
        sa.sa_sigaction = Handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        for (int sig : { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGABRT })
            sigaction(sig, &sa, nullptr);
    }
}
