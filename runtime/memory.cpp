#include "runtime/memory.h"
#include "runtime/guest.h"
#include "runtime/gpu/gpu.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include "runtime/platform.h"

namespace acme
{
    uint8_t* g_base = nullptr;
    GuestHeap g_virtualHeap;
    GuestHeap g_physicalHeap;

    static_assert(PPC_IMAGE_BASE + PPC_IMAGE_SIZE + PPC_CODE_SIZE * 2 <= kPhysicalHeapBegin,
        "Image + function table overlap the physical heap; move kPhysicalHeapBegin.");
    static_assert(PPC_IMAGE_BASE >= kVirtualHeapEnd, "Image overlaps the virtual heap.");

    void MemoryInit()
    {
        void* p = platform::ReserveMemory(PPC_MEMORY_SIZE);
        if (p == nullptr)
            Fatal("failed to reserve 4 GiB of guest address space (%s)", platform::LastErrorMessage().c_str());

        g_base = static_cast<uint8_t*>(p);

        const char* noGuard = std::getenv("ACME_NO_NULL_GUARD");
        if (noGuard == nullptr || noGuard[0] == '0')
            platform::ProtectNoAccess(g_base, 0x10000);

        g_virtualHeap.Init(kVirtualHeapBegin, kVirtualHeapEnd);
        g_physicalHeap.Init(kPhysicalHeapBegin, kPhysicalHeapEnd);
        // MmGetPhysicalAddress(image address) = address & 0x1FFFFFFF: keep the
        // physical heap off that range, so the GPU can tell the two apart.
        g_physicalHeap.Reserve(kPhysicalHeapBegin + (PPC_IMAGE_BASE & 0x1FFFFFFF), PPC_IMAGE_SIZE);
        gpu::SetImageRange(PPC_IMAGE_BASE, PPC_IMAGE_SIZE);

        Log("guest memory at host %p (4 GiB reserved)", static_cast<void*>(g_base));
    }

    void GuestHeap::Init(uint32_t begin, uint32_t end)
    {
        std::lock_guard lock(m_mutex);
        m_begin = begin;
        m_end = end;
        m_free.clear();
        m_used.clear();
        m_free.emplace(begin, end - begin);
    }

    void GuestHeap::Reserve(uint32_t begin, uint32_t size)
    {
        std::lock_guard lock(m_mutex);
        const uint64_t end = std::min<uint64_t>(uint64_t(begin) + size, m_end);
        begin = std::max(begin, m_begin);
        if (begin >= end)
            return;
        for (auto it = m_free.begin(); it != m_free.end();)
        {
            const uint64_t blockStart = it->first, blockEnd = blockStart + it->second;
            if (blockEnd <= begin || blockStart >= end)
            {
                ++it;
                continue;
            }
            it = m_free.erase(it);
            if (blockStart < begin)
                m_free.emplace(uint32_t(blockStart), uint32_t(begin - blockStart));
            if (blockEnd > end)
                m_free.emplace(uint32_t(end), uint32_t(blockEnd - end));
        }
    }

    uint32_t GuestHeap::Alloc(uint32_t size, uint32_t alignment)
    {
        if (size == 0)
            size = 1;
        if (size > 0x7FFFFFF0u || (alignment & (alignment - 1)) != 0)
            return 0;
        if (alignment < 0x10)
            alignment = 0x10;
        size = (size + 0xF) & ~0xFu;

        std::lock_guard lock(m_mutex);
        for (auto it = m_free.begin(); it != m_free.end(); ++it)
        {
            const uint64_t blockStart = it->first;
            const uint64_t blockEnd = blockStart + it->second;
            const uint64_t aligned = (blockStart + alignment - 1) & ~uint64_t(alignment - 1);
            if (aligned + size > blockEnd)
                continue;

            m_free.erase(it);
            if (aligned > blockStart)
                m_free.emplace(uint32_t(blockStart), uint32_t(aligned - blockStart));
            if (aligned + size < blockEnd)
                m_free.emplace(uint32_t(aligned + size), uint32_t(blockEnd - (aligned + size)));

            m_used.emplace(uint32_t(aligned), size);
            std::memset(g_base + aligned, 0, size);
            return uint32_t(aligned);
        }
        return 0;
    }

    bool GuestHeap::Free(uint32_t address)
    {
        std::lock_guard lock(m_mutex);
        auto used = m_used.find(address);
        if (used == m_used.end())
            return false;

        uint32_t start = used->first;
        uint32_t size = used->second;
        m_used.erase(used);

        // Coalesce with the following free block.
        auto next = m_free.lower_bound(start);
        if (next != m_free.end() && next->first == start + size)
        {
            size += next->second;
            next = m_free.erase(next);
        }
        // ...and with the preceding one.
        if (next != m_free.begin())
        {
            auto prev = std::prev(next);
            if (prev->first + prev->second == start)
            {
                start = prev->first;
                size += prev->second;
                m_free.erase(prev);
            }
        }
        m_free.emplace(start, size);
        return true;
    }

    uint32_t GuestHeap::SizeOf(uint32_t address)
    {
        std::lock_guard lock(m_mutex);
        auto it = m_used.find(address);
        return it == m_used.end() ? 0 : it->second;
    }
}
