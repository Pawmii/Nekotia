// OS services for the NVIDIA portable runtime. All lock types are trivially destructible.
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include "port.h"

using namespace neko;

namespace {
constexpr uint64_t kInterruptFlag = 1u << 9;

template<class T>
T* create() {
    static_assert(__is_trivially_destructible(T));
    void* memory = heap::alloc(sizeof(T));
    return memory ? new (memory) T{} : nullptr;
}
}

extern "C" {
void* neko_nv_alloc(uint64_t size) {
    // Reject impossible sizes before heap alignment and region header arithmetic.
    if (!size || size > pmm::total_pages() * pmm::kPageSize) return nullptr;
    return heap::alloc(size);
}
void neko_nv_free(void* memory) { heap::free(memory); }
uint64_t neko_nv_time_ns() { return time::uptime_ms() * 1000000ull; }
uint64_t neko_nv_thread() { return sched::current_id(); }

int neko_nv_can_sleep() {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0" : "=r"(flags) : : "memory");
    return (flags & kInterruptFlag) && sched::running() && sched::current();
}

void* neko_nv_create_spin() { return create<sync::SpinLock>(); }
uint64_t neko_nv_lock_spin(void* lock) {
    auto* spin = static_cast<sync::SpinLock*>(lock);
    spin->lock();
    return spin->saved_flags & kInterruptFlag;
}
void neko_nv_unlock_spin(void* lock) {
    // SpinLock owns the saved IRQ state and restores it on the outermost unlock.
    static_cast<sync::SpinLock*>(lock)->unlock();
}

void* neko_nv_create_mutex() { return create<sync::Mutex>(); }
int neko_nv_lock_mutex(void* mutex, int wait) {
    auto* m = static_cast<sync::Mutex*>(mutex);
    if (!wait) return m->try_lock();
    m->lock();
    return 1;
}
void neko_nv_unlock_mutex(void* mutex) { static_cast<sync::Mutex*>(mutex)->unlock(); }

void* neko_nv_create_sem(uint32_t count) {
    auto* sem = create<sync::Semaphore>();
    if (sem) sem->count = count;
    return sem;
}
int neko_nv_wait_sem(void* sem, int wait) {
    auto* s = static_cast<sync::Semaphore*>(sem);
    if (!wait) return s->try_wait();
    s->wait();
    return 1;
}
void neko_nv_signal_sem(void* sem) { static_cast<sync::Semaphore*>(sem)->signal(); }
}
