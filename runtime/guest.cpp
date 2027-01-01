#include "runtime/guest.h"
#include "runtime/thread.h"

#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <unordered_set>

namespace acme
{
    namespace
    {
        std::mutex g_logMutex;

        void VLog(const char* prefix, const char* fmt, va_list args)
        {
            std::lock_guard lock(g_logMutex);
            std::fprintf(stderr, "[%s T%02u] ", prefix, CurrentGuestThreadId());
            std::vfprintf(stderr, fmt, args);
            std::fputc('\n', stderr);
            std::fflush(stderr);
        }

        bool EnvFlag(const char* name)
        {
            const char* v = std::getenv(name);
            return v != nullptr && v[0] != '\0' && v[0] != '0';
        }
    }

    void Log(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        VLog("acme", fmt, args);
        va_end(args);
    }

    void Fatal(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        VLog("FATAL", fmt, args);
        va_end(args);
        std::abort(); // SIGABRT -> crash handler prints a backtrace
    }

    bool LogFileIo()
    {
        static const bool enabled = EnvFlag("ACME_LOG_IO");
        return enabled;
    }

    std::string ReadCString(uint32_t address, size_t maxLength)
    {
        if (address == 0)
            return {};
        const char* p = reinterpret_cast<const char*>(ToHost(address));
        return std::string(p, strnlen(p, maxLength));
    }

    std::string ReadAnsiString(uint32_t ansiString)
    {
        if (ansiString == 0)
            return {};
        const uint16_t length = Read16(ansiString);
        const uint32_t buffer = Read32(ansiString + 4);
        if (buffer == 0 || length == 0)
            return {};
        return std::string(reinterpret_cast<const char*>(ToHost(buffer)), length);
    }

    PPCFunc* LookupGuestFunction(uint32_t guestAddress)
    {
        if (guestAddress < PPC_CODE_BASE || guestAddress >= PPC_CODE_BASE + PPC_CODE_SIZE || (guestAddress & 3) != 0)
            return nullptr;
        return PPC_LOOKUP_FUNC(g_base, guestAddress);
    }

    uint64_t CallGuest(PPCContext& ctx, uint32_t guestAddress, std::initializer_list<uint64_t> args)
    {
        PPCFunc* fn = LookupGuestFunction(guestAddress);
        if (fn == nullptr)
            Fatal("CallGuest: 0x%08X is outside the recompiled code range", guestAddress);

        const PPCContext saved = ctx;

        PPCRegister* const argRegs[] = { &ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6, &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10 };
        size_t i = 0;
        for (uint64_t value : args)
        {
            if (i >= 8)
                Fatal("CallGuest: more than 8 register arguments are not supported");
            argRegs[i++]->u64 = value;
        }

        // Leave a gap below the caller's frame so the callee's red zone (the
        // register save helpers write below r1) cannot clobber it.
        ctx.r1.u64 = (ctx.r1.u64 - 0x100) & ~uint64_t(0xF);

        fn(ctx, g_base);
        const uint64_t result = ctx.r3.u64;

        ctx = saved;
        return result;
    }

    void UnimplementedImport(const char* name, PPCContext& ctx)
    {
        static std::mutex mutex;
        static std::unordered_set<std::string_view> seen;
        static const bool trap = EnvFlag("ACME_TRAP_UNIMPLEMENTED");

        bool first;
        {
            std::lock_guard lock(mutex);
            first = seen.insert(name).second;
        }
        if (first || trap)
        {
            Log("unimplemented import %s(r3=%08X r4=%08X r5=%08X r6=%08X) -> returning 0",
                name, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
        }
        if (trap)
            __builtin_debugtrap();

        ctx.r3.u64 = 0;
    }

    PPC_FUNC(UnresolvedIndirectCall)
    {
        // Almost always a `bctrl`/`bctr` whose target XenonRecomp did not treat
        // as a function entry: a missed jump table, or a function reached only
        // through a pointer. ctx.ctr holds the target unless ctr_as_local is on.
#ifndef PPC_CONFIG_CTR_AS_LOCAL
        const uint32_t target = ctx.ctr.u32;
#else
        const uint32_t target = 0; // unknown: ctr_as_local = true
#endif
#ifndef PPC_CONFIG_SKIP_LR
        const uint32_t lr = static_cast<uint32_t>(ctx.lr);
#else
        const uint32_t lr = 0;
#endif
        Fatal("UNRESOLVED INDIRECT CALL -> 0x%08X (lr=0x%08X). "
              "Add it to `functions` or fix the switch table in config/575207D2.toml, then re-run codegen.",
              target, lr);
    }
}
