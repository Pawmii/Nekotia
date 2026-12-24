#!/usr/bin/env python3
"""Offline parser and packaging tests. Only project fixture source is compiled, never run."""
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
spec = importlib.util.spec_from_file_location("stage", ROOT/"scripts/nvidia-userspace.py")
s = importlib.util.module_from_spec(spec)
spec.loader.exec_module(s)

class OfflineTests(unittest.TestCase):
    def setUp(self):
        (ROOT/"build").mkdir(exist_ok=True)
        self.dir = tempfile.TemporaryDirectory(dir=ROOT/"build")
        self.addCleanup(self.dir.cleanup)
        self.base = Path(self.dir.name)

    def test_real_elf_and_ustar(self):
        # A real project TLS/math library, not a fake Vulkan loader or ICD.
        cc = ["clang", "--target=x86_64-linux-gnu", "-fuse-ld=lld", "-nostdlib", "-fPIC"]
        lib = self.base/"libfixture.so.1"
        subprocess.run(cc + ["-shared", "-Wl,-soname,"+lib.name, str(ROOT/"tests/linux/dynamic/nekodyn.c"),
                             "-o", str(lib)], check=True)
        prog = self.base/"fixture"
        subprocess.run(cc + ["-Wl,-e,fixture_start", "-Wl,--allow-shlib-undefined", "-x", "c", "-",
                             "-L"+str(self.base), "-l:"+lib.name, "-o", str(prog)],
                       input=b"extern int neko_add(int,int); int fixture_start(void){return neko_add(4,7);}", check=True)
        elf = s.inspect_elf(lib.read_bytes(), lib.name, True)
        self.assertEqual(elf[2], [lib.name])
        self.assertIn("neko_add", elf[4])
        entry = s.inspect_elf(prog.read_bytes(), prog.name)
        self.assertEqual(entry[1], [s.INTERP])
        self.assertIn(lib.name, entry[3])
        with self.assertRaisesRegex(ValueError, "missing DT_NEEDED"):
            s.closure({"/bin/fixture":entry})
        s.closure({"/bin/fixture":entry, "/lib64/"+lib.name:elf})
        data = lib.read_bytes()
        mutated = bytearray(data); mutated[18:20] = (183).to_bytes(2, "little")
        with self.assertRaisesRegex(ValueError, "x86-64"):
            s.inspect_elf(mutated, "foreign")
        # GNU tar concatenation mirrors Makefile; both pre-existing and new members remain readable.
        base, overlay = self.base/"initrd.tar", self.base/"overlay.tar"
        with tarfile.open(base, "w", format=tarfile.USTAR_FORMAT) as t: s.add_file(t, "/etc/marker", b"base")
        with tarfile.open(overlay, "w", format=tarfile.USTAR_FORMAT) as t: s.add_file(t, "/lib64/"+lib.name, data)
        subprocess.run(["tar", "--concatenate", "--file="+str(base), str(overlay)], check=True)
        with tarfile.open(base) as t:
            self.assertEqual(t.extractfile("./etc/marker").read(), b"base")
            self.assertEqual(t.extractfile("./lib64/"+lib.name).read(), data)
        # Use snapshots of the just-built ELF for each filename; mismatching input is refused
        # before it can be mistaken for a valid NVIDIA runtime or published as an image.
        tree = self.base/"root"; tree.mkdir()
        pins = {}
        for name in (s.PROBE, s.INTERP, s.LOADER, s.ICD, s.LIBC, s.NOTICE):
            p=tree/name[1:]; p.parent.mkdir(parents=True,exist_ok=True); p.write_bytes(data)
            pins[name]=hashlib.sha256(data).hexdigest()
        self.assertEqual(len(s.inventory(json.dumps({"driver_version":s.RELEASE,"sha256":pins}))),6)
        root=os.open(tree,os.O_RDONLY|os.O_DIRECTORY)
        try:
            with self.assertRaisesRegex(ValueError, "vkprobe requires"):
                s.pack(json.dumps({"driver_version":s.RELEASE,"sha256":pins}),root,io.BytesIO())
            pins[s.PROBE]="0"*64
            with self.assertRaisesRegex(ValueError,"SHA-256 mismatch"):
                s.pack(json.dumps({"driver_version":s.RELEASE,"sha256":pins}),root,io.BytesIO())
        finally:
            os.close(root)

    def test_separate_gl_profile_and_manifest(self):
        files={p:"0"*64 for p in (s.PROBE,s.ICD,s.INTERP,s.NOTICE,s.LIBC,s.LOADER,
                                  s.GL_PROBE,s.EGL_JSON,*( "/lib64/"+d for d in s.GL_DSOS))}
        manifest={"driver_version":s.RELEASE,"sha256":files}
        with self.assertRaises(ValueError): s.inventory(json.dumps(manifest))
        self.assertEqual(s.inventory(json.dumps(manifest),True),files)
        files[s.COMP_PROBE]="0"*64
        with self.assertRaises(ValueError): s.inventory(json.dumps(manifest),True)
        self.assertEqual(s.inventory(json.dumps(manifest),True,True),files)
        del files[s.COMP_PROBE]
        with self.assertRaises(ValueError): s.inventory(json.dumps(manifest),True,True)
        del files[s.EGL_JSON]
        with self.assertRaises(ValueError): s.inventory(json.dumps(manifest),True)
        egl={"file_format_version":"1.0.0","ICD":{"library_path":"libEGL_nvidia.so.0"}}
        self.assertEqual(s.egl_target(json.dumps(egl),"/lib64"),"/lib64/libEGL_nvidia.so.0")
        egl["ICD"]["library_path"]="libEGL_mesa.so.0"
        with self.assertRaises(ValueError): s.egl_target(json.dumps(egl),"/lib64")
        s.check_versions({"/bin/test":(set(),{"libc.so.6":{"GLIBC_2.34"}}),
                          "/lib64/libc.so.6":({"GLIBC_2.34"},{})},"/lib64")
        with self.assertRaises(ValueError):
            s.check_versions({"/bin/test":(set(),{"libc.so.6":{"GLIBC_2.38"}}),
                              "/lib64/libc.so.6":({"GLIBC_2.34"},{})},"/lib64")

    def test_manifest_and_no_path_escapes(self):
        body = {"driver_version":s.RELEASE,"sha256":{p:"0"*64 for p in (s.PROBE,s.ICD,s.INTERP,s.LIBC,s.LOADER,s.NOTICE)}}
        for bad in ("/lib64/../evil.so", "/lib64/branch/a.so", "/etc/shadow"):
            b = json.loads(json.dumps(body)); b["sha256"][bad] = "0"*64
            with self.assertRaises(ValueError): s.inventory(json.dumps(b))
        body["driver_version"]="other"
        with self.assertRaises(ValueError): s.inventory(json.dumps(body))
        with self.assertRaises(ValueError): s.json_object('{"a":1,"a":2}')
        good = {"file_format_version":"1.0.0","ICD":{"library_path":"libGLX_nvidia.so.0","api_version":"1.3.0"}}
        self.assertEqual(s.icd_target(json.dumps(good)), "/lib64/libGLX_nvidia.so.0")
        drv101 = {"file_format_version":"1.0.1","ICD":{"library_path":"libGLX_nvidia.so.0","api_version":"1.4.357"}}
        self.assertEqual(s.icd_target(json.dumps(drv101)), "/lib64/libGLX_nvidia.so.0")
        for field, val in (("library_arch","32"), ("is_portability_driver",True), ("undefined_search_path","../x")):
            with self.assertRaises(ValueError):
                s.icd_target(json.dumps(dict(drv101, ICD=dict(drv101["ICD"], **{field:val}))))
        self.assertIsNone(s.NOTICES.fullmatch("/usr/share/licenses/nvidia-userspace/../x"))
        for d in ("/usr/lib", "/lib/x86_64-linux-gnu"):
            layout = {"driver_version":s.RELEASE,"library_directory":d,"sha256":{
                p:"0"*64 for p in (s.PROBE,s.ICD,s.INTERP,s.NOTICE,d+"/libc.so.6",d+"/libvulkan.so.1")}}
            self.assertIn(d+"/libc.so.6",s.inventory(json.dumps(layout)))
            self.assertEqual(s.icd_target(json.dumps(good),d), d+"/libGLX_nvidia.so.0")
            self.assertEqual(s.provider("ld-linux-x86-64.so.2",d),s.INTERP)
        with self.assertRaises(ValueError): s.libdir('{"library_directory":"/elsewhere"}')
        good["ICD"]["library_path"]="../elsewhere.so"
        with self.assertRaises(ValueError): s.icd_target(json.dumps(good))
        (self.base/"staged").mkdir(); (self.base/"outside").mkdir()
        staged = self.base/"staged"
        (self.base/"outside"/"other").write_bytes(b"not a staged library")
        (staged/"link").symlink_to("../outside",target_is_directory=True)
        (staged/"broken").symlink_to("missing")
        root=os.open(staged,os.O_RDONLY|os.O_DIRECTORY)
        try:
            with self.assertRaises(ValueError): list(s.tree(root))
            with self.assertRaises(OSError): s.read_regular(root,"link/other",1024)
            with self.assertRaises(OSError): s.read_regular(root,"broken",1024)
        finally:
            os.close(root)

if __name__ == "__main__":
    unittest.main()
