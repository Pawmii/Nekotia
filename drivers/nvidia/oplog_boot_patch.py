#!/usr/bin/env python3
"""Generate exact pinned native operational-event-log lifecycle derivative.

Keep the original singleton constructor, rollback, duplicate semantics and
destructor. Only exact private allocation refusal seams and read-only
empty-storage observers are added. No entries, bindings, scratch, event
publication or GPU behavior is changed or called by the fixture.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
RELATIVE = "src/kernel/diagnostics/op_event_log.c"
EXPECTED = "e7f1d04005b56a6e0b206e036b1e36315c86eaa50c4d7b99edf425514b5b5aa0"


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

    replace('#include "diagnostics/op_event_log.h"\n',
            '#include "diagnostics/op_event_log.h"\n#include "oplog_boot.h"\n',
            "private native lifecycle allocation seam declarations")
    replace("OpEventLog *opEventLog = NULL;",
            """OpEventLog *opEventLog = NULL;

/* Serialized private boot observers. These are real fields of the actual
 * singleton, never a substitute/fake operational log or receiver. */
int neko_nv_oplog_native_idle(void)
{
    return opEventLog == NULL;
}

int neko_nv_oplog_native_empty(void)
{
    const OpEventLog *pLog = opEventLog;
    return pLog && pLog->pSpinlock && pLog->pPushMutex &&
           !pLog->entries.real.base.pHead && !pLog->entries.real.base.pTail &&
           !pLog->entries.real.base.count && !pLog->entryCount &&
           !pLog->binds.real.base.pHead && !pLog->binds.real.base.pTail &&
           !pLog->binds.real.base.count &&
           !pLog->nextCperCursor && !pLog->overflowDropCount &&
           !pLog->bRetentionOverflowWarned && !pLog->droppedRecordCount &&
           !pLog->droppedGroupCount && !pLog->pRenderScratch && !pLog->renderScratchSize;
}

uint64_t neko_nv_oplog_native_object_size(void)
{
    return sizeof(OpEventLog);
}""",
            "actual singleton empty/idle and requested object size observers")
    replace("    pLog->pSpinlock = portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());",
            """    pLog->pSpinlock = neko_nv_oplog_alloc_fault(NEKO_NV_OPLOG_SPIN) ?
        NULL : portSyncSpinlockCreate(portMemAllocatorGetGlobalNonPaged());""",
            "private exact spin allocation refusal in genuine original initializer")
    replace("    pLog->pPushMutex = portSyncMutexCreate(portMemAllocatorGetGlobalNonPaged());",
            """    pLog->pPushMutex = neko_nv_oplog_alloc_fault(NEKO_NV_OPLOG_MUTEX) ?
        NULL : portSyncMutexCreate(portMemAllocatorGetGlobalNonPaged());""",
            "private exact mutex allocation refusal after genuine spin allocation")
    replace("    pLog = portMemAllocNonPaged(sizeof(*pLog));",
            """    pLog = neko_nv_oplog_alloc_fault(NEKO_NV_OPLOG_OBJECT) ?
        NULL : portMemAllocNonPaged(sizeof(*pLog));""",
            "private exact singleton allocation refusal before any allocation")
    return source, changes


def generate(source, out, verify):
    original_path = source / RELATIVE
    original = original_path.read_bytes()
    actual = digest(original)
    if actual != EXPECTED:
        raise RuntimeError(f"pinned {VERSION} source checksum mismatch: {RELATIVE}")
    if (out / "op_event_log.c").resolve() == original_path.resolve():
        raise RuntimeError("refuse to alter original vendor source")
    patched, changes = derive(original.decode("utf-8"))
    derivative = patched.encode("utf-8")
    result = {"vendor_version": VERSION,
              "purpose": "native empty operational-event-log singleton allocation/rollback; no entries or bindings",
              "generator_sha256": digest(Path(__file__).read_bytes()),
              "units": [{"original": RELATIVE, "original_sha256": actual,
                         "generated": "op_event_log.c", "generated_sha256": digest(derivative),
                         "changes": changes}]}
    generated = {"op_event_log.c": derivative,
                 "manifest.json": (json.dumps(result, indent=2, sort_keys=True) + "\n").encode("utf-8")}
    if verify:
        for name, data in generated.items():
            if (out / name).read_bytes() != data:
                raise RuntimeError(f"native operational-event-log derivative/source manifest mismatch: {name}")
        print("verified exact pinned native operational-event-log derivative")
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
