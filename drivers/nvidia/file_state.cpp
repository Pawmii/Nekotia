// Native version-only per-open control owner. Each actual File owns the
// genuine pinned empty nv_file_private_t and native event/VA locks through
// an opaque preadmission object, never an RM client or event producer.
#include "../module.hpp"
#include <neko/firmware_boot.hpp>
#include "bridge.h"
#include "file_state.h"
#include "process_os.h"
#include "rm_file_private.h"
#include "rm_start.h"
#include "port.h"

using namespace neko;
namespace {
constexpr char path[] = "/dev/nvidiactl";
constexpr uint32_t kMaxCount = 0x7fffffffu;
struct ControlState {
    NekoNvEmptyFile* empty;
    uint32_t accepted;
    sync::SpinLock pid_lock;
    void* retained_pid;
    NekoNvPrincipalReceipt opener; // immutable historical principal, separate from d031 capture
};
uint64_t live_states;
uint8_t control_owner; // private cookie, not a user authority
uint32_t control_generation;
// Bound to the final actual node before linking it. A genuine negative
// creation clears it; a successful committed control is immutable.
uint64_t control_candidate_epoch;
bool unpublished_fixture_passed;
uint8_t control_fixture_cookie;
bool control_fixture_running;

bool absent_principal(const NekoNvPrincipalReceipt& p) {
    return !p.subject && !p.image && !p.pid && !p.reserved;
}

bool valid_principal(const NekoNvPrincipalReceipt& p) {
    return p.subject && p.image && p.pid && !p.reserved;
}

int64_t principal_relation(const NekoNvPrincipalReceipt& opener) {
    if (absent_principal(opener)) return 0;
    if (!valid_principal(opener)) return proc::kErrIo;
    NekoNvPrincipalReceipt actor{};
    if (!neko_nv_current_principal(&actor))
        return absent_principal(actor) ? 0 : proc::kErrIo;
    if (!valid_principal(actor)) return proc::kErrIo;
    if (actor.subject != opener.subject) return 3;
    if (actor.pid != opener.pid || actor.image < opener.image) return proc::kErrIo;
    return actor.image == opener.image ? 1 : 2;
}

bool owner_empty(const ControlState* s) {
    return s && neko_nv_empty_file_check(s->empty, NEKO_NV_EMPTY_CONTROL) &&
           neko_nv_empty_file_poll(s->empty, NEKO_NV_EMPTY_CONTROL) == 0;
}

int64_t open_control(void* node, uint32_t, void*& state) {
    state = nullptr;
    // Namespace linking is not the authenticated kernel load commit. Check
    // the actual committed receipt FIRST; before publication a named open
    // never reads the initializer's mutable candidate or generation.
    bool admitted;
    if (!node) {
        const uint64_t committed = neko_nv_control_published_epoch();
        admitted = committed && committed == control_candidate_epoch && control_generation;
    } else {
        // The private fixture opens synchronously on the one actual load
        // initializer, before final linking. Check that owner before its
        // mutable fixture state, even for the unreachable anonymous cookie.
        admitted = node == &control_fixture_cookie && drivers::current_load_epoch(&driver_load) &&
            control_fixture_running &&
            !control_candidate_epoch && !control_generation &&
            sysinfo::integration_test_requested() && !proc::current();
    }
    if (!admitted || neko_nv_in_irq() || !neko_nv_can_sleep()) return proc::kErrAccess;
    auto* s = static_cast<ControlState*>(heap::alloc_zeroed(sizeof(ControlState)));
    if (!s) return proc::kErrNoMemory;
    // Same actual three-stage C constructor as the private anonymous test,
    // strict control role, no injected failure parameter or RM admission.
    const int result = neko_nv_empty_control_file_create(&s->empty);
    if (result != 1) {
        if (s->empty) panic("nvidia: unexpected partial control File owner");
        heap::free(s);
        return result == 0 ? proc::kErrNoMemory : result == -2 ? proc::kErrLimit : proc::kErrIo;
    }
    if (!owner_empty(s)) {
        if (!neko_nv_empty_file_destroy(s->empty, NEKO_NV_EMPTY_CONTROL))
            panic("nvidia: actual control construction left an unverified File owner");
        heap::free(s);
        return proc::kErrIo;
    }
    // Only the actual named open may observe an opener. Kernel opens,
    // prepublication objects and unavailable live callers have an absent
    // receipt. No new access decision is based on this historical identity.
    if (!node) (void)neko_nv_current_principal(&s->opener);
    __atomic_add_fetch(&live_states, 1ull, __ATOMIC_RELAXED);
    state = s; // transfer only the complete actual object to VFS
    return 0;
}

void close_control(void* context, uint32_t) {
    auto* s = static_cast<ControlState*>(context);
    // VFS last strong ref (or its own failed File allocation inverse).
    // Every user ioctl/diagnostic holds the exact File; no producer or RM
    // mapping/client was admitted. Destroy verifies actual uncontended
    // empty ownership without waiting or calling full RM cleanup.
    if (!s || !neko_nv_empty_file_destroy(s->empty, NEKO_NV_EMPTY_CONTROL))
        panic("nvidia: actual empty control File retirement invariant failed");
    // The retained historical PID is still the ordinary File's property.
    neko_nv_pid_token_put(s->retained_pid);
    heap::free(s);
    __atomic_sub_fetch(&live_states, 1ull, __ATOMIC_RELAXED);
}

int64_t control_version(void* context, uint32_t, uint64_t request, uint64_t arg) {
    if (request != NEKO_NV_VERSION_IOCTL) return proc::kErrNotSupported;
    auto* s = static_cast<ControlState*>(context);
    if (!owner_empty(s)) return proc::kErrIo;
    NvVersion params{};
    auto* user = reinterpret_cast<void*>(arg);
    if (!proc::copy_from_user(&params, user, sizeof(params))) return proc::kErrBadAddress;
    bool match = neko_nv_version_check(&params);
    // NVIDIA returns its actual server version even when strings mismatch.
    if (!proc::copy_to_user(user, &params, sizeof(params))) return proc::kErrBadAddress;
    if (!match) return proc::kErrBadArgument;

    uint32_t count = __atomic_load_n(&s->accepted, __ATOMIC_RELAXED);
    // Count only successful negotiations, not an attempted user copy or a
    // mismatched version. Keep a nonnegative result representable by ioctl.
    while (count < kMaxCount &&
           !__atomic_compare_exchange_n(&s->accepted, &count, count + 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    return 0;
}

const vfs::PerOpenDeviceOps ops{open_control, close_control, control_version};

uint64_t live_count() { return __atomic_load_n(&live_states, __ATOMIC_ACQUIRE); }

// Only the serialized prepublication owner can compare independently
// updated construction/retirement counters; ordinary opens may race.
bool named_counts_match(uint64_t n) {
    NekoNvEmptyFileCounts c{};
    return neko_nv_empty_file_counts(NEKO_NV_EMPTY_CONTROL, &c) &&
           c.records == n && c.event_locks == n && c.va_locks == n && live_count() == n;
}

ControlState* control_state(vfs::File* held) {
    return static_cast<ControlState*>(vfs::per_open_context(held, &ops));
}

bool checked_empty(vfs::File* held) {
    // No named event subscription. The actual inner pending state is
    // observed under its native spinlock, not inferred from VFS defaults.
    return owner_empty(control_state(held)) && !vfs::supports_poll_events(held) &&
           vfs::poll(held, vfs::kPollIn | vfs::kPollOut) == 0;
}

void release(vfs::File*& file) {
    vfs::close(file);
    file = nullptr;
}

bool check_lifetime() {
    // The actual same open/close ops run through an unpublished native
    // File before any user can reach the path. Only this private cookie
    // admits construction while the actual named node is still absent.
    if (control_candidate_epoch || control_generation || control_fixture_running || proc::current() ||
        !sysinfo::integration_test_requested() || !neko_nv_empty_file_idle() || !named_counts_match(0))
        return false;
    NekoNvPrincipalReceipt kernel_receipt{1, 1, 1, 1}; // verify actual unavailable output is cleared
    if (neko_nv_current_principal(&kernel_receipt) || !absent_principal(kernel_receipt)) return false;
    control_fixture_running = true;
    vfs::File *a = nullptr, *b = nullptr, *alias = nullptr, *fresh = nullptr, *watched = nullptr;
    vfs::FileWatch watch;
    bool ok = [&] {
        if (vfs::open_per_open_object(&ops, &control_fixture_cookie, vfs::kRead | vfs::kWrite, a) != 0 ||
            !named_counts_match(1) || !checked_empty(a) ||
            vfs::open_per_open_object(&ops, &control_fixture_cookie, vfs::kRead, b) != 0 ||
            !named_counts_match(2) || !checked_empty(b)) return false;
        auto* sa = control_state(a);
        auto* sb = control_state(b);
        const uint64_t ga = neko_nv_empty_file_generation(sa->empty);
        const uint64_t gb = neko_nv_empty_file_generation(sb->empty);
        if (sa == sb || sa->empty == sb->empty || !ga || gb <= ga ||
            !absent_principal(sa->opener) || !absent_principal(sb->opener) ||
            neko_nv_empty_file_check(sa->empty, NEKO_NV_EMPTY_ANONYMOUS) ||
            neko_nv_empty_file_poll(sa->empty, NEKO_NV_EMPTY_ANONYMOUS) != -1 ||
            !neko_nv_empty_file_lock_check(sa->empty, sb->empty, NEKO_NV_EMPTY_CONTROL)) return false;
        alias = vfs::try_dup(a);
        if (alias != a || control_state(alias) != sa || vfs::watch_attach(a, watch) != 0 ||
            !vfs::watch_matches(watch, a) || vfs::watch_matches(watch, b)) return false;
        watched = vfs::watch_acquire(watch);
        if (watched != a) return false;
        release(a);
        release(alias);
        if (!named_counts_match(2) || !vfs::watch_attached(watch) || !checked_empty(watched) ||
            control_state(watched) != sa) return false;
        release(watched);
        watched = vfs::watch_acquire(watch);
        if (watched || vfs::watch_attached(watch) || !named_counts_match(1)) return false;
        if (vfs::open_per_open_object(&ops, &control_fixture_cookie, vfs::kRead, fresh) != 0 ||
            !named_counts_match(2) || !checked_empty(fresh) || vfs::watch_matches(watch, fresh) ||
            !absent_principal(control_state(fresh)->opener) ||
            neko_nv_empty_file_generation(control_state(fresh)->empty) <= gb) return false;
        release(fresh);
        if (!named_counts_match(1) || !checked_empty(b)) return false;
        release(b);
        return named_counts_match(0);
    }();
    vfs::watch_detach(watch);
    release(watched); release(alias); release(a); release(b); release(fresh);
    control_fixture_running = false;
    if (!ok || !named_counts_match(0) || !neko_nv_empty_file_idle()) return false;
    term::write("[nvidia] actual control File prepublication empty nvfp ownership, independent locks and last-close verified; no RM admission or event channel\n");
    return true;
}
} // namespace

extern "C" int neko_nv_control_file_idle() {
    return !control_candidate_epoch && !control_generation && !control_fixture_running && named_counts_match(0);
}

extern "C" int64_t neko_nv_create_control_device(uint64_t load_epoch) {
    if (!load_epoch || drivers::current_load_epoch(&driver_load) != load_epoch) return proc::kErrAccess;
    if (control_generation) return proc::kErrExists;
    if (!neko_nv_control_file_idle() || !neko_nv_empty_file_idle() ||
        neko_nv_in_irq() || !neko_nv_can_sleep() || !neko_nv_control_events_check()) return proc::kErrIo;
    if (sysinfo::integration_test_requested()) {
        unpublished_fixture_passed = check_lifetime();
        if (!unpublished_fixture_passed) return proc::kErrIo;
    }
    // The final fallible step links the owned node. Its candidate is bound
    // before VFS makes the name reachable; only the kernel can subsequently
    // commit the actual authenticated load. On a genuine negative creation
    // VFS publishes no node and leaves the generation zero.
    if (drivers::current_load_epoch(&driver_load) != load_epoch) return proc::kErrAccess;
    control_candidate_epoch = load_epoch;
    const int64_t result = vfs::create_owned_per_open_device(path, &ops, nullptr, &control_owner, control_generation);
    if (result < 0) {
        if (control_generation) panic("nvidia: contradictory negative control publication");
        control_candidate_epoch = 0;
    } else if (result || !control_generation) {
        panic("nvidia: unverified linked control publication");
    }
    return result;
}

extern "C" int neko_nv_control_precommit_check(uint64_t load_epoch) {
    // The real initializer is still active, so absence of both receipts or
    // an anonymous test object cannot stand in for this named denial.
    if (!sysinfo::integration_test_requested() || !load_epoch || !neko_nv_can_sleep() ||
        drivers::current_load_epoch(&driver_load) != load_epoch ||
        neko_nv_control_published_epoch() || control_candidate_epoch != load_epoch ||
        !control_generation || control_fixture_running || !named_counts_match(0) ||
        !neko_nv_empty_file_idle()) return 0;
    const uint32_t generation = control_generation;
    vfs::Stat before{}, after{};
    if (vfs::check_owned(path, &control_owner, generation) || vfs::stat(path, before) ||
        before.type != vfs::Type::Device || !before.id) return 0;
    vfs::File* denied = nullptr;
    // A contrary result after the final node link is an invariant failure,
    // not a recoverable load error. The caller will preserve the image.
    if (vfs::open(path, vfs::kRead, denied) != proc::kErrAccess || denied) return 0;
    return drivers::current_load_epoch(&driver_load) == load_epoch &&
        !neko_nv_control_published_epoch() && control_candidate_epoch == load_epoch &&
        control_generation == generation && vfs::check_owned(path, &control_owner, generation) == 0 &&
        vfs::stat(path, after) == 0 && after.type == vfs::Type::Device && after.id == before.id &&
        named_counts_match(0) && neko_nv_empty_file_idle();
}

extern "C" int64_t neko_nv_control_publication_check() {
    if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
    if (!unpublished_fixture_passed || !control_generation) return proc::kErrIo;
    // Observe an actual distinct named File, pinned by exact native refs.
    // Never compare shared postpublication allocation counts: other ordinary
    // opens may legitimately run concurrently. No subscription is published.
    vfs::File *file = nullptr, *alias = nullptr, *watched = nullptr;
    vfs::FileWatch watch;
    int64_t result = vfs::open(path, vfs::kRead, file);
    if (result < 0) return result;
    bool ok = [&] {
        if (vfs::check_owned_per_open(file, path, &ops, &control_owner, control_generation) != 0 ||
            !checked_empty(file)) return false;
        auto* s = control_state(file);
        const uint64_t generation = neko_nv_empty_file_generation(s->empty);
        alias = vfs::try_dup(file);
        if (!generation || alias != file || vfs::watch_attach(file, watch) != 0) return false;
        release(file);
        if (!checked_empty(alias) || control_state(alias) != s ||
            neko_nv_empty_file_generation(s->empty) != generation ||
            vfs::check_owned_per_open(alias, path, &ops, &control_owner, control_generation) != 0) return false;
        release(alias); // actual final close; the weak watch must retire
        watched = vfs::watch_acquire(watch);
        return !watched && !vfs::watch_attached(watch);
    }();
    vfs::watch_detach(watch);
    release(watched); release(alias); release(file);
    return ok ? 1 : proc::kErrIo;
}

extern "C" int64_t neko_nv_ctl_checks(int64_t fd) {
    vfs::File* file;
    void* context;
    int64_t result = vfs::acquire_current_per_open(fd, &ops, vfs::kRead, file, context);
    if (result < 0) return result;
    if (vfs::check_owned_per_open(file, path, &ops, &control_owner, control_generation) != 0) {
        vfs::close(file);
        return proc::kErrBadFd;
    }
    // The reference pins the state even if another thread closes/reuses fd.
    auto* s = static_cast<ControlState*>(context);
    if (!owner_empty(s)) { vfs::close(file); return proc::kErrIo; }
    uint32_t count = __atomic_load_n(&s->accepted, __ATOMIC_RELAXED);
    vfs::close(file);
    return count;
}

extern "C" int64_t neko_nv_ctl_principal_check(int64_t fd) {
    if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
    vfs::File* file;
    void* context;
    int64_t result = vfs::acquire_current_per_open(fd, &ops, vfs::kRead, file, context);
    if (result < 0) return result;
    // Exact observed current-slot File; subsequent numeric reuse cannot
    // redirect this operation. Never return the opener or actor identity.
    if (vfs::check_owned_per_open(file, path, &ops, &control_owner, control_generation) != 0)
        result = proc::kErrBadFd;
    else {
        auto* s = static_cast<ControlState*>(context);
        result = owner_empty(s) ? principal_relation(s->opener) : proc::kErrIo;
    }
    vfs::close(file);
    return result;
}

extern "C" int64_t neko_nv_ctl_pid_ref(int64_t fd, uint32_t command) {
    if (command > 2) return proc::kErrBadArgument;
    vfs::File* file;
    void* context;
    int64_t result = vfs::acquire_current_per_open(fd, &ops, vfs::kRead, file, context);
    if (result < 0) return result;
    if (vfs::check_owned_per_open(file, path, &ops, &control_owner, control_generation) != 0) {
        vfs::close(file);
        return proc::kErrBadFd;
    }
    auto* s = static_cast<ControlState*>(context);
    if (!owner_empty(s)) { vfs::close(file); return proc::kErrIo; }
    if (command == 0) {
        // Acquire only the caller's own PID. A user-supplied integer is
        // never converted to a Process or PID reference.
        void* token = neko_nv_pid_token_get();
        uint32_t pid = 0;
        if (!token) result = neko_nv_pid() ? proc::kErrNoMemory : proc::kErrNotSupported;
        else if (!neko_nv_pid_token_value(token, &pid)) result = proc::kErrIo;
        else if (pid > kMaxCount) result = proc::kErrLimit;
        else {
            sync::ScopedLock guard(s->pid_lock);
            if (s->retained_pid) result = proc::kErrBusy;
            else {
                s->retained_pid = token;
                token = nullptr;
                result = pid;
            }
        }
        neko_nv_pid_token_put(token);
    } else if (command == 1) {
        // The inherited/shared open file owns this immutable ID even after
        // the capturing process has exited; no live Process is referenced.
        sync::ScopedLock guard(s->pid_lock);
        uint32_t pid = 0;
        result = !s->retained_pid ? int64_t(proc::kErrNotFound) :
            !neko_nv_pid_token_value(s->retained_pid, &pid) ? int64_t(proc::kErrIo) : int64_t(pid);
    } else {
        void* token;
        {
            sync::ScopedLock guard(s->pid_lock);
            token = s->retained_pid;
            s->retained_pid = nullptr;
        }
        result = token ? 0 : proc::kErrNotFound;
        neko_nv_pid_token_put(token);
    }
    vfs::close(file);
    return result;
}
