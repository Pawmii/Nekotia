#!/usr/bin/env python3
"""Generate the small native TLS/thread-state failure-unwind derivatives.

Only these two verified 620.73.04 open-source compilation units are copied.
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
    "tls.c": ("src/libraries/tls/tls.c",
              "93616683de4ac1c51d458c7c3f25f7ecee3ddae06e3c22e2bae7a84fd61c8f9c"),
    "thread_state.c": ("src/kernel/core/thread_state.c",
                       "bf8738910a40463632d1ffb42d63689318152858e228ca9376b6d3ddbba569de"),
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def exact(source, old, new, name, changes):
    if source.count(old) != 1:
        raise RuntimeError(f"pinned exact source fragment missing or ambiguous: {name}")
    changes.append(name)
    return source.replace(old, new, 1)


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
"""
    changes.append("read-only actual TLS ownership/refcount observers")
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
    return source, changes


def generate(source, out, verify):
    result = {"vendor_version": VERSION, "purpose": "native TLS/thread-state allocation failure ownership",
              "generator_sha256": digest(Path(__file__).read_bytes()), "units": []}
    generated = {}
    for name, (relative, expected) in UNITS.items():
        original = (source / relative).read_bytes()
        actual = digest(original)
        if actual != expected:
            raise RuntimeError(f"pinned {VERSION} source checksum mismatch: {relative}")
        change = tls_derivative if name == "tls.c" else thread_derivative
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
        print("verified exact pinned TLS/thread-state native derivatives")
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
