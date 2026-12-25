#!/usr/bin/env python3
"""Generate the exact pinned 620.73.04 native RM API lock lifecycle derivative.

The static lock allocation/retirement lifecycle and unowned owner-query
guard use the actual RM registry/TLS. The full raw acquisition path also
unwinds a native lock when its per-thread TLS entry was not acquired. This
raw correction is source/compile-only; no acquisition is retained by the
signed private fixture. Raw startup also checks the real handle-base status
and retires only an actually empty owned resource server on constructor
rollback. The future whole-root startup-exclusive receipt is intentionally
unresolved. The original catalogue, normal shutdown, and user/device
operations stay upstream. Original vendor sources remain unchanged.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
RELATIVE = "src/kernel/rmapi/rmapi.c"
EXPECTED = "3d58ca588e3724726c0f8c896e2f23b83d4e0a0fed95ea6aa72de521f9061146"
EVIDENCE = {
    "src/libraries/tls/tls.c":
        "93616683de4ac1c51d458c7c3f25f7ecee3ddae06e3c22e2bae7a84fd61c8f9c",
    "inc/kernel/core/printf.h":
        "50c2117372d7f07c79ca3aa3d3458bb85ade0646eb37c41f84d8fcd203c08ae3",
    "inc/kernel/core/locks.h":
        "b1a1210842e3ee3fe15deea769e0cbf4519144402ba78b537c8b845eba4ee9a8",
    # Sole startup caller, actual handle-base top-lock path, complete real catalogue,
    # exact native GPU manager and typed side-container initialization/retirement.
    "src/kernel/core/system.c": "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29",
    "src/libraries/resserv/src/rs_server.c": "05686ef2fd24b3744c958b6ff0826376cfef42d64076243eda1b2c22c5c5f48d",
    "src/kernel/rmapi/alloc_free.c": "8286269c4e0976e412edb49d26ed01012c5b97549e4b714843824fefea2c4e2a",
    "src/kernel/rmapi/client.c": "354fe72957311759894dde4a68f566f811b39d17717fa58c0a82e57f5e94a347",
    "generated/g_client_nvoc.h": "6141d1de010537e6590afe4bd8990ec28cddd2eb55d83d0bdd763816c1fd08db",
    "generated/g_system_nvoc.h": "37d1deed2d3154df4b45785154991c77f7aa272b94d9c247d07124141182be77",
    "generated/g_gpu_mgr_nvoc.h": "11fa9328eff2b898bb3baa151306ffe58100ab338b4c5ad01a0916b76081a885",
    "src/kernel/gpu_mgr/gpu_mgr.c": "5622a88eebd6dc4ef5712360a7d806da600c56066163f72b896f367277fa32b6",
    "src/kernel/core/locks.c": "5fe7602495678926921119c3c69a03b4febc243fc53e7e52000bc661a3a5ee62",
    "src/kernel/core/thread_state.c": "bf8738910a40463632d1ffb42d63689318152858e228ca9376b6d3ddbba569de",
    "src/libraries/containers/list.c": "3758b82c26dd95daa47be41a6bbe9ffb690b417d1599182b5fdc77fd6e298edc",
    "src/libraries/containers/multimap.c": "76a1b6b323b7c1a183d3860cb3930dadb688ce545f8700e55ce58047f72827e7",
    "src/libraries/containers/map.c": "40c3f3906053a4f13dd43bd9d03a079428d8c5346fabd7f399c9402dd9d2d77c",
    "inc/libraries/containers/list.h": "1a9d50463b9356fd4e90feda7412e02b9577b07c9e232c8f218da0c037bc58d2",
    "inc/libraries/containers/multimap.h": "9425b606882c48d145652a99ba83cdc2e1155f49979eea08b05a028d4df1502e",
    "inc/libraries/containers/map.h": "a558fd93b36e8dfbd64d8ec6d54643b762cb499ff92aeb7de646cd6daebfc4a2",
    "src/kernel/rmapi/resource_desc.c": "a28a419e5f12a44acdad3203fe639b22a730759e194e19cf3aac51b731ecb9f1",
    "src/kernel/rmapi/resource_list.h": "016712d5f7f8af20ca9a02caefe22e39200872b7a055ceb773bfc23a9b688235",
    "src/kernel/rmapi/rmapi_cache.c": "f4bbcdf4d307cce48bab69add32fc4492c19349b5a5a1b890dd312e0bf5ceff3",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def derive(source):
    changes = []

    def replace(old, new, name):
        nonlocal source
        if source.count(old) != 1:
            raise RuntimeError(f"pinned exact source fragment missing or ambiguous: {name}")
        source = source.replace(old, new, 1)
        changes.append(name)

    replace('#include "rmapi/rmapi.h"\n',
            '#include "rmapi/rmapi.h"\n#include "rmapi_lock_boot.h"\n'
            '#include "native_init_patch.h"\n#include "port.h"\n#include "registry_boot.h"\n',
            "native private lock lifecycle and real TLS/port/registry declarations")
    replace("static RMAPI_LOCK g_RmApiLock;",
            """static RMAPI_LOCK g_RmApiLock;
/* Only the serialized global RM lifecycle owns this stage. */
static NvBool nekoRmapiLockOwned;
static NvBool nekoRmapiSavedUnlockedCopy;

static NvBool _nekoValidDynamicId(NvU64 id)
{
    return id > TLS_ENTRY_ID_DYNAMIC && id < TLS_ENTRY_ID_TAG_START;
}

static NvBool _nekoLockBytesZero(const void *p, NvLength size)
{
    const NvU8 *bytes = p;
    NvLength i;
    for (i = 0; i < size; ++i)
        if (bytes[i] != 0)
            return NV_FALSE;
    return NV_TRUE;
}

int neko_nv_rmapi_lock_native_idle(void)
{
    return !nekoRmapiLockOwned && !nekoRmapiSavedUnlockedCopy &&
           _nekoLockBytesZero(&g_RmApiLock, sizeof(g_RmApiLock));
}""",
            "actual global lock ownership, dynamic ID bounds and cold observer")
    old = """static NV_STATUS
_rmapiLockAlloc(void)
{
    // Turn on by default for Linux to get some soak time
    // bug 2539044, bug 2536036: Enable by default.
    g_resServ.bUnlockedParamCopy = NV_TRUE;

    NvU32 val = 0;

    if ((osReadRegistryDword(NULL,
                            NV_REG_STR_RM_LOCKING_LOW_PRIORITY_AGING,
                            &val) == NV_OK))
    {
        g_RmApiLock.lowPriorityAging = val;
    }

    if ((osReadRegistryDword(NULL,
                            NV_REG_STR_RM_PARAM_COPY_NO_LOCK,
                            &val) == NV_OK))
    {
        g_resServ.bUnlockedParamCopy = (val != 0);
    }

    portMemSet(&g_RmApiLock, 0, sizeof(g_RmApiLock));
    g_RmApiLock.threadId = ~((NvU64)(0));
    g_RmApiLock.pLock = portSyncRwLockCreate(portMemAllocatorGetGlobalNonPaged());
    if (g_RmApiLock.pLock == NULL)
        return NV_ERR_INSUFFICIENT_RESOURCES;

    g_RmApiLock.tlsEntryId = tlsEntryAlloc();

    return NV_OK;
}

static void
_rmapiLockFree(void)
{
    portSyncRwLockDestroy(g_RmApiLock.pLock);
}"""
    new = """static NV_STATUS
_rmapiLockAlloc(void)
{
    NvU32 val = 0;
    // Same vendor defaults: zero low-priority aging, unlocked copy for
    // this Linux-compatible RM profile unless the actual registry says no.
    NvU32 aging = 0;
    NvBool unlockedCopy = NV_TRUE;

    if (nekoRmapiLockOwned)
        return NV_ERR_STATE_IN_USE;
    NV_ASSERT_OR_RETURN(neko_nv_rmapi_lock_native_idle(), NV_ERR_INVALID_STATE);
    if (!portIsInitialized() || !neko_nv_tls_native_ready() ||
        !neko_nv_registry_native_generation() ||
        !neko_nv_can_sleep() || g_bResServInit || g_resServ.bConstructed)
        return NV_ERR_INVALID_STATE;

    // These two keys are global (NULL GPU). The actual OS base lookup
    // reads the global registry. NBSI cannot supply a NULL-GPU value and
    // its generic fallback consults SYS/PFM before checking NULL.
    if (osReadRegistryDwordBase(NULL, NV_REG_STR_RM_LOCKING_LOW_PRIORITY_AGING, &val) == NV_OK)
        aging = val;
    if (osReadRegistryDwordBase(NULL, NV_REG_STR_RM_PARAM_COPY_NO_LOCK, &val) == NV_OK)
        unlockedCopy = (val != 0);

    portMemSet(&g_RmApiLock, 0, sizeof(g_RmApiLock));
    g_RmApiLock.pLock = neko_nv_rmapi_lock_fault(NEKO_NV_RMAPI_LOCK_RW_ALLOC) ?
        NULL : portSyncRwLockCreate(portMemAllocatorGetGlobalNonPaged());
    if (g_RmApiLock.pLock == NULL)
        return NV_ERR_INSUFFICIENT_RESOURCES;

    // This is a logical TLS ID, not a per-thread slot allocation. There is
    // no global ID-free operation; IDs remain consumed while TLS is live.
    g_RmApiLock.tlsEntryId = neko_nv_rmapi_lock_fault(NEKO_NV_RMAPI_LOCK_TLS_ID) ?
        0 : tlsEntryAlloc();
    if (!_nekoValidDynamicId(g_RmApiLock.tlsEntryId))
    {
        portSyncRwLockDestroy(g_RmApiLock.pLock);
        portMemSet(&g_RmApiLock, 0, sizeof(g_RmApiLock));
        return NV_ERR_INSUFFICIENT_RESOURCES;
    }

    // Publish actual policy only once both prerequisites are owned.
    // serverConstruct preserves this caller-owned field.
    g_RmApiLock.threadId = ~((NvU64)(0));
    g_RmApiLock.lowPriorityAging = aging;
    nekoRmapiSavedUnlockedCopy = g_resServ.bUnlockedParamCopy;
    g_resServ.bUnlockedParamCopy = unlockedCopy;
    nekoRmapiLockOwned = NV_TRUE;
    return NV_OK;
}

static void
_rmapiLockFree(void)
{
    if (!nekoRmapiLockOwned)
    {
        NV_ASSERT(neko_nv_rmapi_lock_native_idle());
        return;
    }
    // The full loader must independently quiesce all users (including RO
    // holders); these observations do not prove global admission is closed.
    NV_ASSERT_OR_RETURN_VOID(portIsInitialized() && neko_nv_tls_native_ready() &&
        neko_nv_can_sleep() && !g_resServ.bConstructed && g_RmApiLock.pLock &&
        _nekoValidDynamicId(g_RmApiLock.tlsEntryId) &&
        g_RmApiLock.threadId == ~(NvU64)0 && !g_RmApiLock.contentionCount &&
        tlsEntryGet(g_RmApiLock.tlsEntryId) == NvP64_NULL);
    portSyncRwLockDestroy(g_RmApiLock.pLock);
    // No per-thread TLS entry is owned by the allocation stage itself.
    // Never tlsEntryRelease an unacquired ID or recycle its logical slot.
    portMemSet(&g_RmApiLock, 0, sizeof(g_RmApiLock));
    g_resServ.bUnlockedParamCopy = nekoRmapiSavedUnlockedCopy;
    nekoRmapiSavedUnlockedCopy = NV_FALSE;
    nekoRmapiLockOwned = NV_FALSE;
}

/* Private startup-only observer/wrappers, no RM API lock acquisition. */
uint32_t neko_nv_rmapi_lock_fixture_init(void)
{
    if (!neko_nv_init_fixture_allowed() || !neko_nv_can_sleep())
        return NV_ERR_INVALID_STATE;
    return _rmapiLockAlloc();
}

int neko_nv_rmapi_lock_fixture_cold(void)
{
    return !g_bResServInit && neko_nv_rmapi_lock_native_idle() &&
           !rmapiLockIsOwner() &&  // cold query must not consult reserved TLS ID zero
           _nekoLockBytesZero(&g_resServ, sizeof(g_resServ)) &&
           _nekoLockBytesZero(g_RmApiList, sizeof(g_RmApiList));
}

static NvBool _nekoUnusedRmapiLock(void)
{
    return !g_bResServInit && !g_resServ.bConstructed && nekoRmapiLockOwned &&
           g_RmApiLock.pLock && _nekoValidDynamicId(g_RmApiLock.tlsEntryId) &&
           g_RmApiLock.threadId == ~(NvU64)0 && !g_RmApiLock.timestamp &&
           !g_RmApiLock.contentionCount && !g_RmApiLock.totalWaitTime &&
           !g_RmApiLock.totalRwHoldTime && !g_RmApiLock.totalRoHoldTime &&
           _nekoLockBytesZero(&g_RmApiLock.traceInfo, sizeof(g_RmApiLock.traceInfo)) &&
           _nekoLockBytesZero(g_RmApiList, sizeof(g_RmApiList));
}

int neko_nv_rmapi_lock_fixture_probe(uint32_t aging, int unlocked_copy, uint64_t *id)
{
    NvP64 *entry;
    NvU32 refs;
    NvBool empty;
    if (!id || !neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() ||
        !neko_nv_tls_native_ready() || !_nekoUnusedRmapiLock() ||
        g_RmApiLock.lowPriorityAging != aging ||
        g_resServ.bUnlockedParamCopy != (unlocked_copy != 0) ||
        rmapiLockIsOwner())
        return 0;
    // Prove the actual dynamic slot can create/release its lazy TLS entry.
    // Do not store any non-NULL value: that would fake an API lock owner.
    entry = tlsEntryAcquire(g_RmApiLock.tlsEntryId);
    if (entry == NULL)
        return 0;
    empty = (*entry == NvP64_NULL);
    refs = tlsEntryRelease(g_RmApiLock.tlsEntryId);
    if (!empty || refs != 0 || tlsEntryGet(g_RmApiLock.tlsEntryId) != NvP64_NULL ||
        rmapiLockIsOwner())
        return 0;
    *id = g_RmApiLock.tlsEntryId;
    return 1;
}

int neko_nv_rmapi_lock_fixture_free(void)
{
    if (!neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() ||
        (!neko_nv_rmapi_lock_native_idle() && !_nekoUnusedRmapiLock()))
        return 0;
    _rmapiLockFree();
    return neko_nv_rmapi_lock_fixture_cold();
}"""
    replace(old, new, "actual lock/ID/policy acquisition, rollback, retirement and private lifecycle observations")
    replace("""rmapiLockIsOwner(void)
{
    return tlsEntryGet(g_RmApiLock.tlsEntryId) != 0;
}""",
            """rmapiLockIsOwner(void)
{
    // Zero is a reserved THREADSTATE TLS ID, not an unowned API-lock ID.
    // Never query another subsystem's slot after this lifetime retires.
    if (!nekoRmapiLockOwned)
        return NV_FALSE;
    NV_ASSERT_OR_RETURN(g_RmApiLock.pLock &&
                        _nekoValidDynamicId(g_RmApiLock.tlsEntryId) &&
                        neko_nv_tls_native_ready(), NV_FALSE);
    return tlsEntryGet(g_RmApiLock.tlsEntryId) != 0;
}""",
            "unowned owner-query must not consult reserved TLS entry zero")
    # The raw caller has already acquired the native RW/RO lock on this
    # failure branch, but tlsEntryAcquire returned NULL before an actual
    # slot reference was taken. The public release contract still requires
    # a real TLS acquisition. Preserve both original trace call boundaries.
    replace("static void _rmapiLockFree(void);",
            "static void _rmapiLockFree(void);\n"
            "static NV_NOINLINE void _rmapiLockReleaseWithoutTls(void);",
            "private raw acquired-native/unacquired-TLS return path declaration")
    replace("""            // Consider the locking operation failed if we can't get the TLS entry
            rmapiLockRelease();
            rmStatus = NV_ERR_INSUFFICIENT_RESOURCES;""",
            """            // The native lock is held, but no actual TLS reference was
            // acquired. Release just that ownership, keeping the result.
            _rmapiLockReleaseWithoutTls();
            rmStatus = NV_ERR_INSUFFICIENT_RESOURCES;""",
            "actual native acquisition failure unwinds without unowned TLS release")
    replace("""void
rmapiLockRelease(void)
{
    OBJSYS *pSys = SYS_GET_INSTANCE();""",
            """static void
_rmapiLockReleaseOwned(NvBool bTlsOwned, NvUPtr callerRA)
{
    OBJSYS *pSys = SYS_GET_INSTANCE();""",
            "shared native release body receives actual TLS acquisition and caller trace provenance")
    replace("""    // Fetch start of hold time from TLS if measuring lock times
    if (pSys->getProperty(pSys, PDB_PROP_SYS_RM_LOCK_TIME_COLLECT))
        startTime = (NvU64) tlsEntryGet(g_RmApiLock.tlsEntryId);""",
            """    // The failure path has no TLS start time or slot reference to read.
    if (bTlsOwned && pSys->getProperty(pSys, PDB_PROP_SYS_RM_LOCK_TIME_COLLECT))
        startTime = (NvU64) tlsEntryGet(g_RmApiLock.tlsEntryId);""",
            "read TLS hold timestamp only for its actual acquired reference")
    replace("""    INSERT_LOCK_TRACE(&g_RmApiLock.traceInfo,
                      NV_RETURN_ADDRESS(),
                      lockTraceRelease,""",
            """    INSERT_LOCK_TRACE(&g_RmApiLock.traceInfo,
                      callerRA,
                      lockTraceRelease,""",
            "preserve real release caller at original trace boundary")
    replace("""    tlsEntryRelease(g_RmApiLock.tlsEntryId);
}

NvBool
rmapiLockIsOwner(void)""",
            """    if (bTlsOwned)
        tlsEntryRelease(g_RmApiLock.tlsEntryId);
}

// Preserve the caller return address recorded by the release trace, even
// if the common release body is not inlined. The public path still owns a
// TLS reference by contract and retains the real tlsEntryRelease assertions.
NV_NOINLINE void
rmapiLockRelease(void)
{
    _rmapiLockReleaseOwned(NV_TRUE, (NvUPtr)NV_RETURN_ADDRESS());
}

// This private call boundary records the actual failed acquire site just
// as the former call to rmapiLockRelease() did. Never used by public release.
static NV_NOINLINE void
_rmapiLockReleaseWithoutTls(void)
{
    _rmapiLockReleaseOwned(NV_FALSE, (NvUPtr)NV_RETURN_ADDRESS());
}

NvBool
rmapiLockIsOwner(void)""",
            "release only acquired TLS and preserve public and failed-acquire trace callers")
    # All below is raw-only. The real catalogue and original normal shutdown
    # remain byte-for-byte upstream. No signed fixture reaches these paths.
    replace('#include "rmapi_lock_boot.h"\n',
            '#include "rmapi_lock_boot.h"\n#include "rmapi_cache_os.h"\n'
            '#include "server_boot.h"\n#include "gpu_lock_boot.h"\n'
            '#include "rm_locks_boot.h"\n#include "platform_os.h"\n',
            "raw startup-only actual ownership observers")
    replace("""// from rmapi_stubs.c
void rmapiInitStubInterface(RM_API *pRmApi);""",
            """// Never treat zero GPU locks, or a pointer in g_pSys alone, as an
// exclusion mechanism. The future native loader must supply a real
// startup-exclusive receipt spanning the entire synchronous init/unwind.
static NvBool _nekoStartupParents(const void *actualSys)
{
    OBJSYS *pSys = SYS_GET_INSTANCE();
    if (!pSys || pSys != actualSys ||
        !neko_nv_full_rm_startup_exclusive(actualSys) ||
        !portIsInitialized() || !neko_nv_can_sleep() ||
        !neko_nv_registry_native_generation() || !neko_nv_tls_native_ready() ||
        !neko_nv_thread_native_ready() || !neko_nv_rm_locks_native_owned() ||
        !neko_nv_gpu_lock_native_empty_ready())
        return NV_FALSE;

    // Observe the *actual* untouched GPU-manager registration/attachment
    // records, never acquire a fictitious zero-GPU lock to serialize them.
    OBJGPUMGR *pMgr = SYS_GET_GPUMGR(pSys);
    if (!pMgr || !pMgr->probedGpusLock || !pMgr->pChildListMutex ||
        pMgr->numGpuHandles || pMgr->gpuAttachCount || pMgr->gpuAttachMask ||
        pMgr->deviceCount || pMgr->gpuMonolithicRmMask ||
        pMgr->persistentSwStateGpuMask || pMgr->powerDisconnectedGpuCount)
        return NV_FALSE;
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(pMgr->probedGpus); ++i)
        if (pMgr->probedGpus[i].gpuId != NV0000_CTRL_GPU_INVALID_ID ||
            pMgr->probedGpus[i].pOsRmCaps)
            return NV_FALSE;
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(pMgr->gpuHandleIDList); ++i)
        if (pMgr->gpuHandleIDList[i].pGpu ||
            pMgr->gpuHandleIDList[i].gpuInstance != NV_MAX_DEVICES)
            return NV_FALSE;
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(pMgr->pGpuGrpTable); ++i)
        if (pMgr->pGpuGrpTable[i] || pMgr->gpuInstMaskTable[i])
            return NV_FALSE;
    return NV_TRUE;
}

static NvBool _nekoSideStorageCold(void)
{
    return _nekoLockBytesZero(&g_clientListBehindGpusLock, sizeof(g_clientListBehindGpusLock)) &&
           _nekoLockBytesZero(&g_userInfoList, sizeof(g_userInfoList)) &&
           _nekoLockBytesZero(&g_osInfoList, sizeof(g_osInfoList));
}

static NvBool _nekoEmptyList(const NonIntrusiveList *pList,
                             PORT_MEM_ALLOCATOR *pAllocator, NvU32 valueSize)
{
    return pAllocator && pList->pAllocator == pAllocator &&
           pList->valueSize == valueSize &&
           pList->base.nodeOffset == (NvS32)(0 - sizeof(ListNode)) &&
           !pList->base.pHead && !pList->base.pTail && !pList->base.count;
}

static NvBool _nekoSideStorageEmptyOwned(void)
{
    PORT_MEM_ALLOCATOR *pAllocator = g_resServ.pAllocator;
    const MultimapBase *pMap = &g_osInfoList.real.base;
    return _nekoEmptyList(&g_clientListBehindGpusLock.real, pAllocator, sizeof(RmClient *)) &&
           _nekoEmptyList(&g_userInfoList.real, pAllocator, sizeof(UserInfo *)) &&
           pMap->map.pAllocator == pAllocator &&
           pMap->map.valueSize == sizeof(OsInfoMapSubmap) &&
           pMap->map.base.nodeOffset == (NvS32)(0 - sizeof(MapNode)) &&
           pMap->multimapNodeOffset == NV_OFFSETOF(OsInfoMapLeaf, node) &&
           pMap->itemSize == sizeof(RmClient *) && !pMap->map.base.pRoot &&
           !pMap->map.base.count && !pMap->itemCount;
}

static NvBool _nekoRmapiStartupCold(void)
{
    return !g_bResServInit && neko_nv_rmapi_lock_native_idle() &&
           neko_nv_rmapi_cache_native_idle() && neko_nv_server_storage_cold(&g_resServ) &&
           _nekoSideStorageCold() && _nekoLockBytesZero(g_RmApiList, sizeof(g_RmApiList));
}

static NvBool _nekoRmapiNativeLockOwned(void)
{
    return nekoRmapiLockOwned && g_RmApiLock.pLock &&
           _nekoValidDynamicId(g_RmApiLock.tlsEntryId);
}

// At an exact exclusive startup/rollback boundary only. No external
// owner, issuer, TLS entry or API-lock ownership is synthesized here.
static NvBool _nekoRmapiNativeLockUnheld(void)
{
    if (!_nekoRmapiNativeLockOwned() ||
        g_RmApiLock.threadId != ~(NvU64)0 || g_RmApiLock.contentionCount ||
        tlsEntryGet(g_RmApiLock.tlsEntryId) != NvP64_NULL ||
        !portSyncRwLockAcquireWriteConditional(g_RmApiLock.pLock))
        return NV_FALSE;
    portSyncRwLockReleaseWrite(g_RmApiLock.pLock);
    return NV_TRUE;
}

static void _nekoStartupInvalid(void)
{
    NV_ASSERT_FAILED("actual RMAPI startup ownership is inconsistent or uncertain");
    neko_nv_bugcheck(NV_ERR_INVALID_STATE);
}

static void _nekoRetireEmptyServer(const void *actualSys)
{
    if (!_nekoStartupParents(actualSys) || !_nekoSideStorageCold() ||
        !neko_nv_server_storage_empty(&g_resServ) ||
        !neko_nv_rmapi_cache_native_empty_owned() || !_nekoRmapiNativeLockUnheld())
        _nekoStartupInvalid();
    NV_STATUS status = serverDestruct(&g_resServ);
    if (status != NV_OK || !neko_nv_server_storage_cold(&g_resServ))
        _nekoStartupInvalid();
}

static void _nekoRetireEmptyCache(const void *actualSys)
{
    if (!_nekoStartupParents(actualSys) || !_nekoSideStorageCold() ||
        !neko_nv_server_storage_cold(&g_resServ) ||
        !neko_nv_rmapi_cache_native_empty_owned() || !_nekoRmapiNativeLockUnheld())
        _nekoStartupInvalid();
    rmapiControlCacheFree();
    if (!neko_nv_rmapi_cache_native_idle())
        _nekoStartupInvalid();
}

static void _nekoRetireStartupLock(const void *actualSys)
{
    if (!_nekoStartupParents(actualSys) || !_nekoSideStorageCold() ||
        !neko_nv_server_storage_cold(&g_resServ) || !neko_nv_rmapi_cache_native_idle() ||
        !_nekoRmapiNativeLockUnheld())
        _nekoStartupInvalid();
    _rmapiLockFree();
    if (!neko_nv_rmapi_lock_native_idle())
        _nekoStartupInvalid();
}

int neko_nv_rmapi_empty_owned(const void *actualSys)
{
    // The caller may hold the genuine API write lock while proving the
    // real startup client absent. This observation itself never locks.
    return _nekoStartupParents(actualSys) && g_bResServInit &&
           _nekoRmapiNativeLockOwned() &&
           g_resServ.clientHandleBase == RS_CLIENT_HANDLE_BASE &&
           neko_nv_server_storage_empty(&g_resServ) &&
           neko_nv_rmapi_cache_native_empty_owned() && _nekoSideStorageEmptyOwned();
}

void neko_nv_rmapi_shutdown_empty_owned(const void *actualSys)
{
    // Only the actual pre-admission failed SYS path may retire this real
    // empty owner. Nonempty or unknown users are never freed speculatively.
    if (!neko_nv_rmapi_empty_owned(actualSys) || !_nekoRmapiNativeLockUnheld())
        _nekoStartupInvalid();

    // All three actual side containers borrow the server allocator. They
    // must retire before it. The original destructors leave type metadata;
    // clear it only after the real corresponding empty destruction.
    listDestroy(&g_clientListBehindGpusLock);
    listDestroy(&g_userInfoList);
    multimapDestroy(&g_osInfoList);
    if (!_nekoSideStorageEmptyOwned())
        _nekoStartupInvalid();
    portMemSet(&g_clientListBehindGpusLock, 0, sizeof(g_clientListBehindGpusLock));
    portMemSet(&g_userInfoList, 0, sizeof(g_userInfoList));
    portMemSet(&g_osInfoList, 0, sizeof(g_osInfoList));

    _nekoRetireEmptyServer(actualSys);
    _nekoRetireEmptyCache(actualSys);
    _nekoRetireStartupLock(actualSys);
    // No admitted users or real owners remain. Never erase a live table.
    portMemSet(g_RmApiList, 0, sizeof(g_RmApiList));
    g_bResServInit = NV_FALSE;
    if (!_nekoStartupParents(actualSys) || !_nekoRmapiStartupCold())
        _nekoStartupInvalid();
}

// from rmapi_stubs.c
void rmapiInitStubInterface(RM_API *pRmApi);""",
            "raw actual startup-exclusive prerequisite and empty-owned stage inverses")
    replace("""    NV_ASSERT(!g_bResServInit);

    status = _rmapiLockAlloc();""",
            """    OBJSYS *pSys = SYS_GET_INSTANCE();
    NV_ASSERT(!g_bResServInit);
    // The sole pinned caller already owns earlier SYS stages. A dirty
    // receipt there cannot be returned to its original unsafe unwind.
    if (!pSys && _nekoRmapiStartupCold())
        return NV_ERR_NOT_READY;
    if (!_nekoStartupParents(pSys) || !_nekoRmapiStartupCold())
        _nekoStartupInvalid();

    status = _rmapiLockAlloc();""",
            "require actual fresh whole-root startup ownership before first RMAPI mutation")
    replace("""    serverSetClientHandleBase(&g_resServ, RS_CLIENT_HANDLE_BASE);

    listInit""",
            """    if (!_nekoStartupParents(pSys) || !neko_nv_server_storage_empty(&g_resServ))
        _nekoStartupInvalid();
    // Keep the genuine upstream operation and catalogue. The real API
    // top-lock acquisition can fail; do not publish interfaces on refusal.
    status = serverSetClientHandleBase(&g_resServ, RS_CLIENT_HANDLE_BASE);
    if (status != NV_OK)
        goto failed_free_server;
    if (g_resServ.clientHandleBase != RS_CLIENT_HANDLE_BASE)
    {
        status = NV_ERR_INVALID_STATE;
        goto failed_free_server;
    }

    listInit""",
            "propagate actual server handle-base status and verify expected configured field")
    replace("""    g_bResServInit = NV_TRUE;

    return NV_OK;

failed_free_cache:
        rmapiControlCacheFree();
failed_free_lock:
        _rmapiLockFree();
failed:
    return status;""",
            """    if (!_nekoStartupParents(pSys) || !neko_nv_server_storage_empty(&g_resServ) ||
        !neko_nv_rmapi_cache_native_empty_owned() || !_nekoSideStorageEmptyOwned() ||
        !_nekoRmapiNativeLockUnheld())
        _nekoStartupInvalid();
    g_bResServInit = NV_TRUE;

    return NV_OK;

failed_free_server:
    // No side container or interface has yet been initialized. Retire only
    // a real successful empty server, then actual cache and lock owners.
    _nekoRetireEmptyServer(pSys);
failed_free_cache:
    _nekoRetireEmptyCache(pSys);
failed_free_lock:
    _nekoRetireStartupLock(pSys);
failed:
    if (!_nekoStartupParents(pSys) || !_nekoRmapiStartupCold())
        _nekoStartupInvalid();
    return status;""",
            "verify actual reached-stage rollback and commit only genuine initialized owners")
    return source, changes


def generate(source, out, verify):
    for relative, expected in EVIDENCE.items():
        if digest((source / relative).read_bytes()) != expected:
            raise RuntimeError(f"pinned {VERSION} RM API lock evidence checksum mismatch: {relative}")
    original_path = source / RELATIVE
    original = original_path.read_bytes()
    actual = digest(original)
    if actual != EXPECTED:
        raise RuntimeError(f"pinned {VERSION} source checksum mismatch: {RELATIVE}")
    if (out / "rmapi.c").resolve() == original_path.resolve():
        raise RuntimeError("refuse to alter original vendor source")
    patched, changes = derive(original.decode("utf-8"))
    derivative = patched.encode("utf-8")
    result = {"vendor_version": VERSION,
              "purpose": "native RM API lock lifecycle; raw-only actual native lock unwind and exclusive empty-owned startup rollback",
              "generator_sha256": digest(Path(__file__).read_bytes()),
              "evidence_inputs": EVIDENCE,
              "raw_tls_acquire_failure": {"runtime_proved": False,
                  "limitation": "source and compile only; no actual full SYS or API lock acquisition in the signed fixture"},
              "raw_rmapi_startup_rollback": {"runtime_proved": False,
                  "required_future_gate": "neko_nv_full_rm_startup_exclusive",
                  "limitation": "source and compile only; actual complete catalogue retained, no full SYS/client execution; normal rmapiShutdown unchanged"},
              "units": [{"original": RELATIVE, "original_sha256": actual,
                         "generated": "rmapi.c", "generated_sha256": digest(derivative),
                         "changes": changes}]}
    generated = {"rmapi.c": derivative,
                 "manifest.json": (json.dumps(result, indent=2, sort_keys=True) + "\n").encode("utf-8")}
    if verify:
        for name, content in generated.items():
            if (out / name).read_bytes() != content:
                raise RuntimeError(f"native RM API lock derivative/source manifest mismatch: {name}")
        print("verified exact pinned native RM API lock lifecycle derivative")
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
