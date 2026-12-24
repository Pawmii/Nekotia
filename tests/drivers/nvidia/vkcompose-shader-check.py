#!/usr/bin/env python3
"""Verify frozen shader; optional trusted glslang Vulkan 1.2 recompilation + validation."""
from pathlib import Path
import hashlib,re,struct,subprocess,tempfile,sys
here=Path(__file__).resolve().parent
root=here.parents[2]
src=here/"vkcompose.comp"
if hashlib.sha256(src.read_bytes()).hexdigest()!="30012f32694db3e1b93d0254b30814c33bfe3dfb4307687e01f86fa9575748e0":
    raise SystemExit("vkcompose source pin mismatch")
header=(here/"vkcompose-shader.inc").read_text()
m=re.fullmatch(r"// [^\n]+\nstatic const uint32_t compose_spv\[\]=\{((?:\s*0x[0-9a-f]{8},)+\s*)\};\n",header)
if not m: raise SystemExit("malformed SPIR-V words")
words=[int(x,16) for x in re.findall(r"0x[0-9a-f]{8}",m[1])]
data=struct.pack(f"<{len(words)}I",*words)
if hashlib.sha256(data).hexdigest()!="61705f9f7d9b92d69cab72edb26356ee745d20515bdee545d4078d65770f2d6a":
    raise SystemExit("vkcompose SPIR-V pin mismatch")
if sys.argv[1:]==["--compile-check"]:
    base=root/"build/vkcompose-shader";base.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=base) as d:
        out=Path(d)/"compose.spv"
        subprocess.run(["glslangValidator","-V","--target-env","vulkan1.2","-g0","-S","comp","-o",str(out),str(src)],check=True)
        subprocess.run(["spirv-val","--target-env","vulkan1.2",str(out)],check=True)
        if out.read_bytes()!=data: raise SystemExit("recompiled SPIR-V differs")
elif sys.argv[1:]: raise SystemExit("unknown argument")
print("vkcompose: exact pinned SPIR-V checked")
