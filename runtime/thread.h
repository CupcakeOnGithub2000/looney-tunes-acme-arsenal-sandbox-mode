#pragma once
#include "runtime/kernel/objects.h"

#include <deque>
#include <memory>
#include "runtime/platform.h"

#include <functional>

namespace acme
{
    // Kernel APC, as NtReadFile queues it: routine(arg1, arg2, arg3).
    struct Apc
    {
        uint32_t routine;
        uint32_t arg1, arg2, arg3;
    };

    struct GuestThread final : KernelObject
    {
        uint32_t id = 0;

        // One guest block per thread: [KPCR 0xAB0][TLS 0x100][KTHREAD 0x2E0][stack]
        uint32_t block = 0, pcr = 0, tls = 0, kthread = 0, stackLimit = 0, stackBase = 0;

        std::unique_ptr<PPCContext> ctx;

        uint32_t startAddress = 0;   // lpStartAddress
        uint32_t startContext = 0;   // lpParameter
        uint32_t xapiStartup = 0;    // XAPI thread-startup wrapper (may be 0)

        // Protected by g_dispatchMutex:
        int suspendCount = 0;
        bool exited = false;
        uint32_t exitCode = 0;
        std::deque<Apc> apcs;

        platform::Thread host{};

        // Set for threads the runtime itself runs guest code on (GPU
        // interrupts): runs in place of startAddress.
        std::function<void(GuestThread&)> hostBody;

        bool IsSignaled() const override { return exited; }
        const char* TypeName() const override { return "Thread"; }
    };

    GuestThread* CurrentGuestThread();
    uint32_t CurrentGuestThreadId(); // 0 on host-only threads

    // Creates a guest thread. It starts running immediately unless `suspended`.
    std::shared_ptr<GuestThread> CreateGuestThread(uint32_t stackSize, bool suspended,
        uint32_t startAddress, uint32_t startContext, uint32_t xapiStartup);

    // Runs the XEX entry point on a guest thread and blocks until it returns.
    uint32_t RunEntryPoint(uint32_t entry, uint32_t stackSize);
    // Starts the entry point on its own thread; `onExit` runs on that thread
    // when the entry point returns. The main thread stays free for the window.
    void StartEntryPoint(uint32_t entry, uint32_t stackSize, void (*onExit)(uint32_t exitCode));

    // A guest thread (PCR, TLS, stack) that runs host code, which can call
    // into the game with CallGuest(*thread.ctx, ...).
    std::shared_ptr<GuestThread> CreateHostGuestThread(std::function<void(GuestThread&)> body);

    void ResumeGuestThread(GuestThread& thread, uint32_t* previousCount = nullptr);
    void SuspendGuestThread(GuestThread& thread, uint32_t* previousCount = nullptr);

    // Queue an APC for `thread`; it runs at that thread's next alertable wait.
    void QueueApc(GuestThread& thread, const Apc& apc);

    // Run the current thread's pending APCs. Call WITHOUT g_dispatchMutex held.
    // Returns true if at least one ran.
    bool DeliverApcs(PPCContext& ctx);

    // ExTerminateThread: unwinds back to the thread trampoline.
    [[noreturn]] void ExitCurrentGuestThread(uint32_t exitCode);

    // Fills a PPCContext for a thread block (r1, r13, FPSCR).
    void InitGuestContext(GuestThread& thread);
}
