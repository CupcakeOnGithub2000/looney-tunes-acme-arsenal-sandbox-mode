// Time, strings, debug output, exceptions, XEX module queries, variable
// imports, and the video-mode query D3D init needs.
#include "runtime/guest.h"
#include "runtime/kernel/kernel.h"
#include "runtime/loader.h"
#include "runtime/memory.h"
#include "runtime/thread.h"

#ifdef _MSC_VER
#include <intrin.h>
#else
#include <x86intrin.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

namespace acme
{
    namespace
    {
        uint64_t g_tscFrequency = 0;
        uint32_t g_timeStampBundle = 0; // KeTimeStampBundle storage

        uint64_t NowFiletime()
        {
            return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count() / 100) + 116444736000000000ull;
        }

        // Minimal guest printf for DbgPrint: %s %d %i %u %x %X %p %c %%, with
        // flags/width passed through. Arguments come from r4..r10, then the stack.
        std::string FormatGuest(PPCContext& ctx, uint32_t fmtAddress)
        {
            const std::string fmt = ReadCString(fmtAddress);
            const PPCRegister* regs[] = { &ctx.r4, &ctx.r5, &ctx.r6, &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10 };
            int argIndex = 0;
            auto next = [&]() -> uint64_t
            {
                const int i = argIndex++;
                return i < 7 ? regs[i]->u64 : StackArg32(ctx, i + 1);
            };

            std::string out;
            for (size_t i = 0; i < fmt.size(); i++)
            {
                if (fmt[i] != '%') { out += fmt[i]; continue; }
                std::string spec = "%";
                while (++i < fmt.size() && std::strchr("-+ #0123456789.lhz", fmt[i]))
                    if (fmt[i] != 'l' && fmt[i] != 'h' && fmt[i] != 'z') spec += fmt[i];
                if (i >= fmt.size()) break;
                char buf[512];
                switch (fmt[i])
                {
                case '%': out += '%'; continue;
                case 's': spec += 's'; std::snprintf(buf, sizeof(buf), spec.c_str(), ReadCString(uint32_t(next())).c_str()); break;
                case 'c': spec += 'c'; std::snprintf(buf, sizeof(buf), spec.c_str(), int(next())); break;
                case 'd': case 'i': spec += 'd'; std::snprintf(buf, sizeof(buf), spec.c_str(), int32_t(next())); break;
                case 'u': case 'x': case 'X': spec += fmt[i]; std::snprintf(buf, sizeof(buf), spec.c_str(), uint32_t(next())); break;
                case 'p': std::snprintf(buf, sizeof(buf), "%08X", uint32_t(next())); break;
                default: std::snprintf(buf, sizeof(buf), "<%%%c>", fmt[i]); next(); break;
                }
                out += buf;
            }
            while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
                out.pop_back();
            return out;
        }
    }

    void TimeInit()
    {
        const auto t0 = std::chrono::steady_clock::now();
        const uint64_t c0 = __rdtsc();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const uint64_t c1 = __rdtsc();
        const auto t1 = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(t1 - t0).count();
        g_tscFrequency = uint64_t(double(c1 - c0) / seconds);
        Log("TSC frequency %.1f MHz (reported by KeQueryPerformanceFrequency)", g_tscFrequency / 1e6);
    }

    uint64_t TscFrequency() { return g_tscFrequency; }

    void StartKernelTimers()
    {
        if (g_timeStampBundle == 0)
            return;
        std::thread([]
        {
            const auto start = std::chrono::steady_clock::now();
            for (;;)
            {
                const auto elapsed = std::chrono::steady_clock::now() - start;
                const uint64_t interrupt100ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() / 100);
                Write64(g_timeStampBundle + 0x00, interrupt100ns);   // InterruptTime
                Write64(g_timeStampBundle + 0x08, NowFiletime());    // SystemTime
                Write32(g_timeStampBundle + 0x10, uint32_t(interrupt100ns / 10000)); // TickCount (ms)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }).detach();
    }

    uint32_t CreateImportVariable(const char* library, const char* name)
    {
        const std::string n = name;
        uint32_t storage = AllocKernel(0x100);

        if (n == "XboxHardwareInfo")
        {
            Write32(storage + 0, 0x20);   // Flags
            Write8(storage + 4, 6);       // NumberOfProcessors (hardware threads)
        }
        else if (n == "XboxKrnlVersion" || n == "XboxKrnlBaseVersion")
        {
            Write16(storage + 0, 2); Write16(storage + 2, 0);   // 2.0.17559.0
            Write16(storage + 4, 17559); Write16(storage + 6, 0);
        }
        else if (n == "KeTimeStampBundle")
        {
            g_timeStampBundle = storage;
        }
        else if (n == "XexExecutableModuleHandle")
        {
            Write32(storage, g_image.moduleHandle);
        }
        else if (n == "ExLoadedCommandLine" || n == "ExLoadedImageName")
        {
            std::strcpy(reinterpret_cast<char*>(ToHost(storage)), "\\Device\\Cdrom0\\default.xex");
        }
        else if (n == "ExConsoleGameRegion")
        {
            Write32(storage, 0xFFFFFFFF); // region-free
        }
        else if (n == "VdGpuClockInMHz")
        {
            Write32(storage, 500);
        }
        else
        {
            Log("variable import %s!%s -> zero-filled 0x100 bytes at 0x%08X", library, name, storage);
        }
        return storage;
    }
}

using namespace acme;

// ---- Time ---------------------------------------------------------------------

PPC_FUNC(__imp__KeQueryPerformanceFrequency) { ctx.r3.u64 = TscFrequency(); }
PPC_FUNC(__imp__KeQuerySystemTime) { if (ctx.r3.u32) Write64(ctx.r3.u32, NowFiletime()); }
PPC_FUNC(__imp__KeQueryInterruptTime)
{
    ctx.r3.u64 = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count() / 100);
}

// ---- Strings ------------------------------------------------------------------

// RtlInitAnsiString(PANSI_STRING, PCSZ)
PPC_FUNC(__imp__RtlInitAnsiString)
{
    const uint32_t dst = ctx.r3.u32, src = ctx.r4.u32;
    const uint16_t len = src ? uint16_t(std::min<size_t>(ReadCString(src, 0xFFFE).size(), 0xFFFE)) : 0;
    Write16(dst + 0, len);
    Write16(dst + 2, src ? uint16_t(len + 1) : 0);
    Write32(dst + 4, src);
}

// RtlInitUnicodeString(PUNICODE_STRING, PCWSTR) - big-endian UTF-16
PPC_FUNC(__imp__RtlInitUnicodeString)
{
    const uint32_t dst = ctx.r3.u32, src = ctx.r4.u32;
    uint32_t chars = 0;
    if (src)
        while (chars < 0x7FFE && Read16(src + chars * 2) != 0)
            chars++;
    Write16(dst + 0, uint16_t(chars * 2));
    Write16(dst + 2, src ? uint16_t(chars * 2 + 2) : 0);
    Write32(dst + 4, src);
}

// ---- Debug / exceptions ---------------------------------------------------------

PPC_FUNC(__imp__DbgPrint)
{
    Log("DbgPrint: %s", FormatGuest(ctx, ctx.r3.u32).c_str());
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__DbgBreakPoint)
{
    Log("DbgBreakPoint hit (lr 0x%08X); continuing. Set ACME_TRAP_UNIMPLEMENTED=1 to stop in a debugger.",
#ifndef PPC_CONFIG_SKIP_LR
        uint32_t(ctx.lr)
#else
        0u
#endif
    );
}

// RtlRaiseException(PEXCEPTION_RECORD)
PPC_FUNC(__imp__RtlRaiseException)
{
    const uint32_t record = ctx.r3.u32;
    const uint32_t code = Read32(record);
    if (code == 0x406D1388)
    {
        // MS_VC_EXCEPTION: SetThreadName for the debugger. THREADNAME_INFO is
        // at ExceptionInformation (+0x14): { Type, Name*, ThreadId, Flags }.
        Log("thread name: \"%s\"", ReadCString(Read32(record + 0x14 + 4)).c_str());
        return;
    }
    if (code == 0xE06D7363)
        Fatal("the game threw a C++ exception (0xE06D7363); XenonRecomp does not support exception unwinding. "
              "Find the throw site from the backtrace and make it not throw (mid-asm hook).");
    Fatal("RtlRaiseException code 0x%08X at 0x%08X", code, Read32(record + 0xC));
}

PPC_FUNC(__imp__KeBugCheck) { Fatal("KeBugCheck(0x%08X)", ctx.r3.u32); }
PPC_FUNC(__imp__KeBugCheckEx)
{
    Fatal("KeBugCheckEx(0x%08X, 0x%08X, 0x%08X, 0x%08X, 0x%08X)",
        ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
}

PPC_FUNC(__imp__ExTerminateTitleProcess)
{
    Log("ExTerminateTitleProcess(%u): the game asked to exit", ctx.r3.u32);
    std::exit(int(ctx.r3.u32));
}

// RtlNtStatusToDosError(NTSTATUS)
PPC_FUNC(__imp__RtlNtStatusToDosError)
{
    switch (ctx.r3.u32)
    {
    case status::SUCCESS: ctx.r3.u64 = 0; break;
    case status::PENDING: ctx.r3.u64 = 997; break;                 // ERROR_IO_PENDING
    case status::OBJECT_NAME_NOT_FOUND: ctx.r3.u64 = 2; break;     // ERROR_FILE_NOT_FOUND
    case status::OBJECT_PATH_NOT_FOUND: ctx.r3.u64 = 3; break;     // ERROR_PATH_NOT_FOUND
    case status::ACCESS_DENIED: ctx.r3.u64 = 5; break;
    case status::INVALID_HANDLE: ctx.r3.u64 = 6; break;
    case status::NO_MEMORY: ctx.r3.u64 = 8; break;
    case status::END_OF_FILE: ctx.r3.u64 = 38; break;              // ERROR_HANDLE_EOF
    case status::OBJECT_NAME_COLLISION: ctx.r3.u64 = 183; break;   // ERROR_ALREADY_EXISTS
    case status::NO_MORE_FILES: ctx.r3.u64 = 18; break;
    case status::TIMEOUT: ctx.r3.u64 = 258; break;                 // WAIT_TIMEOUT
    default: ctx.r3.u64 = 317; break;                              // ERROR_MR_MID_NOT_FOUND
    }
}

// ---- XEX module queries ----------------------------------------------------------

PPC_FUNC(__imp__XexCheckExecutablePrivilege) { ctx.r3.u64 = 0; }

// XexGetModuleHandle(PCSZ ModuleName, PHANDLE)
PPC_FUNC(__imp__XexGetModuleHandle)
{
    const std::string name = ReadCString(ctx.r3.u32);
    if (ctx.r3.u32 == 0 || name == "default.xex")
    {
        Write32(ctx.r4.u32, g_image.moduleHandle);
        ctx.r3.u64 = status::SUCCESS;
        return;
    }
    Log("XexGetModuleHandle(\"%s\"): not loaded", name.c_str());
    Write32(ctx.r4.u32, 0);
    ctx.r3.u64 = status::NOT_FOUND;
}

// XexGetProcedureAddress(HANDLE, ULONG Ordinal, PVOID* Address)
PPC_FUNC(__imp__XexGetProcedureAddress)
{
    Log("XexGetProcedureAddress(module 0x%08X, ordinal 0x%X): not supported", ctx.r3.u32, ctx.r4.u32);
    if (ctx.r5.u32) Write32(ctx.r5.u32, 0);
    ctx.r3.u64 = status::NOT_FOUND;
}

// RtlImageXexHeaderField(PVOID XexHeaderBase, ULONG Key) -> guest pointer to the field data.
// Same semantics as XenonUtils' getOptHeaderPtr. Check the call site if a
// caller treats the result as a value instead of a pointer for key & 0xFF == 0.
PPC_FUNC(__imp__RtlImageXexHeaderField)
{
    const uint32_t headerBase = ctx.r3.u32 ? ctx.r3.u32 : g_image.xexHeaderGuest;
    const uint32_t key = ctx.r4.u32;
    const uint32_t count = Read32(headerBase + 0x14);
    for (uint32_t i = 0; i < count; i++)
    {
        const uint32_t entry = headerBase + 0x18 + i * 8;
        if (Read32(entry) != key)
            continue;
        const uint32_t low = key & 0xFF;
        ctx.r3.u64 = (low == 0 || low == 1) ? entry + 4 : headerBase + Read32(entry + 4);
        return;
    }
    ctx.r3.u64 = 0;
}

// ---- Video ---------------------------------------------------------------------

// VdQueryVideoMode(X_VIDEO_MODE*): 1280x720 widescreen HD, 60 Hz.
PPC_FUNC(__imp__VdQueryVideoMode)
{
    const uint32_t m = ctx.r3.u32;
    std::memset(ToHost(m), 0, 0x30);
    Write32(m + 0x00, 1280);      // DisplayWidth
    Write32(m + 0x04, 720);       // DisplayHeight
    Write32(m + 0x08, 0);         // IsInterlaced
    Write32(m + 0x0C, 1);         // IsWidescreen
    Write32(m + 0x10, 1);         // IsHiDef
    const float hz = 60.0f;
    uint32_t bits;
    std::memcpy(&bits, &hz, 4);
    Write32(m + 0x14, bits);      // RefreshRate
    Write32(m + 0x18, 1);         // VideoStandard (NTSC)
    Write32(m + 0x1C, 0x4A);      // unknown, matches real hardware
    Write32(m + 0x20, 0x01);
}

// ExGetXConfigSetting(USHORT Category, USHORT Setting, PVOID Buffer, USHORT Size, PUSHORT Required)
PPC_FUNC(__imp__ExGetXConfigSetting)
{
    const uint32_t category = ctx.r3.u32 & 0xFFFF, setting = ctx.r4.u32 & 0xFFFF;
    const uint32_t buffer = ctx.r5.u32, size = ctx.r6.u32 & 0xFFFF;
    if (buffer && size)
        std::memset(ToHost(buffer), 0, size);
    // XCONFIG_USER_CATEGORY (3) / XCONFIG_USER_LANGUAGE (9): 1 = English.
    if (category == 3 && setting == 9 && buffer && size >= 4)
        Write32(buffer, 1);
    if (ctx.r7.u32) Write16(ctx.r7.u32, uint16_t(size));
    Log("ExGetXConfigSetting(category %u, setting %u, size %u) -> zeros", category, setting, size);
    ctx.r3.u64 = status::SUCCESS;
}
