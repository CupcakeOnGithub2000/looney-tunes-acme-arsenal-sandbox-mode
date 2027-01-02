#pragma once
// Software emulation of the Xbox 360 "Xenos" GPU.
//
// The game's statically linked Direct3D writes PM4 command packets into a
// ring buffer in guest memory and bumps the ring's write pointer through the
// GPU's memory-mapped registers (0x7FC80000). The command processor here
// polls that pointer on its own thread and executes the packets: register
// and constant writes, shader microcode loads, draws, resolves (EDRAM ->
// texture copies), fences and interrupts. Draws run the game's own Xenos
// shader microcode in an interpreter and are rasterised on the CPU into a
// 10 MiB EDRAM model, spread across worker threads. VdSwap frames are
// decoded from guest memory and handed to `Options::present`.
//
// Nothing here depends on SDL or on the recompiled code: the runtime wires
// presentation and guest interrupts in (runtime/kernel/video.cpp, main.cpp).
#include <cstdint>
#include <functional>
#include <vector>

namespace acme::gpu
{
    constexpr uint32_t kMmioBase = 0x7FC80000; // register i at kMmioBase + i * 4

    struct Frame
    {
        uint32_t width = 0, height = 0;
        std::vector<uint32_t> pixels; // RGBA8, red in the low byte, row-major
    };

    struct Options
    {
        unsigned workerThreads = 0; // 0: one per CPU core, minus one
        bool vblank = true;         // 60 Hz vertical-blank interrupts
        // Raises a guest graphics interrupt: source 0 = vertical blank,
        // 1 = command processor (PM4 INTERRUPT). May be called from any GPU thread.
        std::function<void(uint32_t source, uint32_t cpu)> interrupt;
        // Receives each presented frame (VdSwap). Called on the command processor thread.
        std::function<void(Frame&& frame)> present;
    };

    // Reserves nothing: guest memory must already exist (acme::g_base).
    void Init(const Options& options);
    void Shutdown();

    // Physical addresses of the XEX image: guest virtual 0x8xxxxxxx aliases
    // physical memory on the console, so the GPU must map physical addresses
    // inside the image back to the image, not to the physical heap.
    void SetImageRange(uint32_t virtualBase, uint32_t size);
    // Physical (or already-virtual) address -> guest address.
    uint32_t PhysToGuest(uint32_t address);

    // ---- Vd* kernel imports -------------------------------------------------
    void InitializeRingBuffer(uint32_t address, uint32_t sizeLog2);
    void EnableReadPointerWriteBack(uint32_t address, uint32_t blockLog2);

    // ---- Registers ------------------------------------------------------------
    uint32_t ReadRegister(uint32_t index);
    void WriteRegister(uint32_t index, uint32_t value);

    // Executes a command buffer (big-endian PM4 dwords at a guest address) on
    // the calling thread. The command processor thread uses the same code;
    // tests call it directly.
    void ExecuteCommandBuffer(uint32_t guestAddress, uint32_t dwordCount);

    struct Stats
    {
        uint64_t packets = 0, draws = 0, primitives = 0, pixels = 0, resolves = 0, swaps = 0, vblanks = 0;
    };
    Stats GetStats();
}
