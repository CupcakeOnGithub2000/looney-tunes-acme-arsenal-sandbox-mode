#pragma once
#include <cstdint>

namespace acme::video
{
    // gpu::Options::interrupt: queues a call of the guest's graphics interrupt
    // callback (VdSetGraphicsInterruptCallback). source 0 = vblank, 1 = command
    // processor. Vblanks that arrive while one is still pending are merged.
    void DispatchInterrupt(uint32_t source, uint32_t cpu);

    // Stops the interrupt thread (at exit).
    void Shutdown();
}
