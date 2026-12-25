// Preemptive priority round-robin scheduler for several CPUs.
//
// One global lock (g_lock) protects every run queue, the sleep list and thread states.
// It is held *across* the context switch: the outgoing thread takes it, and the incoming
// thread releases it (after_switch). That way no other CPU can pick up a thread whose
// registers are still being saved.
//
// Invariants (interrupts disabled whenever g_lock is held):
//   * a running thread is in no queue; Ready threads are in exactly one run queue
//   * Sleeping threads are in g_sleepers; Blocked ones in the wait queue of a Mutex/Semaphore
//   * each CPU has its own idle thread, which is never queued
#include <neko/process.hpp>
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include <neko/smp.hpp>

extern "C" void neko_switch_context(uint64_t* save_rsp, uint64_t new_rsp);
extern "C" void neko_thread_trampoline();

// Platform hooks (arch/x86_64/sched_arch.cpp, host/host_main.cpp).
uint64_t neko_sched_new_stack(size_t size);  // returns the top, 16-byte aligned; 0 when out of memory
void neko_sched_idle();                      // wait for an interrupt (hardware) / for time to pass (host)
void neko_sched_switch_to(neko::sched::Thread* next);  // kernel stack for ring 3 entries, address space

namespace neko::sched {

// Only this native implementation accesses WorkerJoin's private state.
// Every call is made with g_lock held and IRQs off. Validate the actual
// list membership before dereferencing a live Thread (never a stale TID
// or a caller-selected raw pointer).
struct __attribute__((visibility("hidden"))) WorkerJoinAccess {
    using Phase = WorkerJoin::Phase;

    static void verify(const WorkerJoin& r, Thread* all) {
        switch (r.phase) {
            case Phase::Cold:
                if (!r.epoch && !r.live && !r.diagnostic_id) return;
                break;
            case Phase::Reserved:
                if (r.epoch && !r.live && !r.diagnostic_id) return;
                break;
            case Phase::Live: {
                Thread* t = all;
                while (t && t != r.live) t = t->all_next;
                if (r.epoch && t && !t->process && t->state != State::Dead &&
                    t->worker_join == &r && t->worker_epoch == r.epoch && t->id == r.diagnostic_id) return;
                break;
            }
            case Phase::Retired:
                if (r.epoch && !r.live) return;
                break;
        }
        panic("sched: native worker receipt invariant");
    }

    static void reset(WorkerJoin& r) {
        r.epoch = 0;
        r.live = nullptr;
        r.diagnostic_id = 0;
        r.phase = Phase::Cold;
    }

    static bool reserve(WorkerJoin& r, Thread* all, uint64_t& next, uint64_t& epoch) {
        verify(r, all);
        if (r.phase != Phase::Cold || !next || next == ~uint64_t(0)) return false;
        epoch = next++;
        r.epoch = epoch;
        r.phase = Phase::Reserved;
        return true;
    }

    static void bind(WorkerJoin& r, uint64_t epoch, Thread* t, Thread* all) {
        verify(r, all);
        Thread* accepted = all;
        while (accepted && accepted != t) accepted = accepted->all_next;
        if (r.phase != Phase::Reserved || r.epoch != epoch || !accepted ||
            t->process || t->worker_join || t->worker_epoch)
            panic("sched: invalid native worker admission");
        // The actual kernel Thread is not runnable yet. The same lock
        // protects its insertion into the ready queue AND this receipt.
        t->worker_join = &r;
        t->worker_epoch = epoch;
        r.live = t;
        r.diagnostic_id = t->id;
        r.phase = Phase::Live;
    }

    static bool finish_spawn(WorkerJoin& r, uint64_t epoch, uint32_t returned_id, Thread* all) {
        verify(r, all);
        if (r.epoch != epoch) panic("sched: native worker reservation lost");
        if (r.phase == Phase::Reserved) {
            if (returned_id) panic("sched: worker returned without binding receipt");
            reset(r); // real pre-runnable failure, never a live worker
            return false;
        }
        if ((r.phase != Phase::Live && r.phase != Phase::Retired) || r.diagnostic_id != returned_id)
            panic("sched: native worker spawn receipt changed");
        return true; // even if the actual diagnostic TID wrapped to zero
    }

    static void retire(Thread* z, bool removed, Thread* incoming) {
        if (!z->worker_join) {
            if (z->worker_epoch) panic("sched: worker retirement lost receipt");
            return;
        }
        auto& r = *z->worker_join;
        // Incoming flow, after the outgoing kernel callback returned to
        // neko_thread_start/exit and actually switched off its stack.
        if (!removed || !incoming || z == incoming || z->state != State::Dead || z->process ||
            !z->worker_epoch || r.phase != Phase::Live || r.live != z ||
            r.epoch != z->worker_epoch || r.diagnostic_id != z->id)
            panic("sched: worker retirement identity invalid");
        z->worker_join = nullptr;
        z->worker_epoch = 0;
        r.live = nullptr;
        r.phase = Phase::Retired; // LAST receipt access; join may free its storage after g_lock release
    }

    static bool owned(const WorkerJoin& r, Thread* all) {
        verify(r, all);
        return r.phase != Phase::Cold;
    }
    static bool is_current(const WorkerJoin& r, Thread* all, Thread* current) {
        verify(r, all);
        return r.phase == Phase::Live && r.live == current;
    }
    static uint32_t diagnostic(const WorkerJoin& r, Thread* all) {
        verify(r, all);
        return r.diagnostic_id;
    }
    static WorkerJoinResult consume(WorkerJoin& r, Thread* all, Thread* current) {
        verify(r, all);
        if (r.phase == Phase::Live && r.live == current) return WorkerJoinResult::Self;
        if (r.phase == Phase::Reserved || r.phase == Phase::Live) return WorkerJoinResult::Pending;
        if (r.phase != Phase::Retired) return WorkerJoinResult::Invalid;
        reset(r);
        return WorkerJoinResult::Retired;
    }
};

namespace {

using smp::Cpu;

constexpr uint64_t kSliceMs = 10;
constexpr size_t kStackSize = 32 * 1024;
constexpr size_t kIdleStackSize = 8 * 1024;
constexpr uint32_t kPriorities = 3;
constexpr uint32_t kMaxFreeStacks = 32;

struct Queue {
    Thread* head;
    Thread* tail;
};

sync::RawLock g_lock;
Queue g_ready[kPriorities];
Thread* g_sleepers = nullptr;
Thread* g_all = nullptr;
bool g_running = false;
uint32_t g_next_id = 1;
uint64_t g_next_worker_epoch = 1; // nonrecycled independent native receipt
uint32_t g_count = 0;
uint64_t g_switches = 0;
uint64_t g_free_stacks[kMaxFreeStacks];
uint32_t g_free_stack_count = 0;

alignas(16) uint8_t g_fx_template[512];  // clean FPU/SSE state for new threads

void push(Queue& q, Thread* t) {
    t->ready_next = nullptr;
    if (q.tail) q.tail->ready_next = t;
    else q.head = t;
    q.tail = t;
}

Thread* pop(Queue& q) {
    Thread* t = q.head;
    if (!t) return nullptr;
    q.head = t->ready_next;
    if (!q.head) q.tail = nullptr;
    t->ready_next = nullptr;
    return t;
}

bool any_ready() { return g_ready[0].head || g_ready[1].head || g_ready[2].head; }

// g_lock held.
void make_ready(Thread* t) {
    t->state = State::Ready;
    t->blocked_on = nullptr;
    push(g_ready[uint32_t(t->priority)], t);
    Cpu* me = smp::this_cpu();
    if (me->current && t->priority < me->current->priority) me->need_resched = true;
    // Wake an idle CPU so the thread does not wait for the next timer tick.
    for (uint32_t i = 0; i < smp::kMaxCpus; ++i) {
        Cpu& c = smp::g_cpus[i];
        if (&c != me && c.online && c.current == c.idle) {
            smp::kick(i);
            break;
        }
    }
}

void copy_name(uint8_t* dst, const char* src) {
    uint32_t i = 0;
    for (; src && src[i] && i < 23; ++i) dst[i] = uint8_t(src[i]);
    dst[i] = 0;
}

// Allocates and links a descriptor. Never called with g_lock held.
Thread* new_thread(const char* name, Priority priority) {
    auto* t = static_cast<Thread*>(heap::alloc_zeroed(sizeof(Thread)));
    if (!t) return nullptr;
    copy_name(t->name, name);
    t->priority = priority;
    t->base_priority = priority;
    cpu::InterruptGuard g;
    g_lock.acquire();
    t->id = g_next_id++;
    t->all_next = g_all;
    g_all = t;
    ++g_count;
    g_lock.release();
    return t;
}

void build_frame(Thread* t, uint64_t top, uint64_t entry, uint64_t arg) {
    // Same layout as switch.S: fxsave | rflags | r15 r14 r13 r12 rbx rbp | return address
    auto* frame = reinterpret_cast<uint64_t*>(top - 576);
    mem::copy(frame, g_fx_template, 512);
    frame[64] = 0x2;    // rflags: IF clear — neko_thread_start enables interrupts
    frame[65] = 0;      // r15
    frame[66] = 0;      // r14
    frame[67] = arg;    // r13
    frame[68] = entry;  // r12
    frame[69] = 0;      // rbx
    frame[70] = 0;      // rbp: ends stack traces
    frame[71] = reinterpret_cast<uint64_t>(&neko_thread_trampoline);
    t->rsp = top - 576;
}

// Runs on the incoming thread right after a switch: release the lock, then free whatever
// the previous thread on this CPU left behind.
void after_switch() {
    Cpu* c = smp::this_cpu();
    Thread* z = c->zombie;
    if (z && z != c->current) {
        c->zombie = nullptr;
        if (g_free_stack_count < kMaxFreeStacks && z->stack_size == kStackSize) g_free_stacks[g_free_stack_count++] = z->stack_top;
        bool removed = false;
        for (Thread** p = &g_all; *p; p = &(*p)->all_next) {
            if (*p == z) {
                *p = z->all_next;
                removed = true;
                break;
            }
        }
        // Publish tracked retirement only after the actual context switch
        // and list unlink. Descriptor/stack bookkeeping below retains no
        // access to its former caller-owned join receipt.
        WorkerJoinAccess::retire(z, removed, c->current);
        --g_count;
    } else {
        z = nullptr;
    }
    g_lock.release();
    if (z) {  // outside the scheduler lock
        if (z->process) proc::thread_freed(z);
        heap::free(z);
    }
}

// g_lock held, interrupts off. Returns with g_lock released.
void schedule_locked() {
    Cpu* c = smp::this_cpu();
    c->need_resched = false;
    Thread* prev = c->current;
    Thread* next = nullptr;
    for (uint32_t p = 0; p < kPriorities && !next; ++p) next = pop(g_ready[p]);

    if (!next) {
        if (prev->state == State::Running) {
            g_lock.release();
            return;  // nothing else to run
        }
        next = c->idle;
    }
    if (prev == c->idle) prev->state = State::Ready;
    else if (prev->state == State::Running) make_ready(prev);

    c->slice_left = kSliceMs;
    if (next == prev) {
        prev->state = State::Running;
        g_lock.release();
        return;
    }
    next->state = State::Running;
    next->cpu = c->index;
    ++next->switches;
    ++g_switches;
    c->current = next;
    neko_sched_switch_to(next);
    neko_switch_context(&prev->rsp, next->rsp);
    after_switch();  // possibly on another CPU now
}

[[noreturn]] void idle_loop(uint64_t) {
    for (;;) {
        neko_sched_idle();
        cpu::InterruptGuard g;
        g_lock.acquire();
        if (any_ready()) schedule_locked();
        else g_lock.release();
    }
}

}  // namespace

void init(uint64_t current_stack_top, uint64_t current_stack_size) {
    __asm__ volatile("fxsave %0" : "=m"(g_fx_template));
    reinterpret_cast<uint32_t*>(g_fx_template)[6] = 0x1F80;  // MXCSR: all exceptions masked

    Cpu* c = smp::this_cpu();
    Thread* boot = new_thread("kernel", Priority::Normal);
    boot->state = State::Running;
    boot->stack_top = current_stack_top;
    boot->stack_size = current_stack_size;
    boot->cpu = c->index;
    c->current = boot;

    Thread* idle = new_thread("idle0", Priority::Low);
    uint64_t top = neko_sched_new_stack(kIdleStackSize);
    if (!idle || !top) panic("sched: cannot create the idle thread");
    idle->stack_top = top;
    idle->stack_size = kIdleStackSize;
    idle->state = State::Ready;
    build_frame(idle, top, reinterpret_cast<uint64_t>(&idle_loop), 0);
    c->idle = idle;
    c->slice_left = kSliceMs;
    g_running = true;
}

void cpu_online() {
    Cpu* c = smp::this_cpu();
    char name[8] = {'i', 'd', 'l', 'e', 0, 0, 0, 0};
    if (c->index >= 10) name[4] = char('0' + c->index / 10), name[5] = char('0' + c->index % 10);
    else name[4] = char('0' + c->index);
    Thread* idle = new_thread(name, Priority::Low);
    if (!idle) panic("sched: cannot create an idle thread");
    idle->state = State::Running;
    idle->stack_top = c->stack_top;
    idle->stack_size = kIdleStackSize;
    idle->cpu = c->index;
    c->idle = idle;
    c->current = idle;
    c->slice_left = kSliceMs;
}

void run_idle() { idle_loop(0); }

bool running() { return g_running; }

namespace {
uint32_t start_thread(proc::Process* process, const char* name, Entry entry, uint64_t arg, Priority priority,
                      WorkerJoin* join = nullptr, uint64_t epoch = 0);
}

uint32_t spawn(const char* name, Entry entry, uint64_t arg, Priority priority) {
    return start_thread(nullptr, name, entry, arg, priority);
}

uint32_t spawn_for(proc::Process* process, const char* name, Entry entry, uint64_t arg) {
    return start_thread(process, name, entry, arg, Priority::Normal);
}

namespace {
uint32_t start_thread(proc::Process* process, const char* name, Entry entry, uint64_t arg, Priority priority,
                      WorkerJoin* join, uint64_t epoch) {
    if (!g_running || !entry) return 0;
    uint64_t top = 0;
    {
        cpu::InterruptGuard g;
        g_lock.acquire();
        if (g_free_stack_count) top = g_free_stacks[--g_free_stack_count];
        g_lock.release();
    }
    if (!top) top = neko_sched_new_stack(kStackSize);
    if (!top) return 0;
    Thread* t = new_thread(name, priority);
    if (!t) return 0;
    t->stack_top = top;
    t->stack_size = kStackSize;
    t->process = process;
    build_frame(t, top, reinterpret_cast<uint64_t>(entry), arg);
    cpu::InterruptGuard g;
    g_lock.acquire();
    if (join) WorkerJoinAccess::bind(*join, epoch, t, g_all);
    make_ready(t);
    uint32_t id = t->id;  // The new thread can already exit once g_lock is released.
    g_lock.release();
    return id;
}
}  // namespace

bool spawn_joinable(const char* name, Entry entry, uint64_t arg, WorkerJoin& receipt, Priority priority) {
    uint64_t epoch = 0;
    {
        cpu::InterruptGuard irq;
        auto* t = current();
        if (!g_running || !entry || !(irq.flags & (1u << 9)) ||
            !t || t == smp::this_cpu()->idle || exc::state()->irq_depth) return false;
        g_lock.acquire();
        const bool reserved = WorkerJoinAccess::reserve(receipt, g_all, g_next_worker_epoch, epoch);
        g_lock.release();
        if (!reserved) return false;
    }
    // Same native stack/thread creation as the ordinary scheduler API,
    // preserving its existing stack cache and numeric-ID behavior.
    const uint32_t id = start_thread(nullptr, name, entry, arg, priority, &receipt, epoch);
    cpu::InterruptGuard irq;
    g_lock.acquire();
    const bool accepted = WorkerJoinAccess::finish_spawn(receipt, epoch, id, g_all);
    g_lock.release();
    return accepted;
}

bool worker_owned(const WorkerJoin& receipt) {
    cpu::InterruptGuard irq;
    g_lock.acquire();
    const bool owned = WorkerJoinAccess::owned(receipt, g_all);
    g_lock.release();
    return owned;
}

bool worker_is_current(const WorkerJoin& receipt) {
    cpu::InterruptGuard irq;
    // IF may be masked by the queue's own lock, but an actual IRQ is
    // never the interrupted worker's callback context.
    if (exc::state()->irq_depth) return false;
    g_lock.acquire();
    const bool same = WorkerJoinAccess::is_current(receipt, g_all, current());
    g_lock.release();
    return same;
}

uint32_t worker_diagnostic_id(const WorkerJoin& receipt) {
    cpu::InterruptGuard irq;
    g_lock.acquire();
    const uint32_t id = WorkerJoinAccess::diagnostic(receipt, g_all);
    g_lock.release();
    return id;
}

WorkerJoinResult try_join(WorkerJoin& receipt) {
    cpu::InterruptGuard irq;
    if (!g_running || !current() || current() == smp::this_cpu()->idle || exc::state()->irq_depth)
        return WorkerJoinResult::Invalid;
    g_lock.acquire();
    const WorkerJoinResult result = WorkerJoinAccess::consume(receipt, g_all, current());
    g_lock.release();
    return result;
}

void yield() {
    if (!g_running) return;
    cpu::InterruptGuard g;
    g_lock.acquire();
    schedule_locked();
}

void sleep_ms(uint64_t ms) {
    Cpu* c = smp::this_cpu();
    if (!g_running || c->current == c->idle) {
        uint64_t until = time::uptime_ms() + ms;
        while (time::uptime_ms() < until) neko_sched_idle();
        return;
    }
    cpu::InterruptGuard g;
    g_lock.acquire();
    Thread* t = smp::this_cpu()->current;
    if (interrupt_pending(t)) {  // interrupt() / poke() would not find us asleep
        g_lock.release();
        return;
    }
    t->state = State::Sleeping;
    t->wake_at = time::uptime_ms() + ms;
    t->blocked_on = "sleep";
    t->next = g_sleepers;
    g_sleepers = t;
    schedule_locked();
}

}  // namespace neko::sched

namespace neko::exc {
namespace {
State g_boot_state;  // before the scheduler adopts the boot flow
}
State* state() {
    sched::Thread* t = smp::this_cpu()->current;
    return t ? &t->exc : &g_boot_state;
}
}  // namespace neko::exc

namespace neko::sched {

void exit() {
    cpu::disable_interrupts();
    Cpu* c = smp::this_cpu();
    Thread* t = c->current;
    if (t == c->idle) panic("sched: an idle thread exited");
    // All interruptible waits must retire their publication before the thread
    // can return its stack. Check before g_lock (the cancel path takes that lock
    // while holding wait_guard); only the exiting thread could publish again.
    t->wait_guard.acquire();
    if (t->waiting_sem) panic("sched: exiting with an active semaphore wait");
    t->wait_guard.release();
    g_lock.acquire();
    t->state = State::Dead;
    c->zombie = t;
    schedule_locked();
    __builtin_unreachable();
}

Thread* current() { return smp::this_cpu()->current; }
uint32_t current_id() { return current() ? current()->id : 0; }
Priority current_priority() { return current() ? current()->priority : Priority::Normal; }
const char* current_name() { return current() ? reinterpret_cast<const char*>(current()->name) : "boot"; }

void block(const char* reason, sync::RawLock* guard) {
    g_lock.acquire();
    if (guard) guard->release();
    Thread* t = smp::this_cpu()->current;
    t->state = State::Blocked;
    t->blocked_on = reason;
    schedule_locked();
}

namespace {
Thread* g_timed = nullptr;  // Blocked threads with a deadline (g_lock)

void untime(Thread* t) {
    if (!t->timed) return;
    for (Thread** p = &g_timed; *p; p = &(*p)->timed_next) {
        if (*p == t) {
            *p = t->timed_next;
            break;
        }
    }
    t->timed = false;
    t->timed_next = nullptr;
}
}  // namespace

void block_until(const char* reason, sync::RawLock* guard, uint64_t deadline_ms) {
    g_lock.acquire();
    if (guard) guard->release();
    Thread* t = smp::this_cpu()->current;
    t->state = State::Blocked;
    t->blocked_on = reason;
    t->timed_out = false;
    t->deadline = deadline_ms;
    t->timed = true;
    t->timed_next = g_timed;
    g_timed = t;
    schedule_locked();
}

void set_priority(Thread* t, Priority priority) {
    cpu::InterruptGuard g;
    g_lock.acquire();
    if (t->priority != priority) {
        if (t->state == State::Ready) {  // move it between the ready queues
            Queue& q = g_ready[uint32_t(t->priority)];
            Thread* prev = nullptr;
            for (Thread* x = q.head; x; prev = x, x = x->ready_next) {
                if (x != t) continue;
                if (prev) prev->ready_next = t->ready_next;
                else q.head = t->ready_next;
                if (q.tail == t) q.tail = prev;
                break;
            }
            t->priority = priority;
            push(g_ready[uint32_t(priority)], t);
        } else {
            t->priority = priority;
        }
    }
    g_lock.release();
}

void wake(Thread* t) {
    cpu::InterruptGuard g;
    g_lock.acquire();
    if (t->state == State::Blocked) {
        untime(t);
        make_ready(t);
    }
    g_lock.release();
}

bool killed() {
    Thread* t = smp::this_cpu()->current;
    return t && __atomic_load_n(&t->kill_pending, __ATOMIC_SEQ_CST);
}

void poke(Thread* t) {
    sync::Semaphore::cancel_wait(t);
    cpu::InterruptGuard g;
    g_lock.acquire();
    if (t->state == State::Sleeping) {
        for (Thread** p = &g_sleepers; *p; p = &(*p)->next) {
            if (*p == t) {
                *p = t->next;
                make_ready(t);
                break;
            }
        }
    }
    uint32_t cpu = (t->state == State::Running && t->cpu != smp::cpu_index()) ? t->cpu : ~0u;
    g_lock.release();
    if (cpu != ~0u) smp::kick(cpu);  // a thread in ring 3 takes the signal on its way back from the IPI
}

void interrupt(Thread* t) {
    __atomic_store_n(&t->kill_pending, true, __ATOMIC_SEQ_CST);
    sync::Semaphore::cancel_wait(t);
    cpu::InterruptGuard g;
    g_lock.acquire();
    if (t->state == State::Sleeping) {
        for (Thread** p = &g_sleepers; *p; p = &(*p)->next) {
            if (*p == t) {
                *p = t->next;
                make_ready(t);
                break;
            }
        }
    }
    uint32_t cpu = (t->state == State::Running && t->cpu != smp::cpu_index()) ? t->cpu : ~0u;
    g_lock.release();
    if (cpu != ~0u) smp::kick(cpu);  // it re-checks kill_pending on the way back to ring 3
}

void for_each_thread(proc::Process* process, void (*fn)(Thread*, void*), void* ctx) {
    cpu::InterruptGuard g;
    g_lock.acquire();
    for (Thread* t = g_all; t; t = t->all_next)
        if (t->process == process && t->state != State::Dead) fn(t, ctx);
    g_lock.release();
}

void tick() {
    if (!g_running) return;
    Cpu* c = smp::this_cpu();
    if (!c->current) return;  // CPU not fully online yet
    g_lock.acquire();
    if (c->current == c->idle) ++c->idle_ms;
    else ++c->current->cpu_ms;

    if (c->index == 0) {  // one CPU looks after the sleepers
        uint64_t now = time::uptime_ms();
        for (Thread** p = &g_sleepers; *p;) {
            Thread* t = *p;
            if (t->wake_at <= now) {
                *p = t->next;
                make_ready(t);
            } else {
                p = &t->next;
            }
        }
        for (Thread** p = &g_timed; *p;) {  // timed waits whose deadline passed
            Thread* t = *p;
            if (t->deadline <= now) {
                *p = t->timed_next;
                t->timed = false;
                t->timed_next = nullptr;
                t->timed_out = true;
                if (t->state == State::Blocked) make_ready(t);
            } else {
                p = &t->timed_next;
            }
        }
    }
    if (c->slice_left > 0) --c->slice_left;
    if (c->slice_left == 0) c->need_resched = true;
    if (c->current == c->idle && any_ready()) c->need_resched = true;
    g_lock.release();
}

void preempt_if_needed() {
    Cpu* c = smp::this_cpu();
    if (!g_running || !c->need_resched || !c->current) return;
    g_lock.acquire();
    schedule_locked();
}

uint32_t thread_count() { return g_count; }

bool thread_info(uint32_t index, ThreadInfo& out) {
    cpu::InterruptGuard g;
    g_lock.acquire();
    Thread* t = g_all;
    for (uint32_t i = 0; t && i < index; ++i) t = t->all_next;
    if (t) {
        out.id = t->id;
        out.state = t->state;
        out.priority = t->priority;
        mem::copy(out.name, t->name, sizeof(out.name));
        out.cpu_ms = t->cpu_ms;
        for (uint32_t i = 0; i < smp::kMaxCpus; ++i)
            if (smp::g_cpus[i].idle == t) out.cpu_ms = smp::g_cpus[i].idle_ms;
        out.switches = t->switches;
        out.stack_kib = t->stack_size / 1024;
        out.cpu = t->cpu;
        out.blocked_on = t->blocked_on ? t->blocked_on : "";
        out.pid = t->process ? t->process->pid : 0;
    }
    g_lock.release();
    return t != nullptr;
}

uint64_t context_switches() { return g_switches; }

uint64_t cached_stack_pages() { return uint64_t(g_free_stack_count) * (kStackSize / 4096); }

uint64_t idle_ms() {
    uint64_t sum = 0;
    for (uint32_t i = 0; i < smp::kMaxCpus; ++i) sum += smp::g_cpus[i].idle_ms;
    return sum;
}

bool has_sleepers() { return g_sleepers != nullptr; }

void thread_started() { after_switch(); }

}  // namespace neko::sched

// Entered from neko_thread_trampoline on a fresh stack, with g_lock held by the switch.
extern "C" [[noreturn]] void neko_thread_start(neko::sched::Entry entry, uint64_t arg) {
    neko::sched::thread_started();
    neko::cpu::enable_interrupts();
    entry(arg);
    neko::sched::exit();
}
