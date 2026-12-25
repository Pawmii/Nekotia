// Native coarse passive timer producer. The scheduler's actual BSP 1ms
// clock and atomic timed park drive a bounded owned worker; no new hardware
// timer, IRQ, DMA or GPU callback. This is deliberately NOT the vendor's
// RC softirq/deferred context or high-resolution nano timer contract.
#include <neko/runtime.hpp>
#include <neko/firmware_boot.hpp>
#include <neko/sched.hpp>
#include "port.h"
#include "rm_timer_os.h"
#include "worker_join.h"

using namespace neko;
namespace {
constexpr uint64_t kMaxDelayMs = 3600000;
constexpr uint64_t kTestWaitMs = 1000;
uint64_t next_generation = 1;
uint32_t live_workers, completed;
bool fixture_running;

bool thread_context() {
    return neko_nv_can_sleep() && !exc::state()->irq_depth && !proc::current();
}
uint64_t reserve_generation() {
    uint64_t n = __atomic_load_n(&next_generation, __ATOMIC_RELAXED);
    while (n && n != ~uint64_t(0)) {
        if (__atomic_compare_exchange_n(&next_generation, &n, n + 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return n;
    }
    return 0;
}
bool deadline_after(uint64_t delay, uint64_t& out) {
    const uint64_t now = time::uptime_ms();
    // The clock is integral milliseconds; one extra tick conservatively
    // avoids early delivery when arming near the end of the current tick.
    if (!delay || delay > kMaxDelayMs || now > ~uint64_t(0) - delay - 1) return false;
    out = now + delay + 1;
    return true;
}

enum class Result : uint8_t { Ok, NotReady, Invalid, Busy, Exhausted, Context };
struct Token { uint64_t generation; uint32_t slot; };
struct Snapshot { uint64_t deadline, revision; bool armed, inflight, closing, fault; };
using Callback = bool (*)(void*); // true permits fixed-delay repeat if this arm is still current

class TimerService {
public:
    static constexpr uint32_t capacity = 8;
    TimerService() = default;
    TimerService(const TimerService&) = delete;
    TimerService& operator=(const TimerService&) = delete;

    Result start(const void* owner) {
        if (!thread_context()) return Result::Context;
        if (!owner) return Result::Invalid;
        {
            cpu::InterruptGuard irq;
            guard.acquire();
            if (phase != Phase::Cold) { guard.release(); return Result::Busy; }
            if (sched::worker_owned(worker)) panic("nvidia: cold timer still owns a worker");
            phase = Phase::Starting;
            issuer = owner;
            guard.release();
        }
        const bool started = sched::spawn_joinable("nv-timed-worker", entry, reinterpret_cast<uint64_t>(this), worker);
        {
            cpu::InterruptGuard irq;
            guard.acquire();
            if (!started) {
                if (sched::worker_owned(worker)) panic("nvidia: timer start left a worker");
                phase = Phase::Cold; issuer = nullptr; guard.release(); return Result::Exhausted;
            }
            phase = Phase::Running;
            __atomic_add_fetch(&live_workers, 1u, __ATOMIC_RELEASE);
            guard.release();
        }
        // Worker admission is published only after the actual spawn succeeds.
        start_gate.signal();
        return Result::Ok;
    }

    Result create(const void* owner, Callback cb, void* context, Token& out) {
        if (!thread_context()) return Result::Context;
        if (!owner || !cb || out.generation) return Result::Invalid;
        cpu::InterruptGuard irq;
        guard.acquire();
        Result r = service_locked(owner);
        if (r == Result::Ok) {
            r = Result::Exhausted;
            for (uint32_t i = 0; i < capacity; ++i) if (!slots[i].generation) {
                const uint64_t g = reserve_generation();
                if (!g) break;
                Slot& s = slots[i];
                s = {};
                s.generation = g; s.callback = cb; s.context = context;
                out = {g, i}; r = Result::Ok; break;
            }
        }
        guard.release();
        return r;
    }

    Result arm(const void* owner, Token token, uint64_t delay, uint64_t period = 0) {
        if (!thread_context()) return Result::Context;
        if (!delay || delay > kMaxDelayMs || period > kMaxDelayMs) return Result::Invalid;
        cpu::InterruptGuard irq;
        guard.acquire();
        Result r = service_locked(owner);
        if (r == Result::Ok) {
            Slot* s = find_locked(token);
            if (!s) r = Result::Invalid;
            else if (s->closing) r = Result::Busy;
            else if (s->revision == ~uint64_t(0)) r = Result::Exhausted;
            else {
                uint64_t deadline;
                if (!deadline_after(delay, deadline)) r = Result::Invalid;
                else {
                    ++s->revision;
                    s->deadline = deadline; s->period = period;
                    s->armed = true; s->fault = false;
                    // A prior admitted callback cannot overwrite this arm.
                    wake_locked();
                }
            }
        }
        guard.release();
        return r;
    }

    Result observe(const void* owner, Token token, Snapshot& out) {
        if (!thread_context()) return Result::Context;
        cpu::InterruptGuard irq;
        guard.acquire();
        Result r = service_locked(owner);
        if (r == Result::Ok) {
            Slot* s = find_locked(token);
            if (!s) r = Result::Invalid;
            else out = {s->deadline, s->revision, s->armed, s->inflight, s->closing, s->fault};
        }
        guard.release();
        return r;
    }

    Result cancel(const void* owner, Token token) { return drain(owner, token, false); }
    Result destroy(const void* owner, Token token) { return drain(owner, token, true); }

    Result stop(const void* owner) {
        if (!thread_context()) return Result::Context;
        {
            cpu::InterruptGuard irq;
            guard.acquire();
            Result r = service_locked(owner);
            if (r != Result::Ok) { guard.release(); return r; }
            if (sched::worker_is_current(worker)) { guard.release(); return Result::Context; }
            // Serialize service shutdown with explicit per-slot drain calls.
            for (const auto& s : slots) if (s.closing) { guard.release(); return Result::Busy; }
            if (!sched::worker_owned(worker)) panic("nvidia: running timer lost its worker");
            phase = Phase::Stopping;
            for (auto& s : slots) s.armed = false;
            wake_locked();
            guard.release();
        }
        // Already admitted callback must return; no arbitrary timeout may
        // release its data. There are no new arms or callbacks after stop.
        stopped.wait();
        nv_worker::join(worker, "nvidia: timer worker did not retire");
        {
            cpu::InterruptGuard irq;
            guard.acquire();
            for (auto& s : slots) {
                if (s.inflight || s.waiter) panic("nvidia: timer owner still live after join");
                s = {};
            }
            if (parked || sched::worker_owned(worker) || phase != Phase::Stopping)
                panic("nvidia: timer worker retirement state");
            issuer = nullptr; phase = Phase::Cold;
            __atomic_sub_fetch(&live_workers, 1u, __ATOMIC_RELEASE);
            guard.release();
        }
        return Result::Ok;
    }

    uint32_t worker_id() {
        cpu::InterruptGuard irq;
        guard.acquire(); const uint32_t id = sched::worker_diagnostic_id(worker); guard.release(); return id;
    }

    bool current_worker() {
        cpu::InterruptGuard irq;
        guard.acquire(); const bool same = sched::worker_is_current(worker); guard.release(); return same;
    }

private:
    enum class Phase : uint8_t { Cold, Starting, Running, Stopping };
    struct Slot {
        uint64_t generation, revision, deadline, period;
        Callback callback;
        void* context;
        sched::Thread* waiter;
        bool armed, inflight, closing, fault;
    };
    sync::RawLock guard{};
    sync::Semaphore start_gate{}, stopped{};
    Slot slots[capacity]{};
    sched::Thread* parked = nullptr;
    const void* issuer = nullptr;
    sched::WorkerJoin worker{};
    Phase phase = Phase::Cold;

    Result service_locked(const void* owner) const {
        if (phase != Phase::Running) return Result::NotReady;
        return owner && owner == issuer ? Result::Ok : Result::Invalid;
    }
    Slot* find_locked(Token token) {
        if (!token.generation || token.slot >= capacity || slots[token.slot].generation != token.generation)
            return nullptr;
        return &slots[token.slot];
    }
    void wake_locked() { if (parked) sched::wake(parked); }

    Result drain(const void* owner, Token token, bool remove) {
        if (!thread_context()) return Result::Context;
        cpu::InterruptGuard irq;
        guard.acquire();
        Result r = service_locked(owner);
        if (r != Result::Ok) { guard.release(); return r; }
        if (sched::worker_is_current(worker)) { guard.release(); return Result::Context; }
        Slot* s = find_locked(token);
        if (!s) { guard.release(); return Result::Invalid; }
        if (s->closing) { guard.release(); return Result::Busy; }
        s->closing = true;
        s->armed = false;
        wake_locked();
        while (s->inflight) {
            s->waiter = sched::current();
            // The actual callback releases this barrier on return; admission
            // is closed and another drain/stop cannot recycle the slot.
            sched::block("nv timer drain", &guard);
            guard.acquire();
        }
        s->waiter = nullptr;
        if (remove) *s = {};
        else s->closing = false;
        guard.release();
        return Result::Ok;
    }

    static void entry(uint64_t arg) { reinterpret_cast<TimerService*>(arg)->run(); }
    void run() {
        start_gate.wait();
        for (;;) {
            Slot* selected = nullptr;
            Callback callback = nullptr;
            void* context = nullptr;
            uint64_t generation = 0, revision = 0;
            {
                cpu::InterruptGuard irq;
                guard.acquire();
                parked = nullptr;
                if (phase == Phase::Stopping) { guard.release(); break; }
                if (phase != Phase::Running) panic("nvidia: timer worker without admission");
                const uint64_t now = time::uptime_ms();
                Slot* next = nullptr;
                for (auto& s : slots) if (s.generation && s.armed && !s.closing && !s.inflight &&
                    (!next || s.deadline < next->deadline)) next = &s;
                if (!next || next->deadline > now) {
                    parked = sched::current();
                    // Scheduler takes its lock before releasing guard: arm,
                    // replace, stop and deadline wakes cannot be lost.
                    if (next) sched::block_until("nv timer deadline", &guard, next->deadline);
                    else sched::block("nv timer idle", &guard);
                    continue; // primitive has released guard
                }
                selected = next;
                selected->inflight = true;
                selected->armed = false;
                callback = selected->callback; context = selected->context;
                generation = selected->generation; revision = selected->revision;
                guard.release();
            }
            // Ordinary native passive thread, not hard IRQ/softirq or RM.
            const bool repeat = callback(context);
            {
                cpu::InterruptGuard irq;
                guard.acquire();
                if (!selected->inflight || selected->generation != generation)
                    panic("nvidia: admitted timer callback lost its owner");
                selected->inflight = false;
                if (phase == Phase::Running && !selected->closing && selected->revision == revision &&
                    repeat && selected->period) {
                    // Fixed-delay periodic schedule after actual completion;
                    // do not burst catch-up callbacks or override replacement.
                    uint64_t deadline;
                    if (deadline_after(selected->period, deadline)) {
                        selected->deadline = deadline;
                        selected->armed = true;
                    } else selected->fault = true;
                }
                if (selected->waiter) {
                    sched::Thread* waiter = selected->waiter;
                    selected->waiter = nullptr;
                    sched::wake(waiter);
                }
                guard.release();
            }
        }
        stopped.signal();
    }
};

struct TimerLease {
    TimerService& service;
    const void* owner;
    Token token{};
    bool create(Callback cb, void* data) { return service.create(owner, cb, data, token) == Result::Ok; }
    bool destroy() {
        if (!token.generation) return true;
        if (service.destroy(owner, token) != Result::Ok) return false;
        token = {};
        return true;
    }
    ~TimerLease() {
        if (!destroy()) panic("nvidia: private timer lease could not drain");
    }
};
struct FixtureOwner {
    TimerService service;
    uint8_t owner, stranger;
    bool active = false;
    bool start() { active = service.start(&owner) == Result::Ok; return active; }
    bool stop() {
        if (!active) return true;
        if (service.stop(&owner) != Result::Ok) return false;
        active = false;
        return true;
    }
    ~FixtureOwner() { if (!stop()) panic("nvidia: private timer worker could not retire"); }
};

struct Sample {
    uint64_t time[4];
    uint32_t calls;
    bool bad;
};
struct Probe {
    sync::SpinLock lock{};
    sync::Semaphore arrived{};
    Sample observed{};
    uint32_t worker, caller, limit;
    TimerService* service = nullptr;
    TimerService* self_service = nullptr;
    const void* self_owner = nullptr;
    Token self_token{};
    void init(FixtureOwner& f, uint32_t expected) {
        service = &f.service;
        worker = f.service.worker_id(); caller = sched::current_id(); limit = expected;
    }
    uint32_t note() {
        const uint64_t now = time::uptime_ms();
        // Check actual passive context before the metadata spin lock masks IF.
        const bool correct_context = thread_context() && service && service->current_worker() &&
            worker && worker != caller && sched::current_id() == worker;
        sync::ScopedLock l(lock);
        if (!correct_context || observed.calls >= limit || observed.calls >= 4) observed.bad = true;
        if (observed.calls < 4) observed.time[observed.calls] = now;
        return ++observed.calls;
    }
    Sample sample() { sync::ScopedLock l(lock); return observed; }
    static bool call(void* ctx) {
        auto& p = *static_cast<Probe*>(ctx);
        // A callback cannot synchronously drain or stop its own service.
        // Verify this exact real worker context, before signalling the waiter.
        if (p.self_service && (p.self_service->cancel(p.self_owner, p.self_token) != Result::Context ||
            p.self_service->destroy(p.self_owner, p.self_token) != Result::Context ||
            p.self_service->stop(p.self_owner) != Result::Context)) {
            sync::ScopedLock l(p.lock); p.observed.bad = true;
        }
        const uint32_t n = p.note();
        p.arrived.signal();
        return n < p.limit;
    }
    bool wait() { return arrived.wait_for(kTestWaitMs, false) == 1; }
};
struct HeldProbe {
    Probe probe;
    sync::Semaphore proceed{};
    bool gate_failed = false;
    static bool call(void* ctx) {
        auto& h = *static_cast<HeldProbe*>(ctx);
        const uint32_t n = h.probe.note();
        h.probe.arrived.signal();
        if (n != 1) return false;
        // This is a genuine passive worker, so a bounded harmless private
        // callback can leave an actually admitted invocation in flight.
        if (h.proceed.wait_for(kTestWaitMs * 2, false) != 1) {
            __atomic_store_n(&h.gate_failed, true, __ATOMIC_RELEASE);
            return false;
        }
        return true; // cancel/replace must suppress the old periodic rearm
    }
    bool healthy() { return !__atomic_load_n(&gate_failed, __ATOMIC_ACQUIRE); }
};

void wait_after(uint64_t deadline) {
    // Small fixture deadlines only. A scheduler wake is not a timer delivery
    // result; recheck the actual native clock until the observation point.
    for (;;) {
        const uint64_t now = time::uptime_ms();
        if (now >= deadline) return;
        sched::sleep_ms(deadline - now);
    }
}
bool quiet(Probe& p, uint32_t calls) {
    const Sample s = p.sample(); return !s.bad && s.calls == calls;
}

bool check_capacity(FixtureOwner& f) {
    Probe never{}; never.init(f, 1);
    Token tokens[TimerService::capacity]{};
    bool ok = true;
    for (auto& token : tokens) if (f.service.create(&f.owner, Probe::call, &never, token) != Result::Ok) { ok = false; break; }
    if (ok) {
        Token extra{};
        ok = f.service.create(&f.owner, Probe::call, &never, extra) == Result::Exhausted && !extra.generation &&
             f.service.create(&f.stranger, Probe::call, &never, extra) == Result::Invalid && !extra.generation;
        if (extra.generation && f.service.destroy(&f.owner, extra) != Result::Ok)
            panic("nvidia: excess private timer owner");
        const Token stale = tokens[0];
        if (f.service.destroy(&f.owner, stale) != Result::Ok) panic("nvidia: timer capacity retirement");
        tokens[0] = {};
        ok = ok && f.service.create(&f.owner, Probe::call, &never, tokens[0]) == Result::Ok &&
             tokens[0].slot == stale.slot && tokens[0].generation != stale.generation;
        if (ok) {
            Snapshot unchanged{}; unchanged.deadline = 0x5a;
            ok = f.service.observe(&f.owner, stale, unchanged) == Result::Invalid && unchanged.deadline == 0x5a &&
                 f.service.arm(&f.owner, stale, 1) == Result::Invalid &&
                 f.service.arm(&f.stranger, tokens[0], 1) == Result::Invalid &&
                 f.service.cancel(&f.stranger, tokens[0]) == Result::Invalid &&
                 f.service.destroy(&f.stranger, tokens[0]) == Result::Invalid &&
                 f.service.arm(&f.owner, tokens[0], 0) == Result::Invalid &&
                 f.service.arm(&f.owner, tokens[0], kMaxDelayMs + 1) == Result::Invalid;
        }
    }
    for (auto token : tokens) if (token.generation && f.service.destroy(&f.owner, token) != Result::Ok)
        panic("nvidia: timer capacity owner still live");
    return ok && quiet(never, 0);
}

bool check_oneshot_periodic(FixtureOwner& f) {
    Probe one{}, periodic{}; one.init(f, 1); periodic.init(f, 3);
    TimerLease a{f.service, &f.owner}, b{f.service, &f.owner};
    if (!a.create(Probe::call, &one) || !b.create(Probe::call, &periodic)) return false;
    one.self_service = &f.service; one.self_owner = &f.owner; one.self_token = a.token;
    uint64_t start = time::uptime_ms();
    if (f.service.arm(&f.owner, a.token, 12) != Result::Ok || !one.wait() || !a.destroy()) return false;
    Sample s = one.sample();
    if (s.bad || s.calls != 1 || s.time[0] < start + 13) return false;
    start = time::uptime_ms();
    if (f.service.arm(&f.owner, b.token, 10, 12) != Result::Ok) return false;
    for (uint32_t i = 0; i < 3; ++i) if (!periodic.wait()) return false;
    if (f.service.cancel(&f.owner, b.token) != Result::Ok) return false;
    s = periodic.sample();
    Snapshot stopped{};
    return !s.bad && s.calls == 3 && s.time[0] >= start + 11 &&
           s.time[1] >= s.time[0] + 13 && s.time[2] >= s.time[1] + 13 &&
           f.service.observe(&f.owner, b.token, stopped) == Result::Ok &&
           !stopped.armed && !stopped.inflight && !stopped.closing && !stopped.fault;
}

bool check_pending(FixtureOwner& f) {
    Probe replaced{}, cancelled{}; replaced.init(f, 1); cancelled.init(f, 1);
    TimerLease a{f.service, &f.owner}, b{f.service, &f.owner};
    if (!a.create(Probe::call, &replaced) || !b.create(Probe::call, &cancelled)) return false;
    Snapshot old{}, fresh{};
    if (f.service.arm(&f.owner, a.token, 100) != Result::Ok ||
        f.service.observe(&f.owner, a.token, old) != Result::Ok || !old.armed || old.inflight ||
        f.service.arm(&f.owner, a.token, 10) != Result::Ok ||
        f.service.observe(&f.owner, a.token, fresh) != Result::Ok || fresh.revision != old.revision + 1 ||
        fresh.deadline >= old.deadline || !replaced.wait()) return false;
    wait_after(old.deadline + 2);
    Sample s = replaced.sample();
    if (s.bad || s.calls != 1 || s.time[0] < fresh.deadline) return false;
    if (f.service.arm(&f.owner, b.token, 100) != Result::Ok ||
        f.service.observe(&f.owner, b.token, old) != Result::Ok || !old.armed || old.inflight ||
        f.service.cancel(&f.owner, b.token) != Result::Ok || !quiet(cancelled, 0)) return false;
    wait_after(old.deadline + 2);
    return quiet(cancelled, 0);
}

bool check_inflight_replace(FixtureOwner& f) {
    HeldProbe h{}; h.probe.init(f, 2);
    TimerLease a{f.service, &f.owner};
    if (!a.create(HeldProbe::call, &h) || f.service.arm(&f.owner, a.token, 10, 10) != Result::Ok) return false;
    const bool admitted = h.probe.wait();
    Snapshot old{}, replacement{};
    bool ok = admitted && f.service.observe(&f.owner, a.token, old) == Result::Ok && old.inflight &&
        f.service.arm(&f.owner, a.token, 70, 12) == Result::Ok &&
        f.service.observe(&f.owner, a.token, replacement) == Result::Ok && replacement.inflight && replacement.armed &&
        replacement.revision == old.revision + 1;
    h.proceed.signal(); // always release the real admitted callback on return
    if (!ok || !h.probe.wait()) return false;
    wait_after(time::uptime_ms() + 35);
    Sample s = h.probe.sample();
    return h.healthy() && !s.bad && s.calls == 2 && s.time[1] >= replacement.deadline;
}

struct CancelJob {
    TimerService* service;
    const void* owner;
    Token token;
    sync::Semaphore done{};
    Result result = Result::Invalid;
    bool finished = false;
    static void entry(uint64_t arg) {
        auto& j = *reinterpret_cast<CancelJob*>(arg);
        j.result = j.service->cancel(j.owner, j.token);
        __atomic_store_n(&j.finished, true, __ATOMIC_RELEASE);
        j.done.signal();
    }
};
bool check_inflight_cancel(FixtureOwner& f) {
    HeldProbe h{}; h.probe.init(f, 1);
    TimerLease a{f.service, &f.owner};
    if (!a.create(HeldProbe::call, &h) || f.service.arm(&f.owner, a.token, 10, 10) != Result::Ok) return false;
    if (!h.probe.wait()) { h.proceed.signal(); return false; }
    CancelJob job{&f.service, &f.owner, a.token};
    sched::WorkerJoin cancel_worker{};
    if (!sched::spawn_joinable("nv-timer-cancel", CancelJob::entry, reinterpret_cast<uint64_t>(&job), cancel_worker)) {
        h.proceed.signal(); return false;
    }
    // Independent real thread must be waiting on this actual admitted
    // callback. Never merely infer the barrier from a sleep or a return code.
    Snapshot s{};
    bool blocked = false;
    const uint64_t start = time::uptime_ms();
    while (time::uptime_ms() - start < kTestWaitMs) {
        if (__atomic_load_n(&job.finished, __ATOMIC_ACQUIRE)) break;
        if (f.service.observe(&f.owner, a.token, s) == Result::Ok && s.closing && s.inflight && !s.armed) {
            blocked = true; break;
        }
        sched::sleep_ms(1);
    }
    const bool not_finished = !__atomic_load_n(&job.finished, __ATOMIC_ACQUIRE);
    h.proceed.signal();
    // No stack job/context may escape a still-running cancelling thread.
    if (job.done.wait_for(kTestWaitMs, false) != 1) panic("nvidia: private timer cancel waiter did not return");
    nv_worker::join(cancel_worker, "nvidia: private timer cancel worker did not retire");
    if (!blocked || !not_finished || job.result != Result::Ok ||
        f.service.observe(&f.owner, a.token, s) != Result::Ok || s.armed || s.inflight || s.closing || s.fault)
        return false;
    wait_after(time::uptime_ms() + 35);
    return h.healthy() && quiet(h.probe, 1);
}

bool check_stop_restart(FixtureOwner& f) {
    Probe pending{}; pending.init(f, 1);
    TimerLease a{f.service, &f.owner};
    Snapshot scheduled{};
    if (!a.create(Probe::call, &pending) || f.service.arm(&f.owner, a.token, 100) != Result::Ok ||
        f.service.observe(&f.owner, a.token, scheduled) != Result::Ok || !scheduled.armed || scheduled.inflight) return false;
    const Token retired = a.token;
    if (!f.stop()) panic("nvidia: private timer stop could not establish retirement");
    a.token = {}; // service stop proved all slots gone only after actual worker retirement
    if (f.service.arm(&f.owner, retired, 1) != Result::NotReady || __atomic_load_n(&live_workers, __ATOMIC_ACQUIRE)) return false;
    wait_after(scheduled.deadline + 2);
    if (!quiet(pending, 0) || !f.start()) return false;
    Probe fresh{}; fresh.init(f, 1);
    TimerLease b{f.service, &f.owner};
    if (!b.create(Probe::call, &fresh) || b.token.generation == retired.generation ||
        f.service.arm(&f.owner, retired, 1) != Result::Invalid || !b.destroy()) return false;
    return quiet(fresh, 0) && f.stop();
}

bool run_checks() {
    FixtureOwner f{};
    if (!f.start() || f.service.start(&f.stranger) != Result::Busy) return false;
    return check_capacity(f) && check_oneshot_periodic(f) && check_pending(f) &&
           check_inflight_replace(f) && check_inflight_cancel(f) && check_stop_restart(f);
}
} // namespace

extern "C" int neko_nv_timer_idle() {
    return !fixture_running && !__atomic_load_n(&live_workers, __ATOMIC_ACQUIRE);
}
extern "C" int neko_nv_timer_fixture() {
    if (!sysinfo::integration_test_requested() || !thread_context() || !neko_nv_port_base_check() ||
        !neko_nv_timer_idle()) return 0;
    fixture_running = true;
    const bool ok = run_checks();
    fixture_running = false;
    if (!ok || !neko_nv_timer_idle()) return 0;
    __atomic_add_fetch(&completed, 1u, __ATOMIC_RELEASE);
    term::write("[nvidia] native coarse timer worker deadlines, replacement, periodic rearm and synchronous callback retirement verified; no RM timer or IRQ\n");
    return 1;
}
extern "C" int neko_nv_timer_fixture_status() {
    return __atomic_load_n(&completed, __ATOMIC_ACQUIRE) == 2 && neko_nv_timer_idle();
}
