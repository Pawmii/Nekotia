#!/usr/bin/env python3
"""Generate the pinned native child allocation derivatives.

Preserve every original class definition, metadata field, constructor,
destructor, parent link and failure-unwind operation. Only three exact
private owner/thread allocation refusal seams are added. No device,
discovery, carveout heap or actual system object is constructed.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
UNITS = {
    "generated/g_platform_nvoc.c": (
        "46d09f428e0925b1c5eccba95963f4d8bccea7da4fc1bb10d9b0c74f885d7cd6",
        "OBJPFM", "NEKO_NV_SYSC_PFM_OBJECT", "g_platform_nvoc.h"),
    "generated/g_carveout_mgr_nvoc.c": (
        "9368eb839ab1717979d7eed5b2700de980485cf23d4882f985c3394de1de3b55",
        "CarveoutMgr", "NEKO_NV_SYSC_CARVE_OBJECT", "g_carveout_mgr_nvoc.h"),
    "src/kernel/gpu/mem_mgr/carveout_mgr.c": (
        "ffd6f15daa0689bff3f4fe3d9c67cea2db323254adc39c151dfbfd587462867e",
        None, None, "gpu/mem_mgr/carveout_mgr.h"),
}
EVIDENCE = {
    "src/kernel/core/system.c": "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29",
    "generated/g_platform_nvoc.h": "e84feb4ef4bf05ba454db2205259a6df819ad6da4704cc65f29d1fb7179de57b",
    "generated/g_carveout_mgr_nvoc.h": "694cadeb26d3b8b92c9d9b1120f4029c71673eac1bf69edc4ddd1a2592591ac3",
    "generated/g_object_nvoc.c": "a2fda394bc0ca25a93c041b57492521c1d07dfb0adfd4a0198662866ce07ad9a",
    "generated/g_object_nvoc.h": "8d962b70f3c988a27a0d5bf5ed7e0e38124f5ef87775602da063e8fecd749c8b",
    "inc/kernel/platform/nbsi/nbsi_table.h": "3f10c8630fc5e374a8d8675e4eca2768f4628e43bd905fdee3c66d815cfb2db1",
    "inc/kernel/platform/nbsi/nbsi_read.h": "5cbd32699eb318012acc4eeaf2b6004679cc167019a4641206781e695f1acbb6",
    "src/kernel/platform/platform.c": "7c2dcf0b213a1db1d6118cba63b489a474a2263ff5c73c38bde8aeaf44694c25",
    "src/kernel/platform/nbsi/nbsi_init.c": "53b83770dd0a1c655d529ce508d860666be0805e23b7e15b6d473bbff84efbe1",
    "src/libraries/nvoc/src/runtime.c": "2ec8b55992388d74a8e11058f6d4aea8011f9905e21b9add850f3aa52c6109a1",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def derive(source, cls, site, header):
    changes = []

    def replace(old, new, name):
        nonlocal source
        if source.count(old) != 1:
            raise RuntimeError(f"pinned exact fragment missing or ambiguous: {name}")
        source = source.replace(old, new, 1)
        changes.append(name)

    include = f'#include "{header}"\n'
    replace(include, include + '#include "sys_child_boot.h"\n',
            "native private child allocation seam declarations")
    if cls:
        alloc = f"        __nvoc_pThis = portMemAllocNonPaged(sizeof({cls}));"
        replace(alloc,
                f"        __nvoc_pThis = neko_nv_sys_child_alloc_fault(__nvoc_pParent, {site}) ?\n"
                f"            NULL : portMemAllocNonPaged(sizeof({cls}));",
                f"{cls} actual generated allocation refusal for exact private parent only")
    else:
        replace("    pCarveoutMgr->pStateLock =\n"
                "        portSyncMutexCreate(portMemAllocatorGetGlobalNonPaged());",
                "    pCarveoutMgr->pStateLock = neko_nv_sys_child_mutex_fault(pCarveoutMgr) ?\n"
                "        NULL : portSyncMutexCreate(portMemAllocatorGetGlobalNonPaged());",
                "actual CarveoutMgr constructor mutex refusal for exact linked private child only")
    return source, changes


def generate(source, out, verify):
    for relative, expected in EVIDENCE.items():
        if digest((source / relative).read_bytes()) != expected:
            raise RuntimeError(f"pinned {VERSION} lifecycle evidence mismatch: {relative}")
    generated = {}
    manifest_units = []
    for relative, (expected, cls, site, header) in UNITS.items():
        original_path = source / relative
        original = original_path.read_bytes()
        actual = digest(original)
        if actual != expected:
            raise RuntimeError(f"pinned {VERSION} source checksum mismatch: {relative}")
        name = original_path.name
        if (out / name).resolve() == original_path.resolve():
            raise RuntimeError("refuse to alter original vendor source")
        patched, changes = derive(original.decode("utf-8"), cls, site, header)
        data = patched.encode("utf-8")
        generated[name] = data
        manifest_units.append({"original": relative, "original_sha256": actual,
                               "generated": name, "generated_sha256": digest(data),
                               "changes": changes})
    manifest = {"vendor_version": VERSION,
                "purpose": "native private actual OBJPFM and empty CarveoutMgr generated child rollback",
                "generator_sha256": digest(Path(__file__).read_bytes()),
                "evidence_inputs": EVIDENCE, "units": manifest_units}
    generated["manifest.json"] = (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8")
    if verify:
        for name, data in generated.items():
            if (out / name).read_bytes() != data:
                raise RuntimeError(f"native child lifecycle derivative/source manifest mismatch: {name}")
        print("verified exact pinned native child lifecycle derivatives")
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
