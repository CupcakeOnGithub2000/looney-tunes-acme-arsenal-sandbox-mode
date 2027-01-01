#include "runtime/thread.h"
#include "runtime/crash.h"
#include "runtime/memory.h"

#include <algorithm>
#include <thread>
#include <atomic>
#include <csetjmp>

namespace acme
{
    namespace
    {
        // Thread block layout. It follows what Unleashed Recompiled and Xenia
        // set up: the PCR (r13) holds the TLS pointer at +0x0, the current
        // KTHREAD at +0x100 and the CPU number at +0x10C; the KTHREAD holds
        // the thread id at +0x14C. XAPI's GetCurrentThreadId reads that.
        constexpr uint32_t kPcrSize     = 0xAB0;
        constexpr uint32_t kTlsSize     = 0x100;
        constexpr uint32_t kKThreadSize = 0x2E0;
        constexpr uint32_t kMinStack    = 0x40000;
        constexpr size_t   kHostStack   = 16 * 1024 * 1024; // recompiled frames are big

        std::atomic<uint32_t> g_nextThreadId{ 1 };
        std::atomic<uint32_t> g_nextCpu{ 0 };

        thread_local GuestThread* t_current = nullptr;
        thread_local std::jmp_buf* t_exitJump = nullptr;

        struct StartArgs
        {
            std::shared_ptr<GuestThread> thread;
        };

        void RunThreadBody(GuestThread& thread)
        {
            PPCContext& ctx = *thread.ctx;
            if (thread.hostBody)
                thread.hostBody(thread);
            else if (thread.xapiStartup != 0)
                CallGuest(ctx, thread.xapiStartup, { thread.startAddress, thread.startContext });
            else
                thread.exitCode = static_cast<uint32_t>(CallGuest(ctx, thread.startAddress, { thread.startContext }));
        }

        void HostThreadMain(void* p)
        {
            std::unique_ptr<StartArgs> args(static_cast<StartArgs*>(p));
            std::shared_ptr<GuestThread> thread = std::move(args->thread);
            t_current = thread.get();
            InstallThreadAltStack();

            {
                // Honour CREATE_SUSPENDED: wait here until NtResumeThread.
                std::unique_lock lock(g_dispatchMutex);
                g_dispatchCv.wait(lock, [&] { return thread->suspendCount == 0; });
            }

            Log("thread %u started (entry 0x%08X, ctx 0x%08X, xapi 0x%08X)",
                thread->id, thread->startAddress, thread->startContext, thread->xapiStartup);

            std::jmp_buf exitJump;
            t_exitJump = &exitJump;
            if (setjmp(exitJump) == 0)
                RunThreadBody(*thread);
            t_exitJump = nullptr;

            Log("thread %u exited with 0x%08X", thread->id, thread->exitCode);
            {
                std::lock_guard lock(g_dispatchMutex);
                thread->exited = true;
            }
            g_dispatchCv.notify_all();
            t_current = nullptr;
        }

        std::shared_ptr<GuestThread> AllocateThread(uint32_t stackSize)
        {
            auto thread = std::make_shared<GuestThread>();
            thread->id = g_nextThreadId.fetch_add(1);

            stackSize = std::max(kMinStack, (stackSize + 0xFFF) & ~0xFFFu);
            const uint32_t total = kPcrSize + kTlsSize + kKThreadSize + stackSize;
            thread->block = g_virtualHeap.Alloc(total, 0x1000);
            if (thread->block == 0)
                Fatal("out of guest memory allocating a %u-byte thread block", total);

            thread->pcr        = thread->block;
            thread->tls        = thread->pcr + kPcrSize;
            thread->kthread    = thread->tls + kTlsSize;
            thread->stackLimit = thread->kthread + kKThreadSize;
            thread->stackBase  = thread->stackLimit + stackSize;

            Write32(thread->pcr + 0x000, thread->tls);                 // TLS pointer
            Write32(thread->pcr + 0x070, thread->stackBase);           // stack base (Xenia X_KPCR)
            Write32(thread->pcr + 0x074, thread->stackLimit);          // stack limit
            Write32(thread->pcr + 0x100, thread->kthread);             // PRCB.CurrentThread
            Write8 (thread->pcr + 0x10C, uint8_t(g_nextCpu.fetch_add(1) % 6)); // CPU number 0..5
            Write32(thread->tls + 0x010, 0xFFFFFFFF);                  // slot XAPI expects to be -1
            Write32(thread->kthread + 0x14C, thread->id);              // thread id

            thread->ctx = std::make_unique<PPCContext>();
            InitGuestContext(*thread);
            return thread;
        }

        void StartHostThread(const std::shared_ptr<GuestThread>& thread)
        {
            auto* args = new StartArgs{ thread };
            if (!platform::StartThread(thread->host, kHostStack, HostThreadMain, args))
                Fatal("cannot start a host thread: %s", platform::LastErrorMessage().c_str());
        }
    }

    GuestThread* CurrentGuestThread() { return t_current; }
    uint32_t CurrentGuestThreadId() { return t_current ? t_current->id : 0; }

    void InitGuestContext(GuestThread& thread)
    {
        PPCContext& ctx = *thread.ctx;
        ctx.r1.u64 = (thread.stackBase - 0x100) & ~0xFu; // leave a little headroom above the first frame
        ctx.r13.u64 = thread.pcr;
        ctx.fpscr.loadFromHost();
    }

    std::shared_ptr<GuestThread> CreateGuestThread(uint32_t stackSize, bool suspended,
        uint32_t startAddress, uint32_t startContext, uint32_t xapiStartup)
    {
        auto thread = AllocateThread(stackSize);
        thread->startAddress = startAddress;
        thread->startContext = startContext;
        thread->xapiStartup = xapiStartup;
        thread->suspendCount = suspended ? 1 : 0;
        StartHostThread(thread);
        return thread;
    }

    uint32_t RunEntryPoint(uint32_t entry, uint32_t stackSize)
    {
        auto thread = AllocateThread(stackSize);
        thread->startAddress = entry;
        StartHostThread(thread);
        platform::JoinThread(thread->host);
        return thread->exitCode;
    }

    std::shared_ptr<GuestThread> CreateHostGuestThread(std::function<void(GuestThread&)> body)
    {
        auto thread = AllocateThread(kMinStack);
        thread->hostBody = std::move(body);
        StartHostThread(thread);
        return thread;
    }

    void StartEntryPoint(uint32_t entry, uint32_t stackSize, void (*onExit)(uint32_t exitCode))
    {
        std::thread([entry, stackSize, onExit]
        {
            const uint32_t code = RunEntryPoint(entry, stackSize);
            if (onExit)
                onExit(code);
        }).detach();
    }

    void ResumeGuestThread(GuestThread& thread, uint32_t* previousCount)
    {
        {
            std::lock_guard lock(g_dispatchMutex);
            if (previousCount)
                *previousCount = uint32_t(thread.suspendCount);
            if (thread.suspendCount > 0)
                --thread.suspendCount;
        }
        g_dispatchCv.notify_all();
    }

    void SuspendGuestThread(GuestThread& thread, uint32_t* previousCount)
    {
        // Only threads that have not started yet can really be held. Suspending
        // a running thread needs cooperative checkpoints, which this starter
        // runtime does not have.
        std::lock_guard lock(g_dispatchMutex);
        if (previousCount)
            *previousCount = uint32_t(thread.suspendCount);
        ++thread.suspendCount;
        if (&thread != t_current)
            Log("NtSuspendThread on running thread %u: not supported, it keeps running", thread.id);
    }

    void QueueApc(GuestThread& thread, const Apc& apc)
    {
        {
            std::lock_guard lock(g_dispatchMutex);
            thread.apcs.push_back(apc);
        }
        g_dispatchCv.notify_all();
    }

    bool DeliverApcs(PPCContext& ctx)
    {
        GuestThread* self = t_current;
        if (self == nullptr)
            return false;

        bool delivered = false;
        for (;;)
        {
            Apc apc;
            {
                std::lock_guard lock(g_dispatchMutex);
                if (self->apcs.empty())
                    break;
                apc = self->apcs.front();
                self->apcs.pop_front();
            }
            if (LogFileIo())
                Log("APC 0x%08X(0x%08X, 0x%08X, 0x%08X)", apc.routine, apc.arg1, apc.arg2, apc.arg3);
            CallGuest(ctx, apc.routine, { apc.arg1, apc.arg2, apc.arg3 });
            delivered = true;
        }
        return delivered;
    }

    void ExitCurrentGuestThread(uint32_t exitCode)
    {
        if (t_current == nullptr || t_exitJump == nullptr)
            Fatal("ExTerminateThread outside a guest thread");
        t_current->exitCode = exitCode;
        std::longjmp(*t_exitJump, 1);
    }
}
