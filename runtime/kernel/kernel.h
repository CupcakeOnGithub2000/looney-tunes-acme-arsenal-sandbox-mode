#pragma once
#include <cstdint>

namespace acme
{
    // Measures the host TSC. The generated code turns `mftb` into __rdtsc(),
    // so KeQueryPerformanceFrequency must return the TSC rate, not the
    // Xenon's 50 MHz timebase.
    void TimeInit();
    uint64_t TscFrequency();

    // Starts the host thread that keeps KeTimeStampBundle current.
    void StartKernelTimers();
}
