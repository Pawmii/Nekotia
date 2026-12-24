#!/usr/bin/env python3
"""Source-bound native system memory-export cache storage lifecycle.

Only the two actual cache storage fields participate in the typed helper.
The separate real export-client constructor, counter, access rules, NVOC
class and all actual system initialization stay upstream. The original
osRmInitRm failure boundary (also used by the raw OS-init audit) is intact.
A private typed empty fixture never publishes or constructs OBJSYS.
The subsequent raw-only early child-failure ownership correction does not
change later startup/rollback or execute the full system constructor.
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
        "purpose": "actual typed system memory-export cache storage and raw-only early child failure ownership; no full SYS execution",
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
