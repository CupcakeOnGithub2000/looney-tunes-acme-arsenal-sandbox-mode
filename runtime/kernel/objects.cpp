#include "runtime/kernel/objects.h"
#include "runtime/memory.h"
#include "runtime/thread.h"

#include <thread>
#include <unordered_map>

namespace acme
{
    std::mutex g_dispatchMutex;
    std::condition_variable g_dispatchCv;

    namespace
    {
        std::mutex g_handleMutex;
        std::unordered_map<uint32_t, std::shared_ptr<KernelObject>> g_handles;
        uint32_t g_nextHandle = 0xF8000004; // looks like a real 360 handle; never 0 or a pseudo-handle

        std::mutex g_addressMutex;
        std::unordered_map<uint32_t, std::shared_ptr<KernelObject>> g_byAddress;
    }

    uint32_t CreateHandle(std::shared_ptr<KernelObject> object)
    {
        std::lock_guard lock(g_handleMutex);
        const uint32_t handle = g_nextHandle;
        g_nextHandle += 4;
        g_handles.emplace(handle, std::move(object));
        return handle;
    }

    std::shared_ptr<KernelObject> LookupHandle(uint32_t handle)
    {
        if (handle == kCurrentThreadHandle)
        {
            GuestThread* self = CurrentGuestThread();
            return self ? self->shared_from_this() : nullptr;
        }

        std::lock_guard lock(g_handleMutex);
        auto it = g_handles.find(handle);
        return it == g_handles.end() ? nullptr : it->second;
    }

    bool CloseHandle(uint32_t handle)
    {
        std::lock_guard lock(g_handleMutex);
        return g_handles.erase(handle) != 0;
    }

    uint32_t GetGuestStub(const std::shared_ptr<KernelObject>& object)
    {
        std::lock_guard lock(g_addressMutex);
        if (object->guestStub == 0)
        {
            if (auto thread = std::dynamic_pointer_cast<GuestThread>(object))
                object->guestStub = thread->kthread; // KTHREAD pointer, as the real kernel returns
            else
                object->guestStub = AllocKernel(0x20);
            g_byAddress[object->guestStub] = object;
        }
        return object->guestStub;
    }

    std::shared_ptr<KernelObject> LookupOrCreateDispatcherObject(uint32_t address)
    {
        std::lock_guard lock(g_addressMutex);
        if (auto it = g_byAddress.find(address); it != g_byAddress.end())
            return it->second;

        // DISPATCHER_HEADER { u8 Type; u8 Absolute; u8 ProcessType; u8 Inserted; be32 SignalState; ... }
        const uint8_t type = Read8(address);
        const int32_t signalState = int32_t(Read32(address + 4));
        std::shared_ptr<KernelObject> object;
        switch (type)
        {
        case 0: object = std::make_shared<EventObject>(true, signalState != 0); break;  // NotificationEvent
        case 1: object = std::make_shared<EventObject>(false, signalState != 0); break; // SynchronizationEvent
        case 5: object = std::make_shared<SemaphoreObject>(signalState, int32_t(Read32(address + 0x10))); break;
        default:
            Log("dispatcher object at 0x%08X has unsupported type %u; treating it as an auto-reset event", address, type);
            object = std::make_shared<EventObject>(false, signalState != 0);
            break;
        }
        object->guestStub = address;
        g_byAddress.emplace(address, object);
        return object;
    }

    std::optional<Clock::time_point> DeadlineFromGuestTimeout(uint32_t timeoutPtr)
    {
        if (timeoutPtr == 0)
            return std::nullopt; // infinite

        const int64_t value = int64_t(Read64(timeoutPtr));
        if (value <= 0)
            return Clock::now() + std::chrono::nanoseconds(-value * 100);

        // Absolute FILETIME: convert to a relative wait from the host clock.
        const auto nowFiletime = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count() / 100 + 116444736000000000LL;
        const int64_t delta = value - nowFiletime;
        return Clock::now() + std::chrono::nanoseconds(delta > 0 ? delta * 100 : 0);
    }

    uint32_t WaitForObjects(PPCContext& ctx, std::span<const std::shared_ptr<KernelObject>> objects,
        bool waitAll, bool alertable, std::optional<Clock::time_point> deadline)
    {
        GuestThread* self = CurrentGuestThread();

        for (;;)
        {
            bool runApcs = false;
            {
                std::unique_lock lock(g_dispatchMutex);
                for (;;)
                {
                    if (waitAll)
                    {
                        bool all = true;
                        for (const auto& o : objects)
                            all = all && o && o->IsSignaled();
                        if (all)
                        {
                            for (const auto& o : objects)
                                o->OnAcquired();
                            return status::SUCCESS;
                        }
                    }
                    else
                    {
                        for (size_t i = 0; i < objects.size(); i++)
                        {
                            if (objects[i] && objects[i]->IsSignaled())
                            {
                                objects[i]->OnAcquired();
                                return status::SUCCESS + uint32_t(i);
                            }
                        }
                    }

                    if (alertable && self && !self->apcs.empty())
                    {
                        runApcs = true;
                        break;
                    }

                    if (deadline)
                    {
                        if (Clock::now() >= *deadline)
                            return status::TIMEOUT;
                        g_dispatchCv.wait_until(lock, *deadline);
                    }
                    else
                    {
                        g_dispatchCv.wait(lock);
                    }
                }
            }

            if (runApcs && DeliverApcs(ctx))
                return status::USER_APC;
        }
    }

    void SignalEvent(EventObject& event, bool pulse)
    {
        {
            std::lock_guard lock(g_dispatchMutex);
            event.signaled = true;
        }
        g_dispatchCv.notify_all();
        if (pulse)
        {
            std::this_thread::yield();
            std::lock_guard lock(g_dispatchMutex);
            event.signaled = false;
        }
    }

    void ResetEvent(EventObject& event)
    {
        std::lock_guard lock(g_dispatchMutex);
        event.signaled = false;
    }
}
