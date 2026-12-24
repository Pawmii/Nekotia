// RAW AUDIT ONLY. Actual native RM work transport domain; deliberately
// absent from the signed staged module. C bridge owns the full-RM startup
// transaction and invokes the real dispatcher, never a cast work payload.
#include "rm_work_os.hpp"
#include "rm_work_os.h"

using namespace neko;
using nv_work::DeferredQueue;
using nv_work::WorkResult;

struct os_work_queue {
    DeferredQueue queue;
    sync::Mutex operation;
    os_work_queue* next;
    const void* device_owner; // exact live native nv_state_t identity, nullptr for global
    uint32_t refs;
    bool closing;
    bool unload;
};

namespace {
enum class Phase { Off, Initializing, Live, Closing };
Phase phase;
sync::Mutex domain_lifecycle;
sync::SpinLock domain_lock;
os_work_queue *queues, *global_queue;
unsigned queue_count;
constexpr unsigned kMaxDevices = 64; // fixed per-domain queue/stack resource bound

int native_result(WorkResult r) {
    switch (r) {
        case WorkResult::Ok: return NEKO_NV_RMWORK_OK;
        case WorkResult::NotReady: return NEKO_NV_RMWORK_NOT_READY;
        case WorkResult::Full: return NEKO_NV_RMWORK_FULL;
        case WorkResult::InvalidContext: return NEKO_NV_RMWORK_INVALID_CONTEXT;
        case WorkResult::InvalidArgument: return NEKO_NV_RMWORK_INVALID_ARGUMENT;
    }
    return NEKO_NV_RMWORK_INVALID_ARGUMENT;
}

// domain_lock held. A foreign/stale pointer cannot be dereferenced here;
// pointer identity must match an actual registered native queue. As in the
// upstream driver, the nv_state owner must quiesce producers before freeing
// a device queue, rather than keep stale queue pointers across lifetimes.
os_work_queue* find_locked(os_work_queue* requested) {
    if (!requested) requested = global_queue;
    if (!requested) return nullptr;
    for (auto* q = queues; q; q = q->next)
        if (q == requested) return q;
    return nullptr;
}

bool on_any_worker() {
    sync::ScopedLock g(domain_lock);
    for (auto* q = queues; q; q = q->next)
        if (q->queue.on_worker()) return true;
    return false;
}

bool lifecycle_context() {
    // A worker must never call an operation that could join itself or take
    // a domain lifecycle lock held by a thread waiting for that worker.
    return neko_nv_can_sleep() && !on_any_worker();
}

os_work_queue* create_queue(const void* owner) {
    auto* q = static_cast<os_work_queue*>(heap::alloc_zeroed(sizeof(os_work_queue)));
    if (!q) return nullptr;
    q->refs = 1; // domain ownership; flush takes independent refs
    q->device_owner = owner;
    if (!q->queue.start()) {
        heap::free(q);
        return nullptr;
    }
    return q;
}

void insert_locked(os_work_queue* q) {
    q->next = queues;
    queues = q;
    ++queue_count;
}

void hold_locked(os_work_queue* q) {
    __atomic_add_fetch(&q->refs, 1u, __ATOMIC_ACQ_REL);
}
void put_queue(os_work_queue* q) {
    if (__atomic_sub_fetch(&q->refs, 1u, __ATOMIC_ACQ_REL) == 0) heap::free(q);
}

os_work_queue* take_for_flush(os_work_queue* requested) {
    sync::ScopedLock g(domain_lock);
    auto* q = find_locked(requested);
    if (phase != Phase::Live || !q || q->closing ||
        __atomic_load_n(&q->refs, __ATOMIC_RELAXED) == 0xffffffffu)
        return nullptr;
    hold_locked(q);
    return q;
}

// domain_lifecycle held by owner, q marked closing so no new producers or
// flush refs accepted. An active flush may finish before acquiring this
// operation lock; after the join, release the mutex then let already-pinned
// flush callers observe retirement and drop their refs. No callback or
// transient queue reference survives return to the device/module owner.
int stop_queue(os_work_queue* q) {
    WorkResult result;
    {
        sync::MutexGuard operation(q->operation);
        {
            sync::ScopedLock g(domain_lock);
            q->unload = true;
        }
        result = q->queue.stop(); // never hold domain lock across real dispatch/join
        {
            sync::ScopedLock g(domain_lock);
            q->unload = false;
            if (result == WorkResult::Ok) {
                for (os_work_queue** p = &queues; *p; p = &(*p)->next)
                    if (*p == q) { *p = q->next; break; }
                if (q == global_queue) global_queue = nullptr;
                --queue_count;
            } else {
                q->closing = false;
            }
        }
    }
    if (result != WorkResult::Ok) return native_result(result);

    // Only teardown waits for the outstanding references, not the work
    // path. It must be safe to free the queue after the last flush returns
    // from its operation lock; stop holds the final domain ref.
    sync::Semaphore tick{};
    while (__atomic_load_n(&q->refs, __ATOMIC_ACQUIRE) != 1u)
        tick.wait_for(1, false);
    put_queue(q);
    return NEKO_NV_RMWORK_OK;
}
}

extern "C" int neko_nv_rm_domain_begin() {
    if (!lifecycle_context()) return NEKO_NV_RMWORK_INVALID_CONTEXT;
    sync::MutexGuard life(domain_lifecycle);
    sync::ScopedLock g(domain_lock);
    if (phase != Phase::Off || queues || global_queue || queue_count)
        return NEKO_NV_RMWORK_STATE_IN_USE;
    phase = Phase::Initializing; // no worker exists during the upstream init
    return NEKO_NV_RMWORK_OK;
}

extern "C" int neko_nv_rm_domain_activate() {
    if (!lifecycle_context()) return NEKO_NV_RMWORK_INVALID_CONTEXT;
    sync::MutexGuard life(domain_lifecycle);
    {
        sync::ScopedLock g(domain_lock);
        if (phase != Phase::Initializing || queues || global_queue)
            return NEKO_NV_RMWORK_STATE_IN_USE;
    }
    auto* q = create_queue(nullptr);
    if (!q) return NEKO_NV_RMWORK_NO_MEMORY;
    {
        sync::ScopedLock g(domain_lock);
        insert_locked(q);
        global_queue = q;
        phase = Phase::Live;
    }
    return NEKO_NV_RMWORK_OK;
}

extern "C" int neko_nv_rm_domain_abort() {
    if (!lifecycle_context()) return NEKO_NV_RMWORK_INVALID_CONTEXT;
    sync::MutexGuard life(domain_lifecycle);
    sync::ScopedLock g(domain_lock);
    if (phase != Phase::Initializing || queues || global_queue || queue_count)
        return NEKO_NV_RMWORK_STATE_IN_USE;
    phase = Phase::Off;
    return NEKO_NV_RMWORK_OK;
}

extern "C" int neko_nv_rm_domain_close() {
    if (!lifecycle_context()) return NEKO_NV_RMWORK_INVALID_CONTEXT;
    sync::MutexGuard life(domain_lifecycle);
    os_work_queue* q;
    {
        sync::ScopedLock g(domain_lock);
        if (phase != Phase::Live || !global_queue) return NEKO_NV_RMWORK_NOT_READY;
        // Real device owners must have disabled producers and detached
        // their queues before global RM unload. Never tear down a live GPU.
        if (queue_count != 1 || queues != global_queue) return NEKO_NV_RMWORK_STATE_IN_USE;
        q = global_queue;
        q->closing = true;
        phase = Phase::Closing;
    }
    int result = stop_queue(q);
    if (result != NEKO_NV_RMWORK_OK) {
        sync::ScopedLock g(domain_lock);
        phase = Phase::Live; // stop rejects before mutating its executor
    }
    return result;
}

extern "C" int neko_nv_rm_domain_finish() {
    if (!lifecycle_context()) return NEKO_NV_RMWORK_INVALID_CONTEXT;
    sync::MutexGuard life(domain_lifecycle);
    sync::ScopedLock g(domain_lock);
    if (phase != Phase::Closing || queues || global_queue || queue_count)
        return NEKO_NV_RMWORK_STATE_IN_USE;
    // Invoked after rm_shutdown_rm, not as a replacement for it.
    phase = Phase::Off;
    return NEKO_NV_RMWORK_OK;
}

extern "C" int neko_nv_rm_device_queue_create(const void* owner, os_work_queue** out) {
    if (!out) return NEKO_NV_RMWORK_INVALID_ARGUMENT;
    *out = nullptr;
    if (!owner) return NEKO_NV_RMWORK_INVALID_ARGUMENT;
    if (!lifecycle_context()) return NEKO_NV_RMWORK_INVALID_CONTEXT;
    sync::MutexGuard life(domain_lifecycle);
    {
        sync::ScopedLock g(domain_lock);
        if (phase != Phase::Live) return NEKO_NV_RMWORK_NOT_READY;
        if (queue_count >= kMaxDevices + 1) return NEKO_NV_RMWORK_FULL;
        for (auto* q = queues; q; q = q->next)
            if (q->device_owner == owner) return NEKO_NV_RMWORK_STATE_IN_USE;
    }
    auto* q = create_queue(owner);
    if (!q) return NEKO_NV_RMWORK_NO_MEMORY;
    {
        sync::ScopedLock g(domain_lock);
        insert_locked(q);
        *out = q;
    }
    return NEKO_NV_RMWORK_OK;
}

extern "C" int neko_nv_rm_device_queue_destroy(const void* owner, os_work_queue* requested) {
    if (!owner || !requested) return NEKO_NV_RMWORK_INVALID_ARGUMENT;
    if (!lifecycle_context()) return NEKO_NV_RMWORK_INVALID_CONTEXT;
    sync::MutexGuard life(domain_lifecycle);
    os_work_queue* q;
    {
        sync::ScopedLock g(domain_lock);
        if (phase != Phase::Live) return NEKO_NV_RMWORK_NOT_READY;
        q = find_locked(requested);
        if (!q || q == global_queue || q->closing) return NEKO_NV_RMWORK_NOT_READY;
        if (q->device_owner != owner) return NEKO_NV_RMWORK_INVALID_ARGUMENT;
        q->closing = true;
    }
    return stop_queue(q);
}

extern "C" int neko_nv_rm_queue_submit(os_work_queue* requested, void* data) {
    if (!data) return NEKO_NV_RMWORK_INVALID_ARGUMENT;
    sync::ScopedLock g(domain_lock);
    auto* q = find_locked(requested);
    if (phase != Phase::Live || !q || q->closing) return NEKO_NV_RMWORK_NOT_READY;
    // Allocation-free and IRQ-safe. Successful submission transfers exactly
    // one invocation to the real vendor dispatcher. Failure transfers
    // nothing; the caller retains ownership of work and parameters.
    return native_result(q->queue.submit({neko_nv_rm_execute_deferred, data}));
}

extern "C" int neko_nv_rm_queue_flush(os_work_queue* requested, int is_unload) {
    if (!neko_nv_can_sleep()) return NEKO_NV_RMWORK_INVALID_CONTEXT;
    auto* q = take_for_flush(requested);
    if (!q) {
        sync::ScopedLock g(domain_lock);
        // Linux can flush its global queue after its kthread is stopped.
        // Only a genuinely drained/joined global shutdown has that meaning,
        // not an absent or never-activated transport.
        if (!requested && phase == Phase::Closing && !global_queue && !queue_count)
            return NEKO_NV_RMWORK_OK;
        return NEKO_NV_RMWORK_NOT_READY;
    }
    if (q->queue.on_worker()) {
        put_queue(q);
        return NEKO_NV_RMWORK_INVALID_CONTEXT;
    }
    int result = NEKO_NV_RMWORK_NOT_READY;
    {
        sync::MutexGuard operation(q->operation);
        bool allowed;
        {
            sync::ScopedLock g(domain_lock);
            allowed = phase == Phase::Live && !q->closing;
            if (allowed) q->unload = is_unload != 0;
        }
        if (allowed) {
            // Upstream uses two ordered snapshot barriers to handle a
            // work item requeuing itself. Do not hold the spin lock here.
            result = native_result(q->queue.flush());
            sync::ScopedLock g(domain_lock);
            q->unload = false;
        }
    }
    put_queue(q);
    return result;
}

extern "C" int neko_nv_rm_queue_is_unload(os_work_queue* requested) {
    sync::ScopedLock g(domain_lock);
    auto* q = find_locked(requested);
    // Still visible while closing/draining: the vendor dispatcher checks
    // this flag itself before dropping bDropOnUnloadQueueFlush work.
    return q && q->unload;
}
