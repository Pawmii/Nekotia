// Build these definitions with NVIDIA's prototypes, calling conventions and status codes.
#include <nv.h>
#include <os-interface.h>
#include "core/system.h"
#include "core/thread_state.h"
#include "log.h"
#include "port.h"
#include "bridge.h"
#include "adapter_state.h"
#include "gpu_lock_boot.h"
#include "registry_boot.h"
#include "rmapi_lock_boot.h"
#include "rmapi_cache_os.h"
#include "server_boot.h"
#include "oplog_boot.h"
#include "sys_export_cache_boot.h"
#include "sys_child_boot.h"
#include "gpumgr_child_boot.h"
#include "fabric_child_boot.h"
#include "rm_file_private.h"
#include "file_state.h"
#include "native_init_patch.h"
#include "pages.h"
#include "user_pages_os.h"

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

void *NV_API_CALL os_alloc_rwlock(void) { return neko_nv_create_rwlock(); }
void NV_API_CALL os_free_rwlock(void *p) { neko_nv_free(p); }

static NV_STATUS rw_acquire(void *p, int write, int wait)
{
    if (!p) return NV_ERR_INVALID_POINTER;
    if (wait && !neko_nv_can_sleep()) return NV_ERR_INVALID_REQUEST;
    return neko_nv_lock_rw(p, write, wait) ? NV_OK : NV_ERR_TIMEOUT_RETRY;
}
NV_STATUS NV_API_CALL os_acquire_rwlock_read(void *p) { return rw_acquire(p, 0, 1); }
NV_STATUS NV_API_CALL os_acquire_rwlock_write(void *p) { return rw_acquire(p, 1, 1); }
NV_STATUS NV_API_CALL os_cond_acquire_rwlock_read(void *p) { return rw_acquire(p, 0, 0); }
NV_STATUS NV_API_CALL os_cond_acquire_rwlock_write(void *p) { return rw_acquire(p, 1, 0); }
void NV_API_CALL os_release_rwlock_read(void *p) { neko_nv_unlock_rw(p, 0); }
void NV_API_CALL os_release_rwlock_write(void *p) { neko_nv_unlock_rw(p, 1); }

NV_STATUS NV_API_CALL os_alloc_wait_queue(os_wait_queue **q)
{
    if (!q) return NV_ERR_INVALID_POINTER;
    *q = neko_nv_create_completion();
    return *q ? NV_OK : NV_ERR_NO_MEMORY;
}
void NV_API_CALL os_free_wait_queue(os_wait_queue *q) { neko_nv_free(q); }
void NV_API_CALL os_wake_up(os_wait_queue *q) { neko_nv_complete(q); }
void NV_API_CALL os_wait_uninterruptible(os_wait_queue *q) { neko_nv_wait_completion(q, 0); }
void NV_API_CALL os_wait_interruptible(os_wait_queue *q) { neko_nv_wait_completion(q, 1); }

NV_STATUS NV_API_CALL os_delay_us(NvU32 us)
{
    // Nekotia currently does not distinguish hard IRQ from other IF-clear
    // contexts. Enforce upstream's IRQ bound conservatively for both.
    if (!neko_nv_can_sleep() && us > NV_MAX_ISR_DELAY_US) return NV_ERR_GENERIC;
    return neko_nv_delay_us(us) ? NV_OK : NV_ERR_INVALID_STATE;
}
NV_STATUS NV_API_CALL os_delay(NvU32 ms)
{
    if (!neko_nv_can_sleep() && ms > NV_MAX_ISR_DELAY_MS) return NV_ERR_GENERIC;
    return neko_nv_delay_ms(ms) ? NV_OK : NV_ERR_GENERIC;
}
NV_STATUS NV_API_CALL os_schedule(void)
{
    if (!neko_nv_can_sleep()) return NV_ERR_ILLEGAL_ACTION;
    neko_nv_schedule();
    return NV_OK;
}
NV_STATUS NV_API_CALL os_get_system_time(NvU32 *seconds, NvU32 *useconds)
{
    uint64_t ms;
    if (!seconds || !useconds) return NV_ERR_INVALID_POINTER;
    *seconds = *useconds = 0; // NVPort time getters don't inspect the status
    if (!neko_nv_realtime_ms(&ms) || ms / 1000 > 0xffffffffu) return NV_ERR_NOT_SUPPORTED;
    *seconds = ms / 1000;
    *useconds = (ms % 1000) * 1000;
    return NV_OK;
}

NvU32 NV_API_CALL os_get_cpu_count(void) { return neko_nv_cpu_count(); }
NvU32 NV_API_CALL os_get_cpu_number(void) { return neko_nv_cpu_number(); }
NvU64 NV_API_CALL os_get_cpu_frequency(void) { return neko_nv_cpu_frequency(); }
NvBool NV_API_CALL os_is_efi_enabled(void)
{
    // Report only known EFI boot provenance. BIOS, other, or unknown do not
    // justify enabling EFI-specific paths; the raw provenance ioctl preserves
    // the distinction between BIOS and unknown.
    NvU32 boot = neko_nv_firmware_boot();
    return boot == 1 || boot == 2;
}

NV_STATUS NV_API_CALL os_memcpy_from_user(void *dst, const void *src, NvU32 n)
{
    if (!n) return NV_OK;
    if (!neko_nv_can_sleep()) return NV_ERR_INVALID_REQUEST;
    return neko_nv_copy_from_user(dst, src, n) ? NV_OK : NV_ERR_INVALID_ADDRESS;
}
NV_STATUS NV_API_CALL os_memcpy_to_user(void *dst, const void *src, NvU32 n)
{
    if (!n) return NV_OK;
    if (!neko_nv_can_sleep()) return NV_ERR_INVALID_REQUEST;
    return neko_nv_copy_to_user(dst, src, n) ? NV_OK : NV_ERR_INVALID_ADDRESS;
}

int neko_nv_user_copy_check(void *user_cell)
{
    NvU32 value = 0;
    if (os_memcpy_from_user(&value, user_cell, sizeof(value)) != NV_OK ||
        value != 0x6e76636fU) return 0;
    const NvU32 reply = 0x6e76706fU;
    return os_memcpy_to_user(user_cell, &reply, sizeof(reply)) == NV_OK;
}

static int check_platform(void)
{
    NvU32 boot = neko_nv_firmware_boot();
    NvBool efi = boot == 1 || boot == 2;
    NvU32 cpu_count = os_get_cpu_count();
    NvU32 value = 0x12345678u;
    // Current CPU is not pinned after os_get_cpu_number; check only against
    // possible CPU count, not equality with a second snapshot.
    if (!cpu_count || os_get_cpu_number() >= cpu_count ||
        !os_get_cpu_frequency() || os_is_efi_enabled() != efi) return 0;
    if (os_memcpy_from_user(&value, NULL, sizeof(value)) != NV_ERR_INVALID_ADDRESS ||
        os_memcpy_from_user(&value, &value, sizeof(value)) != NV_ERR_INVALID_ADDRESS ||
        os_memcpy_to_user(&value, &value, sizeof(value)) != NV_ERR_INVALID_ADDRESS ||
        value != 0x12345678u) return 0;
    return os_memcpy_from_user(NULL, NULL, 0) == NV_OK &&
           os_memcpy_to_user(NULL, NULL, 0) == NV_OK;
}

void NV_API_CALL out_string(const char *message) { neko_nv_log(message); }
void NV_API_CALL os_dbg_breakpoint(void) { neko_nv_log("[nvidia] NVPort debug breakpoint\n"); }

static nv_state_t control;
static NvBool base_owned, control_owned;
extern THREAD_STATE_DB threadStateDatabase;
nv_state_t *NV_API_CALL nv_get_ctl_state(void) { return &control; }

int neko_nv_control_events_absent(void)
{
    return !control_owned && !control.event_spinlock && !(control.flags & NV_FLAG_CONTROL);
}

static int native_base_dependents(void)
{
    // Actual known owners must have retired before dropping the base
    // reference. The loader additionally orders registry/HAL/temporary
    // files and real vendor lifecycle; this does not claim global RM exists.
    return !neko_nv_control_events_absent() || nvidia_caps_root ||
           neko_nv_log_resources_live() || !neko_nv_thread_native_idle() ||
           !neko_nv_tls_native_idle() ||
           !neko_nv_gpu_lock_boot_clean() || !neko_nv_registry_boot_clean() ||
           !neko_nv_rmapi_lock_boot_clean() || !neko_nv_rmapi_cache_boot_clean() ||
           !neko_nv_server_boot_clean() || !neko_nv_oplog_boot_clean() ||
           !neko_nv_sys_export_cache_boot_clean() || !neko_nv_sys_child_boot_clean() ||
           !neko_nv_gpumgr_child_boot_clean() || !neko_nv_fabric_child_boot_clean() ||
           !neko_nv_empty_file_idle() || !neko_nv_control_file_idle() ||
           !neko_nv_pages_idle() || !neko_nv_user_pages_idle() ||
           !neko_nv_adapter_boot_clean() || SYS_GET_INSTANCE();
}

int neko_nv_port_base_idle(void)
{
    return !base_owned && !portIsInitialized() && neko_nv_port_native_refs() == 0 &&
           !native_base_dependents();
}

int neko_nv_port_base_start(void)
{
    if (!neko_nv_can_sleep() || !neko_nv_port_base_idle()) return 0;
    if (portInitialize() != NV_OK) return 0;
    base_owned = NV_TRUE;
    return portIsInitialized();
}

int neko_nv_port_base_check(void)
{
    return base_owned && portIsInitialized();
}

int neko_nv_port_base_stop(void)
{
    if (!neko_nv_can_sleep() || !neko_nv_port_base_check() ||
        neko_nv_port_native_refs() != 1 || native_base_dependents())
        return 0;
    // Release our actual one reference, not someone's nested vendor
    // reference. An unexpected remaining reference is a failed lifecycle,
    // not permission to loop portShutdown or fake a cold start.
    portShutdown();
    base_owned = NV_FALSE;
    return neko_nv_port_base_idle();
}

int neko_nv_port_base_ref_check(void)
{
    if (!neko_nv_can_sleep() || !neko_nv_port_base_check() || SYS_GET_INSTANCE() ||
        neko_nv_port_native_refs() != 1)
        return 0;
    // Take and release one genuine additional ref. Verify the actual
    // private NVPort count, not just the nonzero initialized Boolean.
    if (portInitialize() != NV_OK) return 0;
    int ok = portIsInitialized() && neko_nv_port_native_refs() == 2;
    portShutdown(); // release only the genuine additional reference
    return ok && neko_nv_port_base_check() && neko_nv_port_native_refs() == 1;
}

int neko_nv_control_events_start(void)
{
    if (!neko_nv_can_sleep() || !neko_nv_port_base_check() ||
        !neko_nv_control_events_absent())
        return 0;
    control.flags |= NV_FLAG_CONTROL;
    if (!rm_init_event_locks(NULL, &control)) {
        control.flags &= ~NV_FLAG_CONTROL;
        return 0;
    }
    if (!control.event_spinlock) return 0;
    control_owned = NV_TRUE;
    return 1;
}

int neko_nv_control_events_stop(void)
{
    if (!neko_nv_can_sleep() || !neko_nv_port_base_check() ||
        !control_owned || !control.event_spinlock || !(control.flags & NV_FLAG_CONTROL))
        return 0;
    // Vendor destroy releases the actual lock but does not clear its field.
    // Exactly this native owner clears the stale pointer after real destroy.
    rm_destroy_event_locks(NULL, &control);
    control.event_spinlock = NULL;
    control.flags &= ~NV_FLAG_CONTROL;
    control_owned = NV_FALSE;
    return neko_nv_control_events_absent() && neko_nv_port_base_check();
}

int neko_nv_control_events_check(void)
{
    if (!neko_nv_can_sleep() || !neko_nv_port_base_check() ||
        !control_owned || !control.event_spinlock || !(control.flags & NV_FLAG_CONTROL))
        return 0;
    portSyncSpinlockAcquire(control.event_spinlock);
    int held = !os_semaphore_may_sleep();
    portSyncSpinlockRelease(control.event_spinlock);
    return held && os_semaphore_may_sleep();
}

int neko_nv_port_start(void)
{
    if (!neko_nv_port_base_start()) return 0;
    if (neko_nv_control_events_start()) return 1;
    (void)neko_nv_port_base_stop();
    return 0;
}

void neko_nv_port_stop(void)
{
    if (!neko_nv_control_events_stop() || !neko_nv_port_base_stop())
        neko_nv_log("[nvidia] control/NVPort base lifecycle mismatch\n");
}

static int check_sync_time(PORT_MEM_ALLOCATOR *alloc)
{
    PORT_RWLOCK *rw = portSyncRwLockCreate(alloc);
    os_wait_queue *q = NULL;
    int ok = 0;
    NvU32 sec = 0, us = 0;
    if (!rw || os_alloc_wait_queue(&q) != NV_OK) goto out;

    portSyncRwLockAcquireRead(rw);
    int two_readers = portSyncRwLockAcquireReadConditional(rw);
    int illegal_writer = portSyncRwLockAcquireWriteConditional(rw);
    if (illegal_writer) portSyncRwLockReleaseWrite(rw);
    if (two_readers) portSyncRwLockReleaseRead(rw);
    portSyncRwLockReleaseRead(rw);
    if (!two_readers || illegal_writer) goto out;

    portSyncRwLockAcquireWrite(rw);
    int illegal_reader = portSyncRwLockAcquireReadConditional(rw);
    if (illegal_reader) portSyncRwLockReleaseRead(rw);
    portSyncRwLockReleaseWrite(rw);
    if (illegal_reader) goto out;

    // Verify sticky completion, including wait-after-wake and repeated wake.
    os_wake_up(q);
    os_wait_interruptible(q);
    os_wait_uninterruptible(q);
    os_wake_up(q);
    portSyncSpinlockAcquire(control.event_spinlock);
    int atomic_ok = os_schedule() == NV_ERR_ILLEGAL_ACTION &&
                    os_delay_us(NV_MAX_ISR_DELAY_US + 1) == NV_ERR_GENERIC &&
                    os_delay(NV_MAX_ISR_DELAY_MS + 1) == NV_ERR_GENERIC &&
                    os_delay_us(10) == NV_OK &&
                    portSyncRwLockAcquireWriteConditional(rw);
    if (atomic_ok) portSyncRwLockReleaseWrite(rw);
    portSyncSpinlockRelease(control.event_spinlock);
    if (!atomic_ok || os_acquire_rwlock_read(NULL) != NV_ERR_INVALID_POINTER) goto out;

    NvU64 before = os_get_monotonic_time_ns();
    if (os_delay(2) != NV_OK || os_get_monotonic_time_ns() - before < 2000000 ||
        os_schedule() != NV_OK || os_get_system_time(NULL, &us) != NV_ERR_INVALID_POINTER) goto out;
    NV_STATUS clock_status = os_get_system_time(&sec, &us);
    // An actual RTC supplies wall time. A machine with none must return an
    // explicit unavailable result with initialized outputs, never uptime.
    if (clock_status == NV_OK ? (!sec || us >= 1000000 || !portTimeGetSeconds()) :
        (clock_status != NV_ERR_NOT_SUPPORTED || sec || us)) goto out;
    ok = neko_nv_contention_check();
out:
    if (q) os_free_wait_queue(q);
    if (rw) portSyncRwLockDestroy(rw);
    return ok;
}

// Run in a thread, outside of interrupt context. Use the actual NVPort APIs,
// including their allocator callbacks and the control device's RM event lock.
int neko_nv_port_check(void)
{
    if (!neko_nv_control_events_check())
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
         portTimeGetUptimeResolution() == 1000000 && check_sync_time(alloc) &&
         check_platform() && neko_nv_work_check();
done:
    if (p) portMemFree(p);
    if (sem) portSyncSemaphoreDestroy(sem);
    if (mutex) portSyncMutexDestroy(mutex);
    return ok;
}
