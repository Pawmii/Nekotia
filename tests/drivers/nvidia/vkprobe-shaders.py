#!/usr/bin/env python3
"""Check the exact, previously validated SPIR-V for the headless vkprobe.

Default is offline hash verification. --compile-check additionally requires trusted
glslangValidator and spirv-val on PATH and reproduces both binaries, never executing them.
"""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
# glslang 16.6.0 (Arch 1:1.4.363.0-1), -V --target-env vulkan1.2 -g0.
PINS = {
    "vert": ("340194f94fed0c5c5507616ce2de465cacaf10d18734a24a23713a71723e8b6d",
             "284f0f0d7210b223f9cd452e58e6d12b75383da0b99c1f30eb3f13dcd66030bc"),
    "frag": ("c38c083b445f2bf18ec1dcc53a32777aeb4bd29e2c8c3457d124e6ef972cfa53",
             "7401fbe1564ab54df6d2b65bccc5cd4038c771b4a5ae7b5a50e2f4f31f683665"),
}

def check(data, expected, label):
    if hashlib.sha256(data).hexdigest() != expected:
        raise SystemExit(f"vkprobe shader checksum mismatch: {label}")

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compile-check", action="store_true")
    opt = parser.parse_args()
    header = (HERE/"vkprobe-shaders.inc").read_text()
    binaries = {}
    for stage, (src_sha, spv_sha) in PINS.items():
        check((HERE/f"vkprobe.{stage}").read_bytes(), src_sha, stage+" GLSL")
        found = re.fullmatch(r"(?:\s*0x[0-9a-f]{8},)+\s*", match[1]) if (
            match := re.search(rf"static const uint32_t {stage}_spv\[\] = \{{([^}}]*)\}};", header)) else None
        if not found:
            raise SystemExit(f"missing shader words: {stage}")
        words = [int(w,16) for w in re.findall(r"0x[0-9a-f]{8}",found[0])]
        data = struct.pack(f"<{len(words)}I", *words)
        check(data, spv_sha, stage+" SPIR-V")
        binaries[stage] = data
    if opt.compile_check:
        base = ROOT/"build/vkprobe-shaders"
        if base.is_symlink():
            raise SystemExit("refusing symlinked shader build directory")
        base.mkdir(parents=True,exist_ok=True)
        with tempfile.TemporaryDirectory(dir=base) as d:
            for stage, data in binaries.items():
                out = Path(d)/f"{stage}.spv"
                subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.2", "-g0", "-S", stage,
                                "-o", str(out), f"tests/drivers/nvidia/vkprobe.{stage}"], cwd=ROOT, check=True)
                subprocess.run(["spirv-val", "--target-env", "vulkan1.2", str(out)], check=True)
                if out.read_bytes() != data:
                    raise SystemExit(f"compiled {stage} SPIR-V differs from the pinned words")
    print("vkprobe shaders: exact pinned SPIR-V" + ("; recompiled and validated" if opt.compile_check else ""))

if __name__ == "__main__":
    main()
