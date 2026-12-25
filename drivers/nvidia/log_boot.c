// The pinned coreInitializeRm calls NVLOG_INIT(NULL) then DBG_INIT(). Use
// their real implementations, but check alloc failures before publication.
#include "core/core.h"
#include "core/printf.h"
#include "core/system.h"
#include "nvlog/nvlog.h"
#include "tls/tls.h"
#include <nv.h>
#include <osapi.h>
#include <os-interface.h>
#include "bridge.h"
#include "log.h"
#include "native_init_patch.h"

// The pinned native nvlog_printf.c derivative retains the real formatter.
// Only these two entry names change so the early wrapper sanitizes inputs.
extern void neko_nv_vendor_dbg_printf(const char *, int, const char *, int, const char *, ...);
// Actual pinned private vendor lock, made observable only inside our module
// from the generated native object. Never assign to it or expose its address.
extern PORT_SPINLOCK *neko_nv_vendor_debug_lock;
#if !NV_PRINTF_STRINGS_ALLOWED
#error "native RM lifecycle requires the actual vendor debug lock"
#endif

static NvBool log_started;
static PORT_SPINLOCK *record_lock;
static PORT_MUTEX *check_lock;
struct CrashRecord { void *data; NvU32 size; };
static struct CrashRecord records[NVLOG_MAX_BUFFERS];
static NvU32 record_count;
static NvBool record_fault;

// Track real OCA buffer lifetimes even though Nekotia has no NVIDIA crash-dump
// integration. The diagnostic checks that registration mirrors allocation.
void NV_API_CALL os_add_record_for_crashLog(void *buffer, NvU32 size)
{
    if (!record_lock || !buffer || !size) { record_fault = NV_TRUE; return; }
    portSyncSpinlockAcquire(record_lock);
    NvU32 free_slot = NVLOG_MAX_BUFFERS;
    for (NvU32 i = 0; i < NVLOG_MAX_BUFFERS; ++i)
    {
        if (records[i].data == buffer) { record_fault = NV_TRUE; goto out; }
        if (!records[i].data && free_slot == NVLOG_MAX_BUFFERS) free_slot = i;
    }
    if (free_slot == NVLOG_MAX_BUFFERS) record_fault = NV_TRUE;
    else
    {
        records[free_slot].data = buffer;
        records[free_slot].size = size;
        ++record_count;
    }
out:
    portSyncSpinlockRelease(record_lock);
}
void NV_API_CALL os_delete_record_for_crashLog(void *buffer)
{
    if (!record_lock || !buffer) { record_fault = NV_TRUE; return; }
    portSyncSpinlockAcquire(record_lock);
    for (NvU32 i = 0; i < NVLOG_MAX_BUFFERS; ++i)
        if (records[i].data == buffer)
        {
            records[i].data = NULL;
            records[i].size = 0;
            --record_count;
            portSyncSpinlockRelease(record_lock);
            return;
        }
    record_fault = NV_TRUE;
    portSyncSpinlockRelease(record_lock);
}

// The vendor logger intentionally suppresses output before OBJSYS exists.
// Attribute early release-level errors and preserve formatting rather than
// printing templates or creating a fake system object to enable the logger.
void nvDbg_vPrintf(const char *file, int line, const char *function, int level,
                   const char *fmt, va_list args)
{
    if (!SYS_GET_INSTANCE() && level < LEVEL_ERROR) return;
    char message[896];
    if (neko_nv_public_vsnprintf(message, sizeof(message), fmt, args) < 0)
    {
        neko_nv_log("[nvidia] unsupported RM diagnostic format (pointer extensions suppressed)\n");
        return;
    }
    if (log_started && SYS_GET_INSTANCE())
    {
        // Keep the vendor filtering/coalescing rules, but hand it the already
        // sanitized text instead of unsanitized arguments.
        neko_nv_vendor_dbg_printf(file, line, function, level, "%s", message);
        return;
    }
    char text[1024];
    const char *name = file ? file : "?";
    for (const char *p = name; *p; ++p)
        if (*p == '/') name = p + 1;
    if (os_snprintf(text, sizeof(text), "[nvidia] %s:%d %s: %s", name, line,
                    function ? function : "?", message) >= 0)
        neko_nv_log(text);

}
void nvDbg_Printf(const char *file, int line, const char *function, int level,
                  const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    nvDbg_vPrintf(file, line, function, level, fmt, args);
    va_end(args);
}

void NV_API_CALL os_dbg_init(void)
{
    NvU32 level;
    if (RmReadRegistryDword(NULL, "ResmanDebugLevel", &level) == NV_OK && level != ~0u)
        os_dbg_set_level(level);
}
void neko_nv_log_apply_registry(void) { os_dbg_init(); }

int neko_nv_log_vendor_absent(void)
{
    return !log_started && !nvlogInitCount && !neko_nv_vendor_debug_lock &&
           neko_nv_nvlog_native_idle();
}

int neko_nv_log_resources_live(void)
{
    return record_lock || check_lock || !neko_nv_log_vendor_absent();
}

static int vendor_live(void)
{
    return log_started && nvlogInitCount == 1 && neko_nv_vendor_debug_lock &&
           neko_nv_nvlog_native_ready() && neko_nv_tls_native_ready();
}

int neko_nv_log_sink_check(void)
{
    if (!record_lock || !check_lock || !portIsInitialized() || !os_semaphore_may_sleep())
        return 0;
    portSyncSpinlockAcquire(record_lock);
    int ok = !record_fault;
    portSyncSpinlockRelease(record_lock);
    return ok;
}

int neko_nv_log_vendor_state_check(void)
{
    return neko_nv_log_sink_check() && vendor_live();
}

int neko_nv_log_sink_start(void)
{
    if (neko_nv_log_resources_live() || SYS_GET_INSTANCE() || !portIsInitialized() ||
        !os_semaphore_may_sleep())
        return 0;
    record_fault = NV_FALSE;
    record_count = 0;
    portMemSet(records, 0, sizeof(records));
    record_lock = portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());
    if (!record_lock) return 0;
    check_lock = portSyncMutexCreate(portMemAllocatorGetGlobalNonPaged());
    if (!check_lock)
    {
        portSyncSpinlockDestroy(record_lock);
        record_lock = NULL;
        return 0;
    }
    // Sink alone performs no vendor NvLog or DBG initialization.
    return neko_nv_log_vendor_absent() && neko_nv_log_sink_check();
}

int neko_nv_log_sink_stop(void)
{
    if (!neko_nv_log_sink_check() || SYS_GET_INSTANCE() || !neko_nv_log_vendor_absent())
        return 0;
    portSyncSpinlockAcquire(record_lock);
    int clean = !record_count && !record_fault;
    portSyncSpinlockRelease(record_lock);
    if (!clean) return 0;
    // No vendor lifetime or registered record survives the native sink.
    portSyncMutexDestroy(check_lock);
    check_lock = NULL;
    portSyncSpinlockDestroy(record_lock);
    record_lock = NULL;
    return !neko_nv_log_resources_live();
}

uint32_t neko_nv_log_vendor_start_status(void)
{
    if (!neko_nv_log_sink_check() || SYS_GET_INSTANCE() || !neko_nv_log_vendor_absent())
        return NV_ERR_INVALID_STATE;

    // Native prepublication is serialized. The real version-pinned
    // constructor now checks and owns its exact port/TLS/lock resources;
    // do not fabricate balancing references around a failed allocation.
    NvU32 refs = portAtomicIncrementU32(&nvlogInitCount);
    if (refs != 1)
    {
        portAtomicDecrementU32(&nvlogInitCount);
        NV_ASSERT(refs == 1); // unexpected competing owner, no retained ref
        return NV_ERR_STATE_IN_USE;
    }
    NV_STATUS status = nvlogInit(NULL);
    if (status != NV_OK)
    {
        // The constructor already unwound its actual resources. Retire
        // only the failed first reference reservation, never another owner.
        refs = portAtomicDecrementU32(&nvlogInitCount);
        NV_ASSERT(refs == 0);
        return status; // preserve the genuine vendor failure, not a guessed code
    }
    if (!DBG_INIT())
    {
        // The corrected genuine DBG constructor already unwound its
        // failed port reference. Only NvLog successfully owns resources.
        NVLOG_DESTROY();
        return NV_ERR_GENERIC; // same status as coreInitializeRm's DBG failure
    }
    log_started = NV_TRUE;
    return vendor_live() ? NV_OK : NV_ERR_INVALID_STATE;
}

int neko_nv_log_vendor_start(void)
{
    // Preserve precisely the existing bool acquisition and owner lifecycle.
    return neko_nv_log_vendor_start_status() == NV_OK;
}

static int probe_records_empty(void)
{
    if (!record_lock || !check_lock) return 0;
    portSyncSpinlockAcquire(record_lock);
    int empty = !record_count && !record_fault;
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(records); ++i)
        empty &= !records[i].data && !records[i].size;
    portSyncSpinlockRelease(record_lock);
    return empty;
}

static int probe_logger_retire_ready(void)
{
    if (!neko_nv_probe_prepublication_owner_context() || SYS_GET_INSTANCE() ||
        !neko_nv_log_sink_check() || !vendor_live() || !neko_nv_nvlog_probe_entries_empty())
        return 0;
    // All six actual native owners were separately constructed. Refuse
    // ambiguity instead of consuming a lock twice during destruction.
    const void *locks[] = {record_lock, check_lock, NvLogLogger.mainLock,
        NvLogLogger.buffersLock, NvLogLogger.flushCbsLock, neko_nv_vendor_debug_lock};
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(locks); ++i)
    {
        if (!locks[i]) return 0;
        for (NvU32 j = 0; j < i; ++j)
            if (locks[i] == locks[j]) return 0;
    }
    // No vendor logger lock is held during the actual crash-record check.
    return probe_records_empty() && neko_nv_probe_prepublication_owner_context() &&
           !SYS_GET_INSTANCE() && vendor_live();
}

int neko_nv_log_vendor_stop(void)
{
    // Applicable to both staged ordinary and root-only native owners.
    // The exact surviving TLS reference belongs to the caller's own stage
    // (the external-TLS fixture does not pretend to own the staged DB).
    if (!probe_logger_retire_ready()) return 0;
    // Observe both native TLS maps before releasing this logger's real ref,
    // even in the log-only fixture where it may be the last. The observed
    // count checks the exact decrement; the caller still proves its own
    // expected independent owner and count (not inferred here).
    const NvU32 tls_refs = neko_nv_tls_native_refs();
    if (!neko_nv_tls_probe_entries_empty(tls_refs)) return 0;
    // DBG_INIT is not reference-counted: a single native owner calls the
    // genuine destroy once. NVLOG_DESTROY releases the real NvLog ref.
    DBG_DESTROY();
    NVLOG_DESTROY();
    const int tls_retired = tls_refs == 1 ? neko_nv_tls_native_idle() :
        neko_nv_tls_probe_entries_empty(tls_refs - 1);
    // Do not forget the wrapper's ownership before the actual inverse is
    // verified. The authenticated initializer excludes new log producers.
    if (!neko_nv_probe_prepublication_owner_context() || SYS_GET_INSTANCE() ||
        nvlogInitCount || neko_nv_vendor_debug_lock || !neko_nv_nvlog_native_idle() ||
        !tls_retired || !probe_records_empty())
    {
        neko_nv_log("[nvidia] NvLog lifecycle, debug lock or crash-record mismatch\n");
        return 0;
    }
    log_started = NV_FALSE;
    return neko_nv_log_vendor_absent();
}

int neko_nv_log_vendor_ref_check(void)
{
    if (!neko_nv_log_sink_check() || SYS_GET_INSTANCE() || !vendor_live())
        return 0;
    // Actual pointer identity, checked only inside native prepublication
    // lifecycle. NvLog is refcounted; the debug lock is strictly idempotent
    // init, not a second owned lock or reference. Never expose any address.
    PORT_SPINLOCK *main = NvLogLogger.mainLock, *debug = neko_nv_vendor_debug_lock;
    PORT_MUTEX *buffers = NvLogLogger.buffersLock;
    PORT_RWLOCK *flush = NvLogLogger.flushCbsLock;
    const NvU32 port_refs = neko_nv_port_native_refs();
    NVLOG_INIT(NULL);
    int ok = nvlogInitCount == 2 && NvLogLogger.mainLock == main &&
             NvLogLogger.buffersLock == buffers && NvLogLogger.flushCbsLock == flush &&
             DBG_INIT() && neko_nv_vendor_debug_lock == debug &&
             neko_nv_port_native_refs() == port_refs;
    NVLOG_DESTROY();
    return ok && neko_nv_port_native_refs() == port_refs &&
           vendor_live() && NvLogLogger.mainLock == main &&
           NvLogLogger.buffersLock == buffers && NvLogLogger.flushCbsLock == flush &&
           neko_nv_vendor_debug_lock == debug;
}

int neko_nv_log_start(void)
{
    if (!neko_nv_log_sink_start()) return 0;
    if (neko_nv_log_vendor_start()) return 1;
    (void)neko_nv_log_sink_stop();
    return 0;
}

int neko_nv_log_stop(void)
{
    return neko_nv_log_vendor_stop() && neko_nv_log_sink_stop();
}
static NvU32 record_snapshot(NvBool *fault)
{
    portSyncSpinlockAcquire(record_lock);
    NvU32 n = record_count;
    *fault = record_fault;
    portSyncSpinlockRelease(record_lock);
    return n;
}
static NvU32 free_snapshot(void)
{
    portSyncSpinlockAcquire(NvLogLogger.mainLock);
    NvU32 n = NvLogLogger.totalFree;
    portSyncSpinlockRelease(NvLogLogger.mainLock);
    return n;
}
int neko_nv_log_check(void)
{
    if (!neko_nv_log_sink_check() || !vendor_live())
        return 0;
    // Exercise both the native and the vendor formatter without logging user
    // data, and use the real NvLog ring storage with full locking and OCA.
    portSyncMutexAcquire(check_lock);
    char format[16];
    int ok = os_snprintf(format, sizeof(format), "%04x %lld", 0x2a, -42ll) == 8 &&
             portStringCompare(format, "002a -42", sizeof(format)) == 0;
    ok &= nvDbgSnprintf(format, sizeof(format), "%04x %d", 0x2a, -42) == 8 &&
          portStringCompare(format, "002a -42", sizeof(format)) == 0;
    NvBool fault;
    NvU32 prior = record_snapshot(&fault), prior_free = free_snapshot();
    ok &= !fault;
    NVLOG_BUFFER_HANDLE handle;
    NvU32 flags = DRF_DEF(LOG_BUFFER, _FLAGS, _TYPE, _RING) |
                  DRF_DEF(LOG_BUFFER, _FLAGS, _NONPAGED, _YES) |
                  DRF_DEF(LOG_BUFFER, _FLAGS, _LOCKING, _FULL) |
                  DRF_DEF(LOG_BUFFER, _FLAGS, _OCA, _YES);
    if (nvlogAllocBuffer(64, flags, NvU32_BUILD('n','e','k','o'), &handle) != NV_OK)
    {
        portSyncMutexRelease(check_lock);
        return 0;
    }
    NvU8 payload[] = {0x11, 0x22, 0x33, 0x44};
    NvU8 actual[sizeof(payload)] = {0};
    NvU32 size = sizeof(actual);
    ok &= record_snapshot(&fault) == prior + 1 && !fault && free_snapshot() == prior_free - 1;
    ok &= nvlogWriteToBuffer(handle, payload, sizeof(payload)) == NV_OK;
    ok &= nvlogExtractBufferChunk(handle, 0, &size, actual) == NV_OK &&
          size == sizeof(actual) && portMemCmp(payload, actual, sizeof(actual)) == 0;
    nvlogDeallocBuffer(handle, NV_TRUE);
    ok &= record_snapshot(&fault) == prior && !fault && free_snapshot() == prior_free;
    portSyncMutexRelease(check_lock);
    return ok;
}
