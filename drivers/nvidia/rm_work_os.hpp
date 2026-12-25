#pragma once
// Shared native executor. The released module uses this for the existing
// harmless self-test only; the genuine full-RM binding lives in a separate
// raw-only C/C++ provider. The owner serializes start/flush/stop/destroy
// and pins the queue across calls. IRQ-safe submit allocates nothing and
// successful return guarantees exactly one invocation by the kernel worker.
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include "port.h"
#include "worker_join.h"

namespace neko::nv_work {
enum class WorkResult { Ok, NotReady, Full, InvalidContext, InvalidArgument };

struct DeferredQueue {
    static constexpr unsigned capacity = 64;
    struct Item { void (*run)(void*); void* data; };
    struct Waiter { Waiter* next; sched::Thread* thread; uint64_t target; };
    sync::RawLock guard;
    sync::Semaphore available, stopped;
    Item pending[capacity];
    Waiter* waiters;
    unsigned head, count;
    uint64_t submitted, completed;
    sched::WorkerJoin worker;
    bool accepting;

    static void entry(uint64_t arg) {
        auto* q = reinterpret_cast<DeferredQueue*>(arg);
        q->run();
    }

    bool has_worker() const { return sched::worker_owned(worker); }
    bool on_worker() const { return sched::worker_is_current(worker); }

    bool start() {
        if (!neko_nv_can_sleep() || has_worker()) return false;
        // No submissions until the actual kernel worker is admitted.
        if (!sched::spawn_joinable("nv-deferred", entry, reinterpret_cast<uint64_t>(this), worker)) return false;
        cpu::InterruptGuard irq;
        guard.acquire();
        accepting = true;
        guard.release();
        return true;
    }

    WorkResult submit(Item item) {
        if (!item.run) return WorkResult::InvalidArgument;
        cpu::InterruptGuard irq;
        guard.acquire();
        WorkResult result = WorkResult::NotReady;
        if (accepting) {
            result = WorkResult::Full;
            // A barrier target must never wrap. Reset only when fully
            // idle with no outstanding snapshot waiter.
            if (submitted == ~0ull && completed == submitted && !waiters)
                submitted = completed = 0;
            if (count < capacity && submitted != ~0ull) {
                pending[(head + count++) % capacity] = item;
                ++submitted;
                available.signal();
                result = WorkResult::Ok;
            }
        }
        guard.release();
        return result;
    }

    WorkResult flush() {
        if (!neko_nv_can_sleep() || on_worker()) return WorkResult::InvalidContext;
        // Two barriers match the upstream queue's flush operation for work
        // which requeues itself while draining the first snapshot.
        for (unsigned pass = 0; pass < 2; ++pass) {
            cpu::InterruptGuard irq;
            guard.acquire();
            if (!accepting) {
                guard.release();
                return WorkResult::NotReady;
            }
            if (submitted == completed) {
                guard.release();
                continue;
            }
            Waiter w{waiters, sched::current(), submitted};
            waiters = &w;
            sched::block("nvidia deferred flush", &guard);
        }
        return WorkResult::Ok;
    }

    WorkResult stop() {
        if (!neko_nv_can_sleep() || on_worker()) return WorkResult::InvalidContext;
        if (!has_worker()) return WorkResult::NotReady;
        {
            cpu::InterruptGuard irq;
            guard.acquire();
            // Closing the producer side first means all accepted work is
            // finite, including callbacks attempting to enqueue more work.
            accepting = false;
            available.signal();
            guard.release();
        }
        stopped.wait();
        // The final notification precedes the module return epilogue.
        // Never return an error or resurrect admission after closing:
        // this exact worker must have really switched away and retired.
        nv_worker::join(worker, "nvidia: deferred queue worker did not retire");
        return WorkResult::Ok;
    }

private:
    void run() {
        for (;;) {
            available.wait();
            Item item;
            {
                cpu::InterruptGuard irq;
                guard.acquire();
                if (!count) {
                    bool shutdown = !accepting;
                    guard.release();
                    if (!shutdown) panic("nvidia: deferred queue wake without an item");
                    break;
                }
                item = pending[head];
                head = (head + 1) % capacity;
                --count;
                guard.release();
            }
            item.run(item.data);
            cpu::InterruptGuard irq;
            guard.acquire();
            ++completed;
            for (Waiter** p = &waiters; *p;) {
                Waiter* w = *p;
                if (completed >= w->target) {
                    *p = w->next;
                    sched::wake(w->thread);
                } else p = &w->next;
            }
            guard.release();
        }
        stopped.signal();
    }
};

} // namespace neko::nv_work
