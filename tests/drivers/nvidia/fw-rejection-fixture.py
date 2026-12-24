#!/usr/bin/env python3
"""Build one disposable firmware-rejection fixture from two verified 620.73.04 files."""
import argparse
import hashlib
import os
from pathlib import Path
import tempfile

ROOT = Path(__file__).resolve().parents[3]
DEST = ROOT/"build/nvidia-fw-rejection-fixtures"
# Independent fixture preflight, the production firmware checker is not modified.
PINNED = {
    "gsp": (18278552, "9cf4148aeb56b632d6b5b1155cd36dcc7b2a2d08cc3c5d406dc7b966f1cc5125d6aa1d20c4c3887048a0959c4f3c4a2b72dcfbf86e46e7e0f3f599fc5db4fc97"),
    "ucodes": (56128512, "bf5c38301fd8845763c3259033348db4673c0d8ac4759493f105d5eee68fd89c570ed5586286641f5ef2879a31c36a3b83c87f48e4924c17ecced330a21090b5"),
}

def require(ok, msg):
    if not ok:
        raise SystemExit("firmware-rejection-fixture: "+msg)

def make(variant, source):
    src=source.resolve(strict=True)
    require(src.is_relative_to(ROOT) and not src.is_relative_to(DEST),
            "use original verified firmware staged within this checkout, never a rejection fixture")
    # Verify BOTH originals before writing anything. Use the same bytes inspected when copying.
    snapshots={}
    for name,(size,sha512) in PINNED.items():
        path=src/(name+"_ga10x.bin")
        require(not path.is_symlink() and path.is_file() and path.stat().st_size==size,
                f"{name}: expected a regular file of {size} bytes")
        with path.open("rb") as f:
            data=f.read(size+1)
        require(len(data)==size and hashlib.sha512(data).hexdigest()==sha512,
                f"{name}: original does not match pinned release")
        snapshots[name]=data
    os.umask(0o077)
    out=DEST/variant
    for directory in (ROOT/"build",DEST,out):
        require(not directory.is_symlink(),f"refusing symlinked fixture directory: {directory}")
        directory.mkdir(exist_ok=True)
    for name,data in snapshots.items():
        path=out/(name+"_ga10x.bin")
        require(not path.is_symlink() and (not path.exists() or path.is_file()),f"not a fixture file: {path}")
        copied=bytearray(data)
        if name==variant:
            offset=len(copied)//2
            copied[offset] ^= 1
            require(copied[:offset]==data[:offset] and copied[offset]==(data[offset]^1) and
                    copied[offset+1:]==data[offset+1:], "fixture must change exactly one byte")
        else:
            require(copied==data, "companion must remain byte-identical")
        with tempfile.NamedTemporaryFile(dir=out,delete=False) as f:
            f.write(copied); tmp=Path(f.name)
        os.replace(tmp,path)
        print(f"{name}: {'one-byte rejection fixture' if name==variant else 'verified unchanged companion'}")
    print(out)

if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("variant",choices=tuple(PINNED))
    p.add_argument("source",type=Path)
    a=p.parse_args()
    make(a.variant,a.source)
