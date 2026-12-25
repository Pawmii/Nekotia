#!/usr/bin/env python3
"""Generate small native startup-library and platform-table derivatives.

Only these verified 620.73.04 open-source compilation units are copied.
Original pinned source files/archives are never modified. The test hook
selects ordinary allocation failure at an exact site, only for private
prepublication integration tests; it is inert in the production lifecycle.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
UNITS = {
    "core.c": ("src/libraries/nvport/core/core.c",
                "9c218913cff6c69dd74a42ac5321ee9e94849d11bf12963206b10f65f8db694d"),
    "tls.c": ("src/libraries/tls/tls.c",
              "93616683de4ac1c51d458c7c3f25f7ecee3ddae06e3c22e2bae7a84fd61c8f9c"),
    "thread_state.c": ("src/kernel/core/thread_state.c",
                       "bf8738910a40463632d1ffb42d63689318152858e228ca9376b6d3ddbba569de"),
    "nvlog.c": ("src/kernel/diagnostics/nvlog.c",
                "03c9b5a1d79ded64b53f2fd069d2e20a9ecb889ec6f89f1d18ff851482c1c624"),
    "nvlog_printf.c": ("src/kernel/diagnostics/nvlog_printf.c",
                       "9dc3b7e985b9979c00338c5f764fee6fccb688d97252d3ae18142b911b9f63b6"),
    "os_stubs.c": ("src/kernel/os/os_stubs.c",
                   "f2a170a49b0d78e2d5e7f2362a02067b83fadaf9887ee4b320f5bf947fb4e432"),
    "registry.c": ("arch/nvalloc/unix/src/registry.c",
                   "aaf57cff951cf235a9a1a0a62592a00f1b8f08157a74b4f1b738d8180c908485"),
}
# Exact source proof of the already-owned immutable DB allocation extent,
# sole pre-allocation CPU-count initialization and intrusive map geometry.
DRAIN_EVIDENCE = {
    "src/kernel/platform/cpu.c": "a7e96f291b99c67d535473447871e36fdce48496cf1880b746d3f6a6c558555a",
    "src/kernel/os/os_init.c": "4ad9881215cd1ca5dd814ad4568a55008f2920fd3c0c5b642c3403de4ed6d287",
    "src/kernel/core/system.c": "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29",
    "inc/kernel/core/thread_state.h": "f53c235fb50f681d54e8bd90b39fffd044757156f8ee163af9d022faa87c1ca0",
    "generated/g_system_nvoc.h": "37d1deed2d3154df4b45785154991c77f7aa272b94d9c247d07124141182be77",
    "inc/libraries/containers/map.h": "a558fd93b36e8dfbd64d8ec6d54643b762cb499ff92aeb7de646cd6daebfc4a2",
    "src/libraries/containers/map.c": "40c3f3906053a4f13dd43bd9d03a079428d8c5346fabd7f399c9402dd9d2d77c",
}
# Additional exact type/macro evidence for the signed SYS-absent probe's
# empty TLS and logger storage. The prior raw SYS evidence remains intact.
PROBE_RETIREMENT_EVIDENCE = {
    "inc/libraries/tls/tls.h": "ea1f2c045270e648b95a433c53fcb0d84bed4f868e8a9dfd15d0dd312fb670a4",
    "inc/libraries/nvlog/nvlog.h": "c1646a10fc1ba59c08fbf4403fa4199c7ed4f76e590ef7a1b3d30274427daa82",
    "../common/inc/nvlog_defs.h": "0159341ad5581e94dfef36403707f77f1c1d1e6a647b832b6c4a967584d0755e",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def exact(source, old, new, name, changes):
    if source.count(old) != 1:
        raise RuntimeError(f"pinned exact source fragment missing or ambiguous: {name}")
    changes.append(name)
    return source.replace(old, new, 1)


def port_core_derivative(source):
    changes = []
    source = exact(source, '#include "nvport/nvport.h"\n',
                   '#include "nvport/nvport.h"\n#include "native_init_patch.h"\n',
                   "private native actual port-refcount observer declaration", changes)
    source = exact(source, """NvBool portIsInitialized(void)
{
    return portState.initCount > 0;
}""",
                   """NvBool portIsInitialized(void)
{
    return portState.initCount > 0;
}

/* The exact same actual private count as portIsInitialized above.
 * Read-only under the serialized native loader/fixture; never a setter. */
uint32_t neko_nv_port_native_refs(void)
{
    return portState.initCount;
}""", "observe actual private port refcount without altering acquire/release", changes)
    return source, changes


def tls_derivative(source):
    changes = []
    def replace(old, new, name):
        nonlocal source
        source = exact(source, old, new, name, changes)
    replace('#include "nvport/nvport.h"\n',
            '#include "nvport/nvport.h"\n#include "native_init_patch.h"\n',
            "native private failure-fixture declarations")
    replace("    tlsDatabase.pAllocator = portMemAllocatorCreateNonPaged();",
            "    tlsDatabase.pAllocator = neko_nv_init_alloc_fault(NEKO_NV_INIT_TLS_ALLOCATOR, 0) ?\n"
            "        NULL : portMemAllocatorCreateNonPaged();",
            "targeted allocator-creation failure fixture")
    replace("    tlsDatabase.pLock = portSyncSpinlockCreate(tlsDatabase.pAllocator);",
            "    tlsDatabase.pLock = neko_nv_init_alloc_fault(NEKO_NV_INIT_TLS_PASSIVE_LOCK, 0) ?\n"
            "        NULL : portSyncSpinlockCreate(tlsDatabase.pAllocator);",
            "targeted passive-lock allocation failure fixture")
    replace("    tlsDatabase.pIsrLock = portSyncSpinlockCreate(tlsDatabase.pAllocator);\n"
            "    if (tlsDatabase.pLock == NULL)",
            "    tlsDatabase.pIsrLock = neko_nv_init_alloc_fault(NEKO_NV_INIT_TLS_ISR_LOCK, 0) ?\n"
            "        NULL : portSyncSpinlockCreate(tlsDatabase.pAllocator);\n"
            "    if (tlsDatabase.pIsrLock == NULL)",
            "check newly acquired ISR lock and propagate its allocation failure")
    replace("""NvU64 tlsEntryAlloc(void)
{
    NV_ASSERT_OR_RETURN(tlsDatabase.initCount > 0, TLS_ERROR_VAL);
    return portAtomicExIncrementU64(&tlsDatabase.lastEntryId);
}""",
            """/* Dynamic IDs never cross into the caller-chosen tag namespace. */
static NvU64 _tlsNextDynamicEntryId(PORT_ATOMIC NvU64 *pLast)
{
    for (;;)
    {
        NvU64 previous = portAtomicExAddU64(pLast, 0);
        if (previous >= (NvU64)TLS_ENTRY_ID_TAG_START - 1)
            return 0; // documented exhaustion, no wrap or reuse
        NvU64 next = previous + 1;
        if (portAtomicExCompareAndSwapU64(pLast, next, previous))
            return next;
    }
}
NvU64 tlsEntryAlloc(void)
{
    NV_ASSERT_OR_RETURN(tlsDatabase.initCount > 0, TLS_ERROR_VAL);
    return _tlsNextDynamicEntryId(&tlsDatabase.lastEntryId);
}""",
            "saturating atomic dynamic TLS IDs exclude the reserved tag namespace")
    source += """
/* Native read-only state observers for the actual pinned lifecycle. */
#if TLS_IS_SINGLE_THREADED || !TLS_ISR_CAN_USE_LOCK || TLS_THREADS_CAN_RAISE_IRQL
#error "This native derivative is scoped to the actual x86-64 threaded ISR-lock profile"
#endif
uint32_t neko_nv_tls_native_refs(void)
{
    return tlsDatabase.initCount;
}
int neko_nv_tls_native_ready(void)
{
    return tlsDatabase.initCount && tlsDatabase.pAllocator &&
           tlsDatabase.pLock && tlsDatabase.pIsrLock;
}
int neko_nv_tls_native_idle(void)
{
    return !tlsDatabase.initCount && !tlsDatabase.pAllocator &&
           !tlsDatabase.pLock && !tlsDatabase.pIsrLock && !tlsDatabase.lastEntryId &&
           !tlsDatabase.threadEntries.real.base.pRoot &&
           !tlsDatabase.threadEntries.real.base.count &&
           !tlsDatabase.isrEntries.real.base.pRoot &&
           !tlsDatabase.isrEntries.real.base.count;
}
/* Exercise the exact allocator on a *private* boundary counter, never alter
 * the active TLS database's namespace, or allocate a million unused IDs. */
int neko_nv_tls_native_id_boundary_check(void)
{
    if (!neko_nv_init_fixture_allowed() || !neko_nv_tls_native_ready())
        return 0;
    const NvU64 before = portAtomicExAddU64(&tlsDatabase.lastEntryId, 0);
    const NvU64 limit = (NvU64)TLS_ENTRY_ID_TAG_START - 1;
    PORT_ATOMIC NvU64 last = limit - 2;
    if (_tlsNextDynamicEntryId(&last) != limit - 1 ||
        _tlsNextDynamicEntryId(&last) != limit ||
        _tlsNextDynamicEntryId(&last) != 0 ||
        _tlsNextDynamicEntryId(&last) != 0 ||
        portAtomicExAddU64(&last, 0) != limit)
        return 0;
    return portAtomicExAddU64(&tlsDatabase.lastEntryId, 0) == before;
}
"""
    changes.append("read-only actual TLS ownership/refcount observers and isolated ID-boundary test")
    source += """
/* Raw-only pre-retirement observation. This never destroys, traverses or
 * repairs a retained ThreadEntry/TlsEntry, including an allocated but empty
 * passive entry left by an unsuccessful later TLS slot allocation. The
 * future actual startup-exclusive receipt closes all producers; observing
 * an empty map without that receipt would not establish quiescence. */
#include "core/system.h"
#include "rmapi_lock_boot.h"
#include "port.h"
#include "rm_start.h"

int neko_nv_tls_native_entries_empty(const void *actualSys, uint32_t expectedRefs)
{
    if (!actualSys || SYS_GET_INSTANCE() != actualSys || !expectedRefs ||
        !neko_nv_full_rm_startup_exclusive(actualSys) || neko_nv_in_irq() ||
        !neko_nv_can_sleep() || !neko_nv_tls_native_ready() ||
        neko_nv_tls_native_refs() != expectedRefs ||
        tlsDatabase.pLock == tlsDatabase.pIsrLock)
        return 0;

    /* The actual pinned TLS profile has two intrusive ThreadEntry maps.
     * Their containers do not own or free linked ThreadEntry structures.
     * Do not inspect an unknown node's data or erase its ownership. */
    if (tlsDatabase.threadEntries.real.base.nodeOffset != NV_OFFSETOF(ThreadEntry, node) ||
        tlsDatabase.isrEntries.real.base.nodeOffset != NV_OFFSETOF(ThreadEntry, node) ||
        tlsDatabase.threadEntries.real.base.pRoot || tlsDatabase.threadEntries.real.base.count ||
        tlsDatabase.isrEntries.real.base.pRoot || tlsDatabase.isrEntries.real.base.count)
        return 0;
    return SYS_GET_INSTANCE() == actualSys &&
           neko_nv_full_rm_startup_exclusive(actualSys) &&
           neko_nv_tls_native_ready() && neko_nv_tls_native_refs() == expectedRefs;
}
"""
    changes.append("raw-only exact expected TLS references and both real intrusive entry maps empty before retirement")
    source += """
/* Separate signed probe observation, never the future full-SYS gate. The
 * current authenticated initializer has no admitted named File or producer.
 * Do not erase even an allocated but empty passive ThreadEntry. */
int neko_nv_tls_probe_entries_empty(uint32_t expectedRefs)
{
    if (!neko_nv_probe_prepublication_owner_context() || SYS_GET_INSTANCE() ||
        (expectedRefs != 1 && expectedRefs != 2) || !neko_nv_tls_native_ready() ||
        neko_nv_tls_native_refs() != expectedRefs ||
        tlsDatabase.pLock == tlsDatabase.pIsrLock ||
        tlsDatabase.lastEntryId < TLS_ENTRY_ID_DYNAMIC ||
        tlsDatabase.lastEntryId >= TLS_ENTRY_ID_TAG_START)
        return 0;
    if (tlsDatabase.threadEntries.real.base.nodeOffset != NV_OFFSETOF(ThreadEntry, node) ||
        tlsDatabase.isrEntries.real.base.nodeOffset != NV_OFFSETOF(ThreadEntry, node) ||
        tlsDatabase.threadEntries.real.base.pRoot || tlsDatabase.threadEntries.real.base.count ||
        tlsDatabase.isrEntries.real.base.pRoot || tlsDatabase.isrEntries.real.base.count)
        return 0;
    return neko_nv_probe_prepublication_owner_context() && !SYS_GET_INSTANCE() &&
           neko_nv_tls_native_ready() && neko_nv_tls_native_refs() == expectedRefs;
}
"""
    changes.append("signed actual probe TLS owner and empty intrusive maps before private retirement")
    return source, changes


def thread_derivative(source):
    changes = []
    def replace(old, new, name):
        nonlocal source
        source = exact(source, old, new, name, changes)
    replace('#include "diagnostics/journal.h"\n\nTHREAD_STATE_DB threadStateDatabase;',
            '#include "diagnostics/journal.h"\n#include "native_init_patch.h"\n\n'
            'THREAD_STATE_DB threadStateDatabase;\n'
            '/* Native singleton ownership; global construction and shutdown are serialized. */\n'
            'static NvBool threadStateGlobalOwned;',
            "explicit ownership of successful real global allocation")
    replace("    pIsrlocklessThreadNode = portMemAllocNonPaged(allocSize);",
            "    pIsrlocklessThreadNode = neko_nv_init_alloc_fault(NEKO_NV_INIT_THREAD_CPU_ARRAY, 0) ?\n"
            "        NULL : portMemAllocNonPaged(allocSize);",
            "targeted per-CPU outer allocation failure fixture")
    replace("        pIsrlocklessThreadNode[i].ppIsrThreadStateGpu = portMemAllocNonPaged(allocSize);",
            "        pIsrlocklessThreadNode[i].ppIsrThreadStateGpu =\n"
            "            neko_nv_init_alloc_fault(NEKO_NV_INIT_THREAD_CPU_NODE, (NvU32)i) ?\n"
            "                NULL : portMemAllocNonPaged(allocSize);",
            "targeted exact per-CPU inner allocation failure fixture")
    old = """NV_STATUS threadStateGlobalAlloc(void)
{
    NV_STATUS rmStatus;
    NvU32 allocSize;

    NV_ASSERT(tlsInitialize() == NV_OK);

    // Init the thread sequencer id counter to 0.
    threadStateDatabase.threadSeqCntr = 0;
    threadStateDatabase.gspIsrThreadSeqCntr = 0;

    threadStateDatabase.spinlock = portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());
    if (threadStateDatabase.spinlock == NULL)
    {
        return NV_ERR_INSUFFICIENT_RESOURCES;
    }

    allocSize = NV_MAX_DEVICES * sizeof(THREAD_STATE_NODE *);
    threadStateDatabase.ppISRDeferredIntHandlerThreadNode = portMemAllocNonPaged(allocSize);
    if (threadStateDatabase.ppISRDeferredIntHandlerThreadNode == NULL)
    {
        portSyncSpinlockDestroy(threadStateDatabase.spinlock);
        return NV_ERR_NO_MEMORY;
    }
    portMemSet(threadStateDatabase.ppISRDeferredIntHandlerThreadNode, 0, allocSize);

    rmStatus = _threadStateAllocPerCpuPerGpu(&threadStateDatabase.pIsrlocklessThreadNode);
    if (rmStatus != NV_OK)
    {
        portMemFree(threadStateDatabase.ppISRDeferredIntHandlerThreadNode);
        portSyncSpinlockDestroy(threadStateDatabase.spinlock);
        return rmStatus;
    }

    mapInitIntrusive(&threadStateDatabase.dbRoot);

    return rmStatus;
}"""
    new = """NV_STATUS threadStateGlobalAlloc(void)
{
    NV_STATUS rmStatus;
    NvU32 allocSize;

    if (threadStateGlobalOwned)
        return NV_ERR_STATE_IN_USE;
    NV_ASSERT_OR_RETURN(threadStateDatabase.spinlock == NULL &&
                        threadStateDatabase.ppISRDeferredIntHandlerThreadNode == NULL &&
                        threadStateDatabase.pIsrlocklessThreadNode == NULL &&
                        threadStateDatabase.maxCPUs == 0 &&
                        threadStateDatabase.dbRoot.real.base.pRoot == NULL &&
                        threadStateDatabase.dbRoot.real.base.count == 0,
                        NV_ERR_INVALID_STATE);

    // Expected allocation errors are returned; do not proceed after TLS
    // failed to initialize. On success this function owns one TLS ref.
    rmStatus = tlsInitialize();
    if (rmStatus != NV_OK)
    {
        threadStateDatabase.setupFlags = THREAD_STATE_SETUP_FLAGS_NONE;
        return rmStatus;
    }

    // Init the thread sequencer id counter to 0.
    threadStateDatabase.threadSeqCntr = 0;
    threadStateDatabase.gspIsrThreadSeqCntr = 0;

    threadStateDatabase.spinlock = neko_nv_init_alloc_fault(NEKO_NV_INIT_THREAD_SPIN, 0) ?
        NULL : portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());
    if (threadStateDatabase.spinlock == NULL)
    {
        rmStatus = NV_ERR_INSUFFICIENT_RESOURCES;
        goto failed_tls;
    }

    allocSize = NV_MAX_DEVICES * sizeof(THREAD_STATE_NODE *);
    threadStateDatabase.ppISRDeferredIntHandlerThreadNode =
        neko_nv_init_alloc_fault(NEKO_NV_INIT_THREAD_DEFERRED, 0) ?
            NULL : portMemAllocNonPaged(allocSize);
    if (threadStateDatabase.ppISRDeferredIntHandlerThreadNode == NULL)
    {
        rmStatus = NV_ERR_NO_MEMORY;
        goto failed_spin;
    }
    portMemSet(threadStateDatabase.ppISRDeferredIntHandlerThreadNode, 0, allocSize);

    rmStatus = _threadStateAllocPerCpuPerGpu(&threadStateDatabase.pIsrlocklessThreadNode);
    if (rmStatus != NV_OK)
        goto failed_deferred;

    mapInitIntrusive(&threadStateDatabase.dbRoot);
    threadStateGlobalOwned = NV_TRUE;
    return rmStatus;

failed_deferred:
    // The actual per-CPU helper already freed its complete partial local
    // allocation; it publishes pIsrlocklessThreadNode only on success.
    NV_ASSERT(threadStateDatabase.pIsrlocklessThreadNode == NULL);
    portMemFree(threadStateDatabase.ppISRDeferredIntHandlerThreadNode);
    threadStateDatabase.ppISRDeferredIntHandlerThreadNode = NULL;
failed_spin:
    portSyncSpinlockDestroy(threadStateDatabase.spinlock);
    threadStateDatabase.spinlock = NULL;
failed_tls:
    threadStateDatabase.setupFlags = THREAD_STATE_SETUP_FLAGS_NONE;
    threadStateDatabase.maxCPUs = 0;
    // No map or successfully published DB is owned here. Release exactly
    // the TLS reference acquired above, preserving any external owner.
    tlsShutdown();
    return rmStatus;
}"""
    replace(old, new, "propagate real TLS error and unwind exact partial global allocations/ref")
    replace("""    // Disable all threadState usage once the spinlock is freed
    threadStateDatabase.setupFlags = THREAD_STATE_SETUP_FLAGS_NONE;

    // Free any memory we allocated""",
            """    // Disable all threadState usage once the spinlock is freed
    threadStateDatabase.setupFlags = THREAD_STATE_SETUP_FLAGS_NONE;
    // A failed or never-entered constructor owns no TLS ref or map.
    // A subsequent successful retry still acquires its own real objects.
    if (!threadStateGlobalOwned)
    {
        NV_ASSERT(threadStateDatabase.spinlock == NULL &&
                  threadStateDatabase.ppISRDeferredIntHandlerThreadNode == NULL &&
                  threadStateDatabase.pIsrlocklessThreadNode == NULL &&
                  threadStateDatabase.maxCPUs == 0);
        return;
    }

    NV_ASSERT_OR_RETURN_VOID(threadStateDatabase.spinlock != NULL &&
                            threadStateDatabase.ppISRDeferredIntHandlerThreadNode != NULL &&
                            threadStateDatabase.pIsrlocklessThreadNode != NULL);
    threadStateGlobalOwned = NV_FALSE;

    // Free any memory we allocated""",
            "free only genuinely constructed global singleton, retain invariant assertions")
    replace("""    mapDestroy(&threadStateDatabase.dbRoot);

    tlsShutdown();
}

void threadStateInitRegistryOverrides""",
            """    mapDestroy(&threadStateDatabase.dbRoot);
    threadStateDatabase.maxCPUs = 0;

    tlsShutdown();
}

void threadStateInitRegistryOverrides""",
            "retire actual per-CPU bound on successful free")
    source += """
/* Native read-only state observers, not a second thread-state database. */
int neko_nv_thread_native_ready(void)
{
    return threadStateGlobalOwned && threadStateDatabase.spinlock &&
           threadStateDatabase.ppISRDeferredIntHandlerThreadNode &&
           threadStateDatabase.pIsrlocklessThreadNode && threadStateDatabase.maxCPUs;
}
int neko_nv_thread_native_idle(void)
{
    return !threadStateGlobalOwned && !threadStateDatabase.setupFlags &&
           !threadStateDatabase.maxCPUs && !threadStateDatabase.spinlock &&
           !threadStateDatabase.ppISRDeferredIntHandlerThreadNode &&
           !threadStateDatabase.pIsrlocklessThreadNode &&
           !threadStateDatabase.dbRoot.real.base.pRoot &&
           !threadStateDatabase.dbRoot.real.base.count;
}
"""
    changes.append("read-only actual global DB ownership observers")
    source += """
/* Raw-only pre-retirement observation. The real constructor publishes
 * the per-CPU outer array only after every allocated row is initialized.
 * In the pinned source maxCPUs is assigned only in that actual allocator
 * and reset on rollback/free. Row pointers are assigned only at creation.
 * The exact future startup owner excludes every asynchronous producer. */
#include "core/system.h"
#include "rmapi_lock_boot.h"
#include "port.h"
#include "rm_start.h"

int neko_nv_thread_native_drain_ready(const void *actualSys)
{
    OBJSYS *pSys = SYS_GET_INSTANCE();
    if (!pSys || pSys != actualSys || !neko_nv_full_rm_startup_exclusive(actualSys) ||
        neko_nv_in_irq() || !neko_nv_can_sleep() || !neko_nv_thread_native_ready() ||
        !pSys->cpuInfo.bInitialized || !pSys->cpuInfo.maxLogicalCpus)
        return 0;

    // The original synchronous RmInitCpuInfo precedes global allocation.
    // Its native x86 CPUID count is at most 16 bits (native OS count is
    // also bounded). osGetMaximumCoreCount reads that same actual SYS
    // field. The owner's unchanged maxCPUs is the actual allocated extent.
    const NvU32 maxCpus = threadStateDatabase.maxCPUs;
    const NvU32 coreCount = pSys->cpuInfo.maxLogicalCpus;
    const NvU32 expected = NV_MAX(32u, coreCount);
    if (maxCpus != expected || maxCpus > NV_U16_MAX ||
        maxCpus > NV_U32_MAX / sizeof(PTHREAD_STATE_ISR_LOCKLESS) ||
        sizeof(THREAD_STATE_ISR_LOCKLESS) != sizeof(PTHREAD_STATE_ISR_LOCKLESS) ||
        NV_MAX_DEVICES > NV_U32_MAX / sizeof(THREAD_STATE_NODE *) ||
        threadStateDatabase.dbRoot.real.base.nodeOffset != NV_OFFSETOF(THREAD_STATE_NODE, node) ||
        threadStateDatabase.dbRoot.real.base.pRoot || threadStateDatabase.dbRoot.real.base.count)
        return 0;

    // Every deferred/CPU/GPU pointer slot belongs to the exact successfully
    // allocated DB arrays. No THREAD_STATE_NODE is ever dereferenced here.
    for (NvU32 gpu = 0; gpu < NV_MAX_DEVICES; ++gpu)
        if (threadStateDatabase.ppISRDeferredIntHandlerThreadNode[gpu])
            return 0;
    for (NvU32 cpu = 0; cpu < maxCpus; ++cpu)
    {
        THREAD_STATE_NODE **row = threadStateDatabase.pIsrlocklessThreadNode[cpu].ppIsrThreadStateGpu;
        if (!row)
            return 0;
        for (NvU32 gpu = 0; gpu < NV_MAX_DEVICES; ++gpu)
            if (row[gpu])
                return 0;
    }
    return SYS_GET_INSTANCE() == actualSys &&
           neko_nv_full_rm_startup_exclusive(actualSys) &&
           neko_nv_thread_native_ready() && threadStateDatabase.maxCPUs == maxCpus;
}
"""
    changes.append("raw-only true owned DB extent and every actual thread/deferred/perCPU GPU slot empty before retirement")
    source += """
/* The actual ordinary probe has no SYS. Pinned osGetMaximumCoreCount()
 * therefore reports 0, so the successful constructor's published row
 * extent is exactly 32. Its setup flags were never enabled. The current
 * authenticated initializer excludes other users; no node is dereferenced. */
int neko_nv_thread_probe_entries_empty(void)
{
    if (!neko_nv_probe_prepublication_owner_context() || SYS_GET_INSTANCE() ||
        !neko_nv_thread_native_ready() || osGetMaximumCoreCount() != 0 ||
        threadStateDatabase.setupFlags != THREAD_STATE_SETUP_FLAGS_NONE ||
        threadStateDatabase.maxCPUs != 32u ||
        32u > NV_U32_MAX / sizeof(PTHREAD_STATE_ISR_LOCKLESS) ||
        sizeof(THREAD_STATE_ISR_LOCKLESS) != sizeof(PTHREAD_STATE_ISR_LOCKLESS) ||
        NV_MAX_DEVICES > NV_U32_MAX / sizeof(THREAD_STATE_NODE *) ||
        threadStateDatabase.dbRoot.real.base.nodeOffset != NV_OFFSETOF(THREAD_STATE_NODE, node) ||
        threadStateDatabase.dbRoot.real.base.pRoot || threadStateDatabase.dbRoot.real.base.count)
        return 0;
    for (NvU32 gpu = 0; gpu < NV_MAX_DEVICES; ++gpu)
        if (threadStateDatabase.ppISRDeferredIntHandlerThreadNode[gpu])
            return 0;
    for (NvU32 cpu = 0; cpu < 32u; ++cpu)
    {
        THREAD_STATE_NODE **row = threadStateDatabase.pIsrlocklessThreadNode[cpu].ppIsrThreadStateGpu;
        if (!row)
            return 0;
        for (NvU32 gpu = 0; gpu < NV_MAX_DEVICES; ++gpu)
            if (row[gpu])
                return 0;
    }
    return neko_nv_probe_prepublication_owner_context() && !SYS_GET_INSTANCE() &&
           neko_nv_thread_native_ready() && threadStateDatabase.maxCPUs == 32u &&
           threadStateDatabase.setupFlags == THREAD_STATE_SETUP_FLAGS_NONE;
}
"""
    changes.append("signed actual SYS-absent probe DB extent and every native slot empty before retirement")
    return source, changes



def nvlog_derivative(source):
    changes = []
    def replace(old, new, name):
        nonlocal source
        source = exact(source, old, new, name, changes)
    replace('#include "tls/tls.h"\n',
            '#include "tls/tls.h"\n#include "native_init_patch.h"\n',
            "private scoped allocation-failure declarations")
    replace("static void *nvlogRegRoot;",
            "static void *nvlogRegRoot;\n/* The constructor owns all locks, the port and TLS refs only on success. */\n"
            "static NvBool nvlogNativeOwned;",
            "track genuine successful singleton ownership")
    old = """NV_STATUS
nvlogInit(void *pData)
{
    NV_STATUS status = NV_OK;

    nvlogRegRoot = pData;
    portInitialize();
    NvLogLogger.mainLock = portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());
    if (NvLogLogger.mainLock == NULL)
    {
        return NV_ERR_INSUFFICIENT_RESOURCES;
    }
    NvLogLogger.buffersLock = portSyncMutexCreate(portMemAllocatorGetGlobalNonPaged());
    if (NvLogLogger.buffersLock == NULL)
    {
        return NV_ERR_INSUFFICIENT_RESOURCES;
    }
    NvLogLogger.flushCbsLock = portSyncRwLockCreate(portMemAllocatorGetGlobalNonPaged());
    if (NvLogLogger.flushCbsLock == NULL)
    {
        return NV_ERR_INSUFFICIENT_RESOURCES;
    }
    tlsInitialize();

    portMemSet(nvlogFlushCbs, '\\0', sizeof(nvlogFlushCbs));
    return status;
}"""
    new = """NV_STATUS
nvlogInit(void *pData)
{
    NV_STATUS status;

    NV_ASSERT_OR_RETURN(!nvlogNativeOwned && !NvLogLogger.mainLock &&
                        !NvLogLogger.buffersLock && !NvLogLogger.flushCbsLock &&
                        !nvlogRegRoot, NV_ERR_STATE_IN_USE);
    status = portInitialize();
    if (status != NV_OK)
        return status;

    NvLogLogger.mainLock = neko_nv_init_alloc_fault(NEKO_NV_INIT_NVLOG_MAIN, 0) ?
        NULL : portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());
    if (NvLogLogger.mainLock == NULL)
    {
        status = NV_ERR_INSUFFICIENT_RESOURCES;
        goto failed_port;
    }
    NvLogLogger.buffersLock = neko_nv_init_alloc_fault(NEKO_NV_INIT_NVLOG_BUFFERS, 0) ?
        NULL : portSyncMutexCreate(portMemAllocatorGetGlobalNonPaged());
    if (NvLogLogger.buffersLock == NULL)
    {
        status = NV_ERR_INSUFFICIENT_RESOURCES;
        goto failed_main;
    }
    NvLogLogger.flushCbsLock = neko_nv_init_alloc_fault(NEKO_NV_INIT_NVLOG_FLUSH, 0) ?
        NULL : portSyncRwLockCreate(portMemAllocatorGetGlobalNonPaged());
    if (NvLogLogger.flushCbsLock == NULL)
    {
        status = NV_ERR_INSUFFICIENT_RESOURCES;
        goto failed_buffers;
    }
    // The real TLS constructor either owns one reference or unwinds it
    // itself. Never publish a logger and proceed when TLS init failed.
    status = tlsInitialize();
    if (status != NV_OK)
        goto failed_flush;

    nvlogRegRoot = pData;
    portMemSet(nvlogFlushCbs, '\\0', sizeof(nvlogFlushCbs));
    nvlogNativeOwned = NV_TRUE;
    return status;

failed_flush:
    portSyncRwLockDestroy(NvLogLogger.flushCbsLock);
    NvLogLogger.flushCbsLock = NULL;
failed_buffers:
    portSyncMutexDestroy(NvLogLogger.buffersLock);
    NvLogLogger.buffersLock = NULL;
failed_main:
    portSyncSpinlockDestroy(NvLogLogger.mainLock);
    NvLogLogger.mainLock = NULL;
failed_port:
    // No log buffer or successful TLS reference was published by a
    // failed constructor. Undo only the resources actually acquired.
    portShutdown();
    return status;
}"""
    replace(old, new, "propagate real TLS error and unwind exact partial logger lock/port ownership")
    replace("""    NvU32 i;

    for (i = 0; i < NVLOG_MAX_BUFFERS; i++)
    {
        nvlogDeallocBuffer(i, NV_TRUE);
    }""",
            """    NvU32 i;

    // A caller can tear down a never-entered or failed constructor
    // without accidentally consuming an independent port/TLS owner.
    if (!nvlogNativeOwned)
    {
        NV_ASSERT(!NvLogLogger.mainLock && !NvLogLogger.buffersLock &&
                  !NvLogLogger.flushCbsLock && !nvlogRegRoot);
        return NV_OK;
    }
    NV_ASSERT_OR_RETURN(NvLogLogger.mainLock && NvLogLogger.buffersLock &&
                        NvLogLogger.flushCbsLock, NV_ERR_INVALID_STATE);

    for (i = 0; i < NVLOG_MAX_BUFFERS; i++)
    {
        nvlogDeallocBuffer(i, NV_TRUE);
    }""",
            "only retire successfully owned logger, preserve invariant assertions")
    replace("""    tlsShutdown();
    /// @todo Destructor should return void.
    portShutdown();""",
            """    nvlogNativeOwned = NV_FALSE;
    nvlogRegRoot = NULL;
    tlsShutdown();
    /// @todo Destructor should return void.
    portShutdown();""",
            "retire actual logger ownership and registry root before releasing refs")
    source += """
/* Read-only observers for the native independent library lifecycle. */
int neko_nv_nvlog_native_ready(void)
{
    return nvlogNativeOwned && NvLogLogger.mainLock &&
           NvLogLogger.buffersLock && NvLogLogger.flushCbsLock;
}
int neko_nv_nvlog_native_idle(void)
{
    return !nvlogNativeOwned && !nvlogRegRoot && !NvLogLogger.mainLock &&
           !NvLogLogger.buffersLock && !NvLogLogger.flushCbsLock &&
           NvLogLogger.nextFree == 1 && NvLogLogger.totalFree == NVLOG_MAX_BUFFERS - 1;
}
"""
    changes.append("read-only actual logger singleton and free buffer observers")
    source += """
/* Checked only by the actual prepublication native probe owner. The static
 * zero-buffer sentinel is not a dynamic owner. Every other buffer/callback
 * slot must be empty before the real destruction can mask old ownership. */
#include "core/system.h"
int neko_nv_nvlog_probe_entries_empty(void)
{
    if (!neko_nv_probe_prepublication_owner_context() || SYS_GET_INSTANCE() ||
        !neko_nv_nvlog_native_ready() || nvlogRegRoot ||
        NvLogLogger.version != NVLOG_LOGGER_VERSION ||
        NvLogLogger.pBuffers[0] != &_nvlogZeroBuffer || _nvlogZeroBuffer.threadCount ||
        NvLogLogger.nextFree != 1 || NvLogLogger.totalFree != NVLOG_MAX_BUFFERS - 1)
        return 0;
    for (NvU32 i = 1; i < NVLOG_MAX_BUFFERS; ++i)
        if (NvLogLogger.pBuffers[i])
            return 0;
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(nvlogFlushCbs); ++i)
        if (nvlogFlushCbs[i].pCb || nvlogFlushCbs[i].pData)
            return 0;
    return neko_nv_probe_prepublication_owner_context() && !SYS_GET_INSTANCE() &&
           neko_nv_nvlog_native_ready() && !nvlogRegRoot;
}
"""
    changes.append("signed actual probe logger buffers and flush callback slots empty before retirement")
    return source, changes


def nvlog_printf_derivative(source):
    changes = []
    def replace(old, new, name):
        nonlocal source
        source = exact(source, old, new, name, changes)
    replace('#include "core/core.h"\n',
            '#include "core/core.h"\n#include "native_init_patch.h"\n',
            "private scoped allocation-failure declarations")
    replace("""    _nv_dbg_lock = portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());
    if (_nv_dbg_lock == NULL)
        return NV_FALSE;
    else
        return NV_TRUE;""",
            """    _nv_dbg_lock = neko_nv_init_alloc_fault(NEKO_NV_INIT_DBG_LOCK, 0) ?
        NULL : portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());
    if (_nv_dbg_lock == NULL)
    {
        // The port reference belongs to DBG only after the actual lock
        // was allocated. nvDbgDestroy cannot undo this failed acquire.
        portShutdown();
        return NV_FALSE;
    }
    return NV_TRUE;""",
            "balance the real debug port reference on lock allocation failure")
    return source, changes



def os_stubs_derivative(source):
    changes = []
    def replace(old, new, name):
        nonlocal source
        source = exact(source, old, new, name, changes)
    replace('#include "os/os.h"\n',
            '#include "os/os.h"\n#include "mcfg_os.h"\n',
            "actual native immutable-compatible-MCFG service declarations")
    replace("""NV_STATUS osGetAcpiTable(
    NvU32         tableSignature,
    void         **ppTable,
    NvU32         tableSize,
    NvU32        *retSize
)
{
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS osInitGetAcpiTable(void)
{
    return NV_ERR_NOT_SUPPORTED;
}""",
            """NV_STATUS osGetAcpiTable(
    NvU32         tableSignature,
    void         **ppTable,
    NvU32         tableSize,
    NvU32        *retSize
)
{
    return neko_nv_mcfg_os_get(tableSignature, ppTable, tableSize, retSize);
}

NV_STATUS osInitGetAcpiTable(void)
{
    // Only an actually supported immutable firmware MCFG table. This
    // does not authorize direct ECAM access or arbitrary physical scans.
    return neko_nv_mcfg_os_init();
}""",
            "replace only actual default-unavailable ACPI size/copy API with verified native MCFG contract")
    return source, changes


def registry_derivative(source):
    changes = []
    def replace(old, new, name):
        nonlocal source
        source = exact(source, old, new, name, changes)

    replace('#include <nvos.h>\n', '#include <nvos.h>\n#include <osapi.h>\n#include "registry_boot.h"\n',
            "actual upstream destroy declaration and native private registry lifetime fixture declarations")
    replace("static nv_reg_entry_t *the_registry = NULL;",
            """static nv_reg_entry_t *the_registry = NULL;
/* Serialized global RM construction; never infer ownership from an
 * adapter flag or from the presence of individual default keys. */
static NvBool nativeRegistryInitializing;
static NvU64 nativeRegistryGeneration, nativeRegistryLastGeneration;
int neko_nv_registry_native_idle(void)
{
    return !nativeRegistryInitializing && !nativeRegistryGeneration && !the_registry;
}
int neko_nv_registry_native_seed_allowed(void)
{
    return nativeRegistryInitializing && !nativeRegistryGeneration && !the_registry;
}
uint64_t neko_nv_registry_native_generation(void)
{
    return nativeRegistryGeneration;
}
int neko_nv_registry_native_count_is(uint32_t expected)
{
    /* A bounded count of the real initial DWORD default list, before
     * any optional vendor policy writes. No pointer leaves this unit. */
    const nv_reg_entry_t *entry = the_registry;
    if (!expected || expected > 1024) return 0;
    for (NvU32 i = 0; i < expected; ++i)
    {
        if (!entry || !entry->regParmStr || entry->type != NV_REGISTRY_ENTRY_TYPE_DWORD)
            return 0;
        entry = entry->next;
    }
    return entry == NULL;
}""",
            "real global head, owner generation, and bounded seeded-list observers")
    replace("    new_reg = portMemAllocNonPaged(sizeof(nv_reg_entry_t));",
            "    new_reg = (nv == NULL && neko_nv_registry_alloc_fault(NEKO_NV_REGISTRY_ALLOC_NODE)) ?\n"
            "        NULL : portMemAllocNonPaged(sizeof(nv_reg_entry_t));",
            "private global registry node-allocation failure site")
    replace("        new_ParmStr = portMemAllocNonPaged(parm_size);",
            "        new_ParmStr = (nv == NULL && neko_nv_registry_alloc_fault(NEKO_NV_REGISTRY_ALLOC_NAME)) ?\n"
            "            NULL : portMemAllocNonPaged(parm_size);",
            "private global registry name-allocation failure site")
    replace("""NV_STATUS RmInitRegistry(void)
{
    NV_STATUS rmStatus;

    rmStatus = os_registry_init();
    if (rmStatus != NV_OK)
    {
        NV_PRINTF(LEVEL_ERROR, "failed to initialize the OS registry!\\n");
    }

    return rmStatus;
}""",
            """NV_STATUS RmInitRegistry(void)
{
    NV_STATUS rmStatus;

    /* The native loader serializes this singleton. The probe must release
     * its private generation before actual vendor system construction. */
    if (!neko_nv_registry_native_idle())
        return NV_ERR_STATE_IN_USE;
    if (nativeRegistryLastGeneration == NV_U64_MAX)
        return NV_ERR_INSUFFICIENT_RESOURCES;
    nativeRegistryInitializing = NV_TRUE;
    rmStatus = os_registry_init();
    if (rmStatus != NV_OK)
    {
        NV_PRINTF(LEVEL_ERROR, "failed to initialize the OS registry!\\n");
        /* Retire ONLY this partial global list, not a previous owner. */
        RmDestroyRegistry(NULL);
    }
    else
    {
        nativeRegistryGeneration = ++nativeRegistryLastGeneration;
    }
    nativeRegistryInitializing = NV_FALSE;

    return rmStatus;
}""",
            "checked single real global generation and partial-seed rollback")
    replace("""        regFreeEntry(entry);
    }

    return NV_OK;
}

static void regCountEntriesAndSize""",
            """        regFreeEntry(entry);
    }

    /* The actual upstream global retirement clears its owner generation.
     * Per-device registry destruction does not affect the global owner. */
    if (nvp == NULL)
        nativeRegistryGeneration = 0;

    return NV_OK;
}

static void regCountEntriesAndSize""",
            "retire exact global generation after actual upstream list destruction")
    return source, changes


def generate(source, out, verify):
    for relative, expected in {**DRAIN_EVIDENCE, **PROBE_RETIREMENT_EVIDENCE}.items():
        if digest((source / relative).read_bytes()) != expected:
            raise RuntimeError(f"pinned {VERSION} source evidence checksum mismatch: {relative}")
    result = {"vendor_version": VERSION,  "purpose": "native actual port refcount observer, TLS/thread-state, NvLog/DBG, global registry failure ownership; immutable MCFG copy contract; raw-only thread/TLS retirement observations; signed prepublication probe empty-parent observations",
              "generator_sha256": digest(Path(__file__).read_bytes()),
              "drain_evidence_inputs": DRAIN_EVIDENCE,
              "probe_retirement_evidence_inputs": PROBE_RETIREMENT_EVIDENCE,
              "signed_probe_retirement_observers": {"runtime_proved": False,
                  "required_native_context": "neko_nv_probe_prepublication_owner_context",
                  "limitation": "actual SYS-absent initialized storage snapshots under authenticated prepublication ownership only; no future full SYS or published unload admission, no producer drain or entry cleanup; source artifact alone is not runtime proof"},
              "raw_thread_tls_drain_observers": {"runtime_proved": False,
                  "required_future_gate": "neko_nv_full_rm_startup_exclusive",
                  "limitation": "source and compile only; actual owned extent and empty entry observations under future producer exclusion, no entry cleanup or signed runtime adoption"},
              "units": []}
    generated = {}
    for name, (relative, expected) in UNITS.items():
        original = (source / relative).read_bytes()
        actual = digest(original)
        if actual != expected:
            raise RuntimeError(f"pinned {VERSION} source checksum mismatch: {relative}")
        change = {"core.c": port_core_derivative, "tls.c": tls_derivative, "thread_state.c": thread_derivative,
                  "nvlog.c": nvlog_derivative, "nvlog_printf.c": nvlog_printf_derivative,
                  "os_stubs.c": os_stubs_derivative, "registry.c": registry_derivative}[name]
        actual_source, changes = change(original.decode("utf-8"))
        derivative = actual_source.encode("utf-8")
        if (out / name).resolve() == (source / relative).resolve():
            raise RuntimeError("refuse to alter original vendor source")
        generated[name] = derivative
        result["units"].append({"original": relative, "original_sha256": actual,
                                "generated": name, "generated_sha256": digest(derivative),
                                "changes": changes})
    generated["manifest.json"] = (json.dumps(result, indent=2, sort_keys=True) + "\n").encode("utf-8")
    if verify:
        for name, content in generated.items():
            if (out / name).read_bytes() != content:
                raise RuntimeError(f"native derivative/source manifest mismatch: {name}")
        print("verified exact pinned native startup-library and platform-table derivatives")
    else:
        out.mkdir(parents=True, exist_ok=True)
        for name, content in generated.items():
            temp = out / (name + ".tmp")
            temp.write_bytes(content)
            temp.replace(out / name)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--source", required=True, type=Path)
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--verify", action="store_true")
    args = ap.parse_args()
    generate(args.source, args.out, args.verify)


if __name__ == "__main__":
    main()
