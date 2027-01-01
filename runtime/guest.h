#pragma once
// Common runtime header. Pulls in the generated ppc_config.h and ppc_context.h
// plus declarations of every recompiled function and every __imp__ import.
#include "ppc_recomp_shared.h"

#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>

namespace acme
{
    // Base of the 4 GiB guest address space (see memory.cpp).
    extern uint8_t* g_base;

    inline uint8_t* ToHost(uint32_t guest) { return g_base + guest; }
    inline uint32_t ToGuest(const void* host)
    {
        return static_cast<uint32_t>(static_cast<const uint8_t*>(host) - g_base);
    }

    // ---- Big-endian guest memory access ------------------------------------
    inline uint8_t  Read8(uint32_t a) { return g_base[a]; }
    inline uint16_t Read16(uint32_t a) { uint16_t v; std::memcpy(&v, g_base + a, 2); return __builtin_bswap16(v); }
    inline uint32_t Read32(uint32_t a) { uint32_t v; std::memcpy(&v, g_base + a, 4); return __builtin_bswap32(v); }
    inline uint64_t Read64(uint32_t a) { uint64_t v; std::memcpy(&v, g_base + a, 8); return __builtin_bswap64(v); }
    inline void Write8(uint32_t a, uint8_t v) { g_base[a] = v; }
    inline void Write16(uint32_t a, uint16_t v) { v = __builtin_bswap16(v); std::memcpy(g_base + a, &v, 2); }
    inline void Write32(uint32_t a, uint32_t v) { v = __builtin_bswap32(v); std::memcpy(g_base + a, &v, 4); }
    inline void Write64(uint32_t a, uint64_t v) { v = __builtin_bswap64(v); std::memcpy(g_base + a, &v, 8); }

    std::string ReadCString(uint32_t address, size_t maxLength = 4096);

    // ANSI_STRING { be16 Length; be16 MaximumLength; be32 Buffer; }
    std::string ReadAnsiString(uint32_t ansiString);

    // Arguments 9+ of a guest call live in the caller's parameter area. Each
    // slot is 8 bytes and a 32-bit value is the low (second) word. Offset
    // 0x54 matches Xenia's kernel shims.
    inline uint32_t StackArg32(const PPCContext& ctx, int index /* 0-based; 8 = ninth argument */)
    {
        return Read32(ctx.r1.u32 + 0x54 + (index - 8) * 8);
    }

    // Look up the host function for a guest address (the table filled by the loader).
    PPCFunc* LookupGuestFunction(uint32_t guestAddress);

    // Call guest code from host code (thread entry, APCs, callbacks). Saves
    // and restores ctx around the call and returns the callee's r3.
    uint64_t CallGuest(PPCContext& ctx, uint32_t guestAddress, std::initializer_list<uint64_t> args);

    // ---- Logging -------------------------------------------------------------
    void Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
    [[noreturn]] void Fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
    bool LogFileIo(); // ACME_LOG_IO=1

    // Called by every weak __imp__ stub (build/generated/import_stubs.cpp).
    void UnimplementedImport(const char* name, PPCContext& ctx);

    // Handler placed in every function-table slot that has no recompiled function.
    PPC_FUNC(UnresolvedIndirectCall);
}

// NTSTATUS / Win32 codes used by the kernel shims.
namespace status
{
    constexpr uint32_t SUCCESS                  = 0x00000000;
    constexpr uint32_t USER_APC                 = 0x000000C0;
    constexpr uint32_t ALERTED                  = 0x00000101;
    constexpr uint32_t TIMEOUT                  = 0x00000102;
    constexpr uint32_t PENDING                  = 0x00000103;
    constexpr uint32_t BUFFER_OVERFLOW          = 0x80000005;
    constexpr uint32_t NO_MORE_FILES            = 0x80000006;
    constexpr uint32_t UNSUCCESSFUL             = 0xC0000001;
    constexpr uint32_t NOT_IMPLEMENTED          = 0xC0000002;
    constexpr uint32_t INFO_LENGTH_MISMATCH     = 0xC0000004;
    constexpr uint32_t INVALID_HANDLE           = 0xC0000008;
    constexpr uint32_t INVALID_PARAMETER        = 0xC000000D;
    constexpr uint32_t END_OF_FILE              = 0xC0000011;
    constexpr uint32_t NO_MEMORY                = 0xC0000017;
    constexpr uint32_t ACCESS_DENIED            = 0xC0000022;
    constexpr uint32_t OBJECT_NAME_INVALID      = 0xC0000033;
    constexpr uint32_t OBJECT_NAME_NOT_FOUND    = 0xC0000034;
    constexpr uint32_t OBJECT_NAME_COLLISION    = 0xC0000035;
    constexpr uint32_t OBJECT_PATH_NOT_FOUND    = 0xC000003A;
    constexpr uint32_t FILE_IS_A_DIRECTORY      = 0xC00000BA;
    constexpr uint32_t NOT_A_DIRECTORY          = 0xC0000103;
    constexpr uint32_t NOT_FOUND                = 0xC0000225;

    constexpr uint32_t ERROR_SUCCESS               = 0;
    constexpr uint32_t ERROR_DEVICE_NOT_CONNECTED  = 0x48F;
    constexpr uint32_t ERROR_NO_SUCH_USER          = 0x525;
}
