#!/usr/bin/env python3
"""Generate exact pinned Fabric child lifecycle derivatives.

Initialize the original invalid node sentinel before fallible ownership, so
the existing destructor's ordinary constructor rollback meets its genuine
assertion. Keep the actual class metadata, allocation order, destructor,
all original assertions and policy values. Exact private child-only faults
and a read-only empty-storage prefix observer never call a fabric operation.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
UNITS = {
    "generated/g_fabric_nvoc.c": "a63c02b9a2ec0eafc25afd3f2dc13ef367a0604a55bbad89c6773793c6c8def2",
    "src/kernel/compute/fabric.c": "536f896a87c68ea8c9e515c70e4694e169e0f5a5d161ebc51f14e58949d66c4f",
}
EVIDENCE = {
    "generated/g_fabric_nvoc.h": "c919776632e9b2763d2f9d8a5493e76fe6ae92ddbc8b882a9a39792a77be45b0",
    "generated/g_object_nvoc.c": "a2fda394bc0ca25a93c041b57492521c1d07dfb0adfd4a0198662866ce07ad9a",
    "generated/g_object_nvoc.h": "8d962b70f3c988a27a0d5bf5ed7e0e38124f5ef87775602da063e8fecd749c8b",
    "src/libraries/nvoc/src/runtime.c": "2ec8b55992388d74a8e11058f6d4aea8011f9905e21b9add850f3aa52c6109a1",
    "src/kernel/core/system.c": "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29",
    "src/libraries/containers/list.c": "3758b82c26dd95daa47be41a6bbe9ffb690b417d1599182b5fdc77fd6e298edc",
    "src/libraries/containers/multimap.c": "76a1b6b323b7c1a183d3860cb3930dadb688ce545f8700e55ce58047f72827e7",
    "src/libraries/containers/map.c": "40c3f3906053a4f13dd43bd9d03a079428d8c5346fabd7f399c9402dd9d2d77c",
}
LOCKS = (
    ("pListLock", "NEKO_NV_FABRIC_LIST_LOCK"),
    ("pImportCacheLock", "NEKO_NV_FABRIC_IMPORT_LOCK"),
    ("pUnimportCacheLock", "NEKO_NV_FABRIC_UNIMPORT_LOCK"),
    ("pFabricImportModuleLock", "NEKO_NV_FABRIC_IMPORT_MODULE_LOCK"),
    ("pMulticastFabricModuleLock", "NEKO_NV_FABRIC_MULTICAST_MODULE_LOCK"),
    ("pMulticastFabriCacheLock", "NEKO_NV_FABRIC_MULTICAST_CACHE_LOCK"),
)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def derive(source, generated):
    changes = []

    def replace(old, new, name):
        nonlocal source
        if source.count(old) != 1:
            raise RuntimeError(f"exact pinned Fabric fragment missing or ambiguous: {name}")
        changes.append(name)
        source = source.replace(old, new, 1)

    if generated:
        replace('#include "g_fabric_nvoc.h"\n',
                '#include "g_fabric_nvoc.h"\n#include "fabric_child_boot.h"\n',
                "private generated object allocation seam declaration")
        replace("        __nvoc_pThis = portMemAllocNonPaged(sizeof(Fabric));",
                "        __nvoc_pThis = neko_nv_fabric_child_object_fault(__nvoc_pParent) ?\n"
                "            NULL : portMemAllocNonPaged(sizeof(Fabric));",
                "exact generated object allocation refusal for private parent only")
        return source, changes

    replace('#include "compute/fabric.h"\n',
            '#include "compute/fabric.h"\n#include "fabric_child_boot.h"\n',
            "private native Fabric child allocation and storage observer declaration")
    replace("    pFabric->nodeId = NV_FABRIC_INVALID_NODE_ID;\n\n"
            "    pFabric->bAllowFabricMemAlloc = NV_TRUE;",
            "    pFabric->bAllowFabricMemAlloc = NV_TRUE;",
            "remove former late invalid-node sentinel assignment; preserve policy assignment")
    replace("    listInit(&pFabric->fabricEventListV2, portMemAllocatorGetGlobalNonPaged());",
            "    // Every ordinary allocation failure already invokes the original\n"
            "    // destructor, which requires the invalid node sentinel. Generated\n"
            "    // zero-fill alone is not that sentinel. Establish it before any\n"
            "    // fallible storage, keeping all original policy assignments.\n"
            "    pFabric->nodeId = NV_FABRIC_INVALID_NODE_ID;\n\n"
            "    listInit(&pFabric->fabricEventListV2, portMemAllocatorGetGlobalNonPaged());",
            "establish original invalid-node invariant before fallible storage")
    for field, site in LOCKS:
        replace(f"    pFabric->{field} =\n"
                "        portSyncRwLockCreate(portMemAllocatorGetGlobalNonPaged());",
                f"    pFabric->{field} = neko_nv_fabric_child_lock_fault(pFabric, {site}) ?\n"
                "        NULL : portSyncRwLockCreate(portMemAllocatorGetGlobalNonPaged());",
                f"actual {field} allocation refusal for exact private linked child only")

    boundary = "NV_STATUS\nfabricConstruct_IMPL\n(\n    Fabric *pFabric\n)"
    replace(boundary, """/* Observe only actual native private fields in their matching source.
 * No map entry, payload, event or operation is accessed or created. */
static int
_nativeFabricCacheEmpty(const FabricCache *pCache, PORT_MEM_ALLOCATOR *pAllocator)
{
    const MultimapBase *pBase = &pCache->real.base;
    return pBase->map.pAllocator == pAllocator &&
           pBase->itemSize == sizeof(FabricCacheEntry) &&
           pBase->multimapNodeOffset == NV_OFFSETOF(FabricCacheLeaf, node) &&
           pBase->map.valueSize == sizeof(FabricCacheSubmap) &&
           pBase->map.base.nodeOffset == (NvS32)(0 - sizeof(MapNode)) &&
           !pBase->map.base.pRoot && !pBase->map.base.count && !pBase->itemCount;
}

int neko_nv_fabric_child_storage_is(const Fabric *pFabric, uint32_t locks)
{
    if (!pFabric || locks > 6 || !portIsInitialized())
        return 0;
    PORT_MEM_ALLOCATOR *pAllocator = portMemAllocatorGetGlobalNonPaged();
    const NonIntrusiveList *pList = &pFabric->fabricEventListV2.real;
    if (!pAllocator || pFabric->nodeId != NV_FABRIC_INVALID_NODE_ID ||
        pFabric->flags || pFabric->eventId || pFabric->pOsImexEvent ||
        (!!pFabric->bAllowFabricMemAlloc != (locks >= 4)) ||
        pList->pAllocator != pAllocator ||
        pList->valueSize != sizeof(NV00F1_CTRL_FABRIC_EVENT) ||
        pList->base.nodeOffset != (NvS32)(0 - sizeof(ListNode)) ||
        pList->base.pHead || pList->base.pTail || pList->base.count ||
        !_nativeFabricCacheEmpty(&pFabric->importCache, pAllocator) ||
        !_nativeFabricCacheEmpty(&pFabric->unimportCache, pAllocator) ||
        !_nativeFabricCacheEmpty(&pFabric->fabricMulticastCache, pAllocator))
        return 0;

    const PORT_RWLOCK *pLocks[] = {
        pFabric->pListLock, pFabric->pImportCacheLock, pFabric->pUnimportCacheLock,
        pFabric->pFabricImportModuleLock, pFabric->pMulticastFabricModuleLock,
        pFabric->pMulticastFabriCacheLock
    };
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(pLocks); ++i)
    {
        if (!!pLocks[i] != (i < locks))
            return 0;
        if (pLocks[i])
            for (NvU32 j = 0; j < i; ++j)
                if (pLocks[i] == pLocks[j])
                    return 0;
    }
    return 1;
}

""" + boundary, "read-only exact original empty map/list, sentinel, policy and acquired-lock prefix")
    return source, changes


def generate(source, out, verify):
    for relative, expected in EVIDENCE.items():
        if digest((source / relative).read_bytes()) != expected:
            raise RuntimeError(f"pinned {VERSION} original lifecycle evidence mismatch: {relative}")
    generated = {}
    manifest_units = []
    for relative, expected in UNITS.items():
        original_path = source / relative
        original = original_path.read_bytes()
        actual = digest(original)
        if actual != expected:
            raise RuntimeError(f"pinned {VERSION} source checksum mismatch: {relative}")
        name = original_path.name
        if (out / name).resolve() == original_path.resolve():
            raise RuntimeError("refuse to alter original vendor source")
        patched, changes = derive(original.decode("utf-8"), relative.startswith("generated/"))
        data = patched.encode("utf-8")
        generated[name] = data
        manifest_units.append({"original": relative, "original_sha256": actual,
                               "generated": name, "generated_sha256": digest(data), "changes": changes})
    manifest = {"vendor_version": VERSION,
                "purpose": "actual empty private Fabric child sentinel ownership and allocation rollback",
                "generator_sha256": digest(Path(__file__).read_bytes()),
                "evidence_inputs": EVIDENCE, "units": manifest_units}
    generated["manifest.json"] = (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8")
    if verify:
        for name, data in generated.items():
            if (out / name).read_bytes() != data:
                raise RuntimeError(f"native Fabric lifecycle derivative/source manifest mismatch: {name}")
        print("verified exact pinned native Fabric child derivatives")
    else:
        out.mkdir(parents=True, exist_ok=True)
        for name, data in generated.items():
            temp = out / (name + ".tmp")
            temp.write_bytes(data)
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
