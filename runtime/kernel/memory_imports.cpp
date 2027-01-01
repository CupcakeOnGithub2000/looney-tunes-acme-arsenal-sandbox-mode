// Memory-management imports backed by the two guest heaps in runtime/memory.cpp.
// All guest memory is always read/write; reserve/commit/protect are accepted
// and ignored.
#include "runtime/guest.h"
#include "runtime/memory.h"

#include <algorithm>
#include <cstring>

using namespace acme;

namespace
{
    constexpr uint32_t MEM_COMMIT = 0x1000, MEM_RELEASE = 0x8000, MEM_PRIVATE = 0x20000;
    constexpr uint32_t MEM_LARGE_PAGES = 0x20000000, MEM_16MB_PAGES = 0x80000000;
    constexpr uint32_t PAGE_READWRITE = 0x04;

    uint32_t PageSizeFor(uint32_t allocationTypeOrProtect)
    {
        if (allocationTypeOrProtect & MEM_16MB_PAGES) return 0x1000000;
        if (allocationTypeOrProtect & MEM_LARGE_PAGES) return 0x10000;
        return 0x1000;
    }
}

// NtAllocateVirtualMemory(PVOID* BaseAddress, PSIZE_T RegionSize, ULONG AllocationType,
//                         ULONG Protect, BOOLEAN DebugMemory)
PPC_FUNC(__imp__NtAllocateVirtualMemory)
{
    const uint32_t basePtr = ctx.r3.u32, sizePtr = ctx.r4.u32, type = ctx.r5.u32;
    const uint32_t requestedBase = Read32(basePtr);
    const uint32_t page = PageSizeFor(type);
    const uint32_t size = (Read32(sizePtr) + page - 1) & ~(page - 1);

    if (requestedBase != 0)
    {
        // Committing (part of) an earlier reservation: it is already usable.
        if (g_virtualHeap.Contains(requestedBase))
        {
            Write32(sizePtr, size);
            ctx.r3.u64 = status::SUCCESS;
            return;
        }
        Log("NtAllocateVirtualMemory at fixed address 0x%08X is not supported", requestedBase);
        ctx.r3.u64 = status::NO_MEMORY;
        return;
    }

    const uint32_t address = g_virtualHeap.Alloc(size, std::max<uint32_t>(page, 0x10000));
    if (address == 0)
    {
        Log("NtAllocateVirtualMemory: out of guest memory (0x%X bytes)", size);
        ctx.r3.u64 = status::NO_MEMORY;
        return;
    }
    Write32(basePtr, address);
    Write32(sizePtr, size);
    ctx.r3.u64 = status::SUCCESS;
}

// NtFreeVirtualMemory(PVOID* BaseAddress, PSIZE_T RegionSize, ULONG FreeType, BOOLEAN DebugMemory)
PPC_FUNC(__imp__NtFreeVirtualMemory)
{
    const uint32_t address = Read32(ctx.r3.u32);
    if (ctx.r5.u32 & MEM_RELEASE)
        g_virtualHeap.Free(address);
    ctx.r3.u64 = status::SUCCESS; // MEM_DECOMMIT: nothing to do
}

// NtQueryVirtualMemory(PVOID BaseAddress, PMEMORY_BASIC_INFORMATION, ...)
PPC_FUNC(__imp__NtQueryVirtualMemory)
{
    const uint32_t address = ctx.r3.u32, out = ctx.r4.u32;
    const uint32_t size = g_virtualHeap.SizeOf(address & ~0xFFFu);
    Write32(out + 0x00, address & ~0xFFFu);   // BaseAddress
    Write32(out + 0x04, address & ~0xFFFu);   // AllocationBase
    Write32(out + 0x08, PAGE_READWRITE);      // AllocationProtect
    Write32(out + 0x0C, size ? size : 0x1000);// RegionSize
    Write32(out + 0x10, MEM_COMMIT);          // State
    Write32(out + 0x14, PAGE_READWRITE);      // Protect
    Write32(out + 0x18, MEM_PRIVATE);         // Type
    ctx.r3.u64 = status::SUCCESS;
}

PPC_FUNC(__imp__NtProtectVirtualMemory) { ctx.r3.u64 = status::SUCCESS; }

// MmAllocatePhysicalMemoryEx(ULONG Flags, SIZE_T Size, ULONG Protect, ULONG MinAddress,
//                            ULONG MaxAddress, ULONG Alignment) -> address or 0
PPC_FUNC(__imp__MmAllocatePhysicalMemoryEx)
{
    const uint32_t size = ctx.r4.u32, protect = ctx.r5.u32, alignment = ctx.r8.u32;
    const uint32_t page = PageSizeFor(protect);
    const uint32_t align = std::max(page, alignment ? alignment : page);
    const uint32_t address = g_physicalHeap.Alloc((size + page - 1) & ~(page - 1), align);
    if (address == 0)
        Log("MmAllocatePhysicalMemoryEx: out of physical memory (0x%X bytes)", size);
    ctx.r3.u64 = address;
}

// MmAllocatePhysicalMemory(ULONG Flags, SIZE_T Size, ULONG Protect)
PPC_FUNC(__imp__MmAllocatePhysicalMemory)
{
    const uint32_t page = PageSizeFor(ctx.r5.u32);
    ctx.r3.u64 = g_physicalHeap.Alloc((ctx.r4.u32 + page - 1) & ~(page - 1), page);
}

// MmFreePhysicalMemory(ULONG Type, ULONG Address)
PPC_FUNC(__imp__MmFreePhysicalMemory)
{
    g_physicalHeap.Free(ctx.r4.u32);
}

// The real console maps 0xA0000000/0xC0000000/0xE0000000 onto the same
// 512 MiB of RAM. This runtime has one physical heap at 0xA0000000, so
// "physical address | 0xA0000000" round-trips but the other aliases do not
// (see docs/CHECKLIST.md 2.7).
PPC_FUNC(__imp__MmGetPhysicalAddress) { ctx.r3.u64 = ctx.r3.u32 & 0x1FFFFFFF; }
PPC_FUNC(__imp__MmQueryAddressProtect) { ctx.r3.u64 = PAGE_READWRITE; }
PPC_FUNC(__imp__MmSetAddressProtect) {}
PPC_FUNC(__imp__MmIsAddressValid) { ctx.r3.u64 = ctx.r3.u32 >= 0x10000 ? 1 : 0; }

PPC_FUNC(__imp__MmQueryAllocationSize)
{
    const uint32_t a = ctx.r3.u32;
    uint32_t size = g_physicalHeap.SizeOf(a);
    if (size == 0)
        size = g_virtualHeap.SizeOf(a);
    ctx.r3.u64 = size;
}

PPC_FUNC(__imp__MmQueryStatistics)
{
    // MM_STATISTICS: the caller fills Length (+0); everything else zero is acceptable.
    const uint32_t stats = ctx.r3.u32;
    const uint32_t length = Read32(stats);
    if (length > 4)
        std::memset(ToHost(stats + 4), 0, length - 4);
    ctx.r3.u64 = status::SUCCESS;
}

// Pool allocations (used by some XAPI/XAM paths).
PPC_FUNC(__imp__ExAllocatePool) { ctx.r3.u64 = AllocKernel(ctx.r3.u32); }
PPC_FUNC(__imp__ExAllocatePoolWithTag) { ctx.r3.u64 = AllocKernel(ctx.r3.u32); }
PPC_FUNC(__imp__ExAllocatePoolTypeWithTag) { ctx.r3.u64 = AllocKernel(ctx.r3.u32); }
PPC_FUNC(__imp__ExFreePool) { g_virtualHeap.Free(ctx.r3.u32); }
