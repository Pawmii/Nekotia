// A real, independently reachable RM startup stage: allocate the upstream
// thread-state database and exercise the TLS implementation used by RM.
#include "core/core.h"
#include "core/thread_state.h"
#include "tls/tls.h"
#include "os-interface.h"
#include "rm_start.h"
#include "bridge.h"

extern THREAD_STATE_DB threadStateDatabase;
static NvBool started;
static NvU64 check_id;
static PORT_ATOMIC NvU32 assertion_count;

// Before OBJSYS/RCDB exist, the assertion hook needs a native early journal.
// Preserve reporting and fail the startup diagnostic after any assertion; no
// attempt is made to pretend to probe GPUs or initialize the unavailable RCDB.
static void early_assert(NvU32 status, NvU32 line, NvU64 ip)
{
    portAtomicIncrementU32(&assertion_count);
    neko_nv_log("[nvidia] early RM assertion: line ");
    neko_nv_log_number(line);
    neko_nv_log(" status ");
    neko_nv_log_number(status);
    neko_nv_log("\n");
    // The raw kernel return address is deliberately not exported from this ABI.
    (void)ip;
}
void neko_nv_early_rcdb_assert(NvU32 line, NvU64 ip) { early_assert(0, line, ip); }
void neko_nv_early_rcdb_assert_status(NvU32 status, NvU32 line, NvU64 ip)
{
    early_assert(status, line, ip);
}

NvBool NV_API_CALL os_is_isr(void)
{
    return neko_nv_in_irq() != 0;
}

int neko_nv_thread_state_start(void)
{
    if (started || !portIsInitialized() || assertion_count)
        return 0;

    // The upstream threadStateGlobalAlloc asserts rather than propagates its
    // tlsInitialize status. Take a separately checked reference first, so the
    // nested initialization cannot fail.
    if (tlsInitialize() != NV_OK)
        return 0;

    NV_STATUS status = threadStateGlobalAlloc();
    if (status != NV_OK)
    {
        // In pinned 620.73.04 the failed global allocator unwinds its own
        // allocations but does not release TLS, and may leave stale pointers
        // in the unpublished database. Do not call GlobalFree on that state.
        tlsShutdown();
        tlsShutdown();
        portMemSet(&threadStateDatabase, 0, sizeof(threadStateDatabase));
        return 0;
    }

    check_id = tlsEntryAlloc();
    started = NV_TRUE;
    if (!check_id || check_id == (NvU64)TLS_ERROR_VAL || assertion_count)
    {
        neko_nv_thread_state_stop();
        return 0;
    }
    return 1;
}

void neko_nv_thread_state_stop(void)
{
    if (!started)
        return;
    threadStateGlobalFree(); // releases its own TLS reference
    tlsShutdown();           // release our independently checked reference
    portMemSet(&threadStateDatabase, 0, sizeof(threadStateDatabase));
    started = NV_FALSE;
    check_id = 0;
}

int neko_nv_thread_state_check(void)
{
    if (!started || assertion_count || os_is_isr() || !os_semaphore_may_sleep() ||
        !threadStateDatabase.spinlock ||
        !threadStateDatabase.ppISRDeferredIntHandlerThreadNode ||
        !threadStateDatabase.pIsrlocklessThreadNode ||
        !threadStateDatabase.maxCPUs)
        return 0;
    for (NvU32 i = 0; i < threadStateDatabase.maxCPUs; ++i)
        if (!threadStateDatabase.pIsrlocklessThreadNode[i].ppIsrThreadStateGpu)
            return 0;

    // Exercise the actual upstream map, allocator and refcounting in the
    // calling thread. No GPU or unverified firmware is needed.
    char token_a, token_b;
    NvP64 first = &token_a, second = &token_b;
    NvP64 *entry = tlsEntryAcquire(check_id);
    if (!entry)
        return 0;

    int ok = *entry == NvP64_NULL;
    *entry = first;
    NvP64 *same = tlsEntryAcquire(check_id);
    if (same)
    {
        ok &= same == entry && *same == first && tlsEntryGet(check_id) == first;
        ok &= tlsEntrySet(check_id, second) && *entry == second;
        ok &= tlsEntryRelease(check_id) == 1;
    }
    else
        ok = 0;
    ok &= tlsEntryRelease(check_id) == 0;
    ok &= tlsEntryGet(check_id) == NvP64_NULL;
    return ok && !assertion_count;
}
