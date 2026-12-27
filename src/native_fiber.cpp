/* SPDX-License-Identifier: MIT */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
#include "gcnllr/native_fiber.h"
#include <new>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__linux__)
#include <cstdint>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#else
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <thread>
#endif

struct GcnNativeFiber {
    GcnNativeFibers* owner{};
    GcnNativeFiber* next{};
    GcnNativeFiberEntry entry{};
    void* user{};
    bool finished{};
#if defined(_WIN32)
    void* handle{};
#elif defined(__linux__)
    ucontext_t handle{};
    void* stack{};
    std::size_t stack_bytes{};
#else
    std::thread thread;
    bool discarded{};
#endif
};

struct GcnNativeFibers {
    GcnNativeFiber root;
    GcnNativeFiber* current{&root};
    GcnNativeFiber* created{};
#if defined(_WIN32)
    bool converted{};
#elif !defined(__linux__)
    std::mutex mutex;
    std::condition_variable runnable;
    bool closing{};
#endif
};

#if defined(_WIN32)
static void CALLBACK run_fiber(void* user) {
    auto* fiber = static_cast<GcnNativeFiber*>(user);
    auto* set = fiber->owner;
    fiber->entry(fiber->user);
    fiber->finished = true;
    set->current = &set->root;
    SwitchToFiber(set->root.handle);
}
#elif defined(__linux__)
static void run_fiber(std::uint32_t low, std::uint32_t high) {
    const auto address=(std::uint64_t(high)<<32)|low;
    auto* fiber=reinterpret_cast<GcnNativeFiber*>(static_cast<std::uintptr_t>(address));
    fiber->entry(fiber->user);
    fiber->finished=true;
    fiber->owner->current=&fiber->owner->root;
    // uc_link keeps CPU and renderer on the same operating-system thread.
}
#else
static void run_fiber(GcnNativeFiber* fiber) {
    auto* set = fiber->owner;
    {
        std::unique_lock lock(set->mutex);
        set->runnable.wait(lock, [&] { return set->closing || fiber->discarded || set->current == fiber; });
        if (set->closing || fiber->discarded)
            return;
    }
    fiber->entry(fiber->user);
    {
        std::lock_guard lock(set->mutex);
        fiber->finished = true;
        if (set->current == fiber)
            set->current = &set->root;
    }
    set->runnable.notify_all();
}
#endif

GcnNativeFibers* gcn_native_fibers_open(void) {
    auto* set = new (std::nothrow) GcnNativeFibers;
    if (!set)
        return nullptr;
    set->root.owner = set;
#if defined(_WIN32)
    if (IsThreadAFiber()) {
        set->root.handle = GetCurrentFiber();
    } else {
        set->root.handle = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
        set->converted = true;
    }
    if (!set->root.handle) {
        delete set;
        return nullptr;
    }
#endif
    return set;
}

GcnNativeFiber* gcn_native_fibers_root(GcnNativeFibers* set) {
    return &set->root;
}

GcnNativeFiber* gcn_native_fibers_current(GcnNativeFibers* set) {
#if !defined(_WIN32) && !defined(__linux__)
    std::lock_guard lock(set->mutex);
#endif
    return set->current;
}

GcnNativeFiber* gcn_native_fiber_create(GcnNativeFibers* set, GcnNativeFiberEntry entry, void* user) {
    if (!entry)
        return nullptr;
    auto* fiber = new (std::nothrow) GcnNativeFiber;
    if (!fiber)
        return nullptr;
    fiber->owner = set;
    fiber->entry = entry;
    fiber->user = user;
#if defined(_WIN32)
    fiber->handle = CreateFiberEx(0, 0, FIBER_FLAG_FLOAT_SWITCH, run_fiber, fiber);
    if (!fiber->handle) {
        delete fiber;
        return nullptr;
    }
#elif defined(__linux__)
    const long page=sysconf(_SC_PAGESIZE);
    if(page<=0 || getcontext(&fiber->handle)!=0) {
        delete fiber;
        return nullptr;
    }
    constexpr std::size_t stack_size=1024u*1024u;
    const std::size_t guard=static_cast<std::size_t>(page);
    const std::size_t usable=((stack_size+guard-1)/guard)*guard;
    fiber->stack_bytes=guard+usable;
    fiber->stack=mmap(nullptr,fiber->stack_bytes,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(fiber->stack==MAP_FAILED) {
        delete fiber;
        return nullptr;
    }
    auto* bottom=static_cast<char*>(fiber->stack)+guard;
    if(mprotect(bottom,usable,PROT_READ|PROT_WRITE)!=0) {
        munmap(fiber->stack,fiber->stack_bytes);
        delete fiber;
        return nullptr;
    }
    fiber->handle.uc_stack.ss_sp=bottom;
    fiber->handle.uc_stack.ss_size=usable;
    fiber->handle.uc_stack.ss_flags=0;
    fiber->handle.uc_link=&set->root.handle;
    const auto address=std::uint64_t(reinterpret_cast<std::uintptr_t>(fiber));
    makecontext(&fiber->handle,reinterpret_cast<void (*)()>(run_fiber),2,
                std::uint32_t(address),std::uint32_t(address>>32));
#else
    try {
        fiber->thread = std::thread(run_fiber, fiber);
    } catch (const std::system_error&) {
        delete fiber;
        return nullptr;
    }
#endif
    fiber->next = set->created;
    set->created = fiber;
    return fiber;
}

bool gcn_native_fiber_switch_to(GcnNativeFibers* set, GcnNativeFiber* fiber) {
    if (!fiber || fiber->owner != set)
        return false;
#if !defined(_WIN32) && !defined(__linux__)
    std::unique_lock lock(set->mutex);
    if (set->closing)
        return false;
#endif
    if (fiber->finished)
        return false;
    auto* previous = set->current;
    if (previous == fiber)
        return true;
    set->current = fiber;
#if defined(_WIN32)
    SwitchToFiber(fiber->handle);
    return true;
#elif defined(__linux__)
    if(swapcontext(&previous->handle,&fiber->handle)==0)return true;
    set->current=previous;
    return false;
#else
    set->runnable.notify_all();
    set->runnable.wait(lock, [&] { return set->closing || previous->discarded || set->current == previous; });
    return !set->closing && !previous->discarded;
#endif
}

bool gcn_native_fiber_discard(GcnNativeFibers* set, GcnNativeFiber* fiber) {
    if (!fiber || fiber->owner!=set || fiber==&set->root)
        return false;
#if !defined(_WIN32) && !defined(__linux__)
    std::unique_lock lock(set->mutex);
#endif
    if(fiber==set->current)return false;
    GcnNativeFiber** entry=&set->created;
    while(*entry && *entry!=fiber)entry=&(*entry)->next;
    if(!*entry)return false;
    *entry=fiber->next;
#if defined(_WIN32)
    DeleteFiber(fiber->handle);
#elif defined(__linux__)
    munmap(fiber->stack,fiber->stack_bytes);
#else
    fiber->discarded=true;
    lock.unlock();
    set->runnable.notify_all();
    fiber->thread.join();
#endif
    delete fiber;
    return true;
}

void gcn_native_fibers_close(GcnNativeFibers* set) {
    if (!set)
        return;
#if !defined(_WIN32) && !defined(__linux__)
    {
        std::lock_guard lock(set->mutex);
        set->closing = true;
    }
    set->runnable.notify_all();
#endif
    while (set->created) {
        auto* fiber = set->created;
        set->created = fiber->next;
#if defined(_WIN32)
        DeleteFiber(fiber->handle);
#elif defined(__linux__)
        munmap(fiber->stack,fiber->stack_bytes);
#else
        fiber->thread.join();
#endif
        delete fiber;
    }
#if defined(_WIN32)
    if (set->converted)
        ConvertFiberToThread();
#endif
    delete set;
}
