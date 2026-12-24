#!/usr/bin/env python3
"""Offline validator for one narrow x86-64 glibc/NVIDIA layout. Never runs its inputs."""
import argparse
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import re
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile

PROJECT = Path(__file__).resolve().parents[1]
RELEASE = "620.73.04"
STAGE = Path("build/nvidia-userspace-input/root")
TRUST = Path("build/nvidia-userspace-trust.json")
OVERLAY = "nvidia-userspace-overlay.tar"
PROBE = "/bin/vkprobe"
GL_STAGE = Path("build/nvidia-gl-userspace-input/root")
GL_TRUST = Path("build/nvidia-gl-userspace-trust.json")
GL_OVERLAY = "nvidia-gl-userspace-overlay.tar"
GL_PROBE = "/bin/glprobe"
COMP_STAGE = Path("build/nvidia-compose-userspace-input/root")
COMP_TRUST = Path("build/nvidia-compose-userspace-trust.json")
COMP_OVERLAY = "nvidia-compose-userspace-overlay.tar"
COMP_PROBE = "/bin/vkcompose"
EGL_JSON = "/usr/share/glvnd/egl_vendor.d/10_nvidia.json"
GL_DSOS = ("libEGL.so.1", "libOpenGL.so.0", "libGLdispatch.so.0",
           "libEGL_nvidia.so.0", "libnvidia-eglcore.so."+RELEASE)
INTERP = "/lib64/ld-linux-x86-64.so.2"
LOADER = "/lib64/libvulkan.so.1"
LIBC = "/lib64/libc.so.6"
ICD = "/usr/share/vulkan/icd.d/nvidia_icd.json"
NOTICE = "/usr/share/licenses/nvidia-utils/LICENSE"
NOTICES = re.compile(r"^/usr/share/licenses/nvidia-userspace/[A-Za-z0-9][A-Za-z0-9.+_-]{0,62}$")
NAMES = {"libEGL_nvidia.so.0", "libGLX_nvidia.so.0"}
LIBNAME = re.compile(r"^[A-Za-z0-9_+.-]+\.so(?:\.[A-Za-z0-9_+.-]+)*$")
MAX_BLOB = 512 * 1024 * 1024

def require(ok, why):
    if not ok:
        raise ValueError(why)

def unique(items):
    out = {}
    for k, v in items:
        require(k not in out, f"duplicate JSON key: {k}")
        out[k] = v
    return out

def json_object(data):
    doc = json.loads(data, object_pairs_hook=unique)
    require(isinstance(doc, dict), "expected a JSON object")
    return doc

def libdir(raw):
    directory = json_object(raw).get("library_directory", "/lib64")
    require(directory in ("/lib64", "/usr/lib", "/lib/x86_64-linux-gnu"), "unsupported guest library directory")
    return directory

def inventory(raw, with_gl=False, with_comp=False):
    require(not with_comp or with_gl, "compositor profile extends the separate EGL/Vulkan stack")
    manifest = json_object(raw)
    directory = libdir(raw)
    require(set(manifest) in ({"driver_version", "sha256"}, {"driver_version", "sha256", "library_directory"}) and manifest["driver_version"] == RELEASE,
            f"trusted manifest must pin driver_version {RELEASE} and sha256")
    files = manifest["sha256"]
    require(isinstance(files, dict) and 6 <= len(files) <= 128, "expected 6..128 manifest entries")
    for name, pin in files.items():
        require(isinstance(name, str) and (name in (PROBE, ICD, INTERP, NOTICE) or (with_gl and name in (GL_PROBE, EGL_JSON)) or (with_comp and name == COMP_PROBE) or NOTICES.fullmatch(name) or
                name.startswith(directory + "/") and LIBNAME.fullmatch(name[len(directory)+1:]) and
                len(name[len(directory)+1:]) <= 63 and name.split("/")[-1] != INTERP.split("/")[-1]),
                f"path outside the staging profile: {name!r}")
        require(isinstance(pin, str) and re.fullmatch("[0-9a-f]{64}", pin), f"invalid SHA-256: {name}")
    for path in (PROBE, INTERP, directory+"/libvulkan.so.1", directory+"/libc.so.6", ICD, NOTICE):
        require(path in files, f"missing required path: {path}")
    if with_gl:
        for path in (GL_PROBE, EGL_JSON, *(directory+"/"+dso for dso in GL_DSOS)):
            require(path in files, f"missing required EGL path: {path}")
    if with_comp:
        require(COMP_PROBE in files, "missing verified compositor client")
    return files

def open_dir(parent, name):
    return os.open(name, os.O_DIRECTORY | os.O_NOFOLLOW | os.O_RDONLY, dir_fd=parent)

@contextlib.contextmanager
def walk_fd(base, components):
    fd = os.dup(base)
    try:
        for part in components:
            require(part not in ("", ".", ".."), "unsafe path component")
            new = open_dir(fd, part)
            os.close(fd)
            fd = new
        yield fd
    finally:
        os.close(fd)

def read_regular(root, name, limit):
    parts = name.split("/")
    with walk_fd(root, parts[:-1]) as fd:
        f = os.open(parts[-1], os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=fd)
        with os.fdopen(f, "rb") as stream:
            st = os.fstat(f)
            require(stat.S_ISREG(st.st_mode) and st.st_nlink == 1 and st.st_size <= limit,
                    f"expected a single-link regular file within size limit: {name}")
            data = stream.read(st.st_size + 1)
            require(len(data) == st.st_size and len(data) <= limit, f"file changed during read: {name}")
            return data

def tree(fd, prefix="", depth=0):
    require(depth <= 6, "unexpected directory depth")
    for name in os.listdir(fd):
        path = prefix + "/" + name
        st = os.stat(name, dir_fd=fd, follow_symlinks=False)
        if stat.S_ISDIR(st.st_mode):
            with walk_fd(fd, [name]) as sub:
                yield from tree(sub, path, depth+1)
        else:
            require(stat.S_ISREG(st.st_mode) and st.st_nlink == 1, f"link or special file: {path}")
            yield path

def readelf(data, flags):
    # llvm-readelf on stdin reads EXACTLY the bytes pinned and written to the private tar.
    r = subprocess.run(["llvm-readelf", "--wide", *flags, "-"], input=data,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
    require(r.returncode == 0 and not r.stderr, "invalid ELF: " + r.stderr.decode(errors="replace")[:300])
    return r.stdout.decode("ascii", errors="replace")

def inspect_elf(data, name, exports=False):
    require(len(data) >= 64 and data[:7] == b"\x7fELF\x02\x01\x01", f"{name}: not little-endian ELF64")
    kind, machine = struct.unpack_from("<HH", data, 16)
    require(machine == 62 and kind in (2, 3), f"{name}: not x86-64 ET_EXEC/ET_DYN")
    table = readelf(data, ["--program-headers", "--dynamic-table"])
    require(re.search(r"^\s*LOAD\s", table, re.M) and re.search(r"^\s*DYNAMIC\s", table, re.M),
            f"{name}: missing loadable/dynamic segment")
    require(not re.search(r"\((RPATH|RUNPATH|FILTER|AUXILIARY|AUDIT|DEPAUDIT)\)", table),
            f"{name}: alternative search/dependency paths are outside this layout")
    interp = re.findall(r"Requesting program interpreter: ([^\]]+)\]", table)
    deps = re.findall(r"\(NEEDED\)\s+Shared library: \[([^\]]+)\]", table)
    soname = re.findall(r"\(SONAME\)\s+Library soname: \[([^\]]+)\]", table)
    require(len(interp) <= 1 and len(soname) <= 1 and all(LIBNAME.fullmatch(d) for d in deps),
            f"{name}: ambiguous interpreter/SONAME or unsafe DT_NEEDED")
    syms = set()
    if exports:
        for line in readelf(data, ["--dyn-syms"]).splitlines():
            cols = line.split()
            if len(cols) >= 8 and cols[3] == "FUNC" and cols[4] in ("GLOBAL", "WEAK") and (
                    cols[5] in ("DEFAULT", "PROTECTED") and cols[6] != "UND"):
                syms.add(cols[7].partition("@")[0])
    return kind, interp, soname, deps, syms

def provider(needed, directory):
    return INTERP if needed == INTERP.split("/")[-1] else directory + "/" + needed

def closure(records, directory="/lib64"):
    for path, (_, _, _, deps, _) in records.items():
        for needed in deps:
            require(provider(needed, directory) in records, f"{path}: missing DT_NEEDED {needed}")

def icd_target(raw, directory="/lib64"):
    doc = json_object(raw)
    icd = doc.get("ICD")
    fmt = doc.get("file_format_version")
    require(set(doc) == {"file_format_version", "ICD"} and fmt in ("1.0.0", "1.0.1") and isinstance(icd, dict),
            "unsupported ICD manifest")
    fields = {"api_version", "library_path", "library_arch"}
    if fmt == "1.0.1":
        fields.add("is_portability_driver")
    require(set(icd) <= fields and icd.get("library_arch", "64") == "64" and
            icd.get("is_portability_driver", False) is False, "unsupported ICD architecture, portability mode or field")
    require(isinstance(icd.get("api_version"), str) and re.fullmatch(r"1\.[0-9]+\.[0-9]+", icd["api_version"]),
            "invalid Vulkan ICD api_version")
    path = icd.get("library_path")
    require(isinstance(path, str) and path in (NAMES | {directory + "/" + x for x in NAMES}), "unexpected ICD library_path")
    return directory + "/" + path.split("/")[-1]

def egl_target(raw, directory):
    doc = json_object(raw)
    require(set(doc)=={"file_format_version","ICD"} and doc["file_format_version"]=="1.0.0" and
            doc["ICD"]=={"library_path":"libEGL_nvidia.so.0"}, "unexpected EGL vendor manifest")
    return directory+"/libEGL_nvidia.so.0"

def gnu_versions(data, name):
    definitions, required = set(), {}
    mode, library = "", None
    for line in readelf(data, ["--version-info"]).splitlines():
        if line.startswith("Version "):
            mode = "def" if "definition section" in line else "need" if "needs section" in line else ""
            library = None
        if mode == "def":
            m = re.search(r"Name: (\S+)", line)
            if m: definitions.add(m[1])
        elif mode == "need":
            m = re.search(r"File: (\S+)", line)
            if m:
                library = m[1]
                require(LIBNAME.fullmatch(library), f"{name}: unsafe GNU version provider")
                required.setdefault(library,set())
            m = re.search(r"Name: (\S+)", line)
            if m:
                require(library is not None, f"{name}: malformed GNU version requirement")
                required[library].add(m[1])
    require(all(required.values()), f"{name}: empty GNU version requirement")
    return definitions, required

def check_versions(records, directory):
    for path, (_, deps) in records.items():
        for lib, labels in deps.items():
            target = provider(lib,directory)
            require(target in records and labels <= records[target][0],
                    f"{path}: unresolved GNU version requirement from {lib}")

def add_file(tar, path, data):
    info = tarfile.TarInfo("." + path)
    info.size = len(data)
    info.mode = 0o444 if path in (ICD, EGL_JSON, NOTICE) or NOTICES.fullmatch(path) else 0o555
    tar.addfile(info, io.BytesIO(data))

def pack(raw_manifest, root, out, with_gl=False, with_comp=False):
    pins = inventory(raw_manifest,with_gl,with_comp)
    directory = libdir(raw_manifest)
    loader, libc = directory+"/libvulkan.so.1", directory+"/libc.so.6"
    require(set(tree(root)) == set(pins), "staged files differ from the trusted SHA-256 inventory")
    records, target, egl, version_info = {}, None, None, {}
    with tarfile.open(fileobj=out, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for path, pin in sorted(pins.items()):
            data = read_regular(root, path[1:], 65536 if path in (ICD,EGL_JSON) else 1048576 if path == NOTICE or NOTICES.fullmatch(path) else MAX_BLOB)
            require(hashlib.sha256(data).hexdigest() == pin, f"SHA-256 mismatch: {path}")
            if path == ICD:
                target = icd_target(data, directory)
            elif path == EGL_JSON:
                egl = egl_target(data,directory)
            elif path == NOTICE or NOTICES.fullmatch(path):
                require(data.strip() and b"\0" not in data, f"empty or binary license: {path}")
            else:
                exported = path in (loader, libc) or path.split("/")[-1] in NAMES or (
                    with_gl and path.split("/")[-1] in GL_DSOS)
                elf = inspect_elf(data, path, exported)
                records[path] = elf
                if with_gl:
                    version_info[path] = gnu_versions(data,path)
                kind, interp, soname, deps, _ = elf
                if path == PROBE:
                    require(interp == [INTERP] and "libvulkan.so.1" in deps, "vkprobe requires glibc interpreter and Vulkan loader")
                elif path == GL_PROBE:
                    require(interp == [INTERP] and {"libEGL.so.1","libOpenGL.so.0","libvulkan.so.1"} <= set(deps),
                            "glprobe requires glibc, EGL/OpenGL and Vulkan UUID identity loader")
                elif path == COMP_PROBE:
                    require(interp == [INTERP] and "libvulkan.so.1" in deps,
                            "vkcompose requires glibc and Vulkan loader")
                else:
                    require(kind == 3 and (not interp or interp == [INTERP]) and soname == [path.split("/")[-1]],
                            f"{path}: wrong ELF type, interpreter or SONAME (stage by SONAME)")
            add_file(tar, path, data)
        closure(records, directory)
        require(target in records and "vk_icdGetInstanceProcAddr" in records[target][4], "missing NVIDIA ICD or its loader entry point")
        require({"vkGetInstanceProcAddr", "vkEnumeratePhysicalDevices"} <= records[loader][4], "missing Vulkan loader exports")
        require({"gnu_get_libc_version", "__libc_start_main"} <= records[libc][4], "missing glibc exports")
        versions = {}
        for name in records:
            if name.startswith(directory + "/libnvidia-") or "_nvidia.so." in name:
                match = re.search(r"\.so\.(\d{3}\.\d+\.\d+)$", name)
                if match:
                    versions[name] = match[1]
                    require(match[1] == RELEASE, f"{name}: conflicting NVIDIA release")
        # A stray unrelated .so with the right release in its filename isn't enough.
        todo = [target]
        linked = set()
        while todo:
            path = todo.pop()
            if path not in linked:
                linked.add(path)
                todo.extend(provider(n, directory) for n in records[path][3])
        require(linked.intersection(versions), "no release-specific NVIDIA SONAME in the ICD's DT_NEEDED closure")
        if with_gl:
            require(egl in records and "__egl_Main" in records[egl][4], "missing NVIDIA EGL vendor entry")
            egl_loader = directory+"/libEGL.so.1"
            gl_loader = directory+"/libOpenGL.so.0"
            require({"eglGetProcAddress","eglInitialize","eglCreateContext","eglCreatePbufferSurface"} <= records[egl_loader][4],
                    "missing EGL loader exports")
            require({"glCompileShader","glDrawArrays","glReadPixels","glClientWaitSync"} <= records[gl_loader][4],
                    "missing OpenGL dispatch exports")
            require("libGLdispatch.so.0" in records[egl_loader][3] and "libGLdispatch.so.0" in records[gl_loader][3],
                    "EGL/OpenGL must use the staged GLVND dispatch")
            require(directory+"/libnvidia-eglcore.so."+RELEASE in versions and
                    any(provider(x,directory) in versions for x in records[egl][3]),
                    "EGL vendor must link to matching versioned NVIDIA support")
            check_versions(version_info,directory)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="validate supplied files without publishing an overlay")
    profiles = parser.add_mutually_exclusive_group()
    profiles.add_argument("--with-gl", action="store_true", help="separate opt-in EGL + Vulkan private image")
    profiles.add_argument("--with-compositor", action="store_true", help="separate optional offscreen compositor stack")
    args = parser.parse_args()
    with_gl = args.with_gl or args.with_compositor
    stage, trust, overlay = ((COMP_STAGE,COMP_TRUST,COMP_OVERLAY) if args.with_compositor else
                             (GL_STAGE,GL_TRUST,GL_OVERLAY) if args.with_gl else (STAGE,TRUST,OVERLAY))
    anchor = os.open(PROJECT, os.O_DIRECTORY | os.O_RDONLY)
    try:
        with walk_fd(anchor, stage.parts) as root, walk_fd(anchor, ["build"]) as outdir:
            manifest = read_regular(anchor, trust.as_posix(), 65536)
            # Temporary and final file are private, in the same already-open project build directory.
            tmpdir = f"/proc/self/fd/{outdir}"
            with tempfile.NamedTemporaryFile(dir=tmpdir) as tmp:
                pack(manifest, root, tmp,with_gl,args.with_compositor)
                tmp.flush()
                if not args.check:
                    # Atomically replace by hardlink+rename; never follow a pre-existing output symlink.
                    link = Path(tmp.name).name + ".publish"
                    os.link(tmp.name, link, dst_dir_fd=outdir)
                    try:
                        os.replace(link, overlay, src_dir_fd=outdir, dst_dir_fd=outdir)
                    finally:
                        try: os.unlink(link, dir_fd=outdir)
                        except FileNotFoundError: pass
        print("verified user-pinned x86-64 Vulkan"+("/EGL/OpenGL" if with_gl else "")+("/compositor" if args.with_compositor else "")+" staging; not a GPU execution test")
    finally:
        os.close(anchor)

if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError, tarfile.TarError) as e:
        stage, trust = ((COMP_STAGE,COMP_TRUST) if "--with-compositor" in sys.argv else
                        (GL_STAGE,GL_TRUST) if "--with-gl" in sys.argv else (STAGE,TRUST))
        sys.exit(f"nvidia-userspace: {e}; provide {stage} and independently trusted {trust}")
