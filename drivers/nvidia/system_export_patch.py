#!/usr/bin/env python3
"""Source-bound native system memory-export cache storage lifecycle.

Only the two actual cache storage fields participate in the typed helper.
The actual export-client AllocWithHandle/Free operations, counter, access
rules, NVOC classes and resource catalogue remain upstream. The original
osRmInitRm failure boundary (also used by the raw OS-init audit) is intact.
A private typed empty fixture never publishes or constructs OBJSYS.
The subsequent raw-only early child-failure ownership correction does not
change earlier ownership. Raw-only late failure after successful RMAPI
initialization also preserves actual exclusive startup ownership through
verified export-client and parent retirement. The full startup gate is
intentionally unresolved; no full system construction is executed.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
ORIGINAL = "src/kernel/core/system.c"
EXPECTED = "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29"
EVIDENCE = {
    "generated/g_system_nvoc.h": "37d1deed2d3154df4b45785154991c77f7aa272b94d9c247d07124141182be77",
    # Actual generated OBJSYS construction initializes all storage to zero.
    "generated/g_system_nvoc.c": "d1880d86731f0df26e9d9736a2961a922e6adb32e59da6b74b4b9c8104f99a52",
    "src/libraries/containers/multimap.c": "76a1b6b323b7c1a183d3860cb3930dadb688ce545f8700e55ce58047f72827e7",
    "src/libraries/containers/map.c": "40c3f3906053a4f13dd43bd9d03a079428d8c5346fabd7f399c9402dd9d2d77c",
    # Actual consumers own pData/export clients separately from cache nodes.
    "src/kernel/mem_mgr/mem_export.c": "5e65d8a8d3965e5d2fe998ebbc9e1b9bc91d30b81a4d5a2c338d63fdf386b21c",
    # Raw-only early child failure: original generated parent unlink/free,
    # immutable static config, actual capability registration/unregister,
    # declared original cap-root identity, and the exact empty trace macros.
    "generated/g_object_nvoc.c": "a2fda394bc0ca25a93c041b57492521c1d07dfb0adfd4a0198662866ce07ad9a",
    "src/libraries/nvoc/src/runtime.c": "2ec8b55992388d74a8e11058f6d4aea8011f9905e21b9add850f3aa52c6109a1",
    "inc/kernel/diagnostics/tracer.h": "1d931af25a26549a9a45dfe9cbd9320fcb48e44e7cd3e478bced76cc1dbd213d",
    "arch/nvalloc/unix/src/os.c": "b773ec615228c5bc8188b14ec69036e47b55e83c60c6deaf23f5514eb77328c5",
    # Actual nv.h selected by the native vendor compile include order.
    "arch/nvalloc/unix/include/nv.h": "3af6bbd7e441bc4b7de6c3ae01651f6e5044aa96198c281d11c09062e61443d8",
    "../../kernel-open/common/inc/nv.h": "d662d734a90790fbdf0a2ae2562ab06fb31427f6c3e8f3aca89ae74fcc42f75a",
    # Raw late failure: actual kernel-client allocation/free and reached parent stages.
    "src/libraries/tls/tls.c": "93616683de4ac1c51d458c7c3f25f7ecee3ddae06e3c22e2bae7a84fd61c8f9c",
    "src/kernel/diagnostics/nvlog.c": "03c9b5a1d79ded64b53f2fd069d2e20a9ecb889ec6f89f1d18ff851482c1c624",
    "inc/libraries/nvlog/nvlog.h": "c1646a10fc1ba59c08fbf4403fa4199c7ed4f76e590ef7a1b3d30274427daa82",
    "src/kernel/platform/cpu.c": "a7e96f291b99c67d535473447871e36fdce48496cf1880b746d3f6a6c558555a",
    "src/kernel/os/os_init.c": "4ad9881215cd1ca5dd814ad4568a55008f2920fd3c0c5b642c3403de4ed6d287",
    "inc/kernel/core/thread_state.h": "f53c235fb50f681d54e8bd90b39fffd044757156f8ee163af9d022faa87c1ca0",
    "src/kernel/rmapi/rmapi_finn.c": "145093f64a5f05eceef22945e68076f96b89ffea7e76f3a8780f238664a1e0b9",
    "src/kernel/rmapi/client_resource.c": "47242cc34a3243996de7307bbc5c917a1f81361db7c43cf5065722ed55805c8a",
    "src/libraries/resserv/src/rs_resource.c": "3d12bd6b6fe779c96820536bd2191baacbdf77499c95399912b30683739068e0",
    "inc/kernel/rmapi/client_resource.h": "20cf555a8f3d1b6ded94cb0721ca2796e3e8f4c98d67a2f10730513893aa6b94",
    "inc/libraries/containers/map.h": "a558fd93b36e8dfbd64d8ec6d54643b762cb499ff92aeb7de646cd6daebfc4a2",
    "src/kernel/rmapi/rmapi.c": "3d58ca588e3724726c0f8c896e2f23b83d4e0a0fed95ea6aa72de521f9061146",
    "src/kernel/rmapi/alloc_free.c": "8286269c4e0976e412edb49d26ed01012c5b97549e4b714843824fefea2c4e2a",
    "src/kernel/rmapi/client.c": "354fe72957311759894dde4a68f566f811b39d17717fa58c0a82e57f5e94a347",
    "src/kernel/rmapi/param_copy.c": "dc531fc5b24ed724034d5550ab9ef35bb83e763d6186d8faef6170ba01933dc5",
    "src/kernel/rmapi/entry_points.h": "0ab351520f42e7dc9006bd57cc4b69faa9da501dd093adb6c85c611caefa8177",
    "src/kernel/rmapi/resource_list.h": "016712d5f7f8af20ca9a02caefe22e39200872b7a055ceb773bfc23a9b688235",
    "src/libraries/resserv/src/rs_server.c": "05686ef2fd24b3744c958b6ff0826376cfef42d64076243eda1b2c22c5c5f48d",
    "src/libraries/resserv/src/rs_client.c": "84d19974a66cedc86d828bafc000e551b9db15412a4266a262734f4f1565636c",
    "generated/g_rs_server_nvoc.h": "2fcdb72126a3c3962dd7a269b8115e3f2c342293a9b08ec208076ecc275d9086",
    "generated/g_rs_client_nvoc.h": "e5ed7021efc08b87c090ee4c8aacbdb571310542841cbee6427960212783d53a",
    "generated/g_rs_resource_nvoc.h": "f55109769342a8531ffcd322e1b430be99ef63e495ae3de51f48cb582fef0695",
    "generated/g_client_nvoc.h": "6141d1de010537e6590afe4bd8990ec28cddd2eb55d83d0bdd763816c1fd08db",
    "generated/g_client_resource_nvoc.h": "2f157322c7a1fdbe0fbef73f86816c24d3d57fd785e661680a2af66dbe452857",
    "generated/g_resserv_nvoc.h": "8e68935bd6fb1544e494070b1c1c1203c716431d7bc4773528007ed3f96e032e",
    "src/kernel/diagnostics/op_event_log.c": "e7f1d04005b56a6e0b206e036b1e36315c86eaa50c4d7b99edf425514b5b5aa0",
    "src/kernel/core/thread_state.c": "bf8738910a40463632d1ffb42d63689318152858e228ca9376b6d3ddbba569de",
    "src/kernel/core/locks_common.c": "ad3b81b1a07b7248d894439ed4e749c3a6b28b9c6b9391e93407c1b5dd08a5f0",
    "src/kernel/core/locks.c": "5fe7602495678926921119c3c69a03b4febc243fc53e7e52000bc661a3a5ee62",
    "arch/nvalloc/unix/src/osinit.c": "5553d4ec16eccf46a1a3da16b0396e576ffd3c5bb7073a66b73c0c863a780847",
    "arch/nvalloc/unix/src/registry.c": "aaf57cff951cf235a9a1a0a62592a00f1b8f08157a74b4f1b738d8180c908485",
    "arch/nvalloc/unix/include/osapi.h": "1b022b455f5cba3c3f51b65ba3f33a09200ad81c5105b49ccc0de4da1ba4c902",
    "src/libraries/containers/list.c": "3758b82c26dd95daa47be41a6bbe9ffb690b417d1599182b5fdc77fd6e298edc",
    "inc/libraries/containers/list.h": "1a9d50463b9356fd4e90feda7412e02b9577b07c9e232c8f218da0c037bc58d2",
    "inc/libraries/containers/multimap.h": "9425b606882c48d145652a99ba83cdc2e1155f49979eea08b05a028d4df1502e",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def derive(source):
    changes = []

    def replace(old, new, name):
        nonlocal source
        if source.count(old) != 1:
            raise RuntimeError(f"exact pinned system fragment missing or ambiguous: {name}")
        changes.append(name)
        source = source.replace(old, new, 1)

    replace('#include "core/system.h"\n',
            '#include "core/system.h"\n#include "sys_export_cache_boot.h"\n'
            '#include "platform_os.h"\n#include "port.h"\n'
            '#include <nv.h>\n#include "caps_os.h"\n',
            "private typed native cache storage and actual capability root declarations")
    old = """static void
_sysDestroyMemExportCache(OBJSYS *pSys)
{
    if (pSys->pSysMemExportModuleLock != NULL)
    {
        portSyncRwLockDestroy(pSys->pSysMemExportModuleLock);
        pSys->pSysMemExportModuleLock = NULL;
    }

    NV_ASSERT(multimapCountItems(&pSys->sysMemExportCache) == 0);

    multimapDestroy(&pSys->sysMemExportCache);
}

static NV_STATUS
_sysInitMemExportCache(OBJSYS *pSys)
{
    multimapInit(&pSys->sysMemExportCache, portMemAllocatorGetGlobalNonPaged());

    pSys->pSysMemExportModuleLock =
                    portSyncRwLockCreate(portMemAllocatorGetGlobalNonPaged());
    if (pSys->pSysMemExportModuleLock == NULL)
    {
        _sysDestroyMemExportCache(pSys);
        return NV_ERR_NO_MEMORY;
    }

    return NV_OK;
}"""
    new = """// Actual vendor-generated typed storage only, never a synthetic OBJSYS.
// This private fixture is not reachable by any memory-export operation.
static SYS_MEM_EXPORT_CACHE nekoSysExportFixtureCache;
static PORT_RWLOCK *nekoSysExportFixtureLock;

static NvBool
_nativeSysExportCacheCold(const SYS_MEM_EXPORT_CACHE *pCache, PORT_RWLOCK *pLock)
{
    const NvU8 *pBytes = (const NvU8 *)pCache;
    NvLength i;
    if (pLock != NULL)
        return NV_FALSE;
    // The pinned generated OBJSYS constructor zero-initializes its fields;
    // the exact same typed private storage starts cold. Only a genuinely
    // retired owner is cleared for restart.
    for (i = 0; i < sizeof(*pCache); ++i)
        if (pBytes[i] != 0)
            return NV_FALSE;
    return NV_TRUE;
}

static NvBool
_nativeSysExportCacheInitializedEmpty(const SYS_MEM_EXPORT_CACHE *pCache)
{
    PORT_MEM_ALLOCATOR *pAllocator = portMemAllocatorGetGlobalNonPaged();
    return pAllocator && pCache->real.base.map.pAllocator == pAllocator &&
           pCache->real.base.itemSize == sizeof(SysMemExportCacheEntry) &&
           pCache->real.base.multimapNodeOffset == NV_OFFSETOF(SYS_MEM_EXPORT_CACHELeaf, node) &&
           pCache->real.base.map.valueSize == sizeof(SYS_MEM_EXPORT_CACHESubmap) &&
           pCache->real.base.map.base.nodeOffset == (NvS32)(0 - sizeof(MapNode)) &&
           !pCache->real.base.map.base.pRoot && !pCache->real.base.map.base.count &&
           !pCache->real.base.itemCount;
}

static NvBool
_nativeSysExportCacheRetire(SYS_MEM_EXPORT_CACHE *pCache, PORT_RWLOCK **ppLock,
                            NvBool partial)
{
    // system.c's original failed path calls this stage even when never
    // constructed, and after the constructor has already rolled back.
    if (_nativeSysExportCacheCold(pCache, *ppLock))
        return !partial;

    // Count zero is not proof that export clients, invalidated cache
    // entries' pData or producers are retired. Full loader quiescence is
    // a separate prerequisite. Do not destroy a visible nonempty cache
    // or unknown storage, or assume a missing live lock is owned.
    if (!portIsInitialized() || !neko_nv_can_sleep() ||
        !_nativeSysExportCacheInitializedEmpty(pCache) ||
        ((*ppLock == NULL) != partial))
        return NV_FALSE;

    if (*ppLock != NULL)
    {
        // A visible live holder is inconsistent with retired admission.
        // This check is not a substitute for the full caller's quiescence.
        if (!portSyncRwLockAcquireWriteConditional(*ppLock))
            return NV_FALSE;
        portSyncRwLockReleaseWrite(*ppLock);
        portSyncRwLockDestroy(*ppLock);
        *ppLock = NULL;
    }

    // Actual original destruction. Never visit an export entry or pData.
    NV_ASSERT(multimapCountItems(pCache) == 0);
    multimapDestroy(pCache);
    portMemSet(pCache, 0, sizeof(*pCache)); // already retired metadata only
    return _nativeSysExportCacheCold(pCache, *ppLock);
}

static NV_STATUS
_nativeSysExportCacheInit(SYS_MEM_EXPORT_CACHE *pCache, PORT_RWLOCK **ppLock)
{
    if (!_nativeSysExportCacheCold(pCache, *ppLock))
        return NV_ERR_STATE_IN_USE;
    if (!portIsInitialized() || !neko_nv_can_sleep())
        return NV_ERR_INVALID_STATE;
    PORT_MEM_ALLOCATOR *pAllocator = portMemAllocatorGetGlobalNonPaged();
    if (pAllocator == NULL)
        return NV_ERR_INVALID_STATE;

    // Exact original real container constructor and RW lock allocation.
    multimapInit(pCache, pAllocator);
    *ppLock = (pCache == &nekoSysExportFixtureCache &&
               ppLock == &nekoSysExportFixtureLock &&
               neko_nv_sys_export_cache_alloc_fault()) ?
              NULL : portSyncRwLockCreate(pAllocator);
    if (*ppLock == NULL)
    {
        if (!_nativeSysExportCacheRetire(pCache, ppLock, NV_TRUE))
            return NV_ERR_INVALID_STATE;
        return NV_ERR_NO_MEMORY;
    }

    return NV_OK;
}

static void
_sysDestroyMemExportCache(OBJSYS *pSys)
{
    // Original caller is void and cannot propagate an error. Fail closed
    // on objectively inconsistent storage instead of destroying the lock
    // ahead of nonempty clients or returning to parent teardown.
    if (!_nativeSysExportCacheRetire(&pSys->sysMemExportCache,
                                     &pSys->pSysMemExportModuleLock, NV_FALSE))
    {
        NV_ASSERT_FAILED("memory-export cache storage not retired");
        neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    }
}

static NV_STATUS
_sysInitMemExportCache(OBJSYS *pSys)
{
    // A production duplicate is an inconsistent full-root lifecycle. The
    // original common failure label would otherwise destroy a prior owner.
    if (!_nativeSysExportCacheCold(&pSys->sysMemExportCache, pSys->pSysMemExportModuleLock))
    {
        NV_ASSERT_FAILED("memory-export cache construction requires cold storage");
        neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    }
    NV_STATUS status = _nativeSysExportCacheInit(&pSys->sysMemExportCache,
                                                 &pSys->pSysMemExportModuleLock);
    if (status != NV_OK &&
        !_nativeSysExportCacheCold(&pSys->sysMemExportCache, pSys->pSysMemExportModuleLock))
    {
        NV_ASSERT_FAILED("memory-export cache constructor left an uncertain owner");
        neko_nv_bugcheck(status);
    }
    return status;
}

/* Private local typed fixture. All mutable entry points require the exact
 * serialized prepublication caller; no pointer, export identifier, client
 * object, resource or permission is made available to another consumer. */
int neko_nv_sys_export_cache_fixture_cold(void)
{
    return _nativeSysExportCacheCold(&nekoSysExportFixtureCache, nekoSysExportFixtureLock);
}

int neko_nv_sys_export_cache_fixture_live(void)
{
    return neko_nv_sys_export_cache_fixture_allowed() && nekoSysExportFixtureLock &&
           _nativeSysExportCacheInitializedEmpty(&nekoSysExportFixtureCache);
}

uint32_t neko_nv_sys_export_cache_fixture_init(void)
{
    if (!neko_nv_sys_export_cache_fixture_allowed())
        return NV_ERR_INVALID_STATE;
    return _nativeSysExportCacheInit(&nekoSysExportFixtureCache, &nekoSysExportFixtureLock);
}

int neko_nv_sys_export_cache_fixture_duplicate(void)
{
    if (!neko_nv_sys_export_cache_fixture_live())
        return 0;
    PORT_RWLOCK *pOriginalLock = nekoSysExportFixtureLock;
    return neko_nv_sys_export_cache_fixture_init() == NV_ERR_STATE_IN_USE &&
           nekoSysExportFixtureLock == pOriginalLock &&
           neko_nv_sys_export_cache_fixture_live();
}

int neko_nv_sys_export_cache_fixture_lock_check(void)
{
    if (!neko_nv_sys_export_cache_fixture_live())
        return 0;
    PORT_RWLOCK *pLock = nekoSysExportFixtureLock;
    if (!portSyncRwLockAcquireReadConditional(pLock))
        return 0;
    NvBool writer = portSyncRwLockAcquireWriteConditional(pLock);
    if (writer)
        portSyncRwLockReleaseWrite(pLock);
    portSyncRwLockReleaseRead(pLock);
    if (writer || !portSyncRwLockAcquireWriteConditional(pLock))
        return 0;
    NvBool reader = portSyncRwLockAcquireReadConditional(pLock);
    if (reader)
        portSyncRwLockReleaseRead(pLock);
    portSyncRwLockReleaseWrite(pLock);
    return !reader && neko_nv_sys_export_cache_fixture_live();
}

int neko_nv_sys_export_cache_fixture_free(void)
{
    return neko_nv_sys_export_cache_fixture_allowed() &&
           _nativeSysExportCacheRetire(&nekoSysExportFixtureCache,
                                        &nekoSysExportFixtureLock, NV_FALSE);
}"""
    replace(old, new, "actual typed cache storage construction/rollback/retirement, shared private empty fixture")
    replace("""    g_pSys = pSys;

    RMTRACE_INIT();""",
            """    // Serialized single actual full-root lifetime. Never replace or
    // adopt an earlier SYS singleton at entry.
    if (g_pSys != NULL)
    {
        NV_ASSERT_FAILED("system constructor already has an actual SYS owner");
        neko_nv_bugcheck(NV_ERR_STATE_IN_USE);
    }
    g_pSys = pSys;

    RMTRACE_INIT();""",
            "raw-only prior SYS singleton invariant before original assignment")
    replace("""    status = _sysCreateChildObjects(pSys);
    if (status != NV_OK)
    {
        goto failed;
    }""",
            """    // Before the child stage the original generated SYS is zeroed,
    // and the trace/static-config steps have acquired none of the later
    // registries, locks, thread database, RMAPI or export/event storage.
    nv_cap_t *pCapsRoot = nvidia_caps_root;
    status = _sysCreateChildObjects(pSys);
    if (status != NV_OK)
    {
        // The failed generated child has its own real constructor unwind.
        // Earlier successful children still belong to this exact SYS.
        // Preserve the original reverse cleanup while SYS is still live;
        // never call later-stage destructors that were not entered.
        if (g_pSys != pSys)
        {
            NV_ASSERT_FAILED("early system child failure lost its actual SYS owner");
            neko_nv_bugcheck(NV_ERR_INVALID_STATE);
        }
        _sysDeleteChildObjects(pSys);
        if (g_pSys != pSys || pSys->pOsRmCaps != NULL ||
            objGetChild(staticCast(pSys, Object)) != NULL ||
            nvidia_caps_root != pCapsRoot)
        {
            NV_ASSERT_FAILED("early system child rollback left uncertain actual ownership");
            neko_nv_bugcheck(NV_ERR_INVALID_STATE);
        }

        // The generated caller still owns this object until its original
        // failure return frees it. Clear only our verified singleton.
        g_pSys = NULL;

        // The actual native root-only verifier must see no live SYS. If
        // a root existed, verify its genuine root VFS generation,
        // empty descendants and absence of any temporary system owner.
        // Original osRmCapRegisterSys cannot allocate if no root exists.
        if (pCapsRoot != NULL && !neko_nv_caps_root_check())
        {
            NV_ASSERT_FAILED("early system child rollback left capability ownership uncertain");
            neko_nv_bugcheck(NV_ERR_INVALID_STATE);
        }

        // Exact pinned trace macros are empty; retain paired semantics.
        RMTRACE_DESTROY();
        RMTRACE_DESTROY_NEW();
        return status;
    }""",
            "raw-only early child failure retires actual owned children/capability descendants before original status return")
    # The future native loader must keep this real owner receipt from
    # actual generated SYS construction through all late rollback/return.
    # No satisfying provider exists in the signed probe or this derivative.
    replace('#include "caps_os.h"\n',
            '#include "caps_os.h"\n#include "rmapi_lock_boot.h"\n'
            '#include "rmapi_cache_os.h"\n#include "server_boot.h"\n'
            '#include "registry_boot.h"\n#include "native_init_patch.h"\n'
            '#include "gpu_lock_boot.h"\n#include "rm_locks_boot.h"\n'
            '#include "oplog_boot.h"\n#include "rmapi/client_resource.h"\n'
            '#include "rmapi/rmapi.h"\n#include "src/kernel/rmapi/entry_points.h"\n'
            '#include <osapi.h>\n',
            "raw late actual owner, parent and upstream API declarations")
    replace("""    g_pSys = pSys;

    RMTRACE_INIT();""",
            """    if (!pSys || !neko_nv_full_rm_startup_exclusive(pSys))
    {
        NV_ASSERT_FAILED("full system startup-exclusive owner absent");
        neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    }
    g_pSys = pSys;

    RMTRACE_INIT();""",
            "raw constructor requires future actual startup-exclusive receipt before mutation")
    replace("""    NV_STATUS          status;
    NvU32              sec = 0;
    NvU32              uSec = 0;""",
            """    NV_STATUS          status;
    NvU32              sec = 0;
    NvU32              uSec = 0;
    uint64_t           registryGeneration = 0;
    NvBool             exportCacheOwned = NV_FALSE;
    NvBool             exportClientOwned = NV_FALSE;""",
            "local receipts for actual successful late export stages")
    replace("""    status = osRmInitRm();
    if (status != NV_OK)
        goto failed;

    _sysNvSwitchDetection(pSys);""",
            """    // The full OS stage creates its own global registry. Never
    // adopt a previously live registry or manufacture a generation.
    if (!neko_nv_full_rm_startup_exclusive(pSys) || g_pSys != pSys ||
        !neko_nv_registry_native_idle())
    {
        NV_ASSERT_FAILED("system OS stage requires actual cold registry");
        neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    }
    status = osRmInitRm();
    if (status != NV_OK)
        goto failed;

    registryGeneration = neko_nv_registry_native_generation();
    if (!registryGeneration || !neko_nv_full_rm_startup_exclusive(pSys) ||
        g_pSys != pSys)
    {
        NV_ASSERT_FAILED("system OS stage lost actual registry owner");
        neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    }

    _sysNvSwitchDetection(pSys);""",
            "capture actual registry generation only after original OS success")

    replace("""static NV_STATUS
_sysInitMemExportClient(OBJSYS *pSys)
{
    RM_API *pRmApi;
    NV_STATUS status;

    // Acquire lock to keep rmapiGetInterface() happy.
    status = rmapiLockAcquire(API_LOCK_FLAGS_NONE, RM_LOCK_MODULES_INIT);
    if (status != NV_OK)
        return status;

    pRmApi = rmapiGetInterface(RMAPI_GPU_LOCK_INTERNAL);

    status = pRmApi->AllocWithHandle(pRmApi, NV01_NULL_OBJECT,
                                     NV01_NULL_OBJECT, NV01_NULL_OBJECT,
                                     NV01_ROOT, &pSys->hSysMemExportClient,
                                     sizeof(pSys->hSysMemExportClient));

    rmapiLockRelease();

    return status;
}""",
            """// These are private late-startup observations only. A zero-GPU
// acquisition is not exclusion: the real future loader must already
// close all asynchronous producers and preserve the exact SYS receipt.
static NvBool _nativeLateSysOwner(OBJSYS *pSys, uint64_t generation)
{
    return pSys && g_pSys == pSys && generation &&
           neko_nv_full_rm_startup_exclusive(pSys) &&
           neko_nv_registry_native_generation() == generation &&
           portIsInitialized() && neko_nv_can_sleep();
}

static NvBool _nativeLateSysParents(OBJSYS *pSys, uint64_t generation)
{
    return _nativeLateSysOwner(pSys, generation) &&
           neko_nv_tls_native_ready() && neko_nv_thread_native_ready() &&
           neko_nv_rm_locks_native_owned() && neko_nv_gpu_lock_native_empty_ready();
}

static void _nativeLateSysInvalid(void)
{
    NV_ASSERT_FAILED("actual late SYS startup ownership inconsistent or uncertain");
    neko_nv_bugcheck(NV_ERR_INVALID_STATE);
}

static RM_API *_nativeExportApi(void)
{
    RM_API *pRmApi = rmapiGetInterface(RMAPI_GPU_LOCK_INTERNAL);
    if (!pRmApi || !pRmApi->bHasDefaultSecInfo ||
        pRmApi->defaultSecInfo.privLevel != RS_PRIV_LEVEL_KERNEL ||
        pRmApi->defaultSecInfo.paramLocation != PARAM_LOCATION_KERNEL ||
        pRmApi->defaultSecInfo.clientOSInfo || pRmApi->defaultSecInfo.pProcessToken ||
        !pRmApi->bTlsInternal || !pRmApi->bApiLockInternal || !pRmApi->bGpuLockInternal ||
        pRmApi->AllocWithHandle != rmapiAllocWithHandle || pRmApi->Free != rmapiFree)
        _nativeLateSysInvalid();
    return pRmApi;
}

static NvBool _nativeSoleExportClient(OBJSYS *pSys, uint64_t generation)
{
    // Same startup-exclusive owner and genuine API writer throughout:
    // no assumption that empty GPU-lock masks protect the side containers.
    if (!_nativeLateSysParents(pSys, generation) || !rmapiLockIsWriteOwner() ||
        !neko_nv_rmapi_cache_native_empty_owned() || !g_resServ.bConstructed ||
        !g_resServ.pAllocator || !g_resServ.pClientSortedList ||
        !g_resServ.pClientListLock || g_resServ.bPerClientLockDisabled ||
        serverGetClientCount(&g_resServ) != 1 || serverGetResourceCount(&g_resServ) != 1)
        return NV_FALSE;
    NvHandle h = pSys->hSysMemExportClient;
    if (!h || !serverIsClientInternal(&g_resServ, h))
        return NV_FALSE;

    // Actual complete bucket inventory and sole live, unheld client entry.
    // Check list geometry before obtaining the typed pointer.
    CLIENT_ENTRY *pEntry = NULL;
    for (NvU32 i = 0; i < RS_CLIENT_HANDLE_BUCKET_COUNT; ++i)
    {
        RsClientList *pBucket = &g_resServ.pClientSortedList[i];
        if (pBucket->real.base.nodeOffset != NV_OFFSETOF(CLIENT_ENTRY, node))
            return NV_FALSE;
        if (i != (h & RS_CLIENT_HANDLE_BUCKET_MASK))
        {
            if (pBucket->real.base.pHead || pBucket->real.base.pTail ||
                pBucket->real.base.count)
                return NV_FALSE;
            continue;
        }
        if (pBucket->real.base.count != 1 || !pBucket->real.base.pHead ||
            pBucket->real.base.pHead != pBucket->real.base.pTail)
            return NV_FALSE;
        pEntry = listHead(pBucket);
        if (!pEntry || pEntry->node.pPrev || pEntry->node.pNext ||
            pEntry->hClient != h || !pEntry->pLock || !pEntry->pClient ||
            pEntry->bPendingFree || pEntry->refCount != 1 ||
            pEntry->lockOwnerTid != ~(NvU64)0 || pEntry->lockReadOwnerCnt)
            return NV_FALSE;
    }

    RsClient *pClient = NULL;
    if (!pEntry || serverGetClientUnderLock(&g_resServ, h, &pClient) != NV_OK ||
        pClient != pEntry->pClient || pClient->hClient != h ||
        pClient->type != CLIENT_TYPE_KERNEL || !pClient->bActive || pClient->bDisabled ||
        pClient->pAllocator != g_resServ.pAllocator ||
        pClient->resourceMap.real.pAllocator != g_resServ.pAllocator ||
        pClient->resourceMap.real.valueSize != sizeof(RsResourceRef) ||
        pClient->resourceMap.real.base.nodeOffset != (NvS32)(0 - sizeof(MapNode)) ||
        !pClient->resourceMap.real.base.pRoot || mapCount(&pClient->resourceMap) != 1)
        return NV_FALSE;
    RmClient *pRmClient = dynamicCast(pClient, RmClient);
    if (!pRmClient || pRmClient->cachedPrivilege != RS_PRIV_LEVEL_KERNEL ||
        !(pRmClient->Flags & RMAPI_CLIENT_FLAG_RM_INTERNAL_CLIENT) ||
        pRmClient->bIsRootNonPriv || pRmClient->pOSInfo || pRmClient->pUserInfo ||
        pRmClient->pSecurityToken)
        return NV_FALSE;

    RsResourceRef *pRef = NULL;
    if (clientGetResourceRef(pClient, h, &pRef) != NV_OK || !pRef ||
        pRef->pClient != pClient || pRef->hResource != h || pRef->pParentRef ||
        pRef->depth || pRef->childRefMap.base.pRoot || pRef->childRefMap.base.count ||
        pRef->externalClassId != NV01_ROOT || pRef->internalClassId != classId(RmClientResource) ||
        (pRef->flags & RS_RESOURCE_REF_INVALIDATED) || !pRef->pResource ||
        pRef->pResource->pResourceRef != pRef ||
        !dynamicCast(pRef->pResource, RmClientResource))
        return NV_FALSE;

    // The real pinned kernel client registers key 0 even for NULL OSInfo.
    // Observe only the exact actual sole shadow entry, never assume empty
    // item count also proves absence of residual submaps.
    PORT_MEM_ALLOCATOR *pAllocator = g_resServ.pAllocator;
    const NonIntrusiveList *pShadow = &g_clientListBehindGpusLock.real;
    const NonIntrusiveList *pUsers = &g_userInfoList.real;
    const MultimapBase *pMap = &g_osInfoList.real.base;
    if (pShadow->pAllocator != pAllocator || pShadow->valueSize != sizeof(RmClient *) ||
        pShadow->base.nodeOffset != (NvS32)(0 - sizeof(ListNode)) ||
        pShadow->base.count != 1 || !pShadow->base.pHead ||
        pShadow->base.pHead != pShadow->base.pTail ||
        pShadow->base.pHead->pPrev || pShadow->base.pHead->pNext ||
        pUsers->pAllocator != pAllocator || pUsers->valueSize != sizeof(UserInfo *) ||
        pUsers->base.nodeOffset != (NvS32)(0 - sizeof(ListNode)) ||
        pUsers->base.count || pUsers->base.pHead || pUsers->base.pTail ||
        pMap->map.pAllocator != pAllocator ||
        pMap->map.valueSize != sizeof(OsInfoMapSubmap) ||
        pMap->map.base.nodeOffset != (NvS32)(0 - sizeof(MapNode)) ||
        pMap->multimapNodeOffset != NV_OFFSETOF(OsInfoMapLeaf, node) ||
        pMap->itemSize != sizeof(RmClient *) || !pMap->map.base.pRoot ||
        multimapCountSubmaps(&g_osInfoList) != 1 ||
        multimapCountItems(&g_osInfoList) != 1)
        return NV_FALSE;
    RmClient **ppShadow = listHead(&g_clientListBehindGpusLock);
    OsInfoMapSubmap *pSubmap = multimapFindSubmap(&g_osInfoList, 0);
    if (!ppShadow || *ppShadow != pRmClient || !pSubmap ||
        pSubmap->real.base.nodeOffset != NV_OFFSETOF(OsInfoMapLeaf, node.submapNode) ||
        !pSubmap->real.base.pRoot ||
        multimapCountSubmapItems(&g_osInfoList, pSubmap) != 1)
        return NV_FALSE;
    RmClient **ppOs = multimapFindItem(&g_osInfoList, 0, h);
    return ppOs && *ppOs == pRmClient && _nativeLateSysParents(pSys, generation) &&
           rmapiLockIsWriteOwner();
}

static NV_STATUS
_sysInitMemExportClient(OBJSYS *pSys, uint64_t generation)
{
    if (!_nativeLateSysParents(pSys, generation) || pSys->hSysMemExportClient ||
        !neko_nv_rmapi_empty_owned(pSys) || rmapiLockIsOwner())
        _nativeLateSysInvalid();

    // Original genuine API lock and exact internal kernel AllocWithHandle.
    NV_STATUS status = rmapiLockAcquire(API_LOCK_FLAGS_NONE, RM_LOCK_MODULES_INIT);
    if (status != NV_OK)
    {
        if (!_nativeLateSysParents(pSys, generation) || rmapiLockIsOwner() ||
            !neko_nv_rmapi_empty_owned(pSys))
            _nativeLateSysInvalid();
        return status;
    }
    if (!rmapiLockIsWriteOwner() || !neko_nv_rmapi_empty_owned(pSys))
        _nativeLateSysInvalid();

    RM_API *pRmApi = _nativeExportApi();
    status = pRmApi->AllocWithHandle(pRmApi, NV01_NULL_OBJECT,
                                     NV01_NULL_OBJECT, NV01_NULL_OBJECT,
                                     NV01_ROOT, &pSys->hSysMemExportClient,
                                     sizeof(pSys->hSysMemExportClient));
    if (status == NV_OK)
    {
        if (!_nativeSoleExportClient(pSys, generation))
            _nativeLateSysInvalid();
    }
    else
    {
        // The real kernel parameter is written before client proxy/bucket
        // publication completes. A failed status or nonzero scalar alone
        // cannot be a receipt. Clear it only after actual full absence.
        if (!_nativeLateSysParents(pSys, generation) || !rmapiLockIsWriteOwner() ||
            !neko_nv_rmapi_empty_owned(pSys))
            _nativeLateSysInvalid();
        pSys->hSysMemExportClient = 0;
    }
    rmapiLockRelease();
    if (!_nativeLateSysParents(pSys, generation) || rmapiLockIsOwner())
        _nativeLateSysInvalid();
    return status;
}

static void _nativeRetireLateExportClient(OBJSYS *pSys, uint64_t generation)
{
    if (!_nativeLateSysParents(pSys, generation) || !pSys->hSysMemExportClient ||
        rmapiLockIsOwner())
        _nativeLateSysInvalid();
    NV_STATUS status = rmapiLockAcquire(API_LOCK_FLAGS_NONE, RM_LOCK_MODULES_DESTROY);
    if (status != NV_OK || !_nativeSoleExportClient(pSys, generation))
        _nativeLateSysInvalid();

    // Only the actual sole successful startup client. Preserve its handle
    // and parents if the real Free result or structural absence is uncertain.
    RM_API *pRmApi = _nativeExportApi();
    NvHandle h = pSys->hSysMemExportClient;
    status = pRmApi->Free(pRmApi, h, h);
    if (status != NV_OK || pSys->hSysMemExportClient != h ||
        !_nativeLateSysParents(pSys, generation) || !rmapiLockIsWriteOwner() ||
        !neko_nv_rmapi_empty_owned(pSys))
        _nativeLateSysInvalid();
    pSys->hSysMemExportClient = 0;
    rmapiLockRelease();
    if (!_nativeLateSysParents(pSys, generation) || rmapiLockIsOwner())
        _nativeLateSysInvalid();
}""",
            "actual exclusive internal root allocation and late checked release, never infer ownership from a scalar")
    replace("""    status = rmapiInitialize();
    if (status != NV_OK)
        goto failed;

    status = _sysInitMemExportCache(pSys);
    if (status != NV_OK)
        goto failed;

    status = _sysInitMemExportClient(pSys);
    if (status != NV_OK)
        goto failed;

    status = opEventLogConstruct();
    if (status != NV_OK)
        goto failed;

    bindataInitialize();

    return NV_OK;

failed:""",
            """    status = rmapiInitialize();
    if (status != NV_OK)
        goto failed;

    // Only after actual RMAPI success does this late rollback route own
    // the initialized server. Never consume a prior event-log owner.
    if (!_nativeLateSysParents(pSys, registryGeneration) ||
        !neko_nv_rmapi_empty_owned(pSys) || !neko_nv_oplog_native_idle() ||
        pSys->hSysMemExportClient ||
        !_nativeSysExportCacheCold(&pSys->sysMemExportCache, pSys->pSysMemExportModuleLock))
        _nativeLateSysInvalid();

    status = _sysInitMemExportCache(pSys);
    if (status != NV_OK)
        goto failed_late;
    exportCacheOwned = NV_TRUE;

    status = _sysInitMemExportClient(pSys, registryGeneration);
    if (status != NV_OK)
        goto failed_late;
    exportClientOwned = NV_TRUE;

    if (!_nativeLateSysParents(pSys, registryGeneration) || !neko_nv_oplog_native_idle())
        _nativeLateSysInvalid();
    status = opEventLogConstruct();
    if (status != NV_OK)
        goto failed_late;
    if (!_nativeLateSysParents(pSys, registryGeneration) || !neko_nv_oplog_native_empty())
        _nativeLateSysInvalid();

    bindataInitialize();

    return NV_OK;

failed_late:
    // opEventLogConstruct failed before publishing its owner, or was
    // never entered. A noncold singleton is not ours to retire here.
    if (!_nativeLateSysParents(pSys, registryGeneration) ||
        !neko_nv_oplog_native_idle() || rmapiLockIsOwner())
        _nativeLateSysInvalid();

    if (exportClientOwned)
    {
        if (!exportCacheOwned)
            _nativeLateSysInvalid();
        _nativeRetireLateExportClient(pSys, registryGeneration);
    }
    if (pSys->hSysMemExportClient || !neko_nv_rmapi_empty_owned(pSys))
        _nativeLateSysInvalid();

    if (exportCacheOwned)
    {
        if (!pSys->pSysMemExportModuleLock ||
            !_nativeSysExportCacheInitializedEmpty(&pSys->sysMemExportCache))
            _nativeLateSysInvalid();
        _sysDestroyMemExportCache(pSys);
    }
    if (!_nativeSysExportCacheCold(&pSys->sysMemExportCache, pSys->pSysMemExportModuleLock))
        _nativeLateSysInvalid();

    // Actual global side containers must retire while the real server
    // allocator still exists. The shared raw RMAPI helper verifies this
    // exact empty owner and retires the server, control cache and API lock.
    neko_nv_rmapi_shutdown_empty_owned(pSys);
    if (!_nativeLateSysParents(pSys, registryGeneration) ||
        !neko_nv_server_storage_cold(&g_resServ) ||
        !neko_nv_rmapi_cache_native_idle() || !neko_nv_rmapi_lock_native_idle())
        _nativeLateSysInvalid();

    // Keep the original SYS and registry alive through every dependent
    // owner release, and preserve the original failure status throughout.
    // The exclusive receipt prevents new producers, but does NOT prove
    // that existing entries are gone. Check the actual owned DB arrays
    // and both actual TLS maps BEFORE the destructive global free.
    // This pinned startup owns exactly two TLS refs: the DB and NvLog.
    // Never erase a retained entry or guess an independent third owner.
    if (!_nativeLateSysParents(pSys, registryGeneration) ||
        !neko_nv_nvlog_native_ready() ||
        !neko_nv_thread_native_drain_ready(pSys) ||
        !neko_nv_tls_native_entries_empty(pSys, 2))
        _nativeLateSysInvalid();
    threadStateGlobalFree();
    // Actual non-last tlsShutdown decrements just the DB's reference.
    // Preserve the genuine surviving NvLog owner and empty live TLS.
    if (!_nativeLateSysOwner(pSys, registryGeneration) ||
        !neko_nv_thread_native_idle() || !neko_nv_nvlog_native_ready() ||
        !neko_nv_tls_native_entries_empty(pSys, 1) ||
        !neko_nv_rm_locks_native_owned() || !neko_nv_gpu_lock_native_empty_ready())
        _nativeLateSysInvalid();
    rmLocksFree(pSys);
    if (!_nativeLateSysOwner(pSys, registryGeneration) ||
        neko_nv_rm_locks_native_owned() || !neko_nv_gpu_lock_native_idle())
        _nativeLateSysInvalid();

    _sysDeleteChildObjects(pSys);
    if (!_nativeLateSysOwner(pSys, registryGeneration) || pSys->pOsRmCaps ||
        objGetChild(staticCast(pSys, Object)) || nvidia_caps_root != pCapsRoot)
        _nativeLateSysInvalid();
    if (RmDestroyRegistry(NULL) != NV_OK || !neko_nv_registry_native_idle() ||
        !neko_nv_full_rm_startup_exclusive(pSys) || g_pSys != pSys)
        _nativeLateSysInvalid();

    // Only our exact generated caller's SYS ownership may now be cleared.
    // The future loader receipt must still span the caller's actual object
    // retirement, even though the public singleton is now absent.
    g_pSys = NULL;
    if (!neko_nv_full_rm_startup_exclusive(pSys) ||
        (pCapsRoot != NULL && !neko_nv_caps_root_check()))
        _nativeLateSysInvalid();
    RMTRACE_DESTROY();
    RMTRACE_DESTROY_NEW();
    return status;

failed:""",
            "raw-only post-RMAPI failure retires actual export client/cache and all reached parent stages in dependency order")
    boundary = "    status = osRmInitRm();\n    if (status != NV_OK)\n        goto failed;"
    if source.count(boundary) != 1:
        raise RuntimeError("original checked osRmInitRm caller boundary changed")
    return source, changes


def generate(source, out, verify):
    for relative, expected in EVIDENCE.items():
        if digest((source / relative).read_bytes()) != expected:
            raise RuntimeError(f"pinned {VERSION} evidence source checksum mismatch: {relative}")
    original = source / ORIGINAL
    original_bytes = original.read_bytes()
    if digest(original_bytes) != EXPECTED:
        raise RuntimeError(f"pinned {VERSION} source checksum mismatch: {ORIGINAL}")
    if (out / "system.c").resolve() == original.resolve():
        raise RuntimeError("refuse to alter original vendor source")
    derived, changes = derive(original_bytes.decode("utf-8"))
    generated = derived.encode("utf-8")
    result = {
        "vendor_version": VERSION,
        "purpose": "actual typed system memory-export cache storage; raw-only early child and exclusive late post-RMAPI rollback; no full SYS execution",
        "raw_late_failure": {"runtime_proved": False,
            "required_future_gate": "neko_nv_full_rm_startup_exclusive",
            "required_pre_retirement_observers": ["neko_nv_thread_native_drain_ready",
                "neko_nv_tls_native_entries_empty", "neko_nv_nvlog_native_ready"],
            "tls_ref_transition": [2, 1],
            "limitation": "only late failures after successful actual RMAPI initialization; pre-RMAPI failures and normal destructor retain original paths; no full SYS/client execution"},
        "generator_sha256": digest(Path(__file__).read_bytes()),
        "evidence_inputs": EVIDENCE,
        "units": [{
            "original": ORIGINAL,
            "original_sha256": EXPECTED,
            "generated": "system.c",
            "generated_sha256": digest(generated),
            "changes": changes,
            "preserved_os_registry_status_caller": True,
            "raw_early_child_failure_runtime_proved": False,
        }],
    }
    files = {"system.c": generated,
             "manifest.json": (json.dumps(result, indent=2, sort_keys=True) + "\n").encode("utf-8")}
    if verify:
        for name, content in files.items():
            if (out / name).read_bytes() != content:
                raise RuntimeError(f"native system cache derivative/source manifest mismatch: {name}")
        print("verified exact pinned native typed system memory-export cache storage")
    else:
        out.mkdir(parents=True, exist_ok=True)
        for name, content in files.items():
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
