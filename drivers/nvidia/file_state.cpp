// Native per-open control handle. This is deliberately NOT an nv_file_private_t
// yet: full RM handle/event/attachment/mapping cleanup is unavailable until
// the resource server is initialized. Current operations are limited to the
// real upstream version ABI and an observational diagnostic.
#include "../module.hpp"
#include <neko/firmware_boot.hpp>
#include "bridge.h"
#include "file_state.h"

using namespace neko;
namespace {
constexpr char path[] = "/dev/nvidiactl";
constexpr uint32_t kMaxCount = 0x7fffffffu;
struct ControlState {
    uint32_t accepted;
};
uint64_t live_states;

int64_t open_control(void*, uint32_t, void*& state) {
    state = heap::alloc_zeroed(sizeof(ControlState));
    if (!state) return proc::kErrNoMemory;
    __atomic_add_fetch(&live_states, 1ull, __ATOMIC_RELAXED);
    return 0;
}

void close_control(void* context, uint32_t) {
    heap::free(context);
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
    // Integration boot before userspace publication: use the actual VFS node
    // and independently verify allocated state count, not just an ioctl result.
    uint64_t before = live_count();
    vfs::File *a = nullptr, *b = nullptr;
    int64_t e = vfs::open(path, vfs::kRead | vfs::kWrite, a);
    if (e < 0) return false;
    bool one = live_count() == before + 1;
    e = vfs::open(path, vfs::kRead, b);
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
    int64_t result = vfs::create_per_open_device(path, &ops, nullptr);
    if (result < 0) return result;
    if (sysinfo::integration_test_requested() && !check_lifetime()) {
        int64_t removed = vfs::remove(path);
        // A failed module load cannot leave a linked node pointing into the
        // discarded driver image. In integration boot nothing else owns the
        // node: inability to unlink it is a kernel invariant violation.
        if (removed < 0 && removed != proc::kErrNotFound)
            panic("nvidia: failed to roll back control node");
        return proc::kErrIo;
    }
    return 0;
}

extern "C" int64_t neko_nv_ctl_checks(int64_t fd) {
    vfs::File* file;
    void* context;
    int64_t result = vfs::acquire_current_per_open(fd, &ops, vfs::kRead, file, context);
    if (result < 0) return result;
    // The reference pins the state even if another thread closes/reuses fd.
    auto* s = static_cast<ControlState*>(context);
    uint32_t count = __atomic_load_n(&s->accepted, __ATOMIC_RELAXED);
    vfs::close(file);
    return count;
}
