// Crash reporting. Prints the reason, the host fault address and the matching
// guest address when it falls inside the 4 GiB guest space, a hint, and a
// backtrace (runtime/platform.cpp does the OS part: signals on Linux,
// exception filters on Windows).
#include "runtime/crash.h"
#include "runtime/guest.h"
#include "runtime/platform.h"
#include "runtime/thread.h"

#include <cstdio>
#include <cstring>

namespace acme
{
    namespace
    {
        void Describe(uintptr_t fault, const char* reason)
        {
            const uintptr_t base = reinterpret_cast<uintptr_t>(g_base);
            std::fprintf(stderr, "\n==== %s on guest thread %u ====\n", reason, CurrentGuestThreadId());

            if (fault != 0)
            {
                std::fprintf(stderr, "host fault address 0x%zX\n", size_t(fault));
                if (g_base != nullptr && fault >= base && fault < base + PPC_MEMORY_SIZE)
                {
                    const uint32_t guest = uint32_t(fault - base);
                    std::fprintf(stderr, "guest address      0x%08X\n", guest);
                    if (guest < 0x10000)
                        std::fprintf(stderr, "hint: guest NULL-pointer access. Usually an import stub returned 0 "
                                             "where the game expected an object/pointer; check the last "
                                             "'unimplemented import' lines above.\n");
                    else if (guest >= PPC_IMAGE_BASE + PPC_IMAGE_SIZE && guest < PPC_IMAGE_BASE + PPC_IMAGE_SIZE + PPC_CODE_SIZE * 2)
                        std::fprintf(stderr, "hint: inside the function table. An indirect call to a garbage target.\n");
                }
                else if (g_base != nullptr && fault >= base + PPC_MEMORY_SIZE && fault < base + PPC_MEMORY_SIZE * 2)
                {
                    std::fprintf(stderr, "hint: past the end of guest memory: a PPC_LOOKUP_FUNC on an address below "
                                         "PPC_CODE_BASE or an unsigned wrap in guest pointer math.\n");
                }
            }
            else if (std::strstr(reason, "trap"))
            {
                std::fprintf(stderr, "hint: a debug trap in generated code = an instruction XenonRecomp could "
                                     "not translate (see its warnings for the address), or ACME_TRAP_UNIMPLEMENTED.\n");
            }
            else if (std::strstr(reason, "Illegal"))
            {
                std::fprintf(stderr, "hint: the host CPU lacks an instruction the build targets (-march); rebuild with "
                                     "-DACME_NATIVE_ARCH=ON.\n");
            }
            else if (std::strstr(reason, "Stack overflow"))
            {
                std::fprintf(stderr, "hint: deep guest recursion overflowed the 16 MiB host stack, or the generated "
                                     "code was built at -O0 (see ACME_PPC_OPT_LEVEL).\n");
            }
            std::fflush(stderr);
        }
    }

    void InstallThreadAltStack() { platform::PrepareThreadForCrashes(); }

    void InstallCrashHandlers() { platform::InstallCrashHandler(Describe); }
}
