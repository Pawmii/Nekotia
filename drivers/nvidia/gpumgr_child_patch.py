#!/usr/bin/env python3
"""Exact pinned OBJGPUMGR generated allocation seam for a private child.

The original GPU manager constructor/destructor (including all assertions),
storage, policies and GpuArch metadata are retained without modification.
No actual GPU, architecture child, registration, cache entry or SYS exists
in the private empty-object fixture.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
ORIGINAL = "generated/g_gpu_mgr_nvoc.c"
EXPECTED = "00fc2d6386f0b38dd50f5929b1cb08993cb5c96eba2fa5e476e57f9a65543d7b"
# Actual generated class/parent lifecycle and original constructor and
# empty P2P/MIG storage, plus the genuine GpuArch class/HAL dependencies
# retained through the original destructor's dynamicCast.
EVIDENCE = {
    "generated/g_gpu_mgr_nvoc.h": "11fa9328eff2b898bb3baa151306ffe58100ab338b4c5ad01a0916b76081a885",
    "src/kernel/gpu_mgr/gpu_mgr.c": "5622a88eebd6dc4ef5712360a7d806da600c56066163f72b896f367277fa32b6",
    "src/kernel/core/system.c": "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29",
    "generated/g_object_nvoc.c": "a2fda394bc0ca25a93c041b57492521c1d07dfb0adfd4a0198662866ce07ad9a",
    "generated/g_object_nvoc.h": "8d962b70f3c988a27a0d5bf5ed7e0e38124f5ef87775602da063e8fecd749c8b",
    "src/libraries/nvoc/src/runtime.c": "2ec8b55992388d74a8e11058f6d4aea8011f9905e21b9add850f3aa52c6109a1",
    "src/libraries/containers/list.c": "3758b82c26dd95daa47be41a6bbe9ffb690b417d1599182b5fdc77fd6e298edc",
    "generated/g_gpu_arch_nvoc.c": "d1456d86959fd4b173daac8deed0ca865ba0afa1ced5631adc485a910b6a147b",
    "generated/g_gpu_arch_nvoc.h": "c6d63dedd4a3ef3dc92fbd877f03de94b69f40e3b18fa1cf215d396957046269",
    "src/kernel/gpu/gpu_arch.c": "ff39bab3690dc8f2c388e1b8b255ea0a7f29975ae8a3810e26502ed290ccc5c3",
    "generated/g_gpu_halspec_nvoc.c": "1cd26fd696d2ac7bf76ad61529063eaf1e68206e41260c62bcab8b64ac5fc975",
    "generated/g_gpu_halspec_nvoc.h": "8a0ae8b0d2509a9fa31e90e51ece9294935271bc6a3adcc1fdf70b3521a92f0e",
    "generated/g_chips2halspec_nvoc.c": "8e213d10ec5048c94801a579992db1ca2bf5da9add0099855c5544cde7d9f7f7",
    "../common/sdk/nvidia/inc/ctrl/ctrlc56f.h": "d9ccc3bdb040d3a2eeaca1638c88e005d9d099cf14499a91779b66570b0129bf",
    "src/kernel/gpu/arch/hopper/kern_gpu_arch_gh100.c": "aed864386374d611ed728b4aedfffe14cb6226942c7d2b2109f81640e448e23b",
    "src/kernel/gpu/arch/turing/kern_gpu_arch_tu102.c": "0a88e0972442d478f8e8932f79a4bd92b4ac78865d92ce18d751e4fcf1d13b7b",
    "src/kernel/gpu/arch/t23x/kern_gpu_arch_t234d.c": "34b1dfa35ce4c4abdb3112239d548cdf29d7f64896d1b3a55da00b0e5690b300",
    "src/kernel/gpu/arch/blackwell/kern_gpu_arch_gb10b.c": "504dcb570997bf5c32078f21573a8edd820f7d99850bd3f1bce55feff5c0b8b9",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def derive(source):
    changes = []

    def replace(old, new, name):
        nonlocal source
        if source.count(old) != 1:
            raise RuntimeError(f"exact pinned generated GPU manager fragment missing or ambiguous: {name}")
        changes.append(name)
        source = source.replace(old, new, 1)

    replace('#include "g_gpu_mgr_nvoc.h"\n',
            '#include "g_gpu_mgr_nvoc.h"\n#include "gpumgr_child_boot.h"\n',
            "private generated GPU manager allocation seam declaration")
    replace("        __nvoc_pThis = portMemAllocNonPaged(sizeof(OBJGPUMGR));",
            "        __nvoc_pThis = neko_nv_gpumgr_child_alloc_fault(__nvoc_pParent) ?\n"
            "            NULL : portMemAllocNonPaged(sizeof(OBJGPUMGR));",
            "exact private generated object allocation refusal; all original status checks retained")
    return source, changes


def generate(source, out, verify):
    for relative, expected in EVIDENCE.items():
        if digest((source / relative).read_bytes()) != expected:
            raise RuntimeError(f"pinned {VERSION} original lifecycle evidence mismatch: {relative}")
    original = source / ORIGINAL
    original_bytes = original.read_bytes()
    if digest(original_bytes) != EXPECTED:
        raise RuntimeError(f"pinned {VERSION} generated GPU manager source mismatch: {ORIGINAL}")
    if (out / original.name).resolve() == original.resolve():
        raise RuntimeError("refuse to alter original vendor source")
    patched, changes = derive(original_bytes.decode("utf-8"))
    generated = patched.encode("utf-8")
    manifest = {
        "vendor_version": VERSION,
        "purpose": "actual private generated empty OBJGPUMGR lifecycle, original constructor/destructor unchanged",
        "generator_sha256": digest(Path(__file__).read_bytes()),
        "evidence_inputs": EVIDENCE,
        "units": [{
            "original": ORIGINAL,
            "original_sha256": EXPECTED,
            "generated": original.name,
            "generated_sha256": digest(generated),
            "changes": changes,
        }],
    }
    files = {original.name: generated,
             "manifest.json": (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8")}
    if verify:
        for name, content in files.items():
            if (out / name).read_bytes() != content:
                raise RuntimeError(f"native GPU manager generated derivative/source mismatch: {name}")
        print("verified exact pinned private generated GPU manager allocation seam")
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
