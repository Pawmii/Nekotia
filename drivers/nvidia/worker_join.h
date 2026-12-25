// Native CPU-only diagnostic/queue callback retirement. The owner must keep
// the private receipt and all worker data alive until actual scheduler
// post-switch retirement has been consumed. Never infer retirement from a
// notification, a numeric thread id, or a timeout.
#pragma once
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include "port.h"

namespace neko::nv_worker {
inline void join(sched::WorkerJoin& worker, const char* failure) {
    if (!neko_nv_can_sleep() || exc::state()->irq_depth || !sched::worker_owned(worker))
        panic(failure);
    sync::Semaphore tick{};
    const uint64_t start = time::uptime_ms();
    for (;;) {
        const auto result = sched::try_join(worker);
        if (result == sched::WorkerJoinResult::Retired) {
            // Actual consume is one-shot; a replay must not name a worker.
            if (sched::worker_owned(worker) || sched::try_join(worker) != sched::WorkerJoinResult::Invalid)
                panic(failure);
            return;
        }
        // The caller has already closed/woken the actual worker path.
        // Failure cannot release its data or permit unloading module code.
        if (result != sched::WorkerJoinResult::Pending ||
            time::uptime_ms() - start >= 1000) panic(failure);
        tick.wait_for(1, false);
    }
}
}
