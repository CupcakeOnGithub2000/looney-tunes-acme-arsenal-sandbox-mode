// Vd* video-driver imports: they connect the game's Direct3D to the
// software GPU (runtime/gpu). Behaviour follows what the retail kernel
// does as far as D3D can tell, as documented by Xenia.
#include "runtime/kernel/video.h"
#include "runtime/guest.h"
#include "runtime/gpu/gpu.h"
#include "runtime/gpu/registers.h"
#include "runtime/memory.h"
#include "runtime/thread.h"

#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>

namespace acme::video
{
    namespace
    {
        std::mutex g_mutex;
        std::condition_variable g_wake;
        uint32_t g_callback = 0, g_userData = 0;
        std::deque<uint32_t> g_queue;
        bool g_vblankPending = false;
        bool g_stop = false;
        std::shared_ptr<GuestThread> g_thread;

        void InterruptThread(GuestThread& thread)
        {
            for (;;)
            {
                uint32_t source, callback, userData;
                {
                    std::unique_lock lock(g_mutex);
                    g_wake.wait(lock, [] { return g_stop || !g_queue.empty(); });
                    if (g_stop)
                        return;
                    source = g_queue.front();
                    g_queue.pop_front();
                    if (source == 0)
                        g_vblankPending = false;
                    callback = g_callback;
                    userData = g_userData;
                }
                if (callback)
                    CallGuest(*thread.ctx, callback, { source, userData });
            }
        }

        void WriteFloat(uint32_t address, float value)
        {
            uint32_t bits;
            std::memcpy(&bits, &value, 4);
            Write32(address, bits);
        }

        uint32_t Argument(const PPCContext& ctx, int index)
        {
            switch (index)
            {
            case 0: return ctx.r3.u32;
            case 1: return ctx.r4.u32;
            case 2: return ctx.r5.u32;
            case 3: return ctx.r6.u32;
            case 4: return ctx.r7.u32;
            case 5: return ctx.r8.u32;
            case 6: return ctx.r9.u32;
            case 7: return ctx.r10.u32;
            default: return StackArg32(ctx, index);
            }
        }

        bool LooksLikeBuffer(uint32_t pointer, uint32_t count)
        {
            const bool mapped = (pointer >= kVirtualHeapBegin && pointer < kVirtualHeapEnd) ||
                                (pointer >= kPhysicalHeapBegin && pointer < kPhysicalHeapEnd);
            return mapped && (pointer & 3) == 0 && count > 0 && count <= 0x4000;
        }
    }

    void DispatchInterrupt(uint32_t source, uint32_t /*cpu*/)
    {
        std::lock_guard lock(g_mutex);
        if (!g_callback || g_stop)
            return;
        if (source == 0)
        {
            if (g_vblankPending)
                return;
            g_vblankPending = true;
        }
        if (g_queue.size() < 64)
            g_queue.push_back(source);
        g_wake.notify_one();
    }

    void Shutdown()
    {
        std::lock_guard lock(g_mutex);
        g_stop = true;
        g_wake.notify_all();
    }

    void SetCallback(uint32_t callback, uint32_t userData)
    {
        std::lock_guard lock(g_mutex);
        g_callback = callback;
        g_userData = userData;
        if (callback && !g_thread)
            g_thread = CreateHostGuestThread(InterruptThread);
        Log("VdSetGraphicsInterruptCallback(0x%08X, 0x%08X)", callback, userData);
    }
}

using namespace acme;

// VdInitializeRingBuffer(physical address, log2(size in qwords))
PPC_FUNC(__imp__VdInitializeRingBuffer) { gpu::InitializeRingBuffer(ctx.r3.u32, ctx.r4.u32); }

// VdEnableRingBufferRPtrWriteBack(physical address, log2(block size))
PPC_FUNC(__imp__VdEnableRingBufferRPtrWriteBack) { gpu::EnableReadPointerWriteBack(ctx.r3.u32, ctx.r4.u32); }

PPC_FUNC(__imp__VdSetSystemCommandBufferGpuIdentifierAddress) { (void)ctx; }

// VdGetSystemCommandBuffer(p0, p1): D3D only checks these markers.
PPC_FUNC(__imp__VdGetSystemCommandBuffer)
{
    if (ctx.r3.u32)
    {
        std::memset(ToHost(ctx.r3.u32), 0, 0x94);
        Write32(ctx.r3.u32, 0xBEEF0000);
    }
    if (ctx.r4.u32)
        Write32(ctx.r4.u32, 0xBEEF0001);
}

PPC_FUNC(__imp__VdSetGraphicsInterruptCallback) { video::SetCallback(ctx.r3.u32, ctx.r4.u32); }

PPC_FUNC(__imp__VdInitializeEngines) { ctx.r3.u64 = 1; }
PPC_FUNC(__imp__VdShutdownEngines) { (void)ctx; }
PPC_FUNC(__imp__VdIsHSIOTrainingSucceeded) { ctx.r3.u64 = 1; }
PPC_FUNC(__imp__VdRetrainEDRAM) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdRetrainEDRAMWorker) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdEnableDisableClockGating) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdQueryVideoFlags) { ctx.r3.u64 = 3; } // widescreen | 720p
PPC_FUNC(__imp__VdSetDisplayMode) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdSetDisplayModeOverride) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdCallGraphicsNotificationRoutines) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdEnableClosedCaption) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdSetCGMSOption) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdSetWSSOption) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdTurnDisplayOn) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdTurnDisplayOff) { ctx.r3.u64 = 0; }

// VdPersistDisplay(unknown, PVOID* result)
PPC_FUNC(__imp__VdPersistDisplay)
{
    if (ctx.r4.u32)
        Write32(ctx.r4.u32, g_physicalHeap.Alloc(64, 32));
    ctx.r3.u64 = 1;
}

// VdGetCurrentDisplayGamma(DWORD* type, float* power)
PPC_FUNC(__imp__VdGetCurrentDisplayGamma)
{
    if (ctx.r3.u32)
        Write32(ctx.r3.u32, 1);
    if (ctx.r4.u32)
        video::WriteFloat(ctx.r4.u32, 2.22222233f);
}

// VdGetCurrentDisplayInformation(X_DISPLAY_INFO*): 1280x720, 60 Hz.
PPC_FUNC(__imp__VdGetCurrentDisplayInformation)
{
    const uint32_t p = ctx.r3.u32;
    if (!p)
        return;
    std::memset(ToHost(p), 0, 0x58);
    Write16(p + 0x00, 1280);  // front buffer width
    Write16(p + 0x02, 720);   // front buffer height
    Write8(p + 0x04, 0);      // colour format
    Write8(p + 0x05, 0);      // pixel format
    // Scaler parameters: source rectangle, then the scaled output size.
    Write32(p + 0x08, 0);
    Write32(p + 0x0C, 0);
    Write32(p + 0x10, 1280);
    Write32(p + 0x14, 720);
    Write32(p + 0x18, 1280);
    Write32(p + 0x1C, 720);
    Write16(p + 0x3C, 1280);  // display width
    Write16(p + 0x3E, 720);   // display height
    video::WriteFloat(p + 0x40, 60.0f);
    Write32(p + 0x44, 0);     // interlaced
    Write8(p + 0x48, 0);
    Write16(p + 0x4A, 1280);  // actual display width
    Write16(p + 0x4C, 720);   // actual display height
}

// VdInitializeScalerCommandBuffer(... 9 or 10 scaler parameters ..., dest, dwordCount):
// the buffer D3D copies into the ring to program the scaler. The GPU here has
// no scaler, so it is filled with type-2 NOPs. Kernel versions differ in how
// many parameters come first, so the (pointer, count) pair is located by shape.
PPC_FUNC(__imp__VdInitializeScalerCommandBuffer)
{
    for (int index : { 10, 9, 11 })
    {
        const uint32_t dest = video::Argument(ctx, index), count = video::Argument(ctx, index + 1);
        if (!video::LooksLikeBuffer(dest, count))
            continue;
        for (uint32_t i = 0; i < count; i++)
            Write32(dest + i * 4, gpu::pm4::Type2());
        ctx.r3.u64 = count;
        return;
    }
    Log("VdInitializeScalerCommandBuffer: no destination buffer recognised; nothing written");
    ctx.r3.u64 = 0;
}

// VdSwap(ring pointer, fetch constant, ?, system buffer, ?, front buffer*, format*, colour space*, width*, height*):
// writes 64 dwords into the ring: the front buffer's fetch constant and a
// swap packet the GPU turns into a presented frame.
PPC_FUNC(__imp__VdSwap)
{
    namespace pm4 = gpu::pm4;
    const uint32_t ring = ctx.r3.u32, fetch = ctx.r4.u32;
    const uint32_t frontBufferPtr = ctx.r8.u32;
    const uint32_t widthPtr = StackArg32(ctx, 8), heightPtr = StackArg32(ctx, 9);
    const uint32_t frontBuffer = frontBufferPtr ? Read32(frontBufferPtr) : 0;
    const uint32_t width = widthPtr ? Read32(widthPtr) : 1280;
    const uint32_t height = heightPtr ? Read32(heightPtr) : 720;

    uint32_t i = 0;
    auto put = [&](uint32_t v) { Write32(ring + 4 * i++, v); };
    uint32_t fetchDwords[6] = {};
    for (uint32_t k = 0; k < 6 && fetch; k++)
        fetchDwords[k] = Read32(fetch + 4 * k);
    // r9 points at the front buffer's texture format (k_8_8_8_8 or k_2_10_10_10_AS_16_16_16_16).
    const uint32_t formatPtr = ctx.r9.u32;
    if (formatPtr && Read32(formatPtr) < 64)
        fetchDwords[1] = (fetchDwords[1] & ~0x3Fu) | Read32(formatPtr);
    put(pm4::Type0(gpu::reg::SHADER_CONSTANT_FETCH_00_0, 6));
    for (uint32_t v : fetchDwords)
        put(v);
    put(pm4::Type3(pm4::XE_SWAP, 4));
    put(pm4::kSwapSignature);
    put(frontBuffer);
    put(width);
    put(height);
    while (i < 64)
        put(pm4::Type2());
    ctx.r3.u64 = 0;
}
