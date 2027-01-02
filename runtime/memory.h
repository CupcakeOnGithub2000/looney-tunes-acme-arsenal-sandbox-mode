#pragma once
#include <cstdint>
#include <map>
#include <mutex>
#include <unordered_map>

namespace acme
{
    // Guest address-space layout (Xbox 360 user mode, simplified):
    //   0x00000000-0x0000FFFF  no access (catches guest null-pointer use)
    //   0x40000000-0x7EFFFFFF  virtual heap (NtAllocateVirtualMemory, kernel objects, stacks)
    //   0x82000000-...         XEX image (PPC_IMAGE_BASE), then the function table
    //   0xA0000000-0xBFFFFFFF  physical heap (MmAllocatePhysicalMemoryEx); the
    //                          image's physical alias is reserved so GPU
    //                          addresses are unambiguous
    //   0x7FC80000-0x7FCBFFFF  GPU registers (plain memory the GPU thread watches)
    constexpr uint32_t kVirtualHeapBegin  = 0x40000000;
    constexpr uint32_t kVirtualHeapEnd    = 0x7F000000;
    constexpr uint32_t kPhysicalHeapBegin = 0xA0000000;
    constexpr uint32_t kPhysicalHeapEnd   = 0xC0000000;

    // First-fit allocator over a guest address range. Allocations are zeroed.
    class GuestHeap
    {
    public:
        void Init(uint32_t begin, uint32_t end);
        uint32_t Alloc(uint32_t size, uint32_t alignment = 0x10);
        bool Free(uint32_t address);
        // Takes [begin, begin + size) out of the free list for good (no-op outside the heap).
        void Reserve(uint32_t begin, uint32_t size);
        uint32_t SizeOf(uint32_t address);
        bool Contains(uint32_t address) const { return address >= m_begin && address < m_end; }

    private:
        std::mutex m_mutex;
        uint32_t m_begin = 0, m_end = 0;
        std::map<uint32_t, uint32_t> m_free;           // start -> size
        std::unordered_map<uint32_t, uint32_t> m_used; // start -> size
    };

    extern GuestHeap g_virtualHeap;
    extern GuestHeap g_physicalHeap;

    // Reserves the 4 GiB guest space and sets g_base.
    void MemoryInit();

    // Convenience: zeroed allocation from the virtual heap (kernel structures).
    inline uint32_t AllocKernel(uint32_t size, uint32_t alignment = 0x10) { return g_virtualHeap.Alloc(size, alignment); }
}
