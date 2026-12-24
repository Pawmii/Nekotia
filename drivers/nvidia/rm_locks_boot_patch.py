#!/usr/bin/env python3
"""Generate the exact pinned native RM global locks wrapper derivative.

This pinned basic lock model has upstream legacy semaphore and metering
macros that do not evaluate their arguments. No legacy lock or fake SYS is
constructed. Only the actual wrapper's receipt and rollback/retirement
invariants change; the real GPU-lock registry allocation is preserved.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
RELATIVE = "src/kernel/core/locks_common.c"
EXPECTED = "ad3b81b1a07b7248d894439ed4e749c3a6b28b9c6b9391e93407c1b5dd08a5f0"
EVIDENCE = {
    "generated/g_os_nvoc.h": "576546b0707c2cd7669b3a8ac38e028b1bdad9b340ebdd81fdec20a61094c33a",
    "inc/kernel/core/locks.h": "b1a1210842e3ee3fe15deea769e0cbf4519144402ba78b537c8b845eba4ee9a8",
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

    replace('#include "core/locks.h"\n',
            '#include "core/locks.h"\n#include "gpu_lock_boot.h"\n'
            '#include "rm_locks_boot.h"\n#include "platform_os.h"\n',
            "actual inner registry ownership and native fatal invariant declarations")
    replace("static NvBool s_bRmLocksAllocated = NV_FALSE;",
            """static NvBool s_bRmLocksAllocated = NV_FALSE;

/* Actual serialized outer lifecycle receipt, not a lock acquisition. */
int neko_nv_rm_locks_native_owned(void)
{
    return s_bRmLocksAllocated;
}""",
            "actual outer ownership receipt observer")
    replace("""    s_bRmLocksAllocated = NV_FALSE;

    // legacy lock model : RM system semaphore""",
            """    // Never discard our outer receipt on a refused duplicate or
    // adopt an independently owned actual GPU-lock registry.
    if (s_bRmLocksAllocated || !neko_nv_gpu_lock_native_idle())
        return NV_ERR_STATE_IN_USE;

    // legacy lock model : RM system semaphore""",
            "duplicate/independent-owner admission without overwriting receipt")
    replace("""    if (status != NV_OK)
    {
        osFreeRmSema(&pSys->pSema);
        return status;
    }
    rmInitLockMetering();

    s_bRmLocksAllocated = NV_TRUE;""",
            """    if (status != NV_OK)
    {
        osFreeRmSema(&pSys->pSema);
        // In this pinned native model the legacy macros above evaluate
        // no arguments. The only actual acquired storage is the inner
        // registry, which must unwind before a failed wrapper returns.
        if (!neko_nv_gpu_lock_native_idle())
        {
            NV_ASSERT_FAILED("RM locks allocation left an actual inner owner");
            neko_nv_bugcheck(NV_ERR_INVALID_STATE);
        }
        return status;
    }
    rmInitLockMetering();

    if (!neko_nv_gpu_lock_native_empty_ready())
    {
        NV_ASSERT_FAILED("RM locks allocation has inconsistent inner ownership");
        neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    }
    s_bRmLocksAllocated = NV_TRUE;""",
            "publish outer receipt only on genuine inner ownership; fail closed on dirty rollback")
    replace("""        rmGpuLockInfoDestroy();
        osFreeRmSema(pSys->pSema);

        s_bRmLocksAllocated = NV_FALSE;""",
            """        rmGpuLockInfoDestroy();
        // The real inner destructor can reject an invalid still-owned
        // GPU lock. The outer void destructor must never then clear the
        // receipt and let SYS/port teardown retire supporting owners.
        if (!neko_nv_gpu_lock_native_idle())
        {
            NV_ASSERT_FAILED("RM locks destruction left an actual inner owner");
            neko_nv_bugcheck(NV_ERR_INVALID_STATE);
        }
        osFreeRmSema(pSys->pSema);

        s_bRmLocksAllocated = NV_FALSE;""",
            "clear outer receipt only after actual inner retirement")
    return source, changes


def generate(source, out, verify):
    for relative, expected in EVIDENCE.items():
        if digest((source / relative).read_bytes()) != expected:
            raise RuntimeError(f"pinned {VERSION} native macro evidence mismatch: {relative}")
    original_path = source / RELATIVE
    original = original_path.read_bytes()
    actual = digest(original)
    if actual != EXPECTED:
        raise RuntimeError(f"pinned {VERSION} source checksum mismatch: {RELATIVE}")
    if (out / "locks_common.c").resolve() == original_path.resolve():
        raise RuntimeError("refuse to alter original vendor source")
    patched, changes = derive(original.decode("utf-8"))
    derivative = patched.encode("utf-8")
    result = {"vendor_version": VERSION,
              "purpose": "native mandatory RM global locks wrapper receipt; no legacy semaphore or GPU acquisition",
              "generator_sha256": digest(Path(__file__).read_bytes()),
              "evidence_inputs": EVIDENCE,
              "units": [{"original": RELATIVE, "original_sha256": actual,
                         "generated": "locks_common.c", "generated_sha256": digest(derivative),
                         "changes": changes}]}
    generated = {"locks_common.c": derivative,
                 "manifest.json": (json.dumps(result, indent=2, sort_keys=True) + "\n").encode("utf-8")}
    if verify:
        for name, data in generated.items():
            if (out / name).read_bytes() != data:
                raise RuntimeError(f"native RM locks wrapper derivative/source manifest mismatch: {name}")
        print("verified exact pinned native RM global locks wrapper derivative")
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
