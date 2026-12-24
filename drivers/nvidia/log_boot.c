// The pinned coreInitializeRm calls NVLOG_INIT(NULL) then DBG_INIT(). Use
// their real implementations, but check alloc failures before publication.
#define nvDbg_Printf neko_nv_vendor_dbg_printf
#define nvDbg_vPrintf neko_nv_vendor_dbg_vprintf
#include "src/kernel/diagnostics/nvlog_printf.c"
#undef nvDbg_Printf
#undef nvDbg_vPrintf
#include "nvlog/nvlog.h"
#include "tls/tls.h"
#include <nv.h>
#include <osapi.h>
#include <os-interface.h>
#include "bridge.h"
#include "log.h"

static NvBool log_started;
static PORT_SPINLOCK *record_lock;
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
    if (log_started && SYS_GET_INSTANCE())
    {
        neko_nv_vendor_dbg_vprintf(file, line, function, level, fmt, args);
        return;
    }
    if (level < LEVEL_ERROR) return;
    char text[1024];
    const char *name = file ? file : "?";
    for (const char *p = name; *p; ++p)
        if (*p == '/') name = p + 1;
    int n = os_snprintf(text, sizeof(text), "[nvidia] %s:%d %s: ", name, line,
                       function ? function : "?");
    if (n >= 0 && n < (int)sizeof(text) &&
        os_vsnprintf(text + n, sizeof(text) - n, fmt, args) >= 0)
        neko_nv_log(text);
    else
        neko_nv_log("[nvidia] unsupported early RM diagnostic format\n");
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

int neko_nv_log_start(void)
{
    if (log_started || !portIsInitialized() || nvlogInitCount || record_lock)
        return 0;
    record_fault = NV_FALSE;
    record_count = 0;
    portMemSet(records, 0, sizeof(records));
    record_lock = portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());
    if (!record_lock) return 0;

    // NVLOG_INIT increments this refcount and discards nvlogInit's result.
    // Match that ownership while propagating allocation errors. Thread-state
    // bootstrap already holds a verified TLS reference, so nested init is safe.
    portAtomicIncrementU32(&nvlogInitCount);
    NV_STATUS status = nvlogInit(NULL);
    if (status != NV_OK)
    {
        // Pinned nvlogInit returns before taking its TLS reference on each
        // allocation failure; nvlogDestroy unconditionally releases one.
        // Take the matching reference so genuine destroy can unwind the locks.
        tlsInitialize();
        NVLOG_DESTROY();
        goto failed;
    }
    if (!DBG_INIT())
    {
        // The pinned DBG_INIT takes a port reference before allocating its
        // spinlock; DBG_DESTROY cannot undo that reference when the lock is null.
        portShutdown();
        NVLOG_DESTROY();
        goto failed;
    }
    log_started = NV_TRUE;
    return 1;
failed:
    portSyncSpinlockDestroy(record_lock);
    record_lock = NULL;
    return 0;
}
int neko_nv_log_stop(void)
{
    if (!log_started) return 0;
    DBG_DESTROY();
    NVLOG_DESTROY();
    log_started = NV_FALSE;
    int ok = !record_count && !record_fault && !nvlogInitCount &&
             !NvLogLogger.mainLock && !NvLogLogger.buffersLock && !NvLogLogger.flushCbsLock && !_nv_dbg_lock;
    if (!ok)
        neko_nv_log("[nvidia] NvLog lifecycle or crash-record mismatch\n");
    portSyncSpinlockDestroy(record_lock);
    record_lock = NULL;
    return ok;
}
int neko_nv_log_check(void)
{
    if (!log_started || !record_lock || record_fault || !NvLogLogger.mainLock ||
        !NvLogLogger.buffersLock || !NvLogLogger.flushCbsLock || nvlogInitCount != 1)
        return 0;
    // Exercise both the native and the vendor formatter without logging user
    // data, and use the real NvLog ring storage with full locking and OCA.
    char format[16];
    int ok = os_snprintf(format, sizeof(format), "%04x %lld", 0x2a, -42ll) == 8 &&
             portStringCompare(format, "002a -42", sizeof(format)) == 0;
    ok &= nvDbgSnprintf(format, sizeof(format), "%04x %d", 0x2a, -42) == 8 &&
          portStringCompare(format, "002a -42", sizeof(format)) == 0;
    NvU32 prior = record_count, prior_free = NvLogLogger.totalFree;
    NVLOG_BUFFER_HANDLE handle;
    NvU32 flags = DRF_DEF(LOG_BUFFER, _FLAGS, _TYPE, _RING) |
                  DRF_DEF(LOG_BUFFER, _FLAGS, _NONPAGED, _YES) |
                  DRF_DEF(LOG_BUFFER, _FLAGS, _LOCKING, _FULL) |
                  DRF_DEF(LOG_BUFFER, _FLAGS, _OCA, _YES);
    if (nvlogAllocBuffer(64, flags, NvU32_BUILD('n','e','k','o'), &handle) != NV_OK)
        return 0;
    NvU8 payload[] = {0x11, 0x22, 0x33, 0x44};
    NvU8 actual[sizeof(payload)] = {0};
    NvU32 size = sizeof(actual);
    ok &= record_count == prior + 1 && NvLogLogger.totalFree == prior_free - 1;
    ok &= nvlogWriteToBuffer(handle, payload, sizeof(payload)) == NV_OK;
    ok &= nvlogExtractBufferChunk(handle, 0, &size, actual) == NV_OK &&
          size == sizeof(actual) && portMemCmp(payload, actual, sizeof(actual)) == 0;
    nvlogDeallocBuffer(handle, NV_TRUE);
    return ok && !record_fault && record_count == prior && NvLogLogger.totalFree == prior_free;
}
