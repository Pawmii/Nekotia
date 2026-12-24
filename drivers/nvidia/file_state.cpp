// Native per-open control handle. This is deliberately NOT an nv_file_private_t
// yet: full RM handle/event/attachment/mapping cleanup is unavailable until
// the resource server is initialized. Current operations are limited to the
// real upstream version ABI and an observational diagnostic.
#include "../module.hpp"
#include <neko/firmware_boot.hpp>
#include "bridge.h"
#include "file_state.h"
#include "process_os.h"

using namespace neko;
namespace {
constexpr char path[] = "/dev/nvidiactl";
constexpr uint32_t kMaxCount = 0x7fffffffu;
struct ControlState {
    uint32_t accepted;
    sync::SpinLock pid_lock;
    void* retained_pid;
};
uint64_t live_states;
uint8_t control_owner; // private cookie, not a user authority
uint32_t control_generation;
bool unpublished_fixture_passed;

int64_t open_control(void*, uint32_t, void*& state) {
    state = heap::alloc_zeroed(sizeof(ControlState));
    if (!state) return proc::kErrNoMemory;
    __atomic_add_fetch(&live_states, 1ull, __ATOMIC_RELAXED);
    return 0;
}

void close_control(void* context, uint32_t) {
    auto* s = static_cast<ControlState*>(context);
    // Last VFS reference: no racing control operation can still use this
    // token. Release it even if a process exited without explicit put.
    neko_nv_pid_token_put(s->retained_pid);
    heap::free(s);
    __atomic_sub_fetch(&live_states, 1ull, __ATOMIC_RELAXED);
}

int64_t control_version(void* context, uint32_t, uint64_t request, uint64_t arg) {
    if (request != NEKO_NV_VERSION_IOCTL) return proc::kErrNotSupported;
    NvVersion params{};
    auto* user = reinterpret_cast<void*>(arg);
    if (!proc::copy_from_user(&params, user, sizeof(params))) return proc::kErrBadAddress;
    bool match = neko_nv_version_check(&params);
    // NVIDIA returns its actual server version even when strings mismatch.
    if (!proc::copy_to_user(user, &params, sizeof(params))) return proc::kErrBadAddress;
    if (!match) return proc::kErrBadArgument;

    auto* s = static_cast<ControlState*>(context);
    uint32_t count = __atomic_load_n(&s->accepted, __ATOMIC_RELAXED);
    // Count only successful negotiations, not an attempted user copy or a
    // mismatched version. Keep a nonnegative result representable by ioctl.
    while (count < kMaxCount &&
           !__atomic_compare_exchange_n(&s->accepted, &count, count + 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    return 0;
}

const vfs::PerOpenDeviceOps ops{open_control, close_control, control_version};

uint64_t live_count() { return __atomic_load_n(&live_states, __ATOMIC_RELAXED); }

bool check_lifetime() {
    // No published path may point at this module until every fallible
    // fixture operation has completed. The native anonymous opens use the
    // identical actual PerOpenDeviceOps, File allocation/rollback and close.
    uint64_t before = live_count();
    vfs::File *a = nullptr, *b = nullptr;
    int64_t e = vfs::open_per_open_object(&ops, nullptr, vfs::kRead | vfs::kWrite, a);
    if (e < 0) return false;
    bool one = live_count() == before + 1;
    e = vfs::open_per_open_object(&ops, nullptr, vfs::kRead, b);
    if (e < 0) {
        vfs::close(a);
        return false;
    }
    void* state_a = vfs::per_open_context(a, &ops);
    void* state_b = vfs::per_open_context(b, &ops);
    auto* alias = vfs::dup(a);
    bool ok = one && state_a && state_b && state_a != state_b &&
              alias == a && vfs::per_open_context(alias, &ops) == state_a &&
              live_count() == before + 2;
    vfs::close(a);
    ok &= live_count() == before + 2;
    vfs::close(alias);
    ok &= live_count() == before + 1;
    vfs::close(b);
    return ok && live_count() == before;
}
}

extern "C" int64_t neko_nv_create_control_device() {
    if (control_generation) return proc::kErrExists;
    if (sysinfo::integration_test_requested()) {
        unpublished_fixture_passed = check_lifetime();
        if (!unpublished_fixture_passed) return proc::kErrIo;
    }
    // The final fallible step is atomic owned publication. No fixture or
    // operation after linking is allowed to return a load failure. On any
    // earlier failure no user path has ever referred to our callbacks.
    return vfs::create_owned_per_open_device(path, &ops, nullptr, &control_owner, control_generation);
}

extern "C" int64_t neko_nv_control_publication_check() {
    if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
    if (!unpublished_fixture_passed || !control_generation) return proc::kErrIo;
    // Observational verification of the actual distinct *named* endpoint,
    // never an RM client, device usage pin, capability, or access grant.
    vfs::File* file = nullptr;
    int64_t result = vfs::open(path, vfs::kRead, file);
    if (result < 0) return result;
    result = vfs::check_owned_per_open(file, path, &ops, &control_owner, control_generation);
    vfs::close(file);
    return result == 0 ? 1 : result;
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
    uint32_t count = __atomic_load_n(&s->accepted, __ATOMIC_RELAXED);
    vfs::close(file);
    return count;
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
