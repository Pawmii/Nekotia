// Build these definitions with NVIDIA's prototypes, calling conventions and status codes.
#include <nv.h>
#include <os-interface.h>
#include "port.h"
#include "bridge.h"

#ifdef __use_altstack__
#error "Nekotia uses the kernel thread stack for RM calls"
#endif

NV_STATUS NV_API_CALL os_alloc_mem(void **out, NvU64 size)
{
    *out = neko_nv_alloc(size);
    return *out ? NV_OK : NV_ERR_NO_MEMORY;
}
void NV_API_CALL os_free_mem(void *p) { neko_nv_free(p); }
void *NV_API_CALL os_mem_set(void *p, NvU8 value, NvU32 n) { return __builtin_memset(p, value, n); }
void *NV_API_CALL os_mem_copy(void *dst, const void *src, NvU32 n) { return __builtin_memcpy(dst, src, n); }
NvS32 NV_API_CALL os_mem_cmp(const NvU8 *a, const NvU8 *b, NvU32 n) { return __builtin_memcmp(a, b, n); }

// The current kernel time source is a 1 kHz LAPIC tick on the boot CPU.
NvU64 NV_API_CALL os_get_monotonic_time_ns(void) { return neko_nv_time_ns(); }
NvU64 NV_API_CALL os_get_monotonic_time_ns_hr(void) { return neko_nv_time_ns(); }
NvU64 NV_API_CALL os_get_monotonic_tick_resolution_ns(void) { return 1000000; }
NV_STATUS NV_API_CALL os_get_current_thread(NvU64 *out)
{
    *out = neko_nv_thread();
    return NV_OK;
}

NV_STATUS NV_API_CALL os_alloc_spinlock(void **lock)
{
    *lock = neko_nv_create_spin();
    return *lock ? NV_OK : NV_ERR_NO_MEMORY;
}
void NV_API_CALL os_free_spinlock(void *lock) { neko_nv_free(lock); }
NvU64 NV_API_CALL os_acquire_spinlock(void *lock) { return neko_nv_lock_spin(lock); }
void NV_API_CALL os_release_spinlock(void *lock, NvU64 flags) { neko_nv_unlock_spin(lock); }

NV_STATUS NV_API_CALL os_alloc_mutex(void **mutex)
{
    *mutex = neko_nv_create_mutex();
    return *mutex ? NV_OK : NV_ERR_NO_MEMORY;
}
void NV_API_CALL os_free_mutex(void *mutex) { neko_nv_free(mutex); }
NV_STATUS NV_API_CALL os_acquire_mutex(void *mutex)
{
    if (!neko_nv_can_sleep()) return NV_ERR_INVALID_REQUEST;
    neko_nv_lock_mutex(mutex, 1);
    return NV_OK;
}
NV_STATUS NV_API_CALL os_cond_acquire_mutex(void *mutex)
{
    if (!neko_nv_can_sleep()) return NV_ERR_INVALID_REQUEST;
    return neko_nv_lock_mutex(mutex, 0) ? NV_OK : NV_ERR_TIMEOUT_RETRY;
}
void NV_API_CALL os_release_mutex(void *mutex) { neko_nv_unlock_mutex(mutex); }

void *NV_API_CALL os_alloc_semaphore(NvU32 count) { return neko_nv_create_sem(count); }
void NV_API_CALL os_free_semaphore(void *sem) { neko_nv_free(sem); }
NvBool NV_API_CALL os_semaphore_may_sleep(void) { return neko_nv_can_sleep(); }
NV_STATUS NV_API_CALL os_acquire_semaphore(void *sem)
{
    if (!neko_nv_can_sleep()) return NV_ERR_INVALID_REQUEST;
    neko_nv_wait_sem(sem, 1);
    return NV_OK;
}
NV_STATUS NV_API_CALL os_cond_acquire_semaphore(void *sem)
{
    return neko_nv_wait_sem(sem, 0) ? NV_OK : NV_ERR_TIMEOUT_RETRY;
}
NV_STATUS NV_API_CALL os_release_semaphore(void *sem)
{
    neko_nv_signal_sem(sem);
    return NV_OK;
}

void NV_API_CALL out_string(const char *message) { neko_nv_log(message); }
void NV_API_CALL os_dbg_breakpoint(void) { neko_nv_log("[nvidia] NVPort debug breakpoint\n"); }

static nv_state_t control;
nv_state_t *NV_API_CALL nv_get_ctl_state(void) { return &control; }

int neko_nv_port_start(void)
{
    if (portIsInitialized() || portInitialize() != NV_OK) return 0;
    control.flags = NV_FLAG_CONTROL;
    if (!rm_init_event_locks(NULL, &control)) {
        portShutdown();
        return 0;
    }
    return 1;
}

void neko_nv_port_stop(void)
{
    rm_destroy_event_locks(NULL, &control);
    control.event_spinlock = NULL;
    portShutdown();
}

// Run in a thread, outside of interrupt context. Use the actual NVPort APIs,
// including their allocator callbacks and the control device's RM event lock.
int neko_nv_port_check(void)
{
    if (!portIsInitialized() || !os_semaphore_may_sleep() || !control.event_spinlock)
        return 0;
    PORT_MEM_ALLOCATOR *alloc = portMemAllocatorGetGlobalNonPaged();
    PORT_MUTEX *mutex = portSyncMutexCreate(alloc);
    PORT_SEMAPHORE *sem = portSyncSemaphoreCreate(alloc, 0);
    NvU8 *p = portMemAllocNonPaged(64);
    NvU8 copy[64];
    int ok = 0;
    if (!mutex || !sem || !p) goto done;
    portMemSet(p, 0x5a, sizeof(copy));
    if (!portMemCopy(copy, sizeof(copy), p, sizeof(copy)) || copy[63] != 0x5a ||
        portMemCmp(p, copy, sizeof(copy))) goto done;
    portSyncSpinlockAcquire(control.event_spinlock);
    int irq_disabled = !os_semaphore_may_sleep();
    portSyncSpinlockRelease(control.event_spinlock);
    if (!irq_disabled || !os_semaphore_may_sleep()) goto done;
    portSyncMutexAcquire(mutex);
    ok = !portSyncMutexAcquireConditional(mutex);
    portSyncMutexRelease(mutex);
    if (!ok || !portSyncMutexAcquireConditional(mutex)) { ok = 0; goto done; }
    portSyncMutexRelease(mutex);
    portSyncSemaphoreRelease(sem);
    portSyncSemaphoreAcquire(sem);
    ok = !portSyncSemaphoreAcquireConditional(sem) &&
         portThreadGetCurrentThreadId() == neko_nv_thread() &&
         portTimeGetUptimeResolution() == 1000000;
done:
    if (p) portMemFree(p);
    if (sem) portSyncSemaphoreDestroy(sem);
    if (mutex) portSyncMutexDestroy(mutex);
    return ok;
}
