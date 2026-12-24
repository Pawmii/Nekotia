#!/usr/bin/env python3
"""Generate the exact pinned 620.73.04 GPU-lock registry native derivative.

Only global construction/destruction ownership and exact prepublication
allocation faults are changed. No original vendor source is modified,
no GPU lock acquire path is replaced, and all existing vendor diagnostics
and synchronization routines remain. This is not an OBJSYS constructor.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
RELATIVE = "src/kernel/core/locks.c"
EXPECTED = "5fe7602495678926921119c3c69a03b4febc243fc53e7e52000bc661a3a5ee62"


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

    replace('#include "core/locks.h"\n',
            '#include "core/locks.h"\n#include "gpu_lock_boot.h"\n',
            "private native lifecycle fixture declarations")
    replace("static GPULOCKINFO rmGpuLockInfo;",
            """static GPULOCKINFO rmGpuLockInfo;
/* Global RM lifecycle is serialized by its loader; successful init owns this. */
static NvBool nekoGpuLockInfoOwned;

static NvBool _nekoBytesZero(const void *p, NvLength size)
{
    const NvU8 *bytes = p;
    NvLength i;
    for (i = 0; i < size; ++i)
        if (bytes[i] != 0)
            return NV_FALSE;
    return NV_TRUE;
}

static NvBool _nekoNoPerGpuLockOwners(void)
{
    NvU32 i;
    for (i = 0; i < NV_MAX_DEVICES; ++i)
        if (rmGpuLockInfo.gpuLocks[i].pWaitSema != NULL)
            return NV_FALSE;
    return NV_TRUE;
}

int neko_nv_gpu_lock_native_idle(void)
{
    return !nekoGpuLockInfoOwned &&
           _nekoBytesZero(&rmGpuLockInfo, sizeof(rmGpuLockInfo));
}

/* A genuine constructed, unused global registry, not an attached GPU. */
int neko_nv_gpu_lock_native_empty_ready(void)
{
    const GPULOCK *p = &rmGpuLockInfo.gpuAllocLock;
    return nekoGpuLockInfoOwned && rmGpuLockInfo.pLock && p->pWaitSema &&
           p->count == 1 && !p->bRunning && !p->bSignaled &&
           p->threadId == ~(NvU64)0 && !p->priority && !p->priorityPrev &&
           !p->timestamp && !rmGpuLockInfo.gpusLockableMask &&
           !rmGpuLockInfo.gpusHiddenMask && !rmGpuLockInfo.gpusLockedMask &&
           !rmGpuLockInfo.gpusFreezeMask &&
           _nekoBytesZero(rmGpuLockInfo.gpuLocks, sizeof(rmGpuLockInfo.gpuLocks)) &&
           _nekoBytesZero(&rmGpuLockInfo.traceInfo, sizeof(rmGpuLockInfo.traceInfo)) &&
           !rmGpuLockInfo.totalWaitTime && !rmGpuLockInfo.totalHoldTime;
}""",
            "actual global ownership/cold and constructed-empty state observers")
    replace("""    portMemSet(&rmGpuLockInfo, 0, sizeof(rmGpuLockInfo));

    rmGpuLockInfo.pLock = portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());""",
            """    if (nekoGpuLockInfoOwned)
        return NV_ERR_STATE_IN_USE;
    NV_ASSERT_OR_RETURN(neko_nv_gpu_lock_native_idle(), NV_ERR_INVALID_STATE);
    if (!portIsInitialized())
        return NV_ERR_INVALID_STATE;

    portMemSet(&rmGpuLockInfo, 0, sizeof(rmGpuLockInfo));

    rmGpuLockInfo.pLock = neko_nv_gpu_lock_alloc_fault(NEKO_NV_GPU_LOCK_SPIN) ?
        NULL : portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());""",
            "reject destructive duplicate global init and target actual global spin allocation")
    replace("""    return NV_OK;

err_out:
    if (rmGpuLockInfo.pLock != NULL)
        portSyncSpinlockDestroy(rmGpuLockInfo.pLock);

    return status;
}""",
            """    nekoGpuLockInfoOwned = NV_TRUE;
    return NV_OK;

err_out:
    if (rmGpuLockInfo.pLock != NULL)
        portSyncSpinlockDestroy(rmGpuLockInfo.pLock);

    // The only _rmGpuLockInit failure is before its semaphore is owned.
    // No freed spin pointer or failed partial state survives a retry.
    portMemSet(&rmGpuLockInfo, 0, sizeof(rmGpuLockInfo));
    return status;
}""",
            "publish successful ownership and clear actual failed partial state")
    replace("""rmGpuLockInfoDestroy(void)
{
    //
    // We expect all locks to have been freed by this point.""",
            """rmGpuLockInfoDestroy(void)
{
    if (!nekoGpuLockInfoOwned)
    {
        NV_ASSERT(neko_nv_gpu_lock_native_idle());
        return;
    }
    NV_ASSERT_OR_RETURN_VOID(portIsInitialized() && rmGpuLockInfo.pLock &&
                             rmGpuLockInfo.gpuAllocLock.pWaitSema);
    //
    // We expect all locks to have been freed by this point.""",
            "cold duplicate destroy is inert; never destroy unknown partial ownership")
    replace("""    NV_ASSERT_OR_RETURN_VOID(rmGpuLockInfo.gpusLockableMask == 0);""",
            """    NV_ASSERT_OR_RETURN_VOID(rmGpuLockInfo.gpusLockableMask == 0);
    // Mask removal alone does not prove each actual semaphore was retired.
    // A failed per-GPU allocation can leave stale nonowner metadata; test
    // ownership itself, never discard a remaining allocated semaphore.
    NV_ASSERT_OR_RETURN_VOID(_nekoNoPerGpuLockOwners());""",
            "retain original mask check and refuse an undisposed per-GPU semaphore")
    replace("""    _rmGpuLockDestroy(&rmGpuLockInfo.gpuAllocLock);
}""",
            """    _rmGpuLockDestroy(&rmGpuLockInfo.gpuAllocLock);
    // Preserve the vendor destroy path and its checks. Its caller must
    // already have quiesced full RM users before global teardown.
    portMemSet(&rmGpuLockInfo, 0, sizeof(rmGpuLockInfo));
    nekoGpuLockInfoOwned = NV_FALSE;
}""",
            "retire actual completed global destructor state")
    replace("""    pGpuLock->pWaitSema = portSyncSemaphoreCreate(portMemAllocatorGetGlobalNonPaged(), 0);""",
            """    pGpuLock->pWaitSema =
        (pGpuLock == &rmGpuLockInfo.gpuAllocLock &&
         neko_nv_gpu_lock_alloc_fault(NEKO_NV_GPU_LOCK_ALLOC_SEM)) ? NULL :
            portSyncSemaphoreCreate(portMemAllocatorGetGlobalNonPaged(), 0);""",
            "exact fixture fault at global allocation-lock semaphore only")
    return source, changes


def generate(source, out, verify):
    original_path = source / RELATIVE
    original = original_path.read_bytes()
    actual = digest(original)
    if actual != EXPECTED:
        raise RuntimeError(f"pinned {VERSION} source checksum mismatch: {RELATIVE}")
    if (out / "locks.c").resolve() == original_path.resolve():
        raise RuntimeError("refuse to alter original vendor source")
    patched, changes = derive(original.decode("utf-8"))
    derivative = patched.encode("utf-8")
    result = {"vendor_version": VERSION,
              "purpose": "native global GPU-lock registry failure ownership; no GPU lock acquisition",
              "generator_sha256": digest(Path(__file__).read_bytes()),
              "units": [{"original": RELATIVE, "original_sha256": actual,
                         "generated": "locks.c", "generated_sha256": digest(derivative),
                         "changes": changes}]}
    generated = {"locks.c": derivative,
                 "manifest.json": (json.dumps(result, indent=2, sort_keys=True) + "\n").encode("utf-8")}
    if verify:
        for name, content in generated.items():
            if (out / name).read_bytes() != content:
                raise RuntimeError(f"native GPU-lock derivative/source manifest mismatch: {name}")
        print("verified exact pinned native global GPU-lock registry derivative")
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
