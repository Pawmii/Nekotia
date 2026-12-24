#!/usr/bin/env python3
"""Generate exact pinned 620.73.04 native RMAPI-control-cache derivative.

Only cold ownership/failure rollback and a single private allocation-fault
call site are changed. Mode selection, eligibility, access-right checks,
real cache containers and resource operations stay upstream. The original
source files and source archive are never edited.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
SOURCES = {
    "src/kernel/rmapi/rmapi_cache.c": "f4bbcdf4d307cce48bab69add32fc4492c19349b5a5a1b890dd312e0bf5ceff3",
    # The identical decision for the one NULL-GPU registry key is justified
    # by these exact pinned source units: base lookup then NBSI fallback,
    # which rejects NULL GPU without modifying output after SYS/PFM access.
    "src/kernel/os/os_init.c": "4ad9881215cd1ca5dd814ad4568a55008f2920fd3c0c5b642c3403de4ed6d287",
    "src/kernel/platform/nbsi/nbsi_osrg.c": "fd7d4b0b9d1a888ab48fbca0a059196fb894ae892f1e22275136d286d79582ed",
    "src/kernel/platform/nbsi/nbsi_init.c": "53b83770dd0a1c655d529ce508d860666be0805e23b7e15b6d473bbff84efbe1",
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def derivative(source):
    changes = []

    def replace(old, new, name):
        nonlocal source
        if source.count(old) != 1:
            raise RuntimeError(f"non-exact pinned source fragment: {name}")
        source = source.replace(old, new, 1)
        changes.append(name)

    replace('#include "gpu/gpu.h"\n', '#include "gpu/gpu.h"\n'
            '#include "rmapi_cache_os.h"\n#include "platform_os.h"\n'
            '#include "registry_boot.h"\n',
            "native cold-owner and exact scoped failure declarations")
    replace('} RmapiControlCache;\n\nenum CACHE_LOCK_TYPE',
            '''} RmapiControlCache;

/* Serialized lifecycle ownership. No control-cache/client admission is
 * supplied by these private native observers. */
static NvBool nekoNvRmapiCacheOwned;

static NvBool _nativeCacheStorageCold(void)
{
    return !RmapiControlCache.pLock &&
           !RmapiControlCache.gpusControlCache.real.base.map.base.pRoot &&
           !RmapiControlCache.gpusControlCache.real.base.map.base.count &&
           !RmapiControlCache.gpusControlCache.real.base.itemCount &&
           !RmapiControlCache.gpusControlCache.real.base.map.pAllocator &&
           !RmapiControlCache.objectToGpuAttrMap.real.base.pRoot &&
           !RmapiControlCache.objectToGpuAttrMap.real.base.count &&
           !RmapiControlCache.objectToGpuAttrMap.real.pAllocator;
}

static void _nativeCacheClearRetired(void)
{
    // Only after the original real map/multimap and lock cleanup. Preserve
    // the last chosen mode exactly as upstream leaves it after destruction.
    NvU32 mode = RmapiControlCache.mode;
    portMemSet(&RmapiControlCache, 0, sizeof(RmapiControlCache));
    RmapiControlCache.mode = mode;
    nekoNvRmapiCacheOwned = NV_FALSE;
}

enum CACHE_LOCK_TYPE''',
            "explicit cold ownership and only-after-retirement clearing")
    replace('NV_STATUS rmapiControlCacheInit(void)\n{\n#if   defined(DEBUG)',
            '''NV_STATUS rmapiControlCacheInit(void)
{
    // The only pinned production caller follows osRmInitRm/RmInitRegistry
    // and successful _rmapiLockAlloc. Refuse a failed earlier registry,
    // not merely a missing optional key in an actual live registry.
    if (nekoNvRmapiCacheOwned || !_nativeCacheStorageCold() ||
        !neko_nv_registry_native_generation())
        return NV_ERR_INVALID_STATE;
#if   defined(DEBUG)''',
            "reject duplicate/inconsistent construction or absent actual registry before mutation")
    replace('    if (osReadRegistryDword(NULL, NV_REG_STR_RM_CACHEABLE_CONTROLS, &mode) == NV_OK)',
            '''    // This single constant key has NULL GPU. The pinned
    // osReadRegistryDword calls Base first, and its NBSI fallback can never
    // succeed or write mode with NULL GPU. Use the same actual global
    // registry directly without requiring an uninitialized SYS/PFM.
    if (osReadRegistryDwordBase(NULL, NV_REG_STR_RM_CACHEABLE_CONTROLS, &mode) == NV_OK)''',
            "source-proven equivalent global NULL-key decision")
    replace('    RmapiControlCache.pLock = portSyncRwLockCreate(portMemAllocatorGetGlobalNonPaged());',
            '''    RmapiControlCache.pLock = neko_nv_rmapi_cache_alloc_fault() ?
        NULL : portSyncRwLockCreate(portMemAllocatorGetGlobalNonPaged());''',
            "private one-shot failure at actual mandatory RW lock allocation")
    replace('''        multimapDestroy(&RmapiControlCache.gpusControlCache);
        mapDestroy(&RmapiControlCache.objectToGpuAttrMap);
        return NV_ERR_NO_MEMORY;
    }
    return NV_OK;
}''',
            '''        multimapDestroy(&RmapiControlCache.gpusControlCache);
        mapDestroy(&RmapiControlCache.objectToGpuAttrMap);
        _nativeCacheClearRetired();
        return NV_ERR_NO_MEMORY;
    }
    nekoNvRmapiCacheOwned = NV_TRUE;
    return NV_OK;
}''',
            "propagate original failure, commit owner only after real lock success")
    replace('''void rmapiControlCacheFree(void)
{
    GpusControlCacheIter it;
''',
            '''void rmapiControlCacheFree(void)
{
    GpusControlCacheIter it;

    if (!nekoNvRmapiCacheOwned)
    {
        if (!_nativeCacheStorageCold())
            neko_nv_bugcheck(NV_ERR_INVALID_STATE);
        return;
    }
    if (RmapiControlCache.pLock == NULL)
        neko_nv_bugcheck(NV_ERR_INVALID_STATE);
''',
            "cold duplicate free harmless, inconsistent ownership fail-stop")
    replace('''    portSyncRwLockDestroy(RmapiControlCache.pLock);
    RmapiControlCache.pLock = NULL;
}''',
            '''    portSyncRwLockDestroy(RmapiControlCache.pLock);
    _nativeCacheClearRetired();
}''',
            "original actual cache drain and cleanup then cold reset")
    source += '''
/* Private integration observers of the exact real empty owner. No resources
 * are added, queried or authorized and no actual RM control is dispatched. */
int neko_nv_rmapi_cache_native_idle(void)
{
    return !nekoNvRmapiCacheOwned && _nativeCacheStorageCold();
}

int neko_nv_rmapi_cache_native_empty_owned(void)
{
    PORT_MEM_ALLOCATOR *pAllocator = portMemAllocatorGetGlobalNonPaged();
    return nekoNvRmapiCacheOwned && RmapiControlCache.pLock && pAllocator &&
           RmapiControlCache.gpusControlCache.real.base.map.pAllocator == pAllocator &&
           RmapiControlCache.objectToGpuAttrMap.real.pAllocator == pAllocator &&
           RmapiControlCache.gpusControlCache.real.base.itemSize == sizeof(RmapiControlCacheEntry) &&
           RmapiControlCache.objectToGpuAttrMap.real.valueSize == sizeof(NvU64) &&
           !RmapiControlCache.gpusControlCache.real.base.map.base.pRoot &&
           !RmapiControlCache.objectToGpuAttrMap.real.base.pRoot &&
           !multimapCountSubmaps(&RmapiControlCache.gpusControlCache) &&
           !multimapCountItems(&RmapiControlCache.gpusControlCache) &&
           !mapCount(&RmapiControlCache.objectToGpuAttrMap);
}

int neko_nv_rmapi_cache_native_lock_check(void)
{
    if (!neko_nv_rmapi_cache_native_empty_owned())
        return 0;
    PORT_RWLOCK *pLock = RmapiControlCache.pLock;
    // Bounded conditional operations on the actual NVPort/native RW lock.
    // No full RM lock hierarchy, resource entry, or client is involved.
    if (!portSyncRwLockAcquireReadConditional(pLock))
        return 0;
    NvBool secondRead = portSyncRwLockAcquireReadConditional(pLock);
    NvBool writer = portSyncRwLockAcquireWriteConditional(pLock);
    if (writer) portSyncRwLockReleaseWrite(pLock);
    if (secondRead) portSyncRwLockReleaseRead(pLock);
    portSyncRwLockReleaseRead(pLock);
    if (!secondRead || writer || !portSyncRwLockAcquireWriteConditional(pLock))
        return 0;
    NvBool reader = portSyncRwLockAcquireReadConditional(pLock);
    NvBool writerAgain = portSyncRwLockAcquireWriteConditional(pLock);
    if (reader) portSyncRwLockReleaseRead(pLock);
    if (writerAgain) portSyncRwLockReleaseWrite(pLock);
    portSyncRwLockReleaseWrite(pLock);
    // Reacquire after each exclusion proves the checked release restored
    // the real lock, without waiting on or inventing another process.
    if (reader || writerAgain || !portSyncRwLockAcquireWriteConditional(pLock))
        return 0;
    portSyncRwLockReleaseWrite(pLock);
    return neko_nv_rmapi_cache_native_empty_owned();
}
'''
    changes.append("actual empty container and real native lock observers")
    return source, changes


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--verify", action="store_true")
    args = parser.parse_args()
    inputs = {}
    for path, expected in SOURCES.items():
        data = (args.source / path).read_bytes()
        if sha(data) != expected:
            raise RuntimeError(f"pinned {VERSION} source digest mismatch: {path}")
        inputs[path] = data
    source, changes = derivative(inputs["src/kernel/rmapi/rmapi_cache.c"].decode("utf-8"))
    generated = source.encode("utf-8")
    manifest = (json.dumps({
        "version": VERSION,
        "inputs": SOURCES,
        "output": "rmapi-cache-native.c",
        "sha256": sha(generated),
        "changes": changes,
    }, indent=2, sort_keys=True) + "\n").encode()
    outputs = {"rmapi-cache-native.c": generated, "rmapi-cache-native.json": manifest}
    if args.verify:
        for name, data in outputs.items():
            if (args.out / name).read_bytes() != data:
                raise RuntimeError(f"stale/non-exact derived native cache file: {name}")
    else:
        args.out.mkdir(parents=True, exist_ok=True)
        for name, data in outputs.items():
            (args.out / name).write_bytes(data)


if __name__ == "__main__":
    main()
