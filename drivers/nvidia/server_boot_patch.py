#!/usr/bin/env python3
"""Generate exact pinned native RsServer storage ownership derivatives.

No catalogue, client, resource operation or share policy value is changed.
The existing storage-release tail is shared by the real destructor and
the private checked empty destructor; only its empty path is retained by
the diagnostic. Exact private call-site faults leave the global policy
constructor and all normal allocations unchanged outside the fixture.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
UNITS = {
    "rs_server.c": ("src/libraries/resserv/src/rs_server.c",
                    "05686ef2fd24b3744c958b6ff0826376cfef42d64076243eda1b2c22c5c5f48d"),
    "sharing.c": ("src/kernel/rmapi/sharing.c",
                  "5a5ae078e433e4d816d94edc7cc13157b7e1a2c2bdb953a3bc20c54646679634"),
}
EVIDENCE = {
    "src/libraries/containers/list.c":
        "3758b82c26dd95daa47be41a6bbe9ffb690b417d1599182b5fdc77fd6e298edc",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def exact(source, old, new, name, changes):
    if source.count(old) != 1:
        raise RuntimeError(f"pinned exact source fragment missing or ambiguous: {name}")
    changes.append(name)
    return source.replace(old, new, 1)


def server_derivative(source):
    changes = []

    def replace(old, new, name):
        nonlocal source
        source = exact(source, old, new, name, changes)

    replace('#include "resserv/rs_server.h"\n',
            '#include "resserv/rs_server.h"\n#include "server_boot.h"\n#include "port.h"\n'
            '#include "platform_os.h"\n'
            '\n#if RS_STANDALONE || LOCK_VAL_ENABLED\n'
            '#error "native empty server storage derivative is scoped to the pinned RM profile"\n'
            '#endif\n',
            "exact native RM profile and private lifecycle declarations")
    old_construct = """NV_STATUS
serverConstruct
(
    RsServer *pServer,
    RS_PRIV_LEVEL privilegeLevel,
    NvU32     maxDomains
)
{
    NvU32 i;
    PORT_MEM_ALLOCATOR *pAllocator = portMemAllocatorCreateNonPaged();

    pServer->privilegeLevel        = privilegeLevel;
    pServer->bConstructed          = NV_TRUE;
    pServer->pAllocator            = pAllocator;
    pServer->bDebugFreeList        = NV_FALSE;
    pServer->bRsAccessEnabled      = NV_TRUE;
    pServer->allClientLockOwnerTid = ~0;

    pServer->bPerClientLockDisabled   = NV_FALSE;
    pServer->pGlobalClientLock        = NULL;
    pServer->globalClientLockOwnerTid = ~0;
    pServer->globalClientLockDepth    = 0;

    pServer->internalHandleBase = RS_CLIENT_INTERNAL_HANDLE_BASE;
    pServer->clientHandleBase   = RS_CLIENT_HANDLE_BASE;
    pServer->activeClientCount  = 0;
    pServer->activeResourceCount= 0;
    pServer->roTopLockApiMask   = 0;
    /* pServer->bUnlockedParamCopy is set in _rmapiLockAlloc */

    pServer->pClientSortedList = PORT_ALLOC(pAllocator, sizeof(RsClientList)*RS_CLIENT_HANDLE_BUCKET_COUNT);
    if (NULL == pServer->pClientSortedList)
        goto fail;

    for (i = 0; i < RS_CLIENT_HANDLE_BUCKET_COUNT; i++)
    {
        listInitIntrusive(&pServer->pClientSortedList[i]);
    }
    pServer->clientCurrentHandleIndex = 0;

    RS_LOCK_VALIDATOR_INIT(&pServer->clientListLockVal, LOCK_VAL_LOCK_CLASS_CLIENT_LIST, 0xcafe0000);
    pServer->pClientListLock = portSyncSpinlockCreate(pAllocator);
    if (pServer->pClientListLock == NULL)
        goto fail;

#if RS_STANDALONE
    RS_LOCK_VALIDATOR_INIT(&pServer->topLockVal, LOCK_VAL_LOCK_CLASS_API, 0xdead0000);
    pServer->pTopLock = portSyncRwLockCreate(pAllocator);
    if (pServer->pTopLock == NULL)
        goto fail;

    RS_LOCK_VALIDATOR_INIT(&pServer->resLockVal, LOCK_VAL_LOCK_CLASS_GPU, 0xbeef0000);
    pServer->pResLock = portSyncRwLockCreate(pAllocator);
    if (pServer->pResLock == NULL)
        goto fail;

    pServer->topLockOwnerTid = ~0;
#endif

    pServer->pShareMapLock = portSyncSpinlockCreate(pAllocator);

    mapInitIntrusive(&pServer->shareMap);

    listInit(&pServer->defaultInheritedSharePolicyList, pAllocator);
    listInit(&pServer->globalInternalSharePolicyList, pAllocator);

    if (NV_OK != serverInitGlobalSharePolicies(pServer))
    {
        mapDestroy(&pServer->shareMap);
        listDestroy(&pServer->defaultInheritedSharePolicyList);
        listDestroy(&pServer->globalInternalSharePolicyList);
        goto fail;
    }

    listInitIntrusive(&pServer->disabledClientList);
    pServer->pDisabledClientListLock = portSyncSpinlockCreate(pAllocator);

    return NV_OK;
fail:

#if RS_STANDALONE
    if (pServer->pResLock != NULL)
        portSyncRwLockDestroy(pServer->pResLock);

    if (pServer->pTopLock != NULL)
        portSyncRwLockDestroy(pServer->pTopLock);
#endif

    if (pServer->pClientListLock != NULL)
        portSyncSpinlockDestroy(pServer->pClientListLock);

    if (pServer->pShareMapLock != NULL)
        portSyncSpinlockDestroy(pServer->pShareMapLock);

    if (pServer->pClientSortedList != NULL)
    {
        for (i = 0; i < RS_CLIENT_HANDLE_BUCKET_COUNT; i++)
        {
            listDestroy(&pServer->pClientSortedList[i]);
        }
        PORT_FREE(pAllocator, pServer->pClientSortedList);
    }

    if (pAllocator != NULL)
        portMemAllocatorRelease(pAllocator);

    return NV_ERR_INSUFFICIENT_RESOURCES;
}"""
    # The legacy constructor and destructor tail use the same storage.
    # Factor the original release tail, keeping its successful teardown
    # order and preserving the original resource/client loop verbatim.
    new_construct = """// These predicates describe storage ownership, not user/client admission.
#define NEKO_LIST_EMPTY(list) \\
    (!(list).real.base.pHead && !(list).real.base.pTail && !(list).real.base.count)

int neko_nv_server_storage_cold(const void *storage)
{
    const RsServer *pServer = storage;
    return pServer && !pServer->bConstructed && !pServer->pAllocator &&
           !pServer->pClientSortedList && !pServer->pClientListLock &&
           !pServer->pShareMapLock && !pServer->pDisabledClientListLock &&
           !pServer->pGlobalClientLock && !pServer->pNextDisabledClient &&
           !pServer->shareMap.real.base.pRoot && !pServer->shareMap.real.base.count &&
           NEKO_LIST_EMPTY(pServer->defaultInheritedSharePolicyList) &&
           !pServer->defaultInheritedSharePolicyList.real.pAllocator &&
           NEKO_LIST_EMPTY(pServer->globalInternalSharePolicyList) &&
           !pServer->globalInternalSharePolicyList.real.pAllocator &&
           NEKO_LIST_EMPTY(pServer->disabledClientList) &&
           NEKO_LIST_EMPTY(pServer->lockedClientList) &&
           !pServer->lockedClientList.real.pAllocator &&
           !pServer->activeClientCount && !pServer->activeResourceCount &&
           !pServer->globalClientLockDepth;
}

static NvBool _nativeServerStorageOwned(const RsServer *pServer)
{
    return pServer && pServer->bConstructed && pServer->pAllocator &&
           pServer->pClientSortedList && pServer->pClientListLock &&
           pServer->pShareMapLock && pServer->pDisabledClientListLock &&
           pServer->defaultInheritedSharePolicyList.real.pAllocator == pServer->pAllocator &&
           pServer->globalInternalSharePolicyList.real.pAllocator == pServer->pAllocator;
}

static NvBool _nativeServerLockOwnersRetired(const RsServer *pServer)
{
    // An empty local fixture never admits these owners. A full loader must
    // independently close admission, release all holders and drain users.
    return pServer->allClientLockOwnerTid == ~(NvU64)0 &&
           pServer->globalClientLockOwnerTid == ~(NvU64)0 &&
           !pServer->globalClientLockDepth && NEKO_LIST_EMPTY(pServer->lockedClientList);
}

int neko_nv_server_storage_empty(const void *storage)
{
    const RsServer *pServer = storage;
    if (!_nativeServerStorageOwned(pServer) ||
        !_nativeServerLockOwnersRetired(pServer) ||
        pServer->activeClientCount || pServer->activeResourceCount ||
        pServer->shareMap.real.base.pRoot || pServer->shareMap.real.base.count ||
        !NEKO_LIST_EMPTY(pServer->disabledClientList) || pServer->pNextDisabledClient)
        return 0;
    for (NvU32 i = 0; i < RS_CLIENT_HANDLE_BUCKET_COUNT; ++i)
        if (!NEKO_LIST_EMPTY(pServer->pClientSortedList[i]))
            return 0;
    return 1;
}

// Only already retired owned storage is cleared. In particular the caller
// supplied bUnlockedParamCopy and all unrelated policy flags are unchanged.
static void _nativeServerClearStorage(RsServer *pServer)
{
    pServer->pAllocator = NULL;
    pServer->pClientSortedList = NULL;
    pServer->pClientListLock = NULL;
    pServer->pShareMapLock = NULL;
    pServer->pDisabledClientListLock = NULL;
    pServer->pGlobalClientLock = NULL;
    pServer->pNextDisabledClient = NULL;
    portMemSet(&pServer->shareMap, 0, sizeof(pServer->shareMap));
    portMemSet(&pServer->defaultInheritedSharePolicyList, 0,
               sizeof(pServer->defaultInheritedSharePolicyList));
    portMemSet(&pServer->globalInternalSharePolicyList, 0,
               sizeof(pServer->globalInternalSharePolicyList));
    portMemSet(&pServer->disabledClientList, 0, sizeof(pServer->disabledClientList));
    portMemSet(&pServer->lockedClientList, 0, sizeof(pServer->lockedClientList));
    pServer->bConstructed = NV_FALSE;
}

// The actual original storage-destruction tail, also used on a partially
// constructed, never-published server. The bucket lists must have been
// destroyed by the caller (real client loop or known unused owner).
static void _nativeServerReleaseStorage(RsServer *pServer,
                                        NvBool shareInitialized, NvBool disabledInitialized)
{
    if (disabledInitialized)
        listDestroy(&pServer->disabledClientList);
    if (pServer->pDisabledClientListLock)
        portSyncSpinlockDestroy(pServer->pDisabledClientListLock);

    if (pServer->pClientSortedList)
        PORT_FREE(pServer->pAllocator, pServer->pClientSortedList);
    if (shareInitialized)
    {
        mapDestroy(&pServer->shareMap);
        listDestroy(&pServer->defaultInheritedSharePolicyList);
        listDestroy(&pServer->globalInternalSharePolicyList);
    }

    if (pServer->pShareMapLock)
        portSyncSpinlockDestroy(pServer->pShareMapLock);
    if (pServer->pClientListLock)
        portSyncSpinlockDestroy(pServer->pClientListLock);
    if (pServer->pGlobalClientLock)
        portSyncRwLockDestroy(pServer->pGlobalClientLock);
    if (pServer->pAllocator)
        portMemAllocatorRelease(pServer->pAllocator);

    _nativeServerClearStorage(pServer);
}

static NV_STATUS _nativeServerDestructEmpty(RsServer *pServer)
{
    if (!neko_nv_server_storage_empty(pServer))
        return NV_ERR_INVALID_OBJECT;
    // Same list retirement and storage-removal tail as full destruction;
    // the actual empty proof avoids calling the client/resource free path.
    for (NvU32 i = 0; i < RS_CLIENT_HANDLE_BUCKET_COUNT; ++i)
        listDestroy(&pServer->pClientSortedList[i]);
    _nativeServerReleaseStorage(pServer, NV_TRUE, NV_TRUE);
    return NV_OK;
}

uint32_t neko_nv_server_fixture_destroy(void *storage)
{
    // The fixture is a private module-local RsServer and never g_resServ.
    if (!neko_nv_server_fixture_owns(storage) || !neko_nv_can_sleep())
        return NV_ERR_INVALID_STATE;
    return _nativeServerDestructEmpty(storage);
}

NV_STATUS
serverConstruct
(
    RsServer *pServer,
    RS_PRIV_LEVEL privilegeLevel,
    NvU32     maxDomains
)
{
    NvU32 i;
    NvBool shareInitialized = NV_FALSE;
    NvBool disabledInitialized = NV_FALSE;
    PORT_MEM_ALLOCATOR *pAllocator;

    if (pServer == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    if (pServer->bConstructed)
        return NV_ERR_STATE_IN_USE;
    if (!neko_nv_server_storage_cold(pServer) ||
        !portIsInitialized() || !neko_nv_can_sleep())
        return NV_ERR_INVALID_STATE;

    pAllocator = neko_nv_server_alloc_fault(pServer, NEKO_NV_SERVER_ALLOCATOR) ?
        NULL : portMemAllocatorCreateNonPaged();
    if (pAllocator == NULL)
        return NV_ERR_INSUFFICIENT_RESOURCES;

    pServer->privilegeLevel        = privilegeLevel;
    pServer->pAllocator            = pAllocator;
    pServer->bDebugFreeList        = NV_FALSE;
    pServer->bRsAccessEnabled      = NV_TRUE;
    pServer->allClientLockOwnerTid = ~0;

    pServer->bPerClientLockDisabled   = NV_FALSE;
    pServer->pGlobalClientLock        = NULL;
    pServer->globalClientLockOwnerTid = ~0;
    pServer->globalClientLockDepth    = 0;

    pServer->internalHandleBase = RS_CLIENT_INTERNAL_HANDLE_BASE;
    pServer->clientHandleBase   = RS_CLIENT_HANDLE_BASE;
    pServer->activeClientCount  = 0;
    pServer->activeResourceCount= 0;
    pServer->roTopLockApiMask   = 0;
    /* pServer->bUnlockedParamCopy is set in _rmapiLockAlloc */

    pServer->pClientSortedList = neko_nv_server_alloc_fault(pServer, NEKO_NV_SERVER_BUCKETS) ?
        NULL : PORT_ALLOC(pAllocator, sizeof(RsClientList)*RS_CLIENT_HANDLE_BUCKET_COUNT);
    if (NULL == pServer->pClientSortedList)
        goto fail;

    for (i = 0; i < RS_CLIENT_HANDLE_BUCKET_COUNT; i++)
    {
        listInitIntrusive(&pServer->pClientSortedList[i]);
    }
    pServer->clientCurrentHandleIndex = 0;

    RS_LOCK_VALIDATOR_INIT(&pServer->clientListLockVal, LOCK_VAL_LOCK_CLASS_CLIENT_LIST, 0xcafe0000);
    pServer->pClientListLock = neko_nv_server_alloc_fault(pServer, NEKO_NV_SERVER_CLIENT_LOCK) ?
        NULL : portSyncSpinlockCreate(pAllocator);
    if (pServer->pClientListLock == NULL)
        goto fail;

    pServer->pShareMapLock = neko_nv_server_alloc_fault(pServer, NEKO_NV_SERVER_SHARE_LOCK) ?
        NULL : portSyncSpinlockCreate(pAllocator);
    if (pServer->pShareMapLock == NULL)
        goto fail;

    mapInitIntrusive(&pServer->shareMap);
    listInit(&pServer->defaultInheritedSharePolicyList, pAllocator);
    listInit(&pServer->globalInternalSharePolicyList, pAllocator);
    shareInitialized = NV_TRUE;

    // The actual upstream policies, values, rights and order are unchanged.
    if (NV_OK != serverInitGlobalSharePolicies(pServer))
        goto fail;

    listInitIntrusive(&pServer->disabledClientList);
    disabledInitialized = NV_TRUE;
    pServer->pDisabledClientListLock = neko_nv_server_alloc_fault(pServer, NEKO_NV_SERVER_DISABLED_LOCK) ?
        NULL : portSyncSpinlockCreate(pAllocator);
    if (pServer->pDisabledClientListLock == NULL)
        goto fail;

    // Only the successful, fully constructed storage is owned.
    pServer->bConstructed = NV_TRUE;
    return NV_OK;
fail:
    // No clients can have entered this failed unpublished construction.
    // All buckets were initialized together before any later failure.
    if (pServer->pClientSortedList)
        for (i = 0; i < RS_CLIENT_HANDLE_BUCKET_COUNT; i++)
            listDestroy(&pServer->pClientSortedList[i]);
    _nativeServerReleaseStorage(pServer, shareInitialized, disabledInitialized);
    return NV_ERR_INSUFFICIENT_RESOURCES;
}
#undef NEKO_LIST_EMPTY"""
    replace(old_construct, new_construct,
            "actual checked native allocator/bucket/lock construction, shared storage cleanup, exact partial-policy unwind")
    replace("""    if (!pServer->bConstructed)
        return NV_ERR_INVALID_OBJECT;

    for (i = 0; i < RS_CLIENT_HANDLE_BUCKET_COUNT; i++)""",
            """    if (pServer == NULL)
        return NV_ERR_INVALID_OBJECT;
    if (!pServer->bConstructed)
    {
        if (!neko_nv_server_storage_cold(pServer))
        {
            NV_ASSERT_FAILED("unconstructed resource server still owns storage");
            neko_nv_bugcheck(NV_ERR_INVALID_STATE);
        }
        return NV_ERR_INVALID_OBJECT;
    }
    // The pinned full rmapiShutdown caller does not consume this return
    // status. An objectively inconsistent constructed owner cannot safely
    // return a new recoverable error and let its supporting owners retire.
    if (!_nativeServerStorageOwned(pServer))
    {
        NV_ASSERT_FAILED("constructed resource server storage inconsistent");
        neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    }
    if (!_nativeServerLockOwnersRetired(pServer))
    {
        NV_ASSERT_FAILED("resource server lock owners still active at destruction");
        neko_nv_bugcheck(NV_ERR_INVALID_LOCK_STATE);
    }
    if (neko_nv_server_storage_empty(pServer))
    {
        NV_STATUS status = _nativeServerDestructEmpty(pServer);
        if (status != NV_OK)
        {
            NV_ASSERT_FAILED("resource server empty retirement invariant failed");
            neko_nv_bugcheck(status);
        }
        return status;
    }

    for (i = 0; i < RS_CLIENT_HANDLE_BUCKET_COUNT; i++)""",
            "actual empty uses shared retirement, full inconsistent owner fails fatally before caller can retire parents")
    old_tail = """    listDestroy(&pServer->disabledClientList);
    portSyncSpinlockDestroy(pServer->pDisabledClientListLock);

    PORT_FREE(pServer->pAllocator, pServer->pClientSortedList);
    mapDestroy(&pServer->shareMap);
    listDestroy(&pServer->defaultInheritedSharePolicyList);
    listDestroy(&pServer->globalInternalSharePolicyList);

#if RS_STANDALONE
    portSyncRwLockDestroy(pServer->pResLock);
    portSyncRwLockDestroy(pServer->pTopLock);
#endif

    portSyncSpinlockDestroy(pServer->pShareMapLock);
    portSyncSpinlockDestroy(pServer->pClientListLock);

    if (pServer->pGlobalClientLock != NULL)
    {
        portSyncRwLockDestroy(pServer->pGlobalClientLock);
        pServer->pGlobalClientLock = NULL;
    }

    portMemAllocatorRelease(pServer->pAllocator);

    pServer->bConstructed = NV_FALSE;

    return NV_OK;"""
    replace(old_tail,
            """    // The original client loop has retired its bucket lists. A
    // lingering owner cannot safely be destroyed, and rmapiShutdown ignores
    // errors: never resume a partially retired constructed owner.
    if (!_nativeServerLockOwnersRetired(pServer))
    {
        NV_ASSERT_FAILED("resource server lock owners remain after client teardown");
        neko_nv_bugcheck(NV_ERR_INVALID_LOCK_STATE);
    }
    _nativeServerReleaseStorage(pServer, NV_TRUE, NV_TRUE);
    return NV_OK;""",
            "factor original shared native storage tail without modifying client free loop")
    return source, changes


def sharing_derivative(source):
    changes = []
    source = exact(source, '#include "resource_desc.h"\n',
                   '#include "resource_desc.h"\n#include "server_boot.h"\n',
                   "exact private server allocation-fault declarations", changes)
    source = exact(source,
                   """    if (listAppendValue(&pServer->defaultInheritedSharePolicyList,
                        &sharePolicy) == NULL)""",
                   """    if (neko_nv_server_alloc_fault(pServer, NEKO_NV_SERVER_POLICY_DEFAULT) ||
        listAppendValue(&pServer->defaultInheritedSharePolicyList,
                        &sharePolicy) == NULL)""",
                   "private default policy node allocation refusal; actual values unchanged", changes)
    # Both calls use the same list; the exact surrounding original code
    # distinguishes the two allocation sites without altering any policy.
    old = """    if (listAppendValue(&pServer->globalInternalSharePolicyList,
                        &sharePolicy) == NULL)
        return NV_ERR_NO_MEMORY;

    // FM dup policy"""
    new = """    if (neko_nv_server_alloc_fault(pServer, NEKO_NV_SERVER_POLICY_INTERNAL_FIRST) ||
        listAppendValue(&pServer->globalInternalSharePolicyList,
                        &sharePolicy) == NULL)
        return NV_ERR_NO_MEMORY;

    // FM dup policy"""
    source = exact(source, old, new, "private first internal policy node allocation refusal", changes)
    old = """    if (listAppendValue(&pServer->globalInternalSharePolicyList,
                        &sharePolicy) == NULL)
        return NV_ERR_NO_MEMORY;

    return NV_OK;
}

static OBJGPU *"""
    new = """    if (neko_nv_server_alloc_fault(pServer, NEKO_NV_SERVER_POLICY_INTERNAL_SECOND) ||
        listAppendValue(&pServer->globalInternalSharePolicyList,
                        &sharePolicy) == NULL)
        return NV_ERR_NO_MEMORY;

    return NV_OK;
}

static OBJGPU *"""
    source = exact(source, old, new, "private second internal policy node allocation refusal", changes)
    return source, changes


def generate(source, out, verify):
    for relative, expected in EVIDENCE.items():
        if digest((source / relative).read_bytes()) != expected:
            raise RuntimeError(f"pinned {VERSION} evidence source checksum mismatch: {relative}")
    result = {"vendor_version": VERSION,
              "purpose": "native private empty resource-server storage; no client, catalogue or rights operations",
              "generator_sha256": digest(Path(__file__).read_bytes()),
              "evidence_inputs": EVIDENCE,
              "units": []}
    generated = {}
    for name, (relative, expected) in UNITS.items():
        original_path = source / relative
        original = original_path.read_bytes()
        actual = digest(original)
        if actual != expected:
            raise RuntimeError(f"pinned {VERSION} source checksum mismatch: {relative}")
        if (out / name).resolve() == original_path.resolve():
            raise RuntimeError("refuse to alter original vendor source")
        patched, changes = (server_derivative if name == "rs_server.c" else sharing_derivative)(original.decode("utf-8"))
        derivative = patched.encode("utf-8")
        generated[name] = derivative
        result["units"].append({"original": relative, "original_sha256": actual,
                                "generated": name, "generated_sha256": digest(derivative),
                                "changes": changes})
    generated["manifest.json"] = (json.dumps(result, indent=2, sort_keys=True) + "\n").encode("utf-8")
    if verify:
        for name, data in generated.items():
            if (out / name).read_bytes() != data:
                raise RuntimeError(f"native resource-server derivative/source manifest mismatch: {name}")
        print("verified exact pinned native empty resource-server storage derivatives")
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
