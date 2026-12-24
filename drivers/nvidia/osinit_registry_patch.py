#!/usr/bin/env python3
"""Exact pinned 620.73.04 raw-audit-only OS registry status propagation.

Preserve the complete original vendor translation unit, including original
policy, device paths, assertions and registry defaults. This change is
compiled and audited only, not linked into the signed probe or executed.
The full OBJSYS constructor's other failure ownership remains unresolved.
"""
import argparse
import hashlib
import json
from pathlib import Path

VERSION = "620.73.04"
ORIGINAL = "arch/nvalloc/unix/src/osinit.c"
CALLER = "src/kernel/core/system.c"
INPUTS = {
    ORIGINAL: "5553d4ec16eccf46a1a3da16b0396e576ffd3c5bb7073a66b73c0c863a780847",
    CALLER: "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def generate(source, out, verify):
    inputs = {}
    for path, expected in INPUTS.items():
        data = (source / path).read_bytes()
        if digest(data) != expected:
            raise RuntimeError(f"pinned {VERSION} source digest mismatch: {path}")
        inputs[path] = data

    caller = inputs[CALLER].decode("utf-8")
    call = """    status = osRmInitRm();
    if (status != NV_OK)
        goto failed;"""
    if caller.count(call) != 1:
        raise RuntimeError("exact pinned system constructor status boundary missing")

    original = inputs[ORIGINAL].decode("utf-8")
    old = "    RmInitRegistry();"
    new = """    status = RmInitRegistry();
    if (status != NV_OK)
        return status;"""
    if original.count(old) != 1:
        raise RuntimeError("exact ignored registry status fragment missing or ambiguous")
    generated = original.replace(old, new, 1).encode("utf-8")

    name = "osinit.c"
    if (out / name).resolve() == (source / ORIGINAL).resolve():
        raise RuntimeError("refuse to alter original vendor source")
    result = {
        "vendor_version": VERSION,
        "purpose": "raw-only checked actual mandatory registry status; no full system/runtime proof",
        "generator_sha256": digest(Path(__file__).read_bytes()),
        "units": [{
            "original": ORIGINAL,
            "original_sha256": INPUTS[ORIGINAL],
            "pinned_status_caller": CALLER,
            "pinned_status_caller_sha256": INPUTS[CALLER],
            "generated": name,
            "generated_sha256": digest(generated),
            "changes": ["propagate actual RmInitRegistry failure to original system constructor status boundary"],
        }],
    }
    outputs = {name: generated, "manifest.json": (json.dumps(result, indent=2, sort_keys=True) + "\n").encode("utf-8")}
    if verify:
        for path, data in outputs.items():
            if (out / path).read_bytes() != data:
                raise RuntimeError(f"raw-only OS registry status derivative mismatch: {path}")
        print("verified exact raw-only pinned OS registry status propagation")
    else:
        out.mkdir(parents=True, exist_ok=True)
        for path, data in outputs.items():
            temp = out / (path + ".tmp")
            temp.write_bytes(data)
            temp.replace(out / path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--verify", action="store_true")
    args = parser.parse_args()
    generate(args.source, args.out, args.verify)


if __name__ == "__main__":
    main()
