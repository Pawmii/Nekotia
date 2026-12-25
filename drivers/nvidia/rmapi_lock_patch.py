#!/usr/bin/env python3
"""Generate the exact pinned 620.73.04 native RM API lock lifecycle derivative.

The static lock allocation/retirement lifecycle and unowned owner-query
guard use the actual RM registry/TLS. The full raw acquisition path also
unwinds a native lock when its per-thread TLS entry was not acquired. This
raw correction is source/compile-only; no acquisition is retained by the
signed private fixture. No interface, server, cache, client or device path
is replaced. Original vendor sources remain unchanged.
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
              "purpose": "native RM API lock allocation/retirement and global registry/TLS prerequisites; raw-only acquired native lock unwind on TLS-entry refusal",
              "generator_sha256": digest(Path(__file__).read_bytes()),
              "evidence_inputs": EVIDENCE,
              "raw_tls_acquire_failure": {"runtime_proved": False,
                  "limitation": "source and compile only; no actual full SYS or API lock acquisition in the signed fixture"},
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
