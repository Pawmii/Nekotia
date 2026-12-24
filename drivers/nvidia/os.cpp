// OS services for the NVIDIA portable runtime. All lock types are trivially destructible.
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include "../../runtime/src/core/linux_internal.hpp" // the kernel CLOCK_REALTIME service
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

// FIFO turnstile. A queued writer cannot be passed by new readers. Grant a
// single writer or a whole prefix of readers under the guard before waking
// anyone. Wait records live on their owning thread's parked kernel stack.
struct RwWait {
    RwWait* next;
    sched::Thread* thread;
    bool write;
};
struct RwLock {
    sync::RawLock guard;
    RwWait* head;
    RwWait* tail;
    uint32_t readers;
    bool writer;
    bool acquire(bool write, bool wait) {
        cpu::InterruptGuard irq;
        guard.acquire();
        if (!head && !writer && (!write || !readers)) {
            if (write) writer = true;
            else ++readers;
            guard.release();
            return true;
        }
        if (!wait) {
            guard.release();
            return false;
        }
        RwWait entry{nullptr, sched::current(), write};
        if (tail) tail->next = &entry;
        else head = &entry;
        tail = &entry;
        sched::block("nvidia rwlock", &guard);
        return true; // release() handed ownership to this thread
    }
    void release(bool write) {
        cpu::InterruptGuard irq;
        guard.acquire();
        if (write) {
            if (!writer) panic("nvidia: unmatched RW writer release");
            writer = false;
        } else {
            if (!readers) panic("nvidia: unmatched RW reader release");
            --readers;
        }
        if (!readers) {
            while (head && !writer && (!readers || !head->write)) {
                RwWait* first = head;
                head = first->next;
                if (!head) tail = nullptr;
                if (first->write) writer = true;
                else ++readers;
                sched::wake(first->thread); // never access first after wake()
            }
        }
        guard.release();
    }
};

// Upstream's os_wait_queue is a Linux completion with complete_all, not a
// counting event. Completion stays signalled for every future waiter. Waiting
// threads register before releasing this guard, so a wake racing the actual
// park leaves a credit. Each interruptible waiter uses the kernel's normal
// signal/kill cancellation path. Extra credits after a cancellation are
// harmless: no caller will touch the gate again once done is set.
struct Completion {
    sync::SpinLock lock;
    sync::Semaphore gate;
    uint32_t waiters;
    bool done;
    void wait(bool interruptible) {
        {
            sync::ScopedLock g(lock);
            if (done) return;
            ++waiters;
        }
        if (interruptible) gate.wait_interruptible();
        else gate.wait();
        sync::ScopedLock g(lock);
        --waiters;
    }
    void wake() {
        sync::ScopedLock g(lock);
        if (done) return;
        done = true;
        for (uint32_t n = waiters; n; --n) gate.signal();
    }
};

bool busy_us(uint64_t us) {
    if (!us) return true;
    const uint64_t mhz = sysinfo::cpu_mhz();
    if (!mhz) return false; // never claim a delay without a calibrated clock
    // The kernel exposes whole MHz (rounded down), so round up for delays.
    // Restrict individual intervals to keep TSC arithmetic within range.
    while (us) {
        uint64_t step = us > 100 ? 100 : us;
        // Keep each TSC delta on one CPU; don't mask IRQs for a long delay.
        cpu::InterruptGuard pin;
        uint64_t cycles = (mhz + 1) * step;
        uint64_t start = cpu::read_tsc();
        while (cpu::read_tsc() - start < cycles) {
            smp::tlb_service();
            cpu::pause();
        }
        us -= step;
    }
    return true;
}

// Exercised by the in-guest 0xd022 diagnostic. Heap ownership is shared
// with the two kernel threads: even a diagnostic timeout cannot leave them
// with a dangling pointer to a returning ioctl frame.
struct ContentionCheck {
    RwLock rw;
    Completion q;
    uint32_t refs, finished;
};
void put_check(ContentionCheck* c) {
    if (__atomic_sub_fetch(&c->refs, 1u, __ATOMIC_ACQ_REL) == 0) heap::free(c);
}
void reader_check(uint64_t arg) {
    auto* c = reinterpret_cast<ContentionCheck*>(arg);
    c->rw.acquire(false, true);
    c->q.wait(false);
    c->rw.release(false);
    __atomic_add_fetch(&c->finished, 1u, __ATOMIC_RELEASE);
    put_check(c);
}
void writer_check(uint64_t arg) {
    auto* c = reinterpret_cast<ContentionCheck*>(arg);
    c->rw.acquire(true, true);
    c->rw.release(true);
    __atomic_add_fetch(&c->finished, 1u, __ATOMIC_RELEASE);
    put_check(c);
}
bool queued_front(ContentionCheck* c, bool writer) {
    cpu::InterruptGuard irq;
    c->rw.guard.acquire();
    bool ok = c->rw.head && (writer ? c->rw.head->write :
                              (!c->rw.head->write && c->rw.head->next));
    c->rw.guard.release();
    return ok;
}
bool two_waiting(ContentionCheck* c) {
    sync::ScopedLock lock(c->q.lock);
    return c->q.waiters == 2;
}
template<class Condition>
bool await_check(Condition ready) {
    uint64_t start = time::uptime_ms();
    while (!ready()) {
        if (time::uptime_ms() - start >= 1000) return false;
        sched::sleep_ms(1);
    }
    return true;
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
    cpu::InterruptGuard irq;
    auto* core = smp::this_cpu();
    return (irq.flags & kInterruptFlag) && sched::running() &&
           core->current && core->current != core->idle;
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

void* neko_nv_create_rwlock() { return create<RwLock>(); }
int neko_nv_lock_rw(void* lock, int write, int wait) {
    return static_cast<RwLock*>(lock)->acquire(write, wait);
}
void neko_nv_unlock_rw(void* lock, int write) { static_cast<RwLock*>(lock)->release(write); }
void* neko_nv_create_completion() { return create<Completion>(); }
void neko_nv_complete(void* p) { static_cast<Completion*>(p)->wake(); }
void neko_nv_wait_completion(void* p, int interruptible) {
    if (!neko_nv_can_sleep()) panic("nvidia: completion wait in atomic context");
    static_cast<Completion*>(p)->wait(interruptible);
}
int neko_nv_delay_us(uint32_t us) { return busy_us(us); }
int neko_nv_delay_ms(uint32_t ms) {
    if (!ms) return true;
    if (!neko_nv_can_sleep()) return busy_us(uint64_t(ms) * 1000);
    // A tick can begin just before our first read. Add one tick to guarantee
    // the requested real interval. A signal may interrupt sleep_ms early.
    uint64_t end = time::uptime_ms() + uint64_t(ms) + 1;
    for (;;) {
        uint64_t now = time::uptime_ms();
        if (now >= end) return true;
        if (sched::interrupt_pending(sched::current())) return false;
        sched::sleep_ms(end - now);
    }
}
void neko_nv_schedule() { sched::sleep_ms(1); }
int neko_nv_realtime_ms(uint64_t* out) {
    // CLOCK_REALTIME returns uptime when the platform RTC is absent. Do not
    // silently present 1970-01-01 + uptime as the hardware clock to RM.
    uint64_t ms = neko::linux::realtime_ms();
    if (ms <= time::uptime_ms()) return false;
    *out = ms;
    return true;
}
int neko_nv_contention_check() {
    auto* c = create<ContentionCheck>();
    if (!c) return false;
    c->refs = 1;
    c->rw.acquire(true, true);
    unsigned started = 0;
    for (; started < 2; ++started) {
        __atomic_add_fetch(&c->refs, 1u, __ATOMIC_RELAXED);
        if (!sched::spawn("nv-rw-check", reader_check, reinterpret_cast<uint64_t>(c))) {
            put_check(c);
            break;
        }
    }
    bool queued = started == 2 && await_check([&] { return queued_front(c, false); });
    c->rw.release(true);
    bool both_readers = queued && await_check([&] { return two_waiting(c); });
    c->q.wake();
    bool finished = await_check([&] { return __atomic_load_n(&c->finished, __ATOMIC_ACQUIRE) == started; });
    bool writer_ok = false;
    if (both_readers && finished) {
        c->rw.acquire(false, true);
        __atomic_add_fetch(&c->refs, 1u, __ATOMIC_RELAXED);
        if (sched::spawn("nv-writer-check", writer_check, reinterpret_cast<uint64_t>(c))) {
            bool pending = await_check([&] { return queued_front(c, true); });
            bool barged = c->rw.acquire(false, false);
            if (barged) c->rw.release(false);
            c->rw.release(false);
            bool ended = await_check([&] { return __atomic_load_n(&c->finished, __ATOMIC_ACQUIRE) == 3; });
            writer_ok = pending && !barged && ended;
        } else {
            c->rw.release(false);
            put_check(c);
        }
    }
    put_check(c);
    return writer_ok;
}
}
