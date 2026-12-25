// The running scheduler thread pins its Process until exit. A retained
// native PID reference, by contrast, must not pin or expose the address
// space / Process after exit. Keep a reference-counted immutable identity
// object, matching Linux's retained struct pid number translation, not a
// live-process lookup or permission to inspect another process.
#include <neko/runtime.hpp>
#include "../../runtime/src/core/process_internal.hpp"
#include "bridge.h"
#include "port.h"
#include "process_os.h"

using namespace neko;
namespace {
struct PidRef {
    uint32_t pid;
    uint32_t refs;
    uint64_t subject;
    PidRef* next;
};

sync::SpinLock pid_lock;
PidRef* head;

PidRef* find_ref(void* token) {
    // pid_lock is held. Match a retained object without dereferencing an
    // unvalidated pointer. Callers must still own a reference: this is not
    // a globally addressable token or a user ABI.
    for (PidRef* p = head; p; p = p->next)
        if (p == token) return p;
    return nullptr;
}
}

extern "C" uint32_t neko_nv_pid() {
    return proc::current_pid();  // kernel threads have no user PID in Nekotia
}

extern "C" void neko_nv_process_name(char* dst, uint32_t size) {
    if (!dst || !size) return;
    auto* p = proc::current();
    // Current user image name is updated at exec (which requires a single
    // thread). For actual kernel workers use their scheduler name.
    const char* src = p ? reinterpret_cast<const char*>(p->name) : sched::current_name();
    uint32_t i = 0;
    while (i + 1 < size && i < 23 && src[i]) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = 0;
}

extern "C" uint32_t neko_nv_current_process_flags() {
    // proc::detail::g_lock guards Process::exiting; sched::interrupt()
    // publishes the individual thread's termination request atomically.
    sync::ScopedLock g(proc::detail::g_lock);
    auto* t = sched::current();
    auto* p = t ? t->process : nullptr;
    uint32_t flags = p ? 0u : NEKO_NV_PROCESS_KERNEL;
    if ((p && p->exiting) || (t && __atomic_load_n(&t->kill_pending, __ATOMIC_ACQUIRE)))
        flags |= NEKO_NV_PROCESS_EXITING;
    return flags;
}

extern "C" int neko_nv_current_principal(NekoNvPrincipalReceipt* out) {
    if (!out) return 0;
    *out = {};
    // A genuine current Thread pins its Process. An ISR's interrupted
    // context or a kernel worker is not a user caller.
    auto* p = proc::fd_current();
    auto* t = sched::current();
    if (!p || !t || t->process != p) return 0;
    NekoNvPrincipalReceipt observed{};
    {
        sync::ScopedLock g(p->lock);
        observed = {p->fd_subject, p->fd_image, p->pid, 0};
    }
    if (!observed.subject || !observed.image || !observed.pid) return 0;
    {
        // Separate from the Process slot lock. The current thread cannot
        // concurrently commit exec (which requires a single live thread),
        // while g_lock guards the actual state/termination observation.
        sync::ScopedLock g(proc::detail::g_lock);
        if (sched::current() != t || t->process != p || p->state != proc::State::Running ||
            p->exiting || __atomic_load_n(&t->kill_pending, __ATOMIC_ACQUIRE)) return 0;
        *out = observed;
    }
    // A receipt remains historical even when the caller subsequently
    // exits or execs. It never pins a Process or establishes permission.
    return 1;
}

extern "C" void* neko_nv_pidref_acquire() {
    auto* current = proc::current();
    if (!current || !current->pid || !current->fd_subject) return nullptr;
    // Real boot-wide, nonrecycled Process identity assigned before spawn
    // or fork publication. Unlike a timestamp/PID pair it cannot alias a
    // later Process. Exec preserves subject and PID, just as a retained
    // Linux TGID identity; the image epoch is deliberately not the key.
    const uint32_t pid = current->pid;
    const uint64_t subject = current->fd_subject;
    // New token allocation may sleep/allocate pages. An already-retained
    // token needs only the native lock and reference increment.
    auto* fresh = neko_nv_can_sleep() ? static_cast<PidRef*>(heap::alloc(sizeof(PidRef))) : nullptr;
    PidRef* result = nullptr;
    bool found = false;
    {
        sync::ScopedLock g(pid_lock);
        for (PidRef* p = head; p; p = p->next) {
            if (p->subject != subject) continue;
            if (p->pid == pid && p->refs && p->refs != 0xffffffffu) {
                ++p->refs;
                result = p;
            }
            // A contradictory numeric identity or refcount saturation
            // must fail closed, never insert a second token for this subject.
            found = true;
            break;
        }
        if (!found && fresh) {
            *fresh = {pid, 1, subject, head};
            head = result = fresh;
            fresh = nullptr;
        }
    }
    heap::free(fresh);
    return result;
}

extern "C" int neko_nv_pidref_value(void* token, uint32_t* pid) {
    if (!token || !pid) return 0;
    sync::ScopedLock g(pid_lock);
    PidRef* ref = find_ref(token);
    if (!ref) return 0;
    *pid = ref->pid; // immutable historical identity, NOT proof of liveness
    return 1;
}

extern "C" int neko_nv_pidref_release(void* token) {
    if (!token) return 1;
    PidRef* discard = nullptr;
    {
        sync::ScopedLock g(pid_lock);
        PidRef** pp = &head;
        while (*pp && *pp != token) pp = &(*pp)->next;
        if (!*pp) return 0;
        PidRef* p = *pp;
        if (--p->refs == 0) {
            *pp = p->next;
            discard = p;
        }
    }
    heap::free(discard);
    return 1;
}

extern "C" int64_t neko_nv_process_info(uint64_t user_address) {
    NekoNvProcessInfo info{};
    if (!proc::current() || !neko_nv_process_snapshot(&info)) return proc::kErrIo;
    return proc::copy_to_user(reinterpret_cast<void*>(user_address), &info, sizeof(info))
        ? 1 : proc::kErrBadAddress;
}
