// Synchronisation and thread imports: events, semaphores, mutants, waits,
// critical sections, spin locks, TLS, thread creation, object references.
#include "runtime/guest.h"
#include "runtime/kernel/objects.h"
#include "runtime/loader.h"
#include "runtime/memory.h"
#include "runtime/thread.h"

#include <array>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <vector>

namespace acme
{
    namespace
    {
        constexpr uint32_t STATUS_SEMAPHORE_LIMIT_EXCEEDED = 0xC0000047;
        constexpr uint32_t STATUS_MUTANT_NOT_OWNED = 0xC0000046;

        struct MutantObject final : KernelObject
        {
            uint32_t owner = 0; // guest thread id
            uint32_t count = 0;
            bool IsSignaled() const override { return count == 0 || owner == CurrentGuestThreadId(); }
            void OnAcquired() override { owner = CurrentGuestThreadId(); ++count; }
            const char* TypeName() const override { return "Mutant"; }
        };

        // ---- Critical sections ------------------------------------------------
        // X_RTL_CRITICAL_SECTION: { DISPATCHER_HEADER (0x10); be32 LockCount @0x10;
        //                           be32 RecursionCount @0x14; be32 OwningThread @0x18 }
        std::mutex g_csMutex;
        std::unordered_map<uint32_t, std::unique_ptr<std::recursive_mutex>> g_criticalSections;

        std::recursive_mutex& CriticalSectionFor(uint32_t cs)
        {
            std::lock_guard lock(g_csMutex);
            auto& slot = g_criticalSections[cs];
            if (!slot)
                slot = std::make_unique<std::recursive_mutex>();
            return *slot;
        }

        void InitCriticalSection(uint32_t cs)
        {
            Write8(cs + 0x00, 1);            // header type (as the real init writes)
            Write32(cs + 0x10, 0xFFFFFFFF);  // LockCount = -1
            Write32(cs + 0x14, 0);           // RecursionCount
            Write32(cs + 0x18, 0);           // OwningThread
            CriticalSectionFor(cs);
        }

        uint32_t CurrentKThread()
        {
            GuestThread* self = CurrentGuestThread();
            return self ? self->kthread : 0;
        }

        // ---- TLS ----------------------------------------------------------------
        constexpr size_t kTlsSlots = 128;
        std::mutex g_tlsMutex;
        std::array<bool, kTlsSlots> g_tlsUsed{};
        thread_local std::array<uint32_t, kTlsSlots> t_tlsValues{};

        // ---- Helpers --------------------------------------------------------------
        std::shared_ptr<KernelObject> ObjectFromHandleOrPointer(uint32_t value)
        {
            if (auto byHandle = LookupHandle(value))
                return byHandle;
            return LookupOrCreateDispatcherObject(value);
        }

        uint32_t WaitResultForDelay(uint32_t st) { return st == status::TIMEOUT ? status::SUCCESS : st; }
    }
}

using namespace acme;

// ---- Events -------------------------------------------------------------------

// NtCreateEvent(PHANDLE, POBJECT_ATTRIBUTES, EVENT_TYPE, BOOLEAN InitialState)
PPC_FUNC(__imp__NtCreateEvent)
{
    auto event = std::make_shared<EventObject>(ctx.r5.u32 == 0 /*NotificationEvent*/, (ctx.r6.u32 & 0xFF) != 0);
    Write32(ctx.r3.u32, CreateHandle(event));
    ctx.r3.u64 = status::SUCCESS;
}

// NtSetEvent(HANDLE, PLONG PreviousState)
PPC_FUNC(__imp__NtSetEvent)
{
    auto event = LookupHandleAs<EventObject>(ctx.r3.u32);
    if (!event) { ctx.r3.u64 = status::INVALID_HANDLE; return; }
    if (ctx.r4.u32) Write32(ctx.r4.u32, event->signaled ? 1 : 0);
    SignalEvent(*event);
    ctx.r3.u64 = status::SUCCESS;
}

// NtPulseEvent(HANDLE, PLONG PreviousState)
PPC_FUNC(__imp__NtPulseEvent)
{
    auto event = LookupHandleAs<EventObject>(ctx.r3.u32);
    if (!event) { ctx.r3.u64 = status::INVALID_HANDLE; return; }
    if (ctx.r4.u32) Write32(ctx.r4.u32, event->signaled ? 1 : 0);
    SignalEvent(*event, true);
    ctx.r3.u64 = status::SUCCESS;
}

// NtClearEvent(HANDLE)
PPC_FUNC(__imp__NtClearEvent)
{
    auto event = LookupHandleAs<EventObject>(ctx.r3.u32);
    if (!event) { ctx.r3.u64 = status::INVALID_HANDLE; return; }
    ResetEvent(*event);
    ctx.r3.u64 = status::SUCCESS;
}

// KeInitializeEvent(PKEVENT, EVENT_TYPE, BOOLEAN State)
PPC_FUNC(__imp__KeInitializeEvent)
{
    const uint32_t ev = ctx.r3.u32;
    Write8(ev + 0, uint8_t(ctx.r4.u32)); // Type
    Write8(ev + 1, 0);
    Write8(ev + 2, 4);                   // Size in dwords
    Write8(ev + 3, 0);
    Write32(ev + 4, ctx.r5.u32 & 0xFF);  // SignalState
    Write32(ev + 8, ev + 8);             // empty wait list
    Write32(ev + 12, ev + 8);
    auto object = LookupOrCreateDispatcherObject(ev);
    if (auto e = std::dynamic_pointer_cast<EventObject>(object))
    {
        std::lock_guard lock(g_dispatchMutex);
        e->manualReset = ctx.r4.u32 == 0;
        e->signaled = (ctx.r5.u32 & 0xFF) != 0;
    }
}

// KeSetEvent(PKEVENT, KPRIORITY Increment, BOOLEAN Wait) -> previous state
PPC_FUNC(__imp__KeSetEvent)
{
    auto event = std::dynamic_pointer_cast<EventObject>(LookupOrCreateDispatcherObject(ctx.r3.u32));
    const uint32_t ev = ctx.r3.u32;
    if (!event) { ctx.r3.u64 = 0; return; }
    const uint32_t previous = event->signaled ? 1 : 0;
    SignalEvent(*event);
    Write32(ev + 4, 1);
    ctx.r3.u64 = previous;
}

// KeResetEvent(PKEVENT) -> previous state
PPC_FUNC(__imp__KeResetEvent)
{
    auto event = std::dynamic_pointer_cast<EventObject>(LookupOrCreateDispatcherObject(ctx.r3.u32));
    const uint32_t ev = ctx.r3.u32;
    if (!event) { ctx.r3.u64 = 0; return; }
    const uint32_t previous = event->signaled ? 1 : 0;
    ResetEvent(*event);
    Write32(ev + 4, 0);
    ctx.r3.u64 = previous;
}

// KePulseEvent(PKEVENT, KPRIORITY, BOOLEAN) -> previous state
PPC_FUNC(__imp__KePulseEvent)
{
    auto event = std::dynamic_pointer_cast<EventObject>(LookupOrCreateDispatcherObject(ctx.r3.u32));
    if (!event) { ctx.r3.u64 = 0; return; }
    const uint32_t previous = event->signaled ? 1 : 0;
    SignalEvent(*event, true);
    ctx.r3.u64 = previous;
}

// ---- Semaphores -----------------------------------------------------------------

// NtCreateSemaphore(PHANDLE, POBJECT_ATTRIBUTES, LONG Initial, LONG Maximum)
PPC_FUNC(__imp__NtCreateSemaphore)
{
    auto sem = std::make_shared<SemaphoreObject>(ctx.r5.s32, ctx.r6.s32);
    Write32(ctx.r3.u32, CreateHandle(sem));
    ctx.r3.u64 = status::SUCCESS;
}

// NtReleaseSemaphore(HANDLE, LONG ReleaseCount, PLONG PreviousCount)
PPC_FUNC(__imp__NtReleaseSemaphore)
{
    auto sem = LookupHandleAs<SemaphoreObject>(ctx.r3.u32);
    if (!sem) { ctx.r3.u64 = status::INVALID_HANDLE; return; }
    uint32_t st = status::SUCCESS;
    {
        std::lock_guard lock(g_dispatchMutex);
        if (ctx.r5.u32) Write32(ctx.r5.u32, uint32_t(sem->count));
        if (sem->count + ctx.r4.s32 > sem->limit)
            st = STATUS_SEMAPHORE_LIMIT_EXCEEDED;
        else
            sem->count += ctx.r4.s32;
    }
    g_dispatchCv.notify_all();
    ctx.r3.u64 = st;
}

// KeInitializeSemaphore(PKSEMAPHORE, LONG Count, LONG Limit)
PPC_FUNC(__imp__KeInitializeSemaphore)
{
    const uint32_t sem = ctx.r3.u32;
    Write8(sem + 0, 5);
    Write8(sem + 2, 5);
    Write32(sem + 4, ctx.r4.u32);
    Write32(sem + 8, sem + 8);
    Write32(sem + 12, sem + 8);
    Write32(sem + 0x10, ctx.r5.u32);
    auto object = std::dynamic_pointer_cast<SemaphoreObject>(LookupOrCreateDispatcherObject(sem));
    if (object)
    {
        std::lock_guard lock(g_dispatchMutex);
        object->count = ctx.r4.s32;
        object->limit = ctx.r5.s32;
    }
}

// KeReleaseSemaphore(PKSEMAPHORE, KPRIORITY, LONG Adjustment, BOOLEAN Wait) -> previous count
PPC_FUNC(__imp__KeReleaseSemaphore)
{
    auto sem = std::dynamic_pointer_cast<SemaphoreObject>(LookupOrCreateDispatcherObject(ctx.r3.u32));
    if (!sem) { ctx.r3.u64 = 0; return; }
    int32_t previous;
    {
        std::lock_guard lock(g_dispatchMutex);
        previous = sem->count;
        sem->count = std::min(sem->limit, sem->count + ctx.r5.s32);
    }
    g_dispatchCv.notify_all();
    ctx.r3.u64 = uint32_t(previous);
}

// ---- Mutants --------------------------------------------------------------------

// NtCreateMutant(PHANDLE, POBJECT_ATTRIBUTES, BOOLEAN InitialOwner)
PPC_FUNC(__imp__NtCreateMutant)
{
    auto mutant = std::make_shared<MutantObject>();
    if (ctx.r5.u32 & 0xFF)
    {
        mutant->owner = CurrentGuestThreadId();
        mutant->count = 1;
    }
    Write32(ctx.r3.u32, CreateHandle(mutant));
    ctx.r3.u64 = status::SUCCESS;
}

// NtReleaseMutant(HANDLE, PLONG PreviousCount)
PPC_FUNC(__imp__NtReleaseMutant)
{
    auto mutant = LookupHandleAs<MutantObject>(ctx.r3.u32);
    if (!mutant) { ctx.r3.u64 = status::INVALID_HANDLE; return; }
    uint32_t st = status::SUCCESS;
    {
        std::lock_guard lock(g_dispatchMutex);
        if (ctx.r4.u32) Write32(ctx.r4.u32, mutant->count);
        if (mutant->count == 0 || mutant->owner != CurrentGuestThreadId())
            st = STATUS_MUTANT_NOT_OWNED;
        else if (--mutant->count == 0)
            mutant->owner = 0;
    }
    g_dispatchCv.notify_all();
    ctx.r3.u64 = st;
}

// ---- Waits ----------------------------------------------------------------------

// NtWaitForSingleObjectEx(HANDLE, KPROCESSOR_MODE, BOOLEAN Alertable, PLARGE_INTEGER Timeout)
PPC_FUNC(__imp__NtWaitForSingleObjectEx)
{
    auto object = LookupHandle(ctx.r3.u32);
    if (!object)
    {
        Log("NtWaitForSingleObjectEx on invalid handle 0x%08X", ctx.r3.u32);
        ctx.r3.u64 = status::INVALID_HANDLE;
        return;
    }
    const std::shared_ptr<KernelObject> objects[] = { object };
    ctx.r3.u64 = WaitForObjects(ctx, objects, false, (ctx.r5.u32 & 0xFF) != 0, DeadlineFromGuestTimeout(ctx.r6.u32));
}

// NtWaitForMultipleObjectsEx(ULONG Count, PHANDLE, WAIT_TYPE, KPROCESSOR_MODE, BOOLEAN Alertable, PLARGE_INTEGER)
PPC_FUNC(__imp__NtWaitForMultipleObjectsEx)
{
    const uint32_t count = ctx.r3.u32, handles = ctx.r4.u32;
    std::vector<std::shared_ptr<KernelObject>> objects;
    for (uint32_t i = 0; i < count; i++)
    {
        auto object = LookupHandle(Read32(handles + i * 4));
        if (!object) { ctx.r3.u64 = status::INVALID_HANDLE; return; }
        objects.push_back(std::move(object));
    }
    ctx.r3.u64 = WaitForObjects(ctx, objects, ctx.r5.u32 == 0 /*WaitAll*/, (ctx.r7.u32 & 0xFF) != 0,
        DeadlineFromGuestTimeout(ctx.r8.u32));
}

// NtSignalAndWaitForSingleObjectEx(HANDLE Signal, HANDLE Wait, KPROCESSOR_MODE, BOOLEAN Alertable, PLARGE_INTEGER)
PPC_FUNC(__imp__NtSignalAndWaitForSingleObjectEx)
{
    auto toSignal = LookupHandle(ctx.r3.u32);
    auto toWait = LookupHandle(ctx.r4.u32);
    if (!toSignal || !toWait) { ctx.r3.u64 = status::INVALID_HANDLE; return; }
    if (auto e = std::dynamic_pointer_cast<EventObject>(toSignal)) SignalEvent(*e);
    else if (auto s = std::dynamic_pointer_cast<SemaphoreObject>(toSignal))
    {
        { std::lock_guard lock(g_dispatchMutex); s->count = std::min(s->limit, s->count + 1); }
        g_dispatchCv.notify_all();
    }
    const std::shared_ptr<KernelObject> objects[] = { toWait };
    ctx.r3.u64 = WaitForObjects(ctx, objects, false, (ctx.r6.u32 & 0xFF) != 0, DeadlineFromGuestTimeout(ctx.r7.u32));
}

// KeWaitForSingleObject(PVOID Object, KWAIT_REASON, KPROCESSOR_MODE, BOOLEAN Alertable, PLARGE_INTEGER)
PPC_FUNC(__imp__KeWaitForSingleObject)
{
    const std::shared_ptr<KernelObject> objects[] = { LookupOrCreateDispatcherObject(ctx.r3.u32) };
    ctx.r3.u64 = WaitForObjects(ctx, objects, false, (ctx.r6.u32 & 0xFF) != 0, DeadlineFromGuestTimeout(ctx.r7.u32));
}

// KeWaitForMultipleObjects(ULONG Count, PVOID* Objects, WAIT_TYPE, KWAIT_REASON, KPROCESSOR_MODE,
//                          BOOLEAN Alertable, PLARGE_INTEGER, PKWAIT_BLOCK)
PPC_FUNC(__imp__KeWaitForMultipleObjects)
{
    std::vector<std::shared_ptr<KernelObject>> objects;
    for (uint32_t i = 0; i < ctx.r3.u32; i++)
        objects.push_back(LookupOrCreateDispatcherObject(Read32(ctx.r4.u32 + i * 4)));
    ctx.r3.u64 = WaitForObjects(ctx, objects, ctx.r5.u32 == 0, (ctx.r8.u32 & 0xFF) != 0,
        DeadlineFromGuestTimeout(ctx.r9.u32));
}

// KeDelayExecutionThread(KPROCESSOR_MODE, BOOLEAN Alertable, PLARGE_INTEGER Interval)
PPC_FUNC(__imp__KeDelayExecutionThread)
{
    const auto deadline = DeadlineFromGuestTimeout(ctx.r5.u32);
    if (deadline && *deadline <= Clock::now())
    {
        std::this_thread::yield(); // Sleep(0)
        ctx.r3.u64 = status::SUCCESS;
        return;
    }
    ctx.r3.u64 = WaitResultForDelay(WaitForObjects(ctx, {}, false, (ctx.r4.u32 & 0xFF) != 0, deadline));
}

// NtYieldExecution()
PPC_FUNC(__imp__NtYieldExecution)
{
    std::this_thread::yield();
    ctx.r3.u64 = status::SUCCESS;
}

// ---- Handles & object references ------------------------------------------------

// NtClose(HANDLE)
PPC_FUNC(__imp__NtClose)
{
    const uint32_t handle = ctx.r3.u32;
    if (handle == kCurrentThreadHandle || handle == kCurrentProcessHandle || CloseHandle(handle))
    {
        ctx.r3.u64 = status::SUCCESS;
        return;
    }
    Log("NtClose on unknown handle 0x%08X", handle);
    ctx.r3.u64 = status::INVALID_HANDLE;
}

// NtDuplicateObject(HANDLE Source, PHANDLE Target, ULONG Options)
PPC_FUNC(__imp__NtDuplicateObject)
{
    auto object = LookupHandle(ctx.r3.u32);
    if (!object) { ctx.r3.u64 = status::INVALID_HANDLE; return; }
    if (ctx.r4.u32) Write32(ctx.r4.u32, CreateHandle(object));
    if (ctx.r5.u32 & 1 /*DUPLICATE_CLOSE_SOURCE*/) CloseHandle(ctx.r3.u32);
    ctx.r3.u64 = status::SUCCESS;
}

// ObReferenceObjectByHandle(HANDLE, POBJECT_TYPE, PVOID* Object)
PPC_FUNC(__imp__ObReferenceObjectByHandle)
{
    auto object = LookupHandle(ctx.r3.u32);
    if (!object) { ctx.r3.u64 = status::INVALID_HANDLE; return; }
    if (ctx.r5.u32) Write32(ctx.r5.u32, GetGuestStub(object));
    ctx.r3.u64 = status::SUCCESS;
}

PPC_FUNC(__imp__ObDereferenceObject) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__ObReferenceObject) { ctx.r3.u64 = 0; }

// ---- Critical sections ----------------------------------------------------------

PPC_FUNC(__imp__RtlInitializeCriticalSection) { InitCriticalSection(ctx.r3.u32); }

PPC_FUNC(__imp__RtlInitializeCriticalSectionAndSpinCount)
{
    InitCriticalSection(ctx.r3.u32);
    ctx.r3.u64 = status::SUCCESS;
}

PPC_FUNC(__imp__RtlEnterCriticalSection)
{
    const uint32_t cs = ctx.r3.u32;
    CriticalSectionFor(cs).lock();
    Write32(cs + 0x10, Read32(cs + 0x10) + 1);
    Write32(cs + 0x14, Read32(cs + 0x14) + 1);
    Write32(cs + 0x18, CurrentKThread());
}

PPC_FUNC(__imp__RtlTryEnterCriticalSection)
{
    const uint32_t cs = ctx.r3.u32;
    if (!CriticalSectionFor(cs).try_lock())
    {
        ctx.r3.u64 = 0;
        return;
    }
    Write32(cs + 0x10, Read32(cs + 0x10) + 1);
    Write32(cs + 0x14, Read32(cs + 0x14) + 1);
    Write32(cs + 0x18, CurrentKThread());
    ctx.r3.u64 = 1;
}

PPC_FUNC(__imp__RtlLeaveCriticalSection)
{
    const uint32_t cs = ctx.r3.u32;
    const uint32_t recursion = Read32(cs + 0x14) - 1;
    Write32(cs + 0x14, recursion);
    Write32(cs + 0x10, Read32(cs + 0x10) - 1);
    if (recursion == 0)
        Write32(cs + 0x18, 0);
    CriticalSectionFor(cs).unlock();
}

// ---- Spin locks (guest u32: 0 = free, else owner KTHREAD) -----------------------

namespace
{
    void AcquireSpin(uint32_t lockAddress)
    {
        auto* word = reinterpret_cast<uint32_t*>(ToHost(lockAddress));
        const uint32_t owner = __builtin_bswap32(CurrentKThread() ? CurrentKThread() : 1);
        for (;;)
        {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(word, &expected, owner, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                return;
            std::this_thread::yield();
        }
    }

    bool TryAcquireSpin(uint32_t lockAddress)
    {
        auto* word = reinterpret_cast<uint32_t*>(ToHost(lockAddress));
        uint32_t expected = 0;
        const uint32_t owner = __builtin_bswap32(CurrentKThread() ? CurrentKThread() : 1);
        return __atomic_compare_exchange_n(word, &expected, owner, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    }

    void ReleaseSpin(uint32_t lockAddress)
    {
        __atomic_store_n(reinterpret_cast<uint32_t*>(ToHost(lockAddress)), 0u, __ATOMIC_RELEASE);
    }
}

PPC_FUNC(__imp__KfAcquireSpinLock) { AcquireSpin(ctx.r3.u32); ctx.r3.u64 = 0; /* old IRQL */ }
PPC_FUNC(__imp__KfReleaseSpinLock) { ReleaseSpin(ctx.r3.u32); }
PPC_FUNC(__imp__KeAcquireSpinLockAtRaisedIrql) { AcquireSpin(ctx.r3.u32); }
PPC_FUNC(__imp__KeReleaseSpinLockFromRaisedIrql) { ReleaseSpin(ctx.r3.u32); }
PPC_FUNC(__imp__KeTryToAcquireSpinLockAtRaisedIrql) { ctx.r3.u64 = TryAcquireSpin(ctx.r3.u32) ? 1 : 0; }

// ---- TLS --------------------------------------------------------------------------

PPC_FUNC(__imp__KeTlsAlloc)
{
    std::lock_guard lock(g_tlsMutex);
    for (uint32_t i = 0; i < kTlsSlots; i++)
    {
        if (!g_tlsUsed[i])
        {
            g_tlsUsed[i] = true;
            ctx.r3.u64 = i;
            return;
        }
    }
    ctx.r3.u64 = 0xFFFFFFFF; // TLS_OUT_OF_INDEXES
}

PPC_FUNC(__imp__KeTlsFree)
{
    std::lock_guard lock(g_tlsMutex);
    if (ctx.r3.u32 < kTlsSlots) g_tlsUsed[ctx.r3.u32] = false;
    ctx.r3.u64 = 1;
}

PPC_FUNC(__imp__KeTlsGetValue)
{
    ctx.r3.u64 = ctx.r3.u32 < kTlsSlots ? t_tlsValues[ctx.r3.u32] : 0;
}

PPC_FUNC(__imp__KeTlsSetValue)
{
    if (ctx.r3.u32 >= kTlsSlots) { ctx.r3.u64 = 0; return; }
    t_tlsValues[ctx.r3.u32] = ctx.r4.u32;
    ctx.r3.u64 = 1;
}

// ---- Threads ----------------------------------------------------------------------

// ExCreateThread(PHANDLE, DWORD StackSize, LPDWORD ThreadId, PVOID XapiThreadStartup,
//                LPTHREAD_START_ROUTINE StartAddress, LPVOID Parameter, DWORD CreationFlags)
PPC_FUNC(__imp__ExCreateThread)
{
    const uint32_t handleOut = ctx.r3.u32, threadIdOut = ctx.r5.u32;
    uint32_t stackSize = ctx.r4.u32 ? ctx.r4.u32 : g_image.defaultStackSize;
    const bool suspended = (ctx.r9.u32 & 0x1) != 0; // CREATE_SUSPENDED

    auto thread = CreateGuestThread(stackSize, suspended, ctx.r7.u32, ctx.r8.u32, ctx.r6.u32);
    GetGuestStub(thread); // register the KTHREAD address for Ke* calls

    if (handleOut) Write32(handleOut, CreateHandle(thread));
    if (threadIdOut) Write32(threadIdOut, thread->id);
    Log("ExCreateThread -> thread %u (start 0x%08X, param 0x%08X, flags 0x%X)",
        thread->id, thread->startAddress, thread->startContext, ctx.r9.u32);
    ctx.r3.u64 = status::SUCCESS;
}

// ExTerminateThread(DWORD ExitCode)
PPC_FUNC(__imp__ExTerminateThread) { ExitCurrentGuestThread(ctx.r3.u32); }

// NtResumeThread(HANDLE, PULONG SuspendCount)
PPC_FUNC(__imp__NtResumeThread)
{
    auto thread = LookupHandleAs<GuestThread>(ctx.r3.u32);
    if (!thread) { ctx.r3.u64 = status::INVALID_HANDLE; return; }
    uint32_t previous = 0;
    ResumeGuestThread(*thread, &previous);
    if (ctx.r4.u32) Write32(ctx.r4.u32, previous);
    ctx.r3.u64 = status::SUCCESS;
}

// NtSuspendThread(HANDLE, PULONG SuspendCount)
PPC_FUNC(__imp__NtSuspendThread)
{
    auto thread = LookupHandleAs<GuestThread>(ctx.r3.u32);
    if (!thread) { ctx.r3.u64 = status::INVALID_HANDLE; return; }
    uint32_t previous = 0;
    SuspendGuestThread(*thread, &previous);
    if (ctx.r4.u32) Write32(ctx.r4.u32, previous);
    ctx.r3.u64 = status::SUCCESS;
}

// KeResumeThread(PKTHREAD) -> previous suspend count
PPC_FUNC(__imp__KeResumeThread)
{
    auto thread = std::dynamic_pointer_cast<GuestThread>(LookupOrCreateDispatcherObject(ctx.r3.u32));
    uint32_t previous = 0;
    if (thread) ResumeGuestThread(*thread, &previous);
    ctx.r3.u64 = previous;
}

// KeSetAffinityThread(PKTHREAD, KAFFINITY, PKAFFINITY Previous)
PPC_FUNC(__imp__KeSetAffinityThread)
{
    if (ctx.r5.u32) Write32(ctx.r5.u32, 0x3F);
    ctx.r3.u64 = status::SUCCESS;
}

PPC_FUNC(__imp__KeSetBasePriorityThread) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__KeQueryBasePriorityThread) { ctx.r3.u64 = 0; }
PPC_FUNC(__imp__KeGetCurrentProcessType) { ctx.r3.u64 = 1; /* PROC_USER */ }
