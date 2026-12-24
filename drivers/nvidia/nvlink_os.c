// Native host services for the portable NVIDIA NVLink library. They satisfy
// the host-side prerequisites; no physical NVLink device, BAR, fabric
// management endpoint or userspace capability is created by this adapter.
#include <nv.h>
#include <nvlink.h>
#include <nvlink_os.h>
#include <nvlink_export.h>
#include <os-interface.h>
#include <core/printf.h>

#include "bridge.h"
#include "port.h"
#include "nvlink_os_bridge.h"

void rcdbRmAssert(NvU32 line, NvU64 ip);

void *nvlink_malloc(NvLength size)
{
    // Upstream Linux uses kmalloc(size, GFP_KERNEL), not atomic allocation.
    if (!neko_nv_can_sleep()) return NULL;
    return neko_nv_alloc(size);
}
void nvlink_free(void *p) { neko_nv_free(p); }
void *nvlink_memset(void *dst, int c, NvLength n) { return __builtin_memset(dst, c, n); }
void *nvlink_memcpy(void *dst, const void *src, NvLength n) { return __builtin_memcpy(dst, src, n); }
int nvlink_memcmp(const void *a, const void *b, NvLength n) { return __builtin_memcmp(a, b, n); }

void nvlink_print(const char *file, int line, const char *fn, int level, const char *fmt, ...)
{
    // The vendor NVLink log levels have the same 0..4 scale as RM logs.
    if (level < NVLINK_DBG_LEVEL_INFO || level > NVLINK_DBG_LEVEL_ERRORS)
        level = NVLINK_DBG_LEVEL_INFO;
    va_list args;
    va_start(args, fmt);
    nvDbg_vPrintf(file, line, fn, level, fmt, args);
    va_end(args);
}

void nvlink_assert(int condition)
{
    if (condition) return;
    // Match the Linux driver's warning behavior for ordinary assertions,
    // and record the failure in the early RM assertion latch. This callback
    // has no source line parameter; do not misreport the caller's line.
    neko_nv_log("[nvidia] NVLink assertion failed\n");
    rcdbRmAssert(0, (NvU64)(uintptr_t)__builtin_return_address(0));
}

static __attribute__((noreturn)) void lock_violation(const char *message)
{
    // The upstream acquire/release signatures are void. Returning from a
    // rejected acquire would permit unsynchronized access to the library.
    neko_nv_log(message);
    nvlink_assert(0);
    __builtin_trap();
}

// The Linux adapter uses a binary semaphore with down/up, not a spinlock.
// Keep these sleeping/IRQ-safe-release semantics and record the acquiring
// thread for the owner query. The queue owner must quiesce before free.
typedef struct {
    void *sem;
    NvU64 owner;
    NvU32 waiters;
} NvlinkHostLock;

void *nvlink_allocLock(void)
{
    NvlinkHostLock *lock = nvlink_malloc(sizeof(*lock));
    if (!lock) return NULL;
    nvlink_memset(lock, 0, sizeof(*lock));
    lock->sem = neko_nv_create_sem(1);
    if (!lock->sem) {
        nvlink_free(lock);
        return NULL;
    }
    return lock;
}

void nvlink_acquireLock(void *p)
{
    NvlinkHostLock *lock = p;
    NvU64 me = neko_nv_thread();
    if (!lock || !neko_nv_can_sleep() || !me)
        lock_violation("[nvidia] NVLink lock acquire requires a thread\n");
    if (__atomic_load_n(&lock->owner, __ATOMIC_ACQUIRE) == me)
        lock_violation("[nvidia] NVLink recursive lock acquire\n");
    __atomic_add_fetch(&lock->waiters, 1, __ATOMIC_ACQ_REL);
    if (!neko_nv_wait_sem(lock->sem, 1) ||
        __atomic_exchange_n(&lock->owner, me, __ATOMIC_ACQ_REL))
        lock_violation("[nvidia] NVLink semaphore ownership invariant failed\n");
    __atomic_sub_fetch(&lock->waiters, 1, __ATOMIC_RELEASE);
}

NvBool nvlink_isLockOwner(void *p)
{
    NvlinkHostLock *lock = p;
    NvU64 me = neko_nv_thread();
    return lock && me && __atomic_load_n(&lock->owner, __ATOMIC_ACQUIRE) == me;
}

void nvlink_releaseLock(void *p)
{
    NvlinkHostLock *lock = p;
    // As with Linux up(), release does not require the acquiring thread or
    // a sleepable context. Double release would break binary exclusion.
    if (!lock || !__atomic_exchange_n(&lock->owner, 0, __ATOMIC_ACQ_REL))
        lock_violation("[nvidia] NVLink unmatched lock release\n");
    neko_nv_signal_sem(lock->sem);
}

void nvlink_freeLock(void *p)
{
    NvlinkHostLock *lock = p;
    if (!lock) return;
    if (__atomic_load_n(&lock->owner, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&lock->waiters, __ATOMIC_ACQUIRE))
        lock_violation("[nvidia] NVLink freeing an in-use lock\n");
    neko_nv_free(lock->sem);
    nvlink_free(lock);
}

void nvlink_sleep(unsigned int ms)
{
    // The existing RM OS delay sleeps against a monotonic deadline, or
    // performs a calibrated *bounded* stall in atomic context (<=20ms).
    // Never silently bypass a delay or convert rejected IRQ sleeps to success.
    if (os_delay(ms) != NV_OK) {
        neko_nv_log("[nvidia] NVLink requested delay could not complete\n");
        nvlink_assert(0);
    }
}

static int check_host(void)
{
    NvU8 *memory = nvlink_malloc(64);
    if (!memory) return 0;
    NvU8 copy[64];
    nvlink_memset(memory, 0xa5, 64);
    nvlink_memcpy(copy, memory, sizeof(copy));
    int ok = !nvlink_memcmp(memory, copy, sizeof(copy));
    for (unsigned i = 0; i < sizeof(copy); ++i) ok &= copy[i] == 0xa5;
    nvlink_free(memory);

    // An impossible allocation must be rejected before overflow/alignment.
    memory = nvlink_malloc((NvLength)~(NvLength)0);
    if (memory) {
        nvlink_free(memory);
        ok = 0;
    }
    void *lock = nvlink_allocLock();
    if (!lock) return 0;
    ok &= !nvlink_isLockOwner(lock);
    nvlink_acquireLock(lock);
    ok &= nvlink_isLockOwner(lock);
    nvlink_releaseLock(lock);
    ok &= !nvlink_isLockOwner(lock);
    nvlink_freeLock(lock);

    NvU64 before = neko_nv_time_ns();
    nvlink_sleep(1);
    ok &= neko_nv_time_ns() - before >= 1000000;
    nvlink_assert(1);
    return ok;
}

static int check_empty_library(void)
{
    // NVLink core initialized == driver supported in the upstream GPU
    // check. Do not leave this state alive even on a successful exercise.
    if (nvlink_lib_initialize() != NVL_SUCCESS)
        return 0;
    int empty = nvlink_lib_is_device_list_empty();
    int ok = empty && nvlink_lib_is_initialized() &&
             !nvlink_lib_is_registerd_device_with_reduced_config();
    const NvU32 kinds[] = { NVLINK_DEVICE_TYPE_EBRIDGE, NVLINK_DEVICE_TYPE_IBMNPU,
        NVLINK_DEVICE_TYPE_GPU, NVLINK_DEVICE_TYPE_NVSWITCH, NVLINK_DEVICE_TYPE_TEGRASHIM };
    for (unsigned i = 0; i < NV_ARRAY_ELEMENTS(kinds); ++i) {
        NvU32 count = ~0u;
        ok &= nvlink_lib_return_device_count_by_type(kinds[i], &count) == NVL_SUCCESS && count == 0;
    }

    // The library unload contract requires every device to be unregistered.
    // Never force deletion of unexpected device records to make a test pass.
    if (!empty || nvlink_lib_unload() != NVL_SUCCESS)
        return 0;
    return ok && !nvlink_lib_is_initialized();
}

int neko_nv_nvlink_check(void)
{
    if (!neko_nv_can_sleep() || nvlink_lib_is_initialized() || !check_host())
        return 0;
    // Repeat to exercise top-lock allocation, release and teardown; stale
    // list or lock state would make the second real initialization fail.
    return check_empty_library() && check_empty_library();
}
