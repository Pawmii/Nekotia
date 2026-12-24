#!/usr/bin/env python3
"""Check the actual isolated initrd, not just the intended EGL overlay."""
import hashlib
import pathlib
import sys
import tarfile

ELFS = {
    "bin/eglprobe",
    "lib64/ld-linux-x86-64.so.2",
    "lib/x86_64-linux-gnu/libc.so.6",
    "lib/x86_64-linux-gnu/libEGL.so.1",
    "lib/x86_64-linux-gnu/libGLdispatch.so.0",
}
MARKER = "etc/eglprobe-loader-test"
LICENSES = {
    f"usr/share/licenses/eglprobe/{package}.copyright"
    for package in ("libc6", "libc6-dev", "libegl-dev", "libegl1", "libglvnd0")
}
REQUIRED = ELFS | LICENSES | {MARKER}
VENDOR_DIRS = {"etc/glvnd/egl_vendor.d", "usr/share/glvnd/egl_vendor.d"}
ALLOWED_GPU_LIBS = {
    "lib/x86_64-linux-gnu/libEGL.so.1",
    "lib/x86_64-linux-gnu/libGLdispatch.so.0",
}


def digest(tf, entry):
    if not entry.isfile():
        raise ValueError(f"expected regular file: {entry.name}")
    with tf.extractfile(entry) as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def inventory(path, *, overlay):
    found = {}
    directories = set()
    with tarfile.open(path, "r:") as tf:
        for entry in tf:
            p = pathlib.PurePosixPath(entry.name)
            if p.is_absolute() or ".." in p.parts:
                raise ValueError("unexpected archive path")
            name = p.as_posix()
            if name in REQUIRED:
                if name in found:
                    raise ValueError(f"duplicate EGL fixture: {name}")
                found[name] = digest(tf, entry)
            if entry.isdir():
                directories.add(name)
                continue
            if overlay and name not in REQUIRED:
                raise ValueError(f"unexpected EGL overlay file: {name}")
            if {"egl_vendor.d", "egl_external_platform.d", "icd.d", "dri"} & set(p.parts):
                raise ValueError(f"vendor/software graphics entry in empty profile: {name}")
            if p.name.startswith(("libEGL", "libGL", "libOpenGL", "libvulkan", "libnvidia",
                                  "libcuda", "libnvoptix", "libgallium")) and name not in ALLOWED_GPU_LIBS:
                raise ValueError(f"unexpected graphics library: {name}")
            if p.name == "nvidia.drv" or "nvidia" in p.parts or p.name in ("vkprobe", "glprobe", "vkcompose"):
                raise ValueError(f"unexpected private graphics payload: {name}")
    if found.keys() != REQUIRED or not VENDOR_DIRS <= directories:
        raise ValueError("missing EGL fixture files or empty vendor directories")
    return found


def main():
    if len(sys.argv) != 3:
        raise ValueError("usage: glprobe-oss-check.py intended-overlay.tar actual-initrd.tar")
    expected = inventory(sys.argv[1], overlay=True)
    actual = inventory(sys.argv[2], overlay=False)
    if expected != actual:
        raise ValueError("actual EGL fixture bytes differ from the verified overlay")
    print("EGL OSS initrd: exact 5 ELFs and notices; empty vendor directories; no vendor graphics payload")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, tarfile.TarError) as e:
        sys.exit(f"eglprobe archive: {e}")
