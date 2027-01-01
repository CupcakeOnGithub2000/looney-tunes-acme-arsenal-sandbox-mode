#pragma once
// Kernel objects, the handle table, and waits.
//
// Every signalable object shares one dispatcher mutex and condition variable.
// That is slow but easy to reason about, and good enough to get through boot.
// Replace it with per-object wait queues once the game runs.
#include "runtime/guest.h"

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>

namespace acme
{
    using Clock = std::chrono::steady_clock;

    extern std::mutex g_dispatchMutex;
    extern std::condition_variable g_dispatchCv;

    struct KernelObject : std::enable_shared_from_this<KernelObject>
    {
        virtual ~KernelObject() = default;
        // Called with g_dispatchMutex held.
        virtual bool IsSignaled() const { return false; }
        virtual void OnAcquired() {}
        virtual const char* TypeName() const = 0;

        // Guest-visible stand-in address (ObReferenceObjectByHandle), created on demand.
        uint32_t guestStub = 0;
    };

    struct EventObject final : KernelObject
    {
        bool manualReset;   // NotificationEvent (type 0) = true, SynchronizationEvent (type 1) = false
        bool signaled;
        EventObject(bool manual, bool initial) : manualReset(manual), signaled(initial) {}
        bool IsSignaled() const override { return signaled; }
        void OnAcquired() override { if (!manualReset) signaled = false; }
        const char* TypeName() const override { return "Event"; }
    };

    struct SemaphoreObject final : KernelObject
    {
        int32_t count, limit;
        SemaphoreObject(int32_t c, int32_t l) : count(c), limit(l) {}
        bool IsSignaled() const override { return count > 0; }
        void OnAcquired() override { --count; }
        const char* TypeName() const override { return "Semaphore"; }
    };

    // ---- Handles ---------------------------------------------------------------
    constexpr uint32_t kCurrentProcessHandle = 0xFFFFFFFF;
    constexpr uint32_t kCurrentThreadHandle  = 0xFFFFFFFE;

    uint32_t CreateHandle(std::shared_ptr<KernelObject> object);
    std::shared_ptr<KernelObject> LookupHandle(uint32_t handle);
    bool CloseHandle(uint32_t handle);

    template <typename T>
    std::shared_ptr<T> LookupHandleAs(uint32_t handle)
    {
        return std::dynamic_pointer_cast<T>(LookupHandle(handle));
    }

    // Objects the guest refers to by address: a KEVENT/KSEMAPHORE it embedded
    // in its own memory, or a stub returned by ObReferenceObjectByHandle.
    std::shared_ptr<KernelObject> LookupOrCreateDispatcherObject(uint32_t guestAddress);
    uint32_t GetGuestStub(const std::shared_ptr<KernelObject>& object);

    // ---- Waiting ---------------------------------------------------------------
    // Timeout is an NT LARGE_INTEGER pointer: null = infinite, negative =
    // relative 100 ns units, positive = absolute system time, 0 = poll.
    std::optional<Clock::time_point> DeadlineFromGuestTimeout(uint32_t timeoutPtr);

    // Returns SUCCESS + index (WaitAny), SUCCESS (WaitAll), TIMEOUT, or
    // USER_APC (alertable wait interrupted; APCs have already run).
    uint32_t WaitForObjects(PPCContext& ctx, std::span<const std::shared_ptr<KernelObject>> objects,
        bool waitAll, bool alertable, std::optional<Clock::time_point> deadline);

    // Signal helpers (lock, change, notify_all).
    void SignalEvent(EventObject& event, bool pulse = false);
    void ResetEvent(EventObject& event);
}
