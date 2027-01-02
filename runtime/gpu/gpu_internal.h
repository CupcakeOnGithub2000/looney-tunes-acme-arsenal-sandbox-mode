#pragma once
// Shared between the GPU's parts: guest memory access, the register file,
// the worker pool and the draw / resolve / swap entry points.
#include "runtime/gpu/gpu.h"
#include "runtime/gpu/registers.h"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace acme
{
    extern uint8_t* g_base;
    void Log(const char* fmt, ...);
}

namespace acme::gpu
{
    // ---- Guest memory ----------------------------------------------------------
    // The GPU reads memory as little-endian dwords and then applies the
    // per-buffer endian swap; the CPU is big-endian.
    enum Endian : uint32_t { kEndianNone = 0, kEndian8in16 = 1, kEndian8in32 = 2, kEndian16in32 = 3 };

    inline uint32_t LoadLE32(uint32_t guest) { uint32_t v; std::memcpy(&v, g_base + guest, 4); return v; }
    inline void StoreLE32(uint32_t guest, uint32_t v) { std::memcpy(g_base + guest, &v, 4); }
    inline uint32_t LoadBE32(uint32_t guest) { return __builtin_bswap32(LoadLE32(guest)); }
    inline void StoreBE32(uint32_t guest, uint32_t v) { StoreLE32(guest, __builtin_bswap32(v)); }

    inline uint32_t EndianSwap(uint32_t v, uint32_t endian)
    {
        switch (endian & 3)
        {
        case kEndian8in16: return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
        case kEndian8in32: return __builtin_bswap32(v);
        case kEndian16in32: return (v << 16) | (v >> 16);
        default: return v;
        }
    }
    // A dword as the GPU sees it through `endian` (the swaps are their own inverse).
    inline uint32_t GpuRead32(uint32_t guest, uint32_t endian) { return EndianSwap(LoadLE32(guest), endian); }
    inline void GpuWrite32(uint32_t guest, uint32_t value, uint32_t endian) { StoreLE32(guest, EndianSwap(value, endian)); }

    inline float AsFloat(uint32_t v) { float f; std::memcpy(&f, &v, 4); return f; }
    inline uint32_t AsBits(float f) { uint32_t v; std::memcpy(&v, &f, 4); return v; }

    // ---- Register file -----------------------------------------------------------
    // Host mirror of the registers the command processor wrote. Draws read it.
    // Guest MMIO memory holds the same values for the CPU; registers the CPU
    // writes itself (the ring write pointer) are read from MMIO.
    extern uint32_t g_regs[reg::kCount];
    inline float RegFloat(uint32_t index) { return AsFloat(g_regs[index]); }

    // ---- Worker pool -----------------------------------------------------------------
    class WorkerPool
    {
    public:
        void Start(unsigned threads);
        void Stop();
        unsigned Size() const { return unsigned(m_threads.size()) + 1; }
        // Runs fn(i) for every i in [0, count) on the workers and the caller; returns when all are done.
        void ParallelFor(uint32_t count, const std::function<void(uint32_t)>& fn);

    private:
        void WorkerMain();
        void RunItems();

        std::vector<std::thread> m_threads;
        std::mutex m_mutex;
        std::condition_variable m_wake, m_done;
        const std::function<void(uint32_t)>* m_fn = nullptr;
        uint32_t m_count = 0;
        std::atomic<uint32_t> m_next{0};
        std::atomic<uint32_t> m_finished{0};
        uint64_t m_generation = 0;
        unsigned m_busy = 0;
        bool m_stop = false;
    };
    WorkerPool& Workers();

    // ---- Statistics ------------------------------------------------------------------
    struct AtomicStats
    {
        std::atomic<uint64_t> packets{0}, draws{0}, primitives{0}, pixels{0}, resolves{0}, swaps{0}, vblanks{0};
    };
    extern AtomicStats g_stats;

    // ---- Pipeline entry points (raster.cpp) -----------------------------------------
    enum class IndexSource : uint32_t { kDma = 0, kImmediate = 1, kAuto = 2 };

    struct DrawCall
    {
        PrimitiveType primitive = PrimitiveType::kNone;
        uint32_t indexCount = 0;
        IndexSource source = IndexSource::kAuto;
        uint32_t indexBase = 0;   // guest address (DMA)
        uint32_t indexEndian = 0;
        bool index32 = false;
        std::vector<uint32_t> immediate; // DRAW_INDX_2 payload
    };

    // Loads shader microcode (host-order dwords). type 0 = vertex, 1 = pixel.
    void LoadShaderMicrocode(uint32_t type, const uint32_t* dwords, uint32_t count);
    void Draw(const DrawCall& call);
    void Resolve();
    // PM4 XE_SWAP: decodes the front buffer and presents it.
    void Swap(uint32_t frontBufferPhysical, uint32_t width, uint32_t height, const std::function<void(Frame&&)>& present);
    void ResetPipeline();
}
